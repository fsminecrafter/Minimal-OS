#!/bin/bash
# Gets Java for Minimal-OS:
#   tools/java/build.sh [folder]      default: ~/.cache/minimal-os/java
#
# It prints the folder whose contents belong at the root of a Minimal-OS drive:
#   java/    OpenJDK 25 for Linux, from Eclipse Temurin: java, javac, jar, jshell
#   linux/   what every Linux program needs next to it (docs/linux-programs.md):
#            the C library, the C++ library and zlib, from Debian 13
#
# Nothing is compiled. The first run downloads about 146 MB and checks it
# against the sums below; after that it is there.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cache=${1:-$HOME/.cache/minimal-os/java}

say() { printf '[java] %s\n' "$*" >&2; }
fail() { say "$*"; exit 1; }

# One result for each version of this file.
id=$(sha256sum < "$here/build.sh" | cut -c1-12)
out=$cache/$id
if [ -d "$out" ]; then echo "$out"; exit 0; fi

for tool in curl tar gzip xz ar sha256sum; do
    command -v "$tool" >/dev/null || fail "please install '$tool' first (Debian, Ubuntu: apt install curl tar xz-utils binutils)"
done

mkdir -p "$cache/sources"
free=$(df -Pk "$cache" | awk 'NR == 2 { print int($4 / 1048576) }')
[ "$free" -ge 1 ] || fail "1 GB of free space is needed in $cache"

# get FILE SUM URL...: the first place that has it
get() {
    local file=$cache/sources/$1 sum=$2 url
    shift 2
    if [ ! -f "$file" ]; then
        say "downloading $(basename "$file")"
        for url; do
            if curl -fsSL --retry 3 -o "$file.part" "$url"; then mv "$file.part" "$file"; break; fi
        done
        [ -f "$file" ] || fail "could not download $(basename "$file")"
    fi
    echo "$sum  $file" | sha256sum --check --quiet - >&2 || fail "$file is not what it should be. Delete it and try again."
}

jdk=jdk-25.0.5.1+2.tar.gz
get $jdk 760f91b22c3efc9bd1b64ff950598231be82928cc807e30691a0e7a2995a62c0 \
    "https://github.com/adoptium/temurin25-binaries/releases/download/jdk-25.0.5.1%2B2/OpenJDK25U-jdk_x64_linux_hotspot_25.0.5.1_2.tar.gz" \
    "https://api.adoptium.net/v3/binary/version/jdk-25.0.5.1%2B2/linux/x64/jdk/hotspot/normal/eclipse"

# Debian takes a package off its mirrors when there is a newer one;
# snapshot.debian.org keeps them all.
deb() {
    get "${1##*/}" "$2" "https://deb.debian.org/debian/pool/$1" \
        "https://snapshot.debian.org/archive/debian/20261201T000000Z/pool/$1"
}
glibc=libc6_2.41-12+deb13u5_amd64.deb
libgcc=libgcc-s1_14.2.0-19_amd64.deb
libstdcxx=libstdc++6_14.2.0-19_amd64.deb
zlib=zlib1g_1.3.dfsg+really1.3.1-1+deb13u1_amd64.deb
deb main/g/glibc/$glibc       b59b0625cd1a791375d40dab23a4d5d3d0641e3d0a773501becdc3725b7f99cf
deb main/g/gcc-14/$libgcc     3c71917b490d1a17aed43196a2787a256ecf060526cdb20216a74bedc061b150
deb main/g/gcc-14/$libstdcxx  ab1fa05837aa7a92aae748fd07a18a35f7d18bb4a71c4724fe2bbf0e32089de0
deb main/z/zlib/$zlib         8c27c342230503b73dfde629642c3b352e87b554e06d60cf58772f236a305ceb

say "unpacking"
part=$(mktemp -d "$cache/$id.XXXXXX")       # gets its real name when it is complete
linux=$part/linux
lib=$linux/lib/x86_64-linux-gnu
mkdir -p "$part/java" "$lib" "$linux/lib64" "$linux/etc" "$linux/tmp" "$linux/licenses"

# A Minimal-OS drive has no links, so a library is there once, under the name
# that programs ask for.
# take PACKAGE FILE-IN-IT TO
take() { ar p "$cache/sources/$1" data.tar.xz | tar -xJO "./usr/$2" > "$3"; }
for name in libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libresolv.so.2 libutil.so.1 \
            libnss_files.so.2 libnss_dns.so.2; do
    take $glibc "lib/x86_64-linux-gnu/$name" "$lib/$name"
done
take $glibc     lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 "$linux/lib64/ld-linux-x86-64.so.2"
take $libgcc    lib/x86_64-linux-gnu/libgcc_s.so.1        "$lib/libgcc_s.so.1"
take $libstdcxx lib/x86_64-linux-gnu/libstdc++.so.6.0.33  "$lib/libstdc++.so.6"
take $zlib      lib/x86_64-linux-gnu/libz.so.1.3.1        "$lib/libz.so.1"
take $glibc     share/doc/libc6/copyright                 "$linux/licenses/glibc.txt"
take $libgcc    share/doc/gcc-14-base/copyright           "$linux/licenses/gcc.txt" 2>/dev/null ||
    take $libstdcxx share/doc/libstdc++6/copyright        "$linux/licenses/gcc.txt" 2>/dev/null ||
    echo "libgcc_s and libstdc++: GPL 3 with the GCC Runtime Library Exception, https://gcc.gnu.org" > "$linux/licenses/gcc.txt"
take $zlib      share/doc/zlib1g/copyright                "$linux/licenses/zlib.txt"

printf 'root:x:0:0:root:/:/bin/sh\n' > "$linux/etc/passwd"
printf 'root:x:0:\n' > "$linux/etc/group"
printf 'passwd: files\ngroup: files\nhosts: files dns\n' > "$linux/etc/nsswitch.conf"
printf '127.0.0.1 localhost\n' > "$linux/etc/hosts"
printf 'Linux programs keep their temporary files here. To them this folder is /tmp.\n' > "$linux/tmp/readme.txt"

# Java without its own source code (51 MB), the manual pages, and the start-up
# archives for memory settings that are not the usual ones.
tar -xzf "$cache/sources/$jdk" -C "$part/java" --strip-components=1 \
    --exclude='*/man' --exclude='*/lib/src.zip' --exclude='classes_coh.jsa' \
    --exclude='classes_nocoops.jsa' --exclude='classes_nocoops_coh.jsa'

chmod 755 "$part"
mv "$part" "$out"
say "ready: $(du -sm "$out" | cut -f1) MB for the drive"
echo "$out"
