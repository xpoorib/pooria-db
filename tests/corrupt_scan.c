#include "../src/database/internal.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"line %d: %s (%s)\n",__LINE__,#x,e.msg);goto fail;}}while(0)
int main(void){char path[]="/tmp/pdb-scan-XXXXXX",wal[128];int fd=mkstemp(path);if(fd<0)return 1;close(fd);unlink(path);snprintf(wal,sizeof(wal),"%s-wal",path);pdb_error e={0};pdb_db *db=pdb_create(path,1024,&e);CHECK(db);CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY);",&e));CHECK(!pdb_begin(db,&e));for(int i=1;i<=160;i++){pdb_value v=pdb_int(i);CHECK(!pdb_exec_params(db,"INSERT INTO t VALUES (?);",&v,1,&e));}CHECK(!pdb_commit(db,&e));pdb_table *t=pdb_schema_table(db,"t");CHECK(t);pdb_cursor cur;CHECK(!pdb_bt_cursor_open(db,t->root,NULL,0,pdb_rowid_cmp,NULL,&cur));uint8_t *pg=pdb_page_get(db,cur.leaf);CHECK(pg);uint32_t first=cur.leaf, last=first, next=pdb_rd32(pg+PDB_BT_NEXT);CHECK(next);
 for(unsigned guard=0;guard<db->page_count;guard++){pg=pdb_page_get(db,last);CHECK(pg);uint32_t n=pdb_rd32(pg+PDB_BT_NEXT);if(!n)break;last=n;CHECK(guard+1<db->page_count);}pdb_close(db);db=NULL;
 fd=open(path,O_RDWR);CHECK(fd>=0);unsigned char bad[2]={0xff,0xff},original[2];CHECK(pread(fd,original,2,(off_t)next*1024+PDB_BT_DIR)==2);CHECK(pwrite(fd,bad,2,(off_t)next*1024+PDB_BT_DIR)==2);close(fd);db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(db);pdb_result r={0};CHECK(pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e)!=0&&e.code==PDB_ERR_CORRUPT);pdb_result_free(&r);pdb_close(db);db=NULL;
 fd=open(path,O_RDWR);CHECK(fd>=0);CHECK(pwrite(fd,original,2,(off_t)next*1024+PDB_BT_DIR)==2);uint8_t link[4];pdb_wr32(link,first);CHECK(pwrite(fd,link,4,(off_t)last*1024+PDB_BT_NEXT)==4);close(fd);
 db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(db);pdb_result cycle={0};int rc=pdb_query(db,"SELECT COUNT(*) FROM t;",&cycle,&e);pdb_result_free(&cycle);CHECK(rc!=0&&e.code==PDB_ERR_CORRUPT);pdb_close(db);db=NULL;
 fd=open(path,O_RDWR);CHECK(fd>=0);pdb_wr32(link,0);CHECK(pwrite(fd,link,4,(off_t)last*1024+PDB_BT_NEXT)==4);uint8_t zero[2]={0,0};CHECK(pwrite(fd,zero,2,(off_t)first*1024+12)==2);close(fd);
 db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(db);pdb_result malformed={0};rc=pdb_query(db,"SELECT COUNT(*) FROM t;",&malformed,&e);pdb_result_free(&malformed);CHECK(rc!=0&&e.code==PDB_ERR_CORRUPT);CHECK(pdb_verify(db,&e)!=0&&e.code==PDB_ERR_CORRUPT);pdb_close(db);db=NULL;unlink(path);unlink(wal);puts("corruption: later leaf, cyclic chain and bad content offset rejected");return 0;
fail:if(db)pdb_close(db);unlink(path);unlink(wal);return 1;}
