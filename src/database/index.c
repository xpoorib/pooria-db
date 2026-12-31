/* index.c — secondary/unique index maintenance.
 *
 * Index key = [order-preserving value bytes for each indexed column]
 *             [u64be rowid]          — always unique as a btree key
 * Index payload = [u8 state][u64be rowid]
 *   state 0 = live, PDB_IDX_DEAD = tombstoned (row deleted or updated)
 *
 * Rows with a NULL in any indexed column are not indexed (SQL semantics);
 * unique indexes therefore allow multiple NULLs.
 */

#include "internal.h"

#define IDX_MAX_COLS 16

typedef pdb_idx_kctx idx_keyctx;

static void idx_types(const pdb_table *t, const pdb_index *ix,
                      uint8_t *types) {
  for (int j = 0; j < ix->ncols; j++)
    types[j] = t->cols[ix->cols[j]].type;
}

void pdb_index_keyctx(pdb_table *t, pdb_index *ix, uint8_t *types) {
  idx_types(t, ix, types);
}

int pdb_index_cmp(const uint8_t *a, int alen, const uint8_t *b, int blen,
                  void *ctx) {
  const idx_keyctx *k = (const idx_keyctx *)ctx;
  int r = pdb_key_cmp(a, alen, b, blen, k->types, k->ncols);
  if (r != 0) return r;
  /* equal value parts: break ties on the trailing rowid (both keys carry
   * one; prefix keys are never used — range starts pad with rowid 0) */
  if (alen < 8 || blen < 8) return alen - blen;
  int c = memcmp(a + alen - 8, b + blen - 8, 8);
  return c < 0 ? -1 : (c > 0 ? 1 : 0);
}

static int idx_payload(uint8_t out[9], uint8_t state, uint64_t rowid) {
  out[0] = state;
  pdb_wr64(out + 1, rowid);
  return 9;
}

/* gather the indexed columns of a row */
static void idx_gather(const pdb_table *t, const pdb_index *ix,
                       const pdb_value *row, pdb_value *ivals) {
  for (int j = 0; j < ix->ncols; j++)
    ivals[j] = row[ix->cols[j]];
}

static int idx_any_null(const pdb_index *ix, const pdb_value *ivals) {
  for (int j = 0; j < ix->ncols; j++)
    if (ivals[j].type == PDB_T_NIL) return 1;
  return 0;
}

/* Build the full btree key: values + rowid. */
static int idx_build_key(const pdb_index *ix, const pdb_value *ivals,
                         uint64_t rowid, pdb_buf *key, int *any_null) {
  if (pdb_key_encode(ivals, NULL, ix->ncols, key, any_null) != 0) return -1;
  if (*any_null) return 0;
  if (pdb_buf_put64(key, rowid) != 0) return -1;
  return 0;
}

