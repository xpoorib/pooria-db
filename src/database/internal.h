#ifndef PDB_INTERNAL_H
#define PDB_INTERNAL_H
/* PooriaDB engine internals: page layout, handle state, catalog schema,
 * btree/WAL/storage prototypes. Shared by every source unit below. */

#include "pdb.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- limits ----------------------------------------------------------- */
#define PDB_MIN_PAGE_SIZE 1024u
#define PDB_MAX_PAGE_SIZE 65536u
#define PDB_MAGIC "POORIADB"
#define PDB_MAGIC_LEN 8
#define PDB_WAL_MAGIC "PDBWAL01"
#define PDB_WAL_MAGIC_LEN 8
#define PDB_HEADER_CRC_OFF (page_size - 4) /* set via db->page_size */

/* ---- page types ------------------------------------------------------- */
#define PDB_PG_FREE     0
#define PDB_PG_LEAF     1
#define PDB_PG_INTERIOR 2
#define PDB_PG_OVERFLOW 3

/* btree leaf/interior page header (16 bytes) */
#define PDB_BT_HDR 16
#define PDB_BT_TYPE 0
#define PDB_BT_FLAGS 1
#define PDB_BT_NKEYS 2      /* u16 */
#define PDB_BT_NEXT 4       /* u32: leaf next-leaf link */
#define PDB_BT_LEFTMOST 8   /* u32: interior leftmost child */
#define PDB_BT_DIR 16       /* cell directory starts here (u16 offsets) */

/* overflow page header (8 bytes): next u32 at offset 4 */
#define PDB_OVF_HDR 8

/* ---- page 0 header layout -------------------------------------------- */
#define PDB_H_MAGIC 0        /* 8  bytes */
#define PDB_H_VERSION 8      /* u32 */
#define PDB_H_PAGESIZE 12    /* u32 */
#define PDB_H_PAGECOUNT 16   /* u32 */
#define PDB_H_FREELIST 20    /* u32 */
#define PDB_H_CATALOG 24     /* u32: first catalog chain page */
#define PDB_H_TXID 28        /* u64 */
#define PDB_H_MIN 36

/* ---- error helpers ---------------------------------------------------- */
void pdb_err_clear(pdb_error *e);
void pdb_err_set(pdb_error *e, int code, const char *fmt, ...);
/* set db->last and, if provided, copy to out; always returns -1 */
int pdb_fail(pdb_db *db, pdb_error *out, int code, const char *fmt, ...);
void pdb_err_set(pdb_error *e, int code, const char *fmt, ...);
void pdb_error_clear(pdb_error *e);
const char *pdb_type_name(uint8_t t);
int pdb_coerce(const pdb_value *v, uint8_t target, pdb_value *out,
               pdb_error *err);
int pdb_cell_size(const uint8_t *page, const uint8_t *cell);
/* index comparison context: layout shared with index.c */
typedef struct {
  const uint8_t *types;
  int ncols;
} pdb_idx_kctx;

/* ---- tiny utilities --------------------------------------------------- */
uint32_t pdb_crc32(uint32_t crc, const void *data, size_t len);
void pdb_sha256(const void *data, size_t len, unsigned char out[32]);
int pdb_random_bytes(unsigned char *out, size_t n);

uint16_t pdb_rd16(const uint8_t *p);
uint32_t pdb_rd32(const uint8_t *p);
uint64_t pdb_rd64(const uint8_t *p);
void pdb_wr16(uint8_t *p, uint16_t v);
void pdb_wr32(uint8_t *p, uint32_t v);
void pdb_wr64(uint8_t *p, uint64_t v);

/* dynamic byte buffer */
typedef struct {
  uint8_t *data;
  size_t len, cap;
} pdb_buf;

void pdb_buf_init(pdb_buf *b);
void pdb_buf_free(pdb_buf *b);
void pdb_buf_reset(pdb_buf *b);
int  pdb_buf_reserve(pdb_buf *b, size_t extra);
int  pdb_buf_append(pdb_buf *b, const void *p, size_t n);
int  pdb_buf_putc(pdb_buf *b, uint8_t c);
int  pdb_buf_put16(pdb_buf *b, uint16_t v);
int  pdb_buf_put32(pdb_buf *b, uint32_t v);
int  pdb_buf_put64(pdb_buf *b, uint64_t v);

/* growable pointer vector */
typedef struct {
  void **items;
  int len, cap;
} pdb_vec;

