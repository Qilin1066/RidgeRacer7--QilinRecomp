#!/bin/bash
# One small pinned file (a licence, say), kept only with the right SHA-256. A refused or dropped
# request is tried again after 5, 15 and 45 seconds (QILIN_FETCH_PAUSES), from the third try on at
# another server that has the same bytes first: raw.githubusercontent.com has refused the same small
# file for more than a minute. (cmake/fetch_file.cmake is the same for the configure's downloads.)
#   fetch-pinned.sh <url> <file> <sha256>
set -uo pipefail
[ $# -eq 3 ] || { echo "usage: $0 <url> <file> <sha256>" >&2; exit 2; }
url=$1 to=$2 want=$3
raw=${QILIN_RAW_ADDRESS:-https://raw.githubusercontent.com}   # (the test's own servers)
copies=${QILIN_COPIES_ADDRESS:-https://cdn.jsdelivr.net/gh}
second=
case $url in
    "$raw"/Qilin1066/*) ;;  # (not this project's own repositories: the other server keeps what it was once asked for)
    "$raw"/*/*/*/*)
        IFS=/ read -r owner name ref path <<< "${url#"$raw"/}"
        second=$copies/$owner/$name@$ref/$path ;;
esac
sum() {
    if command -v sha256sum > /dev/null; then sha256sum < "$1"; else shasum -a 256 < "$1"; fi | cut -d ' ' -f 1
}
trap 'rm -f "$to.partial"' EXIT
try=0
for pause in ${QILIN_FETCH_PAUSES:-5 15 45} last; do
    try=$((try + 1))
    addresses=$url
    [ "$try" -lt 3 ] || addresses="$second $url"
    for address in $addresses; do
        curl -sSfL --connect-timeout 30 --max-time 300 -o "$to.partial" "$address" || continue
        got=$(sum "$to.partial")
        if [ "$got" = "$want" ]; then
            mv -f "$to.partial" "$to"
            exit
        fi
        echo "$address isn't the pinned file: SHA-256 $got" >&2
    done
    [ "$pause" != last ] || break
    echo "can't download $url: again in $pause s" >&2
    sleep "$pause"
done
echo "can't download $url" >&2
exit 1
