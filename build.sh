#!/bin/sh
# Builds build/playhours.elf. Needs ps5-payload-dev/sdk and npm (for the SQLite source).
#   PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk ./build.sh
set -e
cd "$(dirname "$0")"
SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
SQLITE=build/package/deps/sqlite3
mkdir -p build
if [ ! -f build/libsqlite3.a ]; then
    (cd build && npm pack better-sqlite3@13.2.0 >/dev/null && tar -xzf better-sqlite3-13.2.0.tgz)
    "$SDK/bin/prospero-clang" -O2 -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION \
        -c $SQLITE/sqlite3.c -o build/sqlite3.o
    "$SDK/bin/prospero-ar" rcs build/libsqlite3.a build/sqlite3.o
fi
"$SDK/bin/prospero-clang" -Wall -O2 -I$SQLITE -Lbuild -o build/playhours.elf src/main.c src/assets.S \
    -lsqlite3 -lSceSystemService -lSceUserService -lSceNotification -lSceAppInstUtil -lkernel_sys
"$SDK/bin/prospero-strip" build/playhours.elf
echo "Built build/playhours.elf"
