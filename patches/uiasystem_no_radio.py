#!/usr/bin/env python3
"""One instruction in /jci/mmui/uia/libjciuiasystem.so (the optional "noradio" item): no radio
auto-play while the unit waits for wired Android Auto.

Stock: when the last audio source is not available (start-up, warm restart), waitForReconnect
starts a timer by source group; when it expires the previous or last broadcast source is activated
in the background, normally FM. The 60 s group is USB_A (14), USB_B (15), CarPlay (18) and
AndroidAuto (19):

    3bff0: e3100933  tst   r0, #0xcc000     ; r0 = 1 << audio source id
    3bff4: 159f0098  ldrne r0, [pc, #152]   ; 60000 ms
    3bff8: 1a000005  bne   <start the timer, then the "Reconnecting" dialog>
    3bffc: ea000001  b     <no timeout: return>

The edit takes bit 19 out of the immediate (tst r0, #0x4c000: imm8 0x33 -> 0x13, same rotation),
so AndroidAuto takes the function's own "no timeout" return, as AM/FM/DAB/SatRadio do in stock: no
timer, no dialog, the source stays the awaited one, and the stock code activates it when it becomes
available. USB and CarPlay keep their timer (CarPlay has availability handling that depends on the
timer running). Not covered: a source that ends without resume (cable pulled while playing) still
goes to the previous source at once, as in stock.

Analysis and the qemu-user runs of the real functions (stock against patched): private/research/
no-radio-autoplay-20261114 and no-radio-autoplay-verify-20261114.

Fail-closed: the input must be the pinned stock file and the result the pinned result.
Usage: uiasystem_no_radio.py <in libjciuiasystem.so> <out libjciuiasystem.so>
"""
import hashlib, sys

OFFSET = 0x3bff0                 # file offset = address (the first LOAD segment maps 0 to 0)
OLD = '330910e3'                 # tst r0, #0xcc000
NEW = '130910e3'                 # tst r0, #0x4c000
STOCK_MD5 = 'cf270e4fdec716e4706211b3b488bf28'   # NA 74.00.324A
NEW_MD5 = '1bfe8cb672e7053e717d06c466700b0f'


def patch(data):
    if hashlib.md5(data).hexdigest() != STOCK_MD5:
        raise SystemExit('not the pinned stock libjciuiasystem.so')
    old, new = bytes.fromhex(OLD), bytes.fromhex(NEW)
    if data[OFFSET:OFFSET + len(old)] != old or data.count(old) != 1:
        raise SystemExit('expected the tst instruction exactly once, at the pinned offset')
    out = data[:OFFSET] + new + data[OFFSET + len(old):]
    if hashlib.md5(out).hexdigest() != NEW_MD5:
        raise SystemExit('result is not the pinned result')
    return out


if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    open(dst, 'wb').write(patch(open(src, 'rb').read()))
    print('no radio auto-play: AndroidAuto leaves the 60 s reconnect group (1 byte)')
