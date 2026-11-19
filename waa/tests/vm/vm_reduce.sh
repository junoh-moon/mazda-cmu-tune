#!/bin/sh
# VM-only (called by the VM rendering of the installed autostart, right before the normal SM launch):
# reduce the configuration the boot chain selected to the VM's service graph (vm_reduce.awk).
# A guard-staged trial (/tmp/mx5dr-trial-XXXXXX/sm.conf) is rewritten IN PLACE, so SM's argv, the
# launcher's argv check and the guard's confirm see exactly the product's path. Any other selection
# (the stock /jci/sm/sm.conf) is reduced into /tmp/waa-vm/sm.conf. Prints the path SM must use.
# The selected bytes are kept in /tmp/waa-vm/selected.conf for the evidence.
f=$1
cp "$f" /tmp/waa-vm/selected.conf || exit 1
echo "$f" > /tmp/waa-vm/selected.path
awk -v ref=/waa/sm.conf -f /waa/vm_reduce.awk "$f" > /tmp/waa-vm/reduced.conf || exit 1
# Diagnostic boots only (/waa/diag/vm_peers.so present): append the VM peer stand-ins (README, V2) AFTER
# the product's own jciAAPA preload list, so jciAAPA reaches the init path that activates the shim.
if [ -f /waa/diag/vm_peers.so ] && grep -q 'env_name="LD_PRELOAD"' /tmp/waa-vm/reduced.conf; then
    awk '/<service[ \t][^>]*name="jciAAPA"/ {a=1} a && /env_name="LD_PRELOAD"/ {sub(/env_value="[^"]*/, "&:/waa/diag/vm_peers.so"); n++}
         a && /<\/service>/ {a=0} {print} END {exit n != 1}' /tmp/waa-vm/reduced.conf > /tmp/waa-vm/reduced.diag &&
        mv /tmp/waa-vm/reduced.diag /tmp/waa-vm/reduced.conf || exit 1
fi
case "$f" in
    /tmp/mx5dr-trial-??????/sm.conf) cat /tmp/waa-vm/reduced.conf > "$f" || exit 1; echo "$f";;
    *) cp /tmp/waa-vm/reduced.conf /tmp/waa-vm/sm.conf || exit 1; echo /tmp/waa-vm/sm.conf;;
esac
