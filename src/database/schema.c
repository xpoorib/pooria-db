/* schema.c — the catalog: table/index/user metadata stored as a blob in
 * a chain of pages linked from page 0 (PDB_H_CATALOG).
 *
 * The catalog is loaded into memory at open, mutated in place by DDL, and
 * serialized back to the page chain at commit (when dirty). Rollback
 * discards the in-memory copy and reloads from the restored pages.
 *
 * Blob format (all integers big-endian, strings u16-prefixed):
 *   u32 magic 'PDBC', u16 version, u16 ntables, u16 nindexes, u16 nusers
 *   table  := name, u32 root, u16 ncols,
 *             { name, u8 type, u8 flags, u8 pk_ord, u8 has_default,
 *               [value TLV] },
 *             u16 nfks, { u16 child_col, ref_table, u16 ref_col }
 *   index  := name, table, u8 ncols, u16 cols[ncols], u8 unique,
 *             u8 hidden, u32 root
 *   user   := name, u8 role, u8 salt[16], u8 hash[32]
 */

#include "internal.h"

#define CAT_MAGIC 0x50444243u /* 'PDBC' */
#define CAT_VERSION 1
#define CHAIN_HDR 8 /* [u32 next][u32 nbytes] */

/* ---- allocation helpers ------------------------------------------------- */

static pdb_table *table_new(const char *name) {
  pdb_table *t = (pdb_table *)calloc(1, sizeof(pdb_table));
  if (!t) return NULL;
  t->name = pdb_strdup(name);
  t->pk_alias = -1;
  if (!t->name) { free(t); return NULL; }
  return t;
}

static pdb_index *index_new(const char *name, const char *table) {
  pdb_index *ix = (pdb_index *)calloc(1, sizeof(pdb_index));
  if (!ix) return NULL;
  ix->name = pdb_strdup(name);
  ix->table = pdb_strdup(table);
  if (!ix->name || !ix->table) {
    free(ix->name); free(ix->table); free(ix);
    return NULL;
  }
  return ix;
}

static pdb_user *user_new(const char *name) {
  pdb_user *u = (pdb_user *)calloc(1, sizeof(pdb_user));
  if (!u) return NULL;
  u->name = pdb_strdup(name);
  if (!u->name) { free(u); return NULL; }
  return u;
}

static void table_free(pdb_table *t) {
  if (!t) return;
  for (int i = 0; i < t->ncols; i++) {
    free(t->cols[i].name);
    pdb_value_free(&t->cols[i].def);
  }
  free(t->cols);
  for (int i = 0; i < t->nfks; i++) free(t->fks[i].ref_table);
  free(t->fks);
  free(t->name);
  free(t);
}

static void index_free(pdb_index *ix) {
  if (!ix) return;
  free(ix->name);
  free(ix->table);
  free(ix->cols);
  free(ix);
}

static void user_free(pdb_user *u) {
  if (!u) return;
  free(u->name);
  free(u);
}

void pdb_catalog_clear(pdb_catalog *c) {
  for (int i = 0; i < c->ntables; i++) table_free(c->tables[i]);
  for (int i = 0; i < c->nindexes; i++) index_free(c->indexes[i]);
  for (int i = 0; i < c->nusers; i++) user_free(c->users[i]);
  free(c->tables); free(c->indexes); free(c->users);
  memset(c, 0, sizeof(*c));
}

static int push_table(pdb_catalog *c, pdb_table *t) {
  if (c->ntables == c->cap_tables) {
    int nc = c->cap_tables ? c->cap_tables * 2 : 8;
    pdb_table **ni = (pdb_table **)realloc(c->tables,
                                           (size_t)nc * sizeof(*ni));
    if (!ni) return -1;
    c->tables = ni; c->cap_tables = nc;
  }
  c->tables[c->ntables++] = t;
  return 0;
}

static int push_index(pdb_catalog *c, pdb_index *ix) {
  if (c->nindexes == c->cap_indexes) {
    int nc = c->cap_indexes ? c->cap_indexes * 2 : 8;
    pdb_index **ni = (pdb_index **)realloc(c->indexes,
                                           (size_t)nc * sizeof(*ni));
    if (!ni) return -1;
    c->indexes = ni; c->cap_indexes = nc;
  }
  c->indexes[c->nindexes++] = ix;
  return 0;
}

