#!/bin/sh
# aac-selftest.sh: this unit's AAC decoder self-test (SPEC.md "Interface"; README.md "Self-test").
#   sh aac-selftest.sh <clip file> <private tmpfs dir>
# Decodes the clip (aac-selftest.aac: 3 s of a 1 kHz AAC-LC 48 kHz stereo tone as ADTS frames) through the chain the
# adapter's own decode path uses (waa/aacfix/aacfix.c "own"): aacparse ! beepdec ! audioresample ! 48 kHz/16/2, into a
# file in the private directory, with a private registry of exactly the four plugins it needs (the stock registry is
# never read or written, no other plugin is loaded), at nice 19, killed after 15 s (its own watchdog: the result does
# not depend on a timeout applet). Prints ONE line and exits 0 on pass, 1 on fail:
#   pass ms=<wall ms> bytes=<decoded PCM bytes>
#   fail why=<eos|error|short|timeout|missing> ms=<wall ms>
# Pass: "Got EOS" and no "ERROR:" from gst-launch, and at least 518400 decoded bytes (90 % of 3 s at 48000 Hz x 4 bytes).
# Everything it creates in the directory is removed again (the directory itself only when it made it).
# Test seams (the gate only): GST_LAUNCH, the gst-launch program; GST_PLUGIN_DIR, the stock plugin directory.
clip=$1
dir=$2
launch=${GST_LAUNCH:-/usr/bin/gst-launch-0.10}
plugins=${GST_PLUGIN_DIR:-/usr/lib/gstreamer-0.10}
now_ms() { read -r up _ < /proc/uptime; echo "${up%.*}${up#*.}0"; }
t0=$(now_ms)
result() { # <0|1> <line>
    t1=$(now_ms)
    rm -f "$dir/plugins/"*.so "$dir/registry.bin" "$dir/pcm.raw" "$dir/out.txt"
    rmdir "$dir/plugins" 2>/dev/null
    [ "$made" = 1 ] && rmdir "$dir" 2>/dev/null
    echo "$2 ms=$((t1 - t0))${3:+ $3}"
    exit "$1"
}
made=0
[ -d "$dir" ] || { mkdir -p "$dir" && made=1; } || { echo "fail why=missing ms=0"; exit 1; }
mkdir -p "$dir/plugins" || result 1 "fail why=missing"
[ -f "$clip" ] && [ -x "$launch" ] || result 1 "fail why=missing"
for p in libgstcoreelements libgstaudioparsers libgstaudioresample libmfw_gst_beep; do
    [ -f "$plugins/$p.so" ] || result 1 "fail why=missing"
    ln -sf "$plugins/$p.so" "$dir/plugins/$p.so" || result 1 "fail why=missing"
done
GST_PLUGIN_SYSTEM_PATH="$dir/plugins" GST_PLUGIN_PATH= GST_REGISTRY="$dir/registry.bin" HOME="$dir" \
LD_LIBRARY_PATH=/usr/lib/imx-mm/audio-codec:/usr/lib/imx-mm/parser:/usr/lib:/lib \
    nice -n 19 "$launch" --gst-disable-registry-fork filesrc location="$clip" ! aacparse ! beepdec ! audioresample ! \
    'audio/x-raw-int,rate=48000,width=16,depth=16,channels=2,signed=true,endianness=1234' ! \
    filesink location="$dir/pcm.raw" > "$dir/out.txt" 2>&1 &
pid=$!
while kill -0 "$pid" 2>/dev/null; do
    if [ $(($(now_ms) - t0)) -ge 15000 ]; then # 15 s from the start, by the clock (not by counting sleeps)
        kill -9 "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
        result 1 "fail why=timeout"
    fi
    usleep 100000
done
wait "$pid" 2>/dev/null
bytes=0
[ -f "$dir/pcm.raw" ] && bytes=$(wc -c < "$dir/pcm.raw")
grep -q "ERROR:" "$dir/out.txt" && result 1 "fail why=error"
grep -q "Got EOS" "$dir/out.txt" || result 1 "fail why=eos"
[ "$bytes" -ge 518400 ] || result 1 "fail why=short"
result 0 "pass" "bytes=$bytes"
