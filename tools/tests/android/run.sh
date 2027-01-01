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
# The app's own sources once more, with Android's classes in place of this Java's (as Gradle does it): what only a computer's Java
# has compiled above, and failed the APK's build.
core=$(dirname "$android")/core-for-system-modules.jar tools=${JAVA_HOME:+$JAVA_HOME/bin/}
[ -f "$core" ] || { echo "$0: $core is missing: it comes with Android's platform" >&2; exit 1; }
mkdir -p "$work/core" "$work/module" "$work/jmods" "$work/app-classes"
{
    echo 'module java.base {'
    "${tools}jar" tf "$core" | tr -d '\r' | sed -nE 's#^(.+)/[^/]+\.class$#\1#p' | sort -u | tr / . | sed 's/.*/ exports &;/'
    echo '}'
} > "$work/core/module-info.java"
"${tools}javac" --system=none --patch-module "java.base=$core" -d "$work/module" "$work/core/module-info.java"
cp "$core" "$work/core/java.base.jar"
"${tools}jar" uf "$work/core/java.base.jar" -C "$work/module" module-info.class
"${tools}jmod" create --module-version "$("${tools}jlink" --version | tr -d '\r')" --target-platform LINUX-OTHER --class-path "$work/core/java.base.jar" "$work/jmods/java.base.jmod"
"${tools}jlink" --module-path "$work/jmods" --add-modules java.base --output "$work/system" --disable-plugin system-modules
home=${JAVA_HOME:-$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")}
mkdir -p "$work/system/lib" && cp "$home/lib/jrt-fs.jar" "$work/system/lib/"
grep -v '/tools/tests/android/' "$work/sources" > "$work/app-sources"
"${tools}javac" -encoding UTF-8 -source 17 -target 17 -nowarn -XDstringConcat=inline --system "$work/system" -cp "$android" -d "$work/app-classes" "@$work/app-sources"
echo "The app's Java compiles with Android's own classes"
case $(uname -s) in MINGW*|MSYS*) separator=';' ;; *) separator=: ;; esac
run() { "${JAVA_HOME:+$JAVA_HOME/bin/}java" -Dfile.encoding=UTF-8 -Dqilin.pause=1 -cp "$work/classes$separator$android" "$package.$@"; }
run LostSourceTest
run SaveBackupTest "$work/saves"
run LauncherRulesTest "$work/rules"
run ObjectKeysTest
run DurableTest
run PhoneRulesTest