static int push_user(pdb_catalog *c, pdb_user *u) {
  if (c->nusers == c->cap_users) {
    int nc = c->cap_users ? c->cap_users * 2 : 4;
    pdb_user **nu = (pdb_user **)realloc(c->users, (size_t)nc * sizeof(*nu));
    if (!nu) return -1;
    c->users = nu; c->cap_users = nc;
  }
  c->users[c->nusers++] = u;
  return 0;
}

/* ---- lookup -------------------------------------------------------------- */

pdb_table *pdb_schema_table(pdb_db *db, const char *name) {
  for (int i = 0; i < db->cat.ntables; i++)
    if (strcmp(db->cat.tables[i]->name, name) == 0) return db->cat.tables[i];
  return NULL;
}

pdb_index *pdb_schema_index(pdb_db *db, const char *name) {
  for (int i = 0; i < db->cat.nindexes; i++)
    if (strcmp(db->cat.indexes[i]->name, name) == 0) return db->cat.indexes[i];
  return NULL;
}

int pdb_schema_table_indexes(pdb_db *db, const char *table,
                             pdb_index **out, int max) {
  int n = 0;
  for (int i = 0; i < db->cat.nindexes && n < max; i++)
    if (strcmp(db->cat.indexes[i]->table, table) == 0)
      out[n++] = db->cat.indexes[i];
  return n;
}

pdb_user *pdb_schema_user(pdb_db *db, const char *name) {
  for (int i = 0; i < db->cat.nusers; i++)
    if (strcmp(db->cat.users[i]->name, name) == 0) return db->cat.users[i];
  return NULL;
}

int pdb_catalog_count_users(pdb_db *db) { return db->cat.nusers; }

/* ---- serialize ----------------------------------------------------------- */

static int put_text(pdb_buf *b, const char *s) {
  size_t n = strlen(s);
  if (n > 0xFFFF) return -1;
  if (pdb_buf_put16(b, (uint16_t)n) != 0) return -1;
  return pdb_buf_append(b, s, n);
}

typedef struct {
  const uint8_t *p, *end;
} rd;

static int get_text(rd *r, char **out) {
  if (r->p + 2 > r->end) return -1;
  uint16_t n = pdb_rd16(r->p);
  r->p += 2;
  if (r->p + n > r->end) return -1;
  *out = pdb_strndup((const char *)r->p, n);
  if (!*out) return -1;
  r->p += n;
  return 0;
}

static int get_u8(rd *r, uint8_t *v) {
  if (r->p + 1 > r->end) return -1;
  *v = *r->p++;
  return 0;
}
static int get_u16(rd *r, uint16_t *v) {
  if (r->p + 2 > r->end) return -1;
  *v = pdb_rd16(r->p); r->p += 2;
  return 0;
}
static int get_u32(rd *r, uint32_t *v) {
  if (r->p + 4 > r->end) return -1;
  *v = pdb_rd32(r->p); r->p += 4;
  return 0;
}
static int get_bytes(rd *r, void *dst, size_t n) {
  if (r->p + n > r->end) return -1;
  memcpy(dst, r->p, n); r->p += n;
  return 0;
}

