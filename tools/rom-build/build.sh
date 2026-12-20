#!/usr/bin/env bash
# Builds sm64ex-fpv for one player from their own ROM, for libfpv.com's
# "Build from your ROM" page (tools/rom-build/README.md).
#
# libfpv.com keeps the job: the uploaded ROM, its state and, at the end, the
# package. This script is the worker. It tells the site how far it got, fetches
# the ROM, builds libfpv and the game for one platform, packages the result
# and uploads it. .github/workflows/rom-build.yml runs it on GitHub's runners;
# tools/rom-build/local-worker.sh runs it on this machine for testing.
#
# Environment:
#   BUILD_SERVER    the site, e.g. https://libfpv.com (no trailing slash)
#   BUILD_JOB       the job's id
#   BUILD_PLATFORM  windows | linux | macos | vita
#   BUILD_SECRET    the worker secret the site was started with
#   BUILD_RUN_URL   optional: a link to this run's log, shown to the player
#   BUILD_FAKE=1    don't build: walk through the steps and upload a dummy
#                   file (tests the site without any toolchain)
#   BUILD_WORKTREE  build in <dir>/<platform>, a git worktree of HEAD, instead
#                   of this checkout (required outside CI)
#   LIBFPV_DIR      libfpv's checkout (default: ../libfpv next to this repo).
#                   A libfpv already built in its build/<platform> folder is
#                   used as it is; otherwise it is configured and built there.
#   MINGW_DEPS      Windows only: the folder with the MinGW SDL2 and GLEW
#                   (README.md, "Windows"; default ~/mingw-deps)
#   JOBS            parallel jobs (default: every CPU)
#
# On a kamikaze dev machine (LIBFPV_KAMIKAZE_DEV=1 or true) the game and
# libfpv are kamikaze builds, as every local build there (Makefile). CI never
# sets it.
set -euo pipefail

: "${BUILD_SERVER:?}" "${BUILD_JOB:?}" "${BUILD_PLATFORM:?}" "${BUILD_SECRET:?}"
case "$BUILD_PLATFORM" in windows | linux | macos | vita) ;; *)
    echo "rom-build: unknown platform $BUILD_PLATFORM" >&2
    exit 2
    ;;
esac
case "$BUILD_JOB" in *[!A-Za-z0-9_-]*)
    echo "rom-build: bad job id" >&2
    exit 2
    ;;
esac

REPO=$(cd "$(dirname "$0")/../.." && pwd)
JOB_URL="$BUILD_SERVER/api/builds/$BUILD_JOB"
STEP=start
TMP=$(mktemp -d)
ROM=

# The secret goes to curl in a header file, never on a command line.
AUTH="$TMP/auth"
(umask 077 && printf 'Authorization: Bearer %s\n' "$BUILD_SECRET" >"$AUTH")

json() { python3 -c 'import json, sys; print(json.dumps(dict(zip(sys.argv[1::2], sys.argv[2::2]))))' "$@"; }

# report <state> [message]: tells the site the state and the current step.
report() {
    local body
    body=$(json state "$1" step "$STEP" message "${2:-}" runUrl "${BUILD_RUN_URL:-}")
    curl -fsS --retry 4 --retry-all-errors --max-time 30 -o /dev/null \
        -H "@$AUTH" -H 'Content-Type: application/json' \
        -X POST --data "$body" "$JOB_URL/status" || echo "rom-build: couldn't report $1 ($STEP)" >&2
}

step() {
    STEP=$1
    echo "=== rom-build: $STEP"
    report building
}

finish() {
    local status=$?
    [ -n "$ROM" ] && rm -f "$ROM" "$ROM.part"
    if [ "$status" -ne 0 ]; then
        report failed "The build stopped while it was at the \"$STEP\" step (exit code $status)."
    fi
    rm -rf "$TMP"
}
trap finish EXIT

step start

# --- where to build -----------------------------------------------------------

LIBFPV_DIR=$(cd "${LIBFPV_DIR:-$REPO/../libfpv}" && pwd)
ROOT=$REPO
if [ "${BUILD_FAKE:-}" = 1 ]; then
    ROOT=$TMP # nothing is built
elif [ -n "${BUILD_WORKTREE:-}" ]; then
    mkdir -p "$BUILD_WORKTREE"
    ROOT=$(cd "$BUILD_WORKTREE" && pwd)/$BUILD_PLATFORM
    # one build at a time per platform folder
    if command -v flock >/dev/null; then
        exec 9>"$ROOT.lock"
        flock 9
    fi
    head=$(git -C "$REPO" rev-parse HEAD)
    if [ -e "$ROOT/.git" ]; then
        git -C "$ROOT" checkout -q --detach -f "$head"
    else
        git -C "$REPO" worktree add -q --detach "$ROOT" "$head"
    fi
