/* server.c — TCP server: accept loop, per-connection threads, AUTH with
 * role-based permissions, line-oriented protocol (see docs/07-server.md).
 *
 * The engine handle is not internally synchronized, so the server holds
 * one global mutex around every statement. An explicit transaction holds
 * the mutex from successful BEGIN until COMMIT/ROLLBACK (or a statement
 * error, which the engine turns into a rollback) — statements from other
 * connections block (timed) until then. This yields serializable
 * cross-connection behavior; see docs/05-transactions.md for limits.
 */

#include "pdb.h"
#include "internal.h"
#include "query.h"

#include <stdatomic.h>
#include <stdarg.h>
#include <time.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define PDB_SRV_BACKLOG 16
#define PDB_SRV_LOCK_MS 5000
#define PDB_SRV_MAX_CONNECTIONS 64
#define PDB_SRV_IO_TIMEOUT_SECONDS 30

struct pdb_server {
  pdb_db *db;
  int lfd;
  int port;
  _Atomic int stopping;
  pthread_mutex_t lock;      /* serializes engine access          */
  pthread_mutex_t tlock;     /* protects conns[]                  */
  pthread_cond_t tcond;
  struct Conn *conns;
  int nconns;
  int nusers;                /* snapshot at create time           */
};

typedef struct Conn {
  struct Conn *next;
  pdb_server *srv;
  int fd;
  int authed;
  int role;
  int lock_held;             /* global engine lock owned by conn  */
} Conn;

/* ---- wire helpers ----------------------------------------------------------- */

static int send_str(int fd, const char *s) {
  size_t n = strlen(s);
  size_t off = 0;
  while (off < n) {
    ssize_t w = send(fd, s + off, n - off, MSG_NOSIGNAL);
    if (w <= 0) return -1;
    off += (size_t)w;
  }
  return 0;
}

static int send_fmt(int fd, const char *fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  return send_str(fd, buf);
}

/* read one '\n'-terminated line (without the newline), max cap-1 */
static int recv_line(int fd, char *buf, int cap) {
  int n = 0;
  for (;;) {
    char c;
    ssize_t r = recv(fd, &c, 1, 0);
    if (r <= 0) return -1;
    if (c == '\n') break;
    if (c == '\r') continue;
    if (c == '\0' || n == cap - 1) return -1;
    buf[n++] = c;
  }
  buf[n] = 0;
  return n;
}

static int recv_n(int fd, char *buf, int n) {
  int off = 0;
  while (off < n) {
    ssize_t r = recv(fd, buf + off, (size_t)(n - off), 0);
    if (r <= 0) return -1;
    off += (int)r;
  }
  return 0;
}

static void send_err(int fd, const pdb_error *e) {
  char msg[600];
  /* single line, escape newlines */
  snprintf(msg, sizeof(msg), "%s", e->msg[0] ? e->msg : "error");
  for (char *p = msg; *p; p++)
    if (*p == '\n' || *p == '\r') *p = ' ';
  send_fmt(fd, "ERR %d %s\n", e->code, msg);
}

/* ---- auth --------------------------------------------------------------------- */

static int check_password(const pdb_user *u, const char *pass) {
  unsigned char h[32];
  size_t plen = strlen(pass);
  unsigned char *tmp = (unsigned char *)malloc(16 + plen);
  if (!tmp) return 0;
  memcpy(tmp, u->salt, 16);
  memcpy(tmp + 16, pass, plen);
  pdb_sha256(tmp, 16 + plen, h);
  for (int i = 1; i < 1000; i++) pdb_sha256(h, 32, h);
  free(tmp);
  return memcmp(h, u->hash, 32) == 0;
}

/* ---- result encoding ------------------------------------------------------------ */

