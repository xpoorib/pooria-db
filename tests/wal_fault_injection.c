/* GNU ld --wrap fault injection: deterministic syscall/allocation failures. */
#include "../src/database/internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>

static int mode, target_fd, state;
ssize_t __real_pwrite(int, const void *, size_t, off_t);
int __real_fsync(int);
void *__real_malloc(size_t);
ssize_t __wrap_pwrite(int fd, const void *buf, size_t n, off_t off) {
  if (mode == 4 && fd == target_fd) { state = 1; return 0; }
  if (mode == 1 && fd == target_fd) {
    if (!state++) return __real_pwrite(fd, buf, n > 25 ? 25 : n, off);
    errno = EIO; return -1;
  }
  return __real_pwrite(fd, buf, n, off);
}
int __wrap_fsync(int fd) {
  if (fd == target_fd && mode == 2) { state = 1; errno = EIO; return -1; }
  int rc = __real_fsync(fd);
  if (fd == target_fd && mode == 3 && rc == 0) state = 1;
  return rc;
}
void *__wrap_malloc(size_t n) {
  if (mode == 3 && state == 1 && n == sizeof(pdb_ovl)) { state = 2; errno = ENOMEM; return NULL; }
  return __real_malloc(n);
}
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "mode %d line %d: %s (%s)\n", test, __LINE__, #x, e.msg); goto fail; } } while (0)
static int run(int test) {
  char path[]="/tmp/pdb-inject-XXXXXX", wal[128];
  int fd=mkstemp(path); if(fd<0) return 1; close(fd); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path);
  pdb_error e={0}; pdb_db *db=pdb_create(path,4096,&e); CHECK(db);
  CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY); INSERT INTO t VALUES (1);",&e));
  CHECK(!pdb_checkpoint(db,&e)); CHECK(!pdb_begin(db,&e)); CHECK(!pdb_exec(db,"INSERT INTO t VALUES (2);",&e));
  target_fd=db->wal_fd; state=0; mode=test;
  int rc=pdb_commit(db,&e); mode=0; CHECK(rc!=0 && state && db->wal_failed);
  CHECK(pdb_checkpoint(db,&e)!=0); CHECK(pdb_exec(db,"INSERT INTO t VALUES (3);",&e)!=0);
  pdb_close(db); db=NULL;
  db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db);
  pdb_result r={0}; CHECK(!pdb_query(db,"SELECT COUNT(*) FROM t;",&r,&e));
  int ok=r.nrows==1 && r.cells[0].type==PDB_T_INT && r.cells[0].v.i==(test==1 ? 1 : 2); pdb_result_free(&r); CHECK(ok);
  CHECK(!pdb_verify(db,&e)); pdb_close(db); unlink(path); unlink(wal); return 0;
fail: mode=0; if(db)pdb_close(db); unlink(path); unlink(wal); return 1;
}
static int zero_checkpoint(void) {
  int test=4; char path[]="/tmp/pdb-zero-XXXXXX",wal[128];
  int fd=mkstemp(path); if(fd<0)return 1; close(fd); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path);
  pdb_error e={0}; pdb_db *db=pdb_create(path,4096,&e); CHECK(db);
  CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY); INSERT INTO t VALUES (1);",&e));
  target_fd=db->fd; mode=4; state=0;
  int rc=pdb_checkpoint(db,&e); mode=0; CHECK(rc!=0 && state);
  pdb_close(db); db=NULL; db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(db); CHECK(!pdb_verify(db,&e));
  pdb_close(db); unlink(path); unlink(wal); return 0;
fail: mode=0; if(db)pdb_close(db); unlink(path); unlink(wal); return 1;
}
int main(void) {
  for(int i=1;i<=3;i++) if(run(i)) return 1;
  if(zero_checkpoint()) return 1;
  puts("WAL fault injection: partial write, fsync, allocation and zero checkpoint write handled"); return 0;
}
