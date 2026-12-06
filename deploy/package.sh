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

# 发布包不允许带测试签名：带 Authenticode 目录的二进制一律拒绝打包
python3 - <<'PY'
import struct, sys, os

FILES = ["dist/TypeStatLoader.exe", "dist/TypeStatServer.exe",
         "dist/TypeStatUI.exe", "dist/TypeStatCore.dll", "dist/TypeStatUpdater.exe"]
bad = []
for p in FILES:
    if not os.path.exists(p):
        sys.exit("缺少 %s" % p)
    d = open(p, "rb").read()
    pe = struct.unpack_from("<I", d, 0x3C)[0]
    magic = struct.unpack_from("<H", d, pe + 24)[0]
    dd = pe + 24 + (96 if magic == 0x10B else 112)
    size = struct.unpack_from("<I", d, dd + 4 * 8 + 4)[0]   # IMAGE_DIRECTORY_ENTRY_SECURITY
    if size:
        bad.append((p, size))

if bad:
    print("拒绝打包：以下二进制带数字签名，多半是测试证书签过的：", file=sys.stderr)
    for p, s in bad:
        print("  %s (证书表 %d 字节)" % (p, s), file=sys.stderr)
    print("发布包不能使用测试证书签名。先执行 ./src/build.sh 重新构建，产物默认未签名。",
          file=sys.stderr)
    sys.exit(1)

print("签名检查：5 个二进制均未签名，允许打包")
PY

NAME="TypeStat-$VER-win64"
STAGE="build/pkg/$NAME"
rm -rf "$STAGE"
mkdir -p "$STAGE/payload"

cp dist/TypeStatLoader.exe dist/TypeStatServer.exe dist/TypeStatUI.exe dist/TypeStatCore.dll dist/TypeStatUpdater.exe "$STAGE/payload/"
cp deploy/payload/config.ini "$STAGE/payload/"
cp deploy/install.ps1 deploy/uninstall.ps1 deploy/verify.ps1 deploy/README.txt "$STAGE/"
cp LICENSE "$STAGE/"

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
