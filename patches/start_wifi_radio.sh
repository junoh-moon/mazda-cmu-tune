FW_RAM=/var/run/cmutune-radio-fw
radio_pick=/data_persist/cmu-tune/radio/pick
radio_module=/sys/module/wl12xx
radio_report=/tmp/cmutune-radio
radio_boot_id=/proc/sys/kernel/random/boot_id
@RADIO_RESULT@
radio_cpu1() {
    # Linux prints aggregate, cpu0, cpu1 first on the CMU. Open once per edge.
    {
        read -r radio_skip && read -r radio_skip &&
            read -r radio_core radio_u radio_n radio_k radio_idle radio_io radio_irq radio_soft radio_steal radio_skip
    } 2>/dev/null < /proc/stat || return 1
    [ "$radio_core" = cpu1 ] || return 1
    # Boot counters fit eight decimal digits each. Keep their sum in 32 bits
    # and omit guest/guest_nice, which Linux already counted in user/nice.
    for radio_count in "$radio_u" "$radio_n" "$radio_k" "$radio_idle" "$radio_io" "$radio_irq" "$radio_soft" "$radio_steal"; do
        case "$radio_count" in ''|*[!0-9]*|0?*|?????????*) return 1;; esac
    done
    radio_busy=$((radio_u + radio_n + radio_k + radio_irq + radio_soft + radio_steal))
}
radio_clock() {
    IFS=' .' read -r radio_s radio_cs _ < /proc/uptime || return 1
    case "$radio_s" in ''|*[!0-9]*) return 1;; esac
    case "$radio_cs" in [0-9][0-9]) radio_cs=$((1$radio_cs - 100));; *) return 1;; esac
}
radio_elapsed_time() {
    radio_clock || return 1
    radio_elapsed=$(((radio_s - radio_start_s) * 100 + radio_cs - radio_start_cs))
    [ "$radio_elapsed" -ge "$radio_last" ] || return 1
    radio_last=$radio_elapsed
}
radio_in_time() {
    radio_elapsed_time && [ "$radio_elapsed" -lt 1750 ]
}
radio_sys_live() {
    IFS= read -r radio_state 2>/dev/null < "$radio_module/initstate" || return 2
    [ "$radio_state" = live ]
}
radio_proc_live() {
    # /proc/modules has the same kernel state when the sysfs read is stuck.
    while read -r module size refs deps state rest; do
        [ "$module" != wl12xx ] || { [ "$state" = Live ]; return; }
    done < /proc/modules
    return 2
}
radio_probe() {
    "$1" 9>&- &
    radio_reader=$!
    # The answer is usually there within a few ms: look after 10 ms first.
    # The whole wait stays 0.2 s.
    for radio_tick in 0.01 0.04 0.05 0.05 0.05; do
        kill -0 "$radio_reader" 2>/dev/null || { wait "$radio_reader"; return; }
        sleep "$radio_tick" || break
    done
    if kill -0 "$radio_reader" 2>/dev/null; then
        kill -KILL "$radio_reader" 2>/dev/null || :
        return 2
    fi
    wait "$radio_reader"
}
radio_live() {
    # 0 live, 3 free, anything else still pending or unreadable.
    [ -d "$radio_module" ] || return 3
    radio_late=yes
    radio_probe radio_sys_live; radio_status=$?
    if [ "$radio_status" = 2 ] && [ "${1:-}" != accept ]; then
        radio_probe radio_proc_live; radio_status=$?
        if [ "$radio_status" = 2 ] && [ ! -d "$radio_module" ]; then return 3; fi
    fi
    return "$radio_status"
}
radio_work() {
    # Acquire on the original shell's open file description. Nothing that
    # touches flash inherits it, including the selector executable itself.
    flock -n 9 || return 75
    exec 9>&-
    umask 077
    mkdir "$FW_RAM" && cd "$FW_RAM" || return 1
    exec > "reply.$radio_owner"
    [ -x "$radio_pick" ] && cd "${radio_pick%/*}" || return 1
    # A released selector only knows the core commit. This precheck can veto
    # an attempt. The selector still checks the complete record and both pins.
    if [ ! -f ./state ] || [ -L ./state ] ||
       ! { IFS= read -r header && IFS= read -r last && IFS= read -r debt && IFS= read -r retired; } < ./state; then
        printf '%s\n' '- radio_pick driver=stock reason=state-unreadable out=- fw=unknown'
        return 1
    fi
    if [ "$retired" = retired=- ] && [ "$debt" != out=0 ]; then
        confirmed=
        if [ "$debt" = out=2 ] && [ -f ./confirm ] && [ ! -L ./confirm ]; then
            IFS= read -r confirmed < ./confirm || confirmed=
        fi
        if [ "$debt" = out=1 ] || { [ "$debt" = out=2 ] && [ "$confirmed" = "$last" ]; }; then
            IFS= read -r boot < "$radio_boot_id" || boot=
            if radio_must_recover "${last#boot=}" "$boot"; then
                printf '%s\n' "- radio_pick driver=stock reason=start-incomplete out=${debt#out=} fw=unknown"
                return 1
            fi
        fi
    fi
    exec "$radio_pick" prepare "$radio_owner" "$radio_start_s"
}
radio_finish() {
    case "$radio_line" in
        'radio_pick driver=diag reason=armed '*)
            # SM consumes the stock ready flag after this shell exits. Sample it
            # here, then keep the optional flash write off the stock thread.
            if [ -f "${FW_RAM%/*}/start_wifi_ready" ] &&
               IFS= read -r boot < "$radio_boot_id" && radio_uuid "$boot"; then
                (
                    umask 077
                    cd "${radio_pick%/*}" && [ -f ./state ] && [ ! -L ./state ] &&
                        { IFS= read -r header && IFS= read -r last; } < ./state &&
                        [ "$last" = "boot=$boot" ] && radio_store_ready "$last"
                ) </dev/null >/dev/null 2>&1 &
            fi;;
    esac
    rm -f "$FW_RAM.wake.$$"
    [ -e "$FW_RAM/reply.$$" ] || return 0
    rm -f "$FW_RAM/reply.$$" "$FW_RAM/enter.$$"
    rmdir "$FW_RAM" 2>/dev/null || :
}
radio_attempt() {
    # Move the first deadline sample next to the fork. Reuse it on poll zero.
    radio_in_time || return
    radio_spawn=$radio_elapsed
    radio_work 2>/dev/null &
    radio_pid=$!
    # The worker inherits the only remaining FIFO writer. A stuck descendant
    # may keep it open, so charge the full four-second timeout even on EOF.
    exec 6>&-
    radio_polls=0; radio_pause=0.2
    while kill -0 "$radio_pid" 2>/dev/null && { [ "$radio_polls" = 0 ] || radio_in_time; } && [ "$radio_polls" -lt 80 ]; do
        if [ "$radio_polls" = 0 ] && [ "$radio_elapsed" -le 1350 ]; then
            IFS= read -r -t 4 radio_unused <&5 || :
            radio_polls=20
            # EOF can precede ash observing SIGCHLD. Split the next 200 ms
            # tick once so an exiting worker can be reaped after just 20 ms.
            if kill -0 "$radio_pid" 2>/dev/null; then
                radio_in_time || break
                radio_fifo=$radio_elapsed
                sleep 0.02 || break
                radio_pause=0.18
            fi
        else
            sleep "$radio_pause" || break
            radio_polls=$((radio_polls + 1))
            radio_pause=0.2
        fi
    done
    if kill -0 "$radio_pid" 2>/dev/null; then
        kill -KILL "$radio_pid" 2>/dev/null || :
        # An abandoned acquisition may still hold fd 9. Unlock its shared
        # description explicitly. Every later applet already closed fd 9.
        [ -e "$FW_RAM/reply.$$" ] || flock -u 9
        return
    fi
    radio_in_time || return
    radio_done=$radio_elapsed
    radio_wake=$radio_done
    wait "$radio_pid"; radio_rc=$?
    if [ "$radio_rc" = 75 ]; then
        radio_line='radio_pick driver=stock reason=busy out=- fw=unknown'
        return
    fi
    IFS= read -r radio_reply 2>/dev/null < "$FW_RAM/reply.$$" || radio_reply=
    radio_live accept; radio_accept=$?
    [ "$radio_accept" = 0 ] || radio_rc=1
    radio_result
    if ! radio_in_time; then radio_line=; fi
}
radio_stock() { @STOCK_INSERT@; }
radio_follow() {
    # SM allows 45 s from service start. Leave 10 s for the stock modules
    # and tail; the wireless daemon stops waiting at its own 60 s deadline.
    radio_left=3500; radio_collisions=0
    while :; do
        # This shell has just read live for the worker's verdict. A loaded
        # module is never unloaded: no second reader for the same answer.
        if [ "$radio_accept" = 0 ]; then radio_seen=0; radio_accept=
        else
            radio_live; radio_seen=$?
            # A pending name may settle during this last probe. Date the
            # result after the read; the reused verdict was already dated.
            case "$radio_seen:$radio_late:$radio_started" in
                0:yes:yes|3:yes:yes) radio_elapsed_time || return 1;;
            esac
        fi
        if [ "$radio_late" = yes ] && [ "${radio_elapsed:-0}" -gt 3500 ]; then return 1; fi
        case "$radio_seen" in
            0)
                case "$radio_line" in 'radio_pick driver=diag '*) ;; *)
                    radio_line='radio_pick driver=existing reason=late out=- fw=unknown';; esac
                return 0;;
            3)
                if [ "$radio_collisions" -lt 2 ]; then
                    if radio_stock; then
                        # Successful stock insmod returns after kernel init.
                        [ "$radio_late" != yes ] || radio_line='radio_pick driver=stock reason=late out=- fw=unknown'
                        [ -n "$radio_line" ] || radio_line='radio_pick driver=stock reason=selector-unavailable out=- fw=unknown'
                        return 0
                    fi
                    # The kernel can reject a duplicate before sysfs appears.
                    # Sample again even at the last tick: it may be live or free.
                    radio_late=yes
                    radio_collisions=$((radio_collisions + 1))
                    continue
                fi
                # Two failed stock inserts with no diagnostic worker in insmod.
                [ -f "$FW_RAM/enter.$$" ] || return 1;;
        esac
        [ "$radio_started" = yes ] && radio_elapsed_time || return 1
        radio_remaining=$((3500 - radio_elapsed))
        [ "$radio_left" -le "$radio_remaining" ] || radio_left=$radio_remaining
        [ "$radio_left" -gt 0 ] || return 1
        if [ "$radio_left" -ge 100 ]; then
            sleep 1 || return 1
            radio_left=$((radio_left - 100))
        else
            case "$radio_left" in ?) sleep "0.0$radio_left";; *) sleep "0.$radio_left";; esac || return 1
            radio_left=0
        fi
        radio_collisions=0
    done
}
# Decode the optional three clock readings in the worker reply's first word.
# All are milliseconds since the launcher's entry second. Trust only ordered
# marks between fork and reap. A legacy digest has no marks.
radio_mark() {
    radio_tick=-
    case "$1" in ''|*[!0-9]*|0?*|??????*) return;; esac
    radio_value=$(($1 / 10 - radio_start_cs))
    if [ "$radio_value" -ge "$radio_floor" ] && [ "$radio_value" -le "$radio_done" ]; then
        radio_tick=$radio_value; radio_floor=$radio_value
    fi
}
radio_publish() {
    [ -n "$radio_line" ] || return 0
    radio_path_ms=-; radio_post=-
    radio_head=-; radio_tail=-; radio_delay=-
    case "${radio_reply%% *}" in */*/*)
        if [ -n "$radio_done" ]; then
            radio_marks=${radio_reply%% *}; radio_floor=$radio_spawn
            radio_mark "${radio_marks%%/*}"
            [ "$radio_tick" = - ] || radio_head=$((radio_tick - radio_spawn))
            radio_marks=${radio_marks#*/}
            radio_mark "${radio_marks%%/*}"; radio_step=$radio_tick
            radio_mark "${radio_marks#*/}"
            if [ "$radio_tick" != - ]; then
                [ "$radio_step" = - ] || radio_tail=$((radio_tick - radio_step))
                # A timeout can precede the reply during the short reap sleep.
                if [ -n "$radio_fifo" ] && [ "$radio_fifo" -ge "$radio_tick" ]; then radio_wake=$radio_fifo; fi
                radio_delay=$((radio_wake - radio_tick))
            fi
        fi;;
    esac
    radio_ticks=-
    if [ -n "$radio_begin_busy" ] && radio_cpu1; then
        radio_busy=$((radio_busy - radio_begin_busy))
        radio_io=$((radio_io - radio_begin_io))
        radio_idle=$((radio_idle - radio_begin_idle))
        case "$radio_busy/$radio_io/$radio_idle" in
            *-*) ;; # A regressed counter, including Linux iowait.
            *) if [ "$radio_busy" -le 99999 ] && [ "$radio_io" -le 99999 ] && [ "$radio_idle" -le 99999 ]; then
                   radio_ticks="$radio_busy/$radio_io/$radio_idle"
               fi;;
        esac
    fi
    if [ "$radio_started" = yes ] && radio_elapsed_time; then
        if [ -n "$radio_wake" ]; then
            radio_post=$((radio_elapsed - radio_wake))
            [ "$radio_post" -le 99999 ] || radio_post=max
        fi
        if [ "$radio_elapsed" -gt 99999 ]; then radio_path_ms=999999
        else radio_path_ms=$((radio_elapsed * 10)); fi
    fi
    radio_line="$radio_line path_ms=$radio_path_ms cs=${radio_spawn:--}/$radio_head/$radio_tail/$radio_delay/$radio_post cpu1=$radio_ticks"
    radio_note
}
radio_lock=/tmp/.mx5dr-mount.lock
radio_owner=$$
radio_pid=; radio_rc=1; radio_late=
radio_line=; radio_last=0; radio_started=; radio_accept=
radio_spawn=; radio_done=; radio_wake=; radio_fifo=; radio_reply=
if radio_clock; then
    radio_start_s=$radio_s; radio_start_cs=$radio_cs; radio_started=yes
