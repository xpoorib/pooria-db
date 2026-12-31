/* btree.c — B+tree: search, insert with split, replace, range cursors.
 *
 * Design notes:
 *  - Keys are opaque byte strings ordered by a caller-supplied comparator
 *    (rowid trees use memcmp on big-endian u64; index trees decode their
 *    schema; the catalog does not use btrees).
 *  - Deletes are tombstones at the record layer: the tree structure is
 *    only ever grown (splits), never rebalanced. This keeps separator
 *    invariants exact and makes the code compact and robust; space from
 *    deleted entries is reclaimed by VACUUM (see pdb_vacuum).
 *  - Leaf cells carry payloads; payloads larger than a page spill into an
 *    overflow page chain.
 */

#include "internal.h"

#include <limits.h>

#define BT_MAX_DEPTH 32

typedef struct {
  uint32_t pno;
  int child_idx;      /* cell index of the child we descended into, -1 = leftmost */
} bt_frame;

static int bt_bad(pdb_db *db, const char *msg) {
  return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "%s", msg);
}

/* Validate the directory and all cell extents before search, cursor access,
 * compaction or splitting can dereference offsets supplied by the file. */
static int bt_validate_page(pdb_db *db, const uint8_t *page,
                            pdb_keycmp_fn cmp) {
  int type = page[PDB_BT_TYPE];
  if (type != PDB_PG_LEAF && type != PDB_PG_INTERIOR)
    return bt_bad(db, "bad page type in btree");
  uint32_t n = pdb_cell_count(page);
  uint32_t dir_end = PDB_BT_DIR + 2u * n;
  if (dir_end > db->page_size) return bt_bad(db, "btree directory overflow");
  uint32_t content = n ? pdb_rd16(page + 12) : db->page_size;
  if (content < dir_end || content > db->page_size)
    return bt_bad(db, "bad btree content offset");
  for (uint32_t i = 0; i < n; i++) {
    uint32_t off = pdb_cell_slot(page, (int)i);
    if (off < content || off > db->page_size - 2)
      return bt_bad(db, "bad btree cell offset");
    uint32_t kl = pdb_rd16(page + off);
    if (kl > db->page_size - off - 2 || (cmp == pdb_rowid_cmp && kl != 8))
      return bt_bad(db, "bad btree key length");
    uint32_t pos = off + 2 + kl;
    if (type == PDB_PG_INTERIOR) {
      if (db->page_size - pos < 4) return bt_bad(db, "truncated child pointer");
    } else {
      if (db->page_size - pos < 5) return bt_bad(db, "truncated payload header");
      uint8_t flag = page[pos];
      uint32_t len = pdb_rd32(page + pos + 1);
      if (flag > 2 || len > INT_MAX) return bt_bad(db, "bad payload header");
      if (!flag) {
        if (len > db->page_size - pos - 5) return bt_bad(db, "truncated payload");
      } else {
        if (db->page_size - pos < 13) return bt_bad(db, "truncated overflow header");
        uint32_t ilen = pdb_rd32(page + pos + 9);
        if (ilen > len || ilen > db->page_size - pos - 13 ||
            !pdb_rd32(page + pos + 5)) return bt_bad(db, "bad overflow header");
      }
    }
  }
  return 0;
}

/* extract key pointer from a cell */
static const uint8_t *cell_key(const uint8_t *cell, int *klen) {
  *klen = pdb_rd16(cell);
  return cell + 2;
}

/* first index with cmp(k[i], target) >= (or >) `strict` */
static int bt_search(const uint8_t *page, const uint8_t *key, int klen,
                     pdb_keycmp_fn cmp, void *ctx, int strict, int *found) {
  int n = pdb_cell_count(page);
  int lo = 0, hi = n;
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    const uint8_t *c = pdb_cell_at((uint8_t *)page, mid);
    int cklen;
    const uint8_t *ck = cell_key(c, &cklen);
    int r = cmp(ck, cklen, key, klen, ctx);
    if (strict ? (r <= 0) : (r < 0)) lo = mid + 1;
    else hi = mid;
  }
  if (found) {
    *found = 0;
    if (lo < n) {
      const uint8_t *c = pdb_cell_at((uint8_t *)page, lo);
      int cklen;
      const uint8_t *ck = cell_key(c, &cklen);
      *found = cmp(ck, cklen, key, klen, ctx) == 0;
    }
  }
  return lo;
}

