#include "../src/database/pdb.h"
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <stdlib.h>

static pdb_server *g_srv;

static void *run_server(void *arg) { pdb_error e = {0}; return (void *)(long)pdb_server_run(arg, &e); }

int main(void) {
  char path[] = "/tmp/pdb-server-XXXXXX", wal[128];
  int temp = mkstemp(path); if (temp < 0) return 1;
  close(temp); unlink(path);
  snprintf(wal, sizeof(wal), "%s-wal", path);
  int sock = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr = {0}; addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr))) return 1;
  socklen_t addrlen = sizeof(addr);
  if (getsockname(sock, (struct sockaddr *)&addr, &addrlen)) return 1;
  int port = ntohs(addr.sin_port); close(sock);
  pdb_error err; memset(&err, 0, sizeof(err));
  pdb_db *db = pdb_create(path, 4096, &err);
  if (!db) { printf("create: %s\n", err.msg); return 1; }
  if (pdb_exec(db, "CREATE TABLE t (id Int PRIMARY KEY, v Text);", &err)) { printf("ddl: %s\n", err.msg); return 1; }
  /* Fail closed until TLS is implemented. Keep the legacy integration checks
   * below for a future secure transport; they must not run in this build. */
  pdb_server *disabled = pdb_server_create(db, "127.0.0.1", port, &err);
  if (!disabled && err.code == PDB_ERR_PERM) {
    pdb_close(db); unlink(path); unlink(wal);
    puts("server: plaintext transport disabled (legacy integration requires TLS)");
    return 0;
  }
  if (disabled) pdb_server_destroy(disabled);
  fprintf(stderr, "FAIL: insecure server must not start\n");
  return 1;
  pdb_server *bad = pdb_server_create(db, "127.0.0.1", port, &err);
  if (bad || err.code != PDB_ERR_AUTH) { fprintf(stderr, "FAIL: no-user server must be rejected\n"); if (bad) pdb_server_destroy(bad); return 1; }
  if (pdb_user_add(db, "alice", "secret", PDB_ROLE_ADMIN, &err)) { printf("user: %s\n", err.msg); return 1; }
  if (pdb_user_add(db, "bob", "pw", PDB_ROLE_READ, &err)) { printf("user2: %s\n", err.msg); return 1; }

  bad = pdb_server_create(db, "0.0.0.0", port, &err);
  if (bad || err.code != PDB_ERR_PERM) { fprintf(stderr, "FAIL: public bind must be rejected\n"); if (bad) pdb_server_destroy(bad); return 1; }
  bad = pdb_server_create(db, "192.0.2.1", port, &err);
  if (bad || err.code != PDB_ERR_PERM) { fprintf(stderr, "FAIL: non-loopback bind must be rejected\n"); if (bad) pdb_server_destroy(bad); return 1; }
  g_srv = pdb_server_create(db, NULL, port, &err);
  if (!g_srv) { printf("srv: %s\n", err.msg); return 1; }
  pthread_t runner;
  /* run() blocks; run it on a thread, do client work in main */
  pthread_create(&runner, NULL, run_server, g_srv);
  usleep(100000);

  int fails = 0;
  pdb_client *c = pdb_client_connect("127.0.0.1", port, &err);
  if (!c) { printf("connect: %s\n", err.msg); return 1; }

  /* unauthenticated exec must fail */
  pdb_result r;
  if (pdb_client_exec(c, "SELECT 1;", &r, &err) == 0) { printf("FAIL: unauth exec allowed\n"); fails++; pdb_result_free(&r); }
  else printf("ok: unauth rejected (%s)\n", err.msg);

  /* bad password */
  if (pdb_client_auth(c, "alice", "wrong", &err) == 0) { printf("FAIL: bad pass accepted\n"); fails++; }
  else printf("ok: bad pass rejected\n");

  /* good auth */
  if (pdb_client_auth(c, "alice", "secret", &err) != 0) { printf("FAIL: auth: %s\n", err.msg); fails++; }
  else printf("ok: alice authenticated\n");

  /* exec */
  if (pdb_client_exec(c, "INSERT INTO t VALUES (1, 'hello');", &r, &err) != 0) { printf("FAIL: insert: %s\n", err.msg); fails++; }
  else { printf("ok: insert (%lld)\n", (long long)r.cells[0].v.i); pdb_result_free(&r); }

  if (pdb_client_exec(c, "SELECT id, v FROM t;", &r, &err) != 0) { printf("FAIL: select: %s\n", err.msg); fails++; }
  else {
    if (r.nrows != 1 || r.cells[1].type != PDB_T_TEXT || strcmp(r.cells[1].v.t.data, "hello") != 0) {
      printf("FAIL: select result rows=%d\n", r.nrows); fails++;
    } else printf("ok: select roundtrip '%s'\n", r.cells[1].v.t.data);
    pdb_result_free(&r);
  }

  /* second connection: read-only user cannot write */
  pdb_client *c2 = pdb_client_connect("127.0.0.1", port, &err);
  if (!c2) { printf("connect2: %s\n", err.msg); return 1; }
  if (pdb_client_auth(c2, "bob", "pw", &err) != 0) { printf("FAIL: bob auth: %s\n", err.msg); fails++; }
  else {
    if (pdb_client_exec(c2, "DELETE FROM t;", &r, &err) == 0) { printf("FAIL: bob could delete\n"); fails++; pdb_result_free(&r); }
    else printf("ok: bob write denied (%s)\n", err.msg);
    if (pdb_client_exec(c2, "SELECT COUNT(*) FROM t;", &r, &err) != 0) { printf("FAIL: bob select: %s\n", err.msg); fails++; }
    else { printf("ok: bob can read (%lld)\n", (long long)r.cells[0].v.i); pdb_result_free(&r); }
    /* DDL denied for bob */
    if (pdb_client_exec(c2, "CREATE TABLE x (a Int);", &r, &err) == 0) { printf("FAIL: bob ddl\n"); fails++; pdb_result_free(&r); }
    else printf("ok: bob ddl denied\n");
  }
  /* A disconnected transaction must not leak its uncommitted writes. */
  if (pdb_client_exec(c, "BEGIN;", &r, &err) != 0) { printf("FAIL: begin: %s\n", err.msg); fails++; }
  else pdb_result_free(&r);
  if (pdb_client_auth(c, "bob", "pw", &err) == 0 || err.code != PDB_ERR_TX) { printf("FAIL: auth during transaction\n"); fails++; }
  if (pdb_client_exec(c, "INSERT INTO t VALUES (2, 'transient');", &r, &err) != 0) { printf("FAIL: tx insert: %s\n", err.msg); fails++; }
  else pdb_result_free(&r);
  pdb_client_close(c);
  c = NULL;
  if (pdb_client_exec(c2, "SELECT COUNT(*) FROM t;", &r, &err) != 0) { printf("FAIL: after disconnect: %s\n", err.msg); fails++; }
  else { if (r.cells[0].v.i != 1) { printf("FAIL: disconnect failed to rollback\n"); fails++; } pdb_result_free(&r); }
  pdb_client_close(c2);

  /* Invalid lengths must not be accepted as zero or truncated. */
  sock = socket(AF_INET, SOCK_STREAM, 0);
  addr.sin_port = htons((uint16_t)port);
  if (sock < 0 || connect(sock, (struct sockaddr *)&addr, sizeof(addr))) { printf("FAIL: raw connect\n"); fails++; }
  else {
    const char malformed[] = "SQL 9999999999999999999999999999\n";
    char reply[128] = {0};
    if (send(sock, malformed, sizeof(malformed)-1, 0) < 0 ||
        recv(sock, reply, sizeof(reply)-1, 0) <= 0 || strncmp(reply, "ERR ", 4)) {
      printf("FAIL: oversized SQL length accepted\n"); fails++;
    }
    close(sock);
  }
  /* Stopping must also wake an idle client. */
  c = pdb_client_connect("127.0.0.1", port, &err);
  if (!c) { printf("FAIL: idle client connect\n"); fails++; }
  pdb_server_stop(g_srv);
  pdb_client_close(c);
  pthread_join(runner, NULL);
  pdb_server_destroy(g_srv);
  pdb_close(db);
  unlink(path); unlink(wal);
  printf("%s\n", fails ? "SERVER TEST FAILURES" : "SERVER TEST OK");
  return fails ? 1 : 0;
}
