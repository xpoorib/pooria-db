/* db.c — row operations (insert/update/delete/scan), the convenience row
 * API, and miscellaneous public entry points. */

#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- comparators --------------------------------------------------------- */

int pdb_rowid_cmp(const uint8_t *a, int alen, const uint8_t *b, int blen,
                  void *ctx) {
  (void)ctx;
  if (alen != 8 || blen != 8) return alen - blen;
  int c = memcmp(a, b, 8);
  return c < 0 ? -1 : (c > 0 ? 1 : 0);
}

/* ---- value coercion ------------------------------------------------------ */

int pdb_coerce(const pdb_value *v, uint8_t target, pdb_value *out,
               pdb_error *err) {
  if (target == PDB_T_NIL) {
    if (v->type != PDB_T_NIL) {
      pdb_fail(NULL, err, PDB_ERR_TYPE, "cannot store %s in a Nil column",
               pdb_type_name(v->type));
      return -1;
    }
    *out = pdb_nil();
    return 0;
  }
  if (v->type == target) { *out = pdb_value_clone(v); return 0; }
  if (target == PDB_T_NUM && v->type == PDB_T_INT) {
    *out = pdb_num((double)v->v.i);
    return 0;
  }
  if (target == PDB_T_INT && v->type == PDB_T_NUM) {
    double d = v->v.n;
    if (d >= -9223372036854775808.0 && d < 9223372036854775808.0 &&
        d == (double)(int64_t)d) {
      *out = pdb_int((int64_t)d);
      return 0;
    }
    pdb_fail(NULL, err, PDB_ERR_TYPE,
             "cannot store non-integral Num in an Int column");
    return -1;
  }
  pdb_fail(NULL, err, PDB_ERR_TYPE, "cannot store %s in a %s column",
           pdb_type_name(v->type), pdb_type_name(target));
  return -1;
}

const char *pdb_type_name(uint8_t t) {
  switch (t) {
    case PDB_T_NIL: return "Nil";
    case PDB_T_BOOL: return "Bool";
    case PDB_T_INT: return "Int";
    case PDB_T_NUM: return "Num";
    case PDB_T_TEXT: return "Text";
    default: return "?";
  }
}

static int check_notnull(pdb_db *db, pdb_table *t, const pdb_value *vals,
                         pdb_error *err) {
  for (int i = 0; i < t->ncols; i++)
    if ((t->cols[i].flags & PDB_F_NOTNULL) && vals[i].type == PDB_T_NIL)
      return pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                      "NOT NULL constraint failed: %s.%s", t->name,
                      t->cols[i].name);
  return 0;
}

/* ---- foreign keys -------------------------------------------------------- */

/* scan helpers (file scope: no nested functions) */
typedef struct {
  int col;
  const pdb_value *val;
  uint64_t except;
  pdb_table *self;      /* when set, rows with rowid == except are skipped */
  pdb_table *self_parent;
  int found;
} fk_scan_ctx;

static int fk_scan_match(uint64_t rowid, pdb_value *vals, void *c) {
  fk_scan_ctx *x = (fk_scan_ctx *)c;
  if (x->self && x->self == x->self_parent && rowid == x->except) return 0;
  if (vals[x->col].type != PDB_T_NIL &&
      pdb_value_equal(&vals[x->col], x->val)) {
    x->found = 1;
    return 1; /* stop */
  }
  return 0;
}

/* Is there a live parent row with parent.ref_col == val? */
static int fk_parent_exists(pdb_db *db, pdb_table *parent, int ref_col,
                            const pdb_value *val, int *exists,
                            pdb_error *err) {
  *exists = 0;
  if (val->type == PDB_T_NIL) { *exists = 1; return 0; } /* NULL fk ok */

  /* fast path: a unique single-column index on the referenced column */
  pdb_index *fast = NULL;
  for (int i = 0; i < db->cat.nindexes; i++) {
    pdb_index *ix = db->cat.indexes[i];
    if (ix->unique && ix->ncols == 1 &&
        strcmp(ix->table, parent->name) == 0 && ix->cols[0] == ref_col) {
      fast = ix;
      break;
    }
  }
  if (fast) {
    /* pdb_idx_lookup expects a full row indexed by ix->cols[] */
    pdb_value *row = (pdb_value *)calloc((size_t)parent->ncols,
                                         sizeof(pdb_value));
    if (!row) return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
    for (int i = 0; i < parent->ncols; i++) row[i] = pdb_nil();
    row[ref_col] = *val; /* borrowed for the lookup */
    uint64_t rowid;
    int r = pdb_idx_lookup(db, parent, fast, row, &rowid, err);
    free(row);
    if (r < 0) return -1;
    *exists = r;
    return 0;
  }
  /* slow path: scan */
  fk_scan_ctx fc;
  memset(&fc, 0, sizeof(fc));
  fc.col = ref_col;
  fc.val = val;
  if (pdb_table_scan(db, parent, fk_scan_match, &fc, err) < 0) return -1;
  *exists = fc.found;
  return 0;
}

