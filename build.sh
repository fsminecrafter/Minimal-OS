#!/usr/bin/env bash
#
# Minimal-OS build menu.
#
# A text menu for choosing what goes into the build, then it runs the right
# `make` commands for you.
#
#   ./build.sh              open the menu
#   ./build.sh --dry-run    open the menu, but only print what would be run
#   ./build.sh --help
#
# Keys
#   Up/Down (or k/j)   move             Space   toggle, or open a dropdown
#   Enter              open a dropdown  Esc     go back
#   M  or  hold Enter for 3 seconds     build
#   Q                  quit without building
#
# Environment
#   JOBS=8        run make with -j8 (default 1)
#   DOOM_WAD=...  use your own Doom WAD instead of Freedoom (see MOSdesk > Freedoom)
#   PZ_USER=...   your Steam user name, so that it is not asked
#   HOLD_MS=3000  how long Enter has to be held to start the build
#
# What the entries do
#   Core        the kernel and its base system. Always built.
#   GPU driver  picks the NVIDIA firmware that is packed into the ISO
#               (make gpu-setup). The driver code itself is always in the kernel;
#               see docs/gpu.md.
#   MOSdesk     make mosdesk / mosdesk-doom / mosdesk-fe with MXPLORER= and EXTRAS=.
#   Test map    (in MOSdesk) the Farcade Engine's example world, Are Valley, lite
#               or full, as a project in 0:/projects (make mosdesk-fe TESTMAP=).
#               Its free assets are downloaded once, into ~/.cache.
#   Compiler    gcc and g++ that run on Minimal-OS, in 0:/gcc (make TOOLS=1, the
#               default). Built from source once, then kept in ~/.cache.
#   SDK         the Minimal-OS-SDK in 0:/sdk, with msdk to build .run apps (SDK=1).
#   Java        OpenJDK 25 in 0:/java, and what Linux programs need, in 0:/linux
#               (make JAVA=1). Downloaded once, then kept in ~/.cache.
#   Project Zomboid
#               from your own Steam account, on a drive of its own: pz.img (make pz).
#               Steam's steamcmd is downloaded for it and asks for your password;
#               build.sh never sees or keeps that. Needs Java and the desktop.
#   CPU, Audio, ...
#               source files under src/modules/<Name>/, written to config.mk
#               (the same file config.sh edits; dependencies come from config.sh).

set -o pipefail

if (( BASH_VERSINFO[0] < 4 || (BASH_VERSINFO[0] == 4 && BASH_VERSINFO[1] < 3) )); then
    echo "build.sh needs bash 4.3 or newer (this is ${BASH_VERSION})." >&2
    exit 1
fi

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
cd "$SCRIPT_DIR" || exit 1

MODULE_ROOT="$SCRIPT_DIR/src/modules"
CONFIG_FILE="$SCRIPT_DIR/config.mk"

HOLD_MS=${HOLD_MS:-3000}      # Enter held this long starts the build
REPEAT_MS=150                 # Enters closer together than this count towards a hold
SWALLOW_MS=70                 # ...and closer than this do nothing else (no human types that fast)
TICK=0.1                      # keyboard poll, in seconds
# Y on the "is this the right GPU?" question: 0 = back to the menu with the card
# chosen (then press M to build), 1 = start building right away.
CONFIRM_STARTS_BUILD=${CONFIRM_STARTS_BUILD:-0}

DRY_RUN=0

# -------------------------------------------------------------------- colours
if [[ -z ${NO_COLOR:-} ]]; then
    RESET=$'\033[0m'; BOLD=$'\033[1m'; DIM=$'\033[2m'
    CYAN=$'\033[36m'; GREEN=$'\033[32m'; RED=$'\033[31m'; YELLOW=$'\033[33m'
    REV=$'\033[7m'
else
    RESET=''; BOLD=''; DIM=''; CYAN=''; GREEN=''; RED=''; YELLOW=''; REV=''
fi

# ------------------------------------------------------------------ GPU table
# vendor | series | model (what `make gpu-setup GPU=` is given) | chip | family
# Add AMD / Intel rows here once drivers exist; the menus are built from this.
GPU_VENDORS=(NVIDIA AMD INTEL)
GPU_DB=(
    "NVIDIA|1000 Series (Pascal)|GT 1030|GP108|pascal"
    "NVIDIA|1000 Series (Pascal)|GTX 1050|GP107|pascal"
    "NVIDIA|1000 Series (Pascal)|GTX 1050 Ti|GP107|pascal"
    "NVIDIA|1000 Series (Pascal)|GTX 1060|GP106|pascal"
    "NVIDIA|1000 Series (Pascal)|GTX 1070|GP104|pascal"
    "NVIDIA|1000 Series (Pascal)|GTX 1080|GP104|pascal"
    "NVIDIA|1000 Series (Pascal)|GTX 1080 Ti|GP102|pascal"
    "NVIDIA|1600 Series (Turing)|GTX 1650|TU117|turing"
    "NVIDIA|1600 Series (Turing)|GTX 1650 Ti|TU117|turing"
    "NVIDIA|1600 Series (Turing)|GTX 1650 Super|TU116|turing"
    "NVIDIA|1600 Series (Turing)|GTX 1660|TU116|turing"
    "NVIDIA|1600 Series (Turing)|GTX 1660 Super|TU116|turing"
    "NVIDIA|1600 Series (Turing)|GTX 1660 Ti|TU116|turing"
    "NVIDIA|2000 Series (Turing)|RTX 2060|TU106|turing"
    "NVIDIA|2000 Series (Turing)|RTX 2060 Super|TU106|turing"
    "NVIDIA|2000 Series (Turing)|RTX 2070|TU106|turing"
    "NVIDIA|2000 Series (Turing)|RTX 2070 Super|TU104|turing"
    "NVIDIA|2000 Series (Turing)|RTX 2080|TU104|turing"
    "NVIDIA|2000 Series (Turing)|RTX 2080 Super|TU104|turing"
    "NVIDIA|2000 Series (Turing)|RTX 2080 Ti|TU102|turing"
    "NVIDIA|2000 Series (Turing)|TITAN RTX|TU102|turing"
)

