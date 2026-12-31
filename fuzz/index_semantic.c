/* Reproducible semantic mutations of a live index; not coverage-guided. */
#include "../src/database/internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define CHECK(x) do{if(!(x)){fprintf(stderr,"semantic mutation %d line %d: %s (%s)\n",i,__LINE__,#x,e.msg);goto fail;}}while(0)
int main(void){int i=-1;char path[]="/tmp/pdb-sem-fuzz-XXXXXX",wal[128];int fd=mkstemp(path);if(fd<0)return 1;close(fd);unlink(path);snprintf(wal,sizeof(wal),"%s-wal",path);pdb_error e={0};pdb_db *db=pdb_create(path,4096,&e);CHECK(db);CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, v Int); CREATE INDEX iv ON t (v); INSERT INTO t VALUES (1, 10);",&e));CHECK(!pdb_checkpoint(db,&e));CHECK(!pdb_verify(db,&e));pdb_index *ix=pdb_schema_index(db,"iv");CHECK(ix);uint8_t *page=pdb_page_get(db,ix->root);CHECK(page&&pdb_cell_count(page)==1);uint8_t *cell=pdb_cell_at(page,0);CHECK(pdb_rd16(cell)==17);uint8_t *key=cell+2,*pay=key+22;uint8_t origkey[17],origpay[9];memcpy(origkey,key,17);memcpy(origpay,pay,9);
 unsigned state=0x504442;for(i=0;i<120;i++){state^=state<<13;state^=state>>17;state^=state<<5;memcpy(key,origkey,17);memcpy(pay,origpay,9);uint64_t wrong=2+(state%100000);switch(i%4){case 0:pay[0]=PDB_IDX_DEAD;break;case 1:pdb_wr64(pay+1,wrong);break;case 2:key[8]^=(uint8_t)(1+(state%255));break;default:pdb_wr64(key+9,wrong);pdb_wr64(pay+1,wrong);}CHECK(pdb_verify(db,&e)!=0&&e.code==PDB_ERR_CORRUPT);}
 memcpy(key,origkey,17);memcpy(pay,origpay,9);CHECK(!pdb_verify(db,&e));pdb_close(db);unlink(path);unlink(wal);puts("semantic index mutations: 120 inconsistencies rejected");return 0;
fail:if(db)pdb_close(db);unlink(path);unlink(wal);return 1;}
