# Shared build-flags handling for Linux, macOS and iOS package checks.
# The launcher splits each flag before replacing $kit and $game.
smoke_flag_value() (
    LC_ALL=C awk -v key="$1" -v bom="$(printf '\357\273\277')" '
        NR == 1 && substr($0, 1, 3) == bom { $0 = substr($0, 4) }
        {
            sub(/^[ \t\r]+/, "")
            sub(/[ \t\r]+$/, "")
            if (substr($0, 1, 1) == "#") next
            equals = index($0, "=")
            if (equals <= 1) next
            name = substr($0, 1, equals - 1)
            sub(/[ \t\r]+$/, "", name)
            if (name != key) next
            value = substr($0, equals + 1)
            sub(/^[ \t\r]+/, "", value)
            found = 1
        }
        END { if (!found) exit 1; print value }
    ' < "$2"
)

smoke_expand_flag() (
    remaining=$1 result=
    while [ "${remaining#*'$'}" != "$remaining" ]; do
        result=$result${remaining%%'$'*}
        remaining=${remaining#*'$'}
        case $remaining in
            kit*) result=$result$2; remaining=${remaining#kit} ;;
            game*) result=$result$3; remaining=${remaining#game} ;;
            *) result=$result'$' ;;
        esac
    done
    printf '%s' "$result$remaining"
)

# Prefix and suffix flags surround the literal compiler arguments.
smoke_build() (
    flag_kit=$1 flag_game=$2 before=$3 after=$4 compiler=$5 driver=$6
    shift 6
    original=$#
    # Use the launcher's separators rather than inheriting the caller's IFS.
    IFS=" $(printf '\t\r')
"
    set -f
    # shellcheck disable=SC2086
    for word in $before; do
        expanded=$(smoke_expand_flag "$word" "$flag_kit" "$flag_game" && printf '.') || return
        set -- "$@" "${expanded%.}"
    done
    while [ "$original" -gt 0 ]; do
        word=$1
        shift
        set -- "$@" "$word"
        original=$((original - 1))
    done
    # shellcheck disable=SC2086
    for word in $after; do
        expanded=$(smoke_expand_flag "$word" "$flag_kit" "$flag_game" && printf '.') || return
        set -- "$@" "${expanded%.}"
    done
    if [ -n "$driver" ]; then set -- "$driver" "$@"; fi
    "$compiler" "$@"
)