gpu_field() {   # gpu_field <row index> <field 1-5>
    local IFS='|'
    local -a f
    read -r -a f <<< "${GPU_DB[$1]}"
    printf '%s' "${f[$2-1]}"
}

# -------------------------------------------------------------- module config
declare -A dependencies values visiting cfgval
files=()
categories=()

# Dependencies live in config.sh (one place to maintain); read them from there.
if [[ -f "$SCRIPT_DIR/config.sh" ]]; then
    eval "$(grep -E '^[[:space:]]*dependencies\[' "$SCRIPT_DIR/config.sh")"
fi

module_key() {
    local path=$1
    path=${path//\//_}
    path=${path//./_}
    printf 'MODULE_%s' "$path"
}

module_label() {
    local path=$1 name
    name=${path##*/}; name=${name%.*}; name=${name//_/ }
    printf '%s' "$name"
}

discover_modules() {
    local path category existing found dir
    files=()
    categories=()
    if [[ -d "$MODULE_ROOT" ]]; then
        while IFS= read -r path; do
            files+=("$path")
        done < <(cd "$MODULE_ROOT" && find . -type f \( -name '*.c' -o -name '*.asm' \) -printf '%P\n' | sort)
    fi
    # CPU and Audio first, in that order, then any other folder under src/modules.
    # (GPU has its own entry.) CPU is listed even while it has no modules yet.
    categories=(CPU Audio)
    if [[ -d "$MODULE_ROOT" ]]; then
        while IFS= read -r dir; do
            [[ $dir == GPU || $dir == CPU || $dir == Audio ]] && continue
            categories+=("$dir")
        done < <(cd "$MODULE_ROOT" && find . -mindepth 1 -maxdepth 1 -type d -printf '%P\n' | sort)
    fi
}

read_config() {
    local key _op val path
    cfgval=()
    if [[ -f "$CONFIG_FILE" ]]; then
        while read -r key _op val _; do
            [[ $key == MODULE_* && $val =~ ^[01]$ ]] && cfgval[$key]=$val
        done < "$CONFIG_FILE"
    fi
    for path in "${files[@]}"; do
        values[$path]=${cfgval[$(module_key "$path")]:-1}
    done
}

enable_with_dependencies() {
    local path=$1 dependency
    [[ ${visiting[$path]:-0} == 1 ]] && return
    visiting[$path]=1
    values[$path]=1
    for dependency in ${dependencies[$path]:-}; do
        [[ -n ${values[$dependency]+x} ]] && enable_with_dependencies "$dependency"
    done
    visiting[$path]=0
}

resolve_dependencies() {
    local path
    visiting=()
    for path in "${files[@]}"; do
        [[ ${values[$path]} == 1 ]] && enable_with_dependencies "$path"
    done
}

disable_with_dependents() {
    local path=$1 candidate dependency
    values[$path]=0
    for candidate in "${files[@]}"; do
        [[ ${values[$candidate]} == 1 ]] || continue
        for dependency in ${dependencies[$candidate]:-}; do
            if [[ $dependency == "$path" ]]; then
                disable_with_dependents "$candidate"
                break
            fi
        done
    done
}

category_files() {   # category_files <name>  -> prints paths
    local path
    for path in "${files[@]}"; do
        [[ ${path%%/*} == "$1" ]] && printf '%s\n' "$path"
    done
}

count_enabled() {    # count_enabled <category> -> "on total"
    local path on=0 total=0
    for path in "${files[@]}"; do
        [[ ${path%%/*} == "$1" ]] || continue
        (( total++ ))
        [[ ${values[$path]} == 1 ]] && (( on++ ))
    done
    printf '%d %d' "$on" "$total"
}

config_text() {
    local path
    printf '# Module Configuration for Minimal OS\n'
    printf '# Generated from source files under src/modules by build.sh / config.sh.\n'
    printf '# Dependencies are resolved before saving.\n\n'
    for path in "${files[@]}"; do
        printf '%s := %s\n' "$(module_key "$path")" "${values[$path]}"
    done
}

# ---------------------------------------------------------------- menu state
declare -A SEL=( [gpu]=0 [desktop]=0 [fe]=0 [mxplorer]=0 [doom]=0 [extras]=0 [tools]=1 [sdk]=0 [java]=0 [pz]=0 )
TEST_MAP=none               # none, lite or full: the Farcade example world on the ISO
GPU_IDX=-1                  # chosen row of GPU_DB, -1 = none
SCREEN=main
CONF_FROM=main              # where "no" on the confirm screen goes back to
CONF_IDX=-1                 # GPU_DB row being confirmed
MSG=""
declare -A CUR              # cursor position per screen

# The current list: parallel arrays filled by build_items.
IT_KIND=(); IT_ID=(); IT_LABEL=(); IT_NOTE=(); IT_HELP=(); IT_ON=()

add_item() {   # kind id label note help on
    IT_KIND+=("$1"); IT_ID+=("$2"); IT_LABEL+=("$3"); IT_NOTE+=("$4"); IT_HELP+=("$5"); IT_ON+=("${6:-0}")
}

desk_children_on() {
    local n=0 k
    for k in fe mxplorer doom extras; do (( n += SEL[$k] )); done
    printf '%d' "$n"
}

gpu_model_text() {
    (( GPU_IDX >= 0 )) && printf '%s %s' "$(gpu_field "$GPU_IDX" 1)" "$(gpu_field "$GPU_IDX" 3)"
}

add_testmap() {   # value label note help
    local note=$3
    [[ $TEST_MAP == "$1" ]] && note="$note${note:+  }(selected)"
    add_item pick "testmap:$1" "$2" "$note" "$4" 0
}

build_items() {
    IT_KIND=(); IT_ID=(); IT_LABEL=(); IT_NOTE=(); IT_HELP=(); IT_ON=()
    local i v s path on total note seen row cat
    case $SCREEN in
    main)
        add_item fixed core "Minimal-OS Core" "(obligatory)" \
            "The kernel and base system. Always part of the build." 1
        if (( GPU_IDX >= 0 )); then note="($(gpu_model_text))"; else note="(pick a card)"; fi
        add_item check gpu "GPU driver" "$note" \
            "Space: on/off. Enter: choose the card. Adds that card's NVIDIA firmware to the ISO." "${SEL[gpu]}"
        if (( SEL[desktop] )); then note="($(desk_children_on) apps selected)"; else note="(off)"; fi
        add_item drop mosdesk "MOSdesk" "$note" \
            "The desktop: window manager plus the apps you tick inside." 0
        add_item check tools "C and C++ compiler" "(gcc, g++)" \
            "Compile programs on Minimal-OS itself. The first build makes it from source: 15 to 40 minutes." "${SEL[tools]}"
        add_item check sdk "Minimal-OS-SDK" "(headers, guides, msdk)" \
            "For apps with windows, written on Minimal-OS: 0:/sdk, and msdk, which builds .run apps." "${SEL[sdk]}"
        add_item check java "Java 25" "(java, javac)" \
            "Run and compile Java on Minimal-OS. Adds about 200 MB; the first build downloads 146 MB." "${SEL[java]}"
        add_item check pz "Project Zomboid" "(your Steam account)" \
            "You need to own it. Asks for your Steam name and password, then downloads several GB." "${SEL[pz]}"
        for cat in "${categories[@]}"; do
            read -r on total <<< "$(count_enabled "$cat")"
            if (( total == 0 )); then note="(no modules yet)"; else note="($on/$total on)"; fi
            add_item drop "mod:$cat" "$cat" "$note" \
                "Kernel modules from src/modules/$cat/." 0
        done
        ;;
    mosdesk)
        add_item check desktop "Desktop (mosWM)" "" \
            "The window manager. Turned on automatically when you tick an app below." "${SEL[desktop]}"
        add_item check fe "Farcade Editor" "" \
            "The Farcade Engine editor and game player. Cloned and built from the Farcade-Engine repo." "${SEL[fe]}"
        if [[ $TEST_MAP == none ]]; then note="(none)"; else note="(Are Valley, $TEST_MAP)"; fi
        add_item drop testmap "Test map" "$note" \
            "A ready-made world to open in the Farcade Editor. Enter or Space: none, lite or full." 0
        add_item check mxplorer "Mxplorer" "(web browser)" \
            "The Mxplorer web browser." "${SEL[mxplorer]}"
        add_item check doom "Freedoom" "(Doom, free game data)" \
            "Doom with Freedoom data. For the original Doom: DOOM_WAD=/path/DOOM.WAD ./build.sh" "${SEL[doom]}"
        add_item check extras "Extras" "(golf, code, snake, ...)" \
            "Extra MOSdesk apps: ${EXTRA_APPS:-golf code snake cube paint calc clock}." "${SEL[extras]}"
        ;;
    testmap)
        add_testmap none "None" "" "No test map on the ISO."
        add_testmap lite "Are Valley, lite" "4 x 4 km, adds about 65 MB" \
            "Lighter models. For most PCs, and for QEMU. First build downloads about 100 MB."
        add_testmap full "Are Valley, full" "8 x 8 km, adds about 460 MB" \
            "Every model at full detail. Needs a real GPU. First build downloads about 1.5 GB."
        ;;
    mod:*)
        cat=${SCREEN#mod:}
        seen=0
        while IFS= read -r path; do
            [[ -z $path ]] && continue
            seen=1
            note=$path
            [[ -n ${dependencies[$path]:-} ]] && note="$path  needs: ${dependencies[$path]}"
            add_item check "file:$path" "$(module_label "$path")" "$note" \
                "Source file src/modules/$path." "${values[$path]}"
        done < <(category_files "$cat")
        (( seen )) || add_item info none "No $cat modules yet" "" \
            "Drop .c or .asm files into src/modules/$cat/ and they show up here." 0
        ;;
    gpu)
        for v in "${GPU_VENDORS[@]}"; do
            total=0
            for i in "${!GPU_DB[@]}"; do [[ $(gpu_field "$i" 1) == "$v" ]] && (( total++ )); done
            if (( total > 0 )); then
                note=""
                (( GPU_IDX >= 0 )) && [[ $(gpu_field "$GPU_IDX" 1) == "$v" ]] && note="($(gpu_field "$GPU_IDX" 3))"
                add_item drop "vendor:$v" "$v" "$note" "Enter or Space: show the $v series." 0
            else
                add_item soft "vendor:$v" "$v" "(no driver yet)" \
                    "There is no $v driver in Minimal-OS yet; the generic display driver is used." 0
            fi
        done
        ;;
    gpu:*:*)
        v=${SCREEN#gpu:}; v=${v%%:*}; s=${SCREEN#gpu:*:}
        for i in "${!GPU_DB[@]}"; do
            [[ $(gpu_field "$i" 1) == "$v" && $(gpu_field "$i" 2) == "$s" ]] || continue
            note="$(gpu_field "$i" 4)"
            (( i == GPU_IDX )) && note="$note  (selected)"
            add_item pick "gpu:$i" "$(gpu_field "$i" 3)" "$note" \
                "Enter or Space: choose this card." 0
        done
        ;;
    gpu:*)
        v=${SCREEN#gpu:}
        seen=""
        for i in "${!GPU_DB[@]}"; do
            [[ $(gpu_field "$i" 1) == "$v" ]] || continue
            s=$(gpu_field "$i" 2)
            [[ "|$seen|" == *"|$s|"* ]] && continue
            seen="$seen|$s"
            note=""
            (( GPU_IDX >= 0 )) && [[ $(gpu_field "$GPU_IDX" 2) == "$s" ]] && note="(selected: $(gpu_field "$GPU_IDX" 3))"
            add_item drop "series:$s" "$s" "$note" "Enter or Space: show the cards." 0
        done
        ;;
    esac
}

screen_title() {
    case $SCREEN in
        main)     echo "Build configuration" ;;
        mosdesk)  echo "MOSdesk" ;;
        testmap)  echo "MOSdesk  /  Test map" ;;
        mod:*)    echo "${SCREEN#mod:} modules" ;;
        gpu)      echo "GPU driver  /  Producer" ;;
        gpu:*:*)  local t=${SCREEN#gpu:}; echo "GPU driver  /  ${t%%:*}  /  ${t#*:}" ;;
        gpu:*)    echo "GPU driver  /  ${SCREEN#gpu:}  /  Series" ;;
        confirm)  echo "GPU driver  /  Confirm" ;;
    esac
}

screen_parent() {
    case $SCREEN in
        main) echo main ;;
        mosdesk|mod:*|gpu) echo main ;;
        testmap) echo mosdesk ;;
        gpu:*:*) local t=${SCREEN#gpu:}; echo "gpu:${t%%:*}" ;;
        gpu:*) echo gpu ;;
        confirm) echo "$CONF_FROM" ;;
    esac
}

# ------------------------------------------------------------------- the plan
# Fills MAKE_TARGET / MAKE_ARGS from the menu state.
compute_plan() {
    local desk=${SEL[desktop]} fe=${SEL[fe]} doom=${SEL[doom]}
    MAKE_ARGS=()
    if (( desk )); then
        if (( fe )); then
            MAKE_TARGET=mosdesk-fe; MAKE_ARGS+=("DOOM=$doom")
            [[ $TEST_MAP != none ]] && MAKE_ARGS+=("TESTMAP=$TEST_MAP")
        elif (( doom )); then MAKE_TARGET=mosdesk-doom
        else MAKE_TARGET=mosdesk; fi
        MAKE_ARGS+=("MXPLORER=${SEL[mxplorer]}" "EXTRAS=${SEL[extras]}")
    else
        MAKE_TARGET=build-x86_64
    fi
    MAKE_ARGS+=("TOOLS=${SEL[tools]}")
    (( SEL[sdk] )) && MAKE_ARGS+=("SDK=1")
    (( SEL[java] )) && MAKE_ARGS+=("JAVA=1")
    return 0
}

plan_text() {
    compute_plan
    local t="make $MAKE_TARGET${MAKE_ARGS[*]:+ ${MAKE_ARGS[*]}}"
    if (( SEL[gpu] && GPU_IDX >= 0 )) && [[ $(gpu_field "$GPU_IDX" 5) == turing ]]; then
        t="gpu-setup \"$(gpu_field "$GPU_IDX" 3)\", then $t"
    fi
    (( SEL[pz] )) && t="pz, then $t"
    printf '%s' "$t"
}

# ------------------------------------------------------------------ terminal
TUI_ON=0
STTY_SAVED=""
# No echo and no line editing for as long as the menu is open: keys typed while
# the screen is being redrawn must arrive at the next read unchanged.
enter_tui() {
    STTY_SAVED=$(stty -g 2>/dev/null)
    stty -echo -icanon min 1 time 0 2>/dev/null
    printf '\033[?1049h\033[?25l'; TUI_ON=1
}
restore_terminal() {
    (( TUI_ON )) || return 0
    printf '\033[?25h\033[0m\033[?1049l'
    [[ -n $STTY_SAVED ]] && stty "$STTY_SAVED" 2>/dev/null
    TUI_ON=0
}
trap restore_terminal EXIT
trap 'exit 130' INT TERM
trap 'DIRTY=1' WINCH

NOW=0
now_ms() {
    if [[ -n ${EPOCHREALTIME:-} ]]; then
        local t=${EPOCHREALTIME/[.,]/}
        NOW=$(( t / 1000 ))
    else
        NOW=$(( $(date +%s%N) / 1000000 ))
    fi
}

KEY=""
read_key() {
    local c rest rc
    KEY=""
    c=""
    # -d '' so that Enter arrives as a character instead of an empty string.
    IFS= read -rsn1 -d '' -t "$TICK" c; rc=$?
    # A timeout can fire just as a key arrives: bash returns > 128 but has
    # already stored the byte, so only a really empty read is a tick.
    if (( rc > 128 )); then
        [[ -z $c ]] && { KEY=TIMEOUT; return; }
    elif (( rc != 0 )); then
        KEY=EOF; return
    fi
    case $c in
        $'\033')
            rest=""
            IFS= read -rsn2 -t 0.05 rest
            case $rest in
                '[A'|'OA') KEY=UP ;;
                '[B'|'OB') KEY=DOWN ;;
                '[C'|'OC') KEY=RIGHT ;;
                '[D'|'OD') KEY=LEFT ;;
                '') KEY=ESC ;;
                *) KEY=OTHER ;;
            esac ;;
        $'\n'|$'\r') KEY=ENTER ;;
        '') KEY=OTHER ;;
        ' ') KEY=SPACE ;;
        $'\177'|$'\b') KEY=BACK ;;
        *) KEY=$c ;;
    esac
}

# ----------------------------------------------------------------- rendering
DIRTY=1
LAST_ENTER=0; STREAK_START=0; STREAK_LEN=0; FAST_COUNT=0; HELD=0

render() {
    local out="" rows cols visible top i marker box color label note n bar fill
    rows=$(tput lines 2>/dev/null || echo 24)
    cols=$(tput cols 2>/dev/null || echo 80)
    (( cols > 78 )) && cols=78
    local rule
    printf -v rule '%*s' "$cols" ''; rule=${rule// /─}

    ln() { out+="$1"$'\033[K\n'; }

    ln "${BOLD}${CYAN}Minimal-OS  /  $(screen_title)${RESET}"
    ln "${DIM}${rule}${RESET}"

    if [[ $SCREEN == confirm ]]; then
        local vendor model chip family
        vendor=$(gpu_field "$CONF_IDX" 1); model=$(gpu_field "$CONF_IDX" 3)
        chip=$(gpu_field "$CONF_IDX" 4);   family=$(gpu_field "$CONF_IDX" 5)
        ln ""
        ln "  Is this the correct GPU?"
        ln ""
        ln "      ${BOLD}${vendor} ${model}${RESET}   ${DIM}chip ${chip}, ${family^}${RESET}"
        ln ""
        if [[ $family == turing ]]; then
            ln "  The build will fetch this card's GSP firmware (make gpu-setup) and"
            ln "  pack it into the ISO. It needs the firmware in /lib/firmware or an"
            ln "  internet connection."
        else
            ln "  ${YELLOW}Pascal has no firmware loader yet${RESET} (see docs/gpu.md). The built-in"
            ln "  display driver is used and no firmware is added to the ISO."
        fi
        ln ""
        ln "${DIM}${rule}${RESET}"
        ln "  ${BOLD}Y${RESET} yes, use it     ${BOLD}N${RESET} / ${BOLD}Esc${RESET} no, go back"
        printf '\033[H%s\033[J' "$out"
        return
    fi

    build_items
    n=${#IT_KIND[@]}
    local cur=${CUR[$SCREEN]:-0}
    (( cur >= n )) && cur=$(( n - 1 ))
    (( cur < 0 )) && cur=0
    CUR[$SCREEN]=$cur

    visible=$(( rows - 9 )); (( visible < 3 )) && visible=3
    top=0
    if (( n > visible )); then
        top=$(( cur - visible / 2 )); (( top < 0 )) && top=0
        (( top > n - visible )) && top=$(( n - visible ))
    fi
    ln ""
    for (( i = top; i < n && i < top + visible; i++ )); do
        marker=' '; (( i == cur )) && marker="${CYAN}>${RESET}"
        label=${IT_LABEL[i]}; note=${IT_NOTE[i]}
        case ${IT_KIND[i]} in
            fixed) box="${DIM}[X]${RESET}"; color=$DIM ;;
            check) if (( IT_ON[i] )); then box="${GREEN}[X]${RESET}"; else box="[ ]"; fi; color="" ;;
            drop)  box="   "; label="$label >"; color="" ;;
            pick)  box="   "; color="" ;;
            soft)  box="   "; label="$label"; color=$DIM ;;
            info)  box="   "; color=$DIM ;;
        esac
        if (( i == cur )); then color="$BOLD"; fi
        ln " $marker $box ${color}$(printf '%-26s' "$label")${RESET} ${DIM}${note}${RESET}"
    done
    (( top > 0 )) && ln "   ${DIM}... more above${RESET}"
    (( top + visible < n )) && ln "   ${DIM}... more below${RESET}"
    ln ""
    ln "${DIM}${rule}${RESET}"
    ln "  ${DIM}${IT_HELP[cur]:-}${RESET}"
    if [[ $SCREEN == main ]]; then
        local plan; plan=$(plan_text)
        ln "  ${DIM}Will run:${RESET} ${plan:0:$(( cols - 14 ))}"
    fi
    if [[ -n $MSG ]]; then
        ln "  ${YELLOW}${MSG}${RESET}"
    else
        ln ""
    fi
    if (( HELD )) && build_allowed; then
        now_ms
        local held_ms=$(( NOW - STREAK_START )); (( held_ms > HOLD_MS )) && held_ms=$HOLD_MS
        fill=$(( held_ms * 30 / HOLD_MS ))
        printf -v bar '%*s' "$fill" ''; bar=${bar// /#}
        printf -v rest '%*s' "$(( 30 - fill ))" ''; rest=${rest// /-}
        ln "  ${BOLD}Keep holding Enter to build${RESET} [${GREEN}${bar}${RESET}${rest}] $(( held_ms / 100 ))"
    elif [[ $SCREEN == main ]]; then
        ln "  ${BOLD}Space${RESET} toggle/open  ${BOLD}Enter${RESET} open  ${BOLD}M${RESET}/hold Enter build  ${BOLD}Q${RESET} quit"
    else
        ln "  ${BOLD}Space${RESET} toggle/open  ${BOLD}Enter${RESET} open  ${BOLD}Esc${RESET} back  ${BOLD}M${RESET} build"
    fi
    printf '\033[H%s\033[J' "$out"
}

build_allowed() {   # holding Enter must not start a build from inside the GPU questions
    [[ $SCREEN == main || $SCREEN == mosdesk || $SCREEN == testmap || $SCREEN == mod:* ]]
}

# ------------------------------------------------------------------- actions
goto() { SCREEN=$1; DIRTY=1; }

go_back() {
    local parent
    parent=$(screen_parent)
    [[ $SCREEN == main ]] && return
    # Leaving the card picker without a card unticks "GPU driver" again.
    if [[ $SCREEN == gpu ]] && (( GPU_IDX < 0 )); then SEL[gpu]=0; fi
    goto "$parent"
}

toggle_desktop_item() {
    local id=$1 k
    case $id in
        desktop)
            if (( SEL[desktop] )); then
                local had=$(desk_children_on)
                for k in desktop fe mxplorer doom extras; do SEL[$k]=0; done
                TEST_MAP=none
                (( had > 0 )) && MSG="Desktop off: its apps were switched off too."
                (( SEL[pz] )) && { SEL[pz]=0; MSG="Desktop off: what needs it was switched off too."; }
            else
                SEL[desktop]=1
            fi ;;
        *)
            if (( SEL[$id] )); then
                SEL[$id]=0
                if [[ $id == fe && $TEST_MAP != none ]]; then
                    TEST_MAP=none; MSG="Test map off too: it is a Farcade Editor project."
                fi
            else
                SEL[$id]=1
                if (( ! SEL[desktop] )); then SEL[desktop]=1; MSG="Desktop turned on too: the apps run on it."; fi
            fi ;;
    esac
}

pick_testmap() {   # pick_testmap <none|lite|full>
    TEST_MAP=$1
    goto mosdesk
    if [[ $1 != none ]] && (( ! SEL[fe] )); then
        SEL[desktop]=1; SEL[fe]=1
        MSG="Farcade Editor turned on too: it opens the map."
    fi
}

toggle_module() {
    local path=$1 before after p
    before=0; for p in "${files[@]}"; do (( before += values[$p] )); done
    if [[ ${values[$path]} == 1 ]]; then
        disable_with_dependents "$path"
    else
        visiting=(); enable_with_dependencies "$path"
    fi
    after=0; for p in "${files[@]}"; do (( after += values[$p] )); done
    local delta=$(( after - before )); (( delta < 0 )) && delta=$(( -delta ))
    (( delta > 1 )) && MSG="Dependencies followed: $delta modules changed."
}

# Space (and Enter on dropdowns): act on the highlighted line.
activate() {   # activate <key: SPACE|ENTER>
    local key=$1 cur=${CUR[$SCREEN]:-0}
    local kind=${IT_KIND[cur]:-} id=${IT_ID[cur]:-}
    MSG=""
    DIRTY=1
    case $kind in
        drop)
            case $id in
                mosdesk|testmap) goto "$id" ;;
                mod:*)     goto "$id" ;;
                vendor:*)  goto "gpu:${id#vendor:}" ;;
                series:*)  goto "$SCREEN:${id#series:}" ;;
            esac ;;
        soft) MSG="${IT_LABEL[cur]} has no driver in Minimal-OS yet." ;;
        pick)
            case $id in
                testmap:*) pick_testmap "${id#testmap:}" ;;
                *) CONF_IDX=${id#gpu:}; CONF_FROM=$SCREEN; goto confirm ;;
            esac ;;
        fixed) MSG="${IT_LABEL[cur]} is obligatory." ;;
        check)
            [[ $key == ENTER && $id != gpu ]] && return    # Enter never toggles (so holding it is safe)
            case $id in
                gpu)
                    if [[ $key == ENTER ]] || (( ! SEL[gpu] )); then
                        SEL[gpu]=1; goto gpu
                    else
                        SEL[gpu]=0; GPU_IDX=-1
                    fi ;;
                desktop|fe|mxplorer|doom|extras) toggle_desktop_item "$id" ;;
                tools)
                    SEL[tools]=$(( ! SEL[tools] ))
                    if (( ! SEL[tools] && SEL[sdk] )); then SEL[sdk]=0; MSG="Minimal-OS-SDK off too: it needs the compiler."; fi ;;
                sdk)
                    SEL[sdk]=$(( ! SEL[sdk] ))
                    if (( SEL[sdk] && ! SEL[tools] )); then SEL[tools]=1; MSG="The compiler turned on too: the SDK needs it."; fi ;;
                java)
                    SEL[java]=$(( ! SEL[java] ))
                    if (( ! SEL[java] && SEL[pz] )); then SEL[pz]=0; MSG="Project Zomboid off too: it needs Java."; fi ;;
                pz)
                    SEL[pz]=$(( ! SEL[pz] ))
                    if (( SEL[pz] && ! (SEL[java] && SEL[desktop]) )); then
                        SEL[java]=1; SEL[desktop]=1; MSG="Java and the desktop turned on too: the game needs them."
                    fi ;;
                file:*) toggle_module "${id#file:}" ;;
            esac ;;
    esac
}

move_cursor() {   # move_cursor <+1|-1>
    local n=${#IT_KIND[@]} cur=${CUR[$SCREEN]:-0} step=$1 tries=0
    (( n == 0 )) && return
    while (( tries++ < n )); do
        cur=$(( cur + step ))
        (( cur < 0 || cur >= n )) && { cur=${CUR[$SCREEN]:-0}; break; }
        [[ ${IT_KIND[cur]} != info ]] && break
    done
    CUR[$SCREEN]=$cur
    MSG=""; DIRTY=1
}

confirm_gpu() {
    GPU_IDX=$CONF_IDX
    SEL[gpu]=1
    MSG=""
    goto main
    if (( CONFIRM_STARTS_BUILD )); then do_build; fi
}

# --------------------------------------------------------------------- build
say()  { printf '%s\n' "$*"; }
step() { printf '\n%s==>%s %s%s%s\n' "$CYAN" "$RESET" "$BOLD" "$*" "$RESET"; }
die()  { printf '%sbuild.sh: %s%s\n' "$RED" "$*" "$RESET" >&2; exit 1; }

run() {   # run <command...>: print it, run it unless this is a dry run
    printf '%s+ %s%s\n' "$DIM" "$*" "$RESET"
    (( DRY_RUN )) && return 0
    "$@"
}

git_url() {   # git_url <submodule path>
    git config -f .gitmodules --get "submodule.$1.url" 2>/dev/null
}

# The Minimal-OS-SDK (always needed) and MOSdesk (desktop builds) are git
# submodules. In a checkout they are initialised; in a downloaded zip the
# folders are empty, so they are cloned from the URLs in .gitmodules.
USE_LOCAL=0
ensure_checkout() {   # ensure_checkout <path> <file that proves it is there> [nogit-only]
    local path=$1 proof=$2 nogit_only=${3:-} url
    [[ -e "$path/$proof" ]] && return 0
    if [[ -e .git ]]; then
        # make's own mosdesk-build step fetches MOSdesk (with fallbacks for
        # unpublished pins), so only the SDK is fetched here.
        [[ -n $nogit_only ]] && return 0
        run git submodule update --init --recursive "$path" || die "could not fetch the $path submodule"
    else
        url=$(git_url "$path")
        [[ -n $url ]] || url=$(sed -n "/path = $path\$/{n;s/.*url = //p}" .gitmodules)
        [[ -n $url ]] || die "$path is empty and .gitmodules has no URL for it"
        say "$path is empty and this is not a git checkout: cloning $url"
        if (( ! DRY_RUN )); then
            rm -rf "$path"
            git clone --depth 1 "$url" "$path" || die "could not clone $url"
        else
            say "${DIM}+ git clone --depth 1 $url $path${RESET}"
        fi
        USE_LOCAL=1
    fi
    if (( ! DRY_RUN )) && [[ ! -e "$path/$proof" ]]; then die "$path/$proof is still missing"; fi
}

check_tools() {
    local home missing=() tool
    home=$HOME
    if [[ -n ${SUDO_USER:-} ]]; then home=$(getent passwd "$SUDO_USER" | cut -d: -f6); fi
    if [[ ! -x "$home/cross/bin/x86_64-elf-gcc" ]]; then
        say "${YELLOW}The cross compiler is missing: $home/cross/bin/x86_64-elf-gcc${RESET}"
        say "Run ./setup.sh once to install the build tools and build it."
        (( DRY_RUN )) || exit 1
    fi
    local need=(make nasm python3 xorriso grub-mkrescue git)
    (( SEL[tools] )) && need+=(gcc g++ m4 curl xz)      # to build the compiler that goes on the ISO
    (( SEL[java] )) && need+=(curl xz ar)               # to download and unpack Java
    for tool in "${need[@]}"; do
        command -v "$tool" >/dev/null 2>&1 || missing+=("$tool")
    done
    if (( ${#missing[@]} )); then
        say "${YELLOW}Missing tools: ${missing[*]}${RESET}  (./setup.sh installs them)"
        (( DRY_RUN )) || exit 1
    fi
}

write_module_config() {
    local new old=""
    new=$(config_text)
    [[ -f $CONFIG_FILE ]] && old=$(cat "$CONFIG_FILE")
    if [[ $new == "$old" ]]; then
        say "config.mk: unchanged"
    elif (( DRY_RUN )); then
        say "config.mk: would be updated"
    else
        printf '%s\n' "$new" > "$CONFIG_FILE" || die "could not write config.mk"
        say "config.mk: updated"
    fi
}

# The game first: Steam asks for the password, and after that nobody has to wait for the build.
get_pz() {
    local user=${PZ_USER:-}
    step "Project Zomboid"
    if [[ ! -e pz.img ]]; then
        say "From your own Steam account. Steam's program steamcmd asks for the password, and for a"
        say "Steam Guard code if you use that. build.sh does not see or keep them."
        if (( DRY_RUN )); then user=${user:-NAME}; fi
        while [[ ! $user =~ ^[A-Za-z0-9_.@][A-Za-z0-9_.@-]*$ ]]; do
            read -r -p "Steam user name (Enter: build without the game): " user || user=""
            [[ -n $user ]] || { SEL[pz]=0; say "Going on without the game."; return; }
        done
    fi
    run make pz "PZ_USER=${user:-none}" || die "the game could not be fetched (see above). Run ./build.sh again to go on, or untick Project Zomboid."
}

do_build() {
    restore_terminal
    trap - EXIT
    local model chip family jobs=${JOBS:-1}

    # A "GPU driver" box with no card chosen is not a choice.
    (( GPU_IDX < 0 )) && SEL[gpu]=0
    compute_plan

    printf '\033[2J\033[H'
    local banner="${BOLD}${CYAN}Minimal-OS build${RESET}"
    (( DRY_RUN )) && banner+="  ${YELLOW}(dry run: nothing is executed)${RESET}"
    say "$banner"
    say ""
    say "  Core                 yes"
    if (( SEL[gpu] )); then say "  GPU driver           $(gpu_model_text)"; else say "  GPU driver           no"; fi
    if (( SEL[desktop] )); then
        local yn=(no yes)
        say "  MOSdesk              yes"
        say "    Farcade Editor     ${yn[SEL[fe]]}"
        say "    Test map           $TEST_MAP"
        say "    Mxplorer           ${yn[SEL[mxplorer]]}"
        say "    Freedoom           ${yn[SEL[doom]]}${DOOM_WAD:+  (your WAD: $DOOM_WAD)}"
        say "    Extras             ${yn[SEL[extras]]}"
    else
        say "  MOSdesk              no"
    fi
    local onoff=(no yes)
    say "  C and C++ compiler   ${onoff[SEL[tools]]}"
    say "  Minimal-OS-SDK       ${onoff[SEL[sdk]]}"
    say "  Java 25              ${onoff[SEL[java]]}"
    say "  Project Zomboid      ${onoff[SEL[pz]]}"
    local cat on total
    for cat in "${categories[@]}"; do
        read -r on total <<< "$(count_enabled "$cat")"
        (( total > 0 )) && say "  $(printf '%-20s' "$cat") $on of $total modules"
    done

    step "Checking tools"
    check_tools

    (( SEL[pz] )) && get_pz

    step "Fetching sources"
    ensure_checkout Minimal-OS-SDK build.sh
    (( SEL[desktop] )) && ensure_checkout MOSdesk mosdesk/build.sh nogit-only
    (( USE_LOCAL )) && MAKE_ARGS+=("MOSDESK_USE_LOCAL=1")

    step "Writing module configuration"
    write_module_config

    step "GPU firmware"
    if (( SEL[gpu] )); then
        model=$(gpu_field "$GPU_IDX" 3); family=$(gpu_field "$GPU_IDX" 5)
        if [[ $family == turing ]]; then
            run make gpu-setup "GPU=$model" || die "GPU firmware setup failed (see above)"
        else
            say "$(gpu_field "$GPU_IDX" 1) $model is Pascal: no firmware loader yet, so none is added."
            [[ -d firmware ]] && run make gpu-remove
        fi
    elif [[ -d firmware ]]; then
        say "GPU driver is off: removing old firmware/ so it is not packed into the ISO."
        run make gpu-remove
    else
        say "none"
    fi

    step "Building ($MAKE_TARGET)"
    run make "-j$jobs" "$MAKE_TARGET" "${MAKE_ARGS[@]}" || die "make failed"

    printf '\n%sDone.%s  ISO: %sdist/x86_64/kernel.iso%s\n' "$GREEN" "$RESET" "$BOLD" "$RESET"
    say "Try it in QEMU with: make run   (or make run-mosdesk)"
    if (( SEL[pz] )); then
        say "Project Zomboid is on the drive pz.img: 'make run-pz', or give it to your virtual machine as a SATA disk"
        say "(docs/linux-programs.md). In the Terminal: cd 1:/ and then java @play"
    fi
    if [[ $TEST_MAP != none ]]; then
        say "The test map: Farcade Editor > File > Open project, are-valley$([[ $TEST_MAP == lite ]] && echo -lite) in 0:/projects."
        say "Then switch \"CPU preview\" (top right) to FarcadeGL and press Play to fly over it."
    fi
    exit 0
}

# ---------------------------------------------------------------------- main
usage() { sed -n '3,/^set -o/p' "${BASH_SOURCE[0]}" | sed '$d; s/^# \{0,1\}//'; }

main() {
    local arg
    for arg in "$@"; do
        case $arg in
            -h|--help) usage; exit 0 ;;
            -n|--dry-run) DRY_RUN=1 ;;
            *) echo "build.sh: unknown option $arg (try --help)" >&2; exit 2 ;;
        esac
    done
    [[ -d "$MODULE_ROOT" ]] || die "module directory not found: $MODULE_ROOT"
    if [[ ! -t 0 || ! -t 1 ]]; then
        die "build.sh needs an interactive terminal."
    fi

    discover_modules
    read_config
    resolve_dependencies
    enter_tui

    local cur n
    while true; do
        if (( DIRTY )) || (( HELD )); then render; DIRTY=0; fi
        build_items
        read_key
        now_ms

        if [[ $KEY == TIMEOUT ]]; then
            # Enter let go: forget the hold.
            if (( LAST_ENTER > 0 && NOW - LAST_ENTER > 400 )); then
                LAST_ENTER=0; STREAK_LEN=0; FAST_COUNT=0
                (( HELD )) && DIRTY=1
                HELD=0
            fi
            continue
        fi
        [[ $KEY == EOF ]] && break

        if [[ $SCREEN == confirm ]]; then
            case $KEY in
                y|Y) confirm_gpu ;;
                n|N|ESC|BACK|LEFT|b|B) goto "$CONF_FROM" ;;
                q|Q) goto "$CONF_FROM" ;;
            esac
            continue
        fi

        if [[ $KEY != ENTER ]]; then LAST_ENTER=0; STREAK_LEN=0; FAST_COUNT=0; HELD=0; fi

        case $KEY in
            UP|k|K)    move_cursor -1 ;;
            DOWN|j|J)  move_cursor 1 ;;
            SPACE)     activate SPACE ;;
            RIGHT|l|L)
                cur=${CUR[$SCREEN]:-0}
                [[ ${IT_KIND[cur]:-} == drop ]] && activate ENTER ;;
            ESC|LEFT|BACK|b|B) go_back ;;
            m|M)
                build_allowed || { MSG="Pick the GPU first (Y), or Esc to leave the GPU menu."; DIRTY=1; continue; }
                do_build ;;
            q|Q)
                if [[ $SCREEN == main ]]; then
                    restore_terminal; echo "Nothing built."; exit 0
                else
                    go_back
                fi ;;
            ENTER)
                # Hold detection: key repeat sends Enter every few ms.
                local gap=$(( NOW - LAST_ENTER )) fast=0
                if (( LAST_ENTER > 0 && gap < REPEAT_MS )); then
                    fast=1; (( FAST_COUNT++ ))
                elif (( LAST_ENTER > 0 && gap < 900 && FAST_COUNT == 0 && STREAK_LEN == 1 )); then
                    (( STREAK_LEN++ ))         # the pause before key repeat starts
                else
                    STREAK_START=$NOW; FAST_COUNT=0; STREAK_LEN=1
                fi
                LAST_ENTER=$NOW
                (( FAST_COUNT >= 3 )) && HELD=1
                if (( HELD )) && build_allowed && (( NOW - STREAK_START >= HOLD_MS )); then
                    do_build
                fi
                (( fast && gap < SWALLOW_MS )) || activate ENTER
                DIRTY=1 ;;
        esac
    done
    restore_terminal
}

main "$@"