static int serialize(pdb_db *db, pdb_buf *b) {
  pdb_catalog *c = &db->cat;
  if (pdb_buf_put32(b, CAT_MAGIC) != 0) return -1;
  if (pdb_buf_put16(b, CAT_VERSION) != 0) return -1;
  if (pdb_buf_put16(b, (uint16_t)c->ntables) != 0) return -1;
  if (pdb_buf_put16(b, (uint16_t)c->nindexes) != 0) return -1;
  if (pdb_buf_put16(b, (uint16_t)c->nusers) != 0) return -1;
  for (int i = 0; i < c->ntables; i++) {
    pdb_table *t = c->tables[i];
    if (put_text(b, t->name) != 0) return -1;
    if (pdb_buf_put32(b, t->root) != 0) return -1;
    if (pdb_buf_put16(b, (uint16_t)t->ncols) != 0) return -1;
    for (int j = 0; j < t->ncols; j++) {
      pdb_col *col = &t->cols[j];
      if (put_text(b, col->name) != 0) return -1;
      if (pdb_buf_putc(b, col->type) != 0) return -1;
      if (pdb_buf_putc(b, col->flags) != 0) return -1;
      if (pdb_buf_putc(b, col->pk_ord) != 0) return -1;
      if (pdb_buf_putc(b, col->has_default) != 0) return -1;
      if (col->has_default && pdb_val_encode_tlv(&col->def, b) != 0)
        return -1;
    }
    if (pdb_buf_put16(b, (uint16_t)t->nfks) != 0) return -1;
    for (int j = 0; j < t->nfks; j++) {
      if (pdb_buf_put16(b, (uint16_t)t->fks[j].child_col) != 0) return -1;
      if (put_text(b, t->fks[j].ref_table) != 0) return -1;
      if (pdb_buf_put16(b, (uint16_t)t->fks[j].ref_col) != 0) return -1;
    }
  }
  for (int i = 0; i < c->nindexes; i++) {
    pdb_index *ix = c->indexes[i];
    if (put_text(b, ix->name) != 0) return -1;
    if (put_text(b, ix->table) != 0) return -1;
    if (pdb_buf_putc(b, (uint8_t)ix->ncols) != 0) return -1;
    for (int j = 0; j < ix->ncols; j++)
      if (pdb_buf_put16(b, (uint16_t)ix->cols[j]) != 0) return -1;
    if (pdb_buf_putc(b, ix->unique) != 0) return -1;
    if (pdb_buf_putc(b, ix->hidden) != 0) return -1;
    if (pdb_buf_put32(b, ix->root) != 0) return -1;
  }
  for (int i = 0; i < c->nusers; i++) {
    pdb_user *u = c->users[i];
    if (put_text(b, u->name) != 0) return -1;
    if (pdb_buf_putc(b, u->role) != 0) return -1;
    if (pdb_buf_append(b, u->salt, 16) != 0) return -1;
    if (pdb_buf_append(b, u->hash, 32) != 0) return -1;
  }
  return 0;
}

