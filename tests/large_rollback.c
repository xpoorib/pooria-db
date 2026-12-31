#include "../src/database/internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL line %d: %s (%s)\n",__LINE__,#x,e.msg); goto fail; } } while (0)
int main(void) {
 char path[]="/tmp/pdb-rollback-XXXXXX", wal[128]; int fd=mkstemp(path); if(fd<0)return 1; close(fd); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path);
 pdb_error e={0}; pdb_db *db=pdb_create(path,1024,&e); CHECK(db);
 CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, v Text);",&e));
 CHECK(!pdb_begin(db,&e)); char text[2200]; memset(text,'x',sizeof(text));
 for(int i=0;i<6000;i++) { pdb_value p[2]={pdb_int(i+1),pdb_text_borrowed(text,sizeof(text))}; CHECK(!pdb_exec_params(db,"INSERT INTO t VALUES (?, ?);",p,2,&e)); }
 pdb_pvec dirty; CHECK(!pdb_dirty_pages(db,&dirty)); int dirty_count=dirty.n; free(dirty.items); CHECK(dirty_count > PDB_CACHE_MAX_PAGES);
 CHECK(!pdb_rollback(db,&e)); CHECK(!pdb_exec(db,"INSERT INTO t VALUES (1, 'kept');",&e));
 pdb_close(db); db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db);
 pdb_result r={0}; CHECK(!pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e));
 int ok=r.nrows==1 && r.cells[0].type==PDB_T_INT && r.cells[0].v.i==1; pdb_result_free(&r); CHECK(ok);
 CHECK(!pdb_verify(db,&e)); pdb_close(db); unlink(path); unlink(wal); puts("large rollback: over 8192 dirty pages discarded and reopen verified"); return 0;
fail: if(db)pdb_close(db); unlink(path); unlink(wal); return 1;
}
