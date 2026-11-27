#!/usr/bin/env python3
"""Two patched images of the car's Wi-Fi chip firmware (item radio), made ON THE CAR from its own
/lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin (7.3.10.0.142) by car/lib.sh bin_edit; recipes from these rows
(tools/make_recipes.py: fw-tim.bin; ARM_WITH_PSI=1 also generates fw-psi.bin). Only recipe bytes are shipped.

The image is a big-endian record count, then records of (load address, size, data). Record 0 loads at address 0
and its data starts at file offset 0xc, so an address A of the first 0x2f43c bytes is file offset A + 0xc
(tim: address 0x19318 -> offset 0x19324; psi: address 0xde5c -> offset 0xde68; tests/wl128x_fw_test.py derives
both from the records of the stock file).

- tim: the beacon update leaves the stations in the traffic indication while the coexistence gate (bits 11-12
  of the firmware's gate word) is set; stock leaves the bitmap empty then, though frames wait for a sleeping phone.
- psi: the receive path's test of the power-management bit always takes the "awake" way: a data or null frame
  with PM=1 is received exactly as one with PM=0 (the station stays awake and eligible, nothing is held for it).
  A phone that has really left the channel then misses frames; they are retried and lost instead of held.
  Not the four bytes at 0xde62 (the sleep bit only): the station then still drops out of the awake map and is
  neither served nor announced, worse than stock (a negative case of tests/wl128x_fw_test.py).
Each is one arm the wireless daemon may ask for (radio/want); the selector (car/radio-pick) loads one per boot.
"""
import os

STOCK_MD5 = '033a38e798f903769f281f516d932c20'
IMAGES = {   # name: (edits (file offset, old hex, new hex), result md5)
    'tim': ([(0x19324, '012858d009a80222', '09a90e8058b902e0')], 'fd45b29828aa190ec4f71f8b60a16c71'),
    'psi': ([(0xde68, '80f0ca80', '00f0cab8')], 'bb705395618f99b2496bc090a64c1f1a'),
}


def release_images():
    return IMAGES if os.environ.get('ARM_WITH_PSI') == '1' else {'tim': IMAGES['tim']}