static int send_result(int fd, pdb_result *r) {
  if (send_fmt(fd, "OK %d %d\n", r->nrows, r->ncols) != 0) return -1;
  for (int c = 0; c < r->ncols; c++) {
    const char *nm = r->colnames[c] ? r->colnames[c] : "";
    if (send_fmt(fd, "N %d ", (int)strlen(nm)) != 0) return -1;
    if (send_str(fd, nm) != 0) return -1;
    if (send_str(fd, "\n") != 0) return -1;
  }
  for (int i = 0; i < r->nrows * r->ncols; i++) {
    pdb_value *v = &r->cells[i];
    switch (v->type) {
      case PDB_T_NIL:
        if (send_str(fd, "Z\n") != 0) return -1;
        break;
      case PDB_T_BOOL:
        if (send_fmt(fd, "B %d\n", v->v.b ? 1 : 0) != 0) return -1;
        break;
      case PDB_T_INT:
        if (send_fmt(fd, "I %lld\n", (long long)v->v.i) != 0) return -1;
        break;
      case PDB_T_NUM: {
        char nb[64];
        snprintf(nb, sizeof(nb), "%.17g", v->v.n);
        if (send_fmt(fd, "F %s\n", nb) != 0) return -1;
        break;
      }
      case PDB_T_TEXT:
        if (send_fmt(fd, "T %d\n", v->v.t.len) != 0) return -1;
        {
          int off = 0;
          while (off < v->v.t.len) {
            ssize_t w = send(fd, v->v.t.data + off,
                             (size_t)(v->v.t.len - off), MSG_NOSIGNAL);
            if (w <= 0) return -1;
            off += (int)w;
          }
        }
        if (send_str(fd, "\n") != 0) return -1;
        break;
      default:
        if (send_str(fd, "Z\n") != 0) return -1;
    }
  }
  return 0;
}

/* ---- lock helpers ---------------------------------------------------------------- */

static int conn_lock(Conn *c) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += PDB_SRV_LOCK_MS / 1000;
  ts.tv_nsec += (PDB_SRV_LOCK_MS % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  int rc = pthread_mutex_timedlock(&c->srv->lock, &ts);
  if (rc == 0) c->lock_held = 1;
  return rc;
}

static void conn_unlock(Conn *c) {
  if (c->lock_held) {
    c->lock_held = 0;
    pthread_mutex_unlock(&c->srv->lock);
  }
}

/* ---- statement handling ------------------------------------------------------------- */

static int needed_role(int kind) {
  switch (kind) {
    case PDB_ST_SELECT: return PDB_ROLE_READ;
    case PDB_ST_MODIFY:
    case PDB_ST_TX:     return PDB_ROLE_WRITE;
    case PDB_ST_DDL:    return PDB_ROLE_ADMIN;
    default:            return PDB_ROLE_ADMIN;
  }
}

static void handle_sql(Conn *c, const char *sql, int len) {
  (void)len;
  pdb_error err;
  pdb_err_clear(&err);

  if (!c->authed) {
    pdb_err_set(&err, PDB_ERR_AUTH, "authentication required");
    send_err(c->fd, &err);
    return;
  }

  /* classify for permissions */
  Node **stmts = NULL;
  int count = 0;
  if (pdb_sql_parse(sql, &stmts, &count, &err) != 0 || count != 1) {
    if (stmts) pdb_ast_free(stmts, count);
    if (err.code == 0) pdb_err_set(&err, PDB_ERR_SYNTAX, "bad statement");
    send_err(c->fd, &err);
    return;
  }
  int kind = pdb_stmt_kind(stmts[0]);
  int is_begin = stmts[0]->kind == S_BEGIN;
  int is_txend = stmts[0]->kind == S_COMMIT || stmts[0]->kind == S_ROLLBACK;
  pdb_ast_free(stmts, count);

  if (c->role < needed_role(kind)) {
    pdb_err_set(&err, PDB_ERR_PERM, "permission denied for this statement");
    send_err(c->fd, &err);
    return;
  }

  /* acquire the engine lock (already held when inside an explicit tx) */
  int locked_here = 0;
  if (!c->lock_held) {
    if (conn_lock(c) != 0) {
      pdb_err_set(&err, PDB_ERR_BUSY, "server busy (transaction in progress)");
      send_err(c->fd, &err);
      return;
    }
    locked_here = 1;
  }

  pdb_result r;
  memset(&r, 0, sizeof(r));
  int rc = pdb_sql_run(c->srv->db, sql, NULL, 0, &r, &err);

  if (rc != 0) {
    send_err(c->fd, &err);
  } else {
    send_result(c->fd, &r);
  }
  pdb_result_free(&r);

  /* lock lifetime: hold across an open explicit tx; release otherwise */
  if (is_txend) {
    conn_unlock(c);
  } else if (locked_here) {
    if (!(is_begin && pdb_in_transaction(c->srv->db))) conn_unlock(c);
    /* BEGIN succeeded: keep lock_held until COMMIT/ROLLBACK/error */
  }
  /* error inside explicit tx: engine rolled it back -> release */
  if (c->lock_held && !pdb_in_transaction(c->srv->db)) conn_unlock(c);
}