int pdb_vec_init(pdb_vec *v);
void pdb_vec_free(pdb_vec *v); /* frees the vector, not elements */
int pdb_vec_push(pdb_vec *v, void *p);

char *pdb_strdup(const char *s);
char *pdb_strndup(const char *s, size_t n);

/* ---- in-memory schema ------------------------------------------------- */
#define PDB_F_NOTNULL 0x01
#define PDB_F_PK     0x02
#define PDB_F_UNIQUE 0x04

typedef struct {
  char *name;
  uint8_t type;          /* pdb_type */
  uint8_t flags;         /* PDB_F_* */
  uint8_t pk_ord;        /* 0xff = not part of PK, else ordinal  */
  uint8_t has_default;
  pdb_value def;         /* valid when has_default (owned text) */
} pdb_col;

typedef struct {
  int child_col;
  char *ref_table;
  int ref_col;           /* index into referenced table's cols */
} pdb_fk;

typedef struct {
  char *name;
  uint32_t root;         /* btree root page, 0 = tree not allocated yet */
  int ncols;
  pdb_col *cols;
  int nfks;
  pdb_fk *fks;
  int pk_count;
  int pk_alias;          /* column index when single Int PK == rowid alias, else -1 */
} pdb_table;

typedef struct {
  char *name;
  char *table;
  int ncols;
  int *cols;             /* column indices into table->cols */
  uint8_t unique;
  uint8_t hidden;        /* created for a PK/UNIQUE constraint */
  uint32_t root;
} pdb_index;

#ifndef PDB_ROLE_READ
#define PDB_ROLE_READ  1
#define PDB_ROLE_WRITE 2
#define PDB_ROLE_ADMIN 3
#endif

typedef struct {
  char *name;
  uint8_t role;          /* PDB_ROLE_* */
  uint8_t salt[16];
  uint8_t hash[32];
} pdb_user;

typedef struct {
  pdb_table **tables;
  int ntables, cap_tables;
  pdb_index **indexes;
  int nindexes, cap_indexes;
  pdb_user **users;
  int nusers, cap_users;
} pdb_catalog;

/* ---- cache / wal overlay pages --------------------------------------- */
typedef struct pdb_page pdb_page;
typedef struct {
  pdb_page **items;
  int n, cap;
} pdb_pvec;
int pdb_dirty_pages(pdb_db *db, pdb_pvec *v); /* caller frees .items */

typedef struct pdb_page {
  uint32_t pno;
  uint8_t *data;
  int dirty;
  struct pdb_page *hnext;      /* hash chain            */
  struct pdb_page *lru_prev, *lru_next;
} pdb_page;

typedef struct pdb_ovl {
  uint32_t pno;
  uint8_t *data;
  struct pdb_ovl *hnext;
} pdb_ovl;

#define PDB_CACHE_BUCKETS 4096
#define PDB_CACHE_MAX_PAGES 8192
#define PDB_OVL_BUCKETS 4096

/* checkpoint policy: checkpoint when frames_since_ckpt >= ckpt_pages */
#define PDB_CKPT_PAGES_DEFAULT 512

struct pdb_db {
  int fd;
  int wal_fd;
  char *path;
  char *wal_path;
  int flags;                     /* PDB_OPEN_* */
  uint32_t page_size;

  /* header mirror (authoritative between flushes) */
  uint32_t page_count;
  uint32_t freelist_head;
  uint32_t catalog_first;
  uint64_t txid;

  /* page cache */
  pdb_page *cache[PDB_CACHE_BUCKETS];
  pdb_page *lru_head, *lru_tail;
  int cache_count;

  /* committed WAL images not yet checkpointed (rollback source) */
  pdb_ovl *ovl[PDB_OVL_BUCKETS];

  /* transaction state */
  int in_tx;
  int implicit_tx;
  int wal_failed;                /* commit outcome uncertain; reopen required */
  int verify_failed;             /* pdb_verify failed; SQL is blocked until it passes */
  uint64_t tx_wal_start;         /* wal offset at tx start (rollback) */
  uint64_t frames_since_ckpt;
  int ckpt_pages;                /* 0 = every commit, <0 = only on close */

  pdb_catalog cat;
  pdb_error last;
  int cat_dirty;                /* catalog changed, flush at commit */

  /* server-mode lock (a db may be shared by server threads) */
  pthread_mutex_t lock;
  int lock_owned;                /* current thread holds `lock` */
};