fi
radio_begin_busy=
if radio_cpu1; then
    radio_begin_busy=$radio_busy; radio_begin_io=$radio_io; radio_begin_idle=$radio_idle
fi
radio_live; radio_initial=$?
if [ "$radio_initial" = 0 ]; then
    [ -s "$radio_report" ] || radio_line='radio_pick driver=existing reason=loaded out=- fw=unknown'
else
    if [ "$radio_initial" = 3 ] && [ "$radio_started" = yes ]; then
        if [ ! -e "$radio_lock" ]; then (umask 077; : >> "$radio_lock") 2>/dev/null || :; fi
        if [ -f "$radio_lock" ] && [ ! -L "$radio_lock" ]; then
            if mkfifo -m 600 "$FW_RAM.wake.$$" 2>/dev/null; then
                trap 'radio_finish' EXIT
                radio_attempt 6<> "$FW_RAM.wake.$$" 5< "$FW_RAM.wake.$$" 9>> "$radio_lock"
            else
                radio_line='radio_pick driver=stock reason=selector-unavailable out=- fw=unknown'
            fi
        fi
    fi
    if ! radio_follow; then
        radio_line='radio_pick driver=existing reason=init-unavailable out=- fw=unknown'
        radio_publish
        exit 1
    fi
fi
radio_publish
