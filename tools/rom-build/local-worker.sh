#!/usr/bin/env bash
# The local stand-in for .github/workflows/rom-build.yml: libfpv-web runs it
# for every build when it is started with LIBFPV_BUILDS_DISPATCH=command
# (tools/rom-build/README.md). It builds HEAD in a git worktree per platform
# under ~/.cache/sm64ex-fpv-rom-build, so this checkout (and its own ROM)
# is never touched, with the toolchains and libfpv builds of this machine.
set -euo pipefail
export BUILD_WORKTREE=${BUILD_WORKTREE:-${XDG_CACHE_HOME:-$HOME/.cache}/sm64ex-fpv-rom-build}
exec "$(dirname "$0")/build.sh"
