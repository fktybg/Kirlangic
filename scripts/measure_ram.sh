#!/usr/bin/env bash
set -euo pipefail

URL="${1:-https://tr.wikipedia.org/wiki/Ankara}"
WAIT_SEC="${2:-6}"
READER="./src/kirginc-reader/kirginc-reader"
UI="./src/kirginc/kirginc-ui"
CLI="./src/kirginc/kirginc"

if [[ ! -x "$READER" || ! -x "$UI" ]]; then
    echo "HATA: $READER veya $UI calistirilabilir degil." >&2
    exit 1
fi

LOG_FILE="$(mktemp /tmp/kirlangic_ui.XXXXXX.log)"
UI_PID=""
cleanup() {
    if [[ -n "$UI_PID" ]] && kill -0 "$UI_PID" 2>/dev/null; then
        local cpid
        cpid="$(pgrep -P "$UI_PID" 2>/dev/null || true)"
        kill -TERM "$UI_PID" 2>/dev/null || true
        [[ -n "$cpid" ]] && kill -TERM $cpid 2>/dev/null || true
        for _ in 1 2 3 4 5; do
            kill -0 "$UI_PID" 2>/dev/null || break
            sleep 0.2
        done
        if kill -0 "$UI_PID" 2>/dev/null; then
            kill -KILL "$UI_PID" 2>/dev/null || true
            [[ -n "$cpid" ]] && kill -KILL $cpid 2>/dev/null || true
        fi
        wait "$UI_PID" 2>/dev/null || true
    fi
    rm -f "$LOG_FILE"
}
trap cleanup EXIT INT TERM

print_proc_stats() {
    local label="$1" pid="$2"
    echo "=== $label (PID=$pid) ==="
    if [[ ! -r "/proc/$pid/status" ]]; then
        echo "  /proc/$pid/status okunamiyor."
        return
    fi
    awk '
        /^(Name|VmSize|VmRSS|VmHWM|VmData|VmStk|RssAnon|RssFile|RssShmem|Threads):/ {
            printf "  %-11s %s %s\n", $1, $2, ($3 ? $3 : "")
        }
    ' "/proc/$pid/status"

    if [[ -r "/proc/$pid/smaps_rollup" ]]; then
        awk '
            /^(Rss|Pss|Shared_Clean|Shared_Dirty|Private_Clean|Private_Dirty|Anonymous|Swap|SwapPss):/ {
                v[$1] = $2
            }
            END {
                uss = v["Private_Clean:"] + v["Private_Dirty:"]
                sh  = v["Shared_Clean:"]  + v["Shared_Dirty:"]
                printf "  [smaps_rollup]\n"
                printf "    Rss=%d kB | Pss=%d kB | USS=%d kB | Shared=%d kB | Anon=%d kB | SwapPss=%d kB\n",
                       v["Rss:"], v["Pss:"], uss, sh, v["Anonymous:"], v["SwapPss:"]
            }
        ' "/proc/$pid/smaps_rollup"
    else
        echo "  [smaps_rollup okunamadi]"
    fi

    if [[ -r "/proc/$pid/maps" ]]; then
        echo "  [Ozel bolgeler: memfd / SYSV / heap / stack]"
        awk '
            function hex2dec(s,    i, c, v, n) {
                s = tolower(s); n = 0
                for (i = 1; i <= length(s); i++) {
                    c = substr(s, i, 1)
                    v = index("0123456789abcdef", c) - 1
                    if (v < 0) return -1
                    n = n * 16 + v
                }
                return n
            }
            /^[0-9a-f]+-[0-9a-f]+/ && ($0 ~ /memfd:|SYSV|\[heap\]|\[stack\]/) {
                split($1, a, "-")
                sz = (hex2dec(a[2]) - hex2dec(a[1])) / 1024
                name = ($6 != "" ? $6 : "(isimsiz)")
                printf "    %7.0f kB  %s  %s\n", sz, $2, name
            }
        ' "/proc/$pid/maps" | head -n 12
    fi
}

print_top_smaps() {
    local label="$1" pid="$2"
    [[ -r "/proc/$pid/smaps" ]] || return 0
    echo "--- $label: En buyuk 12 bellek bolgesi (PSS kB) ---"
    awk '
        /^[0-9a-f]+-[0-9a-f]+/ { cur = ($6 != "" ? $6 : "[anon]") }
        /^Pss:/           { pss[cur] += $2 }
        /^Rss:/           { rss[cur] += $2 }
        /^Private_Dirty:/ { pd[cur]  += $2 }
        /^Private_Clean:/ { pc[cur]  += $2 }
        END {
            for (k in pss) {
                if (rss[k] > 0)
                    printf "%8d %8d %8d  %s\n", pss[k], rss[k], pd[k] + pc[k], k
            }
        }
    ' "/proc/$pid/smaps" | sort -rn | head -n 12 | awk '
        BEGIN { printf "    %8s %8s %8s  %s\n", "PSS_kB", "RSS_kB", "USS_kB", "BOLGE" }
              { printf "    %8s %8s %8s  %s\n", $1, $2, $3, $4 }
    '
}

