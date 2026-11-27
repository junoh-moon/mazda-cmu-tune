#!/bin/sh
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
ALLOW_REMOUNT=1
[ -z "$ROOT" ] || ALLOW_REMOUNT=0
for arg in "$@"; do case "$arg" in --remount) ALLOW_REMOUNT=1;; --no-remount) ALLOW_REMOUNT=0;; *) fail "Unknown option $arg";; esac; done
[ -z "$ROOT" ] || [ "$ALLOW_REMOUNT" = 0 ] || fail 'No remounts permitted for fixtures'
# Menu 4 also recovers an interrupted install or uninstall (power loss): an
# install lock no live run owns is removed (reclaim_stale_lock proves that
# with the kernel mount lock), and the pending transaction marker is removed
# at the end like after every removal. Stock files are never restored or
# deleted here; owned blocks and tokens are removed exactly as below.
validate_persist
mount_rw "$persist"
reclaim_stale_lock
prepare_storage
repair=${MX5DR_REPAIR:-}
pending_remove=no
# Touch INSTALL uses repair mode to recover either kind of transaction.
# A pending REMOVE still owns the trial cleanup and the wireless choice.
case "$(cat "$BASE/pending" 2>/dev/null)" in
    'remove: '*) repair=0; pending_remove=yes;;
esac
mount_rw "$ROOT/jci/sm"
mount_rw "$ROOT/usr/bin"
# A running wireless trial is stopped first (menu/mount lock held, before any
# policy change or the guard lock): stop_waa publishes daemon.stop and joins
# the daemon's exit. A timeout defers the removal and leaves everything in
# place.
if [ -e "$persist/waa" ] || [ -L "$persist/waa" ]; then
    waa_stop_capture --menu-locked || fail 'Wireless stop incomplete: removal deferred, the installed product and its policy are kept, nothing changed. Retry menu 4.'
fi
# The owner's wireless setting goes first, through the guard (under its lock,
# checked); unresolved stops menu 4 before anything else changes. The touch
# screen's repair of an interrupted update (menu 4, then 1: MX5DR_REPAIR=1)
# keeps it, as an update does (round 8 S2); an explicit REMOVE does not.
if [ "$repair" = 1 ]; then waa_update_disarm; else waa_disarm; fi ||
    fail 'Cannot revoke the pending wireless AA authorization (the guard is busy or storage failed); nothing changed. Try again.'
rm -f "$BASE/guard/arm" "$BASE/guard/persist" "$BASE/guard/waa-prepare"
# The product loaded in this boot keeps running until the reboot (menu 5): ask
# its worker to stop replacing (it drops to observe-only within a second) so
# that choosing 4 and then driving does not leave tunnel replacement active.
# Best effort; menu 1 and the guard clear the marker.
if [ -d "$BASE/logs" ] && [ ! -L "$BASE/logs" ] && [ ! -e "$BASE/logs/capture.stop" ] && [ ! -L "$BASE/logs/capture.stop" ]; then
    mkdir "$BASE/logs/capture.stop" 2>/dev/null || :
fi
# Every owner switch (menus 7-13, the removed diagnostic marker diag) and the
# garage heading chain token files: a later menu 1 starts from the defaults
# and no heading stored before the removal is carried after it. A directory
# of such a name is not a marker file and is left for menu 6.
for name in $OWNER_MARKERS; do
    if [ -d "$BASE/$name" ] && [ ! -L "$BASE/$name" ]; then
        echo "Warning: cannot remove the $name marker; menu 6 removes it."
    else
        remove_entry "$BASE/$name" || echo "Warning: cannot remove the $name marker; menu 6 removes it."
    fi
done
for name in $G3_TOKEN_FILES; do
    if [ -d "$BASE/logs/$name" ] && [ ! -L "$BASE/logs/$name" ]; then
        echo "Warning: cannot remove logs/$name; menu 6 removes it."
    else
        remove_entry "$BASE/logs/$name" || echo "Warning: cannot remove logs/$name; menu 6 removes it."
    fi