static int deserialize(pdb_db *db, const uint8_t *data, size_t len) {
  rd r = { data, data + len };
  pdb_catalog *c = &db->cat;
  uint32_t magic;
  uint16_t ver, nt, ni, nu;
  if (get_u32(&r, &magic) != 0 || magic != CAT_MAGIC)
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad catalog magic");
  if (get_u16(&r, &ver) != 0 || ver != CAT_VERSION)
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "unsupported catalog version");
  if (get_u16(&r, &nt) != 0 || get_u16(&r, &ni) != 0 || get_u16(&r, &nu) != 0)
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "truncated catalog");

  for (int i = 0; i < nt; i++) {
    char *name = NULL;
    uint32_t root;
    uint16_t ncols;
    if (get_text(&r, &name) != 0 || get_u32(&r, &root) != 0 ||
        get_u16(&r, &ncols) != 0) {
      free(name);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "truncated table entry");
    }
    pdb_table *t = table_new(name);
    free(name);
    if (!t) return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
    t->root = root;
    t->ncols = ncols;
    t->cols = (pdb_col *)calloc(ncols ? ncols : 1, sizeof(pdb_col));
    if (!t->cols) { table_free(t);
      return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); }
    int bad = 0;
    for (int j = 0; j < t->ncols && !bad; j++) {
      pdb_col *col = &t->cols[j];
      uint8_t type, flags, pk_ord, hasdef;
      if (get_text(&r, &col->name) != 0 || get_u8(&r, &type) != 0 ||
          get_u8(&r, &flags) != 0 || get_u8(&r, &pk_ord) != 0 ||
          get_u8(&r, &hasdef) != 0) {
        bad = 1; break;
      }
      col->type = type; col->flags = flags; col->pk_ord = pk_ord;
      col->has_default = hasdef;
      if (hasdef &&
          pdb_val_decode_tlv(&r.p, r.end, &col->def, NULL) != 0) {
        bad = 1; break;
      }
    }
    uint16_t nfks = 0;
    if (!bad && get_u16(&r, &nfks) != 0) bad = 1;
    if (!bad && nfks) {
      t->nfks = nfks;
      t->fks = (pdb_fk *)calloc(nfks, sizeof(pdb_fk));
      if (!t->fks) bad = 1;
      for (int j = 0; j < nfks && !bad; j++) {
        uint16_t cc = 0, rc = 0;
        if (get_u16(&r, &cc) != 0 || get_text(&r, &t->fks[j].ref_table) != 0 ||
            get_u16(&r, &rc) != 0)
          bad = 1;
        if (!bad) {
          t->fks[j].child_col = cc;
          t->fks[j].ref_col = rc;
        }
      }
    }
    if (bad) { table_free(t);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "truncated table entry"); }
    /* PK bookkeeping is derived, not serialized. Restore it after every
     * catalog reload, including rollback and open. */
    t->pk_count = 0;
    t->pk_alias = -1;
    for (int j = 0; j < t->ncols; j++) {
      if (t->cols[j].flags & PDB_F_PK) {
        t->pk_count++;
        if (t->cols[j].type == PDB_T_INT) t->pk_alias = j;
      }
    }
    if (t->pk_count != 1) t->pk_alias = -1;
    if (push_table(c, t) != 0) { table_free(t);
      return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); }
  }

  for (int i = 0; i < ni; i++) {
    char *name = NULL, *table = NULL;
    uint8_t ncols, uniq, hidden;
    uint32_t root;
    if (get_text(&r, &name) != 0 || get_text(&r, &table) != 0 ||
        get_u8(&r, &ncols) != 0) {
      free(name); free(table);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "truncated index entry");
    }
    pdb_index *ix = index_new(name ? name : "", table ? table : "");
    free(name); free(table);
    if (!ix) return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
    ix->ncols = ncols;
    ix->cols = (int *)calloc(ncols ? ncols : 1, sizeof(int));
    if (!ix->cols) { index_free(ix);
      return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); }
    int bad = 0;
    for (int j = 0; j < ix->ncols && !bad; j++) {
      uint16_t ci = 0;
      if (get_u16(&r, &ci) != 0) bad = 1;
      else ix->cols[j] = ci;
    }
    if (!bad && (get_u8(&r, &uniq) != 0 || get_u8(&r, &hidden) != 0 ||
                 get_u32(&r, &root) != 0))
      bad = 1;
    if (bad) { index_free(ix);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "truncated index entry"); }
    ix->unique = uniq; ix->hidden = hidden; ix->root = root;
    if (push_index(c, ix) != 0) { index_free(ix);
      return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); }
  }

  for (int i = 0; i < nu; i++) {
    char *name = NULL;
    if (get_text(&r, &name) != 0)
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "truncated user entry");
    pdb_user *u = user_new(name ? name : "");
    free(name);
    if (!u) return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
    if (get_u8(&r, &u->role) != 0 || get_bytes(&r, u->salt, 16) != 0 ||
        get_bytes(&r, u->hash, 32) != 0) {
      user_free(u);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "truncated user entry");
    }
    if (push_user(c, u) != 0) { user_free(u);
      return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); }
  }
  return 0;
}

/* ---- page chain I/O ------------------------------------------------------ */

int pdb_catalog_load(pdb_db *db) {
  pdb_catalog_clear(&db->cat);
  if (db->catalog_first == 0) return 0; /* empty catalog */

  pdb_buf blob;
  pdb_buf_init(&blob);
  uint32_t pno = db->catalog_first;
  uint32_t guard = 0;
  while (pno) {
    if (pno >= db->page_count || ++guard > db->page_count) {
      pdb_buf_free(&blob);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "broken catalog chain");
    }
    uint8_t *pg = pdb_page_get(db, pno);
    if (!pg) { pdb_buf_free(&blob); return -1; }
    uint32_t next = pdb_rd32(pg);
    uint32_t n = pdb_rd32(pg + 4);
    if (n > db->page_size - CHAIN_HDR) {
      pdb_buf_free(&blob);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad catalog page size");
    }
    if (pdb_buf_append(&blob, pg + CHAIN_HDR, n) != 0) {
      pdb_buf_free(&blob);
      return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
    }
    pno = next;
  }
  int rc = deserialize(db, blob.data, blob.len);
  pdb_buf_free(&blob);
  return rc;
}

