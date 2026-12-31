/* recovery.c — crash recovery (WAL replay lives in wal.c: pdb_wal_recover,
 * invoked by pdb_open) plus database integrity checks.
 *
 * Checks include B-tree structure, page ownership and index/row consistency.
 * They are not a complete audit of all possible corruption.
 */

#include "internal.h"

#include <stdarg.h>
#include <limits.h>
#include <sys/stat.h>

typedef struct {
  pdb_db *db;
  uint8_t *seen;          /* bitmap of visited pages */
  uint32_t *leaf_seq;     /* leaves in ascending order */
  int nleaf, leaf_cap;
  int errors;
} vctx;

static int v_err(vctx *v, const char *fmt, ...) {
  if (v->errors == 0) {
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    pdb_fail(v->db, NULL, PDB_ERR_CORRUPT, "%s", buf);
  }
  v->errors++;
  return -1;
}

static int seen_get(vctx *v, uint32_t pno) {
  return (v->seen[pno / 8] >> (pno % 8)) & 1;
}
static void seen_set(vctx *v, uint32_t pno) {
  v->seen[pno / 8] |= (uint8_t)(1u << (pno % 8));
}

static int mark_page(vctx *v, uint32_t pno, const char *what) {
  pdb_db *db = v->db;
  if (pno == 0 || pno >= db->page_count)
    return v_err(v, "%s: page %u out of range", what, pno);
  if (seen_get(v, pno))
    return v_err(v, "%s: page %u referenced twice", what, pno);
  seen_set(v, pno);
  return 0;
}

/* Encoded index key = one tagged value per indexed column plus rowid. */
static int verify_index_key(vctx *v, const uint8_t *key, uint32_t len,
                            const pdb_keyctx *ctx) {
  if (!ctx || ctx->ncols < 1 || ctx->ncols > 16 || len < 8)
    return v_err(v, "invalid index key or schema");
  uint32_t pos = 0, end = len - 8;
  for (int i = 0; i < ctx->ncols; i++) {
    if (pos >= end) return v_err(v, "truncated index key");
    uint8_t tag = key[pos++];
    uint8_t expected;
    switch (ctx->types[i]) {
      case PDB_T_BOOL: expected = 1; break;
      case PDB_T_INT: expected = 2; break;
      case PDB_T_NUM: expected = 3; break;
      case PDB_T_TEXT: expected = 4; break;
      default: return v_err(v, "invalid index column type");
    }
    if (tag != expected) return v_err(v, "index key type mismatch");
    uint32_t n;
    if (tag == 1) n = 1;
    else if (tag == 2 || tag == 3) n = 8;
    else {
      if (end - pos < 4) return v_err(v, "truncated index text length");
      n = pdb_rd32(key + pos); pos += 4;
    }
    if (n > end - pos) return v_err(v, "truncated index key value");
    if (tag == 1 && key[pos] > 1) return v_err(v, "invalid boolean index key");
    pos += n;
  }
  if (pos != end) return v_err(v, "extra bytes in index key");
  return 0;
}