/* Do child rows reference parent.ref_col == val (excluding self)? */
static int fk_children_reference(pdb_db *db, pdb_table *parent, int ref_col,
                                 const pdb_value *val, uint64_t except_rowid,
                                 int *found_out, pdb_error *err) {
  *found_out = 0;
  if (val->type == PDB_T_NIL) return 0;
  for (int i = 0; i < db->cat.ntables; i++) {
    pdb_table *child = db->cat.tables[i];
    for (int f = 0; f < child->nfks; f++) {
      if (strcmp(child->fks[f].ref_table, parent->name) != 0 ||
          child->fks[f].ref_col != ref_col)
        continue;
      int ccol = child->fks[f].child_col;
      /* fast path: an index on the child's fk column, when the child is
       * not the parent itself (self-references must exclude `except`) */
      pdb_index *fast = NULL;
      if (child != parent) {
        for (int k = 0; k < db->cat.nindexes; k++) {
          pdb_index *ix = db->cat.indexes[k];
          if (ix->ncols == 1 && strcmp(ix->table, child->name) == 0 &&
              ix->cols[0] == ccol) {
            fast = ix;
            break;
          }
        }
      }
      if (fast) {
        pdb_value *row = (pdb_value *)calloc((size_t)child->ncols,
                                             sizeof(pdb_value));
        if (!row) return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
        for (int i = 0; i < child->ncols; i++) row[i] = pdb_nil();
        row[ccol] = *val; /* borrowed for the lookup */
        uint64_t rowid;
        int r = pdb_idx_lookup(db, child, fast, row, &rowid, err);
        free(row);
        if (r < 0) return -1;
        if (r) { *found_out = 1; return 0; }
        continue;
      }
      /* slow path: scan the child */
      fk_scan_ctx c;
      memset(&c, 0, sizeof(c));
      c.col = ccol;
      c.val = val;
      c.except = except_rowid;
      c.self = child;
      c.self_parent = parent;
      if (pdb_table_scan(db, child, fk_scan_match, &c, err) < 0) return -1;
      if (c.found) { *found_out = 1; return 0; }
    }
  }
  return 0;
}

static int fk_check_insert(pdb_db *db, pdb_table *t, const pdb_value *vals,
                           pdb_error *err) {
  for (int f = 0; f < t->nfks; f++) {
    pdb_table *parent = pdb_schema_table(db, t->fks[f].ref_table);
    if (!parent)
      return pdb_fail(db, err, PDB_ERR_CORRUPT,
                      "referenced table '%s' missing", t->fks[f].ref_table);
    int exists = 0;
    if (fk_parent_exists(db, parent, t->fks[f].ref_col,
                         &vals[t->fks[f].child_col], &exists, err) != 0)
      return -1;
    if (!exists)
      return pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                      "FOREIGN KEY constraint failed: %s.%s -> %s.%s",
                      t->name, t->cols[t->fks[f].child_col].name,
                      parent->name, parent->cols[t->fks[f].ref_col].name);
  }
  return 0;
}

static int fk_check_parent_delete(pdb_db *db, pdb_table *t,
                                  const pdb_value *vals, uint64_t rowid,
                                  pdb_error *err) {
  for (int i = 0; i < t->ncols; i++) {
    /* for every fk in other tables pointing at (t, i) */
    int found = 0;
    if (fk_children_reference(db, t, i, &vals[i], rowid, &found, err) != 0)
      return -1;
    if (found)
      return pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                      "FOREIGN KEY constraint failed: %s row %llu is "
                      "referenced", t->name, (unsigned long long)rowid);
  }
  return 0;
}

/* ---- rowid derivation ---------------------------------------------------- */

int pdb_row_next_rowid(pdb_db *db, pdb_table *t, uint64_t *out,
                       pdb_error *err) {
  if (t->root == 0) { *out = 1; return 0; }
  uint32_t pno = t->root;
  for (;;) {
    uint8_t *page = pdb_page_get(db, pno);
    if (!page) return -1;
    int n = pdb_cell_count(page);
    if (page[PDB_BT_TYPE] == PDB_PG_INTERIOR) {
      if (n == 0) { *out = 1; return 0; }
      const uint8_t *c = pdb_cell_at(page, n - 1);
      int ck = pdb_rd16(c);
      pno = pdb_rd32(c + 2 + ck);
      continue;
    }
    if (page[PDB_BT_TYPE] != PDB_PG_LEAF)
      return pdb_fail(db, err, PDB_ERR_CORRUPT, "bad page type in table tree");
    if (n == 0) { *out = 1; return 0; }
    const uint8_t *last = pdb_cell_at(page, n - 1);
    int klen = pdb_rd16(last);
    if (klen != 8)
      return pdb_fail(db, err, PDB_ERR_CORRUPT, "bad rowid key length");
    *out = pdb_rd64(last + 2) + 1;
    return 0;
  }
}

