#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
CONFIG="${1:-RelWithDebInfo}"

cmake -S . -B build/linux -DCMAKE_BUILD_TYPE="$CONFIG"
cmake --build build/linux --parallel

DIST="dist/forfeit-recorder"
rm -rf "$DIST"
mkdir -p "$DIST"
cp build/linux/forfeit-recorder "$DIST/forfeit-recorder"
if [ -e build/linux/obs-nvenc-test ]; then
  cp -P build/linux/obs-nvenc-test "$DIST/obs-nvenc-test"
fi
cp LICENSE PROTOCOL.md "$DIST/"

COMMIT=$(git rev-parse --verify --quiet HEAD || true)
if [ -z "$COMMIT" ]; then
  SOURCE="uncommitted: built before this project's first commit"
elif [ -n "$(git status --porcelain --ignore-submodules=dirty)" ]; then
  SOURCE="commit $COMMIT, with uncommitted changes"
else
  SOURCE="commit $COMMIT"
fi
echo "Source: https://github.com/FORFEITGG/forfeit-recorder ($SOURCE)" > "$DIST/SOURCE.txt"
echo "dist ready: $DIST"
