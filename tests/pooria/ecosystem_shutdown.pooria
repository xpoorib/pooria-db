use PooriaDB.
let db be PooriaDB.open("shutdown.pdb").
PooriaDB.execute(db, "CREATE TABLE t (id Int PRIMARY KEY);", []).
PooriaDB.execute(db, "INSERT INTO t VALUES (1);", []).
PooriaDB.execute(db, "BEGIN;", []).
PooriaDB.execute(db, "INSERT INTO t VALUES (2);", []).
# Deliberately omit close: VM shutdown should rollback and release the handle.
