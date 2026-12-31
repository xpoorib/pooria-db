#include "../src/database/internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define CHECK(x) do{if(!(x)){fprintf(stderr,"line %d: %s (%s)\n",__LINE__,#x,e.msg);goto fail;}}while(0)
int main(void){char path[]="/tmp/pdb-ix-integrity-XXXXXX",wal[128];int fd=mkstemp(path);if(fd<0)return 1;close(fd);unlink(path);snprintf(wal,sizeof(wal),"%s-wal",path);pdb_error e={0};pdb_db *db=pdb_create(path,4096,&e);CHECK(db);CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, v Int); CREATE INDEX iv ON t (v); INSERT INTO t VALUES (1, 10);",&e));CHECK(!pdb_checkpoint(db,&e));CHECK(!pdb_verify(db,&e));pdb_index *ix=pdb_schema_index(db,"iv");CHECK(ix);uint8_t *pg=pdb_page_get(db,ix->root);CHECK(pg&&pg[PDB_BT_TYPE]==PDB_PG_LEAF&&pdb_cell_count(pg)==1);uint8_t *cell=pdb_cell_at(pg,0);int kl=pdb_rd16(cell);CHECK(kl==17);uint8_t *key=cell+2;uint8_t *pay=key+kl+5;CHECK(pay[0]==0);uint8_t savedkey[17],savedpay[9];memcpy(savedkey,key,17);memcpy(savedpay,pay,9);
 for(int i=0;i<4;i++){memcpy(key,savedkey,17);memcpy(pay,savedpay,9);if(i==0)pay[0]=PDB_IDX_DEAD;else if(i==1)pdb_wr64(pay+1,99);else if(i==2)key[8]^=1;else {pdb_wr64(key+9,99);pdb_wr64(pay+1,99);}CHECK(pdb_verify(db,&e)!=0 && e.code==PDB_ERR_CORRUPT);}
 memcpy(key,savedkey,17);memcpy(pay,savedpay,9);CHECK(!pdb_verify(db,&e));
 int col=ix->cols[0];ix->cols[0]=999;CHECK(pdb_verify(db,&e)!=0 && e.code==PDB_ERR_CORRUPT);ix->cols[0]=col;
 char first=ix->table[0];ix->table[0]='z';CHECK(pdb_verify(db,&e)!=0 && e.code==PDB_ERR_CORRUPT);ix->table[0]=first;
 CHECK(!pdb_verify(db,&e));CHECK(!pdb_exec(db,"INSERT INTO t VALUES (2, 10);",&e));CHECK(!pdb_verify(db,&e));ix->unique=1;CHECK(pdb_verify(db,&e)!=0 && e.code==PDB_ERR_CORRUPT);ix->unique=0;CHECK(!pdb_verify(db,&e));pdb_close(db);unlink(path);unlink(wal);puts("index integrity: missing, stale, dangling, invalid metadata and duplicate unique entries rejected");return 0;
fail:if(db)pdb_close(db);unlink(path);unlink(wal);return 1;}
