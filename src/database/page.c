/* page.c — btree page cell-directory primitives.
 *
 * Layout of a btree leaf/interior page (page_size bytes):
 *
 *   [0]      u8  type (PDB_PG_LEAF / PDB_PG_INTERIOR)
 *   [1]      u8  flags
 *   [2]      u16 nkeys
 *   [4]      u32 next_leaf        (leaf; 0 = end)
 *   [8]      u32 leftmost_child   (interior)
 *   [12]     u16 content_start    (lowest cell address; only valid when
 *                                  nkeys > 0, else content starts at end)
 *   [16]     u16 dir[nkeys]       cell offsets, ascending key order
 *   ...      cell content grows down from the end of the page
 *
 * Leaf cell:  [u16 klen][key][u8 ovf][u32 plen]
 *               ovf=0: plen payload bytes follow inline
 *               ovf=1/2: [u32 ovf_page][u32 inline_len][inline bytes]
 *               1 = legacy duplicated prefix, 2 = remaining bytes only
 * Interior cell: [u16 klen][key][u32 right_child]
 */

#include "internal.h"

#define PBT_CONTENT 12

uint16_t pdb_cell_count(const uint8_t *page) {
  return pdb_rd16(page + PDB_BT_NKEYS);
}

uint16_t pdb_cell_slot(const uint8_t *page, int i) {
  return pdb_rd16(page + PDB_BT_DIR + 2 * i);
}

void pdb_cell_set_slot(uint8_t *page, int i, uint16_t off) {
  pdb_wr16(page + PDB_BT_DIR + 2 * i, off);
}

uint8_t *pdb_cell_at(uint8_t *page, int i) {
  return page + pdb_cell_slot(page, i);
}

static uint32_t cell_content_start(const uint8_t *page, uint32_t page_size) {
  if (pdb_cell_count(page) == 0) return page_size;
  return pdb_rd16(page + PBT_CONTENT);
}

static void cell_set_content_start(uint8_t *page, uint32_t off) {
  pdb_wr16(page + PBT_CONTENT, (uint16_t)off);
}

int pdb_cell_freespace(const uint8_t *page, uint32_t page_size) {
  uint32_t cs = cell_content_start(page, page_size);
  uint32_t dir_end = PDB_BT_DIR + 2u * pdb_cell_count(page);
  return (int)(cs - dir_end);
}

/* Total byte length of the cell at `cell`. */
int pdb_cell_size(const uint8_t *page, const uint8_t *cell) {
  int klen = pdb_rd16(cell);
  if (page[PDB_BT_TYPE] == PDB_PG_INTERIOR)
    return 2 + klen + 4;
  const uint8_t *p = cell + 2 + klen;
  int ovf = p[0];
  uint32_t plen = pdb_rd32(p + 1);
  if (!ovf) return 2 + klen + 1 + 4 + (int)plen;
  uint32_t inline_len = pdb_rd32(p + 9);
  return 2 + klen + 1 + 4 + 8 + (int)inline_len;
}

void pdb_page_compact(uint8_t *page, uint32_t page_size) {
  int n = pdb_cell_count(page);
  if (n == 0) return;
  /* copy cells out, then rewrite from the end in slot order */
  size_t total = 0;
  int *sizes = (int *)malloc((size_t)n * sizeof(int));
  if (!sizes) return;
  for (int i = 0; i < n; i++) {
    sizes[i] = pdb_cell_size(page, pdb_cell_at(page, i));
    total += (size_t)sizes[i];
  }
  uint8_t *tmp = (uint8_t *)malloc(total ? total : 1);
  if (!tmp) { free(sizes); return; }
  size_t off = 0;
  for (int i = 0; i < n; i++) {
    memcpy(tmp + off, pdb_cell_at(page, i), (size_t)sizes[i]);
    off += (size_t)sizes[i];
  }
  uint32_t content = page_size;
  off = 0;
  for (int i = 0; i < n; i++) {
    content -= (uint32_t)sizes[i];
    memcpy(page + content, tmp + off, (size_t)sizes[i]);
    pdb_cell_set_slot(page, i, (uint16_t)content);
    off += (size_t)sizes[i];
  }
  free(tmp);
  free(sizes);
  cell_set_content_start(page, content);
}

int pdb_cell_insert(uint8_t *page, uint32_t page_size, int i,
                    const uint8_t *cell, int cell_len) {
  int n = pdb_cell_count(page);
  if (i < 0 || i > n) return -1;
  if (cell_len + 2 > (int)page_size - PDB_BT_HDR) return -1;
  if (cell_len + 2 > pdb_cell_freespace(page, page_size)) {
    pdb_page_compact(page, page_size);
    if (cell_len + 2 > pdb_cell_freespace(page, page_size)) return -1;
  }
  uint32_t cs = cell_content_start(page, page_size);
  cs -= (uint32_t)cell_len;
  memcpy(page + cs, cell, (size_t)cell_len);
  /* shift directory entries right to open slot i */
  for (int j = n; j > i; j--)
    pdb_cell_set_slot(page, j, pdb_cell_slot(page, j - 1));
  pdb_cell_set_slot(page, i, (uint16_t)cs);
  pdb_wr16(page + PDB_BT_NKEYS, (uint16_t)(n + 1));
  cell_set_content_start(page, cs);
  return 0;
}

int pdb_cell_remove(uint8_t *page, uint32_t page_size, int i) {
  int n = pdb_cell_count(page);
  (void)page_size;
  if (i < 0 || i >= n) return -1;
  int sz = pdb_cell_size(page, pdb_cell_at(page, i));
  for (int j = i; j < n - 1; j++)
    pdb_cell_set_slot(page, j, pdb_cell_slot(page, j + 1));
  pdb_wr16(page + PDB_BT_NKEYS, (uint16_t)(n - 1));
  if (n == 1) cell_set_content_start(page, 0); /* empty marker */
  return sz;
}

/* ---- leaf cell accessors ---------------------------------------------- */

int pdb_leaf_cell_key(const uint8_t *cell, const uint8_t **key, int *klen) {
  int kl = pdb_rd16(cell);
  *key = cell + 2;
  *klen = kl;
  return 0;
}

int pdb_leaf_cell_payload(const uint8_t *cell, const uint8_t **pay, int *plen,
                          uint32_t *ovf_page) {
  int kl = pdb_rd16(cell);
  const uint8_t *p = cell + 2 + kl;
  int ovf = p[0];
  *plen = (int)pdb_rd32(p + 1);
  if (!ovf) {
    *pay = p + 5;
    if (ovf_page) *ovf_page = 0;
  } else {
    *pay = p + 13;
    if (ovf_page) *ovf_page = pdb_rd32(p + 5);
  }
  return 0;
}
