#!/bin/sh
# fetch-devdeps.sh - 在开发机上准备 json-c 开发头与静态库(免 root)
#
# [Intent / 意图] The dev machine has libjson-c5 (runtime) but not the -dev
# package, and sudo is blocked by no-new-privileges. `apt-get download` +
# `dpkg-deb -x` needs no privileges and yields headers plus a static lib, so
# every libc-only module can be built and unit-tested locally.
# 开发机有 libjson-c5 运行时但没有 -dev 包,且 sudo 被 no-new-privileges 阻断。
# `apt-get download` + `dpkg-deb -x` 无需任何特权,就能拿到头文件与静态库,
# 从而在本机编译并单元测试所有不依赖 OpenWrt 库的模块。
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DEPS="$ROOT/.devdeps"
STAMP="$DEPS/jsonc.mk"

if [ -f "$STAMP" ]; then
	echo "==> devdeps already prepared: $STAMP"
	exit 0
fi

mkdir -p "$DEPS/tmp"
cd "$DEPS/tmp"

echo "==> downloading libjson-c-dev"
apt-get download libjson-c-dev >/dev/null 2>&1 || {
	echo "ERROR: apt-get download libjson-c-dev failed" >&2
	exit 1
}

DEB=$(ls libjson-c-dev_*.deb 2>/dev/null | head -1)
if [ -z "$DEB" ]; then
	echo "ERROR: libjson-c-dev .deb not found" >&2
	exit 1
fi

echo "==> unpacking $DEB"
dpkg-deb -x "$DEB" "$DEPS/root" >/dev/null

INCDIR="$DEPS/root/usr/include"
LIBDIR=$(find "$DEPS/root/usr/lib" -maxdepth 1 -type d -name '*-linux-gnu' 2>/dev/null | head -1)
[ -n "$LIBDIR" ] || LIBDIR="$DEPS/root/usr/lib"

if [ ! -f "$INCDIR/json-c/json.h" ]; then
	echo "ERROR: json-c headers not found under $INCDIR" >&2
	exit 1
fi

cat > "$STAMP" <<EOF
# 由 scripts/fetch-devdeps.sh 自动生成,勿手工编辑
JSONC_CFLAGS := -I$INCDIR
JSONC_LIBS   := -L$LIBDIR -ljson-c
EOF

echo "==> wrote $STAMP"
echo "    JSONC_CFLAGS = -I$INCDIR"
echo "    JSONC_LIBS   = -L$LIBDIR -ljson-c"
