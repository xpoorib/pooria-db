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
one handle, and do not access the file concurrently. The TCP server uses a
mutex to serialize its own clients and holds it over explicit transactions.
This does not coordinate external embedded users. A writable open is required
to recover a pending WAL.

`pdb verify FILE` performs structural checks; `pdb backup SRC DST` creates a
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

## TCP (experimental, not secure for deployment)

`pdb serve FILE --host 127.0.0.1 --port 7321` runs a threaded server. Users
can be added using `pdb user add FILE NAME PASSWORD read|write|admin` while the
server is stopped. Passwords passed on the command line may be visible to
other local users. The server refuses to start without a configured user and accepts only IPv4
loopback bind addresses. It limits active connections to 64 and uses a
30-second socket I/O timeout. The protocol has **no encryption**, transmits
passwords in cleartext, and its password hashing and authorization have not
been security audited. Restrict access to trusted local development only.
There is no TLS, account lockout, hostname resolution, or complete multi-process
coordination. Stop all other database users before opening the server.

The line-oriented protocol accepts `AUTH user password`, `PING`, `QUIT`, and
`SQL length` followed by exactly that many SQL bytes. Use the experimental
`pdb_client_*` API rather than relying on a stable wire format.
