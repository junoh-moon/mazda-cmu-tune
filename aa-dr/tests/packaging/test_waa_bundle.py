"""The optional ARM build contributes an ordered payload only when requested."""
import hashlib
from pathlib import Path
import subprocess
import tempfile
import unittest

PACK = Path(__file__).resolve().parents[2] / 'packaging'


class Bundle(unittest.TestCase):
    def test_wireless_inner_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            for name in ('libmx5dr.so', 'libmx5dr-vimtap.so', 'libmx5dr-ldstap.so',
                         'mx5dr-collector', 'mx5dr-guard', 'mx5dr-sha256',
                         'waa/libwaa-jciaapa.so', 'waa/waa-daemon', 'waa/libwaa-aacfix.so',
                         'waa/aac-selftest.sh', 'waa/aac-selftest.aac'):
                p = build / name
                p.parent.mkdir(exist_ok=True)
                p.write_bytes(name.encode())
            out = build / 'bundle'
            r = subprocess.run(['sh', PACK / 'make_bundle.sh', '--shell-only', '--wireless',
                                build / 'libmx5dr.so', out], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            names = ('libwaa-jciaapa.so', 'waa-daemon', 'ap/ap.sh', 'ap/lib.sh', 'libwaa-aacfix.so',
                     'aac-selftest.sh', 'aac-selftest.aac')
            expected = ''.join(hashlib.sha256((out / 'waa' / n).read_bytes()).hexdigest()
                               + '  ' + n + '\n' for n in names)
            self.assertEqual((out / 'waa/payload.sha256').read_text(), expected)
            for name in ('waa_arm.sh', 'start_waa.sh', 'stop_waa.sh', 'waa_export.sh'):
                self.assertTrue((out / name).is_file())


if __name__ == '__main__':
    unittest.main()