/* ---- payload helpers ---------------------------------------------------- */

int pdb_bt_read_payload(pdb_db *db, const uint8_t *cell, pdb_buf *out) {
  const uint8_t *pay;
  int plen;
  uint32_t ovf;
  pdb_leaf_cell_payload(cell, &pay, &plen, &ovf);
  if (!ovf) return pdb_buf_append(out, pay, (size_t)plen);
  /* inline portion first */
  int kl = pdb_rd16(cell);
  const uint8_t *p = cell + 2 + kl;
  uint32_t inline_len = pdb_rd32(p + 9);
  if (pdb_buf_append(out, pay, inline_len) != 0) return -1;
  uint32_t total = (uint32_t)plen;
  uint32_t got = inline_len;
  /* Version-1 cells wrote the inline prefix twice, once at the start of
   * the overflow chain. New cells use flag 2 and store only the remainder. */
  uint32_t skip = p[0] == 1 ? inline_len : 0;
  uint32_t next = ovf;
  uint32_t guard = 0;
  while (got < total) {
    if (next == 0 || next >= db->page_count || ++guard > db->page_count)
      return bt_bad(db, "broken overflow chain");
    uint8_t *pg = pdb_page_get(db, next);
    if (!pg) return -1;
    if (pg[0] != PDB_PG_OVERFLOW) return bt_bad(db, "bad overflow page type");
    uint32_t np = pdb_rd32(pg + 4);
    uint32_t chunk = db->page_size - PDB_OVF_HDR;
    uint32_t discard = skip < chunk ? skip : chunk;
    skip -= discard;
    chunk -= discard;
    if (chunk > total - got) chunk = total - got;
    if (pdb_buf_append(out, pg + PDB_OVF_HDR + discard, chunk) != 0) return -1;
    got += chunk;
    next = np;
  }
  return 0;
}

int pdb_bt_free_overflow(pdb_db *db, uint32_t first) {
  uint32_t guard = 0;
  while (first) {
    if (first >= db->page_count || ++guard > db->page_count)
      return bt_bad(db, "broken overflow chain");
    uint8_t *pg = pdb_page_get(db, first);
    if (!pg) return -1;
    if (pg[0] != PDB_PG_OVERFLOW) return bt_bad(db, "bad overflow page type");
    uint32_t next = pdb_rd32(pg + 4);
    pdb_page_free(db, first);
    first = next;
  }
  return 0;
}

/* Build a leaf cell; returns 0/-1. Handles payload overflow. */
static int bt_build_leaf_cell(pdb_db *db, pdb_buf *cell, const uint8_t *key,
                              int klen, const uint8_t *pay, int plen) {
  pdb_buf_reset(cell);
  if (pdb_buf_put16(cell, (uint16_t)klen) != 0) return -1;
  if (pdb_buf_append(cell, key, (size_t)klen) != 0) return -1;

  /* Decide inline vs overflow. Cells are capped at ~a quarter page so a
   * split can always distribute them across two pages (see bt_choose_split):
   *   cell = 15 + klen + inline_len  <=  page_size/4
   */
  uint32_t cell_budget = db->page_size / 4;
  uint32_t inline_room =
      cell_budget > (uint32_t)(15 + klen) ? cell_budget - 15 - klen : 0;
  if ((uint32_t)plen <= inline_room) {
    if (pdb_buf_putc(cell, 0) != 0) return -1;
    if (pdb_buf_put32(cell, (uint32_t)plen) != 0) return -1;
    if (plen && pdb_buf_append(cell, pay, (size_t)plen) != 0) return -1;
    return 0;
  }
  /* overflow cell: allocate the chain */
  uint32_t first = 0, prev = 0;
  uint32_t inline_len = inline_room;
  if (inline_len > (uint32_t)plen) inline_len = (uint32_t)plen;
  uint32_t remaining = (uint32_t)plen - inline_len;
  const uint8_t *src = pay + inline_len;
  uint32_t chunk_max = db->page_size - PDB_OVF_HDR;
  while (remaining > 0) {
    uint32_t pg = pdb_page_alloc(db);
    if (!pg) return -1;
    if (!first) first = pg;
    if (prev) {
      uint8_t *pp = pdb_page_get(db, prev);
      if (!pp) return -1;
      pdb_wr32(pp + 4, pg);
    }
    uint8_t *buf = pdb_page_get(db, pg);
    if (!buf) return -1;
    buf[0] = PDB_PG_OVERFLOW;
    memset(buf + 4, 0, 4);
    uint32_t chunk = remaining < chunk_max ? remaining : chunk_max;
    memcpy(buf + PDB_OVF_HDR, src, chunk);
    /* zero the tail of the page for cleanliness */
    if (chunk < chunk_max) memset(buf + PDB_OVF_HDR + chunk, 0,
                                  chunk_max - chunk);
    pdb_page_dirty(db, pg);
    src += chunk;
    remaining -= chunk;
    prev = pg;
  }
  if (pdb_buf_putc(cell, 2) != 0) return -1;
  if (pdb_buf_put32(cell, (uint32_t)plen) != 0) return -1;
  if (pdb_buf_put32(cell, first) != 0) return -1;
  /* inline portion: as much as fits in the current page budget */
  if (pdb_buf_put32(cell, inline_len) != 0) return -1;
  if (inline_len && pdb_buf_append(cell, pay, inline_len) != 0) return -1;
  return 0;
}

