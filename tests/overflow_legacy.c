#include "../src/database/internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"FAIL %d: %s (%s)\n",__LINE__,#x,e.msg); goto fail; } } while(0)
int main(void) {
 char path[]="/tmp/pdb-oldoverflow-XXXXXX",wal[128]; int fd=mkstemp(path); if(fd<0)return 1; close(fd); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path);
 pdb_error e={0}; pdb_db *db=pdb_create(path,4096,&e); CHECK(db); CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, v Text);",&e));
 char text[2000]; for(int i=0;i<2000;i++)text[i]=(char)('A'+(i/113)%26); pdb_value p[2]={pdb_int(1),pdb_text_borrowed(text,2000)};
 CHECK(!pdb_exec_params(db,"INSERT INTO t VALUES (?, ?);",p,2,&e));
 CHECK(!pdb_begin(db,&e)); pdb_table *t=pdb_schema_table(db,"t"); CHECK(t);
 uint8_t key[8]; pdb_rowid_key(1,key); pdb_cursor cur; int found=0;
 CHECK(!pdb_bt_find(db,t->root,key,8,pdb_rowid_cmp,NULL,&cur,&found) && found);
 uint8_t *leaf=pdb_page_get(db,cur.leaf); CHECK(leaf); uint8_t *cell=pdb_cell_at(leaf,cur.slot);
 pdb_buf full; pdb_buf_init(&full); CHECK(!pdb_bt_read_payload(db,cell,&full)); CHECK(full.len<db->page_size-8);
 uint8_t *meta=cell+2+pdb_rd16(cell); CHECK(meta[0]==2); uint32_t page_no=pdb_rd32(meta+5);
 uint8_t *page=pdb_page_get(db,page_no); CHECK(page); memcpy(page+8,full.data,full.len); pdb_buf_free(&full);
 meta[0]=1; pdb_page_dirty(db,page_no); pdb_page_dirty(db,cur.leaf); CHECK(!pdb_commit(db,&e));
 pdb_close(db); db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db);
 pdb_result r={0}; CHECK(!pdb_query(db,"SELECT v FROM t;",&r,&e)); int ok=r.nrows==1 && r.cells[0].type==PDB_T_TEXT && r.cells[0].v.t.len==2000 && !memcmp(r.cells[0].v.t.data,text,2000); pdb_result_free(&r); CHECK(ok);
 pdb_close(db); unlink(path); unlink(wal); puts("overflow: legacy duplicated-prefix page layout recovered"); return 0;
fail: if(db)pdb_close(db); unlink(path); unlink(wal); return 1;
}
