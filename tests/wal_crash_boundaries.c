/* Process exits around each commit pwrite/fsync. This is not a power-loss test. */
#include "../src/database/internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
static int enabled, target_fd, boundary, calls;
ssize_t __real_pwrite(int, const void *, size_t, off_t);
int __real_fsync(int);
static void point(void) { if(enabled && calls++ == boundary) _exit(77); }
ssize_t __wrap_pwrite(int fd, const void *p, size_t n, off_t off) {
  if(enabled && fd==target_fd) { point(); ssize_t r=__real_pwrite(fd,p,n,off); point(); return r; }
  return __real_pwrite(fd,p,n,off);
}
int __wrap_fsync(int fd) {
  if(enabled && fd==target_fd) { point(); int r=__real_fsync(fd); point(); return r; }
  return __real_fsync(fd);
}
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"boundary %d line %d: %s (%s)\n",cut,__LINE__,#x,e.msg); goto fail; } } while(0)
int main(void) {
 int count=0, completed=0;
 for(int cut=0;cut<100;cut++) {
  char path[]="/tmp/pdb-crash-XXXXXX",wal[128]; int fd=mkstemp(path); if(fd<0)return 1; close(fd); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path);
  pdb_error e={0}; pdb_db *db=pdb_create(path,4096,&e); CHECK(db);
  CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY); INSERT INTO t VALUES (1);",&e)); pdb_close(db); db=NULL;
  pid_t pid=fork(); CHECK(pid>=0);
  if(!pid) { pdb_error ce={0}; pdb_db *d=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&ce);
    if(!d || pdb_begin(d,&ce) || pdb_exec(d,"INSERT INTO t VALUES (2); INSERT INTO t VALUES (3);",&ce))_exit(2);
    target_fd=d->wal_fd; boundary=cut; calls=0; enabled=1;
    if(pdb_commit(d,&ce)) _exit(3);
    enabled=0; _exit(0);
  }
  int status; CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status)); int code=WEXITSTATUS(status); CHECK(code==0 || code==77);
  db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db);
  pdb_result r={0}; CHECK(!pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e));
  int n=r.nrows==1 && r.cells[0].type==PDB_T_INT ? (int)r.cells[0].v.i : -1; pdb_result_free(&r);
  CHECK(n==1 || n==3); if(code==0) CHECK(n==3); CHECK(!pdb_verify(db,&e));
  pdb_close(db); db=NULL; unlink(path); unlink(wal); count++;
  if(code==0) { completed=1; break; }
  continue;
fail: if(db)pdb_close(db); unlink(path); unlink(wal); return 1;
 }
 if(!completed) { fputs("too many crash boundaries\n",stderr); return 1; }
 printf("WAL process crash: %d before/after syscall boundaries plus successful commit\n",count-1); return 0;
}
