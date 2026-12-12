#!/bin/bash
# Build the Meta Quest APK (TimeSplitters 2 VR) on Linux -- WSL on the
# Windows machine. The APK holds no game: on the headset it asks for the
# player's own disc image or folder and builds the game there.
#
#   bash scripts/build_quest_apk.sh [--install]
#
# Needs ANDROID_HOME / ANDROID_NDK_HOME (NDK 27), a JDK 17, Python 3 and the
# device toolchain from xboxrecomp/tools/android/fetch_deps.py (Python, zig,
# Capstone, DXC for Android, the OpenXR loader), fetched once.
#
# It builds from a copy of this checkout in Linux's own filesystem
# (TS2VR_WORK, default ~/ts2vr), which is many times faster than building
# on /mnt/f. The game folder, the lifted code and the build trees are not
# copied. The APK is written to build/quest/ in this checkout.
set -euo pipefail

SRC=$(cd "$(dirname "$0")/.." && pwd)
WORK=${TS2VR_WORK:-$HOME/ts2vr}
DEPS=${TS2VR_DEPS:-$HOME/android-deps}
PACKAGE=${TS2VR_PACKAGE:-org.ts2vr.timesplitters2}
LABEL=${TS2VR_LABEL:-"TimeSplitters 2 VR"}
VERSION_NAME=${TS2VR_VERSION:-0.1.0}
VERSION_CODE=${TS2VR_VERSION_CODE:-1}

[ -f /etc/profile.d/android.sh ] && source /etc/profile.d/android.sh
: "${ANDROID_HOME:?set ANDROID_HOME}"
: "${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME}"

command -v rsync >/dev/null || { echo "needs rsync" >&2; exit 1; }
mkdir -p "$WORK"
# From a linked worktree (git worktree add: its .git is a file, and so are its
# submodules', each a path into the main checkout that means nothing in the
# copy) no .git is copied at all, and the copy keeps or is given a repository
# of its own. Give such a build a copy of its own too (TS2VR_WORK), so two
# checkouts being built do not sync over each other.
NOGIT=()
[ -f "$SRC/.git" ] && NOGIT=(--exclude .git)
rsync -a --delete ${NOGIT[@]+"${NOGIT[@]}"} \
  --exclude /game --exclude /src/recomp --exclude /.pipeline --exclude /build \
  --exclude /xboxrecomp/third_party/android --exclude /xboxrecomp/build \
  "$SRC/" "$WORK/"
# The release tooling lists the project's sources with git (make_release.py):
# the copy keeps .git, and what is not committed yet is added to its index.
[ -e "$WORK/.git" ] || git -C "$WORK" init -q
git -C "$WORK" add -A >/dev/null 2>&1 || true

# The device toolchain: kept outside the copy, so a sync never drops it.
mkdir -p "$DEPS"
LINK="$WORK/xboxrecomp/third_party/android"
if [ -d "$LINK" ] && [ ! -L "$LINK" ]; then
  # An earlier fetch into the copy itself: keep what it fetched.
  cp -an "$LINK/." "$DEPS/"
  rm -rf -- "$LINK"
fi
python3 "$WORK/xboxrecomp/tools/android/fetch_deps.py" --deps "$DEPS"
ln -sfn "$DEPS" "$LINK"

cd "$WORK"
mkdir -p "$SRC/build/quest"
# Profileable: simpleperf can record the game from adb while it is played
# (`simpleperf record --app <package>`), which is how a level's CPU time is
# found. It changes nothing in how the game runs.
# The build's stamp (the VR menu's About page and its foot): the name and
# the credit as the menu shows them ("TimeSplitters 2 VR by koolandfresh" by
# default; TS2VR_MENU_NAME and TS2VR_BY change them), and the commit of
# the checkout this was started from. From a linked worktree Linux's git
# cannot follow its .git file (a Windows path), so Windows' own is asked.
COMMIT=${TS2VR_COMMIT:-$(git -C "$SRC" rev-parse --short HEAD 2>/dev/null || true)}
if [ -z "$COMMIT" ] && command -v git.exe >/dev/null && command -v wslpath >/dev/null; then
  COMMIT=$(git.exe -C "$(wslpath -w "$SRC")" rev-parse --short HEAD 2>/dev/null | tr -d '\r' || true)
fi
# The USA disc only, until PAL support is added. VR's hooks were found in the
# USA release; config/pal has almost none of them. Given a PAL copy, the
# headset says it is the PAL release, not supported yet, and that only the USA
# one works, before unpacking anything (device_build.py). The desktop
# releases (release/split2.json) still take both. TS2VR_IMAGES=PAL,USA once
# PAL has them.
python3 xboxrecomp/tools/android/build_apk.py --project . --profileable \
  --recipe release/split2.json --images "${TS2VR_IMAGES:-USA}" \
  --package "$PACKAGE" --label "$LABEL" \
  --version-code "$VERSION_CODE" --version-name "$VERSION_NAME" \
  --build-name "${TS2VR_MENU_NAME:-TimeSplitters 2 VR}" --build-by "${TS2VR_BY:-koolandfresh}" \
  --build-commit "$COMMIT" --build-date "$(date '+%-d %b %Y %H:%M')" \
  --update-check "${TS2VR_UPDATE_CHECK-https://api.github.com/repos/koolandfresh/TimeSplitters-2-VR/releases/latest}" \
  --out "$SRC/build/quest/ts2vr-$VERSION_NAME.apk"
echo "APK: $SRC/build/quest/ts2vr-$VERSION_NAME.apk"

if [ "${1:-}" = "--install" ]; then
  "$ANDROID_HOME/platform-tools/adb" install -r "$SRC/build/quest/ts2vr-$VERSION_NAME.apk"
fi
