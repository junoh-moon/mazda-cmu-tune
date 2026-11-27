FW_RAM=/var/run/cmutune-radio-fw
radio_pick=/data_persist/cmu-tune/radio/pick
radio_module=/sys/module/wl12xx
radio_report=/tmp/cmutune-radio
@RADIO_RESULT@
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
    for radio_tick in 1 2 3 4; do
        kill -0 "$radio_reader" 2>/dev/null || { wait "$radio_reader"; return; }
        sleep 0.05 || break
    done
    if kill -0 "$radio_reader" 2>/dev/null; then
        kill -KILL "$radio_reader" 2>/dev/null || :
        return 2
    fi
    wait "$radio_reader"
}
radio_reconcile() {
    # enter is in RAM. Only an observed module or a post-insmod reply calls
    # this path. A successful worker already promoted the row to state.
    [ -n "$radio_pid" ] && [ "$radio_rc" != 0 ] && [ -z "$radio_reconciled" ] &&
        [ -f "$FW_RAM/enter.$$" ] || return 0
    radio_reconciled=yes
    # A second name for the fsynced inode retires the interrupted attempt
    # even when renaming prepared fails. Never hold the lock across flash I/O.
    (cd "${radio_pick%/*}" && ln ./prepared ./initializing && fsync .) 9>&- </dev/null >/dev/null 2>&1 &
}
radio_live() {
    # 0 live, 3 free, anything else still pending or unreadable.
    [ -d "$radio_module" ] || return 3
    radio_late=yes
    radio_reconcile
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
    exec "$radio_pick" prepare "$radio_owner" > "reply.$radio_owner"
}
radio_enable() {
    # fd 5 is already open on the verified tmpfs directory. Only this
    # builtin can make the prepared proc link resolve in the helper.
    radio_in_time || return 1
    exec 6<&5
    if radio_in_time && radio_note; then return 0; fi
    exec 6<&-
    return 1
}
radio_finish() {
    [ -e "$FW_RAM/reply.$$" ] || return 0
    if [ "$radio_enabled" = yes ]; then
        # The stock tail has used the pinned RAM file through fd 6. Rename
        # at the same directory inode for later requests and release the fd.
        mv -f "/proc/$$/fd/6/.bytes.$$" "/proc/$$/fd/6/wl128x-fw-4-sr.bin"
    else
        radio_discard
    fi
    rm -f "$FW_RAM/reply.$$" "$FW_RAM/enter.$$"
    rmdir "$FW_RAM" 2>/dev/null || :
}
radio_attempt() {
    radio_work 2>/dev/null &
    radio_pid=$!
    trap 'radio_finish' EXIT
    radio_polls=0
    while kill -0 "$radio_pid" 2>/dev/null && radio_in_time && [ "$radio_polls" -lt 80 ]; do
        sleep 0.2 || break
        radio_polls=$((radio_polls + 1))
    done
    if kill -0 "$radio_pid" 2>/dev/null; then
        kill -KILL "$radio_pid" 2>/dev/null || :
        # An abandoned acquisition may still hold fd 9. Unlock its shared
        # description explicitly. Every later applet already closed fd 9.
        [ -e "$FW_RAM/reply.$$" ] || flock -u 9
        return
    fi
    radio_in_time || return
    wait "$radio_pid"; radio_rc=$?
    if [ "$radio_rc" = 75 ]; then
        radio_line='radio_pick driver=stock reason=busy out=- fw=unknown'
        return
    fi
    IFS= read -r radio_reply 2>/dev/null < "$FW_RAM/reply.$$" || radio_reply=
    radio_live accept || radio_rc=1
    radio_result
    case "$radio_line" in 'radio_pick driver=existing reason=state-unwritable '*) radio_reconcile;; esac
    if ! radio_in_time; then radio_line=; return; fi
    if [ "$radio_trial" = yes ]; then
        if radio_enable 5< "$radio_dir"; then radio_enabled=yes
        else radio_line='radio_pick driver=existing reason=late out=- fw=unknown'; fi
    fi
}
radio_stock() { @STOCK_INSERT@; }
radio_follow() {
    # SM allows 45 s from service start. Leave 10 s for the stock modules
    # and tail; the wireless daemon stops waiting at its own 60 s deadline.
    radio_left=3500; radio_collisions=0
    while :; do
        radio_live; radio_seen=$?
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
radio_lock=/tmp/.mx5dr-mount.lock
radio_owner=$$; radio_paths
radio_pid=; radio_rc=1; radio_reconciled=; radio_late=
radio_enabled=; radio_line=; radio_last=0; radio_started=
exec 6<&-
if radio_clock; then
    radio_start_s=$radio_s; radio_start_cs=$radio_cs; radio_started=yes
fi
radio_live; radio_initial=$?
if [ "$radio_initial" = 0 ]; then
    [ -s "$radio_report" ] || radio_line='radio_pick driver=existing reason=loaded out=- fw=unknown'
else
    if [ "$radio_initial" = 3 ] && [ "$radio_started" = yes ]; then
        if [ ! -e "$radio_lock" ]; then (umask 077; : >> "$radio_lock") 2>/dev/null || :; fi
        if [ -f "$radio_lock" ] && [ ! -L "$radio_lock" ]; then radio_attempt 9>> "$radio_lock"; fi
    fi
    # Stock insmod can wait in the kernel. Give rejected pages back before
    # entering it, even if an abandoned hash still has the inode open.
    if [ "$radio_enabled" != yes ] && [ -f "$FW_RAM/reply.$$" ] && [ -f "$radio_bytes" ]; then
        : > "$radio_bytes"
    fi
    if [ "$radio_enabled" != yes ] && ! radio_follow; then
        radio_line='radio_pick driver=existing reason=init-unavailable out=- fw=unknown'
        radio_note
        exit 1
    fi
fi
[ "$radio_enabled" = yes ] || radio_note
