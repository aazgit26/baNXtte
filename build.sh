#!/usr/bin/env bash
# Builds baNXtte.nro for the Nintendo Switch.
#
#   ./build.sh                      Black, White, Black 2, White 2, Platinum, Diamond and Pearl, and the
#                                   GBA games
#   ./build.sh your-soulsilver.nds  HeartGold and SoulSilver too: the addresses of that game's
#                                   functions come from your own SoulSilver ROM (US). Only addresses
#                                   go in the program, nothing of the game.
#
# Needs git, python3 and Docker (Linux, macOS or WSL2). The compiler is devkitPro's own image, about
# 2 GB the first time; or devkitPro with switch-dev, switch-sdl2 and switch-curl in $DEVKITPRO.
# Result: out/baNXtte-switch.zip, to unpack onto the SD card.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
HERE="$PWD"
ROM="${1:-}"
IMAGE=devkitpro/devkita64
BUILD=build-switch
FUNCS="$BUILD/romfs/funcs"

say() { printf '\n== %s\n' "$*"; }
fail() { printf '\nerror: %s\n' "$*" >&2; exit 1; }
for tool in git python3; do command -v "$tool" >/dev/null || fail "$tool is not installed"; done

# The symbol files of a decompilation at a fixed version, without the rest of it.
fetch_symbols() { # dir url commit paths...
    local dir="$BUILD/$1" url="$2" commit="$3"
    shift 3
    [ -d "$dir/.git" ] || { git init -q "$dir"; git -C "$dir" remote add origin "$url"; }
    git -C "$dir" sparse-checkout set --no-cone "$@"
    git -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$commit"
    git -C "$dir" checkout -q --force FETCH_HEAD
}

say "Function tables (addresses and names, from the decompilations)"
rm -rf "$FUNCS"
mkdir -p "$FUNCS"
BW2=https://github.com/fuddlesworth/pokebw2.git
for g in "b2_us IREO 753b3fd97683fc619bb98b52e7276afac3d5e32f" "w2_us IRDO be2c125a700c23702ba1c5a4ef63e0e970bcc87a"; do
    read -r cfg code commit <<<"$g"
    fetch_symbols "symbols-$cfg" "$BW2" "$commit" \
        "/config/$cfg/arm9/symbols.txt" "/config/$cfg/arm9/*/symbols.txt" "/config/$cfg/arm9/overlays/*/symbols.txt"
    python3 tools/bw2/funcmap.py "$BUILD/symbols-$cfg/config/$cfg/arm9" - "$FUNCS/$code.txt"
done
fetch_symbols symbols-bw https://github.com/Project-Holon/aletheia.git 0d05b6ccc61fcea090d8318a00af9f1634810e18 '/layout/function_addrs.tsv'
python3 tools/bw1/funcmap.py "$BUILD/symbols-bw/layout/function_addrs.tsv" - "$FUNCS/IRBO.txt"
python3 tools/bw1/funcmap.py "$BUILD/symbols-bw/layout/function_addrs.tsv" - "$FUNCS/IRAO.txt" --white
cp tools/platinum/CPUE.txt tools/platinum/ADAE.txt "$FUNCS/"
python3 tools/shift_table.py --all "$FUNCS" # (the other languages)
cp tools/regions/*.txt "$FUNCS/"

TABLES="$BUILD/tables"
if [ -n "$ROM" ]; then
    [ -f "$ROM" ] || fail "no such file: $ROM"
    [ "$(dd if="$ROM" bs=1 skip=12 count=4 2>/dev/null)" = IPGE ] || fail "$ROM is not Pokemon SoulSilver, US (game code IPGE)"
    say "HeartGold and SoulSilver's tables, from $ROM"
    rm -rf "$BUILD/gen" "$TABLES"
    python3 tools/recomp.py --rom "$ROM" --layout layouts/soulsilver-us.json melonDS/src "$BUILD/gen"
    python3 tools/apps.py --layout layouts/soulsilver-us.json "$BUILD/gen"
    python3 tools/soulsilver/tables_only.py "$BUILD/gen" "$TABLES"
    rm -rf "$BUILD/gen" # (the game's code: not kept)
elif [ -f "$TABLES/rc_portable.cpp" ]; then
    say "HeartGold and SoulSilver's tables: those made before"
else
    say "No SoulSilver ROM given: this build will not play HeartGold or SoulSilver"
    TABLES=tools/bw2/stubgen
fi
PORTABLE=()
[ -f "$TABLES/rc_portable.cpp" ] && PORTABLE=(--portable "$TABLES/rc_portable.cpp")
python3 tools/regions/package_profiles.py --funcs "$FUNCS" ${PORTABLE[@]+"${PORTABLE[@]}"}

say "mGBA, with the widescreen renderer"
gba/fetch.sh "$BUILD/mgba"

say "Compiling"
DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
compile='cmake -S . -B "$0" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake" -DCMAKE_BUILD_TYPE=Release \
    -DSSR_GENERATED_DIR="$PWD/$1" -DSSR_SWITCH_ROMFS="$PWD/$0/romfs" && ninja -C "$0" banxtte_nro'
if [ -f "$DEVKITPRO/cmake/Switch.cmake" ]; then
    export DEVKITPRO
    PATH="$DEVKITPRO/tools/bin:$PATH" bash -c "$compile" "$BUILD" "$TABLES"
elif command -v docker >/dev/null; then
    docker run --rm -v "$HERE:$HERE" -w "$HERE" -e DEVKITPRO=/opt/devkitpro "$IMAGE" \
        bash -c "($compile); rc=\$?; chown -R $(id -u):$(id -g) \"\$0\"; exit \$rc" "$BUILD" "$TABLES"
else
    fail "Docker is not installed, and devkitPro is not in $DEVKITPRO"
fi

# A folder of its own, named as the program (as the Homebrew Menu and Sphaira list them).
OUT="out/switch/baNXtte"
rm -rf out
mkdir -p "$OUT"
cp "$BUILD/baNXtte.nro" "$OUT/"
cp LICENSE "$OUT/banxtte-LICENSE.txt"
cp NOTICE "$OUT/banxtte-NOTICE.txt"
cp gba/LICENSE-mgba.txt "$OUT/banxtte-LICENSE-mgba.txt"
(cd out && python3 -m zipfile -c baNXtte-switch.zip switch)
say "Done: $HERE/out/baNXtte-switch.zip"