/* ---- split -------------------------------------------------------------- */

typedef struct {
  uint8_t *data;
  int len;
} bt_cell;

/* Does cells[from..to) fit on one page (content + directory + header)? */
static int side_fits(const bt_cell *cells, int from, int to,
                     uint32_t page_size) {
  if (to <= from) return 0;
  size_t sum = 0;
  for (int i = from; i < to; i++) sum += (size_t)cells[i].len;
  return sum + 2u * (size_t)(to - from) + PDB_BT_HDR <= (size_t)page_size;
}

/* Choose split point: balanced by bytes when possible, verified against
 * page capacity, with a linear fallback scan. Cells are capped at
 * page_size/4 so a valid split point always exists in practice. */
static int bt_choose_split(const bt_cell *cells, int N, uint32_t page_size) {
  size_t total = 0;
  for (int i = 0; i < N; i++) total += (size_t)cells[i].len;
  /* balanced candidate: first prefix reaching total/2 */
  size_t cum = 0;
  int m = N - 1;
  for (int i = 0; i < N - 1; i++) {
    cum += (size_t)cells[i].len;
    if (cum * 2 >= total) { m = i + 1; break; }
  }
  if (m < 1) m = 1;
  if (m > N - 1) m = N - 1;
  if (side_fits(cells, 0, m, page_size) && side_fits(cells, m, N, page_size))
    return m;
  for (int t = 1; t < N; t++) {
    if (side_fits(cells, 0, t, page_size) &&
        side_fits(cells, t, N, page_size))
      return t;
  }
  return -1; /* caller reports corruption */
}

/* Copy every cell of `page` (plus optionally a new cell at `slot`) into
 * a freshly malloc'd array. */
static int bt_collect(pdb_db *db, uint8_t *page, int slot,
                      const uint8_t *newcell, int newlen,
                      bt_cell **out, int *outn) {
  int n = pdb_cell_count(page);
  int N = n + (newcell ? 1 : 0);
  bt_cell *cells = (bt_cell *)calloc((size_t)(N ? N : 1), sizeof(bt_cell));
  if (!cells) return bt_bad(db, "out of memory");
  int ci = 0;
  for (int i = 0; i < n; i++) {
    if (newcell && i == slot) {
      cells[ci].data = (uint8_t *)malloc((size_t)newlen);
      if (!cells[ci].data) goto oom;
      memcpy(cells[ci].data, newcell, (size_t)newlen);
      cells[ci].len = newlen;
      ci++;
    }
    const uint8_t *c = pdb_cell_at(page, i);
    int cl = pdb_cell_size(page, c);
    cells[ci].data = (uint8_t *)malloc((size_t)cl);
    if (!cells[ci].data) goto oom;
    memcpy(cells[ci].data, c, (size_t)cl);
    cells[ci].len = cl;
    ci++;
  }
  if (newcell && slot >= n) {
    cells[ci].data = (uint8_t *)malloc((size_t)newlen);
    if (!cells[ci].data) goto oom;
    memcpy(cells[ci].data, newcell, (size_t)newlen);
    cells[ci].len = newlen;
    ci++;
  }
  *out = cells;
  *outn = ci;
  return 0;
oom:
  for (int i = 0; i < ci; i++) free(cells[i].data);
  free(cells);
  return bt_bad(db, "out of memory");
}

