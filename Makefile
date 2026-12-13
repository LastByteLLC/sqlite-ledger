# sqlite-ledger build. Requires a C11 compiler (clang >= 14 or gcc >= 11),
# SQLite >= 3.38 headers, and pkg-config.

CC           ?= cc
CLANG_FORMAT ?= clang-format
CLANG_TIDY   ?= clang-tidy
CFLAGS ?= -O2 -g
WARN   := -Wall -Wextra -Wpedantic -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes
STD    := -std=c11

SQLITE_CFLAGS ?= $(shell pkg-config --cflags sqlite3)
SQLITE_LIBS   ?= $(shell pkg-config --libs sqlite3)

ifeq ($(shell uname -s),Darwin)
  EXT    := dylib
  SHARED := -dynamiclib
else
  EXT    := so
  SHARED := -shared
endif

SRC := $(wildcard src/*.c)
HDR := $(wildcard src/*.h)
LIB := build/ledger.$(EXT)
FMT := $(SRC) $(HDR) $(wildcard test/*.c)

.PHONY: all test format format-check lint clean

all: $(LIB)

$(LIB): $(SRC) $(HDR) | build
	$(CC) $(STD) $(WARN) $(CFLAGS) -fPIC $(SHARED) $(SQLITE_CFLAGS) -o $@ $(SRC)

build/test_load: test/test_load.c | build
	$(CC) $(STD) $(WARN) $(CFLAGS) $(SQLITE_CFLAGS) -o $@ $< $(SQLITE_LIBS)

test: $(LIB) build/test_load
	./build/test_load build/ledger

format:
	$(CLANG_FORMAT) -i $(FMT)

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(FMT)

lint:
	$(CLANG_TIDY) $(SRC) -- $(STD) $(subst -I,-isystem ,$(SQLITE_CFLAGS))

build:
	mkdir -p build

clean:
	rm -rf build
