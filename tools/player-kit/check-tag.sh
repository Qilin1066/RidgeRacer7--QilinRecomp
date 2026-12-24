#!/bin/sh
# A release tag's version must be the one CMakeLists.txt gives the project, or
# the download's kit/VERSION (from the tag) and what the launcher's updater
# compares (from CMake) would disagree. The release is v<X.Y.Z>:
#   tools/player-kit/check-tag.sh <version>
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# -eq 1 ] && [ -n "$1" ] || { echo "usage: check-tag.sh <version, as 1.2.3>" >&2; exit 2; }  # (set -u said only "parameter not set")
version=${1#v}  # (the tag itself, v1.2.3, given by hand: the same version)
here=$(cd "$(dirname "$0")" && pwd)
cmake_lists="$here/../../CMakeLists.txt"
cmake_version=$(tr -d '\r' < "$cmake_lists" | sed -nE 's/^project\([A-Za-z0-9_]+ VERSION ([0-9]+\.[0-9]+\.[0-9]+)[ )].*/\1/p')
[ -n "$cmake_version" ] || { echo "check-tag: no project version in CMakeLists.txt" >&2; exit 1; }
[ "$version" = "$cmake_version" ] || { echo "check-tag: the tag says $version, CMakeLists.txt says $cmake_version" >&2; exit 1; }
echo "check-tag: $version is CMakeLists.txt's"
