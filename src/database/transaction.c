/* transaction.c — BEGIN / COMMIT / ROLLBACK, autocommit, checkpoint policy.
 *
 * Transactions are experimental. Embedded handles are not thread-safe;
 * cooperating opens use an exclusive advisory file lock. A failed WAL
 * commit has an uncertain outcome, and the handle must be closed and reopened.
 * The test suite does not establish full atomicity or durability.
 */

#include "internal.h"

int pdb_tx_begin(pdb_db *db, int implicit, pdb_error *err) {
  if (pdb_verify_gate(db, err) != 0) return -1;
  if (pdb_ensure_writable(db, err) != 0) return -1;
  if (db->in_tx)
    return pdb_fail(db, err, PDB_ERR_TX, "already in a transaction");
  db->in_tx = 1;
  db->implicit_tx = implicit;
  return 0;
}

int pdb_tx_commit(pdb_db *db, pdb_error *err) {
  if (pdb_ensure_writable(db, err) != 0) return -1;
  if (!db->in_tx)
    return pdb_fail(db, err, PDB_ERR_TX, "no active transaction");

  /* persist any catalog changes first so they are framed with this commit */
  if (db->cat_dirty) {
    if (pdb_catalog_flush(db) != 0) {
      pdb_error tmp = db->last;
      pdb_tx_rollback(db, NULL);
      if (err) *err = tmp;
      return -1;
    }
    db->cat_dirty = 0;
  }

  if (pdb_wal_commit_tx(db) != 0) {
    int c = db->last.code ? db->last.code : PDB_ERR_IO;
    char msg[512];
    snprintf(msg, sizeof(msg), "%s", db->last.msg);
    pdb_tx_rollback(db, NULL);
    /* A failed write/fsync or post-fsync allocation may leave a complete
     * commit on disk. Never checkpoint or reuse this handle. */
    db->wal_failed = 1;
    pdb_err_set(err, c, "commit outcome uncertain; close and reopen for recovery: %s", msg);
    db->last.code = c;
    snprintf(db->last.msg, sizeof(db->last.msg), "%s", msg);
    return -1;
  }

  db->in_tx = 0;
  db->implicit_tx = 0;

  /* checkpoint policy: after a successful commit */
  if (db->ckpt_pages >= 0 &&
      db->frames_since_ckpt >= (uint64_t)db->ckpt_pages) {
    pdb_wal_checkpoint(db); /* non-fatal: WAL still holds the frames */
  }
  return 0;
}

int pdb_tx_rollback(pdb_db *db, pdb_error *err) {
  if (!db->in_tx) {
    if (err) pdb_err_set(err, PDB_ERR_TX, "no active transaction");
    return -1;
  }
  pdb_rollback_pages(db);
  db->in_tx = 0;
  db->implicit_tx = 0;
  db->cat_dirty = 0;
  /* rebuild the in-memory catalog from the restored pages */
  pdb_catalog_clear(&db->cat);
  if (pdb_catalog_load(db) != 0) {
    if (err) *err = db->last;
    return -1;
  }
  if (err) pdb_err_clear(err);
  return 0;
}

int pdb_begin(pdb_db *db, pdb_error *err) {
  return pdb_tx_begin(db, 0, err);
}

int pdb_commit(pdb_db *db, pdb_error *err) {
  return pdb_tx_commit(db, err);
}

int pdb_rollback(pdb_db *db, pdb_error *err) {
  return pdb_tx_rollback(db, err);
}

int pdb_in_transaction(const pdb_db *db) { return db && db->in_tx; }

int pdb_checkpoint(pdb_db *db, pdb_error *err) {
  if (!db) return -1;
  if (db->in_tx)
    return pdb_fail(db, err, PDB_ERR_TX, "cannot checkpoint inside a transaction");
  if (pdb_ensure_writable(db, err) != 0) return -1;
  if (db->cat_dirty) {
    if (pdb_catalog_flush(db) != 0) {
      if (err) *err = db->last;
      return -1;
    }
    db->cat_dirty = 0;
  }
  if (pdb_wal_checkpoint(db) != 0) {
    if (err) *err = db->last;
    return -1;
  }
  return 0;
}