int pdb_idx_insert(pdb_db *db, pdb_table *t, pdb_index *ix,
                   const pdb_value *row, uint64_t rowid, pdb_error *err) {
  if (ix->ncols > IDX_MAX_COLS)
    return pdb_fail(db, err, PDB_ERR_ARG, "too many index columns");
  uint8_t types[IDX_MAX_COLS];
  idx_types(t, ix, types);
  idx_keyctx kctx = { types, ix->ncols };
  pdb_value ivals[IDX_MAX_COLS];
  idx_gather(t, ix, row, ivals);

  pdb_buf key;
  pdb_buf_init(&key);
  int any_null = 0;
  if (idx_build_key(ix, ivals, rowid, &key, &any_null) != 0) {
    pdb_buf_free(&key);
    return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  }
  if (any_null) { pdb_buf_free(&key); return 0; } /* NULLs not indexed */

  /* Never turn an allocation or corrupt-index read failure into a successful
   * uniqueness check. */
  if (ix->unique) {
    pdb_cursor cur;
    pdb_buf start;
    pdb_buf_init(&start);
    int n = 0;
    if (pdb_key_encode(ivals, NULL, ix->ncols, &start, &n) != 0 ||
        pdb_buf_put64(&start, 0) != 0) {
      pdb_buf_free(&key); pdb_buf_free(&start);
      return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
    }
    if (pdb_bt_cursor_open(db, ix->root, start.data, (int)start.len,
                           pdb_index_cmp, &kctx, &cur) != 0) {
      pdb_buf_free(&key); pdb_buf_free(&start);
      if (err) *err = db->last;
      return -1;
    }
    const uint8_t *ek, *ep;
    int ekl, epl, scan_rc;
    uint32_t eovf;
    while ((scan_rc = pdb_bt_cursor_next(&cur, &ek, &ekl, &ep, &epl, &eovf)) == 1) {
      if (pdb_key_cmp(ek, ekl, key.data, (int)key.len - 8, types,
                      ix->ncols) != 0) break;
      if (epl >= 9 && ep[0] == 0 && pdb_rd64(ep + 1) != rowid) {
        pdb_buf_free(&key); pdb_buf_free(&start);
        return pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                        "UNIQUE constraint failed: index '%s'", ix->name);
      }
    }
    pdb_buf_free(&start);
    if (scan_rc < 0) {
      pdb_buf_free(&key);
      if (err) *err = db->last;
      return -1;
    }
  }

  uint32_t old_root = ix->root;
  /* if an entry for this exact key exists it must be a tombstone: revive */
  pdb_cursor cur;
  int found = 0;
  if (pdb_bt_find(db, ix->root, key.data, (int)key.len, pdb_index_cmp, &kctx,
                  &cur, &found) != 0) {
    pdb_buf_free(&key);
    if (err) *err = db->last;
    return -1;
  }
  uint8_t pay[9];
  idx_payload(pay, 0, rowid);
  if (found) {
    const uint8_t *ep;
    int epl;
    uint32_t eovf;
    if (pdb_bt_payload(&cur, &ep, &epl, &eovf) == 1 && epl >= 9 &&
        ep[0] == 0) {
      pdb_buf_free(&key);
      return pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                      "UNIQUE constraint failed: index '%s'", ix->name);
    }
    if (pdb_bt_replace(db, ix->root, key.data, (int)key.len, pay, 9,
                       pdb_index_cmp, &kctx) != 0) {
      pdb_buf_free(&key);
      if (err) *err = db->last;
      return -1;
    }
  } else {
    if (pdb_bt_insert(db, &ix->root, key.data, (int)key.len, pay, 9,
                      pdb_index_cmp, &kctx, 0, NULL) != 0) {
      pdb_buf_free(&key);
      if (err) *err = db->last;
      return -1;
    }
  }
  pdb_buf_free(&key);
  if (ix->root != old_root) db->cat_dirty = 1;
  return 0;
}

int pdb_idx_delete(pdb_db *db, pdb_table *t, pdb_index *ix,
                   const pdb_value *row, uint64_t rowid, pdb_error *err) {
  if (ix->ncols > IDX_MAX_COLS)
    return pdb_fail(db, err, PDB_ERR_ARG, "too many index columns");
  uint8_t types[IDX_MAX_COLS];
  idx_types(t, ix, types);
  idx_keyctx kctx = { types, ix->ncols };
  pdb_value ivals[IDX_MAX_COLS];
  idx_gather(t, ix, row, ivals);

  pdb_buf key;
  pdb_buf_init(&key);
  int any_null = 0;
  if (idx_build_key(ix, ivals, rowid, &key, &any_null) != 0) {
    pdb_buf_free(&key);
    return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  }
  if (any_null) { pdb_buf_free(&key); return 0; }

  pdb_cursor cur;
  int found = 0;
  int r = pdb_bt_find(db, ix->root, key.data, (int)key.len, pdb_index_cmp, &kctx,
                      &cur, &found);
  if (r != 0) {
    pdb_buf_free(&key);
    if (err) *err = db->last;
    return -1;
  }
  if (!found) { pdb_buf_free(&key); return 0; } /* nothing to tombstone */
  uint8_t pay[9];
  idx_payload(pay, PDB_IDX_DEAD, rowid);
  int rc = pdb_bt_replace(db, ix->root, key.data, (int)key.len, pay, 9,
                          pdb_index_cmp, &kctx);
  pdb_buf_free(&key);
  if (rc != 0 && err) *err = db->last;
  return rc;
}

