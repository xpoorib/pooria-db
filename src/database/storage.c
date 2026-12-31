/* storage.c — file handle, page 0 header, page cache, page allocation. */

#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

/* ---- header mirror ----------------------------------------------------- */

void pdb_header_flush(pdb_db *db) {
  uint8_t *p0 = NULL;
  /* page 0 always exists */
  if (db->page_count == 0) return;
  /* direct cache manipulation: page 0 is pinned (never evicted as dirty) */
  p0 = pdb_page_get(db, 0);
  if (!p0) return;
  memcpy(p0 + PDB_H_MAGIC, PDB_MAGIC, PDB_MAGIC_LEN);
  pdb_wr32(p0 + PDB_H_VERSION, PDB_FORMAT_VERSION);
  pdb_wr32(p0 + PDB_H_PAGESIZE, db->page_size);
  pdb_wr32(p0 + PDB_H_PAGECOUNT, db->page_count);
  pdb_wr32(p0 + PDB_H_FREELIST, db->freelist_head);
  pdb_wr32(p0 + PDB_H_CATALOG, db->catalog_first);
  pdb_wr64(p0 + PDB_H_TXID, db->txid);
  pdb_page_dirty(db, 0);
}

void pdb_header_load(pdb_db *db) {
  uint8_t *p0 = pdb_page_get(db, 0);
  if (!p0) return;
  db->page_count = pdb_rd32(p0 + PDB_H_PAGECOUNT);
  db->freelist_head = pdb_rd32(p0 + PDB_H_FREELIST);
  db->catalog_first = pdb_rd32(p0 + PDB_H_CATALOG);
  db->txid = pdb_rd64(p0 + PDB_H_TXID);
}

void pdb_header_seal(pdb_db *db) {
  uint8_t *p0 = pdb_page_get(db, 0);
  if (!p0) return;
  pdb_header_flush(db);
  p0 = pdb_page_get(db, 0);
  uint32_t crc = pdb_crc32(0, p0, db->page_size - 4);
  pdb_wr32(p0 + db->page_size - 4, crc);
}

/* ---- cache -------------------------------------------------------------- */

static pdb_page **cache_bucket(pdb_db *db, uint32_t pno) {
  return &db->cache[pno & (PDB_CACHE_BUCKETS - 1)];
}

static pdb_page *cache_find(pdb_db *db, uint32_t pno) {
  for (pdb_page *e = *cache_bucket(db, pno); e; e = e->hnext)
    if (e->pno == pno) return e;
  return NULL;
}

static void lru_unlink(pdb_db *db, pdb_page *e) {
  if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
  else db->lru_head = e->lru_next;
  if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
  else db->lru_tail = e->lru_prev;
  e->lru_prev = e->lru_next = NULL;
}

static void lru_push_front(pdb_db *db, pdb_page *e) {
  e->lru_prev = NULL;
  e->lru_next = db->lru_head;
  if (db->lru_head) db->lru_head->lru_prev = e;
  db->lru_head = e;
  if (!db->lru_tail) db->lru_tail = e;
}

static void lru_touch(pdb_db *db, pdb_page *e) {
  if (db->lru_head == e) return;
  lru_unlink(db, e);
  lru_push_front(db, e);
}

static void cache_remove(pdb_db *db, pdb_page *e) {
  pdb_page **b = cache_bucket(db, e->pno);
  while (*b && *b != e) b = &(*b)->hnext;
  if (*b) *b = e->hnext;
  lru_unlink(db, e);
  free(e->data);
  free(e);
  db->cache_count--;
}

static int cache_evict_oldest_clean(pdb_db *db) {
  for (pdb_page *e = db->lru_tail; e; e = e->lru_prev) {
    if (!e->dirty && e->pno != 0) {
      cache_remove(db, e);
      return 1;
    }
  }
  return 0;
}