/* ---- connection thread ---------------------------------------------------------------- */

static void *conn_main(void *arg) {
  Conn *c = (Conn *)arg;
  pdb_server *srv = c->srv;
  char line[4096];

  while (!srv->stopping) {
    int n = recv_line(c->fd, line, sizeof(line));
    if (n < 0) break;
    if (n == 0) continue;
    if (strncmp(line, "PING", 4) == 0) {
      if (send_str(c->fd, "PONG\n") != 0) break;
    } else if (strncmp(line, "QUIT", 4) == 0) {
      send_str(c->fd, "BYE\n");
      break;
    } else if (strncmp(line, "AUTH ", 5) == 0) {
      pdb_error err;
      pdb_err_clear(&err);
      if (c->lock_held) {
        pdb_err_set(&err, PDB_ERR_TX, "cannot authenticate during a transaction");
        send_err(c->fd, &err);
        continue;
      }
      c->authed = 0;
      c->role = 0;
      char user[256], pass[256], extra;
      if (sscanf(line + 5, "%255s %255s %c", user, pass, &extra) != 2) {
        pdb_err_set(&err, PDB_ERR_AUTH, "invalid credentials");
        send_err(c->fd, &err);
        continue;
      }
      int already_locked = c->lock_held;
      if (already_locked || !conn_lock(c)) {
        pdb_user *u = pdb_schema_user(srv->db, user);
        int ok = u && check_password(u, pass);
        int role = u ? u->role : 0;
        if (!already_locked) conn_unlock(c);
        if (ok) {
          c->authed = 1;
          c->role = role;
          send_str(c->fd, "OK\n");
        } else {
          pdb_err_set(&err, PDB_ERR_AUTH, "invalid credentials");
          send_err(c->fd, &err);
        }
      } else {
        pdb_err_set(&err, PDB_ERR_BUSY, "server busy");
        send_err(c->fd, &err);
      }
    } else if (strncmp(line, "SQL ", 4) == 0) {
      char *end = NULL;
      errno = 0;
      long parsed_len = strtol(line + 4, &end, 10);
      if (errno || end == line + 4 || *end || parsed_len < 1 ||
          parsed_len > 8 * 1024 * 1024) {
        pdb_error err;
        pdb_err_set(&err, PDB_ERR_ARG, "bad request length");
        send_err(c->fd, &err);
        break;
      }
      int len = (int)parsed_len;
      char *sql = (char *)malloc((size_t)len + 1);
      if (!sql) break;
      if (recv_n(c->fd, sql, len) != 0) { free(sql); break; }
      sql[len] = 0;
      if (memchr(sql, 0, (size_t)len)) {
        free(sql);
        break;
      }
      handle_sql(c, sql, len);
      free(sql);
    } else {
      pdb_error err;
      pdb_err_set(&err, PDB_ERR_ARG, "unknown command");
      send_err(c->fd, &err);
    }
  }
  if (c->lock_held && pdb_in_transaction(srv->db))
    pdb_rollback(srv->db, NULL);
  conn_unlock(c);
  pthread_mutex_lock(&srv->tlock);
  Conn **link = &srv->conns;
  while (*link && *link != c) link = &(*link)->next;
  if (*link) *link = c->next;
  close(c->fd);
  free(c);
  srv->nconns--;
  if (srv->nconns == 0) pthread_cond_broadcast(&srv->tcond);
  pthread_mutex_unlock(&srv->tlock);
  return NULL;
}

/* ---- public API --------------------------------------------------------------------- */

