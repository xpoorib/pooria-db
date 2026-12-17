use PooriaDB.
let db be PooriaDB.open("eco-test.pdb").
PooriaDB.execute(db, "CREATE TABLE people (id Int PRIMARY KEY, name Text NOT NULL);", []).
PooriaDB.execute(db, "INSERT INTO people VALUES (?, ?);", [1, "Ada' O'Brien"]).
PooriaDB.execute(db, "BEGIN;", []).
PooriaDB.execute(db, "INSERT INTO people VALUES (?, ?);", [2, "rollback"]).
PooriaDB.execute(db, "ROLLBACK;", []).
let rows be PooriaDB.query(db, "SELECT id, name FROM people WHERE id = ?;", [1]).
let row as List[Any] be rows[0].
assert(to_int(to_text(row[0])) == 1, "id").
assert(to_text(row[1]) == "Ada' O'Brien", "text").
PooriaDB.close(db).
let db2 be PooriaDB.open("eco-test.pdb").
let counts be PooriaDB.query(db2, "SELECT COUNT(*) FROM people;", []).
let first as List[Any] be counts[0].
assert(to_int(to_text(first[0])) == 1, "rollback and persistence").
let bad be false.
attempt
  PooriaDB.query(db2, "INSERT INTO people VALUES (?, ?);", [2, [1]]).
rescue e as Error
  set bad to true.
end
assert(bad, "unsupported parameter").
PooriaDB.close(db2).
let closed be false.
attempt
  PooriaDB.query(db2, "SELECT 1;", []).
rescue e as Error
  set closed to true.
end
assert(closed, "closed handle").
print("PooriaDB ecosystem integration OK").
