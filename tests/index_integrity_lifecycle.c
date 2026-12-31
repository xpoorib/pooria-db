#include "../src/database/pdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"line %d: %s (%s)\n",__LINE__,#x,e.msg);goto fail;}}while(0)
int main(void){char path[]="/tmp/pdb-index-life-XXXXXX",dst[]="/tmp/pdb-index-backup-XXXXXX",wal[128],dw[128];int fd=mkstemp(path),fd2=mkstemp(dst);if(fd<0||fd2<0)return 1;close(fd);close(fd2);unlink(path);unlink(dst);snprintf(wal,sizeof(wal),"%s-wal",path);snprintf(dw,sizeof(dw),"%s-wal",dst);pdb_error e={0};pdb_db *db=pdb_create(path,1024,&e);CHECK(db);
 CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, v Int); CREATE INDEX iv ON t (v); INSERT INTO t VALUES (1, 10); INSERT INTO t VALUES (2, 20); INSERT INTO t VALUES (3, 7);",&e));CHECK(!pdb_verify(db,&e));
 CHECK(!pdb_exec(db,"UPDATE t SET v = 30 WHERE id = 1; DELETE FROM t WHERE id = 2;",&e));CHECK(!pdb_verify(db,&e));CHECK(!pdb_begin(db,&e));CHECK(!pdb_exec(db,"UPDATE t SET v = 40 WHERE id = 1; INSERT INTO t VALUES (4, 40);",&e));CHECK(!pdb_rollback(db,&e));CHECK(!pdb_verify(db,&e));pdb_close(db);db=NULL;
 pid_t pid=fork();CHECK(pid>=0);if(!pid){pdb_error ce={0};pdb_db *d=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&ce);if(!d||pdb_exec(d,"INSERT INTO t VALUES (5, 50);",&ce)||pdb_begin(d,&ce)||pdb_exec(d,"INSERT INTO t VALUES (6, 60);",&ce))_exit(1);_exit(0);}
 int status;CHECK(waitpid(pid,&status,0)==pid&&WIFEXITED(status)&&!WEXITSTATUS(status));db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(db);CHECK(!pdb_verify(db,&e));pdb_result r={0};CHECK(!pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e));int ok=r.nrows==1&&r.cells[0].v.i==3;pdb_result_free(&r);CHECK(ok);pdb_close(db);db=NULL;
 CHECK(!pdb_backup(path,dst,&e));db=pdb_open(dst,PDB_OPEN_READ,&e);CHECK(db);CHECK(!pdb_verify(db,&e));pdb_close(db);unlink(path);unlink(wal);unlink(dst);unlink(dw);puts("index integrity lifecycle: insert/update/delete/rollback/crash/reopen/read-only backup passed");return 0;
fail:if(db)pdb_close(db);unlink(path);unlink(wal);unlink(dst);unlink(dw);return 1;}
