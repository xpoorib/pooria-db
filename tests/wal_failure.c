#include "../src/database/internal.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"FAIL %d: %s (%s)\n",__LINE__,#x,e.msg); goto fail; } } while(0)
int main(void) {
 char path[]="/tmp/pdb-walfail-XXXXXX",wal[128]; int fd=mkstemp(path); if(fd<0)return 1; close(fd); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path);
 pdb_error e={0}; pdb_db *db=pdb_create(path,4096,&e); CHECK(db);
 CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY); INSERT INTO t VALUES (1);",&e));
 CHECK(!pdb_checkpoint(db,&e)); CHECK(!pdb_begin(db,&e)); CHECK(!pdb_exec(db,"INSERT INTO t VALUES (2);",&e));
 /* Replace the WAL descriptor with a read-only one to deterministically fail writes. */
 close(db->wal_fd); db->wal_fd=open(wal,O_RDONLY); CHECK(db->wal_fd>=0);
 CHECK(pdb_commit(db,&e)!=0); CHECK(db->wal_failed); CHECK(!pdb_in_transaction(db));
 CHECK(pdb_exec(db,"INSERT INTO t VALUES (3);",&e)!=0); pdb_result r={0}; CHECK(pdb_query(db,"SELECT * FROM t;",&r,&e)!=0);
 CHECK(pdb_checkpoint(db,&e)!=0); pdb_close(db);
 db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db);
 CHECK(!pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e)); int ok=r.nrows==1 && r.cells[0].v.i==1; pdb_result_free(&r); CHECK(ok);
 CHECK(!pdb_exec(db,"INSERT INTO t VALUES (3);",&e)); pdb_close(db); unlink(path); unlink(wal); puts("WAL failure: handle disabled, reopen recovers prior committed state"); return 0;
fail: if(db)pdb_close(db); unlink(path); unlink(wal); return 1;
}
