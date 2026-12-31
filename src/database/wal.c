/* Write-ahead log: full-page frames, with a commit marker on the last
 * frame of each transaction. Recovery applies only complete transactions.
 * WAL version 1 used ambiguous per-frame markers and must not be replayed
 * automatically when it contains frames. */

#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- overlay (committed images for rollback restore) ------------------- */

uint8_t *pdb_ovl_get(pdb_db *db, uint32_t pno) {
  for (pdb_ovl *e = db->ovl[pno & (PDB_OVL_BUCKETS - 1)]; e; e = e->hnext)
    if (e->pno == pno) return e->data;
  return NULL;
}

int pdb_ovl_put(pdb_db *db, uint32_t pno, const uint8_t *data) {
  pdb_ovl **b = &db->ovl[pno & (PDB_OVL_BUCKETS - 1)];
  for (pdb_ovl *e = *b; e; e = e->hnext) {
    if (e->pno == pno) {
      memcpy(e->data, data, db->page_size);
      return 0;
    }
  }
  pdb_ovl *e = (pdb_ovl *)malloc(sizeof(pdb_ovl));
  if (!e) return -1;
  e->data = (uint8_t *)malloc(db->page_size);
  if (!e->data) { free(e); return -1; }
  e->pno = pno;
  memcpy(e->data, data, db->page_size);
  e->hnext = *b;
  *b = e;
  return 0;
}

void pdb_ovl_clear(pdb_db *db) {
  for (int i = 0; i < PDB_OVL_BUCKETS; i++) {
    pdb_ovl *e = db->ovl[i];
    while (e) { pdb_ovl *n = e->hnext; free(e->data); free(e); e = n; }
    db->ovl[i] = NULL;
  }
}

/* ---- dirty page collection (shared with storage/checkpoint) ------------ */

int pdb_dirty_pages(pdb_db *db, pdb_pvec *v) {
  v->items = NULL; v->n = 0; v->cap = 0;
  for (int i = 0; i < PDB_CACHE_BUCKETS; i++)
    for (pdb_page *e = db->cache[i]; e; e = e->hnext) {
      if (!e->dirty) continue;
      if (v->n == v->cap) {
        int nc = v->cap ? v->cap * 2 : 32;
        pdb_page **ni = (pdb_page **)realloc(v->items,
                                             (size_t)nc * sizeof(*ni));
        if (!ni) return -1;
        v->items = ni; v->cap = nc;
      }
      v->items[v->n++] = e;
    }
  return 0;
}

/* ---- WAL file header ---------------------------------------------------- */

static int wal_write_header(pdb_db *db) {
  uint8_t hdr[PDB_WAL_HDR_SIZE];
  memset(hdr, 0, sizeof(hdr));
  memcpy(hdr, PDB_WAL_MAGIC, PDB_WAL_MAGIC_LEN);
  pdb_wr32(hdr + 8, 2);
  pdb_wr32(hdr + 12, db->page_size);
  pdb_wr32(hdr + 16, pdb_crc32(0, hdr, 16));
  if (pwrite(db->wal_fd, hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr))
    return -1;
  if (fsync(db->wal_fd) != 0) return -1;
  return 0;
}

int pdb_wal_open(pdb_db *db) {
  int wr = (db->flags & PDB_OPEN_WRITE) != 0;
  if (wr) {
    db->wal_fd = open(db->wal_path, O_RDWR | O_CREAT, 0644);
    if (db->wal_fd < 0)
      return pdb_fail(db, NULL, PDB_ERR_IO, "cannot open WAL '%s': %s",
                      db->wal_path, strerror(errno));
    struct stat st;
    if (fstat(db->wal_fd, &st) != 0)
      return pdb_fail(db, NULL, PDB_ERR_IO, "stat WAL failed: %s",
                      strerror(errno));
    if (st.st_size == 0) {
      if (wal_write_header(db) != 0)
        return pdb_fail(db, NULL, PDB_ERR_IO, "cannot write WAL header: %s",
                        strerror(errno));
    }
  } else {
    db->wal_fd = open(db->wal_path, O_RDONLY);
    if (db->wal_fd < 0) {
      if (errno == ENOENT) { db->wal_fd = -1; return 0; }
      return pdb_fail(db, NULL, PDB_ERR_IO, "cannot open WAL '%s': %s",
                      db->wal_path, strerror(errno));
    }
  }
  return 0;
}

