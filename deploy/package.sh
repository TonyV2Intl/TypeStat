#!/usr/bin/env bash
# package.sh —— 构建并打出可部署的 zip
#
# 用法：deploy/package.sh [--skip-build]
# 产物：dist/TypeStat-<ver>-win64.zip
set -euo pipefail
cd "$(dirname "$0")/.."

VER=$(grep -oP 'TS_SERVER_VER\s+"\K[0-9]+\.[0-9]+\.[0-9]+' src/TypeStatServer.cpp)
[ -n "$VER" ] || { echo "读不到版本号" >&2; exit 1; }

if [ "${1:-}" != "--skip-build" ]; then
  ./src/build.sh
fi

NAME="TypeStat-$VER-win64"
STAGE="build/pkg/$NAME"
rm -rf "$STAGE"
mkdir -p "$STAGE/payload"

cp dist/TypeStatLoader.exe dist/TypeStatServer.exe dist/TypeStatUI.exe dist/TypeStatCore.dll "$STAGE/payload/"
cp deploy/payload/config.ini "$STAGE/payload/"
cp deploy/install.ps1 deploy/uninstall.ps1 deploy/verify.ps1 deploy/README.txt "$STAGE/"

# 统一换行：脚本与文本用 CRLF，避免老记事本显示成一整行
python3 - "$STAGE" <<'PY'
import sys, os
root = sys.argv[1]
for name in ("README.txt", "payload/config.ini"):
    p = os.path.join(root, name)
    with open(p, "rb") as f:
        data = f.read()
    data = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
    with open(p, "wb") as f:
        f.write(data)
PY

rm -f "dist/$NAME.zip"
(cd build/pkg && zip -qr "../../dist/$NAME.zip" "$NAME")
ls -lh "dist/$NAME.zip"
echo "包内容："
unzip -l "dist/$NAME.zip"
