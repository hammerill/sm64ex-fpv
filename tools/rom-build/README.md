# Builds from the player's ROM

Nobody may hand out the game, so sm64ex-fpv has no downloads. Instead,
[libfpv.com/games/sm64/build](https://libfpv.com/games/sm64/build) builds it
for each player: they bring their own ROM, pick Windows, macOS, Linux or the
PS Vita, and download their build a few minutes later.

The site ([libfpv-web](https://github.com/hammerill/libfpv-web), its README's
"Builds from your ROM" and `src/lib/builds.ts`) only keeps the jobs. The
builds run here:

- `.github/workflows/rom-build.yml`: the site dispatches it for each job
  (`workflow_dispatch` with the job's id, the platform and the site's
  address). Linux builds on Ubuntu 22.04 (an older glibc, so the binary runs
  on more systems), Windows (MinGW) and the Vita (VitaSDK) on 24.04 (22.04's
  MinGW is too old for libfpv), macOS on a `macos-15` (Apple Silicon) runner. libfpv's library is
  cached per libfpv commit and platform, and VitaSDK too.
- `build.sh`: what the workflow runs. It reports each step to the site,
  fetches the ROM (checking its SHA-1), builds libfpv when it isn't built yet
  and the game with `FPV_DRONE=1`, packages it and uploads the package back
  with the two commits it was built from. As every accepted ROM is the same,
  the site gives that package to later players right away while those
  commits are still the current ones, without a build.
  Nothing stays on GitHub: no artifacts, and the log shows no ROM data.
- `local-worker.sh`: the same on this machine, for testing (below).

| Platform | Package | Contents |
|---|---|---|
| windows | `sm64ex-fpv-windows.zip` | `sm64ex-fpv.exe`, `libfpv.dll`, README, libfpv's license |
| linux | `sm64ex-fpv-linux.tar.gz` | `sm64ex-fpv`, `libfpv.so.0` (found through `$ORIGIN`), README, license; SDL2 from the system |
| macos | `sm64ex-fpv-macos.zip` | `SM64EX FPV.app` (`make app`, ad-hoc signed, not notarised), README, license |
| vita | `sm64ex-fpv.vpk` | `make TARGET_VITA=1 vpk` |

Every README names the two commits it was built from, which is the GPL
source offer for libfpv.

## Setting it up

1. Generate a secret (`openssl rand -hex 32`) and store it as this
   repository's Actions secret `ROM_BUILD_SECRET`, and as the site's
   `LIBFPV_BUILDS_SECRET`.
2. Give the site a fine-grained token with **Actions: read and write** on
   this repository only (`LIBFPV_BUILDS_GITHUB_TOKEN`), and
   `LIBFPV_BUILDS_DISPATCH=github`.
3. The workflow must be on the default branch (`nightly`) to be dispatched.

## Testing locally

`local-worker.sh` builds HEAD in a git worktree per platform under
`~/.cache/sm64ex-fpv-rom-build/<platform>`, so this checkout and its own
`baserom.us.z64` are never touched (uncommitted changes aren't in the build;
`git worktree remove` cleans a worktree up). It uses this machine's
toolchains: MinGW-w64 with `~/mingw-deps` (README.md, "Windows"), VitaSDK
(`$VITASDK`), and a libfpv already built in `../libfpv/build/<platform>`
(it's built there if missing). On a kamikaze dev machine
(`LIBFPV_KAMIKAZE_DEV=1`) both are kamikaze builds, as every local build.

Start libfpv-web with the local worker (its README, "Builds from your ROM"):

```sh
cd ../libfpv-web
export LIBFPV_BUILDS_DISPATCH=command LIBFPV_BUILDS_SECRET=local-test-secret-0123456789
export LIBFPV_BUILDS_COMMAND="$PWD/../sm64ex-fpv/tools/rom-build/local-worker.sh"
npm run dev   # http://localhost:3000/games/sm64/build
```

Add `BUILD_FAKE=1` in front of the command to walk through the steps without
building (it uploads a small text file instead), for working on the page.
A local site keeps the last package of each system for a week whatever the
commits: delete libfpv-web's `data/builds/cache` to build again.

The worker can also be run by hand against a running site, given a job id
from its `data/builds/`:

```sh
BUILD_SERVER=http://127.0.0.1:3000 BUILD_JOB=<id> BUILD_PLATFORM=windows \
BUILD_SECRET=local-test-secret-0123456789 tools/rom-build/local-worker.sh
```
