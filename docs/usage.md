# Usage and current limitations

## Embedded API

Include `pdb.h`, create with `pdb_create`, or open with `pdb_open` and
`PDB_OPEN_READ | PDB_OPEN_WRITE`. Call `pdb_exec` for statements whose results
are not needed or `pdb_query` for a result; release a successful result with
`pdb_result_free`, and close with `pdb_close`. Parameterized variants bind `?`
placeholders to `pdb_value` arrays. Text values created with `pdb_text` are
owned and must be released using `pdb_value_free`.

The parser supports a subset of SQL: CREATE/DROP TABLE and INDEX, INSERT,
SELECT, UPDATE, DELETE, WHERE, ORDER BY, LIMIT/OFFSET, GROUP BY, HAVING,
aggregate functions and basic inner/left joins. Types are Int, Num, Text, Bool
and Nil. Constraints include primary and unique keys, NOT NULL, defaults and
foreign keys. The smoke tests show examples; this is not a full SQL standard
implementation and edge cases have not been exhaustively validated.

## Transactions and persistence

Writes use a page-based WAL with commit records, checksums, fsync and
checkpointing. BEGIN, COMMIT and ROLLBACK are available through SQL and the C
API. A failed statement in an explicit transaction aborts the transaction.
A WAL commit failure leaves its outcome uncertain: SQL operations and
checkpoints on that handle are rejected. Close and reopen to recover, then
check whether the transaction was applied; do not assume it rolled back.
The recovery tests exercise process exit and a truncated multi-frame commit,
not all possible crashes or I/O failures. WAL version 2 marks the last frame
of each transaction; a version 1 WAL with pending frames is rejected rather
than replayed because its commit boundaries are ambiguous. Preserve the files
and use a previous compatible version to recover such a WAL before upgrading. Durability and ACID guarantees have **not** been established.

Embedded handles are not thread-safe. Opens use a nonblocking exclusive
advisory `flock` on the database file for the lifetime of a handle, including
read-only handles; cooperating concurrent opens return `PDB_ERR_BUSY`. This is
not a complete multi-process protocol: non-cooperating programs, path aliases,
file replacement, creation races, and filesystems
with unsuitable lock semantics can bypass the protection. Use one process and
one handle, and do not access the file concurrently. The legacy TCP server is disabled. A writable open is required
to recover a pending WAL.

`pdb verify FILE` checks implemented structural and index/row invariants and
may recover or checkpoint. `pdb verify FILE --read-only` opens without writing
but rejects a database with committed WAL requiring recovery. Neither mode
proves complete integrity; see [durability.md](durability.md). After a failed
embedded check the handle refuses further queries and writes until a later
check passes. `pdb backup SRC DST` creates a
copy while holding the source lock after checkpointing. The destination and its `-wal`
sidecar must not already exist. Backup uses an exclusive temporary file and
atomically creates the destination without replacing an existing file; it does
not fsync the destination directory and is not crash-tested. Neither replaces independent
backup and restore testing. Use only with no other process accessing the file.

## CLI

Run `build/pdb` for command usage. `create`, `open`, `shell`, `query`, `exec`,
`tables`, `inspect`, `verify`, `backup`, `version`, `serve`, and `user` are
implemented. `query` opens read-only; `exec` and `open` open read-write. The
shell accumulates input until a semicolon and is not a full SQL-aware editor.

## TCP (disabled)

The legacy TCP protocol sends credentials in plaintext and has no TLS. Server
creation, including `pdb serve`, and `pdb_client_auth` now fail with
`PDB_ERR_PERM`; the client authentication API does not send credentials.
The older network integration test is retained but cannot run until a secure
transport and authentication design is implemented. No TCP security or
concurrency guarantees are claimed. Supplying passwords as command-line
arguments to `pdb user add` can also expose them in process listings.

## Overflow format compatibility

Earlier engine versions duplicated the inline prefix in overflow pages and
returned corrupted large values. New overflow cells use flag 2 and store only
the remaining bytes; flag 1 is read using the earlier layout. Existing files
with overflow data should be backed up and checked against independent source
data before upgrading. Compatibility with other implementations and future
format versions has not been exhaustively tested.
