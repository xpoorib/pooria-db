#include "../src/database/pdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %s:%d: %s (%s)\n",__FILE__,__LINE__,#x,e.msg); goto fail; } } while (0)
int main(void) {
  char path[]="/tmp/pdb-pk-XXXXXX", wal[128];
  int fd=mkstemp(path); if(fd<0) return 1; close(fd); unlink(path);
  snprintf(wal,sizeof(wal),"%s-wal",path);
  pdb_error e={0}; pdb_db *db=pdb_create(path,0,&e); CHECK(db);
  CHECK(pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, name Text); INSERT INTO t VALUES (1, 'first');",&e)==0);
  CHECK(pdb_exec(db,"INSERT INTO t VALUES (1, 'duplicate');",&e)!=0);
  CHECK(pdb_begin(db,&e)==0); CHECK(pdb_rollback(db,&e)==0);
  CHECK(pdb_exec(db,"INSERT INTO t VALUES (1, 'duplicate after rollback');",&e)!=0);
  pdb_close(db); db=NULL;
  db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db);
  CHECK(pdb_exec(db,"INSERT INTO t VALUES (1, 'duplicate after reopen');",&e)!=0);
  pdb_result r={0}; CHECK(pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e)==0);
  int good=r.nrows==1 && r.cells[0].type==PDB_T_INT && r.cells[0].v.i==1;
  pdb_result_free(&r); CHECK(good);
  CHECK(pdb_exec(db,"DELETE FROM t WHERE id = 1;",&e)==0);
  CHECK(pdb_exec(db,"INSERT INTO t VALUES (1, 'reinsert');",&e)==0);
  CHECK(pdb_exec(db,"INSERT INTO t VALUES (1, 'duplicate again');",&e)!=0);
  pdb_close(db); db=NULL;
  db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db);
  CHECK(pdb_exec(db,"INSERT INTO t VALUES (1, 'duplicate after second reopen');",&e)!=0);
  CHECK(pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e)==0);
  good=r.nrows==1 && r.cells[0].type==PDB_T_INT && r.cells[0].v.i==1;
  pdb_result_free(&r); CHECK(good);
  pdb_close(db); unlink(path); unlink(wal); puts("primary key: duplicates rejected after rollback and reopen"); return 0;
fail: if(db) pdb_close(db); unlink(path); unlink(wal); return 1;
}
