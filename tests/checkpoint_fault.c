#include "../src/database/internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
static int mode,mainfd,walfd,hit;
ssize_t __real_pwrite(int,const void *,size_t,off_t);
int __real_fsync(int);
int __real_ftruncate(int,off_t);
ssize_t __wrap_pwrite(int fd,const void *p,size_t n,off_t o){if(mode==1&&fd==mainfd){hit=1;errno=ENOSPC;return -1;}return __real_pwrite(fd,p,n,o);}
int __wrap_fsync(int fd){if((mode==2&&fd==mainfd)||(mode==4&&fd==walfd)){hit=1;errno=EIO;return -1;}return __real_fsync(fd);}
int __wrap_ftruncate(int fd,off_t n){if(mode==3&&fd==walfd){hit=1;errno=EIO;return -1;}return __real_ftruncate(fd,n);}
#define CHECK(x) do{if(!(x)){fprintf(stderr,"mode %d line %d: %s (%s)\n",test,__LINE__,#x,e.msg);goto fail;}}while(0)
int main(void){for(int test=1;test<=4;test++){
 char path[]="/tmp/pdb-cfault-XXXXXX",wal[128];int fd=mkstemp(path);if(fd<0)return 1;close(fd);unlink(path);snprintf(wal,sizeof(wal),"%s-wal",path);pdb_error e={0};pdb_db *db=pdb_create(path,4096,&e);CHECK(db);CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY); INSERT INTO t VALUES (1);",&e));pdb_close(db);db=NULL;
 pid_t pid=fork();CHECK(pid>=0);if(!pid){pdb_error ce={0};pdb_db *d=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&ce);if(!d||pdb_exec(d,"INSERT INTO t VALUES (2);",&ce))_exit(2);mainfd=d->fd;walfd=d->wal_fd;mode=test;hit=0;int rc=pdb_checkpoint(d,&ce);if(!hit||!rc||ce.code!=PDB_ERR_IO)_exit(3);_exit(0);}
 int status;CHECK(waitpid(pid,&status,0)==pid&&WIFEXITED(status)&&!WEXITSTATUS(status));
 for(int pass=0;pass<2;pass++){db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(db);pdb_result r={0};CHECK(!pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e));int ok=r.nrows==1&&r.cells[0].v.i==2;pdb_result_free(&r);CHECK(ok);CHECK(!pdb_verify(db,&e));pdb_close(db);db=NULL;}
 unlink(path);unlink(wal);continue;
fail:if(db)pdb_close(db);unlink(path);unlink(wal);return 1;
 }puts("checkpoint faults: ENOSPC, database fsync, WAL truncate and WAL fsync reported; recovery verified");return 0;}