/* Read a page from the overlay (committed WAL images) or the file. */
static int page_read_disk(pdb_db *db, uint32_t pno, uint8_t *buf) {
  uint8_t *ov = pdb_ovl_get(db, pno);
  if (ov) {
    memcpy(buf, ov, db->page_size);
    return 0;
  }
  off_t off = (off_t)pno * db->page_size;
  size_t got = 0;
  while (got < db->page_size) {
    ssize_t r = pread(db->fd, buf + got, db->page_size - got, off + (off_t)got);
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (r == 0) break; /* beyond EOF: zero-fill the rest */
    got += (size_t)r;
  }
  if (got < db->page_size) memset(buf + got, 0, db->page_size - got);
  return 0;
}

uint8_t *pdb_page_get(pdb_db *db, uint32_t pno) {
  if (pno >= db->page_count) {
    pdb_fail(db, NULL, PDB_ERR_CORRUPT, "page %u out of range (%u pages)",
             pno, db->page_count);
    return NULL;
  }
  pdb_page *e = cache_find(db, pno);
  if (e) { lru_touch(db, e); return e->data; }

  /* Dirty pages cannot be evicted before commit. When all pages are dirty,
   * grow beyond the soft limit instead of spinning forever. */
  while (db->cache_count >= PDB_CACHE_MAX_PAGES)
    if (!cache_evict_oldest_clean(db)) break;

  e = (pdb_page *)calloc(1, sizeof(pdb_page));
  if (!e) { pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); return NULL; }
  e->data = (uint8_t *)malloc(db->page_size);
  if (!e->data) { free(e); pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); return NULL; }
  e->pno = pno;
  if (page_read_disk(db, pno, e->data) != 0) {
    free(e->data); free(e);
    pdb_fail(db, NULL, PDB_ERR_IO, "cannot read page %u", pno);
    return NULL;
  }
  e->hnext = *cache_bucket(db, pno);
  *cache_bucket(db, pno) = e;
  db->cache_count++;
  lru_push_front(db, e);
  return e->data;
}

void pdb_page_dirty(pdb_db *db, uint32_t pno) {
  pdb_page *e = cache_find(db, pno);
  if (e) e->dirty = 1;
}

int pdb_page_put(pdb_db *db, uint32_t pno) {
  if (!pdb_page_get(db, pno)) return -1;
  pdb_page_dirty(db, pno);
  return 0;
}

/* ---- page allocation ---------------------------------------------------- */

uint32_t pdb_page_alloc(pdb_db *db) {
  uint32_t pno;
  if (db->freelist_head != 0) {
    pno = db->freelist_head;
    uint8_t *p = pdb_page_get(db, pno);
    if (!p) return 0;
    uint32_t next = pdb_rd32(p);
    if (next >= db->page_count && next != 0) {
      pdb_fail(db, NULL, PDB_ERR_CORRUPT, "freelist page %u has bad next %u",
               pno, next);
      return 0;
    }
    db->freelist_head = next;
    memset(p, 0, db->page_size);
    pdb_page_dirty(db, pno);
    pdb_header_flush(db);
    return pno;
  }
  pno = db->page_count;
  db->page_count++;
  uint8_t *p = pdb_page_get(db, pno);
  if (!p) { db->page_count--; return 0; }
  memset(p, 0, db->page_size);
  pdb_page_dirty(db, pno);
  pdb_header_flush(db);
  return pno;
}

void pdb_page_free(pdb_db *db, uint32_t pno) {
  if (pno == 0 || pno >= db->page_count) return;
  uint8_t *p = pdb_page_get(db, pno);
  if (!p) return;
  memset(p, 0, db->page_size);
  pdb_wr32(p, db->freelist_head);
  pdb_page_dirty(db, pno);
  db->freelist_head = pno;
  pdb_header_flush(db);
}

/* ---- dirty page iteration ------------------------------------------------ */

typedef struct {
  pdb_page **items;
  int n, cap;
} page_vec;

