# Roadmap and implementation status

A checked item means the listed implementation and its currently stated tests
exist; it is not a claim of production readiness or exhaustive verification.

- [x] Native C page storage and B+ tree implementation; smoke-tested through SQL.
- [x] SQL subset with schema, indexes, filtering, joins and aggregates; 60
      smoke checks cover representative cases.
- [x] Transaction/WAL implementation with fork-and-exit and truncated-commit recovery tests.
- [x] C API and command-line build; basic manual CLI exercise.
- [x] Experimental TCP client/server; authentication, permissions, disconnect
      rollback and idle shutdown exercised by a local test.
- [x] Basic benchmark for inserts, index lookups and a scan.
- [x] Experimental POORIA bridge built as a custom runtime; basic integration
      and GC-stress tests pass against one pinned language revision.
- [ ] Stable POORIA integration: supported runtime ABI, distribution, prepared
      statements, expanded lifecycle, error and concurrency testing.
- [ ] Handle WAL I/O errors and out-of-memory during commit robustly; test
      fault injection and commit-outcome ambiguity.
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