/* ---- storage (storage.c) --------------------------------------------- */
uint8_t *pdb_page_get(pdb_db *db, uint32_t pno);           /* NULL + last set on error */
void     pdb_page_dirty(pdb_db *db, uint32_t pno);
int      pdb_page_put(pdb_db *db, uint32_t pno);           /* mark dirty, report errors */
uint32_t pdb_page_alloc(pdb_db *db);                       /* 0 on failure */
void     pdb_page_free(pdb_db *db, uint32_t pno);
void     pdb_header_flush(pdb_db *db);                     /* mirror -> page 0, dirty */
void     pdb_header_load(pdb_db *db);                      /* page 0 -> mirror */
void     pdb_header_seal(pdb_db *db);                      /* recompute page-0 crc */
int      pdb_storage_sync(pdb_db *db);                     /* pwrite all dirty, fsync */

/* ---- page cells (page.c) --------------------------------------------- */
typedef struct {
  uint8_t *page;
  uint32_t pno;
} pdb_pcell;

uint16_t pdb_cell_count(const uint8_t *page);
uint16_t pdb_cell_slot(const uint8_t *page, int i);          /* directory entry */
void     pdb_cell_set_slot(uint8_t *page, int i, uint16_t off);
uint8_t *pdb_cell_at(uint8_t *page, int i);
int      pdb_cell_freespace(const uint8_t *page, uint32_t page_size);
void     pdb_page_compact(uint8_t *page, uint32_t page_size);
/* place a prebuilt cell at slot i (page must have room); returns 0/-1 */
int      pdb_cell_insert(uint8_t *page, uint32_t page_size, int i,
                         const uint8_t *cell, int cell_len);
/* remove the cell at slot i (compacts); returns its length */
int      pdb_cell_remove(uint8_t *page, uint32_t page_size, int i);

/* leaf cell accessors: [u16 klen][key][u8 ovf][u32 plen]... */
int pdb_leaf_cell_key(const uint8_t *cell, const uint8_t **key, int *klen);
int pdb_leaf_cell_payload(const uint8_t *cell, const uint8_t **pay, int *plen,
                          uint32_t *ovf_page);              /* pay=NULL when overflow */

/* ---- WAL (wal.c) ------------------------------------------------------ */
#define PDB_WAL_HDR_SIZE 32
#define PDB_WAL_FRAME_HDR 24
#define PDB_WAL_F_COMMIT 0x1

int  pdb_wal_open(pdb_db *db);                  /* create/open wal file     */
void pdb_wal_close(pdb_db *db);
/* Append one frame for each dirty page + a commit frame; fsync. */
int  pdb_wal_commit_tx(pdb_db *db);
/* Discard frames written since tx start (explicit/failed rollback). */
int  pdb_wal_rollback_tx(pdb_db *db);
/* Replay committed frames into the main file, then truncate the WAL. */
int  pdb_wal_recover(pdb_db *db);
/* Apply committed state to the main file + truncate (checkpoint). */
int  pdb_wal_checkpoint(pdb_db *db);
/* Overlay access (committed images for rollback restore). */
uint8_t *pdb_ovl_get(pdb_db *db, uint32_t pno);
int      pdb_ovl_put(pdb_db *db, uint32_t pno, const uint8_t *data);
void     pdb_ovl_clear(pdb_db *db);

/* ---- serializer (serializer.c) ---------------------------------------- */
/* Row: [u16 ncols][tags...][values...]  tags: pdb_type  */
int pdb_row_encode(const pdb_value *vals, const uint8_t *types, int ncols,
                   pdb_buf *out);
int pdb_row_decode(const uint8_t *data, int len, int ncols,
                   pdb_value **out_vals, pdb_error *err);
void pdb_values_free(pdb_value *vals, int n);

/* Index key encoding (order-preserving per column type):
 *   bool:  [1][b]
 *   int:   [2][u64be with sign bit flipped]
 *   num:   [3][ordered double bits]
 *   text:  [4][u32be len][bytes]                                 */
int pdb_key_encode(const pdb_value *vals, const uint8_t *types, int ncols,
                   pdb_buf *out, int *any_null);
int pdb_key_cmp(const uint8_t *ka, int kalen, const uint8_t *kb, int kblen,
                const uint8_t *types, int ncols);