static int pv_push(page_vec *v, pdb_page *e) {
  if (v->n == v->cap) {
    int nc = v->cap ? v->cap * 2 : 32;
    pdb_page **ni = (pdb_page **)realloc(v->items, (size_t)nc * sizeof(*ni));
    if (!ni) return -1;
    v->items = ni; v->cap = nc;
  }
  v->items[v->n++] = e;
  return 0;
}

static int collect_dirty(pdb_db *db, page_vec *v) {
  v->items = NULL; v->n = 0; v->cap = 0;
  for (int i = 0; i < PDB_CACHE_BUCKETS; i++)
    for (pdb_page *e = db->cache[i]; e; e = e->hnext)
      if (e->dirty && pv_push(v, e) != 0) return -1;
  return 0;
}

/* Write every dirty page to the main file (checkpoint step 1). */
int pdb_storage_sync(pdb_db *db) {
  page_vec v;
  if (collect_dirty(db, &v) != 0)
    return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
  for (int i = 0; i < v.n; i++) {
    pdb_page *e = v.items[i];
    off_t off = (off_t)e->pno * db->page_size;
    size_t put = 0;
    while (put < db->page_size) {
      ssize_t w = pwrite(db->fd, e->data + put, db->page_size - put,
                         off + (off_t)put);
      if (w <= 0) {
        if (w < 0 && errno == EINTR) continue;
        if (w == 0) errno = EIO;
        free(v.items);
        return pdb_fail(db, NULL, PDB_ERR_IO, "write page %u failed: %s",
                        e->pno, strerror(errno));
      }
      put += (size_t)w;
    }
    e->dirty = 0;
  }
  free(v.items);
  if (fsync(db->fd) != 0)
    return pdb_fail(db, NULL, PDB_ERR_IO, "fsync failed: %s", strerror(errno));
  return 0;
}

/* Restore all dirty pages to their last committed state (rollback).
 * Pages whose committed image lives in the overlay are rewritten from it
 * and become clean (still backed by the overlay); pages with no overlay
 * entry were never committed since the checkpoint, so they are dropped
 * from the cache entirely and re-read from disk on demand. */
void pdb_rollback_pages(pdb_db *db) {
  /* Iterating with a saved next pointer allows removing an arbitrary number
   * of dirty pages without a fixed-size temporary array. */
  for (int i = 0; i < PDB_CACHE_BUCKETS; i++) {
    pdb_page *e = db->cache[i];
    while (e) {
      pdb_page *next = e->hnext;
      if (e->dirty && e->pno != 0) {
        uint8_t *ov = pdb_ovl_get(db, e->pno);
        if (ov) {
          memcpy(e->data, ov, db->page_size);
          e->dirty = 0;
        } else {
          cache_remove(db, e);
        }
      }
      e = next;
    }
  }
  /* page 0: restore the committed image (overlay or disk) */
  pdb_page *p0 = cache_find(db, 0);
  if (p0 && p0->dirty) {
    uint8_t *ov = pdb_ovl_get(db, 0);
    if (ov) memcpy(p0->data, ov, db->page_size);
    else if (page_read_disk(db, 0, p0->data) != 0)
      memset(p0->data, 0, db->page_size);
    p0->dirty = 0;
    pdb_header_load(db);
  }
}

/* ---- open / create ------------------------------------------------------ */

static int valid_page_size(uint32_t ps) {
  return ps >= PDB_MIN_PAGE_SIZE && ps <= PDB_MAX_PAGE_SIZE &&
         (ps & (ps - 1)) == 0;
}

static int read_full(int fd, void *buf, size_t n, off_t off) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = pread(fd, (uint8_t *)buf + got, n - got, off + (off_t)got);
    if (r < 0) { if (errno == EINTR) continue; return -1; }
    if (r == 0) return -1;
    got += (size_t)r;
  }
  return 0;
}

