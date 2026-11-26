FW_SLOT=/var/run/cmutune-radio-fw
radio_pick=/data_persist/cmu-tune/radio/pick
radio_module=/sys/module/wl12xx
radio_report=/tmp/cmutune-radio
@RADIO_RESULT@
radio_clock() {
    IFS=' .' read -r radio_s radio_cs _ < /proc/uptime || return 1
    case "$radio_s" in ''|*[!0-9]*) return 1;; esac
    case "$radio_cs" in [0-9][0-9]) radio_cs=$((1$radio_cs - 100));; *) return 1;; esac
}
radio_in_time() {
    radio_clock || return 1
    radio_elapsed=$(((radio_s - radio_start_s) * 100 + radio_cs - radio_start_cs))
    # Reserve two polls and a tmpfs operation before the 18 s decision bound.
    [ "$radio_elapsed" -ge 0 ] && [ "$radio_elapsed" -lt "$((18 * 100 - 50))" ]
}
radio_live() {
    radio_state=
    IFS= read -r radio_state 2>/dev/null < "$radio_module/initstate" && [ "$radio_state" = live ]
}
radio_poll() {
    # Independent open descriptions keep the reader at offset zero. Unlink
    # before starting any worker; nothing needs revoking after a deadline.
    rm -f "$FW_SLOT/proposal" || return
    "$radio_pick" prepare 9>&- 1>&8 8>&- 7<&- 2>/dev/null &
    radio_pid=$!
    radio_rc=1
    while kill -0 "$radio_pid" 2>/dev/null && radio_in_time; do sleep 0.2 || break; done
    if ! kill -0 "$radio_pid" 2>/dev/null && radio_in_time; then
        wait "$radio_pid"; radio_rc=$?
        IFS= read -r radio_reply <&7 || radio_reply=
        radio_live || radio_rc=1
        radio_result
    else
        kill -KILL "$radio_pid" 2>/dev/null || :
    fi
}
radio_attempt() {
    if ! flock -n 9; then
        radio_line='radio_pick driver=stock reason=busy out=- fw=unknown'
        return
    fi
    (umask 077; mkdir "$FW_SLOT") || return
    radio_poll 8> "$FW_SLOT/proposal" 7< "$FW_SLOT/proposal"
}
radio_images=${radio_pick%/*}/images
radio_lock=/tmp/.mx5dr-mount.lock
radio_line=
if radio_live; then
    [ -s "$radio_report" ] || radio_line='radio_pick driver=existing reason=loaded out=- fw=unknown'
else
    if [ ! -d "$radio_module" ] && radio_clock; then
        radio_start_s=$radio_s; radio_start_cs=$radio_cs
        if [ ! -e "$radio_lock" ]; then (umask 077; : >> "$radio_lock") 2>/dev/null || :; fi
        if [ -f "$radio_lock" ] && [ ! -L "$radio_lock" ]; then radio_attempt 9>> "$radio_lock"; fi
    fi
    if radio_live; then
        case "$radio_line" in 'radio_pick driver=diag '*) ;; *)
            radio_line='radio_pick driver=existing reason=late out=- fw=unknown';; esac
    else
        # Only this shell can publish. Withholding its link revokes the trial
        # even if every cleanup fails or an abandoned helper returns later.
        if [ ! -d "$radio_module" ]; then
            if ! @STOCK_INSERT@; then
                radio_line='radio_pick driver=existing reason=late out=- fw=unknown'
            fi
        fi
        if ! radio_live; then
            radio_line='radio_pick driver=existing reason=init-unavailable out=- fw=unknown'
            radio_note
            exit 1
        fi
    fi
fi
radio_note
