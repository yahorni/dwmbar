#!/usr/bin/env dash
set -e

cache=/tmp/cpubarscache
[ -r "$cache" ] || : > "$cache"

case "${BLOCK_BUTTON:-}" in
    2) setsid -f "$TERMINAL" -e htop ;;
    3) notify-send "🖥 CPU load module" "Each bar represents one CPU core" ;;
    6) "$TERMINAL" -e "$EDITOR" "$0" ;;
esac

cores() {
    while read -r cpu user nice system idle _; do
        case "$cpu" in cpu[0-9]*) echo "${cpu#cpu} $((user + nice + system + idle)) $idle" ;; esac
    done < /proc/stat
}

printf '🖥 '
cores | while read -r id total idle; do
    set -- $(grep "^$id " "$cache" || true)
    dt=$((total - ${2:-0}))
    di=$((idle - ${3:-0}))
    level=0
    if [ "$dt" -gt 0 ]; then level=$(( (dt - di) * 6 / dt )); fi
    # ▄ and █ don't align (8.5px vs 9px advance in Liberation Sans)
    case "$level" in
        0) printf '▁' ;;
        1) printf '▂' ;;
        2) printf '▃' ;;
        3) printf '▅' ;;
        4) printf '▆' ;;
        *) printf '▇' ;;
    esac
done
printf '\n'
cores > "$cache"