/* ---- fetch ---------------------------------------------------------------- */

int pdb_row_fetch(pdb_db *db, pdb_table *t, uint64_t rowid,
                  pdb_value **vals, pdb_error *err) {
  *vals = NULL;
  if (t->root == 0) return 0;
  uint8_t key[8];
  pdb_rowid_key(rowid, key);
  pdb_cursor cur;
  int found = 0;
  if (pdb_bt_find(db, t->root, key, 8, pdb_rowid_cmp, NULL, &cur,
                  &found) != 0) {
    if (err) *err = db->last;
    return -1;
  }
  if (!found) return 0;
  const uint8_t *pay;
  int plen;
  uint32_t ovf;
  if (pdb_bt_payload(&cur, &pay, &plen, &ovf) != 1) {
    pdb_fail(db, err, PDB_ERR_CORRUPT, "cannot read row payload");
    return -1;
  }
  if (plen >= 2 && pay[0] == 0xFF && pay[1] == 0xFF) return 0; /* tombstone */
  pdb_buf full;
  pdb_buf_init(&full);
  if (ovf) {
    uint8_t *page = pdb_page_get(db, cur.leaf);
    if (!page) { pdb_buf_free(&full); if (err) *err = db->last; return -1; }
    const uint8_t *cell = pdb_cell_at(page, cur.slot);
    if (pdb_bt_read_payload(db, cell, &full) != 0) {
      pdb_buf_free(&full);
      if (err) *err = db->last;
      return -1;
    }
    int rc = pdb_row_decode(full.data, (int)full.len, t->ncols, vals, err);
    pdb_buf_free(&full);
    return rc == 0 ? 1 : -1;
  }
  int rc = pdb_row_decode(pay, plen, t->ncols, vals, err);
  return rc == 0 ? 1 : -1;
}

/* ---- insert ---------------------------------------------------------------- */

int pdb_row_insert(pdb_db *db, pdb_table *t, const pdb_value *vals,
                   uint64_t rowid_in, uint64_t *rowid_out, pdb_error *err) {
  if (check_notnull(db, t, vals, err) != 0) return -1;

  /* determine the rowid */
  uint64_t rowid = 0;
  if (t->pk_alias >= 0 && vals[t->pk_alias].type == PDB_T_INT) {
    if (vals[t->pk_alias].v.i < 0)
      return pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                      "primary key rowid must be non-negative");
    rowid = (uint64_t)vals[t->pk_alias].v.i;
  } else if (rowid_in != 0) {
    rowid = rowid_in;
  } else {
    if (pdb_row_next_rowid(db, t, &rowid, err) != 0) return -1;
  }

  /* A deleted row leaves a tombstone in the tree. Reuse it, but never
   * replace a live row with the same primary key. */
  pdb_value *existing = NULL;
  int exists = pdb_row_fetch(db, t, rowid, &existing, err);
  if (exists < 0) return -1;
  if (exists) {
    for (int i = 0; i < t->ncols; i++) pdb_value_free(&existing[i]);
    free(existing);
    return pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                    "rowid %llu already exists", (unsigned long long)rowid);
  }

  /* foreign keys: parent must exist (checked after the row lands so
   * self-referencing rows validate against themselves) */
  pdb_buf row;
  pdb_buf_init(&row);
  if (pdb_row_encode(vals, NULL, t->ncols, &row) != 0) {
    pdb_buf_free(&row);
    return pdb_fail(db, err, PDB_ERR_IO, "row encode failed");
  }
  uint8_t key[8];
  pdb_rowid_key(rowid, key);
  uint32_t old_root = t->root;
  int rc = pdb_bt_insert(db, &t->root, key, 8, row.data, (int)row.len,
                         pdb_rowid_cmp, NULL, 1, NULL);
  pdb_buf_free(&row);
  if (rc != 0) {
    if (db->last.code == PDB_ERR_EXISTS)
      pdb_fail(db, err, PDB_ERR_CONSTRAINT,
               "rowid %llu already exists", (unsigned long long)rowid);
    else if (err) *err = db->last;
    return -1;
  }
  if (t->root != old_root) db->cat_dirty = 1;

  /* indexes */
  pdb_index *ixs[64];
  int nix = pdb_schema_table_indexes(db, t->name, ixs, 64);
  for (int i = 0; i < nix; i++) {
    if (pdb_idx_insert(db, t, ixs[i], vals, rowid, err) != 0) return -1;
  }

  if (fk_check_insert(db, t, vals, err) != 0) return -1;

  *rowid_out = rowid;
  return 0;
}

/* ---- update ---------------------------------------------------------------- */

