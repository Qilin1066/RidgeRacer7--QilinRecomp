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
    grep -qiE 'HTTP response code|status code[^0-9]{0,40}(429|5[0-9][0-9])|error: (429|5[0-9][0-9])|too many requests|service unavailable|timed? ?out|timeout was reached|could ?n.t (resolve|connect)|could not (resolve|connect|get|head) |can.t download|unable to access|failed to (connect|clone)|connection (was )?(reset|refused|closed)|unexpected disconnect|early EOF|temporary failure|IO exception while downloading|UnknownHostException|SocketException|SocketTimeoutException|SSLHandshakeException' "$said" || break
    [ "$try" -lt 3 ] || break
    echo "try-again: a download failed; again in $pause seconds ($try of 3)" >&2
    sleep "$pause"
    pause=$((pause * 3))
done
# (Where the output is thrown away, as sdkmanager's is, the reason is still shown.)
[ ! /dev/stdout -ef /dev/null ] || tail -n 20 "$said" >&2
exit "$code"
