# Durability and recovery status

PooriaDB is experimental. It does not currently promise production-grade
atomicity, power-loss durability, or safe handling of untrusted database files.
Use independent backups and do not use it as the sole copy of valuable data.

## Implemented behavior

A successful write transaction appends page frames and a final commit marker to
the WAL and calls `fsync` on the WAL before reporting success. A failed WAL
commit invalidates the handle; close and reopen it for recovery. The failed
commit's outcome is uncertain. Recovery scans complete frames and replays only
transactions ending in a valid commit marker. Checkpoint writes committed pages
to the database and synchronizes it before truncating the WAL. Incomplete WAL
frame tails are discarded on writable recovery. Full frames with invalid
checksums or invalid metadata, and truncated WAL headers, cause open to fail;
the WAL is retained. This is a conservative change: a full-sized torn frame also
requires manual investigation. A truncated tail is indistinguishable from some
forms of media damage; absence of an error is not proof that all previously
acknowledged transactions survived.

## Evidence and limits

The suite tests committed and uncommitted process exits; seven WAL truncation
points; before/after syscall exits around a small two-page commit; injected WAL
short write, fsync and post-fsync allocation failures; a zero-byte checkpoint
write; and full-frame corruption. It also tests backup/restore, locking, index
comparisons and selected integrity checks. The process-exit tests exercise OS
cache-visible bytes, not power failure. Fault injection uses GNU-compatible
linker wrapping on Linux and does not model every I/O boundary or disk behavior.

No durability guarantee is made against filesystem, controller or hardware
failure. Directory synchronization and all creation/rename persistence cases
have not been established. Interrupted checkpoint/recovery, ENOSPC, and all
fsync error points need broader testing. Recovery currently depends on enough
of the main-file header being readable to determine page size; a torn header
can prevent automatic recovery even if WAL data exists. Opening/querying
corrupt or malicious databases is not comprehensively hardened and checksums
are not cryptographic authentication. A caller must not treat an untrusted file
as safe. The integrity verifier does not make every normal query path safe.

TCP service and client authentication remain disabled pending a reviewed TLS,
authentication, authorization and resource-limiting implementation.

## Further recovery and input audit (Linux)

The database size alignment check now runs after WAL replay, allowing the WAL
in the tested cases to repair a partial last page left by checkpoint or replay.
After recovery, a header claiming pages beyond the file is rejected. Recovery
still requires an initially recognizable main header and an intact WAL; this
is not a general torn-header repair mechanism. A catalog spanning more than
256 pages previously overflowed a fixed stack array; catalog flush now collects
its page chain dynamically and bounds chain traversal.

Additional deterministic process-exit tests cover 32 before/after checkpoint
syscall boundaries, 13 half-page checkpoint writes, 30 before/after replay
syscall boundaries, and 13 half-page replay writes for a single growing
transaction fixture. Each is followed by two successful opens and verification.
These numbers describe this fixture, not every possible transition. Separate
checkpoint tests inject ENOSPC on a database write, database fsync failure, WAL
truncate failure and WAL fsync failure; each explicitly reports the error and
is followed by recovery. These are process and syscall simulations, not actual
power-loss or physical-media tests.

The file-input audit has identified these main reading surfaces: initial
header and page cache (`storage.c`); WAL header/frames and replay (`wal.c`);
catalog chain and records (`schema.c`); B-tree cells and overflow chains
(`btree.c`, `page.c`); rows and index keys (`serializer.c`); and structural
verification (`recovery.c`). This is an inventory, **not** a completed safety
audit. B-tree search and cursor paths now validate page directories, cell extents,
rowid key sizes, and content offsets before access; cursor scans also bound
leaf-link traversal. These checks are not a complete audit of catalog, index
key semantics, page overlap, or all other reading paths. Do not open untrusted
input. Checksums alone do not authenticate a WAL or make metadata safe.

