"""The car's hostapd 2.6 reads the files lib.sh writes (stock rootfs under qemu-user).

The stock build prints nothing (no stdout debug) and cannot start a radio under qemu-user, so the
evidence is how far it gets: a file it accepts takes it past the configuration reader to the
nl80211 driver's netlink socket (qemu -strace); a line it refuses ends it before that. A value out
of range and a misspelt key are the controls: they must stop it.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

qemu, stock = sys.argv[1:]
shell = [qemu, "-L", stock, stock + "/bin/busybox", "sh"]
lib = Path(__file__).resolve().parents[1] / "lib.sh"

with tempfile.TemporaryDirectory(prefix="waa-hostapd-") as tmp:
    d = Path(tmp)
    # lib.sh's own writer under the car's ash: the plain file, then the tuned one.
    subprocess.run(shell + ["-c", '. "$1" && s=$2 ssid=AA key=12345678 channel=6 && write_configs plain && '
                            'cp "$s/hostapd.conf" "$s/plain.conf" && write_configs tuned && '
                            'cp "$s/hostapd.conf" "$s/tuned.conf" && arm=b && write_configs tuned && '
                            'cp "$s/hostapd.conf" "$s/tuned-b.conf" && arm=a && channel=1 && write_configs tuned && '
                            'cp "$s/hostapd.conf" "$s/tuned-c1.conf" && write_configs plain && '
                            'cp "$s/hostapd.conf" "$s/plain-c1.conf" && channel=6 && arm=b && write_configs plain',
                            "sh", str(lib), tmp],
                   check=True, timeout=25)
    plain = (d / "plain.conf").read_text()
    tuned = (d / "tuned.conf").read_text()
    tuned_b = (d / "tuned-b.conf").read_text()
    plain_b = (d / "hostapd.conf").read_text()
    # Challenger N1's channel (README "Challenger parts in the AP start"): channel=1 in place of 6, nothing else.
    tuned_c1 = (d / "tuned-c1.conf").read_text()
    plain_c1 = (d / "plain-c1.conf").read_text()
    assert tuned_c1 == tuned.replace("\nchannel=6\n", "\nchannel=1\n") != tuned, tuned_c1
    assert plain_c1 == plain.replace("\nchannel=6\n", "\nchannel=1\n") != plain, plain_c1
    # The U-APSD arm B (README "U-APSD arm"): exactly one line more than A, at the end, on either profile.
    assert tuned_b == tuned + "uapsd_advertisement_enabled=1\n", tuned_b
    assert plain_b == plain + "uapsd_advertisement_enabled=1\n", plain_b
    # The phone's best-effort uplink (its video) gets a 3.008 ms transmit opportunity (94 x 32 us).
    assert tuned.endswith("\nwmm_ac_be_txop_limit=94\n"), tuned

    # Stock hostapd 2.6 defaults and low-ACK handler, verified against the car binary
    # (fw-hy4-20261126/b/REPORT.md). The trial pins the policy on both AP profiles.
    for profile in (plain, tuned, plain_b, tuned_b):
        for line in ("disassoc_low_ack=0", "ap_max_inactivity=300", "skip_inactivity_poll=0"):
            assert profile.splitlines().count(line) == 1, f"missing explicit stock setting: {line}"

    def reaches_driver(text):
        conf = d / "probe.conf"
        conf.write_text(text)
        r = subprocess.run([qemu, "-strace", "-L", stock, stock + "/usr/sbin/hostapd", str(conf)],
                           capture_output=True, text=True, timeout=25)
        return "socket(PF_NETLINK," in r.stdout + r.stderr

    assert reaches_driver(plain), "the stock hostapd refuses the plain file"
    assert reaches_driver(tuned), "the stock hostapd refuses the tuned file"
    assert reaches_driver(tuned_b), "the stock hostapd refuses the tuned file with U-APSD (arm B)"
    assert reaches_driver(plain_b), "the stock hostapd refuses the plain file with U-APSD (arm B)"
    assert reaches_driver(tuned_c1), "the stock hostapd refuses the tuned file on channel 1"
    assert reaches_driver(plain_c1), "the stock hostapd refuses the plain file on channel 1"
    # (no channel control: the parser takes any number, channel=15 too; the channel is checked at the driver)
    assert not reaches_driver(tuned_b.replace("uapsd_advertisement_enabled=1", "uapsd_advertisement_enabeld=1"))
    for bad in ("wmm_ac_be_txop_limit=70000", "wmm_ac_be_txop_limt=94"):
        assert not reaches_driver(tuned.replace("wmm_ac_be_txop_limit=94", bad)), bad
print("PASS stock hostapd 2.6 reads the plain and tuned files, each with the U-APSD line and on channel 1, and refuses a bad wmm_ac or uapsd line")