int pdb_row_update(pdb_db *db, pdb_table *t, uint64_t rowid,
                   const pdb_value *newvals, pdb_error *err) {
  pdb_value *oldvals = NULL;
  int r = pdb_row_fetch(db, t, rowid, &oldvals, err);
  if (r < 0) return -1;
  if (r == 0)
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "row %llu not found",
                    (unsigned long long)rowid);
  if (check_notnull(db, t, newvals, err) != 0) {
    pdb_values_free(oldvals, t->ncols);
    return -1;
  }
  /* primary-key alias (rowid) cannot change */
  if (t->pk_alias >= 0) {
    const pdb_value *nv = &newvals[t->pk_alias];
    if (nv->type == PDB_T_NIL || (nv->type == PDB_T_INT &&
        (uint64_t)nv->v.i != rowid)) {
      pdb_values_free(oldvals, t->ncols);
      return pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                      "cannot change primary key value of row %llu",
                      (unsigned long long)rowid);
    }
  }

  /* unique pre-checks (excluding this row) */
  pdb_index *ixs[64];
  int nix = pdb_schema_table_indexes(db, t->name, ixs, 64);
  for (int i = 0; i < nix; i++) {
    if (pdb_idx_check_unique(db, t, ixs[i], newvals, rowid, err) != 0) {
      pdb_values_free(oldvals, t->ncols);
      return -1;
    }
  }

  /* parent-side FK: if a referenced key column changed, no children may
   * reference the old value */
  for (int c = 0; c < t->ncols; c++) {
    if (pdb_value_equal(&oldvals[c], &newvals[c])) continue;
    int found = 0;
    if (fk_children_reference(db, t, c, &oldvals[c], rowid, &found,
                              err) != 0) {
      pdb_values_free(oldvals, t->ncols);
      return -1;
    }
    if (found) {
      pdb_values_free(oldvals, t->ncols);
      return pdb_fail(db, err, PDB_ERR_CONSTRAINT,
                      "FOREIGN KEY constraint failed: row %llu is "
                      "referenced", (unsigned long long)rowid);
    }
  }

  /* re-index changed index columns */
  for (int i = 0; i < nix; i++) {
    pdb_index *ix = ixs[i];
    int changed = 0;
    for (int j = 0; j < ix->ncols && !changed; j++)
      if (!pdb_value_equal(&oldvals[ix->cols[j]], &newvals[ix->cols[j]]))
        changed = 1;
    if (!changed) continue;
    if (pdb_idx_delete(db, t, ix, oldvals, rowid, err) != 0) {
      pdb_values_free(oldvals, t->ncols);
      return -1;
    }
  }

  /* replace the row payload */
  pdb_buf row;
  pdb_buf_init(&row);
  if (pdb_row_encode(newvals, NULL, t->ncols, &row) != 0) {
    pdb_buf_free(&row);
    pdb_values_free(oldvals, t->ncols);
    return pdb_fail(db, err, PDB_ERR_IO, "row encode failed");
  }
  uint8_t key[8];
  pdb_rowid_key(rowid, key);
  int rc = pdb_bt_replace(db, t->root, key, 8, row.data, (int)row.len,
                          pdb_rowid_cmp, NULL);
  pdb_buf_free(&row);
  if (rc != 0) {
    pdb_values_free(oldvals, t->ncols);
    if (err) *err = db->last;
    return -1;
  }

  for (int i = 0; i < nix; i++) {
    pdb_index *ix = ixs[i];
    int changed = 0;
    for (int j = 0; j < ix->ncols && !changed; j++)
      if (!pdb_value_equal(&oldvals[ix->cols[j]], &newvals[ix->cols[j]]))
        changed = 1;
    if (!changed) continue;
    if (pdb_idx_insert(db, t, ix, newvals, rowid, err) != 0) {
      pdb_values_free(oldvals, t->ncols);
      return -1;
    }
  }
  pdb_values_free(oldvals, t->ncols);

  /* child-side FK: new value must exist in the parent */
  if (fk_check_insert(db, t, newvals, err) != 0) return -1;
  return 0;
}

/* ---- delete ---------------------------------------------------------------- */

int pdb_row_delete(pdb_db *db, pdb_table *t, uint64_t rowid, pdb_error *err) {
  pdb_value *oldvals = NULL;
  int r = pdb_row_fetch(db, t, rowid, &oldvals, err);
  if (r < 0) return -1;
  if (r == 0)
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "row %llu not found",
                    (unsigned long long)rowid);

  /* parent-side FK: children must not reference this row */
  if (fk_check_parent_delete(db, t, oldvals, rowid, err) != 0) {
    pdb_values_free(oldvals, t->ncols);
    return -1;
  }

  pdb_index *ixs[64];
  int nix = pdb_schema_table_indexes(db, t->name, ixs, 64);
  for (int i = 0; i < nix; i++) {
    if (pdb_idx_delete(db, t, ixs[i], oldvals, rowid, err) != 0) {
      pdb_values_free(oldvals, t->ncols);
      return -1;
    }
  }

  /* tombstone the row cell (keeps the btree structure intact) */
  uint8_t tomb[2] = { 0xFF, 0xFF };
  uint8_t key[8];
  pdb_rowid_key(rowid, key);
  int rc = pdb_bt_replace(db, t->root, key, 8, tomb, 2, pdb_rowid_cmp, NULL);
  pdb_values_free(oldvals, t->ncols);
  if (rc != 0 && err) *err = db->last;
  return rc;
}

