"""Check the NA 74.00.324A image selector and the host oracle during packaging."""
from hashlib import md5
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'patches'))
import camwarn

stock = Path(sys.argv[1]).read_bytes()
assert len(stock) == 107007 and md5(stock).hexdigest() == '324262edf3c8c6d6e4f2531af4032690'
assert stock[0x4bec:0x4bfc].hex() == '4e0053e30200000a500053e31100000a'
assert int.from_bytes(stock[0x4f34:0x4f38], 'little') == 0x10818
# nm: imageDetailsCautionBanner, 0x1440 bytes, 47 localized records + empty sentinel.
for i in range(48):
    start = 0x10818 + 108 * i
    path = stock[start + 8:start + 108].split(b'\0')[0]
    assert (path.startswith(b'/jci/nativegui/images/SafetyText_') and path.endswith(b'.png')) if i < 47 else not path
patched = camwarn.patch(stock)
assert patched == stock[:0x4bf0] + b'\xa0' + stock[0x4bf1:]
assert md5(patched).hexdigest() == 'c475542039598b5c0b9c598414577fe4'
for bad in (stock[:-1], stock[:0x4bf0] + b'\0' + stock[0x4bf1:], stock[:-1] + bytes([stock[-1] ^ 1]), patched):
    try:
        camwarn.patch(bad)
    except ValueError:
        continue
    raise AssertionError('camwarn accepted an unknown library')
print('camwarn: localized banner table, branch, hashes and refusals passed')
