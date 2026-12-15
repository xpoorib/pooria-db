#include "../src/database/pdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %s:%d %s (%s)\n",__FILE__,__LINE__,#x,e.msg); return 1; } } while (0)
int main(void) {
  char src[]="/tmp/pdb-src-XXXXXX", dst[]="/tmp/pdb-dst-XXXXXX", wal[128];
  pdb_error e={0};
  int a=mkstemp(src), b=mkstemp(dst); CHECK(a>=0 && b>=0); close(a); close(b);
  unlink(src);
  pdb_db *db=pdb_create(src,0,&e); CHECK(db);
  CHECK(pdb_exec(db,"CREATE TABLE t (id Int); INSERT INTO t VALUES (42);",&e)==0);
  unlink(dst);
  CHECK(pdb_backup(src,dst,&e)!=0 && e.code==PDB_ERR_BUSY);
  b=creat(dst,0600); CHECK(b>=0); close(b);
  pdb_close(db);
  CHECK(pdb_backup(src,dst,&e)!=0); /* existing destination never overwritten */
  FILE *f=fopen(dst,"rb"); CHECK(f); CHECK(fgetc(f)==EOF); fclose(f);
  CHECK(pdb_backup(src,src,&e)!=0);
  unlink(dst);
  snprintf(wal,sizeof(wal),"%s-wal",dst); f=fopen(wal,"wb"); CHECK(f); fclose(f);
  CHECK(pdb_backup(src,dst,&e)!=0); unlink(wal);
  CHECK(pdb_backup(src,dst,&e)==0);
  db=pdb_open(dst,PDB_OPEN_READ,&e); CHECK(db);
  pdb_result r={0}; CHECK(pdb_query(db,"SELECT id FROM t;",&r,&e)==0);
  CHECK(r.nrows==1 && r.cells[0].type==PDB_T_INT && r.cells[0].v.i==42);
  pdb_result_free(&r); pdb_close(db);
  unlink(src); unlink(dst); snprintf(wal,sizeof(wal),"%s-wal",src); unlink(wal);
  puts("backup: destination protection and restored data verified"); return 0;
}
