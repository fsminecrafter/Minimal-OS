#!/usr/bin/env bash
set -euo pipefail

WORKDIR=$(cd "$(dirname "$0")/../.." && pwd)
QEMU_BIN=${QEMU_BIN:-qemu-system-x86_64}
HTTPS_PORT=${HTTPS_PORT:-8443}
SERIAL_PORT=${SERIAL_PORT:-5556}
TIMEOUT=${TIMEOUT:-60}
TMPDIR=$(mktemp -d)
QEMU_PID=""
TLS_PIDS=()
TEST_BUILD=""
SERIAL_READER_PID=""
SERIAL_LOG="$WORKDIR/tools/debug/https_test.log"
TLS_LOG="$WORKDIR/tools/debug/https_server.log"

cleanup() {
    set +e
    [[ -n "$QEMU_PID" ]] && kill "$QEMU_PID" 2>/dev/null
    [[ ${#TLS_PIDS[@]} -gt 0 ]] && kill "${TLS_PIDS[@]}" 2>/dev/null
    # Never leave a kernel behind that trusts the test root.
    [[ -n "$TEST_BUILD" ]] && rm -f "$WORKDIR/build/impl/net/tls13.o" \
        "$WORKDIR"/dist/x86_64/kernel.{bin,iso} "$WORKDIR/targets/x86_64/iso/boot/kernel.bin"
    [[ -n "$SERIAL_READER_PID" ]] && kill "$SERIAL_READER_PID" 2>/dev/null
    exec 8>&- 2>/dev/null || true
    exec 9>&- 2>/dev/null || true
    rm -rf "$TMPDIR"
    rm -f "$TLS_LOG.keylog"
}
trap cleanup EXIT

# A small PKI. The names are "DNS:10.0.2.2" because wget is given the address
# of the host as QEMU shows it, and there is no DNS server to ask here.
cert() { # name, subject alternative name, start, end, issuer or self
    openssl req -new -newkey rsa:2048 -nodes -subj "/CN=$1" \
        -keyout "$TMPDIR/$1.key" -out "$TMPDIR/$1.csr" 2>/dev/null
    printf '[ca]\ndefault_ca=d\n[d]\ndatabase=%s/db\nnew_certs_dir=%s\nrand_serial=yes\nunique_subject=no\npolicy=p\ndefault_md=sha256\n[p]\ncommonName=supplied\n[e]\n%b\n' \
        "$TMPDIR" "$TMPDIR" "$2" > "$TMPDIR/$1.cnf"
    touch "$TMPDIR/db"
    local by=(-cert "$TMPDIR/$5.pem" -keyfile "$TMPDIR/$5.key")
    [[ $5 == self ]] && by=(-selfsign -keyfile "$TMPDIR/$1.key")
    openssl ca -batch -notext -config "$TMPDIR/$1.cnf" -extensions e "${by[@]}" \
        -in "$TMPDIR/$1.csr" -out "$TMPDIR/$1.pem" -startdate "$3" -enddate "$4" 2>"$TMPDIR/ca.log" ||
        { cat "$TMPDIR/ca.log"; exit 1; }
}
leaf='basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nsubjectAltName=DNS:'
S=20260101000000Z; E=20460101000000Z
cert root 'basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign' $S $E self
cert good "${leaf}10.0.2.2" $S $E root
cert wrong "${leaf}other.example" $S $E root
cert old "${leaf}10.0.2.2" $S 20260102000000Z root
cert self "${leaf}10.0.2.2" $S $E self

echo "[https-test] Building a kernel that trusts the test root..."
python3 "$WORKDIR/Minimal-OS-SDK/libraries/minimaSSL/tools/make_roots.py" "$TMPDIR/root.pem" \
    --name test_roots --source "https_test.sh" -o "$TMPDIR/roots.c" 2>/dev/null
rm -f "$WORKDIR/build/impl/net/tls13.o"
TEST_BUILD=1
make -C "$WORKDIR" build-x86_64 \
    TLS13_CFLAGS="-DTLS13_TEST_ROOTS_FILE='\"$TMPDIR/roots.c\"' -I Minimal-OS-SDK/libraries/minimaSSL/src" >/dev/null 2>&1

declare -A PORT
for name in good wrong old self; do
    PORT[$name]=$HTTPS_PORT; HTTPS_PORT=$((HTTPS_PORT + 1))
    openssl s_server -accept "${PORT[$name]}" -tls1_3 -cert "$TMPDIR/$name.pem" \
        -key "$TMPDIR/$name.key" -www >>"$TLS_LOG" 2>&1 &
    TLS_PIDS+=($!)
done

rm -f "$SERIAL_LOG"
"$QEMU_BIN" -cdrom "$WORKDIR/dist/x86_64/kernel.iso" -m 512M \
    -display none -monitor none \
    -serial "tcp:127.0.0.1:${SERIAL_PORT},server=on,wait=off" \
    -no-reboot -no-shutdown \
    -netdev "user,id=net0" \
    -device rtl8139,netdev=net0 -usb -device usb-kbd >/dev/null 2>&1 &
QEMU_PID=$!

sleep 1
coproc SERIAL { nc 127.0.0.1 "$SERIAL_PORT"; }
# Coprocess descriptors are not inherited by background jobs.  Duplicate
# them first so the reader and send_text retain their ends of the connection.
exec 8<&"${SERIAL[0]}"
exec 9>&"${SERIAL[1]}"
cat <&8 > "$SERIAL_LOG" &
SERIAL_READER_PID=$!
send_text() { printf '%s\r' "$1" >&9; }
wait_for() {
    local pattern="$1"
    for _ in $(seq 1 "$TIMEOUT"); do
        grep -Eq "$pattern" "$SERIAL_LOG" 2>/dev/null && return 0
        sleep 1
    done
    return 1
}

fails=0
# expect TEXT WGET_ARGUMENTS...: runs wget and looks for TEXT in what it prints.
expect() {
    local text="$1" from result; shift
    from=$(($(wc -c < "$SERIAL_LOG") + 1))
    send_text "wget $*"
    for _ in $(seq "$TIMEOUT"); do
        result=$(tail -c +"$from" "$SERIAL_LOG" | grep -aE "wget: (TLS connection failed|download completed)" || true)
        [[ -n "$result" ]] && break
        sleep 1
    done
    if grep -qF "$text" <<<"$result"; then echo "[https-test] ok: wget $* -> $text"
    else echo "[https-test] FAIL: wget $*: wanted '$text', got '$result'"; fails=$((fails + 1)); fi
    sleep 1
}

# terminal_program_entry asks whether to mount a disk before it starts the
# command loop.  The test has no disk image, so decline that prompt over the
# serial console as soon as the terminal begins.
wait_for "=== TERMINAL STARTING ===" || { echo "[https-test] terminal did not start"; exit 1; }
send_text "n"
wait_for "=== TERMINAL READY ===" || { echo "[https-test] terminal did not become ready"; exit 1; }
send_text "dhcp"
wait_for "DHCP: bound" || { echo "[https-test] DHCP failed"; exit 1; }
sleep 1
url="https://10.0.2.2"
expect "download completed" "$url:${PORT[good]}/"
expect "certificate is for another host" "$url:${PORT[wrong]}/"
expect "certificate expired or not yet valid" "$url:${PORT[old]}/"
expect "certificate not trusted" "$url:${PORT[self]}/"
expect "download completed" "$url:${PORT[self]}/" --insecure
expect "download completed" "$url:${PORT[good]}/"

if [[ $fails -eq 0 ]]; then
    echo "[https-test] HTTPS passed"
    exit 0
fi
echo "[https-test] HTTPS failed"
tail -n 100 "$SERIAL_LOG"
exit 1
