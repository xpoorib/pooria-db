#include "../src/database/pdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, #x, err.msg); return 1; } } while (0)
int main(void) {
  char path[] = "/tmp/pdb-recovery-XXXXXX", wal[128];
  int fd = mkstemp(path); if (fd < 0) return 1; close(fd);
  snprintf(wal, sizeof(wal), "%s-wal", path);
  pdb_error err = {0};
  pdb_db *db = pdb_open(path, PDB_OPEN_READ | PDB_OPEN_WRITE | PDB_OPEN_CREATE, &err);
  CHECK(db != NULL);
  CHECK(pdb_exec(db, "CREATE TABLE t (id Int PRIMARY KEY);", &err) == 0);
  pdb_close(db);
  pid_t pid = fork(); CHECK(pid >= 0);
  if (pid == 0) {
    pdb_error e = {0};
    pdb_db *d = pdb_open(path, PDB_OPEN_READ | PDB_OPEN_WRITE, &e);
    if (!d || pdb_exec(d, "INSERT INTO t VALUES (1);", &e) ||
        pdb_begin(d, &e) || pdb_exec(d, "INSERT INTO t VALUES (2);", &e)) _exit(1);
    _exit(0); /* committed WAL survives; uncommitted transaction does not */
  }
  int status; CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  db = pdb_open(path, PDB_OPEN_READ | PDB_OPEN_WRITE, &err); CHECK(db != NULL);
  pdb_result r = {0};
  CHECK(pdb_query(db, "SELECT COUNT(*) FROM t;", &r, &err) == 0);
  CHECK(r.nrows == 1 && r.cells[0].type == PDB_T_INT && r.cells[0].v.i == 1);
  pdb_result_free(&r); CHECK(pdb_verify(db, &err) == 0);
  pdb_close(db);
  /* Simulate a crash after whole page frames, but before the final commit
     frame reaches disk. None of that transaction may be replayed. */
  unsigned char before[4096], after[4096];
  fd = open(path, O_RDONLY); CHECK(fd >= 0);
  CHECK(read(fd, before, sizeof(before)) == sizeof(before)); close(fd);
  pid = fork(); CHECK(pid >= 0);
  if (pid == 0) {
    pdb_error e = {0};
    pdb_db *d = pdb_open(path, PDB_OPEN_READ | PDB_OPEN_WRITE, &e);
    if (!d || pdb_exec(d, "INSERT INTO t VALUES (3);", &e)) _exit(1);
    _exit(0);
  }
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  struct stat st; CHECK(stat(wal, &st) == 0);
  CHECK(st.st_size >= 32 + 2 * (24 + 4096));
  CHECK(truncate(wal, st.st_size - (24 + 4096)) == 0);
  db = pdb_open(path, PDB_OPEN_READ | PDB_OPEN_WRITE, &err); CHECK(db != NULL);
  fd = open(path, O_RDONLY); CHECK(fd >= 0);
  CHECK(read(fd, after, sizeof(after)) == sizeof(after)); close(fd);
  CHECK(memcmp(before, after, sizeof(before)) == 0);
  memset(&r, 0, sizeof(r));
  CHECK(pdb_query(db, "SELECT COUNT(*) FROM t;", &r, &err) == 0);
  CHECK(r.nrows == 1 && r.cells[0].type == PDB_T_INT && r.cells[0].v.i == 1);
  pdb_result_free(&r); CHECK(pdb_verify(db, &err) == 0);
  pdb_close(db); unlink(path); unlink(wal);
  puts("recovery: committed row recovered; uncommitted row discarded");
  return 0;
}
