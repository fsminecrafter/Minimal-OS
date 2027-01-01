#!/bin/bash
# tools/mkdisk/mkdisk.py makes a drive of a folder, and the kernel's MinimaFS reads it.
#   tests/host/mkdisk_tests.sh PATH-OF-minimafs_tests
set -euo pipefail
tests=$(realpath "$1"); make=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)/tools/mkdisk/mkdisk.py
work=$(mktemp -d "${TMPDIR:-/tmp}/mkdisk.XXXXXX")
trap 'rm -r "$work"' EXIT
mkdir -p "$work/in/media/maps/Some Town, KY" "$work/in/empty" "$work/in/deep/er/and/deeper"
python3 -I - "$work/in" <<'END'
import os, random, sys
random.seed(1)
top = sys.argv[1]
for n, size in enumerate([0, 1, 3500, 3800, 3900, 4090, 4096, 8192, 70000, 3000000]):
    open(top + '/file%d.bin' % n, 'wb').write(random.randbytes(size))
for n in range(3000):
    open(top + '/media/maps/Some Town, KY/chunkdata_%d_%d.bin' % (n // 60, n % 60), 'wb').write(b'%d' % n)
open(top + '/deep/er/and/deeper/' + 'n' * 63, 'w').write('the longest name')
open(top + '/Umlaut \u00e4,DIR,x.txt', 'w').write('commas')
os.symlink('file3.bin', top + '/link.so')
END
python3 "$make" "$work/in" "$work/a.img" --free 2M
"$tests" "$work/a.img" "$work/in"
mkdir "$work/whole"; cp -r "$work/in/deep" "$work/whole/a"; cp -r "$work/in/empty" "$work/whole/b"
python3 "$make" --put a="$work/in/deep" --put b="$work/in/empty" "$work/b.img" --free 100K
"$tests" "$work/b.img" "$work/whole"
touch "$work/in/$(printf 'n%.0s' {1..64})"; ln -s .. "$work/in/deep/up"
if python3 "$make" "$work/in" "$work/c.img" 2> "$work/said"; then echo "mkdisk took what a drive cannot hold"; exit 1; fi
[ "$(grep -c "up to 63 bytes\|a folder above it" "$work/said")" = 2 ] && [ ! -e "$work/c.img" ]
echo "mkdisk_tests: all passed"
