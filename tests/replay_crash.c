/* Deterministic process exits around replay writes, sync and WAL truncation. */
#include "../src/database/internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
static int active,boundary,count,partial;
ssize_t __real_pwrite(int,const void *,size_t,off_t);
int __real_fsync(int);
int __real_ftruncate(int,off_t);
static void point(void){if(active && count++==boundary)_exit(77);}
ssize_t __wrap_pwrite(int fd,const void *p,size_t n,off_t off){
 if(active){if(partial){if(count++==boundary){if(__real_pwrite(fd,p,n/2,off)!=(ssize_t)(n/2))_exit(6);_exit(77);}return __real_pwrite(fd,p,n,off);}point();ssize_t r=__real_pwrite(fd,p,n,off);point();return r;}return __real_pwrite(fd,p,n,off);}
int __wrap_fsync(int fd){if(active&&!partial){point();int r=__real_fsync(fd);point();return r;}return __real_fsync(fd);}
int __wrap_ftruncate(int fd,off_t n){if(active&&!partial){point();int r=__real_ftruncate(fd,n);point();return r;}return __real_ftruncate(fd,n);}
#define CHECK(x) do{if(!(x)){fprintf(stderr,"mode %d boundary %d line %d: %s (%s)\n",type,cut,__LINE__,#x,e.msg);goto fail;}}while(0)
int main(void){
 for(int type=0;type<2;type++){int completed=0,total=0;
  for(int cut=0;cut<200;cut++){
   char path[]="/tmp/pdb-replay-XXXXXX",wal[128];int fd=mkstemp(path);if(fd<0)return 1;close(fd);unlink(path);snprintf(wal,sizeof(wal),"%s-wal",path);
   pdb_error e={0};pdb_db *db=pdb_create(path,1024,&e);CHECK(db);CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, v Text); INSERT INTO t VALUES (1, 'before');",&e));pdb_close(db);db=NULL;
   pid_t pid=fork();CHECK(pid>=0);if(!pid){pdb_error ce={0};pdb_db *d=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&ce);if(!d||pdb_begin(d,&ce))_exit(2);char text[1800];memset(text,'y',sizeof(text));for(int i=2;i<6;i++){pdb_value p[2]={pdb_int(i),pdb_text_borrowed(text,sizeof(text))};if(pdb_exec_params(d,"INSERT INTO t VALUES (?, ?);",p,2,&ce))_exit(3);}if(pdb_commit(d,&ce))_exit(4);_exit(0);}
   int status;CHECK(waitpid(pid,&status,0)==pid&&WIFEXITED(status)&&!WEXITSTATUS(status));
   pid=fork();CHECK(pid>=0);if(!pid){pdb_error ce={0};partial=type;boundary=cut;count=0;active=1;pdb_db *d=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&ce);active=0;if(!d)_exit(5);_exit(0);}
   CHECK(waitpid(pid,&status,0)==pid&&WIFEXITED(status));int code=WEXITSTATUS(status);CHECK(code==0||code==77);
   for(int pass=0;pass<2;pass++){db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(db);pdb_result r={0};CHECK(!pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e));int ok=r.nrows==1&&r.cells[0].type==PDB_T_INT&&r.cells[0].v.i==5;pdb_result_free(&r);CHECK(ok);CHECK(!pdb_verify(db,&e));pdb_close(db);db=NULL;}
   unlink(path);unlink(wal);total++;if(code==0){completed=1;break;}continue;
fail: if(db)pdb_close(db);unlink(path);unlink(wal);return 1;
  }
  if(!completed){fputs("replay boundary limit exceeded\n",stderr);return 1;}printf("replay %s: %d crash points, two recovery opens each\n",type?"partial writes":"syscalls",total-1);
 }
 return 0;
}