/* ---- scan ------------------------------------------------------------------ */

int pdb_table_scan(pdb_db *db, pdb_table *t, pdb_row_cb cb, void *ctx,
                   pdb_error *err) {
  if (t->root == 0) return 0;
  pdb_cursor cur;
  if (pdb_bt_cursor_open(db, t->root, NULL, 0, pdb_rowid_cmp, NULL,
                         &cur) != 0) {
    if (err) *err = db->last;
    return -1;
  }
  const uint8_t *k, *pay;
  int klen, plen;
  uint32_t ovf;
  int cursor_rc;
  while ((cursor_rc = pdb_bt_cursor_next(&cur, &k, &klen, &pay, &plen, &ovf)) == 1) {
    if (klen != 8) {
      pdb_fail(db, err, PDB_ERR_CORRUPT, "bad rowid key length");
      return -1;
    }
    uint64_t rowid = pdb_rd64(k);
    if (plen >= 2 && pay[0] == 0xFF && pay[1] == 0xFF) continue;
    pdb_value *vals = NULL;
    int rc;
    if (ovf) {
      uint8_t *page = pdb_page_get(db, cur.leaf);
      if (!page) { if (err) *err = db->last; return -1; }
      const uint8_t *cell = pdb_cell_at(page, cur.slot - 1);
      pdb_buf full;
      pdb_buf_init(&full);
      if (pdb_bt_read_payload(db, cell, &full) != 0) {
        pdb_buf_free(&full);
        if (err) *err = db->last;
        return -1;
      }
      rc = pdb_row_decode(full.data, (int)full.len, t->ncols, &vals, err);
      pdb_buf_free(&full);
    } else {
      rc = pdb_row_decode(pay, plen, t->ncols, &vals, err);
    }
    if (rc != 0) return -1;
    int cbr = cb(rowid, vals, ctx);
    pdb_values_free(vals, t->ncols);
    if (cbr < 0) return -1;
    if (cbr > 0) return 1; /* stopped early */
  }
  if (cursor_rc < 0) { if (err) *err = db->last; return -1; }
  return 0;
}

/* ---- convenience row API --------------------------------------------------- */

int pdb_insert_row(pdb_db *db, const char *table,
                   const char *const *cols, const pdb_value *vals, int ncols,
                   int64_t *rowid_out, pdb_error *err) {
  if (pdb_ensure_writable(db, err) != 0) return -1;
  pdb_table *t = pdb_schema_table(db, table);
  if (!t)
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "table '%s' does not exist",
                    table);
  pdb_value *row = (pdb_value *)calloc((size_t)t->ncols, sizeof(pdb_value));
  if (!row) return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  for (int i = 0; i < t->ncols; i++) row[i] = pdb_nil();

  for (int i = 0; i < ncols; i++) {
    int ci = -1;
    for (int j = 0; j < t->ncols; j++)
      if (strcmp(t->cols[j].name, cols[i]) == 0) { ci = j; break; }
    if (ci < 0) {
      pdb_values_free(row, t->ncols);
      return pdb_fail(db, err, PDB_ERR_ARG, "unknown column '%s'", cols[i]);
    }
    if (pdb_coerce(&vals[i], t->cols[ci].type, &row[ci], err) != 0) {
      pdb_values_free(row, t->ncols);
      return -1;
    }
  }
  /* fill omitted columns with their default (or NULL) */
  for (int i = 0; i < t->ncols; i++) {
    int given = 0;
    for (int j = 0; j < ncols && !given; j++)
      if (cols[j] && strcmp(cols[j], t->cols[i].name) == 0) given = 1;
    if (given) continue;
    if (t->cols[i].has_default)
      row[i] = pdb_value_clone(&t->cols[i].def);
    else
      row[i] = pdb_nil();
  }

  int started = 0;
  if (!db->in_tx) {
    if (pdb_tx_begin(db, 1, err) != 0) {
      pdb_values_free(row, t->ncols);
      return -1;
    }
    started = 1;
  }
  uint64_t rowid = 0;
  int rc = pdb_row_insert(db, t, row, 0, &rowid, err);
  pdb_values_free(row, t->ncols);
  if (rc != 0) {
    if (started) pdb_tx_rollback(db, NULL);
    return -1;
  }
  if (started && pdb_tx_commit(db, err) != 0) return -1;
  if (rowid_out) *rowid_out = (int64_t)rowid;
  return 0;
}

