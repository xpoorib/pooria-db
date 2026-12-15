/* recovery.c — crash recovery (WAL replay lives in wal.c: pdb_wal_recover,
 * invoked by pdb_open) plus full database integrity verification.
 *
 * pdb_verify walks every structure the engine can address — header CRC,
 * catalog chain, each btree (bounds, ordering, payload decoding, overflow
 * chains), the freelist — and proves the pages partition the file exactly.
 */

#include "internal.h"

#include <stdarg.h>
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
        if (plen >= 2 && pay[0] == 0xFF && pay[1] == 0xFF) {
          if (ovf) return v_err(v, "page %u: tombstone with overflow", root);
          continue;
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

int pdb_verify(pdb_db *db, pdb_error *err) {
  if (!db) return -1;
  if (db->in_tx)
    return pdb_fail(db, err, PDB_ERR_BUSY,
                    "cannot verify inside a transaction");
  pdb_err_clear(err);
  /* bring the main file up to date so size/partition checks see the
   * committed state (no-op for read-only handles) */
  if ((db->flags & PDB_OPEN_WRITE) && db->frames_since_ckpt > 0) {
    if (pdb_checkpoint(db, err) != 0) return -1;
  }

  vctx v;
  memset(&v, 0, sizeof(v));
  v.db = db;

  /* header sanity */
  if (db->page_size < PDB_MIN_PAGE_SIZE || db->page_size > PDB_MAX_PAGE_SIZE ||
      (db->page_size & (db->page_size - 1)) != 0) {
    pdb_fail(db, err, PDB_ERR_CORRUPT, "bad page size %u", db->page_size);
    return -1;
  }
  struct stat st;
  if (fstat(db->fd, &st) != 0)
    return pdb_fail(db, err, PDB_ERR_IO, "stat failed");
  if ((uint64_t)st.st_size != (uint64_t)db->page_count * db->page_size)
    return pdb_fail(db, err, PDB_ERR_CORRUPT,
                    "file size %lld != page_count %u * page_size %u",
                    (long long)st.st_size, db->page_count, db->page_size);

  v.seen = (uint8_t *)calloc((db->page_count + 7) / 8, 1);
  if (!v.seen) return pdb_fail(db, err, PDB_ERR_IO, "out of memory");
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

  /* tables + indexes */
  for (int i = 0; i < db->cat.ntables; i++) {
    pdb_table *t = db->cat.tables[i];
    if (verify_tree(&v, t->root, NULL, 0, NULL, 0, pdb_rowid_cmp, t, 1, 1,
                    0) != 0)
      goto fail;
    pdb_index *ixs[64];
    int nix = pdb_schema_table_indexes(db, t->name, ixs, 64);
    for (int j = 0; j < nix; j++) {
      pdb_index *ix = ixs[j];
      if (ix->ncols > 16) {
        v_err(&v, "index '%s': too many columns", ix->name);
        goto fail;
      }
      uint8_t types[16];
      pdb_index_keyctx(t, ix, types);
      pdb_keyctx kctx = { types, ix->ncols };
      if (verify_tree(&v, ix->root, NULL, 0, NULL, 0, pdb_index_cmp, &kctx, 0,
                      0, 0) != 0)
        goto fail;
    }
  }

  /* next-leaf chain must follow ascending leaf order */
  for (int i = 0; i + 1 < v.nleaf; i++) {
    uint8_t *pg = pdb_page_get(db, v.leaf_seq[i]);
    if (!pg) { v_err(&v, "cannot re-read leaf %u", v.leaf_seq[i]); goto fail; }
    uint32_t nx = pdb_rd32(pg + PDB_BT_NEXT);
    if (nx != v.leaf_seq[i + 1]) {
      v_err(&v, "leaf %u: next link %u != expected %u", v.leaf_seq[i], nx,
            v.leaf_seq[i + 1]);
      goto fail;
    }
  }
  if (v.nleaf > 0) {
    uint8_t *pg = pdb_page_get(db, v.leaf_seq[v.nleaf - 1]);
    if (!pg) { v_err(&v, "cannot re-read leaf"); goto fail; }
    if (pdb_rd32(pg + PDB_BT_NEXT) != 0) {
      v_err(&v, "last leaf has a next link");
      goto fail;
    }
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

  free(v.seen);
  free(v.leaf_seq);
  return 0;
fail:
  if (err && err->code == PDB_OK && db->last.code)
    *err = db->last;
  else if (err && err->code == PDB_OK)
    pdb_err_set(err, PDB_ERR_CORRUPT, "verification failed");
  free(v.seen);
  free(v.leaf_seq);
  return -1;
}