/* verify a btree rooted at `root` within [lo, hi) bounds */
static int verify_tree(vctx *v, uint32_t root, const uint8_t *key_lo,
                       int lo_len, const uint8_t *key_hi, int hi_len,
                       pdb_keycmp_fn cmp, void *ctx, int is_table,
                       int expect_rowid_keys, int depth) {
  pdb_db *db = v->db;
  if (root == 0) return 0;
  if (depth > 40) return v_err(v, "btree too deep at page %u", root);
  if (mark_page(v, root, "btree") != 0) return -1;
  uint8_t *page = pdb_page_get(db, root);
  if (!page) return v_err(v, "cannot read page %u", root);
  int type = page[PDB_BT_TYPE];
  int n = pdb_cell_count(page);

  if (type != PDB_PG_LEAF && type != PDB_PG_INTERIOR)
    return v_err(v, "page %u: bad type %d", root, type);
  uint32_t dir_end = PDB_BT_DIR + 2u * (uint32_t)n;
  if (dir_end > db->page_size) return v_err(v, "page %u: directory overflow", root);
  uint32_t content = n ? pdb_rd16(page + 12) : db->page_size;
  if (content < dir_end || content > db->page_size)
    return v_err(v, "page %u: bad content offset", root);

  /* Validate cell bounds before dereferencing any slot or payload metadata. */
  for (int i = 0; i < n; i++) {
    uint32_t off = pdb_cell_slot(page, i);
    if (off < content || off > db->page_size - 2)
      return v_err(v, "page %u: invalid cell offset", root);
    uint32_t kl = pdb_rd16(page + off);
    if (kl > db->page_size - off - 2)
      return v_err(v, "page %u: invalid key length", root);
    if (expect_rowid_keys && kl != 8)
      return v_err(v, "page %u: bad rowid key length", root);
    if (!is_table && verify_index_key(v, page + off + 2, kl,
                                      (const pdb_keyctx *)ctx) != 0)
      return -1;
    uint32_t pos = off + 2 + kl;
    if (type == PDB_PG_INTERIOR) {
      if (db->page_size - pos < 4)
        return v_err(v, "page %u: truncated child pointer", root);
    } else {
      if (db->page_size - pos < 5)
        return v_err(v, "page %u: truncated payload header", root);
      uint8_t flag = page[pos];
      uint32_t len = pdb_rd32(page + pos + 1);
      if (len > INT_MAX || flag > 2)
        return v_err(v, "page %u: invalid payload header", root);
      if (!flag) {
        if (len > db->page_size - pos - 5)
          return v_err(v, "page %u: truncated payload", root);
      } else {
        if (db->page_size - pos < 13)
          return v_err(v, "page %u: truncated overflow header", root);
        uint32_t inline_len = pdb_rd32(page + pos + 9);
        if (inline_len > len || inline_len > db->page_size - pos - 13 ||
            !pdb_rd32(page + pos + 5))
          return v_err(v, "page %u: invalid overflow header", root);
      }
    }
  }

  if (type == PDB_PG_LEAF) {
    const uint8_t *prev = NULL;
    int prevlen = 0;
    for (int i = 0; i < n; i++) {
      const uint8_t *cell = pdb_cell_at(page, i);
      int klen = pdb_rd16(cell);
      const uint8_t *key = cell + 2;
      if (klen < 0 || (uint32_t)(cell - page) + 2u + (uint32_t)klen >
                          db->page_size)
        return v_err(v, "page %u: cell %d key out of bounds", root, i);
      if (expect_rowid_keys && klen != 8)
        return v_err(v, "page %u: rowid key has length %d", root, klen);
      if (prev) {
        int r = cmp(prev, prevlen, key, klen, ctx);
        if (r >= 0) return v_err(v, "page %u: keys not ascending at %d", root, i);
      }
      if (key_lo) {
        if (cmp(key_lo, lo_len, key, klen, ctx) > 0)
          return v_err(v, "page %u: key %d below lower bound", root, i);
      }
      if (key_hi) {
        if (cmp(key, klen, key_hi, hi_len, ctx) >= 0)
          return v_err(v, "page %u: key %d at/above upper bound", root, i);
      }
      prev = key;
      prevlen = klen;

      /* payload checks */
      if (is_table) {
        const uint8_t *pay;
        int plen;
        uint32_t ovf;
        pdb_leaf_cell_payload(cell, &pay, &plen, &ovf);
        if (!ovf && plen >= 2 && pay[0] == 0xFF && pay[1] == 0xFF)
          continue;
        /* Overflow pages belong to the tree too. Track every page so the
         * final leak check and duplicate/cycle checks include the chain. */
        if (ovf) {
          uint32_t next = ovf;
          while (next) {
            if (mark_page(v, next, "overflow") != 0) return -1;
            uint8_t *op = pdb_page_get(db, next);
            if (!op || op[0] != PDB_PG_OVERFLOW)
              return v_err(v, "page %u: bad overflow page %u", root, next);
            next = pdb_rd32(op + 4);
          }
        }
        pdb_buf full;
        pdb_buf_init(&full);
        int rc;
        if (ovf) rc = pdb_bt_read_payload(db, cell, &full);
        else rc = pdb_buf_append(&full, pay, (size_t)plen);
        if (rc != 0) {
          pdb_buf_free(&full);
          return v_err(v, "page %u: broken overflow chain", root);
        }
        pdb_value *vals = NULL;
        pdb_error e;
        pdb_err_clear(&e);
        /* column count comes from the table via ctx (pdb_table*) */
        pdb_table *t = (pdb_table *)ctx;
        if (pdb_row_decode(full.data, (int)full.len, t->ncols, &vals,
                           &e) != 0) {
          pdb_buf_free(&full);
          return v_err(v, "page %u: undecodable row: %s", root, e.msg);
        }
        pdb_values_free(vals, t->ncols);
        pdb_buf_free(&full);
      } else {
        const uint8_t *pay;
        int plen;
        uint32_t ovf;
        pdb_leaf_cell_payload(cell, &pay, &plen, &ovf);
        if (ovf) return v_err(v, "page %u: index cell with overflow", root);
        if (plen != 9) return v_err(v, "page %u: bad index payload", root);
        if (pay[0] != 0 && pay[0] != PDB_IDX_DEAD)
          return v_err(v, "page %u: bad index state", root);
      }
    }
    /* record leaf for the next-leaf chain check */
    if (v->nleaf == v->leaf_cap) {
      int nc = v->leaf_cap ? v->leaf_cap * 2 : 64;
      uint32_t *nl = (uint32_t *)realloc(v->leaf_seq,
                                         (size_t)nc * sizeof(uint32_t));
      if (!nl) return v_err(v, "out of memory");
      v->leaf_seq = nl;
      v->leaf_cap = nc;
    }
    v->leaf_seq[v->nleaf++] = root;
    return 0;
  }

  /* interior page */
  const uint8_t *prev = NULL;
  int prevlen = 0;
  uint32_t leftmost = pdb_rd32(page + PDB_BT_LEFTMOST);
  if (leftmost == 0) return v_err(v, "page %u: null leftmost child", root);
  for (int i = 0; i <= n; i++) {
    const uint8_t *ckey = NULL;
    int cklen = 0;
    uint32_t child;
    if (i == 0) {
      child = leftmost;
    } else {
      const uint8_t *cell = pdb_cell_at(page, i - 1);
      cklen = pdb_rd16(cell);
      ckey = cell + 2;
      child = pdb_rd32(cell + 2 + cklen);
      if (prev) {
        int r = cmp(prev, prevlen, ckey, cklen, ctx);
        if (r >= 0) return v_err(v, "page %u: separators not ascending", root);
      }
      prev = ckey;
      prevlen = cklen;
    }
    /* child range: [ckey (inclusive), next separator (exclusive)) */
    const uint8_t *clo = ckey ? ckey : key_lo;
    int clol = ckey ? cklen : lo_len;
    const uint8_t *chi = key_hi;
    int hih = hi_len;
    if (i < n) {
      const uint8_t *ncell = pdb_cell_at(page, i);
      int nkl = pdb_rd16(ncell);
      chi = ncell + 2;
      hih = nkl;
    }
    if (verify_tree(v, child, clo, clol, chi, hih, cmp, ctx, is_table,
                    expect_rowid_keys, depth + 1) != 0)
      return -1;
  }
  return 0;
}