int pdb_table_names(pdb_db *db, char ***names, int *count, pdb_error *err) {
  if (pdb_verify_gate(db, err) != 0) return -1;
  int n = db->cat.ntables;
  char **arr = (char **)calloc((size_t)(n ? n : 1), sizeof(char *));
  if (!arr) return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  for (int i = 0; i < n; i++) {
    arr[i] = pdb_strdup(db->cat.tables[i]->name);
    if (!arr[i]) {
      for (int j = 0; j < i; j++) free(arr[j]);
      free(arr);
      return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
    }
  }
  /* simple insertion sort by name */
  for (int i = 1; i < n; i++) {
    char *v = arr[i];
    int j = i - 1;
    while (j >= 0 && strcmp(arr[j], v) > 0) { arr[j + 1] = arr[j]; j--; }
    arr[j + 1] = v;
  }
  *names = arr;
  *count = n;
  return 0;
}

void pdb_free_names(char **names, int count) {
  if (!names) return;
  for (int i = 0; i < count; i++) free(names[i]);
  free(names);
}

static void res_add_col(pdb_result *r, int i, const char *name) {
  r->colnames[i] = pdb_strdup(name);
}

int pdb_columns(pdb_db *db, const char *table, pdb_result *out,
                pdb_error *err) {
  if (pdb_verify_gate(db, err) != 0) return -1;
  pdb_table *t = pdb_schema_table(db, table);
  if (!t)
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "table '%s' does not exist",
                    table);
  memset(out, 0, sizeof(*out));
  out->stmt_kind = PDB_ST_SELECT;
  out->ncols = 6;
  out->colnames = (char **)calloc(6, sizeof(char *));
  out->nrows = t->ncols;
  out->cells = (pdb_value *)calloc((size_t)(t->ncols ? t->ncols : 1) * 6,
                                   sizeof(pdb_value));
  if (!out->colnames || !out->cells) {
    pdb_result_free(out);
    memset(out, 0, sizeof(*out));
    return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  }
  res_add_col(out, 0, "name");
  res_add_col(out, 1, "type");
  res_add_col(out, 2, "notnull");
  res_add_col(out, 3, "pk");
  res_add_col(out, 4, "unique");
  res_add_col(out, 5, "default");
  for (int i = 0; i < t->ncols; i++) {
    pdb_col *c = &t->cols[i];
    pdb_value *row = out->cells + (size_t)i * 6;
    row[0] = pdb_text(c->name);
    row[1] = pdb_text(pdb_type_name(c->type));
    row[2] = pdb_int((c->flags & PDB_F_NOTNULL) ? 1 : 0);
    row[3] = pdb_int((c->flags & PDB_F_PK) ? 1 : 0);
    row[4] = pdb_int((c->flags & PDB_F_UNIQUE) ? 1 : 0);
    if (c->has_default) {
      if (c->def.type == PDB_T_TEXT)
        row[5] = pdb_text_len(c->def.v.t.data, c->def.v.t.len);
      else if (c->def.type == PDB_T_INT) row[5] = pdb_text("0");
      else if (c->def.type == PDB_T_NUM) row[5] = pdb_text("0");
      else if (c->def.type == PDB_T_BOOL)
        row[5] = pdb_text(c->def.v.b ? "true" : "false");
      else row[5] = pdb_text("nil");
    } else {
      row[5] = pdb_text("");
    }
  }
  return 0;
}

void pdb_result_free(pdb_result *r) {
  if (!r) return;
  if (r->colnames) {
    for (int i = 0; i < r->ncols; i++) free(r->colnames[i]);
    free(r->colnames);
  }
  if (r->cells) {
    int n = r->nrows * r->ncols;
    for (int i = 0; i < n; i++) pdb_value_free(&r->cells[i]);
    free(r->cells);
  }
  memset(r, 0, sizeof(*r));
}

/* ---- VACUUM ---------------------------------------------------------------- */

/* Copy key+payload out of a live cursor entry, insert into `newroot`. */
static int rebuild_one(pdb_db *db, uint32_t *newroot, const uint8_t *k,
                       int klen, const uint8_t *p, int l,
                       pdb_keycmp_fn cmp, void *ctx, pdb_error *err) {
  uint8_t *kcopy = (uint8_t *)malloc((size_t)klen ? (size_t)klen : 1);
  if (!kcopy) return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  memcpy(kcopy, k, (size_t)klen);
  int rc = pdb_bt_insert(db, newroot, kcopy, klen, p, l, cmp, ctx, 0, NULL);
  free(kcopy);
  if (rc != 0) { if (err) *err = db->last; return -1; }
  return 0;
}