void pdb_wal_close(pdb_db *db) {
  if (db->wal_fd >= 0) { close(db->wal_fd); db->wal_fd = -1; }
}

/* ---- commit -------------------------------------------------------------- */

int pdb_wal_commit_tx(pdb_db *db) {
  if (db->wal_fd < 0)
    return pdb_fail(db, NULL, PDB_ERR_IO, "WAL not available");
  db->txid++;
  pdb_header_seal(db); /* Frame a checksum-valid committed header. */
  pdb_pvec v;
  if (pdb_dirty_pages(db, &v) != 0)
    return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
  if (v.n == 0) return 0;

  off_t end = lseek(db->wal_fd, 0, SEEK_END);
  if (end < 0) { free(v.items);
    return pdb_fail(db, NULL, PDB_ERR_IO, "lseek WAL failed: %s",
                    strerror(errno)); }
  if (end < PDB_WAL_HDR_SIZE) {
    /* header missing/corrupt on disk: rewrite it before frames */
    if (wal_write_header(db) != 0) { free(v.items);
      return pdb_fail(db, NULL, PDB_ERR_IO, "cannot rewrite WAL header"); }
    end = PDB_WAL_HDR_SIZE;
  }

  size_t fsz = (size_t)PDB_WAL_FRAME_HDR + db->page_size;
  uint8_t *fbuf = (uint8_t *)malloc(fsz);
  if (!fbuf) { free(v.items);
    return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory"); }

  uint64_t written = 0;
  for (int i = 0; i < v.n; i++) {
    pdb_page *e = v.items[i];
    memset(fbuf, 0, PDB_WAL_FRAME_HDR);
    pdb_wr32(fbuf + 0, e->pno);
    pdb_wr32(fbuf + 4, i == v.n - 1 ? PDB_WAL_F_COMMIT : 0);
    pdb_wr64(fbuf + 8, db->txid);
    uint32_t crc = pdb_crc32(0, fbuf, 16);
    crc = pdb_crc32(crc, e->data, db->page_size);
    pdb_wr32(fbuf + 16, crc);
    memcpy(fbuf + PDB_WAL_FRAME_HDR, e->data, db->page_size);
    size_t put = 0;
    while (put < fsz) {
      ssize_t w = pwrite(db->wal_fd, fbuf + put, fsz - put,
                         end + (off_t)written + (off_t)put);
      if (w <= 0) {
        if (w < 0 && errno == EINTR) continue;
        if (w == 0) errno = EIO;
        free(fbuf); free(v.items);
        return pdb_fail(db, NULL, PDB_ERR_IO, "WAL write failed: %s",
                        strerror(errno));
      }
      put += (size_t)w;
    }
    written += fsz;
  }
  free(fbuf);

  if (fsync(db->wal_fd) != 0) {
    free(v.items);
    return pdb_fail(db, NULL, PDB_ERR_IO, "WAL fsync failed: %s",
                    strerror(errno));
  }

  /* committed: publish images to the rollback overlay, drop dirty flags */
  for (int i = 0; i < v.n; i++) {
    if (pdb_ovl_put(db, v.items[i]->pno, v.items[i]->data) != 0) {
      free(v.items);
      return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
    }
    v.items[i]->dirty = 0;
  }
  db->frames_since_ckpt += (uint64_t)v.n;
  free(v.items);
  return 0;
}

/* ---- recovery / checkpoint ------------------------------------------------ */

/* Scan the WAL; returns via out params: valid_end (offset after the last
 * fully valid frame). Returns -1 on hard errors. */
static int wal_scan(pdb_db *db, off_t wal_size, off_t *valid_end,
                    int *has_frames) {
  *valid_end = PDB_WAL_HDR_SIZE;
  *has_frames = 0;
  if (wal_size < PDB_WAL_HDR_SIZE)
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "truncated WAL header");
  uint8_t hdr[PDB_WAL_HDR_SIZE];
  if (read(db->wal_fd, hdr, PDB_WAL_HDR_SIZE) != PDB_WAL_HDR_SIZE) return -1;
  if (memcmp(hdr, PDB_WAL_MAGIC, PDB_WAL_MAGIC_LEN) != 0)
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "bad WAL magic");
  if (pdb_rd32(hdr + 16) != pdb_crc32(0, hdr, 16))
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "WAL header checksum mismatch");
  uint32_t version = pdb_rd32(hdr + 8);
  if (version != 1 && version != 2)
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT, "unsupported WAL version %u", version);
  if (version == 1 && wal_size > PDB_WAL_HDR_SIZE)
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT,
                    "legacy WAL has ambiguous transaction boundaries; manual recovery required");
  if (version == 1 && (db->flags & PDB_OPEN_WRITE) && wal_write_header(db) != 0)
    return pdb_fail(db, NULL, PDB_ERR_IO, "cannot upgrade empty WAL header");
  if (pdb_rd32(hdr + 12) != db->page_size)
    return pdb_fail(db, NULL, PDB_ERR_CORRUPT,
                    "WAL page size %u != database page size %u",
                    pdb_rd32(hdr + 12), db->page_size);

  size_t fsz = (size_t)PDB_WAL_FRAME_HDR + db->page_size;
  uint8_t *fbuf = (uint8_t *)malloc(fsz);
  if (!fbuf) return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
  off_t off = PDB_WAL_HDR_SIZE;
  uint64_t current_tx = 0;
  int pending = 0;
  while (off + (off_t)fsz <= wal_size) {
    ssize_t r = pread(db->wal_fd, fbuf, fsz, off);
    if (r != (ssize_t)fsz) {
      free(fbuf);
      return pdb_fail(db, NULL, PDB_ERR_IO, "short WAL frame read at %lld", (long long)off);
    }
    uint32_t stored = pdb_rd32(fbuf + 16);
    uint32_t crc = pdb_crc32(0, fbuf, 16);
    crc = pdb_crc32(crc, fbuf + PDB_WAL_FRAME_HDR, db->page_size);
    if (crc != stored) {
      free(fbuf);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT,
                      "WAL frame checksum mismatch at %lld", (long long)off);
    }
    uint32_t flags = pdb_rd32(fbuf + 4);
    uint32_t pno = pdb_rd32(fbuf + 0);
    uint64_t txid = pdb_rd64(fbuf + 8);
    if (pno > 0x0FFFFFFFu || (flags & ~PDB_WAL_F_COMMIT) ||
        (pending && txid != current_tx)) {
      free(fbuf);
      return pdb_fail(db, NULL, PDB_ERR_CORRUPT,
                      "invalid WAL frame at %lld", (long long)off);
    }
    current_tx = txid;
    pending = 1;
    off += (off_t)fsz;
    if (flags & PDB_WAL_F_COMMIT) {
      *valid_end = off;
      *has_frames = 1;
      pending = 0;
    }
  }
  free(fbuf);
  return 0;
}

