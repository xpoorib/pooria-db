# PooriaDB (work in progress)

PooriaDB is an experimental native database engine written in C, with its own
page format, B+ trees, SQL execution, and write-ahead log. It does not use an
external database as its storage engine. **It is not production-ready**: the
POORIA language binding and extensive durability, concurrency and security
validation are still outstanding. See [ROADMAP.md](ROADMAP.md).

## Build and test

Requires a POSIX environment, a C compiler, make and pthreads.

```sh
make
make test
make bench
build/pdb create example.pdb
build/pdb exec example.pdb "CREATE TABLE people (id Int PRIMARY KEY, name Text NOT NULL);"
build/pdb exec example.pdb "INSERT INTO people VALUES (1, 'Ada');"
build/pdb query example.pdb "SELECT * FROM people;"
build/pdb verify example.pdb
```

`build/libpooriadb.a` and `src/database/pdb.h` provide the embedded C API;
link with `-lm -lpthread`. See [docs/usage.md](docs/usage.md) for SQL,
transactions, CLI and network limitations. The TCP server and client authentication are disabled because the existing
protocol has no TLS and sends passwords in plaintext.

The POORIA ecosystem includes an official experimental PooriaDB module;
see [ecosystem integration](docs/ecosystem-integration.md) for version and
compatibility details. The standalone POORIA language runtime requires a
separate experimental bridge, described in [POORIA integration](docs/pooria-integration.md).

Durability and recovery evidence and limitations: [docs/durability.md](docs/durability.md).
