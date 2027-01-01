#!/bin/bash
# Compiles the Linux libraries that are ours and puts them in a folder:
#   linuxlibs/build.sh FOLDER        libGL.so.1 (OpenGL), libglfw.so.3 (windows), libasound.so.2 (sound)
# They go to 0:/linux/lib/x86_64-linux-gnu; `make JAVA=1` does it. Any gcc for
# x86-64 Linux does: of the C library they use only functions that have been there for long.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out=${1:?folder}
cc=${LINUX_CC:-gcc}
work=$(mktemp -d "${TMPDIR:-/tmp}/linuxlibs.XXXXXX")
trap 'rm -r "$work"' EXIT
flags="-O2 -fPIC -fvisibility=hidden -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -Wall -Wextra"
inc="-I$here/../src/intf"
for f in "$here"/gl/*.c; do printf '%s\0' "$cc $flags $inc/x86_64 -c $f -o $work/$(basename "$f" .c).o"; done | xargs -0 -P "$(nproc)" -I{} bash -c '{}'
mkdir -p "$out"
$cc -shared -Wl,-soname,libGL.so.1 -Wl,-Bsymbolic -Wl,-z,defs -s "$work"/*.o -lm -o "$out/libGL.so.1"
$cc $flags $inc/x86_64 -c "$here/glfw/glfw.c" -o "$work/glfw.obj"
$cc -shared -Wl,-soname,libglfw.so.3 -Wl,-z,defs -s "$work/glfw.obj" "$out/libGL.so.1" -o "$out/libglfw.so.3"
$cc $flags $inc/x86_64 -c "$here/alsa/asound.c" -o "$work/asound.obj"
$cc -shared -Wl,-soname,libasound.so.2 -Wl,-z,defs -s "$work/asound.obj" -lpthread -o "$out/libasound.so.2"