int pdb_rowid_key(uint64_t rowid, uint8_t out[8]);
uint64_t pdb_rowid_decode(const uint8_t in[8]);
/* single typed value TLV (used for column defaults in the catalog) */
int pdb_val_encode_tlv(const pdb_value *v, pdb_buf *out);
int pdb_val_decode_tlv(const uint8_t **pp, const uint8_t *end,
                       pdb_value *out, pdb_error *err);

/* ---- btree (btree.c) -------------------------------------------------- */
typedef int (*pdb_keycmp_fn)(const uint8_t *a, int alen,
                             const uint8_t *b, int blen, void *ctx);

typedef struct {
  pdb_db *db;
  uint32_t root;
  pdb_keycmp_fn cmp;
  void *ctx;
  /* cursor state */
  uint32_t leaf;
  int slot;
  int valid;
  int direction;
  uint32_t leaf_steps;
} pdb_cursor;

/* Find key. On success *found = 1 and leaf/slot located via cursor. */
int pdb_bt_find(pdb_db *db, uint32_t root, const uint8_t *key, int klen,
                pdb_keycmp_fn cmp, void *ctx, pdb_cursor *cur, int *found);
/* Insert or (when replace) overwrite. *root updated on split-to-new-root. */
int pdb_bt_insert(pdb_db *db, uint32_t *root, const uint8_t *key, int klen,
                  const uint8_t *pay, int plen, pdb_keycmp_fn cmp, void *ctx,
                  int replace, int *replaced);
/* Overwrite the payload of an existing key (must exist). */
int pdb_bt_replace(pdb_db *db, uint32_t root, const uint8_t *key, int klen,
                   const uint8_t *pay, int plen, pdb_keycmp_fn cmp, void *ctx);
/* Range cursor: position at first key >= start (or beginning when
 * start==NULL), then walk forward via next-leaf links. */
int pdb_bt_cursor_open(pdb_db *db, uint32_t root, const uint8_t *start,
                       int startlen, pdb_keycmp_fn cmp, void *ctx,
                       pdb_cursor *cur);
int pdb_bt_cursor_next(pdb_cursor *cur, const uint8_t **key, int *klen,
                       const uint8_t **pay, int *plen, uint32_t *ovf);
/* Fetch payload of the key a find() positioned on (follows overflow). */
int pdb_bt_payload(pdb_cursor *cur, const uint8_t **pay, int *plen,
                   uint32_t *ovf);
/* Read a full payload (overflow chain) into buf. */
int pdb_bt_read_payload(pdb_db *db, const uint8_t *cell, pdb_buf *out);
/* Free an overflow chain. */
int pdb_bt_free_overflow(pdb_db *db, uint32_t first);
/* Walk & free every page of the tree (VACUUM / DROP). */
int pdb_bt_free_tree(pdb_db *db, uint32_t root);

/* ---- schema / catalog (schema.c) -------------------------------------- */
int  pdb_catalog_load(pdb_db *db);
void pdb_catalog_clear(pdb_catalog *c);
/* Serialize the in-memory catalog into the page chain. */
int  pdb_catalog_flush(pdb_db *db);
pdb_table *pdb_schema_table(pdb_db *db, const char *name);
pdb_index *pdb_schema_index(pdb_db *db, const char *name);
/* indexes of a table (returns count written into out[]) */
int  pdb_schema_table_indexes(pdb_db *db, const char *table,
                              pdb_index **out, int max);
int  pdb_schema_create_table(pdb_db *db, pdb_table *t, pdb_error *err);
int  pdb_schema_drop_table(pdb_db *db, const char *name, int if_exists,
                           pdb_error *err);
int  pdb_schema_create_index(pdb_db *db, pdb_index *ix, pdb_error *err);
int  pdb_schema_drop_index(pdb_db *db, const char *name, int if_exists,
                           pdb_error *err);
int  pdb_schema_add_user(pdb_db *db, const char *name, const char *pass,
                         int role, pdb_error *err);
int  pdb_schema_del_user(pdb_db *db, const char *name, pdb_error *err);
pdb_user *pdb_schema_user(pdb_db *db, const char *name);
int  pdb_catalog_count_users(pdb_db *db);

/* ---- index maintenance (index.c) -------------------------------------- */
typedef struct {
  pdb_db *db;
  pdb_table *t;
  pdb_index *ix;
} pdb_idx_ctx;

