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

$(BUILD)/network_security_test: tests/network_security.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/network_security.c $(LIB) $(LDLIBS)

$(BUILD)/corruption_test: tests/corruption.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/corruption.c $(LIB) $(LDLIBS)

$(BUILD)/overflow_test: tests/overflow.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/overflow.c $(LIB) $(LDLIBS)

$(BUILD)/large_rollback_test: tests/large_rollback.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/large_rollback.c $(LIB) $(LDLIBS)

$(BUILD)/wal_failure_test: tests/wal_failure.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/wal_failure.c $(LIB) $(LDLIBS)

$(BUILD)/wal_matrix_test: tests/wal_matrix.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/wal_matrix.c $(LIB) $(LDLIBS)

$(BUILD)/overflow_legacy_test: tests/overflow_legacy.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/overflow_legacy.c $(LIB) $(LDLIBS)

$(BUILD)/corrupt_cell_test: tests/corrupt_cell.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/corrupt_cell.c $(LIB) $(LDLIBS)

$(BUILD)/wal_corruption_test: tests/wal_corruption.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/missing_page_test: tests/missing_page.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/catalog_limit_test: tests/catalog_limit.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/corrupt_scan_test: tests/corrupt_scan.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/corrupt_index_key_test: tests/corrupt_index_key.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/index_integrity_test: tests/index_integrity.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/index_integrity_lifecycle_test: tests/index_integrity_lifecycle.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/verify_gate_test: tests/verify_gate.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/verify_readonly_test: tests/verify_readonly.c $(LIB) $(CLI)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

# GNU ld fault injection is available on Linux; other platforms retain the
# portable failure and truncation tests.
ifeq ($(shell uname -s),Linux)
$(BUILD)/wal_fault_injection_test: tests/wal_fault_injection.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS) -Wl,--wrap=pwrite -Wl,--wrap=fsync -Wl,--wrap=malloc
$(BUILD)/wal_crash_boundaries_test: tests/wal_crash_boundaries.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS) -Wl,--wrap=pwrite -Wl,--wrap=fsync
$(BUILD)/checkpoint_crash_test: tests/checkpoint_crash.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS) -Wl,--wrap=pwrite -Wl,--wrap=fsync -Wl,--wrap=ftruncate
$(BUILD)/replay_crash_test: tests/replay_crash.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS) -Wl,--wrap=pwrite -Wl,--wrap=fsync -Wl,--wrap=ftruncate
$(BUILD)/checkpoint_fault_test: tests/checkpoint_fault.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS) -Wl,--wrap=pwrite -Wl,--wrap=fsync -Wl,--wrap=ftruncate
FAULT_TEST := $(BUILD)/wal_fault_injection_test $(BUILD)/wal_crash_boundaries_test $(BUILD)/checkpoint_crash_test $(BUILD)/replay_crash_test $(BUILD)/checkpoint_fault_test
endif

test: smoke $(TESTBIN) $(BUILD)/server_test $(BUILD)/backup_test $(BUILD)/locking_test $(BUILD)/primary_key_test $(BUILD)/index_property_test $(BUILD)/network_security_test $(BUILD)/corruption_test $(BUILD)/overflow_test $(BUILD)/large_rollback_test $(BUILD)/wal_failure_test $(BUILD)/wal_matrix_test $(BUILD)/overflow_legacy_test $(BUILD)/corrupt_cell_test $(BUILD)/wal_corruption_test $(BUILD)/missing_page_test $(BUILD)/catalog_limit_test $(BUILD)/corrupt_scan_test $(BUILD)/corrupt_index_key_test $(BUILD)/index_integrity_test $(BUILD)/index_integrity_lifecycle_test $(BUILD)/verify_gate_test $(BUILD)/verify_readonly_test $(FAULT_TEST)
	$(TESTBIN)
	$(BUILD)/server_test
	$(BUILD)/backup_test
	$(BUILD)/locking_test
	$(BUILD)/primary_key_test
	$(BUILD)/index_property_test
	$(BUILD)/network_security_test
	$(BUILD)/corruption_test
	$(BUILD)/overflow_test
	$(BUILD)/large_rollback_test
	$(BUILD)/wal_failure_test
	$(BUILD)/wal_matrix_test
	$(BUILD)/overflow_legacy_test
	$(BUILD)/corrupt_cell_test
	$(BUILD)/wal_corruption_test
	$(BUILD)/missing_page_test
	$(BUILD)/catalog_limit_test
	$(BUILD)/corrupt_scan_test
	$(BUILD)/corrupt_index_key_test
	$(BUILD)/index_integrity_test
	$(BUILD)/index_integrity_lifecycle_test
	$(BUILD)/verify_gate_test
	$(BUILD)/verify_readonly_test
	$(if $(FAULT_TEST),$(BUILD)/wal_fault_injection_test,@true)
	$(if $(FAULT_TEST),$(BUILD)/wal_crash_boundaries_test,@true)
	$(if $(FAULT_TEST),$(BUILD)/checkpoint_crash_test,@true)
	$(if $(FAULT_TEST),$(BUILD)/replay_crash_test,@true)
	$(if $(FAULT_TEST),$(BUILD)/checkpoint_fault_test,@true)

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

$(BUILD)/fuzz_file_driver: fuzz/file_driver.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/fuzz_index_semantic: fuzz/index_semantic.c $(LIB)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

.PHONY: fuzz-smoke
fuzz-smoke: $(BUILD)/fuzz_file_driver $(BUILD)/fuzz_index_semantic
	python3 fuzz/mutate.py 300
	$(BUILD)/fuzz_index_semantic