print_memfd_sizes() {
    local label="$1" pid="$2"
    [[ -d "/proc/$pid/fd" ]] || return 0
    local found=0 target sz
    for fd in "/proc/$pid/fd"/*; do
        target="$(readlink "$fd" 2>/dev/null || true)"
        if [[ "$target" == *memfd:* ]]; then
            sz="$(stat -L --format='%s' "$fd" 2>/dev/null || echo '?')"
            echo "  $label fd=$(basename "$fd") -> $target (${sz} bayt)"
            found=1
        fi
    done
    [[ "$found" -eq 0 ]] && echo "  $label: acik memfd yok"
}

echo ">>> 1) Disk ve bolum boyutlari"
ls -lh "$READER" "$UI" "$CLI" 2>/dev/null | awk '{printf "  %6s  %s\n", $5, $9}'
size "$READER" "$UI" 2>/dev/null || true

echo ""
echo ">>> 2) Canli GUI olcumu: $URL (${WAIT_SEC}s)"
"$UI" "$READER" "$URL" >"$LOG_FILE" 2>&1 &
UI_PID=$!

sleep 1
if ! kill -0 "$UI_PID" 2>/dev/null; then
    echo "HATA: kirginc-ui erken kapandi:"
    cat "$LOG_FILE"
    exit 1
fi

REM=$(( WAIT_SEC > 1 ? WAIT_SEC - 1 : 1 ))
sleep "$REM"

if ! kill -0 "$UI_PID" 2>/dev/null; then
    echo "HATA: kirginc-ui olcum sirasinda kapandi:"
    cat "$LOG_FILE"
    exit 1
fi

READER_PID="$(pgrep -P "$UI_PID" | head -n 1 || true)"
if [[ -z "$READER_PID" ]]; then
    echo "HATA: kirginc-reader alt sureci bulunamadi (UI_PID=$UI_PID)."
    cat "$LOG_FILE"
    exit 1
fi

echo "  UI_PID=$UI_PID | READER_PID=$READER_PID"
if [[ -s "$LOG_FILE" ]]; then
    echo "  [UI log]"
    sed 's/^/    /' "$LOG_FILE" | head -n 20
fi
echo ""
print_proc_stats "kirginc-ui" "$UI_PID"
echo ""
print_proc_stats "kirginc-reader" "$READER_PID"
echo ""

echo "=== TOPLAM (UI + Reader) ==="
if [[ -r "/proc/$UI_PID/smaps_rollup" && -r "/proc/$READER_PID/smaps_rollup" ]]; then
    awk '
        FNR == 1 { f++ }
        /^Rss:/           { rss[f] = $2 }
        /^Pss:/           { pss[f] = $2 }
        /^Private_Clean:/ { pc[f]  = $2 }
        /^Private_Dirty:/ { pd[f]  = $2 }
        /^Anonymous:/     { an[f]  = $2 }
        END {
            u1 = pc[1] + pd[1]; u2 = pc[2] + pd[2]
            printf "  kirginc-ui     : RSS=%6d kB (%.2f MiB) | PSS=%6d kB (%.2f MiB) | USS=%6d kB (%.2f MiB) | Anon=%6d kB\n",
                   rss[1], rss[1]/1024, pss[1], pss[1]/1024, u1, u1/1024, an[1]
            printf "  kirginc-reader : RSS=%6d kB (%.2f MiB) | PSS=%6d kB (%.2f MiB) | USS=%6d kB (%.2f MiB) | Anon=%6d kB\n",
                   rss[2], rss[2]/1024, pss[2], pss[2]/1024, u2, u2/1024, an[2]
            tr = rss[1] + rss[2]; tp = pss[1] + pss[2]; tu = u1 + u2; ta = an[1] + an[2]
            printf "  TOPLAM         : RSS=%6d kB (%.2f MiB) | PSS=%6d kB (%.2f MiB) | USS=%6d kB (%.2f MiB) | Anon=%6d kB\n",
                   tr, tr/1024, tp, tp/1024, tu, tu/1024, ta
        }
    ' "/proc/$UI_PID/smaps_rollup" "/proc/$READER_PID/smaps_rollup"
fi

echo ""
echo "--- Acik memfd boyutlari ---"
print_memfd_sizes "ui" "$UI_PID"
print_memfd_sizes "reader" "$READER_PID"

echo ""
print_top_smaps "kirginc-ui" "$UI_PID"
echo ""
print_top_smaps "kirginc-reader" "$READER_PID"

if command -v xrestop >/dev/null 2>&1; then
    echo ""
    echo ">>> 3) X sunucu tarafi (xrestop)"
    xrestop -b -m 1 2>/dev/null | grep -A6 -i "kirlangic\|kirginc" || echo "  (xrestop eslesme yok)"
fi

if [[ -x "$CLI" ]]; then
    echo ""
    echo ">>> 4) Arayuzsuz karsilastirma (yalnizca $CLI + reader zirve RSS)"
    if command -v /usr/bin/time >/dev/null 2>&1; then
        timeout 15 /usr/bin/time -f "  max_rss=%M kB | sure=%e s" "$CLI" "$READER" "$URL" >/dev/null || true
    else
        echo "  (/usr/bin/time yok; 'sudo apt install time' ile peak RSS olculebilir)"
    fi
fi

echo ""
echo "Olcum bitti; kirginc-ui kapatiliyor."
