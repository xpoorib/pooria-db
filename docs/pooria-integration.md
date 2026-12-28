# Experimental POORIA integration

PooriaDB includes a native bridge and `Database` module for a **custom POORIA
runtime build**, not for an unmodified `por` executable. It was exercised with
xpoorib/pooria-language commit `9260570e54ee33f0b5b4c603da2542628b23750c`
on Linux. The bridge depends on private VM/GC/registry interfaces, not a stable
ABI. Other versions and platforms have not been validated.

Build with an existing language source checkout (it is copied, not modified):

```sh
make pooria-test POORIA_SRC=/path/to/pooria-language
build/pooria-language/por run tests/pooria/integration.pooria
```

The generated runtime and copied source are under ignored `build/`. The build
script checks the registry and VM-destruction hooks but does not guarantee
compatibility with arbitrary future POORIA versions. Rebuild after upgrading
POORIA or PooriaDB. A normal POORIA installation does not include this module.

`Database.open(path)` creates or opens a database and returns an integer handle;
`Database.query(handle, sql, params)` executes one SQL statement and returns a
list of rows, each a positional list of values. `Database.execute` discards
those rows; `Database.close` closes the handle. Bind parameters as a list using
`?` placeholders. Supported values are Nil, Bool, Int, Num and Text; other
values raise a catchable `database` error. SQL errors and invalid handles do
likewise. BEGIN, COMMIT and ROLLBACK are executed as SQL. Statement results
for writes are the engine's status rows, not necessarily empty. See
`tests/pooria/integration.pooria` for a runnable example.

Close handles explicitly; VM destruction also closes remaining handles and
rolls back active transactions through the engine. Handles are bound to their
originating VM and cannot be used after close. Do not use a VM/handle
concurrently from multiple threads. Query results are materialized in memory;
there is no streaming, named columns, reusable prepared-statement object, or
stable C extension interface. The underlying database remains experimental;
see `usage.md` for locking, recovery and security restrictions.