`make fuzz-smoke` runs deterministic byte mutations across database, WAL and
combined recovery inputs; it is a small process-isolated smoke fuzzer, not a
coverage-guided campaign. The driver now executes one simple table query before structural verification.
It does not establish that unverified queries are safe or that valid-looking
corruption cannot return incorrect results. Read, allocation,
rename and recovery-fsync failure coverage remains incomplete. No claim of
comprehensive crash, corruption or fault coverage is made.

Latest local run: 300 deterministic mutation cases in a normal GCC build and
300 with GCC ASan/UBSan, with no process failures. The complete current test
suite also passed under both the GCC `-Werror` build and GCC ASan/UBSan.
Clang and Valgrind were not available in this environment. Repository CI
(`ci.yml`) compiles and runs the full test suite with both GCC and Clang,
including an ASan/UBSan stage; the commit carrying this document passed both
jobs. Valgrind and coverage-guided fuzzing campaigns have not been run. The catalog stress
regression constructs a large catalog through internal structures rather than
through a SQL workload; it checks flush, reopen and structural verification.

## Later B-tree hardening

Regression fixtures exercise a corrupt first-leaf slot during a query, a
corrupt later leaf, a cyclic leaf chain, and an invalid content offset. Scans
now propagate cursor errors instead of returning a partial successful result.
Index-comparator length arithmetic was hardened against a reproduced signed
integer overflow, and index scan failures are propagated. The full suite and
300 deterministic input mutations passed with GCC ASan/UBSan in this run.
These checks do not validate every semantic constraint on every index key or
make arbitrary database files safe.

## Implemented integrity checks

`pdb_verify` rejects an active transaction. It checks the current header and
file size, walks the catalog and freelist chains, marks pages to detect
out-of-range, multiply owned and unreachable pages, and checks each listed
table and index tree. Tree checks include page and cell bounds, key ordering,
separator range bounds, child and leaf links, row decoding, and overflow page
ownership. Index keys are checked for expected encoded column types and sizes;
index column references and table references are validated.

After structural checks, the verifier cross-checks both directions: each live
row with no NULL indexed column must have its exact live index key and rowid;
each live index entry must reference a live row whose indexed values reproduce
that key. Key and payload rowids must agree, and repeated live encoded values
in a unique index are rejected. Dead index entries are allowed. Rows with any
NULL indexed component are not expected to have index entries. The check
scans rows and indexes and may be expensive on large databases.

Use `pdb verify FILE --read-only` to check an already recovered file without
writing the database or WAL. It refuses a committed WAL that requires recovery.
The historical `pdb verify FILE` opens read-write and can recover or checkpoint;
the `pdb_verify` API can also checkpoint on a writable handle. Read-only
verification still uses an advisory exclusive lock.

After a failed `pdb_verify` on an embedded handle, the engine fails closed:
`pdb_query`, `pdb_exec`, `pdb_begin` and the metadata helpers refuse further
work on that handle until a later `pdb_verify` passes (for example after the
damage is repaired). This is per-handle and best effort: a handle that never
runs `pdb_verify` is not gated, and an application that opens a corrupt file
can still observe incomplete results from queries run before verification.
Verification is explicit; ordinary queries do not detect semantic corruption.

These are **implemented checks, not a complete integrity guarantee**. In
particular, the checker does not establish every catalog constraint, foreign-key
relationship, cell non-overlap, or database-wide semantic invariant; ordinary
query paths are not all hardened for malicious input. B-tree pages lack per-page
checksums, so valid-looking corruption and coordinated changes may be
undetectable. Tree separator range validation does not prove all application
semantics. The process-exit tests are not power-loss tests.

Latest semantic validation: a regression covers missing, stale, dangling,
rowid-mismatched and duplicate-unique index entries and invalid index metadata;
another covers insert, update, delete, rollback, process exit/recovery, reopen
and read-only backup validation. A deterministic 120-case in-memory index
mutation run and 300 file mutation cases passed both normal GCC and GCC
ASan/UBSan runs. These are limited smoke campaigns, not exhaustive fuzzing.
Clang remains unavailable in this environment.
