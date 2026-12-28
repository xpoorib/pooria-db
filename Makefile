# PooriaDB — native database engine
CC      ?= gcc
CFLAGS  ?= -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter
CPPFLAGS = -Isrc/database
LDLIBS   = -lm -lpthread

BUILD   := build
DB_SRC  := $(wildcard src/database/*.c)
DB_OBJ  := $(patsubst src/database/%.c,$(BUILD)/%.o,$(DB_SRC))
LIB     := $(BUILD)/libpooriadb.a
CLI     := $(BUILD)/pdb
TESTBIN := $(BUILD)/recovery
BENCHBIN := $(BUILD)/bench

.PHONY: all clean test bench smoke

all: $(LIB) $(CLI)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/database/%.c $(wildcard src/database/*.h) | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

$(LIB): $(DB_OBJ)
	ar rcs $@ $^

$(CLI): src/cli.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ src/cli.c $(LIB) $(LDLIBS)

$(TESTBIN): tests/recovery.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/recovery.c $(LIB) $(LDLIBS)

$(BENCHBIN): bench/bench.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ bench/bench.c $(LIB) $(LDLIBS)

smoke: tests/smoke.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $(BUILD)/smoke tests/smoke.c $(LIB) $(LDLIBS)
	$(BUILD)/smoke

$(BUILD)/server_test: tests/server.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/server.c $(LIB) $(LDLIBS)

$(BUILD)/backup_test: tests/backup.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/backup.c $(LIB) $(LDLIBS)

$(BUILD)/locking_test: tests/locking.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/locking.c $(LIB) $(LDLIBS)

$(BUILD)/primary_key_test: tests/primary_key.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/primary_key.c $(LIB) $(LDLIBS)

$(BUILD)/index_property_test: tests/index_property.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/index_property.c $(LIB) $(LDLIBS)

test: smoke $(TESTBIN) $(BUILD)/server_test $(BUILD)/backup_test $(BUILD)/locking_test $(BUILD)/primary_key_test $(BUILD)/index_property_test
	$(TESTBIN)
	$(BUILD)/server_test
	$(BUILD)/backup_test
	$(BUILD)/locking_test
	$(BUILD)/primary_key_test
	$(BUILD)/index_property_test

bench: $(BENCHBIN)
	$(BENCHBIN)

clean:
	rm -rf $(BUILD)

# Supply an existing POORIA source checkout: make pooria-test POORIA_SRC=/path
.PHONY: pooria-build pooria-test
pooria-build:
	@test -n "$(POORIA_SRC)" || (echo 'set POORIA_SRC to a POORIA source checkout' >&2; exit 1)
	./integration/build.sh "$(POORIA_SRC)"

pooria-test: pooria-build
	$(BUILD)/pooria-language/por run tests/pooria/integration.pooria
	POR_GC_STRESS=1 $(BUILD)/pooria-language/por run tests/pooria/integration.pooria

.PHONY: ecosystem-build ecosystem-test
ecosystem-build:
	@test -n "$(ECOSYSTEM_SRC)" || (echo 'set ECOSYSTEM_SRC to a POORIA ecosystem source checkout' >&2; exit 1)
	./integration/ecosystem/build.sh "$(ECOSYSTEM_SRC)"

ecosystem-test: ecosystem-build
	./integration/ecosystem/test.sh
