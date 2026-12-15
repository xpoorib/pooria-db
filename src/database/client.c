/* client.c — TCP client for the PooriaDB server (see docs/07-server.md). */

#include "pdb.h"
#include "internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct pdb_client {
  int fd;
};

static int c_send(int fd, const void *buf, int n) {
  int off = 0;
  const char *p = (const char *)buf;
  while (off < n) {
    ssize_t w = send(fd, p + off, (size_t)(n - off), MSG_NOSIGNAL);
    if (w <= 0) return -1;
    off += (int)w;
  }
  return 0;
}

static int c_recv_line(int fd, char *buf, int cap) {
  int n = 0;
  while (n < cap - 1) {
    char c;
    ssize_t r = recv(fd, &c, 1, 0);
    if (r <= 0) return -1;
    if (c == '\n') break;
    if (c == '\r') continue;
    buf[n++] = c;
  }
  buf[n] = 0;
  return n;
}

static int c_recv_n(int fd, char *buf, int n) {
  int off = 0;
  while (off < n) {
    ssize_t r = recv(fd, buf + off, (size_t)(n - off), 0);
    if (r <= 0) return -1;
    off += (int)r;
  }
  return 0;
}

/* parse "ERR <code> <msg>" */
static int parse_err(const char *line, pdb_error *err) {
  int code = 0;
  if (sscanf(line, "ERR %d", &code) != 1) code = PDB_ERR_IO;
  const char *sp = strchr(line, ' ');
  if (sp) sp = strchr(sp + 1, ' ');
  pdb_err_set(err, code, "%s", sp ? sp + 1 : "server error");
  return -1;
}

pdb_client *pdb_client_connect(const char *host, int port, pdb_error *err) {
  if (!host || port <= 0) {
    pdb_err_set(err, PDB_ERR_ARG, "bad client arguments");
    return NULL;
  }
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    pdb_err_set(err, PDB_ERR_IO, "socket: %s", strerror(errno));
    return NULL;
  }
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons((uint16_t)port);
  if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
    pdb_err_set(err, PDB_ERR_ARG, "bad host address: %s", host);
    close(fd);
    return NULL;
  }
  if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
    pdb_err_set(err, PDB_ERR_IO, "connect %s:%d: %s", host, port,
                strerror(errno));
    close(fd);
    return NULL;
  }
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  pdb_client *c = (pdb_client *)malloc(sizeof(pdb_client));
  if (!c) {
    close(fd);
    pdb_err_set(err, PDB_ERR_IO, "out of memory");
    return NULL;
  }
  c->fd = fd;
  return c;
}

int pdb_client_auth(pdb_client *c, const char *user, const char *pass,
                    pdb_error *err) {
  if (!c || !user || !pass) {
    pdb_err_set(err, PDB_ERR_ARG, "bad arguments");
    return -1;
  }
  char req[600];
  snprintf(req, sizeof(req), "AUTH %s %s\n", user, pass);
  if (c_send(c->fd, req, (int)strlen(req)) != 0) {
    pdb_err_set(err, PDB_ERR_IO, "send failed");
    return -1;
  }
  char line[1024];
  if (c_recv_line(c->fd, line, sizeof(line)) < 0) {
    pdb_err_set(err, PDB_ERR_IO, "connection closed");
    return -1;
  }
  if (strcmp(line, "OK") == 0) return 0;
  return parse_err(line, err);
}

