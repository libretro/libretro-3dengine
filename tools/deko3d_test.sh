#!/bin/sh
# Runs deko3d_test.c on Linux, in frontends with and without the deko3d
# library, which here is functions of its names that do nothing.
#
#    DEKO3D=<deko3d's sources> tools/deko3d_test.sh
#
# for its header: https://github.com/devkitPro/deko3d.
set -e

: "${DEKO3D:?set DEKO3D to the sources of deko3d}"
CC=${CC:-cc}
root=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cp -r "$root/." "$tmp/core"
make -s -C "$tmp/core" clean
make -s -C "$tmp/core" HAVE_DEKO3D=1 CC="$CC -I$DEKO3D/include" \
   SHARED="-shared -Wl,--version-script=link.T"
nm -D --undefined-only "$tmp/core/3dengine_libretro.so" |
   sed -n 's/.* w \(dk[A-Za-z]*\)$/void \1(void) { }/p' > "$tmp/library.c"
test -s "$tmp/library.c"

flags="-Wall -I$root/libretro-common/include"
$CC $flags -o "$tmp/without" "$root/tools/deko3d_test.c" -ldl
$CC $flags -rdynamic -o "$tmp/with" "$root/tools/deko3d_test.c" \
   "$tmp/library.c" -ldl
for file in example-model/box.obj blockDiamond.png; do
   "$tmp/without" "$tmp/core/3dengine_libretro.so" "$root/assets/$file" 0
   "$tmp/with"    "$tmp/core/3dengine_libretro.so" "$root/assets/$file" 1
done
