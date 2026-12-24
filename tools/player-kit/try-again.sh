#!/bin/bash
# Runs a command that downloads (a configure, Gradle), and again after a pause where it failed for the network or the
# server's sake: up to three times. Any other failure ends it at once.
#   try-again.sh <command> [arguments...]
# TRY_AGAIN_PAUSE: the first pause's seconds (default 20; the next is three times as long).
set -uo pipefail
[ $# -gt 0 ] || { echo "usage: $0 <command> [arguments...]" >&2; exit 2; }
said=$(mktemp)
trap 'rm -f "$said"' EXIT
pause=${TRY_AGAIN_PAUSE:-20}
for try in 1 2 3; do
    "$@" 2>&1 | tee "$said"
    code=${PIPESTATUS[0]}
    [ "$code" -ne 0 ] || exit 0
    grep -qiE 'HTTP response code|status code (from server: )?(429|5[0-9][0-9])|error: (429|5[0-9][0-9])|timed out|timeout was reached|could ?n.t (resolve|connect)|unable to access|failed to connect|connection (reset|refused)|early EOF|temporary failure|UnknownHostException|SocketException|SocketTimeoutException|SSLHandshakeException' "$said" || exit "$code"
    [ "$try" -lt 3 ] || break
    echo "try-again: a download failed; again in $pause seconds ($try of 3)" >&2
    sleep "$pause"
    pause=$((pause * 3))
done
exit "$code"
