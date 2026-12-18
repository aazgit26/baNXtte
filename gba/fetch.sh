#!/usr/bin/env bash
# The mGBA source at the version the widescreen renderer is made for, with it put on: gba/fetch.sh FOLDER
set -euo pipefail
COMMIT=649314925ab32193bbf65a52ef9fae87fbaccb47
PATCH="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/mgba-wide.patch"
DIR="$1"
WANT="$COMMIT $(cat "$PATCH" "${BASH_SOURCE[0]}" | git hash-object --stdin)"
[ "$(cat "$DIR/.banxtte" 2>/dev/null || true)" = "$WANT" ] && exit 0
mkdir -p "$DIR"
[ -d "$DIR/.git" ] || { git init -q "$DIR"; git -C "$DIR" remote add origin https://github.com/mgba-emu/mgba.git; }
git -C "$DIR" sparse-checkout set --no-cone '/*' '!/cinema' '!/res'
git -C "$DIR" fetch -q --depth 1 --filter=blob:none origin "$COMMIT"
git -C "$DIR" checkout -q --force FETCH_HEAD
git -C "$DIR" apply "$PATCH"
# (mGBA's own Switch program is left out, and with it what only that needs: just the core's file access stays.)
cat > "$DIR/src/platform/switch/CMakeLists.txt" <<'EOF'
set(OS_DEFINES _GNU_SOURCE IOAPI_NO_64 ENABLE_VFS_FD PARENT_SCOPE)
set(VFS_SRC ${VFS_SRC} ${PROJECT_SOURCE_DIR}/src/util/vfs/vfs-fd.c ${PROJECT_SOURCE_DIR}/src/util/vfs/vfs-dirent.c PARENT_SCOPE)
EOF
echo "$WANT" > "$DIR/.banxtte"