static pdb_db *db_alloc(const char *path, int flags) {
  pdb_db *db = (pdb_db *)calloc(1, sizeof(pdb_db));
  if (!db) return NULL;
  db->fd = -1;
  db->wal_fd = -1;
  db->flags = flags;
  db->ckpt_pages = PDB_CKPT_PAGES_DEFAULT;
  db->path = pdb_strdup(path);
  if (!db->path) { free(db); return NULL; }
  size_t plen = strlen(path);
  db->wal_path = (char *)malloc(plen + 5);
  if (!db->wal_path) { free(db->path); free(db); return NULL; }
  memcpy(db->wal_path, path, plen);
  memcpy(db->wal_path + plen, "-wal", 5);
  pthread_mutex_init(&db->lock, NULL);
  pdb_err_clear(&db->last);
  return db;
}

void pdb_db_free_resources(pdb_db *db) {
  if (db->fd >= 0) close(db->fd);
  if (db->wal_fd >= 0) close(db->wal_fd);
  for (int i = 0; i < PDB_CACHE_BUCKETS; i++) {
    pdb_page *e = db->cache[i];
    while (e) { pdb_page *n = e->hnext; free(e->data); free(e); e = n; }
    db->cache[i] = NULL;
  }
  pdb_ovl_clear(db);
  pdb_catalog_clear(&db->cat);
  free(db->path);
  free(db->wal_path);
  pthread_mutex_destroy(&db->lock);
  free(db);
}

static int init_header_page(pdb_db *db, uint32_t page_size) {
  db->page_size = page_size;
  db->page_count = 1;
  db->freelist_head = 0;
  db->catalog_first = 0;
  db->txid = 0;
  uint8_t *p0 = (uint8_t *)calloc(1, page_size);
  if (!p0) { errno = ENOMEM; return -1; }
  memcpy(p0 + PDB_H_MAGIC, PDB_MAGIC, PDB_MAGIC_LEN);
  pdb_wr32(p0 + PDB_H_VERSION, PDB_FORMAT_VERSION);
  pdb_wr32(p0 + PDB_H_PAGESIZE, page_size);
  pdb_wr32(p0 + PDB_H_PAGECOUNT, 1);
  pdb_wr32(p0 + PDB_H_FREELIST, 0);
  pdb_wr32(p0 + PDB_H_CATALOG, 0);
  pdb_wr64(p0 + PDB_H_TXID, 0);
  uint32_t crc = pdb_crc32(0, p0, page_size - 4);
  pdb_wr32(p0 + page_size - 4, crc);
  /* write directly; the cache is not involved yet */
  size_t written = 0;
  while (written < page_size) {
    ssize_t w = pwrite(db->fd, p0 + written, page_size - written, (off_t)written);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) { free(p0); return -1; }
    written += (size_t)w;
  }
  free(p0);
  return 0;
}

pdb_db *pdb_create(const char *path, unsigned page_size, pdb_error *err) {
  pdb_err_clear(err);
  if (!path || !path[0]) {
    pdb_err_set(err, PDB_ERR_ARG, "pdb_create: path required");
    return NULL;
  }
  if (page_size == 0) page_size = PDB_DEFAULT_PAGE_SIZE;
  if (!valid_page_size(page_size)) {
    pdb_err_set(err, PDB_ERR_ARG,
                "page size %u invalid (power of two, %u..%u)",
                page_size, PDB_MIN_PAGE_SIZE, PDB_MAX_PAGE_SIZE);
    return NULL;
  }
  int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
  if (fd < 0) {
    pdb_err_set(err, PDB_ERR_IO, "cannot create '%s': %s", path,
                strerror(errno));
    return NULL;
  }
  pdb_db *db = db_alloc(path, PDB_OPEN_READ | PDB_OPEN_WRITE);
  if (!db) { close(fd); unlink(path); pdb_err_set(err, PDB_ERR_IO, "out of memory"); return NULL; }
  db->fd = fd;
  if (init_header_page(db, (uint32_t)page_size) != 0 || fsync(fd) != 0) {
    pdb_err_set(err, PDB_ERR_IO, "fsync '%s' failed: %s", path, strerror(errno));
    close(fd); unlink(path); free(db->path); free(db->wal_path);
    pthread_mutex_destroy(&db->lock); free(db);
    return NULL;
  }
  /* enter through the normal open path for cache/WAL/catalog setup */
  close(fd);
  db->fd = -1;
  pdb_db *odb = pdb_open(path, PDB_OPEN_READ | PDB_OPEN_WRITE, err);
  free(db->path); free(db->wal_path);
  pthread_mutex_destroy(&db->lock); free(db);
  return odb;
}

