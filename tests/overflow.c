#include "../src/database/pdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)){fprintf(stderr,"FAIL %d %s (%s)\n",__LINE__,#x,e.msg); goto fail;} } while(0)
int main(void) {
 char path[]="/tmp/pdb-overflow-XXXXXX",wal[128]; int fd=mkstemp(path); if(fd<0)return 1; close(fd); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path);
 pdb_error e={0}; pdb_db *db=pdb_create(path,4096,&e); CHECK(db);
 CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY, v Text);",&e));
 char text[9001]; for(int i=0;i<9000;i++) text[i]=(char)('A'+(i/113)%26); text[9000]=0;
 pdb_value p[2]={pdb_int(1),pdb_text_borrowed(text,9000)};
 CHECK(!pdb_exec_params(db,"INSERT INTO t VALUES (?, ?);",p,2,&e));
 for(int i=0;i<2;i++) { pdb_result r={0}; CHECK(!pdb_query(db,"SELECT v FROM t;",&r,&e));
   int ok=r.nrows==1 && r.cells[0].type==PDB_T_TEXT && r.cells[0].v.t.len==9000 && !memcmp(r.cells[0].v.t.data,text,9000); pdb_result_free(&r); CHECK(ok);
   if(!i) { pdb_close(db); db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db); }
 }
 CHECK(!pdb_verify(db,&e));
 pdb_close(db); unlink(path); unlink(wal); puts("overflow: large text survives roundtrip and reopen"); return 0;
fail: if(db)pdb_close(db); unlink(path); unlink(wal); return 1;
}