done
# The phone IMU Bluetooth configuration copy: bds copies it to /tmp only at
# its start, so removing it now changes nothing in this boot; later boots
# never select a trial (stock bds arguments).
remove_bt_config || echo 'Warning: cannot remove the Bluetooth configuration copy; menu 6 removes it.'
# Optional wireless AA: the authorization (above) and the candidate. The XML
# and the payload stay, like the libraries: a running wireless boot may still
# use them (bds rereads the XML when it restarts); menu 6 deletes them.
remove_waa || echo 'Warning: cannot remove the wireless AA candidate; menu 6 removes it.'
sync
file=$ROOT/usr/bin/autostart
regular "$file"
autostart_before=$(hash "$file")
cp -p "$file" "$file.mx5dr-remove.$$"
awk -v action=remove -f "$HERE/edit_autostart.awk" "$file" > "$file.mx5dr-remove.$$" || fail 'Unsupported autostart; arm removed, inspect manually'
sh -n "$file.mx5dr-remove.$$" || fail 'Invalid autostart shell'
TARGETS=''
# Recovery is allowed after firmware changes: removal has no firmware gate.
# Inspect both pinned files, removing exact owned tokens in jciAAPA/jciVBS/jciLDS.
for name in sm.conf sm_WCP.conf; do
    file=$ROOT/jci/sm/$name
    [ -e "$file" ] || continue
    regular "$file"
    before=$(hash "$file")
    edit_to "$file" "$file.mx5dr-remove.$$" remove
    [ "$(hash "$file")" = "$before" ] || fail 'Concurrent service configuration edit'
    printf '%s\n' "$before" > "$BASE/$name.remove-before"
    TARGETS="$TARGETS $name"
done
MODE=OFF; set_config
# Make the staged contents durable before replacing any OEM directory entry.
sync
for name in $TARGETS; do
    file=$ROOT/jci/sm/$name
    before=$(cat "$BASE/$name.remove-before")
    [ "$(hash "$file")" = "$before" ] || fail 'Concurrent service configuration edit'
    if [ "$(hash "$file.mx5dr-remove.$$")" = "$before" ]; then
        rm -f "$file.mx5dr-remove.$$"
    else
        mv -f "$file.mx5dr-remove.$$" "$file"
    fi
    rm -f "$BASE/$name.remove-before"
done
[ "$(hash "$ROOT/usr/bin/autostart")" = "$autostart_before" ] || fail 'Concurrent autostart edit'
if [ "$(hash "$ROOT/usr/bin/autostart.mx5dr-remove.$$")" = "$autostart_before" ]; then
    rm -f "$ROOT/usr/bin/autostart.mx5dr-remove.$$"
else
    mv -f "$ROOT/usr/bin/autostart.mx5dr-remove.$$" "$ROOT/usr/bin/autostart"
fi
# Commit only after all checks and replacements that can abort REMOVE.
# Repair retains the installed trial across the following INSTALL.
if [ "$repair" = 1 ]; then
    rm -f "$BASE/pending" "$BASE/installed.txt" || fail 'Cannot commit repair'
else
    # Keep INSTALL fenced until the trial cleanup is durable.
    [ "$pending_remove" = yes ] || printf '%s\n' 'remove: wireless trial cleanup' > "$BASE/pending" ||
        fail 'Cannot record REMOVE. Retry menu 4.'
    sync
    rm -f "$BASE/installed.txt" || fail 'Cannot commit REMOVE. Retry menu 4.'
    sync
    rm -f "$persist/waa/radio-arm" \
        "$persist/waa/radio-arm-retired" "$persist/waa/.radio-arm-retired.new" \
        "$persist/waa/.radio-arm.new" "$persist/cmu-tune/radio/want" ||
        fail 'Cannot clear the wireless trial during REMOVE. Retry menu 4.'
    sync
    rm -f "$BASE/pending" || fail 'Cannot clear pending REMOVE. Retry menu 4.'
fi
sync
# The owner's TURN OFF (guard/waa-owner-off) goes with REMOVE, after
# installed.txt: cut before, the car is still installed and off stays off; a
# later INSTALL of a removed car is a fresh one and turns wireless on. The
# touch screen's repair keeps it, as it keeps the setting.
if [ "$repair" != 1 ]; then
    waa_owner_off_clear || echo 'Warning: cannot remove the wireless AA choice; the next INSTALL removes it.'
fi
[ "$STALE_LOCK_RECLAIMED" = no ] || echo 'Recovered an interrupted run: choose 5, or 1 to install again.'
echo 'Removed owned one-boot autostart blocks, the persistent enablement, the owner switches and mx5dr preload tokens; OFF config staged. No restart/kill. Library/logs/backups retained for mapped-code lifetime and diagnosis. After a CMU reboot (menu 5), menu 6 deletes them all.'
