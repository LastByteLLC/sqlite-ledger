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
else
  EXT    := so
  SHARED := -shared
endif

VENDOR_SRC := vendor/sha-2/sha-256.c
SRC := $(wildcard src/*.c)
HDR := $(wildcard src/*.h) vendor/sha-2/sha-256.h
INC := -Ivendor/sha-2
LIB := build/ledger.$(EXT)
FMT := $(SRC) $(wildcard src/*.h) $(wildcard test/*.c)
TESTS := build/test_load build/test_sha256

.PHONY: all test wasm format format-check lint clean

all: $(LIB)

# Only sqlite3_ledger_init is exported (-fvisibility=hidden), so the vendored
# SHA-256 symbols cannot clash with the host application's.
$(LIB): $(SRC) $(VENDOR_SRC) $(HDR) | build
	$(CC) $(STD) $(WARN) $(CFLAGS) -fPIC -fvisibility=hidden $(SHARED) $(INC) $(SQLITE_CFLAGS) \
		-o $@ $(SRC) $(VENDOR_SRC)

build/test_load: test/test_load.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(SQLITE_CFLAGS) -o $@ $< $(SQLITE_LIBS)

build/test_sha256: test/test_sha256.c $(VENDOR_SRC) | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(INC) -o $@ $< $(VENDOR_SRC)

test: $(LIB) $(TESTS)
	./build/test_sha256
	./build/test_load build/ledger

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

format:
	$(CLANG_FORMAT) -i $(FMT)

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(FMT)

lint:
	$(CLANG_TIDY) $(SRC) -- $(STD) $(INC) $(subst -I,-isystem ,$(SQLITE_CFLAGS))

build:
	mkdir -p build

clean:
	rm -rf build
