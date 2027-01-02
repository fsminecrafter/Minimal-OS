#!/bin/bash
# tools/pz/get.sh with a steamcmd of our own in place of Steam's: no account and no network.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
export PZ_CACHE=$t/cache STEAM_LOG=$t/log
bad=0
check() { if ! eval "$2"; then echo "FAIL pz: $1"; bad=1; fi; }
get() { "$root/tools/pz/get.sh" "$@" > "$t/out" 2>&1; }

if [ ! -e /lib/ld-linux.so.2 ] && [ ! -e /lib32/ld-linux.so.2 ]; then echo "pz_tests: skipped, no 32-bit libraries"; exit 0; fi
if [ "$(df -Pk "$t" | awk 'NR == 2 { print int($4 / 1048576) }')" -lt 13 ]; then echo "pz_tests: skipped, it needs 13 GB free"; exit 0; fi
mkdir -p "$PZ_CACHE/steamcmd"
cat > "$PZ_CACHE/steamcmd/steamcmd.sh" <<'END'
#!/bin/bash
printf '%s\n' "$@" > "$STEAM_LOG"; echo "$HOME" >> "$STEAM_LOG"
[ -z "${STEAM_FAIL:-}" ] || { echo "ERROR! Failed to install app '108600' (No subscription)"; exit 8; }
g=$4; mkdir -p "$g/projectzomboid/natives" "$g/steamapps"
echo jar > "$g/projectzomboid/projectzomboid.jar"; echo so > "$g/projectzomboid/natives/a.so"
echo '	"StateFlags"		"4"' > "$g/steamapps/appmanifest_108600.acf"
END
chmod +x "$PZ_CACHE/steamcmd/steamcmd.sh"

check "no name is refused" '! get ""'
check "a name that is an option is refused" '! get +quit'
check "nothing was asked of Steam" '[ ! -e "$t/log" ]'
check "Steam's refusal is passed on" '! STEAM_FAIL=1 get me "$t/pz.img" && grep -q "does not own" "$t/out" && [ ! -e "$t/pz.img" ]'
check "makes the drive" 'get me "$t/pz.img" && [ -s "$t/pz.img" ]'
check "the Linux version, this user" 'grep -qx linux "$t/log" && grep -qx me "$t/log" && grep -qx 108600 "$t/log"'
check "Steam's files stay in the cache" '[ "$(tail -1 "$t/log")" = "$PZ_CACHE/home" ] && [ "$(stat -c %a "$PZ_CACHE")" = 700 ]'
check "the game and how to start it are on the drive" 'grep -aq "FILENAME:.projectzomboid.jar" "$t/pz.img" && grep -aq "zombie.gameStates.MainScreenState" "$t/pz.img" && ! grep -aq appmanifest "$t/pz.img"'
rm "$t/log"; before=$(stat -c %Y.%i "$t/pz.img")
check "a drive with saved games is left alone" 'get me "$t/pz.img" && [ "$(stat -c %Y.%i "$t/pz.img")" = "$before" ] && [ ! -e "$t/log" ]'
[ "$bad" = 0 ] && echo "pz_tests: PASS"
exit "$bad"
