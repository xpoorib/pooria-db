#include "../src/database/internal.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)){fprintf(stderr,"FAIL %d: %s (%s)\n",__LINE__,#x,e.msg); goto fail;} } while(0)
int main(void) {
 char path[]="/tmp/pdb-cell-XXXXXX",wal[128]; int fd=mkstemp(path); if(fd<0)return 1; close(fd); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path);
 pdb_error e={0}; pdb_db *db=pdb_create(path,4096,&e); CHECK(db); CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY); INSERT INTO t VALUES (1);",&e));
 pdb_table *t=pdb_schema_table(db,"t"); CHECK(t && t->root); uint32_t root=t->root; pdb_close(db); db=NULL;
 fd=open(path,O_RDWR); CHECK(fd>=0); unsigned char bad[2]={0xff,0xff}; CHECK(pwrite(fd,bad,2,(off_t)root*4096+PDB_BT_DIR)==2); close(fd);
 db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db); pdb_result result={0}; CHECK(pdb_query(db,"SELECT * FROM t;",&result,&e)!=0 && e.code==PDB_ERR_CORRUPT); pdb_result_free(&result); CHECK(pdb_verify(db,&e)!=0 && e.code==PDB_ERR_CORRUPT);
 pdb_close(db); unlink(path); unlink(wal); puts("corruption: invalid B-tree cell offset rejected by query and verifier"); return 0;
fail: if(db)pdb_close(db); unlink(path); unlink(wal); return 1;
}
