use PooriaDB.
let db be PooriaDB.open("shutdown.pdb").
let rows be PooriaDB.query(db, "SELECT COUNT(*) FROM t;", []).
let row as List[Any] be rows[0].
assert(to_int(to_text(row[0])) == 1, "VM shutdown rolled back transaction").
PooriaDB.close(db).
print("PooriaDB VM shutdown rollback OK").