static void bt_cells_free(bt_cell *cells, int n) {
  for (int i = 0; i < n; i++) free(cells[i].data);
  free(cells);
}

static int bt_write_page(pdb_db *db, uint8_t *page, uint32_t pno, int type,
                         uint32_t next, uint32_t leftmost,
                         const bt_cell *cells, int from, int to) {
  (void)pno;
  memset(page, 0, db->page_size);
  page[PDB_BT_TYPE] = (uint8_t)type;
  page[PDB_BT_FLAGS] = 0;
  pdb_wr16(page + PDB_BT_NKEYS, 0);
  pdb_wr32(page + PDB_BT_NEXT, next);
  pdb_wr32(page + PDB_BT_LEFTMOST, leftmost);
  for (int i = from; i < to; i++) {
    if (pdb_cell_insert(page, db->page_size, i - from,
                        cells[i].data, cells[i].len) != 0)
      return bt_bad(db, "cell does not fit during split");
  }
  return 0;
}

/* Split page `pno` (containing room for nothing) with `cell` at `slot`,
 * then propagate separators up. Updates *root when a new root is created. */
static int bt_split(pdb_db *db, bt_frame *frames, int depth, uint32_t pno,
                    int slot, const uint8_t *cell, int cell_len,
                    uint32_t *root) {
  uint8_t *page = pdb_page_get(db, pno);
  if (!page) return -1;
  pdb_page_dirty(db, pno); /* pin: later allocations must not evict it */
  int type = page[PDB_BT_TYPE];
  uint32_t next = pdb_rd32(page + PDB_BT_NEXT);
  uint32_t leftmost = pdb_rd32(page + PDB_BT_LEFTMOST);

  bt_cell *cells = NULL;
  int N = 0;
  if (bt_collect(db, page, slot, cell, cell_len, &cells, &N) != 0) return -1;
  if (N < 2) { bt_cells_free(cells, N);
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "cannot split page with %d cells", N); }

  int m = bt_choose_split(cells, N, db->page_size);
  if (m < 0) { bt_cells_free(cells, N);
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "no valid btree split point"); }

  /* separator key: leaf -> first key of right half (copied up);
   * interior -> key of cells[m] (moved up) */
  int seplen;
  const uint8_t *sepkey = cell_key(cells[m].data, &seplen);
  uint8_t *sepbuf = (uint8_t *)malloc((size_t)seplen ? (size_t)seplen : 1);
  if (!sepbuf) { bt_cells_free(cells, N); return bt_bad(db, "out of memory"); }
  memcpy(sepbuf, sepkey, (size_t)seplen);

  uint32_t right_pno = pdb_page_alloc(db);
  if (!right_pno) { free(sepbuf); bt_cells_free(cells, N); return -1; }
  uint8_t *right = pdb_page_get(db, right_pno);
  if (!right) { free(sepbuf); bt_cells_free(cells, N); return -1; }

  if (type == PDB_PG_LEAF) {
    /* left keeps [0, m), right gets [m, N) */
    if (bt_write_page(db, page, pno, PDB_PG_LEAF, right_pno, 0, cells, 0, m) != 0)
      goto fail;
    if (bt_write_page(db, right, right_pno, PDB_PG_LEAF, next, 0, cells, m, N) != 0)
      goto fail;
  } else {
    /* interior: left keeps cells[0,m) + its leftmost; right's leftmost is
     * cells[m].child; right keeps cells[m+1, N); cells[m] moves up */
    if (m >= N) { free(sepbuf); bt_cells_free(cells, N);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad interior split"); }
    int klen_r;
    const uint8_t *cr = cells[m].data;
    (void)cell_key(cr, &klen_r);
    uint32_t r_child = pdb_rd32(cr + 2 + klen_r);
    if (bt_write_page(db, page, pno, PDB_PG_INTERIOR, 0, leftmost,
                      cells, 0, m) != 0)
      goto fail;
    if (bt_write_page(db, right, right_pno, PDB_PG_INTERIOR, 0, r_child,
                      cells, m + 1, N) != 0)
      goto fail;
  }
  pdb_page_dirty(db, pno);
  pdb_page_dirty(db, right_pno);

  /* separator cell in the parent: [u16 klen][key][u32 right_child] */
  pdb_buf sc;
  pdb_buf_init(&sc);
  int ok = pdb_buf_put16(&sc, (uint16_t)seplen) == 0 &&
           pdb_buf_append(&sc, sepbuf, (size_t)seplen) == 0 &&
           pdb_buf_put32(&sc, right_pno) == 0;
  free(sepbuf);
  bt_cells_free(cells, N);
  if (!ok) { pdb_buf_free(&sc); return bt_bad(db, "out of memory"); }

  if (depth == 0) {
    /* pno was the root: create a new interior root */
    uint32_t newroot = pdb_page_alloc(db);
    if (!newroot) { pdb_buf_free(&sc); return -1; }
    uint8_t *nr = pdb_page_get(db, newroot);
    if (!nr) { pdb_buf_free(&sc); return -1; }
    if (bt_write_page(db, nr, newroot, PDB_PG_INTERIOR, 0, pno, NULL, 0, 0) != 0) {
      pdb_buf_free(&sc); return -1;
    }
    if (pdb_cell_insert(nr, db->page_size, 0, sc.data, (int)sc.len) != 0) {
      pdb_buf_free(&sc);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "separator does not fit in new root");
    }
    pdb_page_dirty(db, newroot);
    *root = newroot;
    pdb_buf_free(&sc);
    return 0;
  }

  /* insert the separator into the parent */
  int pslot = frames[depth - 1].child_idx + 1;
  uint32_t pno2 = frames[depth - 1].pno;
  uint8_t *parent = pdb_page_get(db, pno2);
  if (!parent) { pdb_buf_free(&sc); return -1; }
  pdb_page_dirty(db, pno2); /* pin parent across possible splits */
  if (pdb_cell_insert(parent, db->page_size, pslot, sc.data, (int)sc.len) == 0) {
    pdb_buf_free(&sc);
    return 0;
  }
  /* parent full: recurse with the same separator cell */
  int rc = bt_split(db, frames, depth - 1, pno2, pslot, sc.data, (int)sc.len,
                    root);
  pdb_buf_free(&sc);
  return rc;