elif [ "${GITHUB_ACTIONS:-}" != true ]; then
    # Building here would overwrite (and then delete) this checkout's own ROM.
    echo "rom-build: set BUILD_WORKTREE to build outside CI (tools/rom-build/README.md)" >&2
    exit 2
fi
cd "$ROOT"

JOBS=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu)}
KAMIKAZE=0
case "${LIBFPV_KAMIKAZE_DEV:-}" in 1 | true) KAMIKAZE=1 ;; esac
SUFFIX=$([ "$KAMIKAZE" = 1 ] && echo -kamikaze || true)

case "$BUILD_PLATFORM" in
windows) LIBFPV_NAME=win LIBFPV_FILE=libfpv.dll OUT_FILE=sm64ex-fpv-windows.zip ;;
linux) LIBFPV_NAME=linux LIBFPV_FILE=libfpv.so.0 OUT_FILE=sm64ex-fpv-linux.tar.gz ;;
macos) LIBFPV_NAME=mac LIBFPV_FILE=libfpv.0.dylib OUT_FILE=sm64ex-fpv-macos.zip ;;
vita) LIBFPV_NAME=vita LIBFPV_FILE=libfpv.a OUT_FILE=sm64ex-fpv.vpk ;;
esac
LIBFPV_BUILD="$LIBFPV_DIR/build/$LIBFPV_NAME$SUFFIX"
OUT="$ROOT/build/rom-build"
rm -rf "$OUT"
mkdir -p "$OUT"

# upload <file> [mod commit] [libfpv commit]: the commits let the site serve
# the package again to later players while they are still current (its cache)
upload() {
    STEP=upload
    report building
    curl -fsS --retry 4 --retry-all-errors --max-time 900 -o /dev/null \
        -H "@$AUTH" -H 'Content-Type: application/octet-stream' \
        -T "$1" "$JOB_URL/artifact?name=$(basename "$1")&mod=${2:-}&libfpv=${3:-}"
    # the site marks the job done when the upload is complete
}

# --- fake run (site testing) --------------------------------------------------

if [ "${BUILD_FAKE:-}" = 1 ]; then
    ROM="$TMP/baserom.us.z64"
    step rom
    curl -fsS --retry 4 --retry-all-errors --max-time 120 -H "@$AUTH" -o "$ROM" "$JOB_URL/rom"
    echo "rom-build: fake run, got a $(wc -c <"$ROM")-byte ROM"
    for s in libfpv game package; do
        step "$s"
        sleep "${BUILD_FAKE_DELAY:-4}"
    done
    printf 'A fake sm64ex-fpv build for %s (BUILD_FAKE=1): nothing to run.\n' "$BUILD_PLATFORM" >"$OUT/$OUT_FILE"
    upload "$OUT/$OUT_FILE" 0000000 0000000 # cached like a real one, to test the cache
    exit 0
fi

# --- the ROM ------------------------------------------------------------------

step rom
ROM="$ROOT/baserom.us.z64"
curl -fsS --retry 4 --retry-all-errors --max-time 120 -H "@$AUTH" -o "$ROM.part" "$JOB_URL/rom"
want=$(cut -d' ' -f1 sm64.us.sha1)
have=$({ sha1sum "$ROM.part" 2>/dev/null || shasum -a 1 "$ROM.part"; } | cut -d' ' -f1)
if [ "$have" != "$want" ]; then
    echo "rom-build: the ROM isn't Super Mario 64 (USA) .z64 ($have)" >&2
    exit 1
fi
mv "$ROM.part" "$ROM"

# --- libfpv -------------------------------------------------------------------

step libfpv
if [ -f "$LIBFPV_BUILD/$LIBFPV_FILE" ]; then
    echo "rom-build: using the libfpv already built in $LIBFPV_BUILD"
else
    args=(-DCMAKE_BUILD_TYPE=Release -DLIBFPV_BUILD_TESTS=OFF -DLIBFPV_BUILD_EXAMPLES=OFF
        "-DLIBFPV_KAMIKAZE=$([ "$KAMIKAZE" = 1 ] && echo ON || echo OFF)")
    case "$BUILD_PLATFORM" in
    windows) args+=("-DCMAKE_TOOLCHAIN_FILE=$LIBFPV_DIR/cmake/toolchains/mingw-w64-x86_64.cmake") ;;
    vita) args+=("-DCMAKE_TOOLCHAIN_FILE=${VITASDK:?}/share/vita.toolchain.cmake") ;;
    esac
    cmake -S "$LIBFPV_DIR" -B "$LIBFPV_BUILD" "${args[@]}"
    cmake --build "$LIBFPV_BUILD" -j"$JOBS"
fi

# --- the game -----------------------------------------------------------------