/* Check each tree's leaf chain independently; different trees do not link. */
static int verify_leaf_chain(vctx *v) {
  for (int i = 0; i < v->nleaf; i++) {
    uint8_t *pg = pdb_page_get(v->db, v->leaf_seq[i]);
    if (!pg) return v_err(v, "cannot re-read leaf %u", v->leaf_seq[i]);
    uint32_t expected = i + 1 < v->nleaf ? v->leaf_seq[i + 1] : 0;
    uint32_t next = pdb_rd32(pg + PDB_BT_NEXT);
    if (next != expected)
      return v_err(v, "leaf %u: next link %u != expected %u", v->leaf_seq[i], next, expected);
  }
  v->nleaf = 0;
  return 0;
}

typedef struct {
  vctx *v;
  pdb_table *table;
  pdb_index *index;
  pdb_keyctx cmp;
} index_check;

static int make_index_key(index_check *c, const pdb_value *row, uint64_t rowid,
                          pdb_buf *out, int *has_null) {
  pdb_value vals[16];
  for (int i = 0; i < c->index->ncols; i++) vals[i] = row[c->index->cols[i]];
  if (pdb_key_encode(vals, NULL, c->index->ncols, out, has_null) != 0 ||
      (!*has_null && pdb_buf_put64(out, rowid) != 0))
    return pdb_fail(c->v->db, NULL, PDB_ERR_IO, "cannot encode index key");
  return 0;
}

