/* A semantic index inconsistency gives an incomplete query result; after
 * pdb_verify fails, the handle must refuse further queries and writes. */
#include "../src/database/internal.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define CHECK(x) do{if(!(x)){fprintf(stderr,"line %d: %s (%s)\n",__LINE__,#x,e.msg);goto fail;}}while(0)
static void put_byte(int fd, off_t off, uint8_t v){if(pwrite(fd,&v,1,off)!=1)_exit(9);}
int main(void){char path[]="/tmp/pdb-vgate-XXXXXX",wal[128];int fd=mkstemp(path);if(fd<0)return 1;close(fd);unlink(path);snprintf(wal,sizeof(wal),"%s-wal",path);pdb_error e={0};pdb_db *db=NULL;int raw=-1;db=pdb_create(path,4096,&e);CHECK(db);CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, v Int); CREATE INDEX iv ON t (v); INSERT INTO t VALUES (1, 10);",&e));CHECK(!pdb_checkpoint(db,&e));pdb_index *ix=pdb_schema_index(db,"iv");CHECK(ix);uint32_t root=ix->root;uint8_t *pg=pdb_page_get(db,root);CHECK(pg);uint8_t *cell=pdb_cell_at(pg,0);off_t at=(off_t)root*4096+(off_t)(cell+2+pdb_rd16(cell)+5-pg);pdb_close(db);db=NULL;
 raw=open(path,O_RDWR);CHECK(raw>=0);put_byte(raw,at,PDB_IDX_DEAD);db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(db);pdb_result r={0};CHECK(!pdb_query(db,"SELECT * FROM t WHERE v = 10;",&r,&e));int empty=r.nrows==0;pdb_result_free(&r);CHECK(empty);
 CHECK(pdb_verify(db,&e)!=0&&e.code==PDB_ERR_CORRUPT);
 CHECK(pdb_query(db,"SELECT * FROM t WHERE v = 10;",&r,&e)!=0&&e.code==PDB_ERR_CORRUPT);pdb_result_free(&r);
 CHECK(pdb_exec(db,"INSERT INTO t VALUES (2, 20);",&e)!=0&&e.code==PDB_ERR_CORRUPT);
 const char *cols[]={"id","v"};pdb_value vals[2]={pdb_int(3),pdb_int(30)};int64_t rid;CHECK(pdb_insert_row(db,"t",cols,vals,2,&rid,&e)!=0&&e.code==PDB_ERR_CORRUPT);
 CHECK(pdb_begin(db,&e)!=0&&e.code==PDB_ERR_CORRUPT);
 char **names=NULL;int n=0;CHECK(pdb_table_names(db,&names,&n,&e)!=0&&e.code==PDB_ERR_CORRUPT);
 CHECK(pdb_columns(db,"t",&r,&e)!=0&&e.code==PDB_ERR_CORRUPT);pdb_result_free(&r);
 uint8_t *fixed=pdb_page_get(db,root);CHECK(fixed);fixed[at-(off_t)root*4096]=0;pdb_page_dirty(db,root);close(raw);raw=-1;CHECK(!pdb_verify(db,&e));CHECK(!pdb_query(db,"SELECT * FROM t WHERE v = 10;",&r,&e));int found=r.nrows==1;pdb_result_free(&r);CHECK(found);pdb_close(db);db=NULL;unlink(path);unlink(wal);puts("verify gate: failed validation blocks all queries and writes until re-verified");return 0;
fail:if(raw>=0)close(raw);if(db)pdb_close(db);unlink(path);unlink(wal);return 1;}
