#!/bin/bash
# Gets Project Zomboid from your own Steam account and puts it on a Minimal-OS drive:
#   tools/pz/get.sh USER [IMAGE]      default image: pz.img in this repository
#
# USER is the name you sign in to Steam with. You need to own the game.
#
# Steam's own steamcmd does the download. This script fetches it the first time. steamcmd asks
# for the password, and for a Steam Guard code if you use that; this script never sees them. Next
# time Steam usually remembers the sign-in. That, steamcmd and the game are kept in
# ~/.cache/minimal-os/pz (PZ_CACHE=), which only you can read. Delete that folder to forget it all.
#
# An image that is there already is left alone, because your saved games are on it.
#
# On Minimal-OS with Java (make JAVA=1 MOSDESK=1), in the Terminal: cd 1:/ and java @play
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
user=${1:-}
image=${2:-$root/pz.img}
cache=${PZ_CACHE:-$HOME/.cache/minimal-os/pz}
app=108600
url=https://steamcdn-a.akamaihd.net/client/installer/steamcmd_linux.tar.gz

say() { printf '[pz] %s\n' "$*"; }
fail() { say "$*" >&2; exit 1; }

[[ $user =~ ^[A-Za-z0-9_.@-]+$ && $user != -* ]] || fail "give the name you sign in to Steam with: tools/pz/get.sh USER"
if [ -e "$image" ]; then
    say "$image is there already, and is left as it is: your saved games are on it."
    say "To make it again, with the newest version of the game, move or delete it first."
    exit 0
fi
[ "$(uname -s)" = Linux ] || fail "this needs Linux, or WSL on Windows"
for tool in curl tar python3; do command -v "$tool" >/dev/null || fail "please install '$tool' first"; done
if [ ! -e /lib/ld-linux.so.2 ] && [ ! -e /lib32/ld-linux.so.2 ]; then
    fail "steamcmd is a 32-bit program. Please install what it needs first: sudo dpkg --add-architecture i386; sudo apt update; sudo apt install lib32gcc-s1"
fi

mkdir -p "$cache/steamcmd" "$cache/home" "$cache/game"
chmod 700 "$cache"
need() {        # need FOLDER GB WHAT
    local free
    free=$(df -Pk "$1" | awk 'NR == 2 { print int($4 / 1048576) }')
    [ "$free" -ge "$2" ] || fail "$2 GB of free space is needed in $1 for $3; there are $free"
}

if [ ! -x "$cache/steamcmd/steamcmd.sh" ]; then
    say "downloading steamcmd"
    curl -fsSL --retry 3 -o "$cache/steamcmd.part" "$url" || fail "steamcmd could not be downloaded from $url"
    tar -xzf "$cache/steamcmd.part" -C "$cache/steamcmd"
    rm -f "$cache/steamcmd.part"
fi

# Where the game is in what Steam made: the Linux version has it in a folder of its own.
game_folder() {
    local jar
    jar=$(find "$cache/game" -maxdepth 3 -name projectzomboid.jar -not -path '*/steamapps/*' -print -quit)
    [ -z "$jar" ] || dirname "$jar"
}
installed() { grep -Eq '"StateFlags"[[:space:]]+"4"' "$cache/game/steamapps/appmanifest_$app.acf" 2>/dev/null && [ -n "$(game_folder)" ]; }

installed || need "$cache" 12 "the game"
say "signing in to Steam as $user and getting the game (several GB the first time)"
# Told to get the Linux version, whatever the computer is.
code=0
HOME=$cache/home "$cache/steamcmd/steamcmd.sh" +@sSteamCmdForcePlatformType linux +force_install_dir "$cache/game" \
    +login "$user" +app_update "$app" +quit || code=$?
if [ "$code" != 0 ] || ! installed; then
    say "Steam did not finish (code $code). What it said is above. Running this again continues the download." >&2
    say "\"No subscription\" means that this account does not own the game." >&2
    say "Steam may also refuse a sign-in until you allow it in the Steam app or in an e-mail from Steam." >&2
    exit 1
fi
folder=$(game_folder)

# The words after "java" are longer than a command may be comfortable with: java reads them from a file.
cat > "$folder/play" <<'END'
# java @play starts the game. -Xmx is the most memory for its own data: give the machine 4 GB more than that.
-Xmx2500m
-XX:+UseSerialGC
-Djava.awt.headless=true
--enable-native-access=ALL-UNNAMED
--add-exports=java.base/jdk.internal.misc=ALL-UNNAMED
-Dzomboid.steam=0
-Djava.library.path=natives
-cp .:projectzomboid.jar
zombie.gameStates.MainScreenState
-cachedir=/mnt/1/home
END

size=$(du -sk "$folder" | awk '{ print int($1 / 1048576) + 2 }')
need "$(dirname "$image")" "$size" "the drive"
say "making the drive $image"
python3 "$root/tools/mkdisk/mkdisk.py" "$folder" "$image" --free 4G --label "Project Zomboid"
say "done. On Minimal-OS with Java, in the Terminal: cd 1:/ and then java @play"