step game
make_args=(FPV_DRONE=1 FPV_KAMIKAZE="$KAMIKAZE" LIBFPV_DIR="$LIBFPV_DIR" LIBFPV_BUILD="$LIBFPV_BUILD" -j"$JOBS")
# for any x86-64 CPU, not the build machine's (the Makefile's default is native)
case "$BUILD_PLATFORM" in windows | linux) make_args+=(TARGET_ARCH=x86-64) ;; esac
case "$BUILD_PLATFORM" in
windows)
    MINGW_DEPS=${MINGW_DEPS:-$HOME/mingw-deps}
    make "${make_args[@]}" WINDOWS_BUILD=1 CROSS=x86_64-w64-mingw32- TARGET_BITS=64 \
        SDLCONFIG="$MINGW_DEPS/x86_64-w64-mingw32/bin/sdl2-config"
    ;;
linux) make "${make_args[@]}" ;;
macos) make "${make_args[@]}" app ;;
vita) make "${make_args[@]}" TARGET_VITA=1 vpk ;;
esac

# --- the package --------------------------------------------------------------

step package
mod_commit=$(git rev-parse HEAD)
libfpv_commit=$(git -C "$LIBFPV_DIR" rev-parse HEAD 2>/dev/null || echo unknown)
readme() {
    cat <<EOF
sm64ex-fpv: Super Mario 64 with libfpv's FPV drone
==================================================

Built for $1 on $(date -u '+%Y-%m-%d %H:%M UTC') from the Super Mario 64 (USA)
ROM, the one you gave. It contains the game's assets, so it is for you alone:
please don't share it. Anyone with the ROM gets theirs at
https://libfpv.com/games/sm64/build

$2

In the game, F7 launches the drone and F8 opens its settings. Everything about
the drone mode: https://github.com/hammerill/sm64ex-fpv/blob/nightly/FPV_DRONE.md

Source code
-----------
sm64ex-fpv  https://github.com/hammerill/sm64ex-fpv/tree/$mod_commit
libfpv      https://github.com/hammerill/libfpv/tree/$libfpv_commit
libfpv is free software under the GNU GPL version 3 (libfpv.LICENSE.txt):
the links above are its complete source for this build.
EOF
}

case "$BUILD_PLATFORM" in
windows)
    pkg="$OUT/sm64ex-fpv"
    mkdir -p "$pkg"
    cp build/us_pc/sm64.us.f3dex2e.exe "$pkg/sm64ex-fpv.exe"
    cp build/us_pc/libfpv.dll "$pkg/"
    cp "$LIBFPV_DIR/LICENSE" "$pkg/libfpv.LICENSE.txt"
    readme "Windows 10 and 11 (64-bit)" "Run sm64ex-fpv.exe. If Windows SmartScreen stops it (the build isn't signed),
click \"More info\", then \"Run anyway\". Saves and settings go to
%APPDATA%\\sm64ex, the drone's settings to %APPDATA%\\libfpv." | sed 's/$/\r/' >"$pkg/README.txt"
    (cd "$OUT" && zip -qr9 "$OUT_FILE" sm64ex-fpv)
    ;;
linux)
    pkg="$OUT/sm64ex-fpv"
    mkdir -p "$pkg"
    cp build/us_pc/sm64.us.f3dex2e "$pkg/sm64ex-fpv"
    cp -L build/us_pc/libfpv.so.0 "$pkg/"
    cp "$LIBFPV_DIR/LICENSE" "$pkg/libfpv.LICENSE.txt"
    readme "Linux (x86-64)" "Run ./sm64ex-fpv in this folder. It needs SDL2 and OpenGL from your system
(Debian and Ubuntu: sudo apt install libsdl2-2.0-0). Saves and settings go to
~/.local/share/sm64ex, the drone's settings to ~/.config/libfpv." >"$pkg/README.txt"
    tar -C "$OUT" -czf "$OUT/$OUT_FILE" sm64ex-fpv
    ;;
macos)
    pkg="$OUT/sm64ex-fpv"
    mkdir -p "$pkg"
    ditto "build/us_pc/SM64EX FPV.app" "$pkg/SM64EX FPV.app"
    cp "$LIBFPV_DIR/LICENSE" "$pkg/libfpv.LICENSE.txt"
    readme "macOS 14 or newer on Apple Silicon" "Move \"SM64EX FPV\" to Applications. The app isn't notarised, so the first
time, right-click it and choose Open (or run xattr -dr com.apple.quarantine on
it). The drone's settings go to ~/Library/Application Support/libfpv." >"$pkg/README.txt"
    ditto -c -k --keepParent "$pkg" "$OUT/$OUT_FILE"
    ;;
vita)
    cp build/us_vita/sm64.us.f3dex2e.vpk "$OUT/$OUT_FILE"
    ;;
esac

upload "$OUT/$OUT_FILE" "$mod_commit" "$libfpv_commit"
echo "rom-build: uploaded $OUT_FILE ($(wc -c <"$OUT/$OUT_FILE") bytes)"
