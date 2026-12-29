#!/bin/sh
# cmu-tune boot entry, started in the background by /jci/scripts/stage_1.sh (first SM stage).
# 1) Probation: after "phase1 on", every boot counts up until the profiler confirms that the
#    main UI came up. Two unconfirmed boots in a row -> at the start of the third boot, phase 1
#    is rolled back to the original files (takes effect on the following boot). No reboot is
#    triggered here; a false alarm therefore never restarts the unit while driving.
#    If the rollback cannot restore every service file, probation stays and the next boot
#    tries again.
# 2) Then the profiler runs (confirmation while a probation is armed, snapshot); the Meters daemon starts first.
#    Both on core 1 (below).
ROOT=${CMUTUNE_ROOT:-}
BASE=$ROOT/data_persist/cmu-tune
HERE=$BASE
. "$BASE/lib.sh"

rollback() {
    rec=$BASE/logs/rollback-$(cat "$BASE/bootcount" 2>/dev/null).txt
    (
        item_off phase1
        console_off || echo 'WARN: syslog console line left quiet'
        for it in menus cache meters xmvoice noradio cpidle camwarn logquiet usbquiet uiprobe aafade radio btfast; do   # optional items (car/menu OPTIONAL)
            # btfast needs the stock settings service, which starts after stage_1.sh (sm.conf): wait
            # for it, last and with / read-only again. No answer or no confirmed flush: it stays mixed,
            # the rollback incomplete, and the next boot retries.
            if [ "$it" = btfast ] && [ "$(item_state btfast)" = mixed ]; then
                finish_mounts; setting_wait "${CMUTUNE_SETTING_WAIT:-90}"
            fi
            case "$(opt_state "$it")" in   # off too: clears records an interrupted run left
                on|mixed|off) item_off "$it" || echo "WARN: $it not all original ($(item_state "$it"))";;
            esac
        done
        [ "$(item_state meters)" != off ] || meters_stop
        # done only when the services and every CMU-owned optional file are original again
        # (an optional file another tool changed is not ours to restore)
        opt_left=
        for it in menus cache meters xmvoice noradio cpidle camwarn logquiet usbquiet uiprobe aafade radio btfast; do
            case "$(opt_state "$it")" in on|mixed) opt_left="$opt_left $it";; esac
        done
        console=$(console_state)
        if [ "$(item_state phase1)" = off ] && [ -z "$opt_left" ] && [ "$console" != on ]; then
            echo stock > "$BASE/state"; rm -f "$BASE/probation" "$BASE/installed-version"; echo 'result=restored'
        else
            echo "result=incomplete state=$(item_state phase1) optional_left=${opt_left# } console=$console (retried next boot)"
        fi
        finish_mounts || echo 'WARN: root stays writable until the next restart'
    ) > "$rec" 2>&1
    echo "reason=$1" >> "$rec"
    sync
}

if [ -f "$BASE/probation" ]; then
    c=$(cat "$BASE/probation"); case "$c" in ''|*[!0-9]*) c=0;; esac
    c=$((c + 1)); echo "$c" > "$BASE/probation"; sync
    if [ "$c" -ge 3 ]; then
        rollback "two boots without UI confirmation"
    fi
fi

mkdir -p "$BASE/logs" 2>/dev/null; meters_recover >> "$BASE/logs/meters.txt" 2>&1

# From here on core 1 (CPU 1 only): stage_1.sh starts us at nice 19 inside a stock service that runs
# on core 0, which the boot keeps almost fully busy (1.5 % idle from 11 to 67 s in the drive of
# 2026-11-24; core 1 38 % idle). The profiler below keeps nice 19; the Meters daemon sets its own
# priority back to normal. Its only client, the browser, runs on core 1 too (stock sm.conf). A
# failure leaves everything where it was.
taskset -p 0x02 $$ >/dev/null 2>&1 || :

# 3) Meters data daemon (only while its Applications link is ours; car only). It sleeps until the
#    dashboard page connects; a second copy cannot bind the port and ends at once.
if [ -z "$ROOT" ] && [ -x "$BASE/meters/cmumetersd" ] && [ "$(item_state meters)" = on ]; then
    "$BASE/meters/cmumetersd" </dev/null >/dev/null 2>&1 &
fi

exec "$BASE/profiler.sh"