pdb_db *pdb_open(const char *path, int flags, pdb_error *err) {
  pdb_err_clear(err);
  if (!path || !path[0]) {
    pdb_err_set(err, PDB_ERR_ARG, "pdb_open: path required");
    return NULL;
  }
  int oflags = (flags & PDB_OPEN_WRITE) ? O_RDWR : O_RDONLY;
  if (flags & PDB_OPEN_CREATE) oflags |= O_CREAT;
  int fd = open(path, oflags, 0644);
  if (fd < 0) {
    pdb_err_set(err, PDB_ERR_IO, "cannot open '%s': %s", path, strerror(errno));
    return NULL;
  }
  /* Use an exclusive advisory lock for the handle lifetime, including read
   * handles: WAL recovery/checkpointing and the cache are not multi-handle
   * safe. Non-cooperating programs and path replacement remain outside this
   * lock's protection. */
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    int saved = errno;
    close(fd);
    pdb_err_set(err, (saved == EWOULDBLOCK || saved == EAGAIN) ? PDB_ERR_BUSY : PDB_ERR_IO,
                "cannot lock '%s': %s", path, strerror(saved));
    return NULL;
  }
  pdb_db *db = db_alloc(path, flags);
  if (!db) { close(fd); pdb_err_set(err, PDB_ERR_IO, "out of memory"); return NULL; }
  db->fd = fd;

  struct stat st;
  if (fstat(fd, &st) != 0) {
    pdb_err_set(err, PDB_ERR_IO, "stat '%s' failed: %s", path, strerror(errno));
    goto fail;
  }
  if (st.st_size == 0) {
    if (!(flags & PDB_OPEN_CREATE) || !(flags & PDB_OPEN_WRITE)) {
      pdb_err_set(err, PDB_ERR_CORRUPT, "'%s' is empty", path);
      goto fail;
    }
    if (init_header_page(db, PDB_DEFAULT_PAGE_SIZE) != 0) {
      pdb_err_set(err, PDB_ERR_IO, "failed to initialize database header: %s", strerror(errno));
      goto fail;
    }
    if (fstat(fd, &st) != 0) {
      pdb_err_set(err, PDB_ERR_IO, "stat failed: %s", strerror(errno));
      goto fail;
    }
    if (fsync(fd) != 0) {
      pdb_err_set(err, PDB_ERR_IO, "fsync failed: %s", strerror(errno));
      goto fail;
    }
  }
  /* read + validate page 0 */
  uint8_t hdr[256];
  size_t need = st.st_size < 256 ? (size_t)st.st_size : 256;
  if (need < PDB_H_MIN || read_full(fd, hdr, need, 0) != 0 ||
      memcmp(hdr + PDB_H_MAGIC, PDB_MAGIC, PDB_MAGIC_LEN) != 0) {
    pdb_err_set(err, PDB_ERR_CORRUPT, "'%s' is not a PooriaDB file", path);
    goto fail;
  }
  uint32_t ver = pdb_rd32(hdr + PDB_H_VERSION);
  if (ver == 0 || ver > PDB_FORMAT_VERSION) {
    pdb_err_set(err, PDB_ERR_CORRUPT, "unsupported format version %u", ver);
    goto fail;
  }
  uint32_t ps = pdb_rd32(hdr + PDB_H_PAGESIZE);
  if (!valid_page_size(ps)) {
    pdb_err_set(err, PDB_ERR_CORRUPT, "bad page size %u in header", ps);
    goto fail;
  }
  db->page_size = ps;
  db->page_count = pdb_rd32(hdr + PDB_H_PAGECOUNT);
  if (db->page_count == 0 || (uint64_t)db->page_count * ps > (uint64_t)st.st_size + (uint64_t)ps) {
    /* page_count may exceed file size (unflushed pages live in the WAL) */
    if (db->page_count == 0) {
      pdb_err_set(err, PDB_ERR_CORRUPT, "bad page count 0");
      goto fail;
    }
  }
  /* WAL: recover pending committed frames FIRST (replays straight to the
   * main file). The header mirror and page-0 cache entry must be seeded
   * only after this, otherwise the cache would hold the pre-recovery
   * header while the disk holds the recovered one. */
  if (pdb_wal_open(db) != 0) {
    pdb_err_set(err, db->last.code ? db->last.code : PDB_ERR_IO,
                "cannot open WAL: %s", db->last.msg[0] ? db->last.msg : "?");
    goto fail;
  }
  if (pdb_wal_recover(db) != 0) {
    pdb_err_set(err, db->last.code ? db->last.code : PDB_ERR_IO,
                "recovery failed: %s", db->last.msg[0] ? db->last.msg : "?");
    goto fail;
  }

  /* seed page 0 into the cache from (recovered) disk */
  if (!pdb_page_get(db, 0)) {
    pdb_err_set(err, PDB_ERR_IO, "cannot read header page");
    goto fail;
  }
  /* verify header CRC */
  {
    uint8_t *p0 = pdb_page_get(db, 0);
    uint32_t stored = pdb_rd32(p0 + ps - 4);
    uint32_t calc = pdb_crc32(0, p0, ps - 4);
    if (stored != calc) {
      pdb_err_set(err, PDB_ERR_CORRUPT, "header checksum mismatch");
      goto fail;
    }
  }
  pdb_header_load(db);
  /* re-stat: WAL replay may have grown the file */
  if (fstat(fd, &st) != 0) {
    pdb_err_set(err, PDB_ERR_IO, "stat '%s' failed: %s", path, strerror(errno));
    goto fail;
  }
  /* Interrupted checkpoint/replay may leave an incomplete last page. A
   * committed WAL can repair it; reject an unaligned file after recovery. */
  if ((uint64_t)st.st_size % ps != 0) {
    pdb_err_set(err, PDB_ERR_CORRUPT,
                "file size %lld is not a multiple of page size %u",
                (long long)st.st_size, ps);
    goto fail;
  }
  if (db->page_count * (uint64_t)ps > (uint64_t)st.st_size) {
    pdb_err_set(err, PDB_ERR_CORRUPT, "page count %u exceeds file", db->page_count);
    goto fail;
  }

  if (pdb_catalog_load(db) != 0) {
    pdb_err_set(err, db->last.code ? db->last.code : PDB_ERR_CORRUPT,
                "catalog load failed: %s", db->last.msg[0] ? db->last.msg : "?");
    goto fail;
  }
  return db;

fail:
  pdb_db_free_resources(db);
  return NULL;
}

void pdb_close(pdb_db *db) {
  if (!db) return;
  if (db->wal_failed) goto done; /* preserve WAL for recovery */
  if (db->in_tx) pdb_tx_rollback(db, NULL);
  else if (!(db->flags & PDB_OPEN_WRITE)) goto done;
  /* checkpoint everything so a clean close leaves no WAL behind */
  pdb_header_seal(db);
  if (pdb_wal_checkpoint(db) != 0) {
    /* best effort: WAL still contains committed frames; next open recovers */
  }
done:
  pdb_db_free_resources(db);
}

int pdb_ensure_writable(pdb_db *db, pdb_error *err) {
  if (!db) return pdb_fail(NULL, err, PDB_ERR_ARG, "database handle required");
  if (db->wal_failed) return pdb_fail(db, err, PDB_ERR_IO, "database requires close and recovery after failed commit");
  if (!(db->flags & PDB_OPEN_WRITE))
    return pdb_fail(db, err, PDB_ERR_PERM, "database opened read-only");
  return 0;
}
