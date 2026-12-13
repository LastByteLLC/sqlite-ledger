# sqlite-ledger build. Requires a C11 compiler (clang >= 14 or gcc >= 11),
# SQLite >= 3.38 headers, and pkg-config. `make wasm` also needs wasi-sdk.

CC           ?= cc
CLANG_FORMAT ?= clang-format
CLANG_TIDY   ?= clang-tidy
WASI_SDK     ?= /opt/wasi-sdk
CFLAGS       ?= -O2 -g
WARN         := -Wall -Wextra -Wpedantic -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes
STD          := -std=c11

SQLITE_CFLAGS ?= $(shell pkg-config --cflags sqlite3)
SQLITE_LIBS   ?= $(shell pkg-config --libs sqlite3)
SQLITE_INCDIR ?= $(shell pkg-config --variable=includedir sqlite3)

ifeq ($(shell uname -s),Darwin)
  EXT    := dylib
  SHARED := -dynamiclib
  LINT_SYS := -isysroot $(shell xcrun --show-sdk-path)
else
  EXT    := so
  SHARED := -shared
endif

# QCBOR_DISABLE_FLOAT_HW_USE drops <fenv.h>/<math.h> (absent in wasi-libc). It only
# disables float dates and float<->int decode conversions; shortest-form float
# encoding, which deterministic CBOR needs, stays on.
VENDOR_SRC := vendor/sha-2/sha-256.c $(wildcard vendor/qcbor/src/*.c)
SRC := $(wildcard src/*.c)
HDR := $(wildcard src/*.h) $(wildcard vendor/*/*.h vendor/*/src/*.h vendor/*/inc/qcbor/*.h)
INC := -Ivendor/sha-2 -Ivendor/qcbor/inc -Ivendor/qcbor/inc/qcbor -DQCBOR_DISABLE_FLOAT_HW_USE
LIB := build/ledger.$(EXT)
TEST_LIB := build/ledger_test.$(EXT)
FMT := $(SRC) $(wildcard src/*.h) $(wildcard test/*.c)
QCBOR_SRC := $(wildcard vendor/qcbor/src/*.c)
TESTS := build/test_load build/test_sha256 build/test_cbor build/test_mmr build/test_codec build/test_sql build/test_store build/test_checkpoint

.PHONY: all test sanitize fuzz wasm wasm-test format format-check lint clean

all: $(LIB)

# Only sqlite3_ledger_init is exported (-fvisibility=hidden), so the vendored
# SHA-256 symbols cannot clash with the host application's.
$(LIB): $(SRC) $(VENDOR_SRC) $(HDR) | build
	$(CC) $(STD) $(WARN) $(CFLAGS) -fPIC -fvisibility=hidden $(SHARED) $(INC) $(SQLITE_CFLAGS) \
		-o $@ $(SRC) $(VENDOR_SRC)

# The test build adds ledger_test_append(), which appends raw entry bytes.
$(TEST_LIB): $(SRC) $(VENDOR_SRC) $(HDR) | build
	$(CC) $(STD) $(WARN) $(CFLAGS) -DLEDGER_TESTING -fPIC -fvisibility=hidden $(SHARED) $(INC) \
		$(SQLITE_CFLAGS) -o $@ $(SRC) $(VENDOR_SRC)

build/test_sql: test/test_sql.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(SQLITE_CFLAGS) -o $@ $< $(SQLITE_LIBS)

build/test_checkpoint: test/test_checkpoint.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(SQLITE_CFLAGS) -o $@ $< $(SQLITE_LIBS)

build/test_store: test/test_store.c src/mmr.c src/mmr.h vendor/sha-2/sha-256.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(INC) $(SQLITE_CFLAGS) -o $@ $(filter %.c,$^) $(SQLITE_LIBS)

build/test_codec: test/test_codec.c src/codec.c src/codec.h $(QCBOR_SRC) | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(INC) -o $@ $(filter %.c,$^)

build/test_load: test/test_load.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(SQLITE_CFLAGS) -o $@ $< $(SQLITE_LIBS)

build/test_sha256: test/test_sha256.c vendor/sha-2/sha-256.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(INC) -o $@ $^

build/test_cbor: test/test_cbor.c $(wildcard vendor/qcbor/src/*.c) | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(INC) -o $@ $^

build/test_mmr: test/test_mmr.c test/mmr_vectors.h src/mmr.c src/mmr.h vendor/sha-2/sha-256.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(INC) -o $@ $(filter %.c,$^)

test: $(LIB) $(TEST_LIB) $(TESTS)
	./build/test_sha256
	./build/test_mmr
	./build/test_cbor
	./build/test_codec
	./build/test_load build/ledger
	./build/test_sql build/ledger_test test/sql/*.sql
	./build/test_store build/ledger_test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
		./build/test_checkpoint build/ledger "$$tmp/checkpoint.sqlite"

# Tests under AddressSanitizer + UndefinedBehaviorSanitizer.
SAN := -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
sanitize:
	rm -rf build
	$(MAKE) test CFLAGS="$(SAN)"
	rm -rf build

# libFuzzer targets for code that reads untrusted input: the MMR verifiers and the
# entry codec. Each runs FUZZ_TIME seconds. Needs clang with libFuzzer (not Apple clang).
FUZZ_TIME ?= 60
build/fuzz_mmr: test/fuzz_mmr.c src/mmr.c src/mmr.h vendor/sha-2/sha-256.c | build
	$(CC) $(STD) $(WARN) $(SAN) -fsanitize=fuzzer $(INC) -o $@ $(filter %.c,$^)

build/fuzz_codec: test/fuzz_codec.c src/codec.c src/codec.h $(QCBOR_SRC) | build
	$(CC) $(STD) $(WARN) $(SAN) -fsanitize=fuzzer $(INC) -o $@ $(filter %.c,$^)

fuzz: build/fuzz_mmr build/fuzz_codec
	./build/fuzz_mmr -max_total_time=$(FUZZ_TIME)
	./build/fuzz_codec -max_total_time=$(FUZZ_TIME)

# Static wasm32 archive to link into a WebAssembly SQLite build (built with
# SQLITE_CORE; register via sqlite3_auto_extension). Copies only the two SQLite
# headers so host system headers never shadow the wasi-libc ones.
wasm: build/ledger-wasm32.a

build/ledger-wasm32.a: $(SRC) $(VENDOR_SRC) $(HDR) | build
	rm -rf build/wasm && mkdir -p build/wasm/include
	cp $(SQLITE_INCDIR)/sqlite3.h $(SQLITE_INCDIR)/sqlite3ext.h build/wasm/include/
	for f in $(SRC) $(VENDOR_SRC); do \
		$(WASI_SDK)/bin/clang --target=wasm32-wasip1 $(STD) $(WARN) -O2 -DSQLITE_CORE \
			$(INC) -Ibuild/wasm/include -c $$f -o build/wasm/$$(basename $$f .c).o || exit 1; \
	done
	$(WASI_SDK)/bin/llvm-ar rcs $@ build/wasm/*.o

# The SQLite-free tests, built for wasm32 and run under wasmtime: same results on a
# 32-bit target.
WASMTIME ?= wasmtime
WASM_TESTS := build/wasm/test_sha256.wasm build/wasm/test_cbor.wasm build/wasm/test_mmr.wasm \
              build/wasm/test_codec.wasm

build/wasm/test_sha256.wasm: test/test_sha256.c vendor/sha-2/sha-256.c
build/wasm/test_cbor.wasm: test/test_cbor.c $(wildcard vendor/qcbor/src/*.c)
build/wasm/test_codec.wasm: test/test_codec.c src/codec.c src/codec.h $(QCBOR_SRC)
build/wasm/test_mmr.wasm: test/test_mmr.c src/mmr.c vendor/sha-2/sha-256.c test/mmr_vectors.h src/mmr.h
$(WASM_TESTS):
	mkdir -p build/wasm
	$(WASI_SDK)/bin/clang --target=wasm32-wasip1 $(STD) $(WARN) -O2 $(INC) -Wl,-z,stack-size=1048576 \
		-o $@ $(filter %.c,$^)

wasm-test: $(WASM_TESTS)
	for t in $(WASM_TESTS); do $(WASMTIME) $$t || exit 1; done

format:
	$(CLANG_FORMAT) -i $(FMT)

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(FMT)

lint:
	$(CLANG_TIDY) $(SRC) -- $(STD) $(LINT_SYS) $(subst -I,-isystem ,$(INC) $(SQLITE_CFLAGS))

build:
	mkdir -p build

clean:
	rm -rf build
