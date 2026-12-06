#!/usr/bin/env bash
# 交叉编译 TypeStat（x86_64 Windows），产物在 /workspace/dist
set -euo pipefail
cd "$(dirname "$0")"

ZIG=${ZIG:-python3 -m ziglang}
OUT=../dist
OBJ=../.build
mkdir -p "$OUT" "$OBJ"

CXXFLAGS=(-target x86_64-windows-gnu -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type)
CFLAGS=(-target x86_64-windows-gnu -O2 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION \
        -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_DEPRECATED -DSQLITE_DQS=0 \
        -DSQLITE_MAX_VARIABLE_NUMBER=32)

echo "[1/5] sqlite3.o"
if [ ! -f "$OBJ/sqlite3.o" ] || [ sqlite3.c -nt "$OBJ/sqlite3.o" ]; then
  $ZIG cc "${CFLAGS[@]}" -c sqlite3.c -o "$OBJ/sqlite3.o"
fi

echo "[2/5] TypeStatCore.dll"
$ZIG c++ "${CXXFLAGS[@]}" -shared -o "$OUT/TypeStatCore.dll" TypeStatCore.cpp \
  -lole32 -loleaut32 -luuid -luser32 -ladvapi32 -lkernel32

echo "[3/5] TypeStatLoader.exe"
$ZIG c++ "${CXXFLAGS[@]}" -Wl,--subsystem,windows -o "$OUT/TypeStatLoader.exe" TypeStatLoader.cpp \
  -lole32 -lshell32 -luser32 -ladvapi32 -lkernel32

echo "[4/5] TypeStatServer.exe"
$ZIG c++ "${CXXFLAGS[@]}" -Wl,--subsystem,windows -o "$OUT/TypeStatServer.exe" TypeStatServer.cpp "$OBJ/sqlite3.o" \
  -lws2_32 -lbcrypt -ladvapi32 -lkernel32 -luser32

echo "[5/5] TypeStatUI.exe"
$ZIG c++ "${CXXFLAGS[@]}" -Wl,--subsystem,windows -o "$OUT/TypeStatUI.exe" TypeStatUI.cpp \
  -lgdiplus -lgdi32 -lwinhttp -lws2_32 -ladvapi32 -luser32 -lkernel32 -lole32

ls -l "$OUT"