int pdb_catalog_flush(pdb_db *db) {
  pdb_buf blob;
  pdb_buf_init(&blob);
  if (serialize(db, &blob) != 0) {
    pdb_buf_free(&blob);
    return pdb_fail(db, NULL, PDB_ERR_IO, "catalog serialize failed");
  }
  uint32_t cap = db->page_size - CHAIN_HDR;
  size_t need = blob.len / cap + (blob.len % cap != 0);
  if (need > UINT32_MAX || need > SIZE_MAX / sizeof(uint32_t)) {
    pdb_buf_free(&blob);
    return pdb_fail(db, NULL, PDB_ERR_IO, "catalog too large");
  }

  /* A catalog may span more than 256 pages. Collect its entire old chain
   * dynamically, and bound traversal to reject cycles. */
  uint32_t *existing = NULL;
  size_t nexist = 0, allocated = 0;
  uint32_t pno = db->catalog_first;
  while (pno) {
    if (pno >= db->page_count || nexist >= db->page_count) {
      free(existing); pdb_buf_free(&blob);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "broken catalog chain");
    }
    if (nexist == allocated) {
      size_t nc = allocated ? allocated * 2 : 16;
      if (nc < allocated || nc > SIZE_MAX / sizeof(*existing)) {
        free(existing); pdb_buf_free(&blob);
        return pdb_fail(db, NULL, PDB_ERR_IO, "catalog too large");
      }
      uint32_t *tmp = realloc(existing, nc * sizeof(*existing));
      if (!tmp) { free(existing); pdb_buf_free(&blob);
        return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); }
      existing = tmp; allocated = nc;
    }
    existing[nexist++] = pno;
    uint8_t *pg = pdb_page_get(db, pno);
    if (!pg) { free(existing); pdb_buf_free(&blob); return -1; }
    pno = pdb_rd32(pg);
  }
  if (need > allocated) {
    uint32_t *tmp = realloc(existing, need * sizeof(*existing));
    if (!tmp) { free(existing); pdb_buf_free(&blob);
      return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); }
    existing = tmp; allocated = need;
  }
  while (nexist < need) {
    uint32_t p = pdb_page_alloc(db);
    if (!p) { free(existing); pdb_buf_free(&blob); return -1; }
    existing[nexist++] = p;
  }
  while (nexist > need) pdb_page_free(db, existing[--nexist]);

  for (size_t i = 0; i < need; i++) {
    uint8_t *pg = pdb_page_get(db, existing[i]);
    if (!pg) { free(existing); pdb_buf_free(&blob); return -1; }
    size_t off = i * cap;
    size_t n = blob.len - off;
    if (n > cap) n = cap;
    memset(pg, 0, db->page_size);
    pdb_wr32(pg, i + 1 < need ? existing[i + 1] : 0);
    pdb_wr32(pg + 4, (uint32_t)n);
    memcpy(pg + CHAIN_HDR, blob.data + off, n);
    pdb_page_dirty(db, existing[i]);
  }
  pdb_buf_free(&blob);
  uint32_t first = need ? existing[0] : 0;
  free(existing);
  if (first != db->catalog_first) {
    db->catalog_first = first;
    pdb_header_flush(db);
  }
  return 0;
}

/* ---- DDL ----------------------------------------------------------------- */

static int name_taken(pdb_db *db, const char *name) {
  return pdb_schema_table(db, name) != NULL ||
         pdb_schema_index(db, name) != NULL;
}

int pdb_schema_create_table(pdb_db *db, pdb_table *t, pdb_error *err) {
  if (!t || !t->name || !t->name[0]) {
    pdb_fail(db, err, PDB_ERR_ARG, "table name required");
    return -1;
  }
  if (name_taken(db, t->name)) {
    pdb_fail(db, err, PDB_ERR_EXISTS, "table '%s' already exists", t->name);
    return -1;
  }
  if (push_table(&db->cat, t) != 0) {
    pdb_fail(db, err, PDB_ERR_IO, "out of memory");
    return -1;
  }
  db->cat_dirty = 1;
  return 0;
}

int pdb_schema_drop_table(pdb_db *db, const char *name, int if_exists,
                          pdb_error *err) {
  pdb_table *t = pdb_schema_table(db, name);
  if (!t) {
    if (if_exists) return 0;
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "table '%s' does not exist",
                    name);
  }
  /* free every index on the table, then the table tree */
  for (int i = 0; i < db->cat.nindexes;) {
    pdb_index *ix = db->cat.indexes[i];
    if (strcmp(ix->table, name) == 0) {
      if (pdb_bt_free_tree(db, ix->root) != 0) return -1;
      /* remove from list */
      index_free(ix);
      db->cat.indexes[i] = db->cat.indexes[--db->cat.nindexes];
      db->cat_dirty = 1;
    } else {
      i++;
    }
  }
  if (pdb_bt_free_tree(db, t->root) != 0) return -1;
  for (int i = 0; i < db->cat.ntables; i++) {
    if (db->cat.tables[i] == t) {
      db->cat.tables[i] = db->cat.tables[--db->cat.ntables];
      break;
    }
  }
  table_free(t);
  db->cat_dirty = 1;
  return 0;
}