int pdb_idx_lookup(pdb_db *db, pdb_table *t, pdb_index *ix,
                   const pdb_value *vals, uint64_t *out, pdb_error *err) {
  if (ix->ncols > IDX_MAX_COLS)
    return pdb_fail(db, err, PDB_ERR_ARG, "too many index columns");
  uint8_t types[IDX_MAX_COLS];
  idx_types(t, ix, types);
  idx_keyctx kctx = { types, ix->ncols };

  pdb_value ivals[IDX_MAX_COLS];
  for (int j = 0; j < ix->ncols; j++) ivals[j] = vals[ix->cols[j]];
  if (idx_any_null(ix, ivals)) return 0; /* NULL never matches */

  pdb_buf start;
  pdb_buf_init(&start);
  int n = 0;
  if (pdb_key_encode(ivals, NULL, ix->ncols, &start, &n) != 0 ||
      pdb_buf_put64(&start, 0) != 0) {
    pdb_buf_free(&start);
    return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  }
  pdb_cursor cur;
  if (pdb_bt_cursor_open(db, ix->root, start.data, (int)start.len,
                         pdb_index_cmp, &kctx, &cur) != 0) {
    pdb_buf_free(&start);
    if (err) *err = db->last;
    return -1;
  }
  const uint8_t *ek, *ep;
  int ekl, epl;
  uint32_t eovf;
  int hit = 0;
  int scan_rc = pdb_bt_cursor_next(&cur, &ek, &ekl, &ep, &epl, &eovf);
  if (scan_rc < 0) { pdb_buf_free(&start); if (err) *err = db->last; return -1; }
  if (scan_rc == 1 &&
      pdb_key_cmp(ek, ekl, start.data, (int)start.len - 8, types,
                  ix->ncols) == 0 &&
      epl >= 9 && ep[0] == 0) {
    *out = pdb_rd64(ep + 1);
    hit = 1;
  }
  pdb_buf_free(&start);
  return hit;
}

int pdb_idx_check_unique(pdb_db *db, pdb_table *t, pdb_index *ix,
                         const pdb_value *row, uint64_t except_rowid,
                         pdb_error *err) {
  if (!ix->unique) return 0;
  if (ix->ncols > IDX_MAX_COLS)
    return pdb_fail(db, err, PDB_ERR_ARG, "too many index columns");
  uint8_t types[IDX_MAX_COLS];
  idx_types(t, ix, types);
  idx_keyctx kctx = { types, ix->ncols };
  pdb_value ivals[IDX_MAX_COLS];
  idx_gather(t, ix, row, ivals);
  if (idx_any_null(ix, ivals)) return 0;

  pdb_buf start;
  pdb_buf_init(&start);
  int n = 0;
  if (pdb_key_encode(ivals, NULL, ix->ncols, &start, &n) != 0 ||
      pdb_buf_put64(&start, 0) != 0) {
    pdb_buf_free(&start);
    return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  }
  pdb_cursor cur;
  if (pdb_bt_cursor_open(db, ix->root, start.data, (int)start.len,
                         pdb_index_cmp, &kctx, &cur) != 0) {
    pdb_buf_free(&start);
    if (err) *err = db->last;
    return -1;
  }
  int rc = 0;
  const uint8_t *ek, *ep;
  int ekl, epl;
  uint32_t eovf;
  int scan_rc;
  while ((scan_rc = pdb_bt_cursor_next(&cur, &ek, &ekl, &ep, &epl, &eovf)) == 1) {
    if (pdb_key_cmp(ek, ekl, start.data, (int)start.len - 8, types,
                    ix->ncols) != 0)
      break;
    if (epl >= 9 && ep[0] == 0) {
      uint64_t other = pdb_rd64(ep + 1);
      if (other != except_rowid) {
        pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                 "UNIQUE constraint failed: index '%s'", ix->name);
        rc = -1;
        break;
      }
    }
  }
  pdb_buf_free(&start);
  if (scan_rc < 0) { if (err) *err = db->last; return -1; }
  return rc;
}
