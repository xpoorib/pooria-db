use Database.
use Conversion.
use Files.
let path be Files.temp_file().
Files.remove(path).
if Files.exists(path + "-wal") then Files.remove(path + "-wal"). end
let db be Database.open(path).
Database.query(db, "CREATE TABLE people (id Int PRIMARY KEY, name Text NOT NULL);", []).
Database.query(db, "INSERT INTO people VALUES (?, ?);", [1, "Ada' O'Brien"]).
Database.query(db, "BEGIN;", []).
Database.query(db, "INSERT INTO people VALUES (?, ?);", [2, "rollback"]).
Database.query(db, "ROLLBACK;", []).
let rows be Database.query(db, "SELECT id, name FROM people WHERE id = ?;", [1]).
let row be Conversion.expect_list(rows[0]).
assert(Conversion.expect_int(row[0]) == 1, "id").
assert(Conversion.expect_text(row[1]) == "Ada' O'Brien", "text").
Database.close(db).
let db2 be Database.open(path).
let counts be Database.query(db2, "SELECT COUNT(*) FROM people;", []).
assert(Conversion.expect_int(Conversion.expect_list(counts[0])[0]) == 1, "persistence and rollback").
let bad be false.
attempt
  Database.query(db2, "INSERT INTO people VALUES (?, ?);", [2, [1]]).
rescue e as Error
  set bad to true.
end
assert(bad, "unsupported parameter rejected").
Database.close(db2).
let closed be false.
attempt
  Database.query(db2, "SELECT 1;", []).
rescue e as Error
  set closed to true.
end
assert(closed, "closed handle rejected").
Files.remove(path).
if Files.exists(path + "-wal") then Files.remove(path + "-wal"). end
print("PooriaDB integration OK").
