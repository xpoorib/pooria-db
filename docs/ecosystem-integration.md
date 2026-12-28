# POORIA ecosystem integration

The POORIA ecosystem now includes an official `PooriaDB` native module and a
vendored snapshot of this independent engine. At ecosystem commit
`e9849f0c252f5f3933d72a98d185c80434c02004`, it builds PooriaDB by default on
POSIX systems; it is distinct from the ecosystem's SQLite `Database` module.
See the ecosystem's `docs/POORIADB.md` for its API, version pin and build
instructions. Its snapshot must be refreshed separately to pick up upstream
engine changes. No other repository is modified by this checkout.

Integration validation performed here: the ecosystem commit above was cloned,
its `vendor/pooriadb` engine files replaced locally with this working tree's
`src/database/*.[ch]`, and its `tests/pooriadb.sh` and
`POR_GC_STRESS=1 ./por test tests/pooriadb_test.pooria` passed on Linux. This is
a local compatibility test, not a claim that the ecosystem's published
snapshot contains these changes.

The older self-contained bridge under `integration/ecosystem/` predates the
official integration. Its separate module uses positional row lists and is
not API-compatible with the official module, which returns named row maps.
Use the official ecosystem module for new applications. Neither integration
establishes production readiness: recovery, concurrent access, and security
limitations remain described in `usage.md` and `ROADMAP.md`.
