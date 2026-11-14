#!/usr/bin/env python3
"""Two instructions in /jci/carplay/blmjcicarplay.so (the optional "cpidle" item): the CarPlay
service stops waking about 4000 times a second while no iPhone is connected.

The service must keep running on this car (other services wait for it; without it the Bluetooth
911-assist service crashes into a board reset), but nobody uses CarPlay here. Its IntervalThread
loop (run() @0xcd5f4) waits for each deadline with usleep(1000) + clock_gettime, and four such
threads start with the service (AudioManager timeout check every 1 ms, device-manager timeout
check every 10 ms, the service-manager ping and the GPS fetch every 1000 ms): about 5.8 % of one
core for nothing (estimated cause; the boot record's CPU time for the service will tell).

    cd79c: e3a00ffa  mov r0, #1000      ; usleep argument            -> e3a00b0a  mov r0, #10240
    698e8: e3a01001  mov r1, #1         ; AudioManager check, begin(1) -> e3a0100a  mov r1, #10

Every job keeps its period (the loop catches up on missed deadlines one tick at a time) and every
timeout keeps its duration (they compare the clock, they do not count ticks); they fire up to
about 14 ms later, and stopping a thread takes up to about 10 ms instead of 1 ms. No audio, video
or touch path runs on these threads. Analysis and the qemu-user runs of the real run() (stock
against patched: ticks, wake-ups and system calls per second): private/research/
tuning-carplay-20261114 and tuning-carplay-verify-20261114.

Fail-closed: the input must be the pinned stock file and the result the pinned result.
Usage: carplay_idle_wait.py <in blmjcicarplay.so> <out blmjcicarplay.so>
"""
import hashlib, sys

EDITS = [  # (file offset = address, old bytes, new bytes); ascending
    (0x698e8, '0110a0e3', '0a10a0e3'),   # AudioManager::Init: begin(1) -> begin(10)
    (0xcd79c, 'fa0fa0e3', '0a0ba0e3'),   # IntervalThread::run: usleep(1000) -> usleep(10240)
]
STOCK_MD5 = '0a4e3a67de3d6499a4d537c66bf30ff9'   # NA 74.00.324A
NEW_MD5 = 'f56ea9758088724a02c0c993eac6df0b'


def patch(data):
    if hashlib.md5(data).hexdigest() != STOCK_MD5:
        raise SystemExit('not the pinned stock blmjcicarplay.so')
    out = bytearray(data)
    for off, old, new in EDITS:
        old, new = bytes.fromhex(old), bytes.fromhex(new)
        if data[off:off + len(old)] != old:
            raise SystemExit(f'expected {old.hex()} at {off:#x}')
        out[off:off + len(old)] = new
    if hashlib.md5(out).hexdigest() != NEW_MD5:
        raise SystemExit('result is not the pinned result')
    return bytes(out)


if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    open(dst, 'wb').write(patch(open(src, 'rb').read()))
    print('CarPlay idle wait: usleep 1000 -> 10240 us, AudioManager check 1 -> 10 ms (3 bytes)')
