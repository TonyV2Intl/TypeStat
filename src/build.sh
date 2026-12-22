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

echo "[0/7] app.res（应用图标）"
if [ ! -f "$OBJ/app.res" ] || [ app.rc -nt "$OBJ/app.res" ] || [ app.ico -nt "$OBJ/app.res" ]; then
  $ZIG rc app.rc "$OBJ/app.res"
fi

echo "[1/7] sqlite3.o + miniz.o"
if [ ! -f "$OBJ/sqlite3.o" ] || [ sqlite3.c -nt "$OBJ/sqlite3.o" ]; then
  $ZIG cc "${CFLAGS[@]}" -c sqlite3.c -o "$OBJ/sqlite3.o"
fi
if [ ! -f "$OBJ/miniz.o" ] || [ third_party/miniz/miniz.c -nt "$OBJ/miniz.o" ]; then
  $ZIG cc -target x86_64-windows-gnu -O2 -w -c third_party/miniz/miniz.c -o "$OBJ/miniz.o"
fi

echo "[2/7] TypeStatCore.dll"
$ZIG c++ "${CXXFLAGS[@]}" -shared -o "$OUT/TypeStatCore.dll" TypeStatCore.cpp \
  -lole32 -loleaut32 -luuid -luser32 -ladvapi32 -lkernel32

echo "[3/7] TypeStatLoader.exe"
$ZIG c++ "${CXXFLAGS[@]}" -Wl,--subsystem,windows -o "$OUT/TypeStatLoader.exe" TypeStatLoader.cpp "$OBJ/app.res" \
  -lole32 -lshell32 -luser32 -ladvapi32 -lwinhttp -lkernel32

echo "[4/7] TypeStatServer.exe"
$ZIG c++ "${CXXFLAGS[@]}" -Wl,--subsystem,windows -o "$OUT/TypeStatServer.exe" TypeStatServer.cpp "$OBJ/sqlite3.o" "$OBJ/app.res" \
  -lws2_32 -lbcrypt -ladvapi32 -lkernel32 -luser32

echo "[5/7] TypeStatUpdater.exe"
$ZIG c++ "${CXXFLAGS[@]}" -Wl,--subsystem,windows -o "$OUT/TypeStatUpdater.exe" TypeStatUpdater.cpp "$OBJ/miniz.o" "$OBJ/app.res" \
  -lshell32 -luser32 -ladvapi32 -lkernel32

echo "[6/7] TypeStatUI.exe（v0.6：D2D/DWrite 底座 + GDI+ 回退）"
$ZIG c++ "${CXXFLAGS[@]}" -Wl,--subsystem,windows -o "$OUT/TypeStatUI.exe" \
  TypeStatUI.cpp ui/ThemeToken.cpp ui/D2DBase.cpp ui/Widgets.cpp ui/ShellView.cpp ui/LivePipe.cpp \
  "$OBJ/app.res" \
  -lgdiplus -lgdi32 -lwinhttp -lws2_32 -ladvapi32 -luser32 -lkernel32 -lole32 \
  -ld2d1 -ldwrite -luuid

ls -l "$OUT"