/* Index btree comparator; ctx must be a pdb_keyctx {types, ncols}. */
typedef struct {
  const uint8_t *types;
  int ncols;
} pdb_keyctx;
int pdb_index_cmp(const uint8_t *a, int alen, const uint8_t *b, int blen,
                  void *ctx);
/* Build an index key comparator context for table `t`, index `ix`
 * (types array must hold ix->ncols bytes). */
void pdb_index_keyctx(pdb_table *t, pdb_index *ix, uint8_t *types);
int pdb_idx_insert(pdb_db *db, pdb_table *t, pdb_index *ix,
                   const pdb_value *row, uint64_t rowid, pdb_error *err);
int pdb_idx_delete(pdb_db *db, pdb_table *t, pdb_index *ix,
                   const pdb_value *row, uint64_t rowid, pdb_error *err);
/* Lookup: returns 1 when a live entry matched, rowid via *out. */
int pdb_idx_lookup(pdb_db *db, pdb_table *t, pdb_index *ix,
                   const pdb_value *vals, uint64_t *out, pdb_error *err);
/* Unique check over the whole row (excluding `except_rowid`). */
int pdb_idx_check_unique(pdb_db *db, pdb_table *t, pdb_index *ix,
                         const pdb_value *row, uint64_t except_rowid,
                         pdb_error *err);

/* ---- table rows (db.c helpers, used by executor) ---------------------- */
#define PDB_ROW_DEAD 0x01   /* tombstoned row payload starts with this */
#define PDB_IDX_DEAD 0x01   /* tombstoned index payload: [dead][u64 rowid] */

typedef struct {
  pdb_db *db;
  pdb_table *t;
} pdb_scan_ctx;

int pdb_rowid_cmp(const uint8_t *a, int alen, const uint8_t *b, int blen,
                  void *ctx);
/* Fetch a row by rowid: 1 = live row found (vals allocated, free with
 * pdb_values_free), 0 = missing/tombstoned, -1 = error. */
int pdb_row_fetch(pdb_db *db, pdb_table *t, uint64_t rowid,
                  pdb_value **vals, pdb_error *err);
/* Insert a row (values in table column order, NULL for missing).
 * Assigns rowid when rowid_in == 0 (auto). Returns rowid. */
int pdb_row_insert(pdb_db *db, pdb_table *t, const pdb_value *vals,
                   uint64_t rowid_in, uint64_t *rowid_out, pdb_error *err);
/* Replace a row's payload in place (same rowid) + index maintenance. */
int pdb_row_update(pdb_db *db, pdb_table *t, uint64_t rowid,
                   const pdb_value *newvals, pdb_error *err);
/* Tombstone a row + its index entries. */
int pdb_row_delete(pdb_db *db, pdb_table *t, uint64_t rowid, pdb_error *err);
/* Next auto rowid = max rowid in tree + 1 (empty tree -> 1). */
int pdb_row_next_rowid(pdb_db *db, pdb_table *t, uint64_t *out,
                       pdb_error *err);
/* Scan helper: walk live rows in rowid order. */
typedef int (*pdb_row_cb)(uint64_t rowid, pdb_value *vals, void *ctx);
int pdb_table_scan(pdb_db *db, pdb_table *t, pdb_row_cb cb, void *ctx,
                   pdb_error *err);

/* ---- transactions (transaction.c) ------------------------------------- */
int pdb_tx_begin(pdb_db *db, int implicit, pdb_error *err);
int pdb_tx_commit(pdb_db *db, pdb_error *err);
int pdb_tx_rollback(pdb_db *db, pdb_error *err);
/* Restore every dirty page to its last committed state (used by
 * rollback). Defined in storage.c. */
void pdb_rollback_pages(pdb_db *db);

/* ---- SQL engine ------------------------------------------------------- */
/* sql_parser.c exposes the AST via query.h; executor.c runs it. */
int pdb_sql_run(pdb_db *db, const char *sql,
                const pdb_value *params, int nparams,
                pdb_result *out, pdb_error *err);

/* ---- misc internal ---------------------------------------------------- */
int  pdb_verify_gate(pdb_db *db, pdb_error *err); /* fail closed after verify failure */
void pdb_db_free_resources(pdb_db *db); /* close fds, free caches (no flush) */
int  pdb_ensure_writable(pdb_db *db, pdb_error *err);
extern int pdb_atexit_registered;

#endif /* PDB_INTERNAL_H */
