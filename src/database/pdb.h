#ifndef PDB_H
#define PDB_H
/* PooriaDB — a native database engine designed for POORIA.
 *
 * Public C11 API. The engine is embedded-first: a database is a single
 * .pdb file plus an optional -wal file. All statement execution goes
 * through the SQL engine (real lexer/parser/executor) or the convenience
 * row API.
 *
 * Thread model: a pdb_db handle is NOT thread-safe. Server mode wraps a
 * single handle in its own lock (see server.c). One writer process per
 * database file is assumed in embedded mode (documented limitation).
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PDB_VERSION_STRING "0.1.0"
#define PDB_FORMAT_VERSION 1
#define PDB_DEFAULT_PAGE_SIZE 4096u

/* ---- open flags ------------------------------------------------------- */
#define PDB_OPEN_READ    0x01
#define PDB_OPEN_WRITE   0x02
#define PDB_OPEN_CREATE  0x04

/* ---- error codes ------------------------------------------------------ */
enum {
  PDB_OK = 0,
  PDB_ERR_IO = 1,        /* OS I/O failure                     */
  PDB_ERR_CORRUPT = 2,   /* file failed an integrity check     */
  PDB_ERR_NOTFOUND = 3,  /* table / index / row / user missing */
  PDB_ERR_EXISTS = 4,    /* object already exists              */
  PDB_ERR_CONSTRAINT = 5,/* NOT NULL / UNIQUE / PK / FK check  */
  PDB_ERR_SYNTAX = 6,    /* SQL parse error                    */
  PDB_ERR_TYPE = 7,      /* type mismatch / bad value          */
  PDB_ERR_TX = 8,        /* transaction misuse                 */
  PDB_ERR_AUTH = 9,      /* authentication / permission        */
  PDB_ERR_ARG = 10,      /* bad API argument                   */
  PDB_ERR_BUSY = 11,     /* lock contention                    */
  PDB_ERR_PERM = 12      /* operation not permitted            */
};

typedef struct pdb_error {
  int code;              /* PDB_OK or PDB_ERR_* */
  char msg[512];
} pdb_error;

/* ---- values ----------------------------------------------------------- */
/* Runtime value used by the row API and parameter binding.
 * Text payloads are raw bytes (UTF-8 by convention). */
typedef enum {
  PDB_T_NIL = 0,
  PDB_T_BOOL = 1,
  PDB_T_INT = 2,
  PDB_T_NUM = 3,
  PDB_T_TEXT = 4
} pdb_type;

typedef struct pdb_value {
  uint8_t type;          /* pdb_type */
  uint8_t owned;         /* 1 when v.t.data must be freed by pdb_value_free */
  union {
    int b;
    int64_t i;
    double n;
    struct { char *data; int len; } t;
  } v;
} pdb_value;

pdb_value pdb_nil(void);
pdb_value pdb_bool(int b);
pdb_value pdb_int(int64_t i);
pdb_value pdb_num(double d);
pdb_value pdb_text(const char *s);                    /* owned copy          */
pdb_value pdb_text_len(const char *s, int len);       /* owned copy          */
pdb_value pdb_text_borrowed(const char *s, int len);  /* NOT owned           */
void      pdb_value_free(pdb_value *v);
pdb_value pdb_value_clone(const pdb_value *v);
int       pdb_value_equal(const pdb_value *a, const pdb_value *b);

/* ---- query results ---------------------------------------------------- */
/* Statement classification (also used for server-side permissions). */
enum {
  PDB_ST_SELECT = 0,   /* read-only                         */
  PDB_ST_MODIFY = 1,   /* INSERT / UPDATE / DELETE          */
  PDB_ST_DDL    = 2,   /* CREATE / DROP / VACUUM            */
  PDB_ST_TX     = 3,   /* BEGIN / COMMIT / ROLLBACK         */
  PDB_ST_OTHER  = 4
};

typedef struct pdb_result {
  int stmt_kind;        /* PDB_ST_* of the executed statement */
  int ncols;
  char **colnames;      /* ncols entries, owned                */
  int nrows;
  pdb_value *cells;     /* nrows * ncols, owned                */
} pdb_result;

void pdb_result_free(pdb_result *r);

/* ---- database handle -------------------------------------------------- */
typedef struct pdb_db pdb_db;

/* Create a new database file (fails if it exists). page_size must be a
 * power of two in [1024, 65536]; 0 selects PDB_DEFAULT_PAGE_SIZE. */
pdb_db *pdb_create(const char *path, unsigned page_size, pdb_error *err);

/* Open an existing database. flags: PDB_OPEN_READ | PDB_OPEN_WRITE |
 * PDB_OPEN_CREATE (create when missing). Takes an exclusive nonblocking
 * advisory file lock for the handle lifetime; competing cooperating opens
 * return PDB_ERR_BUSY. The handle itself is not thread-safe. */
