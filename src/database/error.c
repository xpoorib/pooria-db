/* error.c — error construction and propagation. */

#include "internal.h"

#include <stdarg.h>

void pdb_err_clear(pdb_error *e) {
  if (e) { e->code = PDB_OK; e->msg[0] = 0; }
}

void pdb_err_set(pdb_error *e, int code, const char *fmt, ...) {
  if (!e) return;
  e->code = code;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(e->msg, sizeof(e->msg), fmt, ap);
  va_end(ap);
}

int pdb_fail(pdb_db *db, pdb_error *out, int code, const char *fmt, ...) {
  va_list ap;
  char buf[512];
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (db) {
    db->last.code = code;
    snprintf(db->last.msg, sizeof(db->last.msg), "%s", buf);
  }
  if (out) {
    out->code = code;
    snprintf(out->msg, sizeof(out->msg), "%s", buf);
  }
  return -1;
}

const char *pdb_version(void) { return PDB_VERSION_STRING; }

const char *pdb_strerror(int code) {
  switch (code) {
    case PDB_OK: return "ok";
    case PDB_ERR_IO: return "I/O error";
    case PDB_ERR_CORRUPT: return "database corrupt";
    case PDB_ERR_NOTFOUND: return "not found";
    case PDB_ERR_EXISTS: return "already exists";
    case PDB_ERR_CONSTRAINT: return "constraint violation";
    case PDB_ERR_SYNTAX: return "SQL syntax error";
    case PDB_ERR_TYPE: return "type error";
    case PDB_ERR_TX: return "transaction error";
    case PDB_ERR_AUTH: return "authentication failed";
    case PDB_ERR_ARG: return "bad argument";
    case PDB_ERR_BUSY: return "database busy";
    case PDB_ERR_PERM: return "permission denied";
    default: return "unknown error";
  }
}

void pdb_last_error(const pdb_db *db, pdb_error *err) {
  if (!err) return;
  if (!db) { pdb_err_clear(err); return; }
  *err = db->last;
}

void pdb_error_clear(pdb_error *e) {
  if (!e) return;
  e->code = 0;
  e->msg[0] = 0;
}