fail:
  free(sepbuf);
  bt_cells_free(cells, N);
  return -1;
}

/* ---- insert -------------------------------------------------------------- */

int pdb_bt_insert(pdb_db *db, uint32_t *root, const uint8_t *key, int klen,
                  const uint8_t *pay, int plen, pdb_keycmp_fn cmp, void *ctx,
                  int replace, int *replaced) {
  if (replaced) *replaced = 0;
  if (klen < 0 || klen > 0xFFFF)
    return pdb_fail(db, NULL, PDB_ERR_ARG, "key too long");
  if (15 + klen > (int)(db->page_size / 4))
    return pdb_fail(db, NULL, PDB_ERR_CONSTRAINT,
                    "index key too long (%d bytes; limit %u)", klen,
                    db->page_size / 4 - 15);

  if (*root == 0) {
    uint32_t p = pdb_page_alloc(db);
    if (!p) return -1;
    uint8_t *pg = pdb_page_get(db, p);
    if (!pg) return -1;
    memset(pg, 0, db->page_size);
    pg[PDB_BT_TYPE] = PDB_PG_LEAF;
    pdb_page_dirty(db, p);
    *root = p;
  }

  bt_frame frames[BT_MAX_DEPTH];
  int depth = 0;
  uint32_t pno = *root;
  for (;;) {
    uint8_t *page = pdb_page_get(db, pno);
    if (!page || bt_validate_page(db, page, cmp) != 0) return -1;
    if (page[PDB_BT_TYPE] == PDB_PG_INTERIOR) {
      if (depth >= BT_MAX_DEPTH)
        return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "btree too deep");
      int strict = 1;
      int i = bt_search(page, key, klen, cmp, ctx, strict, NULL);
      frames[depth].pno = pno;
      frames[depth].child_idx = i - 1;
      depth++;
      uint32_t child;
      if (i == 0) child = pdb_rd32(page + PDB_BT_LEFTMOST);
      else {
        const uint8_t *c = pdb_cell_at(page, i - 1);
        int ck;
        (void)cell_key(c, &ck);
        child = pdb_rd32(c + 2 + ck);
      }
      if (child == 0 || child >= db->page_count)
        return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad child pointer");
      pno = child;
      continue;
    }
    if (page[PDB_BT_TYPE] != PDB_PG_LEAF)
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad page type in btree");
    break;
  }

  /* leaf at pno */
  uint8_t *leaf = pdb_page_get(db, pno);
  if (!leaf) return -1;
  pdb_page_dirty(db, pno); /* pin: cell build below may allocate pages */
  int found = 0;
  int slot = bt_search(leaf, key, klen, cmp, ctx, 0, &found);
  if (found && !replace)
    return pdb_fail(db, NULL, PDB_ERR_EXISTS, "duplicate key");

  pdb_buf cell;
  pdb_buf_init(&cell);
  if (bt_build_leaf_cell(db, &cell, key, klen, pay, plen) != 0) {
    pdb_buf_free(&cell);
    return db->last.code ? -1 : pdb_fail(db, NULL, PDB_ERR_IO, "cell build failed");
  }

  if (found && replace) {
    /* free the old payload's overflow chain, then replace the cell */
    const uint8_t *oldcell = pdb_cell_at(leaf, slot);
    const uint8_t *opay;
    int oplen;
    uint32_t oovf;
    pdb_leaf_cell_payload(oldcell, &opay, &oplen, &oovf);
    if (oovf) {
      if (pdb_bt_free_overflow(db, oovf) != 0) { pdb_buf_free(&cell); return -1; }
    }
    if (pdb_cell_remove(leaf, db->page_size, slot) < 0) {
      pdb_buf_free(&cell);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "cell remove failed");
    }
    pdb_page_dirty(db, pno);
    if (pdb_cell_insert(leaf, db->page_size, slot, cell.data,
                        (int)cell.len) == 0) {
      pdb_buf_free(&cell);
      if (replaced) *replaced = 1;
      return 0;
    }
    /* no room: fall through to split-with-new-cell at this slot */
  } else if (pdb_cell_insert(leaf, db->page_size, slot, cell.data,
                             (int)cell.len) == 0) {
    pdb_page_dirty(db, pno);
    pdb_buf_free(&cell);
    return 0;
  }

  /* split the leaf to make room */
  int rc = bt_split(db, frames, depth, pno, slot, cell.data, (int)cell.len,
                    root);
  pdb_buf_free(&cell);
  if (rc == 0 && replaced) *replaced = 1;
  return rc;
}

