#!/bin/bash
# Compiles the Android app's Java with its tests, and runs those: no device, SDK build or APK is needed.
#   run.sh <SDL's source> <android.jar> <work folder>
set -euo pipefail
[ $# -eq 3 ] || { echo "usage: $0 <SDL's source> <android.jar> <work folder>" >&2; exit 2; }
sdl=$1 android=$2 work=$3
root=$(cd "$(dirname "$0")/../../.." && pwd)
! command -v cygpath > /dev/null || root=$(cygpath -m "$root")  # (Git Bash: a list of files is not translated)
app=$root/tools/player-kit/android/app
package=io.github.qilin1066.ridgeracer7
[ ! -e "$work" ] || { echo "$0: $work is there already: name a new folder" >&2; exit 2; }
mkdir -p "$work/stubs" "$work/classes"
# Stand-ins for the two classes Gradle makes.
printf 'package %s;\nfinal class BuildConfig { static final boolean DEBUG = Boolean.parseBoolean("true"); static final int VERSION_CODE = Integer.parseInt("1"); }\n' $package > "$work/stubs/BuildConfig.java"
{
    printf 'package %s;\nfinal class R { static final class string {' $package
    sed -nE "s/^ *resValue 'string', '([a-z_]+)'.*/ static final int \1 = 0;/p" "$app/build.gradle"
    printf ' }\n static final class raw {'
    for file in "$app"/src/main/res/raw/*.txt; do
        [ ! -e "$file" ] || printf ' static final int %s = 0;' "$(basename "$file" .txt)"
    done
    printf ' } }\n'
} > "$work/stubs/R.java"
find "$work/stubs" "$sdl/android-project/app/src/main/java/org" "$app/src/main/java" "$root/tools/tests/android" -name '*.java' \
    | sed 's/.*/"&"/' > "$work/sources"
"${JAVA_HOME:+$JAVA_HOME/bin/}javac" -encoding UTF-8 -source 17 -target 17 -nowarn -cp "$android" -d "$work/classes" "@$work/sources"
case $(uname -s) in MINGW*|MSYS*) separator=';' ;; *) separator=: ;; esac
run() { "${JAVA_HOME:+$JAVA_HOME/bin/}java" -Dfile.encoding=UTF-8 -Dqilin.pause=1 -cp "$work/classes$separator$android" "$package.$@"; }
run LostSourceTest
run SaveBackupTest "$work/saves"
run LauncherRulesTest "$work/rules"
run ObjectKeysTest
run DurableTest
run PhoneRulesTest
