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
- [ ] POORIA language integration (`lib/Database.por`, runtime natives and
      installation process); language regression and integration tests.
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