/* For every live table row, the exact corresponding live index entry must
 * exist, except for rows with NULL in any indexed column. */
static int check_row_index(uint64_t rowid, pdb_value *row, void *arg) {
  index_check *c = arg;
  pdb_buf key; pdb_buf_init(&key); int has_null = 0;
  if (make_index_key(c, row, rowid, &key, &has_null) != 0) {
    pdb_buf_free(&key); return -1;
  }
  if (has_null) { pdb_buf_free(&key); return 0; }
  pdb_cursor cur; int found = 0;
  if (pdb_bt_find(c->v->db, c->index->root, key.data, (int)key.len,
                  pdb_index_cmp, &c->cmp, &cur, &found) != 0) {
    pdb_buf_free(&key); return -1;
  }
  if (!found) { pdb_buf_free(&key); return v_err(c->v, "index '%s': missing row %llu", c->index->name, (unsigned long long)rowid); }
  uint8_t *page = pdb_page_get(c->v->db, cur.leaf);
  if (!page) { pdb_buf_free(&key); return -1; }
  const uint8_t *cell = pdb_cell_at(page, cur.slot);
  uint32_t len = pdb_rd16(cell);
  const uint8_t *pay; int plen; uint32_t ovf;
  pdb_leaf_cell_payload(cell, &pay, &plen, &ovf);
  int ok = len == key.len && memcmp(cell + 2, key.data, len) == 0 &&
           !ovf && plen == 9 && pay[0] == 0 && pdb_rd64(pay + 1) == rowid;
  pdb_buf_free(&key);
  if (!ok) return v_err(c->v, "index '%s': missing or incorrect row %llu", c->index->name, (unsigned long long)rowid);
  return 0;
}