int pdb_bt_replace(pdb_db *db, uint32_t root, const uint8_t *key, int klen,
                   const uint8_t *pay, int plen, pdb_keycmp_fn cmp, void *ctx) {
  uint32_t r = root;
  int replaced = 0;
  if (pdb_bt_insert(db, &r, key, klen, pay, plen, cmp, ctx, 1, &replaced) != 0)
    return -1;
  if (!replaced)
    return pdb_fail(db, NULL, PDB_ERR_NOTFOUND, "key not found");
  return 0;
}

/* ---- find / cursors ------------------------------------------------------ */

int pdb_bt_find(pdb_db *db, uint32_t root, const uint8_t *key, int klen,
                pdb_keycmp_fn cmp, void *ctx, pdb_cursor *cur, int *found) {
  *found = 0;
  if (root == 0) { if (cur) cur->valid = 0; return 0; }
  uint32_t pno = root;
  int depth = 0;
  for (;;) {
    if (++depth > BT_MAX_DEPTH) return bt_bad(db, "btree too deep");
    uint8_t *page = pdb_page_get(db, pno);
    if (!page || bt_validate_page(db, page, cmp) != 0) return -1;
    if (page[PDB_BT_TYPE] == PDB_PG_INTERIOR) {
      int i = bt_search(page, key, klen, cmp, ctx, 1, NULL);
      uint32_t child;
      if (i == 0) child = pdb_rd32(page + PDB_BT_LEFTMOST);
      else {
        const uint8_t *c = pdb_cell_at(page, i - 1);
        int ck;
        (void)cell_key(c, &ck);
        child = pdb_rd32(c + 2 + ck);
      }
      if (child == 0 || child >= db->page_count)
        return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad child pointer");
      pno = child;
      continue;
    }
    if (page[PDB_BT_TYPE] != PDB_PG_LEAF)
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad page type in btree");
    int f = 0;
    int slot = bt_search(page, key, klen, cmp, ctx, 0, &f);
    if (cur) {
      cur->db = db; cur->root = root; cur->cmp = cmp; cur->ctx = ctx;
      cur->leaf = pno; cur->slot = slot; cur->valid = 1; cur->direction = 0; cur->leaf_steps = 0;
    }
    *found = f;
    return 0;
  }
}