static int rebuild_tree(pdb_db *db, uint32_t *root, pdb_keycmp_fn cmp,
                        void *ctx, int is_table, pdb_error *err) {
  uint32_t old = *root;
  if (old == 0) return 0;
  uint32_t fresh = pdb_page_alloc(db);
  if (!fresh) return -1;
  uint8_t *pg = pdb_page_get(db, fresh);
  if (!pg) return -1;
  memset(pg, 0, db->page_size);
  pg[PDB_BT_TYPE] = PDB_PG_LEAF;
  pdb_page_dirty(db, fresh);

  pdb_cursor cur;
  if (pdb_bt_cursor_open(db, old, NULL, 0, cmp, ctx, &cur) != 0) {
    if (err) *err = db->last;
    return -1;
  }
  uint32_t newroot = fresh;
  const uint8_t *k, *pay;
  int klen, plen;
  uint32_t ovf;
  int cursor_rc;
  while ((cursor_rc = pdb_bt_cursor_next(&cur, &k, &klen, &pay, &plen, &ovf)) == 1) {
    if (!is_table && plen >= 9 && pay[0] == PDB_IDX_DEAD) continue;
    if (is_table && plen >= 2 && pay[0] == 0xFF && pay[1] == 0xFF) continue;
    pdb_buf full;
    pdb_buf_init(&full);
    const uint8_t *p = pay;
    int l = plen;
    if (ovf) {
      uint8_t *page = pdb_page_get(db, cur.leaf);
      if (!page) { pdb_buf_free(&full); if (err) *err = db->last; return -1; }
      const uint8_t *cell = pdb_cell_at(page, cur.slot - 1);
      if (pdb_bt_read_payload(db, cell, &full) != 0) {
        pdb_buf_free(&full);
        if (err) *err = db->last;
        return -1;
      }
      p = full.data;
      l = (int)full.len;
    } else {
      /* copy payload: inserting below may evict this page */
      if (pdb_buf_append(&full, pay, (size_t)plen) != 0) {
        pdb_buf_free(&full);
        if (err) *err = db->last;
        return -1;
      }
      p = full.data;
      l = plen;
    }
    int rc = rebuild_one(db, &newroot, k, klen, p, l, cmp, ctx, err);
    pdb_buf_free(&full);
    if (rc != 0) return -1;
  }
  if (cursor_rc < 0) { if (err) *err = db->last; return -1; }
  if (pdb_bt_free_tree(db, old) != 0) return -1;
  *root = newroot;
  return 0;
}

int pdb_vacuum(pdb_db *db, pdb_error *err) {
  if (pdb_ensure_writable(db, err) != 0) return -1;
  if (db->in_tx)
    return pdb_fail(db, err, PDB_ERR_TX, "cannot vacuum inside a transaction");
  if (pdb_tx_begin(db, 1, err) != 0) return -1;

  for (int i = 0; i < db->cat.ntables; i++) {
    pdb_table *t = db->cat.tables[i];
    uint32_t old = t->root;
    if (rebuild_tree(db, &t->root, pdb_rowid_cmp, NULL, 1, err) != 0)
      goto fail;
    if (t->root != old) db->cat_dirty = 1;
    pdb_index *ixs[64];
    int nix = pdb_schema_table_indexes(db, t->name, ixs, 64);
    for (int j = 0; j < nix; j++) {
      pdb_index *ix = ixs[j];
      uint32_t iold = ix->root;
      uint8_t types[16];
      pdb_index_keyctx(t, ix, types);
      pdb_keyctx kctx = { types, ix->ncols };
      if (rebuild_tree(db, &ix->root, pdb_index_cmp, &kctx, 0, err) != 0)
        goto fail;
      if (ix->root != iold) db->cat_dirty = 1;
    }
  }
  if (pdb_tx_commit(db, err) != 0) return -1;
  return 0;
fail:
  pdb_tx_rollback(db, NULL);
  return -1;
}

/* ---- backup ---------------------------------------------------------------- */