static int verify_index_rows(vctx *v, pdb_table *table, pdb_index *ix) {
  uint8_t types[16]; pdb_index_keyctx(table, ix, types);
  index_check c = { v, table, ix, { types, ix->ncols } };
  pdb_error err; pdb_err_clear(&err);
  if (pdb_table_scan(v->db, table, check_row_index, &c, &err) != 0) {
    if (err.code != PDB_OK) v->db->last = err;
    return -1;
  }
  pdb_cursor cur;
  if (pdb_bt_cursor_open(v->db, ix->root, NULL, 0, pdb_index_cmp, &c.cmp, &cur) != 0)
    return -1;
  pdb_buf previous; pdb_buf_init(&previous);
  const uint8_t *key, *pay; int kl, plen, rc; uint32_t ovf;
  while ((rc = pdb_bt_cursor_next(&cur, &key, &kl, &pay, &plen, &ovf)) == 1) {
    if (plen != 9 || ovf || kl < 8) { rc = v_err(v, "index '%s': invalid entry", ix->name); break; }
    uint64_t rowid = pdb_rd64(key + kl - 8);
    if (pdb_rd64(pay + 1) != rowid) { rc = v_err(v, "index '%s': rowid mismatch", ix->name); break; }
    if (pay[0] == PDB_IDX_DEAD) continue;
    if (pay[0] != 0) { rc = v_err(v, "index '%s': invalid state", ix->name); break; }
    if (ix->unique && previous.len == (size_t)kl - 8 &&
        previous.len && !memcmp(previous.data, key, previous.len)) {
      rc = v_err(v, "index '%s': duplicate unique key", ix->name); break;
    }
    pdb_buf copy; pdb_buf_init(&copy);
    if (pdb_buf_append(&copy, key, (size_t)kl) != 0) {
      pdb_buf_free(&copy); rc = pdb_fail(v->db, NULL, PDB_ERR_IO, "out of memory"); break;
    }
    pdb_buf_reset(&previous);
    if (ix->unique && pdb_buf_append(&previous, copy.data, copy.len - 8) != 0) {
      pdb_buf_free(&copy); rc = pdb_fail(v->db, NULL, PDB_ERR_IO, "out of memory"); break;
    }
    pdb_value *row = NULL; pdb_err_clear(&err);
    int present = pdb_row_fetch(v->db, table, rowid, &row, &err);
    if (present < 0) { if (err.code != PDB_OK) v->db->last = err; pdb_buf_free(&copy); rc = -1; break; }
    if (!present) { pdb_buf_free(&copy); rc = v_err(v, "index '%s': dangling row %llu", ix->name, (unsigned long long)rowid); break; }
    pdb_buf expected; pdb_buf_init(&expected); int has_null = 0;
    int enc = make_index_key(&c, row, rowid, &expected, &has_null);
    pdb_values_free(row, table->ncols);
    if (enc != 0) { pdb_buf_free(&copy); pdb_buf_free(&expected); rc = -1; break; }
    int matches = !has_null && copy.len == expected.len && !memcmp(copy.data, expected.data, copy.len);
    pdb_buf_free(&copy); pdb_buf_free(&expected);
    if (!matches) { rc = v_err(v, "index '%s': stale row %llu", ix->name, (unsigned long long)rowid); break; }
  }
  pdb_buf_free(&previous);
  return rc < 0 ? -1 : 0;
}

int pdb_verify_gate(pdb_db *db, pdb_error *err) {
  if (db && db->verify_failed)
    return pdb_fail(db, err, PDB_ERR_CORRUPT,
                    "database failed integrity verification; results cannot be trusted");
  return 0;
}