int pdb_bt_cursor_open(pdb_db *db, uint32_t root, const uint8_t *start,
                       int startlen, pdb_keycmp_fn cmp, void *ctx,
                       pdb_cursor *cur) {
  cur->db = db; cur->root = root; cur->cmp = cmp; cur->ctx = ctx;
  cur->leaf = 0; cur->slot = 0; cur->valid = 0; cur->direction = 0; cur->leaf_steps = 0;
  if (root == 0) return 0;
  uint32_t pno = root;
  int depth = 0;
  for (;;) {
    if (++depth > BT_MAX_DEPTH) return bt_bad(db, "btree too deep");
    uint8_t *page = pdb_page_get(db, pno);
    if (!page || bt_validate_page(db, page, cmp) != 0) return -1;
    if (page[PDB_BT_TYPE] == PDB_PG_INTERIOR) {
      int i = start ? bt_search(page, start, startlen, cmp, ctx, 1, NULL) : 0;
      uint32_t child;
      if (i == 0) child = pdb_rd32(page + PDB_BT_LEFTMOST);
      else {
        const uint8_t *c = pdb_cell_at(page, i - 1);
        int ck;
        (void)cell_key(c, &ck);
        child = pdb_rd32(c + 2 + ck);
      }
      if (child == 0 || child >= db->page_count)
        return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad child pointer");
      pno = child;
      continue;
    }
    if (page[PDB_BT_TYPE] != PDB_PG_LEAF)
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad page type in btree");
    int slot = 0;
    if (start) slot = bt_search(page, start, startlen, cmp, ctx, 0, NULL);
    cur->leaf = pno; cur->slot = slot; cur->valid = 1;
    /* advance past the end of this leaf when needed */
    if (slot >= pdb_cell_count(page)) {
      uint32_t nx = pdb_rd32(page + PDB_BT_NEXT);
      while (nx) {
        if (++cur->leaf_steps > db->page_count) return bt_bad(db, "cyclic leaf chain");
        uint8_t *np = pdb_page_get(db, nx);
        if (!np || bt_validate_page(db, np, cmp) != 0) return -1;
        if (np[PDB_BT_TYPE] != PDB_PG_LEAF)
          return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad leaf link");
        if (pdb_cell_count(np) > 0) { cur->leaf = nx; cur->slot = 0; return 0; }
        nx = pdb_rd32(np + PDB_BT_NEXT);
      }
      cur->valid = 0;
    }
    return 0;
  }
}