int pdb_schema_create_index(pdb_db *db, pdb_index *ix, pdb_error *err) {
  if (!ix || !ix->name || !ix->name[0]) {
    pdb_fail(db, err, PDB_ERR_ARG, "index name required");
    return -1;
  }
  if (pdb_schema_index(db, ix->name) || pdb_schema_table(db, ix->name)) {
    pdb_fail(db, err, PDB_ERR_EXISTS, "'%s' already exists", ix->name);
    return -1;
  }
  if (!pdb_schema_table(db, ix->table)) {
    pdb_fail(db, err, PDB_ERR_NOTFOUND, "table '%s' does not exist",
             ix->table);
    return -1;
  }
  if (push_index(&db->cat, ix) != 0) {
    pdb_fail(db, err, PDB_ERR_IO, "out of memory");
    return -1;
  }
  db->cat_dirty = 1;
  return 0;
}

int pdb_schema_drop_index(pdb_db *db, const char *name, int if_exists,
                          pdb_error *err) {
  pdb_index *ix = pdb_schema_index(db, name);
  if (!ix) {
    if (if_exists) return 0;
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "index '%s' does not exist",
                    name);
  }
  if (pdb_bt_free_tree(db, ix->root) != 0) return -1;
  for (int i = 0; i < db->cat.nindexes; i++) {
    if (db->cat.indexes[i] == ix) {
      db->cat.indexes[i] = db->cat.indexes[--db->cat.nindexes];
      break;
    }
  }
  index_free(ix);
  db->cat_dirty = 1;
  return 0;
}

int pdb_schema_add_user(pdb_db *db, const char *name, const char *pass,
                        int role, pdb_error *err) {
  if (!name || !name[0] || !pass) {
    pdb_fail(db, err, PDB_ERR_ARG, "user name and password required");
    return -1;
  }
  if (pdb_schema_user(db, name)) {
    pdb_fail(db, err, PDB_ERR_EXISTS, "user '%s' already exists", name);
    return -1;
  }
  pdb_user *u = user_new(name);
  if (!u) { pdb_fail(db, err, PDB_ERR_IO, "out of memory"); return -1; }
  u->role = (uint8_t)role;
  if (pdb_random_bytes(u->salt, 16) != 0) {
    user_free(u);
    pdb_fail(db, err, PDB_ERR_IO, "cannot read entropy source");
    return -1;
  }
  /* sha256(salt || password), iterated 1000x for a modest work factor */
  unsigned char h[32];
  size_t plen = strlen(pass);
  unsigned char *tmp = (unsigned char *)malloc(16 + plen);
  if (!tmp) { user_free(u);
    pdb_fail(db, err, PDB_ERR_IO, "out of memory"); return -1; }
  memcpy(tmp, u->salt, 16);
  memcpy(tmp + 16, pass, plen);
  pdb_sha256(tmp, 16 + plen, h);
  for (int i = 1; i < 1000; i++) pdb_sha256(h, 32, h);
  free(tmp);
  memcpy(u->hash, h, 32);
  if (push_user(&db->cat, u) != 0) {
    user_free(u);
    pdb_fail(db, err, PDB_ERR_IO, "out of memory");
    return -1;
  }
  db->cat_dirty = 1;
  return 0;
}

int pdb_schema_del_user(pdb_db *db, const char *name, pdb_error *err) {
  pdb_user *u = pdb_schema_user(db, name);
  if (!u) {
    pdb_fail(db, err, PDB_ERR_NOTFOUND, "user '%s' does not exist", name);
    return -1;
  }
  for (int i = 0; i < db->cat.nusers; i++) {
    if (db->cat.users[i] == u) {
      db->cat.users[i] = db->cat.users[--db->cat.nusers];
      break;
    }
  }
  user_free(u);
  db->cat_dirty = 1;
  return 0;
}