int pdb_verify(pdb_db *db, pdb_error *err) {
  if (!db) return -1;
  if (db->in_tx)
    return pdb_fail(db, err, PDB_ERR_BUSY,
                    "cannot verify inside a transaction");
  pdb_err_clear(err);
  /* bring the main file up to date so size/partition checks see the
   * committed state (no-op for read-only handles) */
  if ((db->flags & PDB_OPEN_WRITE) && db->frames_since_ckpt > 0) {
    if (pdb_checkpoint(db, err) != 0) {
      db->verify_failed = 1;
      return -1;
    }
  }

  vctx v;
  memset(&v, 0, sizeof(v));
  v.db = db;

  /* header sanity */
  if (db->page_size < PDB_MIN_PAGE_SIZE || db->page_size > PDB_MAX_PAGE_SIZE ||
      (db->page_size & (db->page_size - 1)) != 0) {
    db->verify_failed = 1;
    pdb_fail(db, err, PDB_ERR_CORRUPT, "bad page size %u", db->page_size);
    return -1;
  }
  struct stat st;
  if (fstat(db->fd, &st) != 0) {
    db->verify_failed = 1;
    return pdb_fail(db, err, PDB_ERR_IO, "stat failed");
  }
  if ((uint64_t)st.st_size != (uint64_t)db->page_count * db->page_size) {
    db->verify_failed = 1;
    return pdb_fail(db, err, PDB_ERR_CORRUPT,
                    "file size %lld != page_count %u * page_size %u",
                    (long long)st.st_size, db->page_count, db->page_size);
  }

  v.seen = (uint8_t *)calloc(((size_t)db->page_count + 7) / 8, 1);
  if (!v.seen) {
    db->verify_failed = 1;
    return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  }
  seen_set(&v, 0); /* header page */

  /* catalog chain */
  uint32_t pno = db->catalog_first;
  uint32_t guard = 0;
  while (pno) {
    if (mark_page(&v, pno, "catalog") != 0) goto fail;
    uint8_t *pg = pdb_page_get(db, pno);
    if (!pg) { v_err(&v, "cannot read catalog page %u", pno); goto fail; }
    uint32_t next = pdb_rd32(pg);
    uint32_t n = pdb_rd32(pg + 4);
    if (n > db->page_size - 8) {
      v_err(&v, "catalog page %u: bad size", pno);
      goto fail;
    }
    pno = next;
    if (++guard > db->page_count) {
      v_err(&v, "catalog chain too long");
      goto fail;
    }
  }

  /* Reject orphan index metadata before using its column references. */
  for (int i = 0; i < db->cat.nindexes; i++) {
    pdb_index *ix = db->cat.indexes[i];
    if (!pdb_schema_table(db, ix->table)) {
      v_err(&v, "index '%s': missing table", ix->name); goto fail;
    }
  }

  /* tables + indexes */
  for (int i = 0; i < db->cat.ntables; i++) {
    pdb_table *t = db->cat.tables[i];
    if (verify_tree(&v, t->root, NULL, 0, NULL, 0, pdb_rowid_cmp, t, 1, 1,
                    0) != 0 || verify_leaf_chain(&v) != 0)
      goto fail;
    for (int j = 0; j < db->cat.nindexes; j++) {
      pdb_index *ix = db->cat.indexes[j];
      if (strcmp(ix->table, t->name) != 0) continue;
      if (ix->ncols < 1 || ix->ncols > 16) {
        v_err(&v, "index '%s': too many columns", ix->name);
        goto fail;
      }
      for (int k = 0; k < ix->ncols; k++) {
        if (ix->cols[k] < 0 || ix->cols[k] >= t->ncols) {
          v_err(&v, "index '%s': invalid column", ix->name);
          goto fail;
        }
      }
      uint8_t types[16];
      pdb_index_keyctx(t, ix, types);
      pdb_keyctx kctx = { types, ix->ncols };
      if (verify_tree(&v, ix->root, NULL, 0, NULL, 0, pdb_index_cmp, &kctx, 0,
                      0, 0) != 0 || verify_leaf_chain(&v) != 0)
        goto fail;
    }
  }

  /* Structural validation comes first, then cross-check both directions. */
  for (int i = 0; i < db->cat.nindexes; i++) {
    pdb_index *ix = db->cat.indexes[i];
    pdb_table *t = pdb_schema_table(db, ix->table);
    if (verify_index_rows(&v, t, ix) != 0) goto fail;
  }

  /* freelist */
  pno = db->freelist_head;
  guard = 0;
  while (pno) {
    if (pno >= db->page_count) {
      v_err(&v, "freelist page %u out of range", pno);
      goto fail;
    }
    if (seen_get(&v, pno)) {
      v_err(&v, "freelist page %u referenced twice", pno);
      goto fail;
    }
    seen_set(&v, pno);
    uint8_t *pg = pdb_page_get(db, pno);
    if (!pg) { v_err(&v, "cannot read freelist page %u", pno); goto fail; }
    pno = pdb_rd32(pg);
    if (++guard > db->page_count) {
      v_err(&v, "freelist cycle");
      goto fail;
    }
  }

  /* every page must belong to exactly one structure */
  for (uint32_t i = 0; i < db->page_count; i++) {
    if (!seen_get(&v, i)) {
      v_err(&v, "page %u is not reachable (leaked)", i);
      goto fail;
    }
  }

  db->verify_failed = 0;
  free(v.seen);
  free(v.leaf_seq);
  return 0;
fail:
  db->verify_failed = 1;
  if (err && err->code == PDB_OK && db->last.code)
    *err = db->last;
  else if (err && err->code == PDB_OK)
    pdb_err_set(err, PDB_ERR_CORRUPT, "verification failed");
  free(v.seen);
  free(v.leaf_seq);
  return -1;
}