int pdb_bt_cursor_next(pdb_cursor *cur, const uint8_t **key, int *klen,
                       const uint8_t **pay, int *plen, uint32_t *ovf) {
  if (!cur->valid) return 0;
  pdb_db *db = cur->db;
  uint8_t *page = pdb_page_get(db, cur->leaf);
  if (!page || bt_validate_page(db, page, cur->cmp) != 0 ||
      page[PDB_BT_TYPE] != PDB_PG_LEAF) {
    if (page && db->last.code != PDB_ERR_CORRUPT) bt_bad(db, "bad leaf page");
    cur->valid = 0; return -1;
  }
  int n = pdb_cell_count(page);
  if (cur->slot >= n) {
    /* advance to the next leaf */
    uint32_t nx = pdb_rd32(page + PDB_BT_NEXT);
    for (;;) {
      if (!nx) { cur->valid = 0; return 0; }
      if (++cur->leaf_steps > db->page_count) {
        bt_bad(db, "cyclic leaf chain"); cur->valid = 0; return -1;
      }
      uint8_t *np = pdb_page_get(db, nx);
      if (!np || bt_validate_page(db, np, cur->cmp) != 0) { cur->valid = 0; return -1; }
      if (np[PDB_BT_TYPE] != PDB_PG_LEAF) {
        pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad leaf link");
        cur->valid = 0;
        return -1;
      }
      if (pdb_cell_count(np) > 0) break;
      nx = pdb_rd32(np + PDB_BT_NEXT);
    }
    cur->leaf = nx;
    cur->slot = 0;
    page = pdb_page_get(db, cur->leaf);
    if (!page) { cur->valid = 0; return -1; }
  }
  const uint8_t *cell = pdb_cell_at(page, cur->slot);
  int k;
  const uint8_t *kk = cell_key(cell, &k);
  if (key) *key = kk;
  if (klen) *klen = k;
  if (pay || plen || ovf) {
    const uint8_t *p;
    int l;
    uint32_t o;
    pdb_leaf_cell_payload(cell, &p, &l, &o);
    if (pay) *pay = p;
    if (plen) *plen = l;
    if (ovf) *ovf = o;
  }
  cur->slot++;
  return 1;
}

/* Payload of the cell pdb_bt_find() positioned the cursor on. */
int pdb_bt_payload(pdb_cursor *cur, const uint8_t **pay, int *plen,
                   uint32_t *ovf) {
  if (!cur->valid) return 0;
  pdb_db *db = cur->db;
  uint8_t *page = pdb_page_get(db, cur->leaf);
  if (!page || bt_validate_page(db, page, cur->cmp) != 0) return -1;
  if (page[PDB_BT_TYPE] != PDB_PG_LEAF) return bt_bad(db, "bad leaf page");
  if (cur->slot < 0 || cur->slot >= pdb_cell_count(page)) return -1;
  const uint8_t *cell = pdb_cell_at(page, cur->slot);
  const uint8_t *p;
  int l;
  uint32_t o;
  pdb_leaf_cell_payload(cell, &p, &l, &o);
  if (pay) *pay = p;
  if (plen) *plen = l;
  if (ovf) *ovf = o;
  return 1;
}

/* ---- free tree ----------------------------------------------------------- */

static int bt_free_subtree(pdb_db *db, uint32_t pno, int *guard) {
  if (pno == 0) return 0;
  if (pno >= db->page_count || ++(*guard) > (int)db->page_count)
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad page in tree walk");
  uint8_t *page = pdb_page_get(db, pno);
  if (!page) return -1;
  if (bt_validate_page(db, page, NULL) != 0) return -1;
  int type = page[PDB_BT_TYPE];
  if (type == PDB_PG_LEAF) {
    int n = pdb_cell_count(page);
    for (int i = 0; i < n; i++) {
      const uint8_t *cell = pdb_cell_at(page, i);
      const uint8_t *pay;
      int plen;
      uint32_t ovf;
      pdb_leaf_cell_payload(cell, &pay, &plen, &ovf);
      if (ovf && pdb_bt_free_overflow(db, ovf) != 0) return -1;
    }
    pdb_page_free(db, pno);
    return 0;
  }
  if (type == PDB_PG_INTERIOR) {
    int n = pdb_cell_count(page);
    uint32_t leftmost = pdb_rd32(page + PDB_BT_LEFTMOST);
    /* copy child pointers out before freeing (page buffer may move) */
    uint32_t *kids = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(n + 1));
    if (!kids) return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
    kids[0] = leftmost;
    for (int i = 0; i < n; i++) {
      const uint8_t *c = pdb_cell_at(page, i);
      int k;
      (void)cell_key(c, &k);
      kids[i + 1] = pdb_rd32(c + 2 + k);
    }
    for (int i = 0; i <= n; i++) {
      if (bt_free_subtree(db, kids[i], guard) != 0) { free(kids); return -1; }
    }
    free(kids);
    pdb_page_free(db, pno);
    return 0;
  }
  return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad page type in tree walk");
}

int pdb_bt_free_tree(pdb_db *db, uint32_t root) {
  if (root == 0) return 0;
  int guard = 0;
  return bt_free_subtree(db, root, &guard);
}
