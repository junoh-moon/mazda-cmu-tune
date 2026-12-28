"""NA 74.00.324A native GUI: omit only the localized reverse caution image.

NatG_GetImageDetails zeroes 108 bytes before comparing the image ID with
0x4e. Redirect that BEQ from the banner copy to its common exit (ARM PC+8).
NatG_Redraw_Widget_Handler at 0x5b68 tests path[0] and advances if empty.
"""
from hashlib import md5
from pathlib import Path
import sys

STOCK_MD5 = '324262edf3c8c6d6e4f2531af4032690'
NEW_MD5 = 'c475542039598b5c0b9c598414577fe4'
OFFSET = 0x4bf0
EDITS = [(OFFSET, '02', 'a0')]


def patch(data):
    if len(data) != 107007 or data[OFFSET:OFFSET+4] != bytes.fromhex('0200000a') or md5(data).hexdigest() != STOCK_MD5:
        raise ValueError('not the stock NA 74.00.324A svcjcinativegui.so')
    result = data[:OFFSET] + b'\xa0' + data[OFFSET+1:]
    if md5(result).hexdigest() != NEW_MD5:
        raise ValueError('unexpected camwarn result')
    return result


if __name__ == '__main__':
    Path(sys.argv[2]).write_bytes(patch(Path(sys.argv[1]).read_bytes()))