pdb_db *pdb_open(const char *path, int flags, pdb_error *err);

/* Flush (checkpoint), close and free the handle. NULL is a no-op. */
void pdb_close(pdb_db *db);

/* ---- SQL execution ---------------------------------------------------- */
/* Execute one or more ';' separated statements. Results of non-SELECT
 * statements are discarded; for SELECT results use pdb_query. */
int pdb_exec(pdb_db *db, const char *sql, pdb_error *err);

/* Execute exactly one statement and return its rows (0 rows for
 * non-SELECT statements, with stmt_kind set). out must be zeroed by the
 * caller; it is freed with pdb_result_free. */
int pdb_query(pdb_db *db, const char *sql, pdb_result *out, pdb_error *err);

/* Parameterized variants: '?' placeholders bound positionally.
 * Extra parameters are an error; missing parameters are an error. */
int pdb_exec_params(pdb_db *db, const char *sql,
                    const pdb_value *params, int nparams, pdb_error *err);
int pdb_query_params(pdb_db *db, const char *sql,
                     const pdb_value *params, int nparams,
                     pdb_result *out, pdb_error *err);

/* ---- transactions ----------------------------------------------------- */
int pdb_begin(pdb_db *db, pdb_error *err);
int pdb_commit(pdb_db *db, pdb_error *err);
int pdb_rollback(pdb_db *db, pdb_error *err);
int pdb_in_transaction(const pdb_db *db);

/* Force a WAL checkpoint (applies committed frames to the main file). */
int pdb_checkpoint(pdb_db *db, pdb_error *err);

/* Rebuild all tables/indexes in place, reclaiming tombstoned space. */
int pdb_vacuum(pdb_db *db, pdb_error *err);

/* ---- convenience row API ---------------------------------------------- */
/* INSERT with explicit columns; returns the assigned/used rowid. */
int pdb_insert_row(pdb_db *db, const char *table,
                   const char *const *cols, const pdb_value *vals, int ncols,
                   int64_t *rowid_out, pdb_error *err);

/* Table names, sorted. Free with pdb_free_names. */
int pdb_table_names(pdb_db *db, char ***names, int *count, pdb_error *err);
void pdb_free_names(char **names, int count);

/* Column metadata of a table: one pdb_result with cols
 * name, type, notnull, pk, unique, default. */
int pdb_columns(pdb_db *db, const char *table, pdb_result *out, pdb_error *err);

/* Run the implemented structural and index/row checks; 0 means no checked
 * invariant failed, not proof of integrity. On a writable handle this may
 * checkpoint; use a read-only handle to avoid writes (pending WAL prevents
 * read-only open). After a failed check the handle refuses SQL statements,
 * transactions and metadata access until a later pdb_verify passes. See
 * docs/durability.md for coverage and limitations. */
int pdb_verify(pdb_db *db, pdb_error *err);

/* Copy a fully-consistent snapshot of src to dst (WAL is applied to src
 * first). dst must not exist; a temporary file is atomically linked into place. */
int pdb_backup(const char *src, const char *dst, pdb_error *err);

/* ---- users (server authentication) ------------------------------------ */
#define PDB_ROLE_READ  1
#define PDB_ROLE_WRITE 2
#define PDB_ROLE_ADMIN 3
int pdb_user_add(pdb_db *db, const char *name, const char *pass, int role,
                 pdb_error *err);
int pdb_user_remove(pdb_db *db, const char *name, pdb_error *err);
/* rows: name, role (text) — one row per user */
int pdb_user_list(pdb_db *db, pdb_result *out, pdb_error *err);

/* ---- misc ------------------------------------------------------------- */
const char *pdb_version(void);
const char *pdb_strerror(int code);
/* Copy the last error of a handle into err (used by the POORIA bridge). */
void pdb_last_error(const pdb_db *db, pdb_error *err);

/* ---- server / client (TCP) -------------------------------------------- */
typedef struct pdb_server pdb_server;

/* Disabled: returns PDB_ERR_PERM until secure transport is implemented. */
pdb_server *pdb_server_create(pdb_db *db, const char *host, int port,
                              pdb_error *err);
/* Blocks until pdb_server_stop is called from another thread. */
int pdb_server_run(pdb_server *srv, pdb_error *err);
void pdb_server_stop(pdb_server *srv);
void pdb_server_destroy(pdb_server *srv);

typedef struct pdb_client pdb_client;

pdb_client *pdb_client_connect(const char *host, int port, pdb_error *err);
int  pdb_client_auth(pdb_client *c, const char *user, const char *pass,
                     pdb_error *err);
int  pdb_client_exec(pdb_client *c, const char *sql, pdb_result *out,
                     pdb_error *err);
void pdb_client_close(pdb_client *c);

#ifdef __cplusplus
}
#endif

#endif /* PDB_H */
