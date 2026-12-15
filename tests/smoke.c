/* smoke.c — end-to-end sanity checks for the SQL engine */
#include "../src/database/pdb.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int failures = 0;
static int checks = 0;

#define CHECK(cond, msg) do { \
  checks++; \
  if (!(cond)) { failures++; fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
} while (0)

static pdb_value V(int64_t i) { return pdb_int(i); }

static void expect_rows(pdb_db *db, const char *sql, int nrows, const char *what) {
  pdb_result r;
  pdb_error err;
  memset(&err, 0, sizeof(err));
  int rc = pdb_query(db, sql, &r, &err);
  if (rc != 0) {
    failures++; checks++;
    fprintf(stderr, "FAIL: %s -> error: %s (sql: %s)\n", what, err.msg, sql);
    return;
  }
  checks++;
  if (r.nrows != nrows) {
    failures++;
    fprintf(stderr, "FAIL: %s -> got %d rows, want %d (sql: %s)\n",
            what, r.nrows, nrows, sql);
  }
  pdb_result_free(&r);
}

static void expect_scalar(pdb_db *db, const char *sql, int64_t want,
                          const char *what) {
  pdb_result r;
  pdb_error err;
  memset(&err, 0, sizeof(err));
  int rc = pdb_query(db, sql, &r, &err);
  if (rc != 0) {
    failures++; checks++;
    fprintf(stderr, "FAIL: %s -> error: %s (sql: %s)\n", what, err.msg, sql);
    return;
  }
  checks++;
  if (r.nrows != 1 || r.ncols < 1) {
    failures++;
    fprintf(stderr, "FAIL: %s -> %d rows (sql: %s)\n", what, r.nrows, sql);
  } else if (r.cells[0].type != PDB_T_INT || r.cells[0].v.i != want) {
    failures++;
    fprintf(stderr, "FAIL: %s -> got type %d (sql: %s)\n",
            what, r.cells[0].type, sql);
  }
  pdb_result_free(&r);
}

static void expect_err(pdb_db *db, const char *sql, const char *what) {
  pdb_result r;
  pdb_error err;
  memset(&err, 0, sizeof(err));
  int rc = pdb_query(db, sql, &r, &err);
  checks++;
  if (rc == 0) {
    failures++;
    fprintf(stderr, "FAIL: %s -> expected error (sql: %s)\n", what, sql);
    pdb_result_free(&r);
  }
}

