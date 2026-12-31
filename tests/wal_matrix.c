#include "../src/database/pdb.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)){fprintf(stderr,"FAIL line %d: %s (%s)\n",__LINE__,#x,e.msg); return 1;} } while(0)
static int copy_file(const char *a,const char *b) {
 int in=open(a,O_RDONLY),out=open(b,O_WRONLY|O_CREAT|O_TRUNC,0600); if(in<0||out<0)return -1;
 char buf[8192]; ssize_t n; int rc=0;
 while((n=read(in,buf,sizeof(buf)))>0) { ssize_t i=0; while(i<n) { ssize_t w=write(out,buf+i,(size_t)(n-i)); if(w<=0){rc=-1; goto done;} i+=w; } }
 if(n<0)rc=-1;
done: close(in); close(out); return rc;
}
int main(void) {
 char base[]="/tmp/pdb-walmatrix-XXXXXX", wal[128], trial[]="/tmp/pdb-waltrial-XXXXXX", tw[128];
 int fd=mkstemp(base); if(fd<0)return 1; close(fd); unlink(base); snprintf(wal,sizeof(wal),"%s-wal",base);
 pdb_error e={0}; pdb_db *db=pdb_create(base,4096,&e); CHECK(db);
 CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, v Text);",&e)); pdb_close(db);
 int p[2]; CHECK(pipe(p)==0); pid_t pid=fork(); CHECK(pid>=0);
 if(!pid) { close(p[0]); pdb_error ce={0}; struct stat st; off_t lengths[2];
   pdb_db *d=pdb_open(base,PDB_OPEN_READ|PDB_OPEN_WRITE,&ce);
   if(!d||pdb_exec(d,"INSERT INTO t VALUES (1, 'first');",&ce)||stat(wal,&st)) _exit(1);
   lengths[0]=st.st_size;
   if(pdb_exec(d,"INSERT INTO t VALUES (2, 'second');",&ce)||stat(wal,&st)) _exit(1);
   lengths[1]=st.st_size;
   if(write(p[1],lengths,sizeof(lengths))!=(ssize_t)sizeof(lengths)) _exit(1);
   _exit(0);
 }
 close(p[1]); off_t sizes[2]; CHECK(read(p[0],sizes,sizeof(sizes))==(ssize_t)sizeof(sizes)); close(p[0]); int st; CHECK(waitpid(pid,&st,0)==pid && WIFEXITED(st) && WEXITSTATUS(st)==0);
 CHECK(sizes[0]>32 && sizes[1]>sizes[0]); fd=mkstemp(trial); CHECK(fd>=0); close(fd); unlink(trial); snprintf(tw,sizeof(tw),"%s-wal",trial);
 off_t cuts[]={32,33,sizes[0]-1,sizes[0],sizes[0]+1,sizes[1]-1,sizes[1]}; int counts[]={0,0,0,1,1,1,2};
 for(size_t i=0;i<sizeof(cuts)/sizeof(cuts[0]);i++) {
   CHECK(!copy_file(base,trial)); CHECK(!copy_file(wal,tw)); CHECK(!truncate(tw,cuts[i]));
   for(int pass=0;pass<2;pass++) {
     db=pdb_open(trial,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db); pdb_result r={0}; CHECK(!pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e));
     int ok=r.nrows==1 && r.cells[0].type==PDB_T_INT && r.cells[0].v.i==counts[i]; pdb_result_free(&r); CHECK(ok); CHECK(!pdb_verify(db,&e)); pdb_close(db);
   }
   unlink(trial); unlink(tw);
 }
 unlink(base); unlink(wal); puts("WAL matrix: seven truncation points and repeated recovery passed"); return 0;
}
