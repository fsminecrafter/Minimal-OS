#!/bin/bash
# The kernel's TLS client (src/impl/net/tls13.c) against good and bad
# servers, with sanitizers. Part of `make test-host`.
# Needs OpenSSL, python3 and its cryptography package; skipped without them.
set -euo pipefail
cd "$(dirname "$0")/../.."
command -v openssl >/dev/null && python3 -c 'import cryptography' 2>/dev/null || {
    echo "tls13_tests: SKIPPED (needs openssl and python3-cryptography)"; exit 0; }
lib=$PWD/Minimal-OS-SDK/libraries/minimaSSL
out=$PWD/build/tests/host/tls13; rm -rf "$out"; mkdir -p "$out"
CC=${HOST_CC:-gcc}; san="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
pids=()
trap 'kill "${pids[@]}" 2>/dev/null || true' EXIT

CFLAGS="$san" bash "$lib/tests/x509.sh" "$out/pki"
(cd "$out" && for f in "$lib"/src/{aead,cleanse,tls13_kdf,x509}.c "$lib"/src/bearssl/*.c; do
    echo "$f"; done | xargs -P4 -n8 $CC $san -c -I "$lib/include" -I "$lib/src")
$CC $san -fno-builtin -I src/intf -I "$lib/include" -I "$lib/src" \
    -DTLS13_TEST_ROOTS_FILE="\"$out/pki/test_roots.c\"" -c src/impl/net/tls13.c -o "$out/tls13.o"
$CC $san -fno-builtin -I src/intf -I "$lib/include" -c src/impl/kernel/kcrypto.c -o "$out/kcrypto.o"
$CC $san -Wall -Wextra tests/host/tls13_shim.c "$out"/*.o -o "$out/client"

export NOW=1800000000       # 2027-01-15, inside the test certificates' dates
fails=0; count=0
t() { # expected text, then the client's arguments
    local want=$1 got; shift
    got=$("$out/client" "$@" 2>&1) || true
    count=$((count + 1))
    [ "$got" = "$want" ] || { echo "FAIL: ${name:-} $*"; echo "  wanted '$want', got '$got'"; fails=$((fails + 1)); }
}

# --- OpenSSL as the server
port=$((20000 + RANDOM % 20000))
serve() { # certificate, chain, extra options...
    port=$((port + 1)); local c=$1 ch=$2; shift 2
    (cd "$out/pki"; exec openssl s_server -quiet -accept $port -tls1_3 -cert $c.pem -key $c.key \
        ${ch:+-cert_chain $ch.pem} -www "$@" >/dev/null 2>&1) & pids+=($!)
    for _ in $(seq 100); do (: </dev/tcp/127.0.0.1/$port) 2>/dev/null && return; sleep 0.05; done
    echo "openssl did not start"; exit 1
}
name=openssl
serve good mid;  t connected $port good.test; t connected $port x.wild.test
t "certificate is for another host" $port other.test
t connected $port other.test insecure
NOW=1500000000 t "clock not set, cannot check certificate" $port good.test
NOW=2500000000 t "certificate expired or not yet valid" $port good.test
serve ec emid;   t connected $port ec.test
serve ec3 emid;  t connected $port ec3.test
serve good "";   t "certificate not trusted" $port good.test
serve self "";   t "certificate not trusted" $port good.test; t connected $port good.test insecure
serve fake evil; t "certificate not trusted" $port good.test
serve old mid;   t "certificate expired or not yet valid" $port good.test
serve later mid; t "certificate expired or not yet valid" $port good.test
serve good mid -Verify 1 -verify_return_error; t "connected, no data" $port good.test
serve good mid -groups P-256; t "server alert: handshake failure" $port good.test
serve good mid -ciphersuites TLS_CHACHA20_POLY1305_SHA256
t "server alert: handshake failure" $port good.test
t "TCP connection failed" 1 good.test
t "bad host name" $port ""

# --- A server that misbehaves
python3 tests/host/tls13_server.py "$out/pki" > "$out/ports" 2> "$out/server.txt" & pids+=($!)
for _ in $(seq 100); do grep -q ready "$out/ports" && break; sleep 0.05; done
m() { name=$2; t "$1" "$(awk -v m="$2" '$1==m{print $2}' "$out/ports")" good.test ${3:-}; }
all=$(python3 -c '
s = 0
for i in range(40000): s = (s * 31 + (i * 7 & 255)) & 0xffffffff
print("connected, 40000 bytes, sum %d" % s)')
export SUM=1
for mode in good split bytes padded joined ccs certreq keyupdate tickets; do m "$all" $mode; done
ORDER="handshake message out of order"; NO13="server does not speak TLS 1.3"
m "$ORDER" no-verify;  m "$ORDER" no-verify insecure
m "$ORDER" no-cert;    m "$ORDER" only-finished;  m "$ORDER" only-finished insecure
m "$ORDER" reorder
m "bad signature" bad-signature;  m "bad signature" client-signature
m "bad signature" stale-signature
m "server finished check" bad-finished;  m "server finished check" bad-finished insecure
m "data after the server hello" extra-after-hello
m "data after the handshake" extra-after-finished
m "bad server key" zero-share
m "$NO13" session-id;  m "$NO13" tls12;  m "server wants another key exchange" retry
m "unsupported cipher" cipher
m "unexpected record" ccs-twice
m "data before the handshake ended" early-data
m "handshake message too long" huge-message
m "bad certificate" bad-lengths;  m "no certificate" empty-list
m "not a TLS record" garbage
m "server alert: handshake failure" alert
m "no answer from the server" slow
m "connected, then record authentication" bad-record
m "connected, 16384 bytes, sum $(python3 -c '
s = 0
for i in range(16384): s = (s * 31 + (i * 7 & 255)) & 0xffffffff
print(s)')" cut
# 400 handshakes, each damaged in one random place: always refused, no crash.
p=$(awk '$1=="random"{print $2}' "$out/ports")
seq 400 | xargs -P4 -I{} sh -c '"$0" $1 good.test > "$2/random.{}" 2>&1 || echo "exit $?" >> "$2/random.{}"' "$out/client" "$p" "$out"
count=$((count + 1))
if grep -lE "^connected|Sanitizer|runtime error|^exit" "$out"/random.*; then echo "FAIL: random damage"; fails=$((fails + 1)); fi
[ ! -s "$out/server.txt" ] || { cat "$out/server.txt"; fails=$((fails + 1)); }
if [ $fails = 0 ]; then echo "tls13_tests: all $count checks ok"; else echo "tls13_tests: $fails of $count FAILED"; exit 1; fi