int main(void) {
  const char *path = "/tmp/pdb_smoke.pdb";
  remove(path);
  char wal[256];
  snprintf(wal, sizeof(wal), "%s-wal", path);
  remove(wal);

  pdb_error err;
  memset(&err, 0, sizeof(err));

  pdb_db *db = pdb_create(path, 4096, &err);
  CHECK(db != NULL, "create db");
  if (!db) { fprintf(stderr, "create: %s\n", err.msg); return 1; }

  /* DDL */
  CHECK(pdb_exec(db, "CREATE TABLE users (id Int PRIMARY KEY, name Text NOT NULL, age Int, active Bool DEFAULT true);", &err) == 0, "create users");
  CHECK(pdb_exec(db, "CREATE TABLE orders (id Int PRIMARY KEY, uid Int, total Num, FOREIGN KEY (uid) REFERENCES users(id));", &err) == 0, "create orders");
  CHECK(pdb_exec(db, "CREATE INDEX idx_age ON users (age);", &err) == 0, "create index");

  /* INSERT */
  CHECK(pdb_exec(db, "INSERT INTO users (id, name, age) VALUES (1, 'alice', 30), (2, 'bob', 25), (3, 'carol', 35), (4, 'dave', 25);", &err) == 0, "insert users");
  CHECK(pdb_exec(db, "INSERT INTO orders (id, uid, total) VALUES (100, 1, 9.5), (101, 2, 3.25), (102, 1, 7.0);", &err) == 0, "insert orders");

  /* basic select */
  expect_rows(db, "SELECT * FROM users;", 4, "select all");
  expect_scalar(db, "SELECT COUNT(*) FROM users;", 4, "count");
  expect_scalar(db, "SELECT SUM(age) FROM users;", 115, "sum");
  /* AVG returns Num */
  {
    pdb_result r;
    pdb_error e2;
    memset(&e2, 0, sizeof(e2));
    int rc = pdb_query(db, "SELECT AVG(age) FROM users;", &r, &e2);
    checks++;
    if (rc != 0 || r.nrows != 1 || r.cells[0].type != PDB_T_NUM ||
        r.cells[0].v.n < 28.74 || r.cells[0].v.n > 28.76) {
      failures++;
      fprintf(stderr, "FAIL: avg (rc=%d)\n", rc);
    }
    if (rc == 0) pdb_result_free(&r);
  }
  expect_scalar(db, "SELECT MIN(age) FROM users;", 25, "min");
  expect_scalar(db, "SELECT MAX(age) FROM users;", 35, "max");

  /* where + index range */
  expect_rows(db, "SELECT name FROM users WHERE age = 25;", 2, "eq index");
  expect_rows(db, "SELECT name FROM users WHERE age > 25;", 2, "gt index");
  expect_rows(db, "SELECT name FROM users WHERE age >= 25 AND age < 35;", 3, "range index");
  expect_rows(db, "SELECT name FROM users WHERE name LIKE 'a%';", 1, "like");
  expect_rows(db, "SELECT name FROM users WHERE id IN (1, 3);", 2, "in");

  /* order/limit/offset */
  expect_scalar(db, "SELECT id FROM users ORDER BY age DESC, id ASC LIMIT 1 OFFSET 0;", 3, "order top");
  expect_scalar(db, "SELECT id FROM users ORDER BY age ASC, id ASC LIMIT 1 OFFSET 2;", 1, "order offset");

  /* group by */
  expect_rows(db, "SELECT age, COUNT(*) FROM users GROUP BY age;", 3, "group by");
  expect_rows(db, "SELECT age, COUNT(*) FROM users GROUP BY age HAVING COUNT(*) > 1;", 1, "having");
  expect_scalar(db, "SELECT COUNT(*) FROM users WHERE age = 25 GROUP BY age;", 2, "group count");

  /* joins */
  expect_rows(db, "SELECT users.name, orders.total FROM users JOIN orders ON users.id = orders.uid;", 3, "inner join");
  expect_rows(db, "SELECT users.name, orders.total FROM users LEFT JOIN orders ON users.id = orders.uid;", 5, "left join");
  expect_scalar(db, "SELECT COUNT(*) FROM users u JOIN orders o ON u.id = o.uid WHERE u.age > 20;", 3, "join+where");

  /* update */
  CHECK(pdb_exec(db, "UPDATE users SET age = age + 1 WHERE id = 1;", &err) == 0, "update");
  expect_scalar(db, "SELECT age FROM users WHERE id = 1;", 31, "updated value");
  CHECK(pdb_exec(db, "UPDATE users SET name = 'bobby' WHERE name = 'bob';", &err) == 0, "update text");

  /* delete */
  CHECK(pdb_exec(db, "DELETE FROM users WHERE id = 4;", &err) == 0, "delete");
  expect_scalar(db, "SELECT COUNT(*) FROM users;", 3, "after delete");
  expect_scalar(db, "SELECT COUNT(*) FROM users WHERE id = 4;", 0, "deleted gone");
  /* index still works after delete */
  expect_scalar(db, "SELECT COUNT(*) FROM users WHERE age = 25;", 1, "index after delete");

  /* reinsert + unique pk */
  expect_err(db, "INSERT INTO users (id, name) VALUES (1, 'dup');", "dup pk");
  expect_err(db, "INSERT INTO users (id) VALUES (9);", "not null");
  expect_err(db, "INSERT INTO orders (id, uid) VALUES (200, 999);", "fk missing parent");
  CHECK(pdb_exec(db, "INSERT INTO users (id, name) VALUES (4, 'dave2');", &err) == 0, "insert after delete");

  /* null handling */
  expect_scalar(db, "SELECT COUNT(age) FROM users WHERE id = 4;", 0, "count nulls");
  expect_rows(db, "SELECT name FROM users WHERE age IS NULL;", 1, "is null");
  expect_rows(db, "SELECT name FROM users WHERE age IS NOT NULL;", 3, "is not null");

  /* parameters */
  {
    pdb_result r;
    pdb_value p[1];
    p[0] = V(35);
    int rc = pdb_query_params(db, "SELECT name FROM users WHERE age = ?;", p, 1, &r, &err);
    CHECK(rc == 0, "param query");
    if (rc == 0) { CHECK(r.nrows == 1, "param rows"); pdb_result_free(&r); }
    else fprintf(stderr, "param: %s\n", err.msg);
  }

  /* transactions */
  CHECK(pdb_exec(db, "BEGIN;", &err) == 0, "begin");
  CHECK(pdb_exec(db, "INSERT INTO users (id, name) VALUES (10, 'tx');", &err) == 0, "tx insert");
  CHECK(pdb_exec(db, "ROLLBACK;", &err) == 0, "rollback");
  expect_scalar(db, "SELECT COUNT(*) FROM users WHERE id = 10;", 0, "rolled back");
  CHECK(pdb_exec(db, "BEGIN;", &err) == 0, "begin2");
  CHECK(pdb_exec(db, "INSERT INTO users (id, name) VALUES (11, 'tx2');", &err) == 0, "tx insert2");
  CHECK(pdb_exec(db, "COMMIT;", &err) == 0, "commit");
  expect_scalar(db, "SELECT COUNT(*) FROM users WHERE id = 11;", 1, "committed");

  /* statement error inside explicit tx rolls it back (documented) */
  CHECK(pdb_exec(db, "BEGIN;", &err) == 0, "begin3");
  CHECK(pdb_exec(db, "INSERT INTO users (id, name) VALUES (12, 'x');", &err) == 0, "tx insert3");
  CHECK(pdb_exec(db, "INSERT INTO nope (a) VALUES (1);", &err) != 0, "failing stmt");
  expect_scalar(db, "SELECT COUNT(*) FROM users WHERE id = 12;", 0, "explicit tx aborted");

  /* distinct (subqueries are not supported — parser rejects them) */
  expect_rows(db, "SELECT DISTINCT age FROM users;", 4, "distinct");
  expect_err(db, "SELECT COUNT(*) FROM (SELECT age FROM users);", "no subquery");

  /* vacuum + verify */
  if (pdb_exec(db, "VACUUM;", &err) != 0) { failures++; checks++; fprintf(stderr, "FAIL: vacuum: %s\n", err.msg); } else checks++;
  expect_scalar(db, "SELECT COUNT(*) FROM users;", 5, "after vacuum");

  /* close/reopen persistence */
  pdb_close(db);
  db = pdb_open(path, PDB_OPEN_READ | PDB_OPEN_WRITE, &err);
  CHECK(db != NULL, "reopen");
  if (db) {
    expect_scalar(db, "SELECT COUNT(*) FROM users;", 5, "persisted users");
    expect_scalar(db, "SELECT COUNT(*) FROM orders;", 3, "persisted orders");
    pdb_close(db);
  }

  printf("%d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