pdb_server *pdb_server_create(pdb_db *db, const char *host, int port,
                              pdb_error *err) {
  if (!db || port <= 0 || port > 65535) {
    pdb_err_set(err, PDB_ERR_ARG, "bad server arguments");
    return NULL;
  }
  /* The protocol transmits passwords without transport protection.  Do not
   * listen, even on loopback, until authenticated encryption is available. */
  pdb_err_set(err, PDB_ERR_PERM, "TCP server disabled: secure transport unavailable");
  return NULL;
  if (pdb_catalog_count_users(db) == 0) {
    pdb_err_set(err, PDB_ERR_AUTH, "server requires at least one configured user");
    return NULL;
  }
  struct in_addr requested;
  const char *bind_host = host && host[0] ? host : "127.0.0.1";
  if (inet_pton(AF_INET, bind_host, &requested) != 1 ||
      (ntohl(requested.s_addr) >> 24) != 127) {
    pdb_err_set(err, PDB_ERR_PERM, "server permits only IPv4 loopback addresses");
    return NULL;
  }
  pdb_server *s = (pdb_server *)calloc(1, sizeof(pdb_server));
  if (!s) { pdb_err_set(err, PDB_ERR_IO, "out of memory"); return NULL; }
  s->db = db;
  s->port = port;
  s->lfd = -1;
  pthread_mutex_init(&s->lock, NULL);
  pthread_mutex_init(&s->tlock, NULL);
  pthread_cond_init(&s->tcond, NULL);

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) goto fail;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons((uint16_t)port);
  sa.sin_addr = requested;
  if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) goto fail;
  if (listen(fd, PDB_SRV_BACKLOG) != 0) goto fail;
  s->lfd = fd;
  s->nusers = pdb_catalog_count_users(db);
  return s;

fail:
  pdb_err_set(err, PDB_ERR_IO, "cannot bind %s:%d: %s",
              host ? host : "0.0.0.0", port, strerror(errno));
  if (fd >= 0) close(fd);
  pthread_mutex_destroy(&s->lock);
  pthread_mutex_destroy(&s->tlock);
  pthread_cond_destroy(&s->tcond);
  free(s);
  return NULL;
}

int pdb_server_run(pdb_server *srv, pdb_error *err) {
  if (!srv) return -1;
  while (!srv->stopping) {
    struct sockaddr_in ca;
    socklen_t cl = sizeof(ca);
    int cfd = accept(srv->lfd, (struct sockaddr *)&ca, &cl);
    if (cfd < 0) {
      if (srv->stopping) break;
      if (errno == EINTR) continue;
      pdb_err_set(err, PDB_ERR_IO, "accept failed: %s", strerror(errno));
      return -1;
    }
    int one = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    Conn *c = (Conn *)calloc(1, sizeof(Conn));
    if (!c) { close(cfd); continue; }
    c->srv = srv;
    c->fd = cfd;
    c->authed = 0;
    c->role = 0;
    struct timeval timeout = {PDB_SRV_IO_TIMEOUT_SECONDS, 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    pthread_mutex_lock(&srv->tlock);
    if (srv->stopping || srv->nconns >= PDB_SRV_MAX_CONNECTIONS) {
      int stopping = srv->stopping;
      pthread_mutex_unlock(&srv->tlock);
      close(cfd);
      free(c);
      if (stopping) break;
      continue;
    }
    pthread_t th;
    c->next = srv->conns;
    srv->conns = c;
    srv->nconns++;
    if (pthread_create(&th, NULL, conn_main, c) != 0) {
      srv->conns = c->next;
      srv->nconns--;
      pthread_mutex_unlock(&srv->tlock);
      close(cfd);
      free(c);
      continue;
    }
    pthread_mutex_unlock(&srv->tlock);
    pthread_detach(th);
  }
  return 0;
}

void pdb_server_stop(pdb_server *srv) {
  if (!srv || srv->stopping) return;
  srv->stopping = 1;
  if (srv->lfd >= 0) {
    shutdown(srv->lfd, SHUT_RDWR);
    close(srv->lfd);
    srv->lfd = -1;
  }
  /* wait for in-flight connections */
  pthread_mutex_lock(&srv->tlock);
  for (Conn *c = srv->conns; c; c = c->next)
    shutdown(c->fd, SHUT_RDWR);
  while (srv->nconns > 0) pthread_cond_wait(&srv->tcond, &srv->tlock);
  pthread_mutex_unlock(&srv->tlock);
}

void pdb_server_destroy(pdb_server *srv) {
  if (!srv) return;
  pdb_server_stop(srv);
  pthread_mutex_destroy(&srv->lock);
  pthread_mutex_destroy(&srv->tlock);
  pthread_cond_destroy(&srv->tcond);
  free(srv);
}