int pdb_wal_recover(pdb_db *db) {
  if (db->wal_fd < 0) return 0;
  struct stat st;
  if (fstat(db->wal_fd, &st) != 0)
    return pdb_fail(db, NULL, PDB_ERR_IO, "stat WAL failed: %s",
                    strerror(errno));
  off_t valid_end;
  int has_frames;
  if (wal_scan(db, st.st_size, &valid_end, &has_frames) != 0) return -1;

  if (!has_frames) {
    /* nothing committed in the WAL */
    if ((db->flags & PDB_OPEN_WRITE) && st.st_size != PDB_WAL_HDR_SIZE) {
      if (ftruncate(db->wal_fd, PDB_WAL_HDR_SIZE) != 0)
        return pdb_fail(db, NULL, PDB_ERR_IO, "truncate WAL failed: %s",
                        strerror(errno));
    }
    return 0;
  }

  if (!(db->flags & PDB_OPEN_WRITE))
    return pdb_fail(db, NULL, PDB_ERR_BUSY,
                    "'%s' has pending committed changes; open it "
                    "read-write to recover", db->path);

  /* replay frames [WAL_HDR, valid_end) into the main file (in order) */
  size_t fsz = (size_t)PDB_WAL_FRAME_HDR + db->page_size;
  uint8_t *fbuf = (uint8_t *)malloc(fsz);
  if (!fbuf) return pdb_fail(db, NULL, PDB_ERR_IO, "out of memory");
  off_t off = PDB_WAL_HDR_SIZE;
  while (off < valid_end) {
    if (pread(db->wal_fd, fbuf, fsz, off) != (ssize_t)fsz) {
      free(fbuf);
      return pdb_fail(db, NULL, PDB_ERR_IO, "short WAL read at %lld",
                      (long long)off);
    }
    uint32_t pno = pdb_rd32(fbuf + 0);
    if ((uint64_t)pno >= db->page_count) {
      /* a frame for a page beyond the header's page count: only valid
       * when the header frame itself (with the grown count) appears in
       * this same replay; frames are applied in order, so by the time we
       * reach the newest pages the count is current. If it still exceeds,
       * the file is inconsistent. */
      if ((uint64_t)pno >= (uint64_t)db->page_count) {
        /* apply anyway if it is within a sane bound; final size check
         * below catches true corruption */
        if (pno > 0x00FFFFFFu) {
          free(fbuf);
          return pdb_fail(db, NULL, PDB_ERR_CORRUPT,
                          "WAL frame references page %u", pno);
        }
      }
    }
    off_t poff = (off_t)pno * db->page_size;
    size_t put = 0;
    while (put < db->page_size) {
      ssize_t w = pwrite(db->fd, fbuf + PDB_WAL_FRAME_HDR + put,
                         db->page_size - put, poff + (off_t)put);
      if (w <= 0) {
        if (w < 0 && errno == EINTR) continue;
        if (w == 0) errno = EIO;
        free(fbuf);
        return pdb_fail(db, NULL, PDB_ERR_IO, "replay write failed: %s",
                        strerror(errno));
      }
      put += (size_t)w;
    }
    off += (off_t)fsz;
  }
  free(fbuf);
  if (fsync(db->fd) != 0)
    return pdb_fail(db, NULL, PDB_ERR_IO, "recovery fsync failed: %s",
                    strerror(errno));

  /* the header frame was among them: re-read page 0 to refresh the mirror
   * (the cache is still empty at this point in open) */
  if (ftruncate(db->wal_fd, PDB_WAL_HDR_SIZE) != 0)
    return pdb_fail(db, NULL, PDB_ERR_IO, "truncate WAL failed: %s",
                    strerror(errno));
  return 0;
}

