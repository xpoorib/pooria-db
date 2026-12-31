# Roadmap and implementation status

A checked item means the listed implementation and its currently stated tests
exist; it is not a claim of production readiness or exhaustive verification.

- [x] Native C page storage and B+ tree implementation; smoke-tested through SQL.
- [x] SQL subset with schema, indexes, filtering, joins and aggregates; 60
      smoke checks cover representative cases.
- [x] Transaction/WAL implementation with fork-and-exit and truncated-commit recovery tests.
- [x] C API and command-line build; basic manual CLI exercise.
- [ ] TCP server and client authentication disabled until secure transport and
      authentication are implemented; previous integration tests are retained.
- [x] Basic benchmark for inserts, index lookups and a scan.
- [x] Experimental POORIA bridge built as a custom runtime; basic integration
      and GC-stress tests pass against one pinned language revision.
- [ ] Stable POORIA integration: supported runtime ABI, distribution, prepared
      statements, expanded lifecycle, error and concurrency testing.
- [ ] Expand WAL I/O and allocation failure coverage: failed commit now
      invalidates the handle, but partial writes, fsync failure and OOM after
      fsync need deterministic fault-injection tests.
- [ ] Comprehensive SQL, B+ tree, storage, corruption and fuzz tests.
- [ ] Full crash matrix, injected I/O failures and concurrency tests; documented
      and verified isolation and durability guarantees.
- [ ] Secure server design: encryption, strong password storage, robust protocol
      handling, authorization review and security audit.
- [ ] Complete multi-process coordination (advisory exclusive open locks are
      implemented but do not cover path replacement or creation races),
      production-quality backup validation, and
      performance benchmarking under representative workloads.
- [ ] Complete architecture, file-format, SQL and API reference documentation.

Until these are completed, treat the engine as experimental and do not rely on
it for valuable data or untrusted clients.

- [x] Experimental separate `PooriaDB` native module for one tested POORIA
      ecosystem revision, with parameterized queries and GC-stress test.
- [ ] Upstream ecosystem distribution/registration, stable extension ABI and
      compatibility with its existing SQLite-oriented `Database` backend API.

- [x] Validate this engine against the official ecosystem PooriaDB module on
      Linux (ecosystem revision e9849f0, local engine replacement).
- [ ] Publish an engine revision and refresh the ecosystem vendor pin; run
      the complete cross-platform and durability validation before a stable release.
- [x] Regression test indexed ranges against table scans across reopen, with
      deterministic inserts, updates and deletes; repair page compaction and
      per-tree leaf-chain checking found by that test.
- [ ] Broaden B+ tree property tests to varied page sizes, variable-length and
      overflow records, randomized operation sequences, and crash injection.

- [x] Repair overflow payload serialization; test a 9000-byte text value across reopen.
- [x] Test one legacy duplicated-prefix overflow layout and account for
      overflow pages during structural verification.
- [ ] Test additional legacy overflow sizes and compatibility across releases.

- [x] Roll back transactions larger than 1,024 dirty cache pages without
      leaving uncommitted pages behind; regression checks reopen and verify.

- [x] Test seven WAL truncation points across two commits and repeat recovery.
- [x] Validate B-tree cell bounds in the integrity verifier and reject a
      regression fixture with an invalid slot. Normal query paths still need
      independent hardening against malicious database files.
- [x] Allow cache growth beyond its soft limit when all pages are dirty; a
      transaction exceeding 8192 dirty pages no longer spins indefinitely.

- [x] On Linux/GNU-compatible linkers, inject a short WAL write followed by
      an error, a WAL fsync error, a post-fsync overlay allocation failure, and
      a zero-byte checkpoint write. Recovery and fail-closed behavior are
      checked; this does not emulate power loss or storage hardware behavior.
- [ ] Exercise interrupted recovery, disk-full and fsync errors at every
      checkpoint/recovery step, and validate power-loss durability.

- [x] Fail closed on full-frame WAL checksum/metadata corruption and truncated
      WAL headers, preserving the WAL for investigation.
- [x] Test process exits immediately before and after each WAL write and fsync
      for one small commit; this does not simulate power loss.
- [ ] Harden every normal read path against malformed database files and fuzz
      them; integrity verification alone is insufficient.
- [x] Regression-test interrupted checkpoint/replay including partial page writes,
      and reject a missing complete page after recovery.
- [x] Replace the catalog flush fixed-size page array with bounded dynamic storage.
- [ ] Harden normal B-tree reads and catalog/index metadata against adversarial
      inputs; run sustained coverage-guided fuzzing and preserve findings.

- [x] Bound B-tree page-cell access and leaf traversal; propagate scan errors
      and reject selected corrupt cells rather than return partial results.
- [x] Validate catalog and index-key semantics; fail closed on the handle
      (SQL, transactions, metadata) after verification fails.
- [ ] Validate overlapping cell layouts, remaining catalog constraints and
      foreign-key relationships; strengthen read paths and fuzz beyond the
      limited existing fixtures.
- [x] Cross-check live index entries and table rows in both directions, index
      key encodings, unique encoded values, and index column/table references.
- [x] Offer `pdb verify FILE --read-only`, refusing recovery-required WAL.
- [ ] Validate remaining catalog, foreign-key and page-layout invariants and
      harden all paths against malicious files; test broader schema types and
      larger databases under coverage-guided fuzzing.
