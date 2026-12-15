#include "../src/database/pdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(void) {
  char path[] = "/tmp/pdb-bench-XXXXXX", wal[128], sql[256];
  int fd = mkstemp(path); if (fd < 0) return 1; close(fd); unlink(path);
  snprintf(wal, sizeof(wal), "%s-wal", path);
  pdb_error e = {0}; pdb_db *db = pdb_create(path, 0, &e); if (!db) goto fail;
  if (pdb_exec(db, "CREATE TABLE t (id Int PRIMARY KEY, value Int); CREATE INDEX idx_value ON t (value);", &e)) goto fail;
  double start = now();
  if (pdb_begin(db, &e)) goto fail;
  for (int i=0; i<10000; i++) { snprintf(sql, sizeof(sql), "INSERT INTO t VALUES (%d,%d);", i, i % 1000); if (pdb_exec(db, sql, &e)) goto fail; }
  if (pdb_commit(db, &e)) goto fail;
  printf("10000 indexed inserts in one transaction: %.3f s\n", now()-start);
  start = now();
  for (int i=0; i<100; i++) { pdb_result r = {0}; snprintf(sql,sizeof(sql),"SELECT id FROM t WHERE value = %d;", i); if (pdb_query(db, sql, &r, &e)) goto fail; pdb_result_free(&r); }
  printf("100 indexed lookups: %.3f s\n", now()-start);
  start = now(); pdb_result r = {0};
  if (pdb_query(db,"SELECT COUNT(*) FROM t;", &r,&e)) goto fail;
  printf("full scan count (%lld rows): %.3f s\n", (long long)r.cells[0].v.i, now()-start);
  pdb_result_free(&r); pdb_close(db); unlink(path); unlink(wal); return 0;
fail: fprintf(stderr,"benchmark failed: %s\n",e.msg); if (db) pdb_close(db); unlink(path); unlink(wal); return 1;
}
