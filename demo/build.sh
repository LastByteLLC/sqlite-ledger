#!/bin/sh
# Builds demo/vendor/sql-wasm.{js,wasm}: sql.js with the ledger extension compiled
# into SQLite. Needs emcc (Emscripten), git, curl, unzip, node and openssl.
# Run from anywhere: sh demo/build.sh
set -eu
cd "$(dirname "$0")/.."

SQLJS_REF=v1.17.0
# The SQLite sql.js v1.17.0 pins, with its SHA3-256.
AMALG=sqlite-amalgamation-3540100
AMALG_URL=https://sqlite.org/2026/$AMALG.zip
AMALG_SHA3=92281c86e2957f9b9305890f9ac04204caa7b677cc868dc326d942689df28e30
EXTFN_URL='https://www.sqlite.org/contrib/download/extension-functions.c?get=25'
EXTFN_SHA1=c68fa706d6d9ff98608044c00212473f9c14892f

B=build/demo
S=$B/sql.js
mkdir -p "$B"
[ -d "$S" ] || git clone -q --depth 1 --branch "$SQLJS_REF" https://github.com/sql-js/sql.js.git "$S"
if [ ! -f "$B/$AMALG/sqlite3.c" ]; then
    curl -LsSf --retry 3 "$AMALG_URL" -o "$B/$AMALG.zip"
    openssl dgst -sha3-256 "$B/$AMALG.zip" | grep -q "$AMALG_SHA3" || { echo "bad checksum: $AMALG.zip" >&2; exit 1; }
    unzip -qo "$B/$AMALG.zip" -d "$B"
fi
if [ ! -f "$B/$AMALG/extension-functions.c" ]; then  # sql.js's legacy-functions.c includes it
    curl -LsSf --retry 3 "$EXTFN_URL" -o "$B/extension-functions.c"
    openssl dgst -sha1 "$B/extension-functions.c" | grep -q "$EXTFN_SHA1" || { echo "bad checksum: extension-functions.c" >&2; exit 1; }
    mv "$B/extension-functions.c" "$B/$AMALG/"
fi

# sql.js's own SQLite flags, plus the hook that registers the ledger in every connection.
FLAGS="-Oz -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DISABLE_LFS -DSQLITE_ENABLE_FTS3 \
 -DSQLITE_ENABLE_FTS3_PARENTHESIS -DSQLITE_ENABLE_MATH_FUNCTIONS -DSQLITE_THREADSAFE=0 \
 -DSQLITE_ENABLE_NORMALIZE -DSQLITE_EXTRA_INIT=ledger_demo_init"
INC="-I$B/$AMALG -Ivendor/sha-2 -Ivendor/qcbor/inc -Ivendor/qcbor/inc/qcbor -DQCBOR_DISABLE_FLOAT_HW_USE"

O=$S/out
rm -rf "$O" "$S/dist" && mkdir -p "$O/ledger" "$S/dist"
emcc $FLAGS -c "$B/$AMALG/sqlite3.c" -o "$O/sqlite3.o"
emcc $FLAGS -I"$B/$AMALG" -c "$S/src/legacy-functions.c" -o "$O/extension-functions.o"
emcc -E -dM -x c "$B/$AMALG/sqlite3.h" | node "$S/scripts/constants.cjs" "$B/$AMALG/sqlite3.h" > "$O/constants.js"
for f in src/*.c vendor/sha-2/sha-256.c vendor/qcbor/src/*.c demo/ledger_demo.c; do
    emcc -std=c11 -Oz -DSQLITE_CORE $INC -c "$f" -o "$O/ledger/$(basename "$f" .c).o"
done

# Link with sql.js's Makefile; -o keeps it from rebuilding what was made above.
make -s -C "$S" -o out/sqlite3.o -o out/extension-functions.o -o out/constants.js \
    BITCODE_FILES="out/sqlite3.o out/extension-functions.o $(cd "$S" && echo out/ledger/*.o)" \
    dist/sql-wasm.js
cp "$S/dist/sql-wasm.js" "$S/dist/sql-wasm.wasm" demo/vendor/
echo "built demo/vendor/sql-wasm.js and sql-wasm.wasm"