int pdb_backup(const char *src, const char *dst, pdb_error *err) {
  pdb_err_clear(err);
  if (!src || !dst || !*src || !*dst) {
    pdb_err_set(err, PDB_ERR_ARG, "backup requires source and destination paths");
    return -1;
  }
  size_t wal_len = strlen(dst) + 5;
  char *dst_wal = (char *)malloc(wal_len);
  if (!dst_wal) { pdb_err_set(err, PDB_ERR_IO, "out of memory"); return -1; }
  snprintf(dst_wal, wal_len, "%s-wal", dst);
  struct stat wal_st;
  if (lstat(dst_wal, &wal_st) == 0 || errno != ENOENT) {
    pdb_err_set(err, PDB_ERR_IO, "backup destination WAL already exists or cannot be inspected");
    free(dst_wal); return -1;
  }
  free(dst_wal);
  pdb_db *db = pdb_open(src, PDB_OPEN_READ | PDB_OPEN_WRITE, err);
  if (!db) return -1;
  /* Keep the exclusive handle lock from checkpoint through publication. */
  if (pdb_checkpoint(db, err) != 0) {
    pdb_close(db);
    return -1;
  }
  int in = db->fd;
  if (lseek(in, 0, SEEK_SET) < 0) {
    pdb_err_set(err, PDB_ERR_IO, "backup seek failed: %s", strerror(errno));
    pdb_close(db);
    return -1;
  }
  size_t tmplen = strlen(dst) + 12;
  char *tmp = (char *)malloc(tmplen);
  if (!tmp) { pdb_close(db); pdb_err_set(err, PDB_ERR_IO, "out of memory"); return -1; }
  snprintf(tmp, tmplen, "%s.tmp.XXXXXX", dst);
  int out = mkstemp(tmp);
  if (out < 0) {
    pdb_err_set(err, PDB_ERR_IO, "cannot create '%s': %s", tmp,
                strerror(errno));
    free(tmp); pdb_close(db);
    return -1;
  }
  char buf[65536];
  ssize_t r;
  while ((r = read(in, buf, sizeof(buf))) > 0) {
    ssize_t off = 0;
    while (off < r) {
      ssize_t w = write(out, buf + off, (size_t)(r - off));
      if (w <= 0) {
        if (w < 0 && errno == EINTR) continue;
        pdb_err_set(err, PDB_ERR_IO, "backup write failed: %s",
                    strerror(errno));
        pdb_close(db); close(out); unlink(tmp); free(tmp);
        return -1;
      }
      off += w;
    }
  }
  if (r < 0) {
    pdb_err_set(err, PDB_ERR_IO, "backup read failed: %s", strerror(errno));
    pdb_close(db); close(out); unlink(tmp); free(tmp);
    return -1;
  }
  if (fsync(out) != 0) {
    pdb_err_set(err, PDB_ERR_IO, "backup fsync failed: %s", strerror(errno));
    pdb_close(db); close(out); unlink(tmp); free(tmp); return -1;
  }
  if (close(out) != 0) {
    pdb_err_set(err, PDB_ERR_IO, "backup close failed: %s", strerror(errno));
    pdb_close(db); unlink(tmp); free(tmp); return -1;
  }
  /* link is atomic and refuses to replace an existing destination. */
  if (link(tmp, dst) != 0) {
    pdb_err_set(err, PDB_ERR_IO, "cannot create backup '%s': %s", dst,
                strerror(errno));
    pdb_close(db); unlink(tmp); free(tmp);
    return -1;
  }
  unlink(tmp);
  free(tmp);
  pdb_close(db);
  return 0;
}

/* ---- users ------------------------------------------------------------------ */

int pdb_user_add(pdb_db *db, const char *name, const char *pass, int role,
                 pdb_error *err) {
  if (!db || !name || !pass) return pdb_fail(db, err, PDB_ERR_ARG, "bad args");
  if (role != PDB_ROLE_READ && role != PDB_ROLE_WRITE && role != PDB_ROLE_ADMIN)
    return pdb_fail(db, err, PDB_ERR_ARG, "role must be read/write/admin");
  int started = 0;
  if (!db->in_tx) {
    if (pdb_tx_begin(db, 1, err) != 0) return -1;
    started = 1;
  }
  int rc = pdb_schema_add_user(db, name, pass, role, err);
  if (rc != 0) {
    if (started) pdb_tx_rollback(db, NULL);
    return -1;
  }
  if (started && pdb_tx_commit(db, err) != 0) return -1;
  return 0;
}

int pdb_user_remove(pdb_db *db, const char *name, pdb_error *err) {
  if (!db || !name) return pdb_fail(db, err, PDB_ERR_ARG, "bad args");
  int started = 0;
  if (!db->in_tx) {
    if (pdb_tx_begin(db, 1, err) != 0) return -1;
    started = 1;
  }
  int rc = pdb_schema_del_user(db, name, err);
  if (rc != 0) {
    if (started) pdb_tx_rollback(db, NULL);
    return -1;
  }
  if (started && pdb_tx_commit(db, err) != 0) return -1;
  return 0;
}

int pdb_user_list(pdb_db *db, pdb_result *out, pdb_error *err) {
  if (!db || !out) return pdb_fail(db, err, PDB_ERR_ARG, "bad args");
  memset(out, 0, sizeof(*out));
  out->stmt_kind = PDB_ST_OTHER;
  out->ncols = 2;
  out->colnames = (char **)calloc(2, sizeof(char *));
  out->nrows = db->cat.nusers;
  out->cells = (pdb_value *)calloc((size_t)(db->cat.nusers ? db->cat.nusers * 2 : 2),
                                   sizeof(pdb_value));
  if (!out->colnames || !out->cells)
    return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
  out->colnames[0] = pdb_strdup("name");
  out->colnames[1] = pdb_strdup("role");
  for (int i = 0; i < db->cat.nusers; i++) {
    pdb_user *u = db->cat.users[i];
    out->cells[i * 2] = pdb_text(u->name);
    const char *rn = u->role == PDB_ROLE_ADMIN ? "admin" :
                     u->role == PDB_ROLE_WRITE ? "write" : "read";
    out->cells[i * 2 + 1] = pdb_text(rn);
  }
  return 0;
}
