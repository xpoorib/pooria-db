#include "../src/database/pdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %s:%d: %s (%s)\n",__FILE__,__LINE__,#x,e.msg); goto fail; } } while (0)
static unsigned rnd=0x934f2a1u;
static unsigned next(void) { rnd^=rnd<<13; rnd^=rnd>>17; rnd^=rnd<<5; return rnd; }
static int scalar(pdb_db *db,const char *sql,int64_t *v,pdb_error *e) {
  pdb_result r={0}; if(pdb_query(db,sql,&r,e)) return -1;
  int ok=r.nrows==1 && r.ncols==1 && r.cells[0].type==PDB_T_INT;
  if(ok) *v=r.cells[0].v.i;
  pdb_result_free(&r); return ok?0:-1;
}
int main(void) {
  char path[]="/tmp/pdb-index-XXXXXX", wal[128], sql[512];
  int fd=mkstemp(path); if(fd<0) return 1; close(fd); unlink(path);
  snprintf(wal,sizeof(wal),"%s-wal",path); pdb_error e={0};
  pdb_db *db=pdb_create(path,0,&e); CHECK(db);
  CHECK(pdb_exec(db,"CREATE TABLE a (id Int PRIMARY KEY, v Int); CREATE TABLE b (id Int PRIMARY KEY, v Int); CREATE INDEX av ON a (v); BEGIN;",&e)==0);
  for(int i=0;i<600;i++) { int value=(int)(next()%31); snprintf(sql,sizeof(sql),"INSERT INTO a VALUES (%d,%d); INSERT INTO b VALUES (%d,%d);",i,value,i,value); CHECK(pdb_exec(db,sql,&e)==0); }
  CHECK(pdb_commit(db,&e)==0);
  for(int i=0;i<160;i++) { int id=(int)(next()%600),v=(int)(next()%31); snprintf(sql,sizeof(sql),"UPDATE a SET v = %d WHERE id = %d; UPDATE b SET v = %d WHERE id = %d;",v,id,v,id); CHECK(pdb_exec(db,sql,&e)==0); }
  for(int i=0;i<60;i++) { int id=(int)(next()%600); snprintf(sql,sizeof(sql),"DELETE FROM a WHERE id = %d; DELETE FROM b WHERE id = %d;",id,id); if (pdb_exec(db,sql,&e)!=0) { fprintf(stderr,"delete iteration %d: %s\n", i, sql); CHECK(0); } }
  for(int pass=0;pass<2;pass++) {
    for(int i=0;i<80;i++) {
      int lo=(int)(next()%31),hi=lo+(int)(next()%12); int64_t a,b;
      snprintf(sql,sizeof(sql),"SELECT COUNT(*) FROM a WHERE v >= %d AND v < %d;",lo,hi); CHECK(scalar(db,sql,&a,&e)==0);
      snprintf(sql,sizeof(sql),"SELECT COUNT(*) FROM b WHERE v >= %d AND v < %d;",lo,hi); CHECK(scalar(db,sql,&b,&e)==0); CHECK(a==b);
    }
    if(!pass) { pdb_close(db); db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db); }
  }
  CHECK(pdb_verify(db,&e)==0); pdb_close(db); unlink(path); unlink(wal); puts("index property: 160 indexed range counts match table scans across reopen"); return 0;
fail: if(db) pdb_close(db); unlink(path); unlink(wal); return 1;
}