int pdb_client_exec(pdb_client *c, const char *sql, pdb_result *out,
                    pdb_error *err) {
  if (!c || !sql || !out) {
    pdb_err_set(err, PDB_ERR_ARG, "bad arguments");
    return -1;
  }
  memset(out, 0, sizeof(*out));
  int len = (int)strlen(sql);
  char hdr[64];
  snprintf(hdr, sizeof(hdr), "SQL %d\n", len);
  if (c_send(c->fd, hdr, (int)strlen(hdr)) != 0 ||
      c_send(c->fd, sql, len) != 0) {
    pdb_err_set(err, PDB_ERR_IO, "send failed");
    return -1;
  }
  char line[1024];
  if (c_recv_line(c->fd, line, sizeof(line)) < 0) {
    pdb_err_set(err, PDB_ERR_IO, "connection closed");
    return -1;
  }
  if (strncmp(line, "ERR", 3) == 0) return parse_err(line, err);
  int nrows = 0, ncols = 0;
  if (sscanf(line, "OK %d %d", &nrows, &ncols) != 2) {
    pdb_err_set(err, PDB_ERR_IO, "bad response: %s", line);
    return -1;
  }
  out->nrows = nrows;
  out->ncols = ncols;
  out->colnames = (char **)calloc((size_t)(ncols ? ncols : 1), sizeof(char *));
  out->cells = (pdb_value *)calloc((size_t)(nrows && ncols
                                            ? nrows * ncols : 1),
                                   sizeof(pdb_value));
  if (!out->colnames || !out->cells) {
    pdb_err_set(err, PDB_ERR_IO, "out of memory");
    pdb_result_free(out);
    return -1;
  }
  for (int i = 0; i < ncols; i++) {
    if (c_recv_line(c->fd, line, sizeof(line)) < 0) goto closed;
    int nl = 0;
    if (sscanf(line, "N %d", &nl) != 1 || nl < 0 || nl > 4095) {
      pdb_err_set(err, PDB_ERR_IO, "bad column header");
      pdb_result_free(out);
      return -1;
    }
    /* name bytes follow "N <len> " on the same line */
    const char *p = strchr(line, ' ');
    if (p) p = strchr(p + 1, ' ');
    out->colnames[i] = pdb_strndup(p ? p + 1 : "", (size_t)nl);
  }
  for (int r = 0; r < nrows; r++) {
    for (int cc = 0; cc < ncols; cc++) {
      if (c_recv_line(c->fd, line, sizeof(line)) < 0) goto closed;
      pdb_value *v = &out->cells[r * ncols + cc];
      *v = pdb_nil();
      if (line[0] == 'Z') continue;
      if (line[0] == 'B') { *v = pdb_bool(line[2] == '1'); continue; }
      if (line[0] == 'I') {
        *v = pdb_int(strtoll(line + 2, NULL, 10));
        continue;
      }
      if (line[0] == 'F') { *v = pdb_num(strtod(line + 2, NULL)); continue; }
      if (line[0] == 'T') {
        int tl = atoi(line + 2);
        if (tl < 0 || tl > 64 * 1024 * 1024) {
          pdb_err_set(err, PDB_ERR_IO, "bad text length");
          pdb_result_free(out);
          return -1;
        }
        char *buf = (char *)malloc((size_t)tl + 1);
        if (!buf) {
          pdb_err_set(err, PDB_ERR_IO, "out of memory");
          pdb_result_free(out);
          return -1;
        }
        if (tl && c_recv_n(c->fd, buf, tl) != 0) {
          free(buf);
          goto closed;
        }
        /* trailing newline after payload */
        if (c_recv_line(c->fd, line, 8) < 0) { free(buf); goto closed; }
        buf[tl] = 0;
        v->type = PDB_T_TEXT;
        v->owned = 1;
        v->v.t.data = buf;
        v->v.t.len = tl;
        continue;
      }
      pdb_err_set(err, PDB_ERR_IO, "bad cell tag: %s", line);
      pdb_result_free(out);
      return -1;
    }
  }
  return 0;

closed:
  pdb_err_set(err, PDB_ERR_IO, "connection closed");
  pdb_result_free(out);
  return -1;
}

void pdb_client_close(pdb_client *c) {
  if (!c) return;
  if (c->fd >= 0) {
    const char *q = "QUIT\n";
    send(c->fd, q, 5, MSG_NOSIGNAL);
    close(c->fd);
  }
  free(c);
}