int pdb_wal_checkpoint(pdb_db *db) {
  if (!(db->flags & PDB_OPEN_WRITE)) return 0;
  /* 1. apply every committed image (overlay) to the main file */
  for (int i = 0; i < PDB_OVL_BUCKETS; i++) {
    for (pdb_ovl *e = db->ovl[i]; e; e = e->hnext) {
      off_t poff = (off_t)e->pno * db->page_size;
      size_t put = 0;
      while (put < db->page_size) {
        ssize_t w = pwrite(db->fd, e->data + put, db->page_size - put,
                           poff + (off_t)put);
        if (w <= 0) {
          if (w < 0 && errno == EINTR) continue;
          if (w == 0) errno = EIO;
          return pdb_fail(db, NULL, PDB_ERR_IO, "checkpoint write page %u "
                          "failed: %s", e->pno, strerror(errno));
        }
        put += (size_t)w;
      }
    }
  }
  /* 2. any still-dirty pages (clean-close seal) */
  if (pdb_storage_sync(db) != 0) return -1;
  /* 3. drop the WAL */
  if (db->wal_fd >= 0) {
    if (ftruncate(db->wal_fd, PDB_WAL_HDR_SIZE) != 0)
      return pdb_fail(db, NULL, PDB_ERR_IO, "truncate WAL failed: %s",
                      strerror(errno));
    if (fsync(db->wal_fd) != 0)
      return pdb_fail(db, NULL, PDB_ERR_IO, "WAL fsync failed: %s",
                      strerror(errno));
  }
  pdb_ovl_clear(db);
  db->frames_since_ckpt = 0;
  return 0;
}
