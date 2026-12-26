"""Accelerated CMU-shaped ten-hour capture and crash points on the real writer."""
import collections
import hashlib
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time
import unittest

FIXTURE = Path(sys.argv.pop()).resolve()

# These only exist in a synthetic proc tree. Keep the real fixture PID free
# for the daemon alias, even on a pod where Linux allocates the car's PID.
LINUX_PID_LIMIT = 4194304


def body(snapshot):
    """Snapshot bytes without the clock anchor row, which changes per write."""
    return re.sub(rb"\nclock mono_ms=-?\d+ realtime_ms=-?\d+ boottime_ms=-?\d+\n", b"\n", snapshot)


def finished(path, data):
    """A stock log segment as the keeper may take it: last written seconds ago.
    The stock log daemon writes a segment under its final name while it is
    still compressing (adv7 opus-a F2, codex-a 1)."""
    path.write_bytes(data)
    old = time.time() - 10
    os.utime(path, (old, old))
    # ... and committed: the stock daemon advances count.bin (its next number,
    # four bytes little endian) only after the compressor succeeded.
    count = path.parent / "count.bin"
    n = int(path.name[4:8]) + 1
    if not count.exists() or int.from_bytes(count.read_bytes(), "little") < n:
        count.write_bytes(n.to_bytes(4, "little"))


class Storage(unittest.TestCase):
    SEG = 2496 * 1024  # storage.c LOG_SEGMENT (test_one_segment_holds_ten_hours_at_the_limit)
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.env = dict(os.environ, WAA_PROC=str(self.root / "proc"),
                        WAA_WLAN_SYS=str(self.root / "wlan"), WAA_DIR=str(self.root / "shim"),
                        WAA_AP_RUN=str(self.root / "ap"), WAA_OEM_KEEP=str(self.root / "oem-keep"),
                        WAA_AAC_DIR=str(self.root / "aac"))

    def run_fixture(self, action, value="-", cut=None, rc=None):
        env = self.env.copy()
        if cut:
            env["CUT"] = cut
        got = subprocess.run([FIXTURE, action, value], cwd=self.root, env=env).returncode
        self.assertEqual(got, rc if rc is not None else -signal.SIGKILL if cut else 0)

    def test_dns_survives_exhausted_credit_and_preserves_every_other_row(self):
        fill = [f"radio fill={i} ".ljust(300, "x") for i in range(150)]
        tail = ["!detail cpu sample=minute", "finish reason=disconnected", "!final disconnected"]
        expected = self.rows_at(fill + tail)
        (self.root / "daemon.log").unlink()
        dns = ["dns_monitor udp=1", "dns n=2 names=map.naver.com naver=2 session=1",
               "dns n=0 names=- naver=0 session=1 end=1"]
        actual = self.rows_at(["!dns " + dns[0], *fill, *["!dns " + r for r in dns[1:]], *tail])
        self.assertEqual([r for r in actual if r.startswith("dns")], dns)
        self.assertEqual([r for r in actual if not r.startswith("dns")], expected)

    def test_failed_append_preserves_writer_results_and_receipts(self):
        # short_credit starts empty. This refusal must remain reportable after a failed receipt.
        commands = ["short_path 1 video_short missed", "bca seed", "+60000", "bca refill", "!no-space"]
        for row in ("video_start wanted", "!detail cpu wanted", "stall_path wanted",
                    "short_path 2 video_short wanted", "!short_final", "!stall_final"):
            commands.extend((row, "!written"))
        commands.extend(("!final exit", "!space", "bca recovered", "!short_final", "!written"))
        result = subprocess.run([FIXTURE, "rows", "-"], input="\n".join(commands) + "\n",
                                text=True, capture_output=True, cwd=self.root, env=self.env, check=True)
        self.assertEqual(result.stdout.splitlines(), ["0"] * 6 + ["1"],
                         "writer reported publication during ENOSPC or lost its pending receipt")
        log = (self.root / "daemon.log").read_text()
        self.assertNotIn("wanted", log)
        self.assertIn("log_rate_limited dropped=1 bulk=1", log)
        self.assertIn("short_overflow n=2", log)

    def test_short_append_preserves_the_next_row(self):
        commands = "bca before\n!short-write\nbca partial\n!written\nbca after\n!written\n"
        result = subprocess.run([FIXTURE, "rows", "-"], input=commands, text=True, capture_output=True,
                                cwd=self.root, env=self.env, check=True)
        self.assertEqual(result.stdout.splitlines(), ["0", "1"])
        rows = (self.root / "daemon.log").read_text().splitlines()
        self.assertTrue(any(re.fullmatch(r"\d+ log_rate_limited dropped=1 bulk=0", r) for r in rows),
                        "next receipt glued to short append")
        self.assertRegex(rows[-1], r"^\d+ bca after$")

    def test_two_boots_and_snapshot_publication(self):
        snap = self.root / "volatile.snap"
        older = self.root / "volatile.snap.1"
        self.run_fixture("snapshot", "new")
        new = body(snap.read_bytes())
        self.assertTrue(new.endswith(b"[end]\n"))
        for cut in ("partial", "before-sync", "after-sync", "before-rename", "after-rename",
                    "before-dir-sync", "after-dir-sync"):
            self.run_fixture("snapshot", "old")
            old = body(snap.read_bytes())
            self.run_fixture("snapshot", "new", cut)
            self.assertIn(body(snap.read_bytes()), (old, new), cut)
        self.run_fixture("snapshot", "new")
        inode = snap.stat().st_ino
        self.run_fixture("snapshot", "new")
        self.assertEqual(snap.stat().st_ino, inode, "unchanged snapshot was rewritten")
        self.run_fixture("rotate", "fixture-boot")
        self.assertFalse(older.exists())
        self.run_fixture("rotate", "next-boot", "after-rename")
        self.assertEqual(body(older.read_bytes()), new)
        self.run_fixture("rotate", "next-boot")
        self.assertEqual(body(older.read_bytes()), new)

    def test_snapshot_carries_filtered_oem_and_kernel_tails(self):
        # adv1 C3: the stock hostapd's own lines exist only in the OEM log and
        # the radio driver's only in the kernel ring.
        key, phone = "0123456789abcdef0123456789abcdef", "6a:11:22:33:44:55"
        filler = "00:00:01.000 GUI_SCHEDMAINT[204] Info (x.c:1 f) " + "z" * 60 + "\n"
        oem = self.root / "running_log"
        oem.write_text(
            "partial line from the previous segment\n"
            f"00:00:02.000 hostapd[900] Info (: ) wlan0: STA {phone} IEEE 802.11: associated\n"
            "00:00:02.100 BDS[1494] Info (bds.c:1 f) serialPort AA Wireless connected\n"
            f"00:00:02.200 hostapd[900] Info (: ) wpa_passphrase={key}\n"
            "00:16:02.300 BCA[2210] Info (bca.c:16 f) unrelated state change\n"
            "00:16:03.000 kernel[] Error (: ) [ 1423.898182] hub 2-0:1.0: hub_events state 7\n"
            "00:16:03.100 kernel[] Info (: ) [ 1424.000000] wlcore: down\n"
            + filler * 9000
            + "00:00:59.000 BLM_AAPA[777] Info (a.c:1 f) newest projection line\n")
        self.assertGreater(oem.stat().st_size, 512 * 1024)
        klog = self.root / "klog"
        klog.write_text("<6>[   12.300000] wlcore: firmware booted\n"
                        "<3>[   13.000000] hub 2-0:1.0: hub_events state 7\n"
                        f"<4>[   14.000000] cfg80211: deauth from {phone.upper()}\n")
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(klog))
        self.run_fixture("snapshot", "incident")
        snap = (self.root / "volatile.snap").read_text()
        oem_part = snap[snap.index("[oem]\n"):snap.index("[kernel]\n")]
        kernel_part = snap[snap.index("[kernel]\n"):snap.index("[decisions]\n")]
        self.assertRegex(snap, r"\nclock mono_ms=\d+ realtime_ms=\d+ boottime_ms=\d+\n")
        self.assertIn("hostapd[900] Info IEEE 802.11: associated", oem_part)
        self.assertIn("AA Wireless connected", oem_part)
        self.assertIn("00:00:59.000 BLM_AAPA[777]", oem_part)
        self.assertIn("wlcore: down", oem_part)
        self.assertIn("matched_lines=4 redacted_lines=1", oem_part)
        for absent in ("GUI_SCHEDMAINT", "unrelated state", "partial line", "hub_events", key):
            self.assertNotIn(absent, snap)
        self.assertIn("wlcore: firmware booted", kernel_part)
        self.assertIn("cfg80211: deauth", kernel_part)
        self.assertNotIn("hub_events", kernel_part)
        self.assertNotIn(phone, snap.lower())
        # A dense log stays inside the section budget and keeps the newest lines.
        oem.write_text("".join(f"00:00:{i % 60:02}.000 BLM_AAPA[777] Info (a.c:1 f) line {i}\n"
                               for i in range(20000)))
        self.run_fixture("snapshot", "dense")
        snap = (self.root / "volatile.snap").read_text()
        oem_part = snap[snap.index("[oem]\n"):snap.index("[kernel]\n")]
        oem_rows, _, _ = oem_part.removeprefix("[oem]\n").rpartition("matched_lines=")
        self.assertLessEqual(len(oem_rows.encode()), 16 * 1024)
        self.assertTrue(oem_rows.endswith("00:00:19.000 BLM_AAPA[777] Info (a.c:1 f)\n"))
        self.assertLessEqual(len(snap.encode()), 65536)

    def test_oem_filter_keeps_receiver_and_status_drops_private_text(self):
        # adv2 opus-a N1 / fable-b N2: an allowlist by zone AND content. The
        # corpus has the LINE SHAPES of the owner's exported running logs; every
        # value (numbers, names, addresses, SSIDs) is invented.
        key = "0123456789abcdef0123456789abcdef"
        keep = [  # (line, what must appear in the snapshot)
            ("00:24:33.306 Std[] Info (: ) INF::AAP_SESSION::612::Session state changed to 3",
             "state=3"),
            ("00:24:33.310 Std[] Info (: ) ERR::TRANS_USB_ACC::88::Read failed rc -5", "Read failed rc=-5"),
            ("00:24:33.320 Std[] Info (: ) INF::CC_IFACE::201::Control channel open", "Control channel open"),
            ("00:32:38.010 BCA[2210] Info (bca_dbus_interface.c:1367 BCA_SendSignal_ConnectionStatusResp) "
             "Service Id :16  Connection Status :3  Device Id :1", "service=16 status=3"),
            ("00:32:38.011 BCA[2210] Info (bca_hmi_response.c:61 BCA_sendConnectionStatusResp) Received Service "
             "ID : 1, Device ID: 1, Connection status: 2, l_storeIndexToUpdateFirst: 1", "service=1 status=2"),
            ("00:32:37.893 BCA[2210] Info (bca_logger.c:293 BCA_DispDbg) Handsfree                       "
             "|CONNECTED     |NONE               ||   1    |    1  |", "Handsfree CONNECTED"),
            ("00:32:39.000 BDS[1494] Info (bds_devicemanager.c:2042 BDS_DeviceManager_Event) Service connected "
             "for device: 0a:1b:2c:3d:4e:5f, status: Success", "status: Success"),
            ("00:32:39.100 BDS[1494] Info (bds_dbusinterface.c:900 BDS_DbusInterface_Event) Sent:41 "
             "<BDS_SIGOUT_DISCONNECTED>", "BDS_SIGOUT_DISCONNECTED"),
            ("00:32:39.200 BLUEGO[1494] Info (bluego.c:1201 BLUEGO_ServiceConnectEx) pRemoteDevice->addr"
             "[a:1b:2c:3:4e:5f]", "ServiceConnect"),
            ("00:32:39.300 BLUEGO[1494] Info (bluego.c:980 BLUEGO_ServiceCreate) service=BLUEGO_SERVICE_SERIAL_PORT",
             "BLUEGO_SERVICE_SERIAL_PORT"),
            ("00:32:40.000 BLM_AAPA[777] Info (AapConnectionManager.cpp:300 ReceiveSessionStatus) session connected",
             "ReceiveSessionStatus"),
            ("00:32:40.100 kernel[] Info (: ) [ 1424.000000] wlcore: firmware booted", "wlcore: firmware booted"),
            # The audio manager's method label is not a device name (the name words below still are).
            ("00:32:40.200 AUDIO_MGR[300] Info (am.cpp:10 notify) methodName: audioActive, args: FIXTURE,false",
             "methodName: audioActive"),
        ]
        drop = [
            "00:24:33.400 Std[] Info (: ) INF::AP::[CORE-MAZ] [0x1a] enter pushGstBuf_to_appsrc",
            "00:32:38.020 BCA[2210] Info (bca_dbus_interface.c:1367 BCA_SendSignal_ConnectionStatusResp) "
            "Service Id :2  Connection Status :2  Device Id :1",
            "00:32:38.030 BCA[2210] Info (bca_logger.c:293 BCA_DispDbg) Wireless iAP            |DISCONNECTED  |NONE",
            "00:32:38.040 BDS[1494] Info (bds_devicemanager.c:3010 BDS_DeviceManager_EntryLogInfo)   name: Fixture "
            "Phone, linkKey: 0x1F2E3D4C5B6A79881F2E3D4C5B6A7988",
            "00:32:38.050 BDS[1494] Info (bds_pimclient.c:500 stateImporting) Phonebook import completed",
            "00:32:38.060 BLUEGO[1494] Info (atp.c:257 AT_TEncode) ATPRINT SEND: AT+CLCC",
            "00:32:38.070 BLUEGO[1494] Info (hf_util.c:226 HfParseRfcommData) ATPRINT RECEIVE: +CLIP: "
            "\"+15550001111\",145,,,\"Fixture Caller\"",
            "00:32:38.080 BLUEGO[1494] Info (bluego.c:700 BLUEGO_PimRefresh) service=BLUEGO_SERVICE_PIM",
            "00:32:38.090 BLM_NMS[600] Info (nms.c:10 scan) scan result SSID: FixtureHome bssid 0a:0b:0c:0d:0e:0f",
            "00:32:38.100 BLM_AAPA[777] Info (AapConnectionManager.cpp:301 ReceiveSessionStatus) "
            "DeviceName[Fixture Phone] is connected.",
            "00:32:38.110 kernel[] Error (: ) [ 1423.898182] hub 2-0:1.0: hub_events state 7",
            "00:32:38.120 GUI_SCHEDMAINT[204] Info (x.c:1 f) unrelated",
        ]
        # opus-a's crafted lines (adv2/opus-a/fuzz/crafted.log), on this fixture's credentials.
        crafted = [
            '00:00:01.000 BLUEGO[1] Info (atp.c:257 AT_TEncode) ATPRINT RECEIVE: +CLCC: 1,1,4,0,0,"+821012345678",145',
            '00:00:01.100 BLUEGO[1] Info (hf_util.c:226 HfParseRfcommData) ATPRINT RECEIVE: +CLIP: "+821099998888",145,,,"Mom"',
            "00:00:02.000 BLUEGO[1] Info (x) remote addr=001122334455 name=Owner's Galaxy S25",
            # A name word glued to a prefix is a name all the same (only the DBus label methodName: is not).
            "00:00:02.050 BLM_AAPA[2] Info (x) connected remoteName:Pixel-Of-Owner ok",
            "00:00:02.060 BLM_AAPA[2] Info (x) connected btName=Pixel-Of-Owner ok",
            "00:00:02.070 AUDIO_MGR[300] Info (x) methodName: audioActive, friendlyName: Pixel-Of-Owner",
            "00:00:02.100 BLUEGO[1] Info (x) bdaddr 0x00:0x11:0x22:0x33:0x44:0x55",
            "00:00:02.200 BLUEGO[1] Info (x) bdaddr 00 11 22 33 44 55",
            "00:00:03.000 BLM_AAPA[2] Info (x) key half 0123456789abcdef",
            "00:00:03.100 BLM_AAPA[2] Info (x) other half 0123456789abcdef",
            "00:00:03.200 BLM_AAPA[2] Info (x) b64 ASNFZ4mrze8BI0VniavN7w==",
            "00:00:03.300 BLM_NMS[3] Info (x) scan result SSID: HomeWifi-5G bssid 00:11:22:33:44:55",
            "00:00:03.400 hostapd[4] wlan0: STA 02:11:22:33:44:55 IEEE 802.11: associated (aid 1)",
            "00:00:03.500 BLM_AAPA[2] Info (x) MAZDA-AA-12345678 upper",
            "00:00:03.600 BLM_AAPA[2] Info (x) 0123456789ABCDEF0123456789ABCDEF full key upper",
            # The same identifiers inside lines that ARE kept.
            "00:00:04.000 BLUEGO[1] Info (bluego.c:1 BLUEGO_ServiceConnectEx) rfcomm peer 001122334455 "
            "0x00:0x11:0x22:0x33:0x44:0x55 00 11 22 33 44 55 00-11-22-33-44-55 caller +821012345678",
        ]
        oem = self.root / "running_log"
        oem.write_text("".join(line + "\n" for line in [k for k, _ in keep] + drop + crafted))
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(self.root / "absent"))
        self.run_fixture("snapshot", "incident")
        snap = (self.root / "volatile.snap").read_text()
        part = snap[snap.index("[oem]\n"):snap.index("[kernel]\n")]
        for _, shown in keep:
            self.assertIn(shown, part)
        for line in drop:
            self.assertNotIn(line.split(") ", 1)[1][:30], part, line)
        for secret in ("+15550001111", "Fixture", "FixtureHome", "1F2E3D4C", "CLCC", "CLIP", "ATPRINT",
                       "821012345678", "821099998888", "Mom", "Galaxy", "Pixel-Of", "001122334455", "00:11:22",
                       "0x00", "00 11 22", "00-11", "02:11:22", "0123456789abcdef", "ASNFZ4", "HomeWifi",
                       "12345678 upper", key.upper(), "0a:1b", "a:1b:2c"):
            self.assertNotIn(secret, part)
        self.assertIn("IEEE 802.11: associated", part)
        self.assertIn("ServiceConnect", part)

    def test_snapshot_projects_private_stock_event_arguments(self):
        # OEM zone/function spellings come from the existing stock corpus fixture.
        # Addresses use TEST-NET and all device, PIN and place values are invented.
        oem = self.root / "running_log"
        source = ("00:33:00.001 udhcpd[10] Sending ACK to 192.0.2.37\n"
                  "00:33:00.002 BDS[11] Info (bds.c:12 Pairing) Pairing code is 492061 for Test Handset\n"
                  "00:33:00.003 BLM_AAPA[12] Info (a.cpp:7 ReceiveCdrpConnectedDevice) "
                  "serial_number: Dev-77Q, display: Cabin Violet\n"
                  "00:33:00.004 NMS[13] Info (nms.c:8 f) location: VioletBay (12.34567,-23.45678)\n"
                  "00:33:00.005 BDS[11] Info (bds.c:20 f) Service connected for device: Cabin Violet, "
                  "status: Success\n"
                  "00:33:00.006 BLM_AAPA[12] Info (a.cpp:20 SetDeviceSettings) setStr=Desk Cabin Violet\n")
        oem.write_text(source)
        klog = self.root / "kmsg"
        klog.write_text("[ 22.104] wlan0: peer 192.0.2.42 disconnected\n")
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(klog))
        self.run_fixture("snapshot", "first:ap-lost")
        for member in ("volatile.snap", "volatile.first"):
            snapshot = (self.root / member).read_text()
            for marker in ("192.0.2.", "492061", "Test Handset", "Dev-77Q", "Cabin Violet",
                           "VioletBay", "12.34567", "-23.45678"):
                self.assertNotIn(marker, snapshot, member)
            for event in ("Sending ACK", "Pairing", "ReceiveCdrpConnectedDevice", "wlan0"):
                self.assertIn(event, snapshot)
        self.assertEqual(oem.read_text(), source)

    def test_snapshot_failure_identity(self):
        rows = ["BDS[1] Warn (sample.c:7 cb) Disconnected the service hciError 3",
                "BDS[1] Info (sample.c:7 cb) Service connected status: Not Found",
                "BLM_AAPA[1] Error (sample.cpp:8 SessionStatusCb) iStatus=-17",
                "Std[] Info (: ) ERR::TRANS_USB_ACC::7::example"]
        data = "".join("00:00:00.001 " + row + "\n" for row in rows)
        result = subprocess.run([FIXTURE, "filter", "-"], input=data, text=True,
                                capture_output=True, check=True).stdout.splitlines()
        self.assertNotIn("Connected the service", result[0])
        for row, tokens in zip(result, [("Warn", "(sample.c:7 cb)", "Disconnected the service", "hciError=3"),
                                        ("status: Not Found",), ("Error", "iStatus=-17"),
                                        ("ERR::TRANS_USB_ACC",)], strict=True):
            for token in tokens:
                self.assertIn(token, row)
        # A parenthesised group in the message is never a source tag; numbers stay
        # bounded; a saturated row keeps the 383-byte cap and its real source tag.
        tag = "(" + "F" * 100 + ".cpp:12345 " + "g" * 37 + ")"
        hostile = ["Std[] Info (: ) (peer.c:2 SyntheticCabin) ERR::AAP_SESSION::1::x",
                   "BLM_AAPA[9] Info (: ) (x.c:1 SyntheticCabin) StartSession",
                   "BLM_AAPA[1] Info (a.c:1 SessionStatusCb) iStatus=1234567",
                   "BLM_AAPA[123456] Error " + tag + " StartSession ReceiveSessionStatus SessionStatusCb "
                   "SelectConnectMode ProjectionStatusCb StartBTConnection ActivateAapSession DeactivateAapSession "
                   "PhoneStatusCb ReceiveCdrpConnectedDevice FindConnectedDeviceSettings ReceiveDeviceSettings "
                   "SetDeviceSettings SaveResumeInfo ResumeLastMode setLastModeStack location iStatus=-65535"]
        out = subprocess.run([FIXTURE, "filter", "-"], input="".join("00:00:00.001 " + r + "\n" for r in hostile),
                             text=True, capture_output=True, check=True).stdout.splitlines()
        self.assertEqual(len(out), 4)
        self.assertFalse(any("SyntheticCabin" in r for r in out), "message text read as a source tag")
        self.assertNotIn("1234567", out[2])
        self.assertLessEqual(max(len(r.split(" ", 1)[1]) + 1 for r in out), 383)
        self.assertIn(tag, out[3])

    def test_receiver_row_keeps_the_statement_number(self):
        # v188f finding 3: the receiver's log macro writes a per-statement number
        # after the module (LEVEL::MODULE::<n>::); keep up to five digits, nothing else.
        rows = ["ERR::AAP_SESSION::40::x", "WARN::TRANS_USB_ACC::12345::x", "ERR::AAP_SESSION::123456::x",
                "ERR::AAP_SESSION::77 x", "ERR::AAP_SESSION::abc::x", "INF::CC_IFACE::9::x"]
        out = subprocess.run([FIXTURE, "filter", "-"], text=True, capture_output=True, check=True,
                             input="".join(f"00:00:00.001 Std[] Info (: ) {r}\n" for r in rows)).stdout.splitlines()
        self.assertEqual(len(out), len(rows))
        self.assertIn(" ERR::AAP_SESSION::40::", out[0])
        self.assertIn(" WARN::TRANS_USB_ACC::12345::", out[1])
        for row, absent in zip(out[2:5], ("123456", "77", "abc")):
            self.assertRegex(row, r" ERR::AAP_SESSION::(?: |$)")
            self.assertNotIn(absent, row)
        self.assertIn(" INF::CC_IFACE::9::", out[5])

    def test_pairing_status_and_session_start_result_keep_their_number(self):
        # v188f finding 4: the BCA pairing status and the BLM session start result.
        rows = ["BCA[2] Info (bca_aapa_handler.c:1 f) AndroidAuto pairing status is 3",
                "BCA[2] Info (bca_aapa_handler.c:1 f) AndroidAuto pairing status is 300",
                "BLM_AAPA[3] Info (RaceAap.cpp:2 StartSession) StartSession: aap_start_session returns 0",
                "BLM_AAPA[3] Info (RaceAap.cpp:2 StartSession) StartSession: aap_start_session returns 70000"]
        out = subprocess.run([FIXTURE, "filter", "-"], text=True, capture_output=True, check=True,
                             input="".join(f"00:00:00.001 {r}\n" for r in rows)).stdout.splitlines()
        self.assertEqual(len(out), len(rows))
        self.assertTrue(out[0].endswith("AndroidAuto pairing pairing_status=3"), out[0])
        self.assertNotIn("pairing_status", out[1])
        self.assertIn("start_rc=0", out[2])
        self.assertNotIn("start_rc", out[3])

    def test_external_snapshots_never_copy_unlabelled_arguments(self):
        # All tags and selectors below occur in the stock corpus fixtures.
        # Every marker is synthetic. Include unlabelled text preceding a fixed kernel error.
        marker = "SyntheticCabin"
        events = [
            "hostapd[2] wlan0: STA station IEEE 802.11: associated",
            "udhcpd[2] Sending ACK to", "AAPVIDEO[] state changed",
            "BLM_AAPA[2] Info (RaceAap.cpp:2 StartSession) start",
            "MMUI_ANDROIDAUTO[2] Info (x.c:2 f) update",
            "BLM_TIME[2] Info (x.c:2 f) blm_time_event",
            "NMS[2] Info (x.c:2 f) network changed",
            "Generic[2] Info (blm_nms_hsm.cpp:2 stateTran) state",
            "Std[] INF::AAP_SESSION::2::session",
            "BLUEGO[2] Info (bluego.c:20 BLUEGO_ServiceConnectEx) peer",
            "BCA[2] Info (x.c:2 BCA_PairingResult) completed",
            "BDS[2] Sent:41 <BDS_SIGOUT_DISCONNECTED>",
            "AUDIO_MGR[2] Info (x.c:2 f) methodName: audioActive",
            "VBS_BUS_AM[2] Info (x.c:2 f) SetMute",
            "kernel[] Error (: ) [ 2.513] wlcore: ERROR firmware boot failed"
        ]
        oem = self.root / "running_log"
        oem.write_text("".join(f"00:00:01.000 {line} {marker}{i}\n" for i, line in enumerate(events)))
        klog = self.root / "kmsg"
        klog.write_text(f"<3>[ 2.513] {marker} wl12xx: ERROR No SSID in beacon!\n")
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(klog))
        self.run_fixture("snapshot", "first:ap-lost")
        for member in ("volatile.snap", "volatile.first"):
            snapshot = (self.root / member).read_text()
            self.assertNotIn(marker, snapshot, "unlabelled OEM or kernel argument reached " + member)
            self.assertIn("Sending ACK", snapshot)
            self.assertIn("No SSID in beacon!", snapshot)

    def test_oem_filter_round3(self):
        # adv3: the clock row survives intact (opus-a J1), numbers and device
        # serials are masked outside the Bluetooth zones too, the stock
        # pairing wait is kept, BLM_TIME is cut
        # to the newest two rows (fable-a 2(d), fable-b N2), and the stock
        # bds device-entry lines (phone name, link key, address) never reach
        # a snapshot or volatile.first in any zone. Invented values only.
        clock = ("00:32:{:02}.000 BLM_TIME[565] Info (blm_time_logic.cpp:520 blm_time_lgc_LogicThread) "
                 "blm_time_event (1-1-min      ) (mae 2030.01.02 03:{:02}:00) (ts 2030.01.02 03:{:02}:00) "
                 "(tz 123456789:1234) (gps_sync 123456789) (td 2030.01.02 03:{:02}:00 0 0 0 0 0)")
        name, key = "Fixture Owner Phone", "0x00112233445566778899AABBCCDDEEFF"
        entry = f"BDS_DeviceManager_EntryLogInfo)   name: {name}, linkKey: {key}"
        address = "Read device entry: devmgrID: 3, address: 0a:1b:2c:3d:4e:5f"
        zones = ["BDS[1494] Info (bds_devicemanager.c:3010 ", "BLM_AAPA[777] Info (x.cpp:1 ",
                 "Std[] Info (: ) INF::AAP_SESSION::1::", "hostapd[900] Info (: ", "kernel[] Info (: ) wlcore ",
                 "BLUEGO[1494] Info (rfcomm.c:1 ", "BCA[2210] Info (bca.c:1 Service Id :16 ConnectionStatus "]
        lines = [clock.format(i, i, i, i) for i in range(5)] + [
            "00:33:00.000 BLM_AAPA[777] Info (RaceAap.cpp:1 PhoneStatusCb) caller +15550001111 incoming",
            "00:33:00.100 Std[] Info (: ) INF::AAP_SESSION::9::peer dialled 555-000-1111 now",
            "00:33:00.200 BLM_AAPA[777] Info (AapConnectionManager.cpp:300 ReceiveCdrpConnectedDevice) "
            "ReceiveCdrpConnectedDevice : devType=2, serialId=R5CY0000000T, size=12",
            "00:33:00.300 Std[] Info (: ) INF::AAP_SESS_WORK::120::Starting session with connected Serial: 9d123e45",
            # The stack's five LEVEL3 security lines are class 0x40: never
            # printed at the car's logLevel="info" (level 5, classes up to
            # 0x10), so no keep word is spent on them (adv5 fable-a 1).
            "00:33:01.000 BLUEGO[1494] Info (mesec.c:1 SecHandle) Link Key is not good enough",
            "00:33:01.100 MeSec[1494] Info (mesec.c:2 SecAccess) Access is granted",
            "00:33:01.200 MEIF[1494] Info (me.c:3 SEC_AccessRequest) SEC_AccessRequest - SecProcessToken returned BT_STATUS_PENDING",
            "00:33:01.300 RFCOMM[1494] Info (rfc_sm.c:188 RfSm) Incoming connection security failure.",
            "00:33:02.000 BCA[2210] Info (bca_state_machine.c:9000 bca_startAndroidAutoPairingProc) start AndroidAuto pairing.",
            "00:33:02.100 BCA[2210] Info (bca_state_machine.c:9001 bca_waitForBTPairingRequest) Wait for received BT pairing request",
        ] + [f"00:34:{i:02}.000 {z}{entry}" for i, z in enumerate(zones)] + [
            f"00:35:{i:02}.000 {z}{address}" for i, z in enumerate(zones)]
        oem = self.root / "running_log"
        oem.write_text("".join(line + "\n" for line in lines))
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(self.root / "absent"))
        self.run_fixture("snapshot", "first:tcp-timeout")
        for written in ("volatile.snap", "volatile.first"):
            snap = (self.root / written).read_text()
            part = snap[snap.index("[oem]\n"):snap.index("[kernel]\n")]
            self.assertIn("mae=2030.01.02 03:04:00", part)
            self.assertIn("ts=2030.01.02 03:03:00", part)
            self.assertNotIn("mae=2030.01.02 03:02:00", part)
            self.assertIn("clock_rows=5", part)
            for kept in ("PhoneStatusCb", "::AAP_SESSION::", "ReceiveCdrpConnectedDevice",
                         "::AAP_SESS_WORK::", "AndroidAuto pairing", "BT pairing request"):
                self.assertIn(kept, part, written)
            for unprinted in ("Link Key is not good enough", "Access is granted", "SecProcessToken",
                              "Incoming connection security failure."):
                self.assertNotIn(unprinted, part, written)
            for secret in (name, "Fixture", key[2:], key[2:12], "00112233", "15550001111", "555-000",
                           "R5CY0000000T", "9d123e45", "0a:1b:2c", "devmgrID", "linkKey"):
                self.assertNotIn(secret, snap, written)

    # Owner 2026-11-21: every archived stock segment of a wireless start is
    # kept on flash, oldest first, under per-boot names, within 32 MiB and the
    # product's free-space floor; one row per look that kept or skipped.
    BOOT = "11111111-2222-3333-4444-555555555555"
    NEXT = "99999999-8888-7777-6666-555555555555"

    def ring(self, sizes, first=1):
        logs = self.root / "running"
        logs.mkdir(exist_ok=True)
        (logs / "log").write_text("00:00:01.000 BLM_AAPA[1] Info (a.c:1 f) live\n")
        for i, size in enumerate(sizes, first):
            finished(logs / f"log_{i:04}.tar.gz", bytes([i % 256]) * size)
        self.env.update(WAA_OEM_LOG=str(logs / "log"), WAA_KLOG_FILE=str(self.root / "absent"))
        return logs

    def kept(self):
        keep = self.root / "oem-keep"
        return sorted(p.name for p in keep.iterdir() if not p.name.startswith(".")) if keep.exists() else []

    def rows(self):
        p = self.root / "daemon.log"
        return [r.split(" ", 1)[1] for r in p.read_text().splitlines() if " oem_keep" in r] if p.exists() else []

    def look(self, why="tick", rc=0, boot=None):
        env = self.env.copy()
        env["FIXTURE_BOOT"] = boot or self.BOOT
        got = subprocess.run([FIXTURE, "keep", why], cwd=self.root, env=env).returncode
        self.assertEqual(got, rc)

    def test_keeps_every_segment_across_rotations_and_boots(self):
        logs = self.ring([40000, 50000, 30000])
        self.look()
        b = self.BOOT
        want = [f"000001.{b}.log_0001.tar.gz", f"000002.{b}.log_0002.tar.gz", f"000003.{b}.log_0003.tar.gz"]
        self.assertEqual(self.kept(), want)
        keep = self.root / "oem-keep"
        self.assertEqual(keep.stat().st_mode & 0o777, 0o700)
        for name in want:
            self.assertEqual((keep / name).read_bytes(), (logs / name.split(".", 2)[2]).read_bytes())
        self.assertEqual(self.rows(), ["oem_keep why=tick kept=log_0001.tar.gz:40000,log_0002.tar.gz:50000,"
                                       "log_0003.tar.gz:30000 skipped=none kept_bytes=120000 total_bytes=120000 files=3"])
        inode = (keep / want[0]).stat().st_ino
        # Nothing new: no copy, no row.
        self.look()
        self.assertEqual(len(self.rows()), 1)
        # The ring drops its oldest segment and rotates twice more.
        (logs / "log_0001.tar.gz").unlink()
        self.ring([20000, 25000], first=4)
        self.look()
        want += [f"000004.{b}.log_0004.tar.gz", f"000005.{b}.log_0005.tar.gz"]
        self.assertEqual(self.kept(), want)
        self.assertEqual((keep / want[0]).stat().st_ino, inode, "copied twice")
        self.assertEqual(self.rows()[-1], "oem_keep why=tick kept=log_0004.tar.gz:20000,log_0005.tar.gz:25000 "
                                          "skipped=none kept_bytes=45000 total_bytes=165000 files=5")
        # A reset: the stock numbering starts again; the names carry the boot.
        for p in logs.glob("log_*.tar.gz"):
            p.unlink()
        self.ring([11000, 12000])
        self.look(boot=self.NEXT)
        n = self.NEXT
        self.assertEqual(self.kept(), want + [f"000006.{n}.log_0001.tar.gz", f"000007.{n}.log_0002.tar.gz"])
        # A named trigger always leaves its row, also with nothing new.
        self.look("no-dial", boot=self.NEXT)
        self.assertEqual(self.rows()[-1], "oem_keep why=no-dial kept=none skipped=none kept_bytes=0 "
                                          "total_bytes=188000 files=7")

    def test_rows_are_bounded_per_look_and_per_hour(self):
        # A first look after a long ring: names up to the line, then +N.
        self.ring([1000] * 20)
        self.look("first-failure")
        row, = self.rows()
        self.assertLess(len(row) + 14, 384, row)
        self.assertRegex(row, r"^oem_keep why=first-failure kept=log_0001.tar.gz:1000,.*,\+\d+ skipped=none "
                              r"kept_bytes=20000 total_bytes=20000 files=20$")
        # The worst hour: a new segment at every 30 s look (the ring rotates
        # every 16-60 s early in a boot, about once a minute later).
        log = self.root / "daemon.log"
        before = log.stat().st_size
        logs = self.root / "running"
        for i in range(21, 141):
            self.ring([40000], first=i)
            (logs / f"log_{i - 16:04}.tar.gz").unlink()  # the ring holds about 16
            self.look()
        rows = self.rows()[1:]
        self.assertEqual(len(rows), 120)
        hour = log.stat().st_size - before
        self.assertLess(hour, 120 * 140, hour)  # under 17 KiB an hour, against the 4 MiB log cap

    def test_oversize_segment_is_skipped_and_named(self):
        self.ring([40000, 300 * 1024, 30000])
        self.look()
        self.assertEqual([k.split(".", 2)[2] for k in self.kept()], ["log_0001.tar.gz", "log_0003.tar.gz"])
        self.assertEqual(self.rows(), ["oem_keep why=tick kept=log_0001.tar.gz:40000,log_0003.tar.gz:30000 "
                                       "skipped=log_0002.tar.gz:size kept_bytes=70000 total_bytes=70000 files=2"])

    def test_segment_changing_during_the_copy_is_retried(self):
        # adv4 E1: a segment that grows during the copy is not evidence; the
        # look stops there (no newer segment passes it) and the next one retries.
        logs = self.ring([40000])
        finished(logs / "log_0002.tar.gz", b"\x09" * 40000)
        self.env["FIXTURE_GROW"] = str(logs / "log_0002.tar.gz")
        self.ring([30000], first=3)
        self.look(rc=1)
        self.assertEqual([k.split(".", 2)[2] for k in self.kept()], ["log_0001.tar.gz"])
        self.assertEqual(self.rows()[-1], "oem_keep why=tick kept=log_0001.tar.gz:40000 skipped=log_0002.tar.gz:changed "
                                          "kept_bytes=40000 total_bytes=40000 files=1")
        # Only the growing file remains at these looks. A named trigger is a receipt of its own.
        self.look(rc=1)
        self.assertEqual(len(self.rows()), 1, "periodic look only deferred the current file")
        self.look("no-dial", rc=1)
        self.assertIn("why=no-dial kept=none skipped=log_0002.tar.gz:changed", self.rows()[-1])
        del self.env["FIXTURE_GROW"]
        old = time.time() - 10
        os.utime(logs / "log_0002.tar.gz", (old, old))  # it has stopped growing since
        self.look()
        self.assertEqual([k.split(".", 2)[2] for k in self.kept()],
                         ["log_0001.tar.gz", "log_0002.tar.gz", "log_0003.tar.gz"])
        self.assertEqual((self.root / "oem-keep" / self.kept()[1]).read_bytes(), (logs / "log_0002.tar.gz").read_bytes())

    def test_a_segment_the_stock_daemon_has_not_finished_waits(self):
        # adv7 codex-a 1 / opus-a F2: the stock log daemon compresses straight
        # into the final name and advances count.bin afterwards; a look follows
        # a new number at once. A stalled writer leaves a short file that does
        # not change for seconds: it is left (nothing newer passes it) until
        # count.bin says it is finished, then kept whole.
        logs = self.ring([40000])
        open_one = logs / "log_0002.tar.gz"
        open_one.write_bytes(b"\x07" * 10)       # as tar leaves it mid-way
        old = time.time() - 10
        os.utime(open_one, (old, old))            # ... and stalled since
        self.look(rc=1)
        self.assertEqual([k.split(".", 2)[2] for k in self.kept()], ["log_0001.tar.gz"])
        self.assertIn("skipped=log_0002.tar.gz:open", self.rows()[-1])
        finished(open_one, b"\x07" * 30000)
        self.look()
        self.assertEqual([k.split(".", 2)[2] for k in self.kept()], ["log_0001.tar.gz", "log_0002.tar.gz"])
        self.assertEqual((self.root / "oem-keep" / self.kept()[1]).read_bytes(), b"\x07" * 30000)

    def test_without_the_count_a_just_written_segment_waits(self):
        # count.bin missing or damaged: the fallback is quiet time, 3 s
        logs = self.ring([40000])
        (logs / "count.bin").write_bytes(b"\x01")
        fresh = logs / "log_0002.tar.gz"
        fresh.write_bytes(b"\x07" * 10)
        self.look(rc=1)
        self.assertIn("skipped=log_0002.tar.gz:changed", self.rows()[-1])
        old = time.time() - 10
        os.utime(fresh, (old, old))
        self.look()
        self.assertEqual([k.split(".", 2)[2] for k in self.kept()], ["log_0001.tar.gz", "log_0002.tar.gz"])

    def test_a_killed_copy_never_leaves_a_short_file_under_its_name(self):
        # adv5 codex-b 2: a keeper killed after its first 16 KiB write; the
        # next look ends with three complete copies and no dot-name leftover.
        logs = self.ring([])
        for i in range(1, 4):
            finished(logs / f"log_{i:04}.tar.gz", b"\x0a" * 4 + bytes([i]) * (131072 - 4))
        keep = self.root / "oem-keep"

        def complete():
            for p in keep.iterdir():
                if not p.name.startswith("."):
                    self.assertEqual(p.read_bytes(), (logs / p.name.split(".", 2)[2]).read_bytes(), p.name)

        self.env["FIXTURE_DIE_COPYING"] = "1"
        self.look(rc=-signal.SIGKILL)
        complete()
        self.assertEqual(self.kept(), [])
        del self.env["FIXTURE_DIE_COPYING"]
        self.look("daemon-gone")
        complete()
        self.assertEqual([k.split(".", 2)[2] for k in self.kept()],
                         ["log_0001.tar.gz", "log_0002.tar.gz", "log_0003.tar.gz"])
        self.assertEqual([p.name for p in keep.iterdir() if p.name.startswith(".")], [])
        self.assertIn(" skipped=none kept_bytes=393216 total_bytes=393216 files=3", self.rows()[-1])

    def test_budget_drops_the_oldest_kept_files_first(self):
        # 32 MiB across boots: 128 kept files of 256 KiB (sparse) from an older
        # boot fill it; the next segment pushes the oldest one out.
        keep = self.root / "oem-keep"
        keep.mkdir(mode=0o700)
        for seq in range(1, 129):
            with open(keep / f"{seq:06}.{self.NEXT}.log_{seq:04}.tar.gz", "wb") as f:
                f.truncate(256 * 1024)
        self.ring([40000])
        self.look()
        names = self.kept()
        self.assertEqual(len(names), 128)
        self.assertEqual(names[0], f"000002.{self.NEXT}.log_0002.tar.gz")
        self.assertEqual(names[-1], f"000129.{self.BOOT}.log_0001.tar.gz")
        self.assertEqual(self.rows(), ["oem_keep_pruned files=1 bytes=262144 budget_bytes=33554432",
                                       "oem_keep why=tick kept=log_0001.tar.gz:40000 skipped=none kept_bytes=40000 "
                                       "total_bytes=33332288 files=128"])

    def test_floor_stops_and_resumes_with_one_row_each(self):
        # AA DR's floor on the same partition: 8 MiB + 64 KiB free after the copy.
        self.ring([40000, 30000])
        self.env["FIXTURE_FREE_KIB"] = str(8256 + 30)
        self.look(rc=1)
        self.look(rc=1)
        self.assertEqual(self.kept(), [])
        self.assertEqual(self.rows(), ["oem_keep_floor state=reached free_kib=8286 floor_kib=8256 next_bytes=40000"])
        self.env["FIXTURE_FREE_KIB"] = "100000"
        self.look()
        self.assertEqual(len(self.kept()), 2)
        self.assertEqual(self.rows()[1:], ["oem_keep_floor state=left free_kib=100000 floor_kib=8256",
                                           "oem_keep why=tick kept=log_0001.tar.gz:40000,log_0002.tar.gz:30000 "
                                           "skipped=none kept_bytes=70000 total_bytes=70000 files=2"])

    def test_unusable_directory_keeps_nothing_and_no_ram_fallback(self):
        self.ring([40000])
        keep = self.root / "oem-keep"
        keep.mkdir(mode=0o755)
        self.look(rc=2)
        self.assertEqual(list(keep.iterdir()), [])
        keep.rmdir()
        keep.write_text("not a directory")
        self.look(rc=2)
        self.assertEqual(self.rows(), [])

    def test_first_failure_asks_for_a_look_and_copies_nothing_itself(self):
        # The snapshot writer runs in the coordinator: it only asks (main.c
        # starts the look in its keeper child).
        self.ring([40000])
        got = subprocess.run([FIXTURE, "snapshot", "first:tcp-timeout"], cwd=self.root, env=self.env,
                             capture_output=True, text=True)
        self.assertEqual((got.returncode, got.stdout), (0, "look=first-failure\n"))
        self.assertFalse((self.root / "oem-keep").exists())
        got = subprocess.run([FIXTURE, "snapshot", "live"], cwd=self.root, env=self.env, capture_output=True, text=True)
        self.assertEqual(got.stdout, "")

    def test_receipt_row_survives_a_spent_log_credit(self):
        # adv5 codex-b 3: a burst spends the ordinary credit just before a
        # look; its row still reaches the log.
        self.ring([32000])
        got = subprocess.run([FIXTURE, "burst-keep", "first-failure"], cwd=self.root,
                             env=dict(self.env, FIXTURE_BOOT=self.BOOT)).returncode
        self.assertEqual(got, 0)
        text = (self.root / "daemon.log").read_text()
        self.assertIn("log_rate_limited", text)
        self.assertEqual(text.count(" oem_keep "), 1, text[-400:])
        self.assertIn(" oem_keep why=first-failure kept=log_0001.tar.gz:32000 skipped=none", text)

    def test_resources_row_counts_log_write_stalls(self):
        """A flash that stalls the minute sync: the next resources row says how many appends or syncs
        took 50 ms or more and the longest (logw=n/ms), and the one after starts again from zero."""
        self.run_fixture("stall", "70")
        rows = [r.split(" ", 1)[1] for r in (self.root / "daemon.log").read_text().splitlines()
                if " resources " in r]
        self.assertNotIn(" hz=100 ", rows[0])
        self.assertRegex(rows[0], r"^resources transport=ap sample=first .* logw=1/70$")
        self.assertRegex(rows[1], r"^resources transport=ap sample=second .* logw=0/0$")
        (self.root / "daemon.log").unlink()
        self.run_fixture("stall", "49")
        rows = [r for r in (self.root / "daemon.log").read_text().splitlines() if " resources " in r]
        self.assertTrue(rows[0].endswith(" logw=0/49"), rows[0])

    def test_hfp_source_is_logged_once_per_boot(self):
        # Two coordinator processes share the shim's boot-local tmpfs.
        (self.root / "shim").mkdir(mode=0o700)
        log = self.root / "daemon.log"
        self.run_fixture("temp")
        expected = b" hfp_source exists=0 readable=0 first=- card=unknown\n"
        self.assertIn(expected, log.read_bytes())

        pcm = self.root / "proc/asound/card1/pcm0c/sub0/hw_params"
        pcm.parent.mkdir(parents=True)
        pcm.write_text("closed\n")
        self.run_fixture("temp")
        rows = log.read_bytes().splitlines(keepends=True)
        self.assertEqual(sum(b" resources sample=active " in row for row in rows), 2)
        self.assertEqual([row.split(b" ", 1)[1] for row in rows if b" hfp_source " in row],
                         [expected.lstrip()])

    def test_hfp_source_refuses_reordered_card(self):
        (self.root / "shim").mkdir(mode=0o700)
        asound = self.root / "proc/asound"
        pcm = asound / "card1/pcm0c/sub0/hw_params"
        pcm.parent.mkdir(parents=True)
        pcm.write_text("access: MMAP_INTERLEAVED\n")
        # Stock snd-soc-imx-wl1285q.ko names its card wl1285q-audio.
        # Linux v3.0 sound/core/init.c prints the short name after " - ".
        bluetooth = " [wl1285qaudio   ]: wl1285q_audio - wl1285q-audio\n"
        cards = asound / "cards"
        log = self.root / "daemon.log"
        cards.write_text(" 1" + bluetooth)
        self.run_fixture("temp")
        good = log.read_text()
        cards.write_text(" 1 [Device         ]: USB-Audio - USB Audio\n 2" + bluetooth)
        self.run_fixture("temp")
        bad = log.read_text()[len(good):]
        aid = [row.split(" hfp=")[1].split()[0] for row in bad.splitlines() if " link " in row]
        print(f"reordered card link hfp={aid}", flush=True)
        self.assertEqual(aid, ["-", "-"])
        self.assertIn(" hfp_source exists=1 readable=1 first=access card=ok\n", good)
        self.assertIn(" hfp_source exists=1 readable=0 first=- card=mismatch\n", bad)

    def test_hfp_tick_after_minute_boundary(self):
        asound = self.root / "proc/asound"
        pcm = asound / "card1/pcm0c/sub0/hw_params"
        pcm.parent.mkdir(parents=True)
        # Stock wl1285q ASoC driver supplies this short name. Linux v3.0
        # sound/core/init.c prints it after " - " in /proc/asound/cards.
        (asound / "cards").write_text(" 1 [wl1285qaudio   ]: wl1285q_audio - wl1285q-audio\n")
        log = self.root / "daemon.log"
        for scenario, expected in (("boundary", ["1"]), ("call", ["0", "1"]), ("idle", ["0", "0"])):
            with self.subTest(scenario=scenario):
                pcm.write_text("closed\n")
                log.unlink(missing_ok=True)
                self.run_fixture("hfp-after-boundary", scenario)
                states = re.findall(r"^\d+ link .*? hfp=([01-])(?: |$)", log.read_text(), re.M)
                print(f"SCO after boundary {scenario}: hfp={states}", flush=True)
                self.assertEqual(states, expected)

    def test_temperature_only_at_the_minute_sample_in_either_unit(self):
        """adv14b2 codex M1, Fable item 8: the NXP 3.0.35 anatop driver measures on each read (10 ms sleeps,
        up to about half a second) on the daemon's only thread: read only at the minute sample, never at a
        session's activation or end or at the AP's points, with its own duration (temp_ms). The unit is not
        assumed: 1000 or more is millidegrees, below that whole degrees (that driver's); absent file, no
        field."""
        thermal = self.root / "thermal_temp"
        self.env["WAA_THERMAL"] = str(thermal)
        for text, want in (("61\n", "61"), ("52375\n", "52"), (None, None)):
            with self.subTest(text):
                if text is None:
                    thermal.unlink()
                else:
                    thermal.write_text(text)
                log = self.root / "daemon.log"
                if log.exists():
                    log.unlink()
                self.run_fixture("temp")
                rows = [r.split(" ", 1)[1] for r in log.read_text().splitlines() if " resources " in r]
                self.assertEqual([re.search(r"sample=(\w+)", r)[1] for r in rows], ["active", "minute", "end", "exit"])
                for r in rows[:1] + rows[2:]:
                    self.assertNotIn("temp_", r)
                if want is None:
                    self.assertNotIn("temp_", rows[1])
                else:
                    self.assertRegex(rows[1], rf" logw=\d+/\d+ temp_c={want} temp_ms=\d+$")

    def test_each_transport_row_reports_the_stalls_since_its_own_previous_row(self):
        """hy4 F8: a wired and a wireless sample in the same minute both carry the stall since their own
        previous resources row; the first did not take it from the other."""
        self.run_fixture("stall-two")
        rows = [r.split(" ", 1)[1] for r in (self.root / "daemon.log").read_text().splitlines()
                if " resources " in r]
        got = [(dict(word.split("=", 1) for word in r.split()[1:]).get("transport", "wireless"), re.search(r" logw=(\S+)", r)[1]) for r in rows]
        self.assertEqual(got, [("wired", "1/70"), ("wireless", "1/70"), ("wired", "0/0"), ("wireless", "0/0")])

    def test_detail_rows_yield_to_event_rows(self):
        """When the credit runs short the per-minute detail rows go first: they stop while 2 KiB of
        credit remain for event rows (a video gap, the stream row, the session's end), and the next
        written row is preceded by the count of what was left out."""
        self.run_fixture("priority")
        rows = [r.split(" ", 1)[1] for r in (self.root / "daemon.log").read_text().splitlines()]
        details = [r for r in rows if r.startswith("task ")]
        self.assertTrue(30 <= len(details) < 400, len(details))
        self.assertTrue(rows[len(details)].startswith(f"log_rate_limited dropped=0 bulk={400 - len(details)}"), rows)
        self.assertTrue(rows[len(details) + 1].startswith("video_gap sid=1 at=999998500 "), rows)
        self.assertTrue(rows[len(details) + 2].startswith("stream mode=stock "), rows)
        self.assertEqual(rows[len(details) + 3:], ["finish reason=disconnected"])

    def rows_at(self, lines):
        """The fixture's note() rows from a script ("+<ms>" advances the clock); the written rows' messages."""
        r = subprocess.run([FIXTURE, "rows", "-"], cwd=self.root, env=self.env, input="\n".join(lines) + "\n",
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        return [row.split(" ", 1)[1] for row in (self.root / "daemon.log").read_text().splitlines()]

    def test_paths_first_leave_ordinary_credit_at_the_event_floor(self):
        def row(message, size):
            return (message + " pad=").ljust(size - len("1000000000 \n"), "x")

        seed = row("link seed=1", 100)
        paths = [row(f"stall_path at={i}", 200) for i in range(8)]
        detail = row("cpu sample=1", 100)
        # At a fixed clock, fill the 33 KiB ordinary bucket to its 80-byte floor.
        full, tail = divmod(33792 - 100 - 100 - 80, 200)
        events = [row(f"bca i={i}", 200) for i in range(full)] + [row(f"bca i={full}", tail)]
        rows = self.rows_at([seed, *paths, "!detail " + detail, *events, row("bca beyond_floor=1", 100)])
        self.assertEqual(sum(r.startswith("bca ") for r in rows), len(events), "ordinary events admitted")
        self.assertEqual(rows, [seed, *paths[:7], detail, *events, "log_rate_limited detail=volatile.snap"])

    # The short budget is separate from the ordinary burst and the path budget.
    # Keep these expectations literal: raising the product constant tenfold must
    # fail these tests rather than rewrite what the budget is allowed to spend.
    SHORT_BURST = 384   # storage.c SHORT_BURST
    SHORT_ROW = 69      # the widest video_short form (waa/daemon/README.md)
    SHORT_RECEIPT = len("1000000000 short_overflow n=1\n")
    PATH_RECEIPT = 64   # storage.c PATH_RECEIPT, kept in both spill budgets

    def short_row(self, minute, size=SHORT_ROW):
        text = f"video_short {minute} 01000000 2t pad="
        return text + "x" * (size - len("1000000000 ") - len(text) - 1)

    def surplus_lines(self, ms=600000):
        """Seed the writer's clock, then let an idle interval's discarded refill
        top up the path budget and fill the short budget to its cap."""
        return ["link seed=1", f"+{ms}", "bca warm=1"]

    def test_short_row_never_spends_ordinary_credit(self):
        """The central rule: a short-gap row is funded only by surplus. Admit one
        while the ordinary bucket is high, then spend the ordinary rows exactly
        down to the 80 B event floor; the last ordinary row must still be written."""
        def row(message, size):
            return (message + " pad=").ljust(size - len("1000000000 \n"), "x")

        seed = row("link seed=1", 100)
        warm = row("bca warm=1", 100)  # the row that takes the discarded refill
        short = "short_path 1 " + row("video_short 1 01000000 2t", self.SHORT_ROW)
        detail = row("cpu sample=1", 100)
        # At a fixed clock fill the 33 KiB ordinary bucket to its 80-byte floor.
        full, tail = divmod(33792 - 100 - 100 - 80, 200)
        events = [row(f"bca i={i}", 200) for i in range(full)] + [row(f"bca i={full}", tail)]
        rows = self.rows_at([seed, "+600000", warm, short, "!detail " + detail, *events,
                             row("bca beyond_floor=1", 100)])
        self.assertTrue(any(r.startswith("video_short 1 01000000 2t") for r in rows),
                        "the surplus row must be admitted")
        self.assertEqual(sum(r.startswith("bca i=") for r in rows), len(events),
                         "a short row must not spend ordinary credit")

    def test_short_rows_spend_their_budget_and_stop_at_its_cap(self):
        """Fixed clock: one idle minute's discarded refill fills the short budget.
        Every admitted row must pay for itself, and no more than the cap (less the
        receipt reserve) may be admitted; the rest are refused without touching
        ordinary credit."""
        want = (self.SHORT_BURST - self.PATH_RECEIPT) // self.SHORT_ROW
        lines = self.surplus_lines() + [f"short_path {m} " + self.short_row(m)
                                       for m in range(1, want + 60)]
        rows = self.rows_at(lines)
        admitted = [r for r in rows if r.startswith("video_short ")]
        self.assertEqual(len(admitted), want, "a short row must spend its budget")
        self.assertLessEqual(sum(11 + len(r) for r in admitted), self.SHORT_BURST - self.PATH_RECEIPT)
        self.assertNotIn("log_rate_limited", "".join(rows), "a surplus refusal wrote a loss row")

    def test_short_overflow_receipt_spends_the_budget(self):
        """The loss receipt is a surplus-funded row too. Give the budget one
        teardown more than it can pay for: the last receipt must stay pending,
        so a product that writes receipts for free writes one too many."""
        admitted = (self.SHORT_BURST - self.PATH_RECEIPT) // self.SHORT_ROW
        fit = (self.SHORT_BURST - admitted * self.SHORT_ROW) // self.SHORT_RECEIPT
        # Drain the budget with rows first; every row after that is a refusal and
        # each teardown tries to report it with one receipt.
        lines = self.surplus_lines() + [f"short_path {m} " + self.short_row(m)
                                       for m in range(1, admitted + 1)]
        for minute in range(admitted + 1, admitted + fit + 3):
            lines += [f"short_path {minute} " + self.short_row(minute), "!short_final"]
        rows = self.rows_at(lines)
        receipts = [r for r in rows if r.startswith("short_overflow ")]
        self.assertEqual(len(receipts), fit, "each receipt must spend its bytes")
        self.assertEqual(set(receipts), {"short_overflow n=1"}, receipts)

    def test_surplus_tops_up_paths_before_short_rows(self):
        """When surplus is smaller than the path budget's shortfall, paths take
        all of it: a short row must not be admitted before the path is funded."""
        def path(i, row=200):
            # the fixture re-adds the 11-byte "stall_path " kind after its prefix
            text = f"at={i} pad="
            return text + "x" * (row - 11 - len("stall_path ") - len(text) - 1)

        # Seven 200 B paths leave 136 B of the 1,536 B path budget. 20 s of idle
        # discards 1,020 B from the full ordinary bucket - less than the path's
        # 1,400 B shortfall, so no byte reaches the short budget.
        lines = ["link seed=1"] + ["stall_path " + path(i) for i in range(7)]
        lines += ["+20000", "bca warm=1", "stall_path " + path(7),
                  f"short_path 9 {self.short_row(9)}"]
        rows = self.rows_at(lines)
        self.assertEqual(sum(r.startswith("stall_path ") for r in rows), 8,
                         "discarded refill must top up the path budget first")
        self.assertFalse([r for r in rows if r.startswith("video_short ")],
                         "a short row took bytes the path budget needed")

    def test_dropped_count_row_never_pushes_the_credit_below_the_borrow_floor(self):
        """hy4 F1: the log_rate_limited count row is charged after the row it precedes was admitted. Near the
        borrow floor (KEY_DEBT below zero) it must stay within that floor, so a key row that fits the documented
        borrow after the clock repaid some credit is written; the count goes with the first row it fits beside. Walk: key rows to just above the floor, one
        ordinary row dropped, one small key row (with the count row before it), 2 s of repayment (112 B), then a
        100-byte key row: within the floor only if the count row did not take the credit below it."""
        source = (Path(__file__).resolve().parents[2] / "daemon/storage.c").read_text()
        burst = int(re.search(r"BURST_BYTES = (\d+)", source)[1])
        debt = int(re.search(r"enum \{ KEY_DEBT = (\d+) \};", source)[1])
        stamp = len("1000000000 ")
        def key(size, tag):  # a key row of exactly size bytes on flash
            text = f"finish reason={tag} pad="
            return text + "x" * (size - stamp - len(text) - 1)
        room = burst + debt  # bytes the key rows may take at one instant
        size = next(n for n in range(100, 200) if 30 < room % n < 60)  # rows that leave 30-60 bytes above it
        fill = [key(size, f"fill{i}") for i in range(room // size)]
        left = room - size * len(fill)  # above the floor
        self.assertTrue(30 < left < 60, left)
        # The first refused row writes the count alone (uncharged, once a minute); the second waits.
        rows = self.rows_at(fill + ["bca dropped=1", "bca dropped=2", key(left - 6, "near"), "+2000",
                                    key(100, "after"), "+60000", key(100, "later")])
        self.assertFalse([r for r in rows if r.startswith("bca ")], rows[-6:])
        # the count waits for a row it fits beside, and is never lost
        got = [r.split(" pad=")[0] for r in rows[-6:]]
        self.assertEqual(got,
                         [f"finish reason=fill{len(fill) - 1}", "log_rate_limited dropped=1 bulk=0", "finish reason=near",
                          "finish reason=after", "log_rate_limited dropped=1 bulk=0", "finish reason=later"])

    # Every row kind the daemon's sources write, by class. A kind that is neither a key row (storage.c
    # log_key_row) nor listed here as ordinary fails the test: a new row must be classified when it is added.
    ORDINARY = {"admission_wait", "ap_child_reap_pending", "ap_supervisor_still_live", "bca", "bca_bad_signal",
                "bca_idle", "bca_query", "bca_ready", "bca_refused", "bca_signal_seen", "lapse", "listen_address",
                "listen_ready", "listen_reconcile", "listen_reply", "listen_sent", "recovery_wait",
                "rfcomm_second", "stream_pcm_vote", "stream_stop", "video_worst", "video_secs", "input",
                "bca_drop", "rearm_steps", "redial_teardown", "a2dp_idle", "btmusic",
                "bthf_call", "bthf_call_bad_signal"}
    BULK = {"cpu", "irq", "memory", "task", "tcp", "wlan"}
    MEASURE = {"video_short"}  # surplus-funded: it must not displace a master row
    RECEIPT = {"ap_checkpoint", "oem_keep", "oem_keep_dir", "oem_keep_floor", "oem_keep_pruned", "oem_keep_stopped"}
    # String-prefixed note() sites and their row kinds (checked against the source literals below).
    DYNAMIC = {("resources.c", ""): (4, ["radio_assoc", "link", "radio", "radio_ap", "radio_phy", "radio_coex",
                                        "radio_sta", "clock"]),
               ("fwread.c", ""): (3, ["fwgate", "txq", "radio_pick"]),
               ("resources.c", "_detail"): (4, ["irq", "memory", "cpu", "task"]),
               ("video.c", ""): (2, ["video"]),  # with and without the clock-minute lag tuple
               ("stream.c", ""): (1, ["stream-aac", "stream-aac2"]),  # their minute forms (changed fields only)
               # the session-start window's granted rows (storage.c log_window_grant): samples, end, stalls
               ("swin.c", "_window"): (1, ["swin", "swin_end", "stall_air", "music_air"])}

    def test_every_row_kind_the_daemon_writes_is_classified(self):
        """hy4 F2: stream_lowered (the mid-session mode decision) was an ordinary, droppable row. The kinds are
        generated from the event, detail and receipt format strings of every daemon source."""
        daemon = Path(__file__).resolve().parents[2] / "daemon"
        # note_at(<time>, "...") is an event row stamped with the act's time
        call = re.compile(r'\bnote(_detail|_receipt|_checkpoint|_stall_path|_at|_measurement|_window)?\(\s*(?:\w+,\s*)?"((?:[^"\\]|\\.)*)"')
        source = {f.name: f.read_text() for f in sorted(daemon.glob("*.c"))}
        found = {"": set(), "_detail": set(), "_receipt": set(), "_checkpoint": set(), "_stall_path": set(), "_measurement": set(),
                 "_window": set()}
        sites = collections.Counter()
        for name, text in source.items():
            for m in call.finditer(text):
                kind = re.split(r"[ \\]", m[2], 1)[0]
                if kind.startswith(("%s", "%.*s")):
                    sites[name, "" if m[1] == "_at" else m[1] or ""] += 1
                    continue
                found["" if m[1] == "_at" else m[1] or ""].add(re.sub(r"%[a-z]+", "x", kind))
        everything = "\n".join(source.values())
        for (name, how), (count, kinds) in self.DYNAMIC.items():
            self.assertEqual(sites[name, how], count, f"string-prefixed note{how}() sites in {name}: classify the new one")
            for kind in kinds:
                self.assertRegex(everything, r"[\"'=]" + kind + r"[ =\\\"']", f"{kind}: no row literal")
                found[how].add(kind)
        self.assertEqual(sites.keys() - self.DYNAMIC.keys(), set())
        # shim_end_%s, wpp=%s, shim=%s, first_frame_ms=%lld: the values main.c writes
        events = found[""] - {"shim_end_x"} | {"shim_end_ack", "shim_end_fallback", "shim_end_reconciled"}
        events = sorted(events)
        r = subprocess.run([FIXTURE, "kinds", "-"], input="".join(k + " a=1\n" for k in events), capture_output=True,
                           text=True, timeout=60)
        cls = dict(zip(events, r.stdout.split()))
        ordinary = {k for k, c in cls.items() if c == "event"}
        self.assertEqual(ordinary - self.ORDINARY, set(), "rows that are neither key nor listed as ordinary")
        self.assertEqual(self.ORDINARY - ordinary, set(), "listed as ordinary but key or no longer written")
        self.assertEqual(found["_detail"], self.BULK)
        self.assertEqual(found["_measurement"], self.MEASURE)
        source = (daemon / "storage.c").read_text()
        # The measurement funds itself from the surplus the full ordinary bucket discards,
        # through the same mechanism as a stall path. It must not price its own ordinary credit.
        self.assertNotIn("SHORT_ROW_FLOOR", source, "a measurement floor competes with master's rows")
        self.assertNotIn("ROW_MEASURE", source, "the measurement is not a separate writer class")
        self.assertIn("ROW_SHORT", source, "the measurement uses the surplus-funded class")
        self.assertIn("short_credit", source, "the measurement has its own surplus budget")
        self.assertEqual(found["_receipt"] | found["_checkpoint"], self.RECEIPT)
        self.assertEqual(found["_stall_path"], {"stall_path"})
        # The window's rows spend only their own allowance, never the event credit, borrow or surplus.
        self.assertEqual(found["_window"], {"swin", "swin_end", "stall_air", "music_air"})
        # no_dial_archives: the touch screen's answer for a phone that never dialled (car/touch.sh, adv14c codex C3)
        # stream-aac3 (F6, adv17): its early and end forms are the only copy of rx/act_max/pi, as stream-aac
        # and stream-aac2 are of theirs
        # maxtx: the one evidence that the chip's AP failure limit was raised in a session (fwread.c)
        # video_hold: the session's video summary at the phone's Bluetooth drop, before a power cut (main.c hangup)
        for kind in ("stream_lowered", "memory_end", "shim_end_fallback", "clock", "vwin", "video_gap", "finish",
                     "no_dial_archives", "stream-aac3", "stream_setup", "video_start", "maxtx", "video_hold",
                     "bt_sniff", "bt_state"):
            self.assertEqual(cls.get(kind), "key", kind)

    def test_session_end_and_exit_leave_the_outcome_and_the_loss_counts(self):
        """adv14b2 codex L4, Fable F3: with the borrow spent, a refused finish and the pending dropped count
        must not both vanish: the session's end (and an orderly exit) writes one short uncharged row with the
        count, the end and whether the finish row itself was lost; nothing when nothing is pending."""
        source = (Path(__file__).resolve().parents[2] / "daemon/storage.c").read_text()
        room = int(re.search(r"BURST_BYTES = (\d+)", source)[1]) + int(re.search(r"KEY_DEBT = (\d+)", source)[1])
        row = lambda i, size=100: f"radio n={i:03d} pad=".ljust(size - len("1000000000 ") - 1, "x")
        # the credit and the borrow spent to the byte, then one row more
        fill = [row(i) for i in range(room // 100)] + ([row(998, room % 100)] if room % 100 else []) + [row(999)]
        # the fill's last row is refused and writes the count alone (once a minute); the rest stays pending
        # The second spend ends a few bytes short of the borrow floor (the admitted exit row spent some
        # refill), so one minimal radio row drains below the 31-byte exit row's reach before it.
        rows = self.rows_at(fill + ["bca first=1", "bca second=1", "finish reason=disconnected failures=0",
                                    "!final disconnected", "+1000000", "exit reason=sigterm", "!final exit"]
                            + fill + [row(997, 28)]
                            + ["bca third=1", "exit reason=sigterm", "!final exit"])
        self.assertNotIn("finish reason=disconnected failures=0", rows)
        counts = [r for r in rows if r.startswith("log_rate_limited")]
        self.assertEqual(counts, ["log_rate_limited dropped=1 bulk=0",
                                  "log_rate_limited dropped=3 bulk=0 end=disconnected end_row=dropped",
                                  "log_rate_limited dropped=1 bulk=0",
                                  "log_rate_limited dropped=3 bulk=0 end=exit end_row=dropped"])
        # nothing pending and the exit row written: no final row
        self.assertEqual(rows.count("exit reason=sigterm"), 1)
        self.assertEqual(rows[-1], counts[-1])

    def test_a_memory_step_the_budget_refused_is_written_in_the_next_free_minute(self):
        """aap_service grows 1 MiB in a minute whose detail rows the spent credit refuses, then stays: the
        step must appear in the next minute that has room (the remembered value moves only with a written
        row; before, the refused row had already moved it and the plateau was never reported)."""
        service = LINUX_PID_LIMIT + 3733
        base = self.root / "procs"
        for m, rss in ((0, 7496), (1, 8520), (2, 8520)):
            proc = base / str(m)
            for pid, comm in ((service, "aap_service"), ("daemon", "waa-daemon")):
                task = proc / str(pid)
                task.mkdir(parents=True)
                fields = ["S"] + ["0"] * 19
                fields[19] = "499"
                (task / "stat").write_text(f"{pid} ({comm}) {' '.join(fields)}\n")
                (task / "cmdline").write_bytes(b"x\0")
                (task / "status").write_text(f"VmRSS: {rss if pid == service else 1100} kB\nVmHWM: 9000 kB\n")
        r = subprocess.run([FIXTURE, "memstep", "-"], cwd=self.root, env=dict(self.env, FIXTURE_PROC=str(base)),
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        rows = [x.split(" ", 1)[1] for x in (self.root / "daemon.log").read_text().splitlines()]
        memory = [x for x in rows if x.startswith("memory ")]
        self.assertTrue(memory[0].startswith("memory sample=active kib="), memory)
        self.assertIn(f"aap_service.{service}:7496/9000", memory[0])
        self.assertEqual(memory[1:], [f"memory rss_kib=aap_service.{service}:8520"], rows[-12:])

    def test_oem_filter_keeps_d2_lines(self):
        # adv3 D2 (claude-b F2): the shapes of adv3/claude-b/work/filter/lines.log.
        keep = [
            "00:10:00.000 BDS[1494] Info (bds_bluegoservicemanager.c:1 BDS_BluegoServiceManager_Event) Disconnected the service on hciError 5 with status: User-Terminated (3)",
            "00:10:00.010 BDS[1494] Info (bds_servicemanager.c:1 serviceStateEnabled) Disconnected with status: Disconnected (2)",
            "00:10:00.020 BDS[1494] Error (bds_x.c:1 f) authentication failed for service",
            "00:10:00.030 kernel[] Error (: ) [ 100.000000] wl12xx: ERROR No SSID in beacon!",
            "00:10:00.035 kernel[] Error (: ) [ 100.050000] wl12xx: ERROR missing hidden SSID",
            "00:10:00.040 kernel[] Error (: ) [ 100.100000] wl12xx: ERROR SCAN failed",
            "00:10:00.050 Std[] Info (: ) INF::VIDEOSINKCB::785::Successfully started the video player",
            "00:10:00.060 Std[] Info (: ) INF::VIDEOSINK::376::Successfully set video focus to projection state. bIsSolicited:1",
        ]
        drop = ["00:10:00.070 Std[] Info (: ) INF::AAP_XML::555::/aap_attributes/head_unit/model = Fixture Unit",
                "00:10:00.075 BLM_NMS[600] Info (nms.c:10 f) scan result SSID: FixtureHome"]
        oem = self.root / "running_log"
        oem.write_text("".join(line + "\n" for line in keep + drop))
        klog = self.root / "klog"
        klog.write_text("<3>[  100.000000] wl12xx: ERROR got a null SSID from beacon/bss\n")
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(klog))
        self.run_fixture("snapshot", "incident")
        snap = (self.root / "volatile.snap").read_text()
        for event in ("hciError=5", "Disconnected with status", "authentication failed",
                      "No SSID in beacon!", "missing hidden SSID", "SCAN failed",
                      "Successfully started the video player", "bIsSolicited=1"):
            self.assertIn(event, snap)
        self.assertIn("got a null SSID from beacon/bss", snap)
        for line in drop:
            self.assertNotIn(line.split(") ", 1)[1], snap)

    def test_kernel_section_names_the_driver_event(self):
        # v188f finding 2: fixed wl12xx/mac80211/rfkill message constants, opposite
        # states apart, an unlisted driver error as ERROR, an oops frame as backtrace,
        # and nothing after the phrase.
        # The addresses are synthetic, locally administered.
        ring = ["wl12xx: ERROR command complete timeout", "wl12xx: ERROR ELP wakeup timeout",
                "wl12xx: ERROR Tx stuck", "wl12xx: ERROR command timed out",
                "wl12xx: ERROR failed to initiate cmd remove peer",
                "wl12xx: watchdog interrupt received! continue with recovery",
                "wl12xx: Reading FW panic log", "Powering on wl12xx", "Powering off wl12xx",
                "wl12xx: removing interface 02:00:00:00:00:01",
                "ADDRCONF(NETDEV_UP): wlan0: link is not ready",
                "ADDRCONF(NETDEV_CHANGE): wlan0: link becomes ready",
                "wlan0: moving STA 02:00:00:00:00:02 to state 3", "wl12xx: state: 2",
                "wl12xx: ERROR synthetic unlisted failure 1234",
                "WARNING: at drivers/net/wireless/wl12xx/main.c:1 wl12xx_queue_recovery_work+0x1/0x2()",
                "[<bf000010>] (wl1271_cmd_send+0x1/0x2 [wl12xx]) from [<bf000020>] (wl12xx_cmd_remove_peer+0x1/0x2)",
                "rfkill: Bluetooth RF turn on", "rfkill: Bluetooth RF turn off"]
        expected = ["wl12xx: ERROR command complete timeout", "wl12xx: ERROR ELP wakeup timeout",
                    "wl12xx: ERROR Tx stuck", "wl12xx: ERROR command timed out",
                    "wl12xx: ERROR failed to initiate cmd remove peer", "wl12xx: watchdog interrupt received",
                    "wl12xx: Reading FW panic log", "wl12xx: Powering on", "wl12xx: Powering off",
                    "wl12xx: removing interface", "wlan0: link is not ready", "wlan0: link becomes ready",
                    "wlan0: moving STA state=3", "wl12xx: event state=2", "wl12xx: ERROR", "wl12xx: WARNING",
                    "wl1271: backtrace", "Bluetooth: RF turn on", "Bluetooth: RF turn off"]
        klog = self.root / "klog"
        klog.write_text("".join(f"<3>[   20.{i:06}] {line}\n" for i, line in enumerate(ring)))
        self.env.update(WAA_OEM_LOG=str(self.root / "absent"), WAA_KLOG_FILE=str(klog))
        self.run_fixture("snapshot", "incident")
        snap = (self.root / "volatile.snap").read_text()
        rows = snap[snap.index("[kernel]\n") + 9:snap.index("[decisions]\n")].splitlines()
        self.assertEqual(rows[:-1], [f"<3>[   20.{i:06}] {e}" for i, e in enumerate(expected)])
        self.assertNotIn("02:00:00", snap)
        self.assertFalse(any(w in r for r in rows for w in ("1234", "synthetic", "bf0000", "cmd_send")))

    def test_kernel_evidence_in_a_quiet_session_reaches_flash(self):
        # adv3 D3 (claude-b F3): the kernel tail is part of the comparison; an
        # OOM kill in a quiet session rewrites the snapshot, the OEM log alone not.
        klog, oem = self.root / "klog", self.root / "running_log"
        klog.write_text("<6>[   10.000000] wlcore: firmware booted\n")
        oem.write_text("00:00:01.000 BLM_AAPA[1] Info (a.c:1 f) row 1\n")
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(klog))
        snap = self.root / "volatile.snap"
        self.run_fixture("snapshot", "live")
        inode = snap.stat().st_ino
        with oem.open("a") as f:
            f.write("00:00:02.000 BLM_AAPA[1] Info (a.c:1 f) row 2\n")
        self.run_fixture("snapshot", "live")
        self.assertEqual(snap.stat().st_ino, inode, "an OEM-only change rewrote the snapshot")
        with klog.open("a") as f:
            f.write("<3>[  600.000000] Out of memory: Killed process 1234 (jciAAPA)\n")
        self.run_fixture("snapshot", "live")
        self.assertNotEqual(snap.stat().st_ino, inode)
        self.assertIn("Out of memory killed_pid=1234", snap.read_text())

    def test_rolling_snapshot_written_before_first(self):
        # adv3 D4 (claude-b F6b): when only one file fits, the rolling snapshot is it.
        self.env["FIXTURE_FAIL_FIRST"] = "1"
        self.run_fixture("snapshot", "first:tcp-timeout", rc=1)
        self.assertIn("event=tcp-timeout", (self.root / "volatile.snap").read_text())
        self.assertFalse((self.root / "volatile.first").exists())

    def test_oem_filter_round4(self):
        # adv4 E3: the radio owners' real zones NMS and Generic/blm_nms (fable-b); the
        # BLM's saved-device lists masked (fable-b N2); vehicle-state and
        # touch rows dropped (opus-a E3). Line shapes of the car; values invented.
        keep = [
            # adv5 fable-a 3: the receiver's wireless endpoint and socket errors.
            ("00:40:00.400 Std[] Info (: ) INF::WIFI::77::Wifi projection endpoint is registered",
             "Wifi projection endpoint is registered"),
            ("00:40:00.410 Std[] Info (: ) ERR::OSAL_SOCKET::90::Socket connect failed. Errno: 113.",
             "Socket connect failed errno=113"),
            # adv5 opus-b E-c1: BCA's side of the receiver's Bluetooth start.
            ("00:40:00.500 BCA[2210] Info (bca_aapa_handler.c:80 BCA_StartBtConnection_cb) enter",
             "BCA_StartBtConnection_cb"),
            ("00:40:00.510 BCA[2210] Info (bca_aapa_handler.c:60 BCA_AOASessionStatus_cb) enable 1",
             "BCA_AOASessionStatus_cb enable=1"),
            ("00:40:00.520 BCA[2210] Info (bca_state_machine.c:700 bcaEventQueueThread) Posting Event:(41)-"
             "(BCA_AAPA_START_BT_CONNECTION) to State:(bcaIdleConnectibleState)",
             "BCA_AAPA_START_BT_CONNECTION event=41"),
            ("00:40:01.000 NMS[700] Info (nms_list.c:9 NMS_Dump_Net) Interface Name[wlan0] MAC Address[a2:fc:3:d4:e5:6]",
             "Interface wlan0"),
            ("00:40:01.100 Generic[800] Info (blm_nms_hsm.cpp:10 stateTran) BlmNmsHSM:::[ STATE TRAN (Disconnected) ]",
             "STATE TRAN (Disconnected)"),
            ("00:40:02.000 BLM_AAPA[777] Info (AapConnectionManager.cpp:20 SetDeviceSettings) Set DeviceSettings : "
             "setStr=1d234e56,ABCD1234EF,0,1,,R5CY0000000T,2,3, done", "SetDeviceSettings"),
            ("00:40:02.100 BLM_AAPA[777] Info (AapConnectionManager.cpp:21 ReceiveDeviceSettings) ReceiveDeviceSettings: "
             "settingsBuf=1d234e56,AB12,0,1,", "ReceiveDeviceSettings"),
        ]
        drop = [
            # adv5 fable-a 1: class 0x20 stack lines (need logLevel "sparse"),
            # A2DP stream security, and receiver modules that do not exist.
            "00:40:00.000 BLUEGO[1494] Info (bgmgr.c:1 bgmgr_Worker) Not in pairing mode, this is a just works pairing",
            "00:40:00.020 BLUEGO[1494] Info (bgmgr.c:3 bgmgr_Worker) Link key not valid or pairing not allowed, consider repairing!",
            "00:40:00.030 BLUEGO[1494] Info (a2dp.c:4 A2dpStream) Stream Security set",
            "00:40:00.040 Std[] Info (: ) ERR::SSL::40::certificate is not yet valid",
            # adv6 fable-a: the stock pairing PIN line (kept before by "Authenticat").
            "00:40:00.045 BDS[1494] Info (bds_device.c:7 deviceCommandAuthenticate) PIN: 482913",
            "00:40:00.050 Std[] Info (: ) INF::OSAL_THREAD::91::Thread create succeded. Thread ID = 0x1",
            "00:40:00.060 Std[] Info (: ) INF::WIFI::78::Initializing wifi projection endpoint with BSSID=x, SSID=y, PWD=z, security type=8",
            "00:40:00.600 BCA[2210] Info (bca_state_machine.c:701 bcaEventQueueThread) Posting Event:(7)-"
            "(BCA_HMI_SOME_EVENT) to State:(bcaIdleConnectibleState)",
            "00:40:03.000 Generic[800] Info (aal_mixer.c:5 f) mixer level 3",
            "00:40:03.100 BLM_NMS[600] Info (x.c:1 f) mode wlan0 idle",
            "00:40:03.200 BLM_AAPA[777] Info (VehicleDataManagerDbusVbsBcm.cpp:40 VbsBcmGearPosWk) cb called. gearPos = 3",
            "00:40:03.300 BLM_AAPA[777] Info (VehicleDataManagerSendGearInfo.cpp:41 SendGearInfo) AAP_SENSOR_GEAR send. eGear[3]",
            "00:40:03.400 BLM_AAPA[777] Info (VehicleDataManagerSendDriveLevel.cpp:42 NotifyConnectionManager) call NotifyDriveLevel 1",
            "00:40:03.500 BLM_AAPA[777] Info (RaceAap.cpp:43 SendTouchInput) aap_send_touch_input returns 0",
        ]
        oem = self.root / "running_log"
        oem.write_text("".join(line + "\n" for line in [k for k, _ in keep] + drop))
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(self.root / "absent"))
        self.run_fixture("snapshot", "incident")
        snap = (self.root / "volatile.snap").read_text()
        part = snap[snap.index("[oem]\n"):snap.index("[kernel]\n")]
        for _, shown in keep:
            self.assertIn(shown, part)
        for line in drop:
            self.assertNotIn(line.split(") ", 1)[1], part, line)
        for secret in ("1d234e56", "R5CY0000000T", "ABCD1234EF", "a2:fc"):
            self.assertNotIn(secret, snap)

    def test_oem_filter_on_the_owners_real_logs(self):
        """Check privacy, allowed row shapes and connection coverage on real logs.

        Segment density varies with stock rotation and the events in a drive.
        The dense snapshot test checks the 16 KiB tail budget at publication.
        Report only counts and shapes from this private corpus.
        """
        import io, tarfile
        default = Path(subprocess.run(["git", "rev-parse", "--path-format=absolute", "--git-common-dir"],
                                      cwd=Path(__file__).parent, capture_output=True, text=True).stdout.strip()).parent
        logs = Path(os.environ.get("WAA_VEHICLE_LOGS", default / "aa-dr/private-data/vehicle-logs"))
        # Fixed export layouts only, never a recursive scan.
        bundles = [b for pat in ("*/mx5dr-logs-*.tar", "*/logs/mx5dr-logs-*.tar", "*/unpacked/mx5dr-logs-*.tar",
                                 "*/logs/*/aa-dr/mx5dr-logs-*.tar.gz") for b in sorted(logs.glob(pat))]
        if not bundles and "WAA_VEHICLE_LOGS" not in os.environ:
            self.skipTest("the owner's exported logs are not on this machine")
        seen, data = set(), bytearray()
        for bundle in bundles:
            with tarfile.open(bundle) as t:
                for m in t:
                    if not (m.isfile() and "/oem-logs/running/log_" in m.name and m.name.endswith(".tar.gz.txt")):
                        continue
                    raw = t.extractfile(m).read()
                    digest = hashlib.sha256(raw).digest()
                    if digest in seen:
                        continue
                    seen.add(digest)
                    with tarfile.open(fileobj=io.BytesIO(raw)) as inner:
                        for im in inner:
                            if im.isfile():
                                data += inner.extractfile(im).read()
        self.assertTrue(data, "no OEM segments in the specified vehicle logs")
        out = subprocess.run([FIXTURE, "filter", "-"], input=bytes(data), capture_output=True, timeout=300)
        self.assertEqual(out.returncode, 0)
        kept = out.stdout.decode("latin-1").splitlines()
        mac = re.compile(r"(?<![0-9A-Za-z])[0-9a-fA-F]{1,2}([:-])[0-9a-fA-F]{1,2}(\1[0-9a-fA-F]{1,2}){4}(?![0-9A-Za-z])")
        # Content rules from snapshot.c (zones, kernel_line, bca_line).
        # Check each retained row independently of how often the car logs it.
        shapes = {
            "kernel": re.compile(r"wl1271|wl12xx|wlcore|cfg80211|mac80211|mmc|"
                                 r"Bluetooth|rfcomm|oom-killer|Out of memory|wlan0", re.I),
            "AUDIO_MGR": re.compile(r"methodName: (?:audioActive|onModeChange|onAudioFocusChange|"
                                    r"onRequestAudioFocusResult)"),
            "VBS_BUS_AM": re.compile(r"SetMute|SetUnMute|EventMute_On|EventMute_Off"),
            "BLM_TIME": re.compile(r"blm_time_event"),
            "Generic": re.compile(r"blm_nms"),
            "Std": re.compile(r"::(?:AAP_SESSION|AAP_SESS_WORK|SESSION_CB|CC_IFACE|CC_CTRL|"
                              r"TRANS_|VIDEOSINK|WIFI|ADSINK_CB|AUDIO_SINK)|ERR::OSAL_SOCKET::"),
            "BLUEGO": re.compile(r"serial|BGSPP|SPP_|ServiceConnect|Authenticat", re.I),
            "BDS": re.compile(r"Service Connected|Connected the service|Service Disconnected|"
                              r"SIGOUT_CONNECT|SIGOUT_DISCONNECT|AA Wireless|Serial|Authenticat|"
                              r"Pairing|hciError|Disconnected with status", re.I),
        }
        zones = collections.Counter()
        bad = collections.Counter()
        disconnects = b"\n".join(row for row in data.split(b"\n")
                                 if b" BDS[" in row and b"disconnected the service" in row.lower())
        projected = subprocess.run([FIXTURE, "filter", "-"], input=disconnects + b"\n",
                                   capture_output=True, check=True).stdout.splitlines()
        self.assertTrue(projected)
        self.assertFalse(any(b"Disconnected the service" not in r or b" Connected the service" in r
                             for r in projected), "BDS disconnect mislabelled")
        bare = collections.Counter()
        unexpected_shapes = collections.Counter()
        for row in kept:
            verdict, line = row.split(" ", 1)
            zone = line.split(" ", 2)[1].split("[")[0]
            zones[zone] += 1
            if re.fullmatch(r"\S+ \S+(?: (?:Info|Warn|Error|Debug|Fatal))?(?: (?:\w+: )?event)?", line):
                bare[zone] += 1
            shape = shapes.get(zone)
            if shape and not shape.search(line):
                unexpected_shapes[zone] += 1
            if any(not m.group(0).startswith("xx") for m in mac.finditer(line)):
                bad["mac", zone] += 1
            if re.search(r"[0-9a-fA-F]{12,}", line):
                bad["hex", zone] += 1
            if verdict != "3" and re.search(r"\d{7,}", line):
                bad["digits", zone] += 1
            # The product's own never-list spellings ("ifcName = wlan0" is an interface).
            if re.search(r"(?i)(?<!method)name:|name=|name :|linkkey|EntryLogInfo|devmgrID|ATPRINT|\+CL(CC|IP)", line):
                bad["name/key/AT", zone] += 1
        print(f"\nreal corpus: {len(seen)} segments, {len(data)} bytes, kept {len(kept)}: {sorted(zones.items())}",
              flush=True)
        for zone in sorted(zones):
            print(f"{zone} rows={zones[zone]} bare={bare[zone]}")
        self.assertFalse({z: n for z, n in bare.items() if n > .03 * zones[z]})
        print("widest OEM row including newline =", max(len(row.split(" ", 1)[1]) + 1 for row in kept))
        self.assertLessEqual(max(len(row.split(" ", 1)[1]) + 1 for row in kept), 383)
        self.assertEqual(unexpected_shapes, collections.Counter(), "unexpected OEM row shapes (counts by tag)")
        self.assertEqual(bad, collections.Counter(), "privacy invariant broken (counts by kind and zone)")
        required = {"AAPVIDEO", "AUDIO_MGR", "BCA", "BDS", "BLM_AAPA", "BLM_TIME", "BLUEGO", "Generic",
                    "MMUI_ANDROIDAUTO", "NMS", "Std", "VBS_BUS_AM", "hostapd", "kernel"}
        self.assertEqual(required - zones.keys(), set(), "expected OEM tags missing")
        self.assertEqual(zones.keys() - (required | {"udhcpd"}), set(), "unexpected OEM tags")
        # A keep word with no real line is either dead on this car (adv5
        # fable-a 1: the level, or a module that does not exist) or waits for
        # an event these logs do not have. Only the second may stay, named.
        # (BLUEGO's BGSPP and SPP_ serial-port lines first came with cmu-20261123-f7c4,
        # BDS's bds_serialport.c lines with cmu-20261123-q9BT: a stock segment that holds the service-16 connection.)
        not_yet = {
            ("BLUEGO[", "Authenticat"): "printed on an authentication event: no pairing or failure in these logs",
            ("BDS[", "Authenticat"): "authentication loss or bond removal: none in these logs",
            ("BDS[", "Pairing"): "pairing events: the phone was paired before these logs",
        }
        words = subprocess.run([FIXTURE, "words", "-"], capture_output=True, text=True, check=True).stdout
        words = [w.split("\t") for w in words.splitlines()]
        hits = collections.Counter()
        for row in kept:
            line = row.split(" ", 1)[1]
            field, low = line.split(" ", 2)[1], line.lower()
            for tag, nocase, word in words:
                public = "blm_nms" if word == " (blm_nms" else word
                if field.startswith(tag) and (public.lower() in low if nocase == "1" else public in line):
                    hits[tag, word] += 1
        silent = {(tag, word) for tag, _, word in words if not hits[tag, word]}
        self.assertEqual(silent, set(not_yet), "keep words without a real line, against the named list")
        # adv5 fable-b 1: each connection stage keeps at least one line (a
        # filter that drops the activation stages must fail here).
        stages = {
            "session start": r" BLM_AAPA\[\d+\] .*StartSession",
            "session status": r" BLM_AAPA\[\d+\] .*SessionStatusCb",
            "connect mode": r" BLM_AAPA\[\d+\] .*SelectConnectMode",
            "projection status": r" BLM_AAPA\[\d+\] .*ProjectionStatusCb",
            "start-Bluetooth": r" BLM_AAPA\[\d+\] .*StartBTConnection",
            "activate": r" BLM_AAPA\[\d+\] .*ActivateAapSession",
            "deactivate": r" BLM_AAPA\[\d+\] .*DeactivateAapSession",
            "BCA StartBtConnection": r" BCA\[\d+\] .*BCA_StartBtConnection_cb",
            "BCA session status": r" BCA\[\d+\] .*BCA_AOASessionStatus_cb",
            "BCA AAPA posting": r" BCA\[\d+\] .*BCA_AAPA_START_BT_CONNECTION event=\d+",
            "BCA pairing wait": r" BCA\[\d+\] .*BT pairing request",
            "Handsfree connected": r" BCA\[\d+\] .*Handsfree CONNECTED",
            "Handsfree status": r" BCA\[\d+\] .*BCA_sendConnectionStatusResp service=1 ",
            "Bluetooth service connected": r" BDS\[\d+\] .*Service Connected",
            "receiver session": r" Std\[\] .*::AAP_SESSION::",
            "receiver video sink": r" Std\[\] .*::VIDEOSINK",
            "Handsfree status signal": r" BCA\[\d+\] .*BCA_SendSignal_ConnectionStatusResp service=1 status=\d+ device=\d+",
            "stack service connect result": r" BDS\[\d+\] .*Connected the service",
            "Wi-Fi interface": r" Generic\[\d+\] .*WifiIfcId=\d+",
        }
        missing = [stage for stage, shape in stages.items()
                   if not any(re.search(shape, row) for row in kept)]
        self.assertEqual(missing, [], "connection stages with no kept line")

    def test_kernel_section_on_the_owners_real_logs(self):
        """The [kernel] section from the owner's exported kernel rings (v188f finding 2).

        Each distinct kernel-log.txt / dmesg.out.txt member's newest 16 KiB goes
        through the product path as klogctl would return it. Report only counts.
        """
        import tarfile
        default = Path(subprocess.run(["git", "rev-parse", "--path-format=absolute", "--git-common-dir"],
                                      cwd=Path(__file__).parent, capture_output=True, text=True).stdout.strip()).parent
        logs = Path(os.environ.get("WAA_VEHICLE_LOGS", default / "aa-dr/private-data/vehicle-logs"))
        bundles = [b for pat in ("*/mx5dr-logs-*.tar", "*/logs/mx5dr-logs-*.tar", "*/unpacked/mx5dr-logs-*.tar",
                                 "*/logs/*/aa-dr/mx5dr-logs-*.tar.gz") for b in sorted(logs.glob(pat))]
        if not bundles and "WAA_VEHICLE_LOGS" not in os.environ:
            self.skipTest("the owner's exported logs are not on this machine")
        seen, rings = set(), []
        for bundle in bundles:
            with tarfile.open(bundle) as t:
                for m in t:
                    if m.isfile() and m.name.rsplit("/", 1)[-1] in ("kernel-log.txt", "dmesg.out.txt"):
                        raw = t.extractfile(m).read()
                        if hashlib.sha256(raw).digest() not in seen:
                            seen.add(hashlib.sha256(raw).digest())
                            rings.append(raw[-16384:])
        self.assertTrue(rings, "no kernel logs in the specified vehicle logs")
        klog = self.root / "klog"
        self.env.update(WAA_OEM_LOG=str(self.root / "absent"), WAA_KLOG_FILE=str(klog))
        stamp = re.compile(r"^(?:<\d>)?\[ *\d+\.\d+\] ")
        mac = re.compile(r"(?<![0-9A-Za-z])[0-9a-fA-F]{1,2}([:-])[0-9a-fA-F]{1,2}(\1[0-9a-fA-F]{1,2}){4}(?![0-9A-Za-z])")
        rows, bare, bad, widest = 0, collections.Counter(), collections.Counter(), 0
        for ring in rings:
            klog.write_bytes(ring)
            self.run_fixture("snapshot", "incident")
            snap = (self.root / "volatile.snap").read_bytes().decode("latin-1")
            section = snap[snap.index("[kernel]\n") + 9:snap.index("[decisions]\n")]
            kept = section.splitlines()[:-1]
            self.assertTrue(section.splitlines()[-1].startswith("matched_lines="))
            self.assertLessEqual(len("".join(r + "\n" for r in kept).encode("latin-1")), 8192)
            for row in kept:
                rows += 1
                widest = max(widest, len(row) + 1)
                body = stamp.sub("", row)
                if body.endswith(": event"):
                    bare[body] += 1
                for kind, pattern in (("mac", mac), ("ipv4", re.compile(r"\d{1,3}(?:\.\d{1,3}){3}")),
                                      ("digits", re.compile(r"\d{6,}")), ("quote", re.compile("[\"']")),
                                      ("non-ascii", re.compile(r"[^\x20-\x7e]"))):
                    if pattern.search(body):
                        bad[kind] += 1
        print(f"\nreal kernel rings: {len(rings)} members, {rows} rows, bare {sum(bare.values())} "
              f"{sorted(bare.items())}, widest {widest}", flush=True)
        self.assertGreater(rows, 0)
        self.assertLessEqual(widest, 383)
        self.assertEqual(bad, collections.Counter(), "privacy invariant broken (counts by kind)")
        self.assertLessEqual(sum(bare.values()), .03 * rows, "kernel rows that name no event")

    def test_snapshot_reads_the_rotated_shim_log_first(self):
        # adv2 fable-a: the shim rotates log -> log.1; the start of a session
        # can be there. Oldest first, both within the one shim budget.
        key = "0123456789abcdef0123456789abcdef"
        shim = self.root / "shim"
        shim.mkdir(mode=0o700)
        (shim / "log.1").write_text("1 ev older rotated row\n" + f"2 ev {key}\n" + "3 ev x\n" * 9000
                                    + "4 ev end of log.1\n")
        (shim / "log").write_text("5 ev newest row\n")
        self.run_fixture("snapshot", "incident")
        snap = (self.root / "volatile.snap").read_text()
        self.assertLess(snap.index("[log.1]\n"), snap.index("4 ev end of log.1"))
        self.assertLess(snap.index("4 ev end of log.1"), snap.index("[log]\n"))
        self.assertLess(snap.index("[log]\n"), snap.index("5 ev newest row"))
        self.assertNotIn(key, snap)
        shim_part = snap[snap.index("[log.1]\n"):snap.index("[hostapd.log]\n")]
        self.assertLessEqual(len(shim_part.encode()), 16384 + 32)
        # A full current log leaves nothing for log.1.
        (shim / "log").write_text("6 ev current\n" * 2000)
        self.run_fixture("snapshot", "full")
        snap = (self.root / "volatile.snap").read_text()
        self.assertNotIn("end of log.1", snap)
        self.assertIn("[log.1]\n[log]\n", snap)

    def test_first_failure_snapshot_survives_the_boot(self):
        # adv2 E5: the first failure of a boot keeps its own copy; later
        # snapshots (failures included) and an exit never overwrite it.
        key = "0123456789abcdef0123456789abcdef"
        shim = self.root / "shim"
        shim.mkdir(mode=0o700)
        (shim / "log").write_text(f"1 ev failure context\n2 ev {key}\n")
        first, snap = self.root / "volatile.first", self.root / "volatile.snap"
        self.run_fixture("snapshot", "live")
        self.run_fixture("snapshot", "probe")
        self.assertFalse(first.exists(), "a routine checkpoint is not a failure")
        self.run_fixture("snapshot", "first:tcp-timeout")
        kept = first.read_bytes()
        self.assertIn(b"event=tcp-timeout\n", kept)
        self.assertIn(b"1 ev failure context", kept)
        self.assertNotIn(key.encode(), kept)
        (shim / "log").write_text("3 ev later\n")
        for event in ("first:phone-silent", "live", "exit"):
            self.run_fixture("snapshot", event)
        self.assertEqual(first.read_bytes(), kept)
        self.assertIn(b"event=exit\n", snap.read_bytes())
        self.run_fixture("rotate", "next-boot")
        self.assertEqual((self.root / "volatile.first.1").read_bytes(), kept)
        self.assertFalse(first.exists())

    def test_changing_oem_tail_alone_does_not_rewrite(self):
        # adv2 E8: the OEM/kernel tails always differ; same event, shim tail and
        # decisions must not cost a rewrite (nor the scan) every minute.
        oem = self.root / "running_log"
        oem.write_text("00:00:01.000 BLM_AAPA[1] Info (a.c:1 f) projection row 1\n")
        self.env.update(WAA_OEM_LOG=str(oem))
        snap = self.root / "volatile.snap"
        self.run_fixture("snapshot", "live")
        inode = snap.stat().st_ino
        for i in range(2, 5):
            with oem.open("a") as f:
                f.write(f"00:00:0{i}.000 BLM_AAPA[1] Info (a.c:1 f) projection row {i}\n")
            self.run_fixture("snapshot", "live")
        self.assertEqual(snap.stat().st_ino, inode)
        self.assertNotIn("00:00:04.000 BLM_AAPA[1]", snap.read_text())
        self.run_fixture("snapshot", "first:tcp-timeout")
        self.assertIn("00:00:04.000 BLM_AAPA[1]", snap.read_text())

    def test_credentials_mix_hwrng_and_separate_ssid_draw(self):
        # adv1 C6 (opus-a F3): key = SHA-256 over urandom and the hardware RNG,
        # SSID suffix = SHA-256 over separate urandom bytes.
        urandom, hwrng = bytes(range(1, 37)), bytes(range(100, 132))
        (self.root / "urandom").write_bytes(urandom)
        (self.root / "hwrng").write_bytes(hwrng)
        self.env.update(WAA_URANDOM=str(self.root / "urandom"), WAA_HWRNG=str(self.root / "hwrng"))
        out = subprocess.run([FIXTURE, "credentials", "-"], cwd=self.root, env=self.env,
                             capture_output=True, text=True, check=True).stdout.split()
        key = hashlib.sha256(b"waa-key\0" + urandom[:20] + hwrng).hexdigest()[:32]
        ssid = "Mazda-AA-" + hashlib.sha256(b"waa-ssid\0" + urandom[20:]).hexdigest()[:8]
        self.assertEqual(out, [ssid, key])
        self.assertIn("credentials_generated hwrng_bytes=32", (self.root / "daemon.log").read_text())
        self.assertEqual((self.root / "credentials").read_text(), f"{ssid}\n{key}\n")
        # Without a hardware RNG the key still comes from urandom alone.
        (self.root / "credentials").unlink()
        self.env["WAA_HWRNG"] = str(self.root / "absent")
        out = subprocess.run([FIXTURE, "credentials", "-"], cwd=self.root, env=self.env,
                             capture_output=True, text=True, check=True).stdout.split()
        self.assertEqual(out[1], hashlib.sha256(b"waa-key\0" + urandom[:20]).hexdigest()[:32])
        self.assertIn("credentials_generated hwrng_bytes=-1", (self.root / "daemon.log").read_text())

    def test_only_the_exported_closed_segment_can_be_reclaimed(self):
        old = self.root / 'daemon.log.1'
        old.write_bytes(b'sealed first drive')
        active = self.root / 'daemon.log'
        active.write_bytes(b'still active')
        for payload, survives in ((b'different', True), (old.read_bytes(), False)):
            digest = hashlib.sha256(payload).hexdigest()
            (self.root / 'export.verified').write_text(
                'mx5dr-wireless-export-v1\nmx5dr-logs-test.tar\n' + 'a' * 64 + '\n'
                + digest + '  daemon.log.1\n')
            self.run_fixture('reclaim')
            self.assertEqual(old.exists(), survives)
        self.assertEqual(active.read_bytes(), b'still active')

    def test_upgrade_keeps_both_legacy_logs_and_their_unused_capacity(self):
        old, active = self.root / "daemon.log.1", self.root / "daemon.log"
        old.write_bytes(b"a" * 32768)
        active.write_bytes(b"b" * 32768)
        for _ in range(4):  # about 672 KB each at the rate limit
            self.run_fixture("burst")
        self.assertEqual(old.read_bytes(), b"a" * 32768)
        self.assertTrue(active.read_bytes().startswith(b"b" * 32768))
        self.assertGreater(active.stat().st_size, self.SEG)
        # The legacy share was spent before anything was dropped.
        self.assertNotIn(b"log_rotated_unexported", active.read_bytes())
        self.assertLessEqual(active.stat().st_size + old.stat().st_size, 2 * self.SEG)

    def test_reclaimed_legacy_segment_keeps_the_combined_cap(self):
        # codex-b #6: a legacy 32 KiB sealed log let the active one grow to
        # ~2.47 MiB; a verified export reclaims the small segment, the large
        # log rotates into the sealed slot and the next one takes the rest of
        # the cap. When that rest is full the large sealed log is the oldest
        # segment and goes, named by the marker row (fable-b F6).
        old, active = self.root / "daemon.log.1", self.root / "daemon.log"
        large = 2 * self.SEG - 33141  # 2588299 with the 1.25 MiB segments
        active.write_bytes(b"b" * large)
        self.run_fixture("burst")
        self.assertLessEqual(old.stat().st_size, 2 * self.SEG - large)
        self.assertNotIn(b"bbbb", old.read_bytes() + active.read_bytes())
        self.assertLessEqual(active.stat().st_size + old.stat().st_size, 2 * self.SEG)
        self.assertEqual(active.read_bytes().count(f" log_rotated_unexported bytes={large}\n".encode()), 1)
        self.assertNotIn(b"log_capacity_reached", active.read_bytes())

    def test_receiver_queue_by_inet_diag_on_a_real_kernel(self):
        """The per-second receive queue: one exact inet_diag lookup of the connection
        found once in /proc/net/tcp (a 3.0 kernel walks its whole established hash on
        every read of that file: 131072 buckets on the car). This host's kernel checks
        the request's layout and byte order against a real socket; the car's 3.0 has
        inet_diag and tcp_diag built in (lib/modules/3.0.35/modules.builtin). The same request
        asks for INET_DIAG_INFO (struct tcp_info, the 3.0 layout of the toolchain's linux/tcp.h,
        a prefix of every later kernel's): info=1 is its RTO of at least 200 ms and no
        unacknowledged segment on the server side of this connection."""
        env = dict(self.env, WAA_PROC="/proc", WAA_AP_IP="127.0.0.1")  # the loopback connection is "the AP's"
        r = subprocess.run([FIXTURE, "diag", "-"], cwd=self.root, env=env, capture_output=True, text=True,
                           timeout=30)
        self.assertEqual((r.returncode, r.stdout), (0, "found=1 rxq=1234 info=1\n"), r)

    def context_rows(self, worst, mode="1", variant=None):
        """The fixture's 70-second session (resources.c ring) and its video gap rows."""
        proc = self.root / "proc"
        (proc / "net").mkdir(parents=True, exist_ok=True)
        (proc / "net/tcp").write_text(
            "  sl  local_address rem_address   st tx_queue rx_queue\n"
            "   1: 0135A8C0:14A8 6435A8C0:C350 01 00000000:00000000 00:00000000 00000000 0 0 8 1\n")
        dbg = self.root / "debug"
        (dbg / "ieee80211/phy0/wl12xx").mkdir(parents=True, exist_ok=True)
        (dbg / "ieee80211/phy0/wl12xx/driver_state").write_text(
            "tx_queue_count[0] = 2\nflags = 0x80a\nap_fw_ps_map = 0x8\n")
        (proc / "mounts").write_text(f"none {dbg} debugfs rw 0 0\n")
        (self.root / "wlan/statistics").mkdir(parents=True, exist_ok=True)
        (self.root / "aac").mkdir(mode=0o700, exist_ok=True)
        env = dict(self.env, FIXTURE_DIAG=mode, **({"FIXTURE_CONTEXT": variant} if variant else {}))
        r = subprocess.run([FIXTURE, "context", worst], cwd=self.root, env=env, timeout=60)
        self.assertEqual(r.returncode, 0)
        return [row for row in (self.root / "daemon.log").read_text().splitlines(keepends=True)
                if " video_gap " in row]

    def test_video_gap_context_from_the_per_second_ring(self):
        """Each video gap row carries the daemon's own samples of the second that holds the gap and the
        two before it (resources.c video_gap_context): wlan0 kbit/s, the receiver's queue, and from the
        same per-second inet_diag answer the reply path's RTT, RTO, unacknowledged segments and
        retransmissions per second; led by the latest power-save/Bluetooth read (every 10 s) and its
        age. A gap older than the ring gets none."""
        def second(k):  # what FIXTURE_DIAG and the fixture's rx counter give in session second k
            sec = 1000000 + k
            return dict(kbps=k * 100, rxq=sec % 1000 * 10, rtt=30 + sec % 3, rto=204 + sec % 2, una=sec % 4,
                        tmo=sec % 2, total=sec // 3)
        def ctx(k, state_k, at):
            s = {i: second(i) for i in range(k - 3, k + 1) if i >= 1}
            field = lambda name: "/".join(str(s[i][name]) if i in s else "-" for i in range(k - 2, k + 1))
            rtx = "/".join(str(s[i]["total"] - s[i - 1]["total"]) if i - 1 in s and i in s else "-"
                           for i in range(k - 2, k + 1))
            return (f"ps=1 bt=1 st={int((state_k * 1000 - at) / 1000)} kbps={field('kbps')} tmo={field('tmo')} "
                    f"rtx={rtx} rto={field('rto')} rtt={field('rtt')} una={field('una')} rxq={field('rxq')}")
        gap = "/{}/48213/27/1176/25/1390/1/15000/33"
        rows = self.context_rows(",".join((f"65500{gap.format(1734)}", f"2500{gap.format(900)}",
                                           f"500{gap.format(500)}", f"-100000{gap.format(400)}")))
        tails = [row.split(" quiet=15000", 1)[1] for row in rows]
        self.assertEqual(tails, [
            " " + ctx(66, 61, 65500) + "\n",  # the second 65..66 s holds it; driver_state read at 61 s
            " " + ctx(3, 1, 2500) + "\n",
            " " + ctx(1, 1, 500) + "\n",  # the first second: nothing before it
            "\n",                        # older than the ring: no context
        ])
        self.assertIn(" ps=1 bt=1 st=-4 kbps=6400/6500/6600 tmo=0/1/0 rtx=0/1/0 rto=204/205/204 rtt=32/30/31 "
                      "una=0/1/2 rxq=640/650/660\n", rows[0])
        for row in rows:
            self.assertLessEqual(len(row.split(" quiet=15000 ", 1)[-1]), 151, row)

    def test_video_gap_context_only_from_samples_of_its_own_seconds(self):
        """adv14b2 codex L2: a gap after the ring's newest sample got the last samples' figures; a later
        wired session's gaps got the wireless session's. Each of the three seconds needs a sample of that
        second, the ring ends with the wireless session, and wired rows get no wireless context."""
        gap = "/{}/48213/27/1176/25/1390/1/15000/33"
        rows = self.context_rows(f"100000{gap.format(300)},71500{gap.format(200)}")
        tails = [row.split(" quiet=15000", 1)[1] for row in rows]
        self.assertEqual(tails[0], "\n", rows[0])  # 30 s after the newest sample: nothing of its seconds
        self.assertRegex(tails[1], r"^ ps=1 bt=1 st=-?\d+ kbps=7000/-/- ")  # its own second and the one before unsampled
        (self.root / "daemon.log").unlink()
        rows = self.context_rows(f"65500{gap.format(300)}", variant="wired")
        self.assertEqual(len(rows), 2, rows)
        self.assertIn(" sid=1 ", rows[0])
        self.assertIn(" kbps=", rows[0])
        self.assertTrue(rows[1].endswith(" quiet=15000\n") and " sid=7 " in rows[1], rows[1])

    def test_every_gap_keeps_the_context_of_when_it_was_first_seen(self):
        """adv14b2 codex L1: three gap rows a minute, a ring of 72 s: ten long gaps ending in seconds 10-19 had
        seven rows written a minute or more later, after the ring had moved on, without context; a refused
        row was marked written. Each candidate's context is taken when it is first seen, kept with it, and a
        gap counts as written only when its row was admitted (here the second minute's are refused)."""
        gap = "/{}/48213/27/1176/25/1390/1/15000/33"
        worst = ",".join(f"{(10 + i) * 1000 + 500}{gap.format(2000 - i)}" for i in range(10))
        rows = self.context_rows(worst, variant="long")
        self.assertEqual(len(rows), 10, rows)
        for row in rows:
            self.assertIn(" kbps=", row)
        self.assertEqual(sorted(int(re.search(r" ms=(\d+)", r)[1]) for r in rows), list(range(1991, 2001)))

    def test_a_worsening_session_keeps_the_context_of_every_written_gap(self):
        """adv14c codex C1, Fable F2: each minute's ten gaps longer than the last replace the preload's ten
        longest. Captured gaps pushed out of that list before their row was admitted kept their slots; the 20
        slots filled within minutes and the later, larger gaps were written without context although the ring
        covered them when first seen. A gap that leaves the list gives its slot back."""
        gap = "/{}/48213/27/1176/25/1390/1/15000/33"
        worst = ",".join(f"{(10 + i) * 1000 + 500}{gap.format(1000 - i)}" for i in range(10))
        rows = self.context_rows(worst, variant="worsening")
        # three a minute for seven minutes, the rest of the final ten at the end
        self.assertEqual(len(rows), 7 * 3 + 7, rows)
        missing = [r.split(" video_gap ", 1)[1].split(" size=")[0] for r in rows if " kbps=" not in r]
        self.assertEqual(missing, [])
        self.assertEqual(sorted(int(re.search(r" ms=(\d+)", r)[1]) for r in rows)[-10:], list(range(7091, 7101)))

    def tcp_stall_session(self, variant, extra=None, inputs=None):
        """storage_fixture.c tcpstall: 70 s of a wireless session through its scenario (a held stall, a lost
        one, a silence longer than the cap), main.c's loop honouring link_tick's deadlines; returns the
        printed lookups/reads per moment, the end's fields and the session's daemon.log rows."""
        proc = self.root / "proc"
        (proc / "net").mkdir(parents=True)
        (proc / "net/tcp").write_text(
            "  sl  local_address rem_address   st tx_queue rx_queue\n"
            "   1: 0135A8C0:14A8 6435A8C0:C350 01 00000000:00000000 00:00000000 00000000 0 0 8 1\n")
        (proc / "net/netstat").write_text(
            "TcpExt: TCPTimeouts TCPSpuriousRTOs TCPDSACKRecv TCPLossUndo\nTcpExt: 10 1 2 3\n")
        dbg = self.root / "debug"
        (dbg / "ieee80211/phy0/wl12xx").mkdir(parents=True, exist_ok=True)
        sta = dbg / "ieee80211/phy0/netdev:wlan0/stations/7a:11:22:33:44:55"
        sta.mkdir(parents=True)
        (sta / "flags").write_text("AUTH\nASSOC\nAUTHORIZED\nWME\n")
        (proc / "mounts").write_text(f"none {dbg} debugfs rw 0 0\n")
        (self.root / "wlan/statistics").mkdir(parents=True)
        (self.root / "aac").mkdir(mode=0o700)
        if inputs:
            (self.root / "aac/inputs").write_text(inputs)
        r = subprocess.run([FIXTURE, "tcpstall", variant], cwd=self.root, capture_output=True, text=True,
                           env=dict(self.env, FIXTURE_DIAG="1", FIXTURE_DBG=str(dbg), **(extra or {})), timeout=120)
        self.assertEqual(r.returncode, 0, r.stderr)
        marks = {int(m[1]): (int(m[2]), int(m[3])) for m in re.finditer(r"t=(\d+) q=(\d+) fw=(\d+)", r.stdout)}
        who = re.search(r"who=\[(.*)\]", r.stdout)[1]
        rows = [row.split(" ", 1)[1] for row in (self.root / "daemon.log").read_text().splitlines()]
        return marks, who, rows

    def test_session_start_window_rows(self):
        """ROWS-BRIEF 2026-12-06: from the accept, 60 s of 100 ms samples in RAM, written only after the window
        closes; the station's counters from the activation; each early stall's car->phone history; the TCP
        counters at both ends. tcp_scenario: the phone held 10.2-12.0 s (no frames, data held in the car's
        receive memory), lost 20.4-23.5 s (retransmissions, duplicates, retries), silent 40-55 s."""
        from runpy import run_path
        (self.root / "sys/phy0").mkdir(parents=True)
        (self.root / "sys/phy0/index").write_text("0\n")
        self.tcp_stall_session("disconnected", {"FIXTURE_STALL_PATH": "1", "FIXTURE_SWIN": "1",
                                                "WAA_IEEE80211_SYS": str(self.root / "sys")})
        lines = (self.root / "daemon.log").read_text().splitlines()
        reader = run_path(str(Path(__file__).resolve().parents[2] / "tools/daemon_rows.py"))
        wins = reader["windows"](lines)
        self.assertEqual([n for _, n in wins], [1])
        w, = wins.values()
        end = w["end"]
        accept, start = int(end["at"]), int(end["at"]) + 600
        # RAM only while it is open: every window row is written at or after its close
        written = [int(r.split()[0]) for r in lines if r.split()[1] in ("swin", "swin_end", "stall_air", "music_air")]
        self.assertGreaterEqual(min(written), accept + 60000)
        self.assertEqual((end["act"], end["end"], end["slots"]), ("600", "time", "600/600"))
        self.assertRegex(end["b"], r"^on:59[0-9]$")
        self.assertEqual((end["ns"], end["nsd"]), ("-/-/10/2", "-/-/0/0"))
        slot = lambda t: w["slots"][(t + 600) // 100]  # scenario time (ms after the activation) to its sample
        self.assertIsNone(slot(-300)["rx"])  # before the activation: no station yet
        self.assertEqual((slot(5000)["rx"], slot(5000)["data_ms"], slot(5000)["rmem_kib"]), (30, 0, 2))
        held = slot(11500)
        self.assertEqual((held["rx"], held["data_ms"], held["rmem_kib"], held["timeouts"]), (0, 1300, 6, 0))
        lost = [slot(t) for t in range(20500, 23500, 100)]
        self.assertTrue(all(s["rx"] == 3 and s["dup"] == 2 for s in lost), lost[:3])
        self.assertEqual(max(s["timeouts"] for s in lost), 3)
        self.assertGreater(sum(s["retry"] for s in lost), 15)
        # the early stalls, each with the existing 10 ms history around it
        ats = {s["at"] - start: s for s in w["stalls"]}
        self.assertEqual(sorted(ats), [10200, 20400, 30400, 40000])
        self.assertTrue(all(s["why"] is None and s["bins"] for s in ats.values()))
        self.assertTrue(any(b["ps"] and b["ps"][0] == 1 for b in ats[10200]["bins"]), ats[10200]["bins"])
        self.assertTrue(any(b["good"] for b in ats[10200]["bins"]))
        self.assertTrue(any(b["result"] and b["result"] >> 24 == 3 for b in ats[20400]["bins"]), ats[20400]["bins"])
        controls = {s["at"] - start: s for s in w["music"] if s["end"] == "data"}
        self.assertIn(23500, controls)
        self.assertNotIn(12000, controls)  # no timeout
        self.assertTrue(controls[23500]["complete"])
        # the existing rows stay: three stall rows and the paths
        self.assertGreaterEqual(sum(r.split()[1] == "stall" for r in lines), 3)
        # the window's code holds no write of its own: rows only through the writer, no sync
        source = (Path(__file__).resolve().parents[2] / "daemon/swin.c").read_text()
        self.assertIsNone(re.search(r"(?<![\w.])(write|open|fopen|fsync|log_sync|fflush)\(", source))

    def test_stall_air_reader_reads_the_writer(self):
        """Codex review of the stall rows (7, 8): the reader takes the row tests/daemon/swin_test.c checks the
        writer for, word for word (a result then its details: m is no hex digit, so they cannot run together),
        and the window numbers that restart at each daemon start stay apart."""
        from runpy import run_path
        reader = run_path(str(Path(__file__).resolve().parents[2] / "tools/daemon_rows.py"))
        writer = ("stall_air n=6 at=6005000 ms=1300 end=data k=1/1 "
                  "b=-520:00000001000000ffp1.40.580,120-,760:0000000000000000r30c0305m30c0305p0.290.-,1400:0000000000000000p0.550.0")
        self.assertIn(f'"{writer[:writer.index(" b=")]} "\n', (Path(__file__).parent / "swin_test.c").read_text())
        self.assertIn(writer.split(" b=")[1], (Path(__file__).parent / "swin_test.c").read_text())
        lines = ["1 startup boot=a", "5 swin_end n=6 at=1 act=- end=time slots=1/1 refused=1", f"6 {writer}",
                 "7 startup boot=b", "9 swin_end n=6 at=2 act=- end=session slots=1/1"]
        wins = reader["windows"](lines)
        self.assertEqual(sorted(wins), [(1, 6), (2, 6)])
        self.assertEqual((wins[(1, 6)]["end"]["end"], wins[(2, 6)]["end"]["end"]), ("time", "session"))
        self.assertEqual(wins[(2, 6)]["stalls"], [])
        bins = wins[(1, 6)]["stalls"][0]["bins"]
        self.assertEqual([b["offset"] for b in bins], [-520, 120, 760, 1400])
        self.assertEqual(bins[0]["ps"], (1, 40, 580))
        self.assertEqual(bins[2]["ps"], (0, 290, None))
        self.assertEqual(bins[3]["ps"], (0, 550, 0))
        # qr05 boot 111 daemon.log:18351, written before the sentinel fix.
        self.assertEqual(reader["air_bin"]("-170:0020020200410004p0.540.4294967286")["ps"], (0, 540, None))
        self.assertEqual(bins[0]["good"], 0x00000001000000ff)
        self.assertEqual(bins[1]["state"], "-")
        self.assertEqual((bins[2]["result"], bins[2]["details"]), (0x30c0305, [0x30c0305]))
        self.assertEqual((bins[3]["result"], bins[3]["details"]), (None, []))

    def test_session_start_window_cost(self):
        """swin_cost.py on this host (run_arm.sh: the same under qemu-arm): one window, its swin_end row."""
        sys.path.insert(0, str(Path(__file__).parent))
        from swin_cost import measure
        got = measure([str(FIXTURE)], self.root)
        self.assertEqual((got["slots"], got["due"], got["found"]), (600, 600, 1))
        self.assertRegex(got["end"]["b"], r"^on:\d+$")  # well under the self-limit on a development host
        print(f"swin sample (host): cpu mean {got['mean']:.0f} us, max {got['cpu_max']} us (the first sample "
              f"included); the accept's lookup cpu {got['find_cpu']} us", flush=True)

    def test_input_windows_locate_sampled_link_faults(self):
        data = ("input1 3733\n1000005000 -1 -1 0 0 1000 1000\n"
                "1000011000 -1 -1 0 0 1000 1000\n1000021500 -1 -1 0 0 1000 1000\n")
        _, _, rows = self.tcp_stall_session("disconnected", inputs=data)
        result, = [r for r in rows if r.startswith("input ")]
        flags = [word.rsplit("/", 1)[1] for word in result.split("worst=")[1].split(",")]
        self.assertEqual(flags, ["00", "10", "11"])  # quiet, held without retransmit, lost

    def test_stall_path_distinguishes_peer_hold_exhaustion_and_local_timer(self):
        (self.root / "sys/phy0").mkdir(parents=True)
        (self.root / "sys/phy0/index").write_text("0\n")
        _, _, rows = self.tcp_stall_session("disconnected", {
            "FIXTURE_STALL_PATH": "1", "WAA_IEEE80211_SYS": str(self.root / "sys")})
        paths = [dict(x.split("=", 1) for x in r.split()[1:]) for r in rows if r.startswith("stall_path ")]
        self.assertEqual(len(paths), 4, "each long event needs a joined path")
        held, lost, timer, capped = paths
        self.assertFalse(any('runs' in path for path in paths), 'a WSH1-only node has no run counts')
        self.assertFalse(any("tx_pool" in p for p in paths), "no frame counts in these driver reads")
        self.assertEqual((held["pm"], held["old"], held["good"]), ("1/5/800", "790", "1790"))
        self.assertEqual((lost["worst"], lost["good"]), ("3/7", "3000"))
        self.assertNotIn("wlim", lost, "the 12-retry failure just before onset belongs to another interval")
        self.assertEqual((capped["wlim"], capped["worst"]), ("1", "0/4"))
        self.assertEqual((held["due"], lost["due"]), ("-1", "-1"))  # probe timer and overdue wrap
        self.assertEqual((timer["good"], timer["due"], timer["ack"]), ("700", "1900", "1900"))
        # The timer sample is the last one before the queue falls. Pair it with
        # the initial write queue, not the empty queue at recovery or log flush.
        self.assertEqual(timer["sock"], "1800/204/1/10")
        self.assertEqual(timer.get("tcp_tx"), "200/858/1/8/2/1/1/30/0")
        self.assertEqual(lost.get("tcp_tx"), "351/351/2/2/0/3/1/0/600")
        for path in (held, capped):
            self.assertNotIn("tcp_tx", path)
        self.assertEqual([r["pic"] for r in paths], ["1840", "3150", "2150", "-1"])

    def test_stall_path_keeps_the_first_complete_queued_driver_sample(self):
        _, _, rows = self.tcp_stall_session("disconnected", {
            "FIXTURE_STALL_PATH": "1", "FIXTURE_TX_POOL": "1"})
        paths = [dict(x.split("=", 1) for x in r.split()[1:]) for r in rows if r.startswith("stall_path ")]
        held, lost, timer, capped = paths
        self.assertTrue(any(r.startswith(f"stall at={lost['at']} ") and " fw=9/9/12 " in r for r in rows))
        self.assertEqual(held.get("tx_pool"), "800/9/9/9/0/28/1")
        self.assertEqual(lost.get("tx_pool"), "1100/9/9/9/2/28/1")  # earlier incomplete sample
        self.assertEqual(timer.get("tx_pool"), "1100/9/9/16/16/28/1")  # first read exceeds 16 IDs
        self.assertNotIn("tx_pool", capped)  # no host backlog

    def test_same_tick_exhaustions_remain_countable_around_onset(self):
        (self.root / "sys/phy0").mkdir(parents=True)
        (self.root / "sys/phy0/index").write_text("0\n")
        _, _, rows = self.tcp_stall_session("disconnected", {
            "FIXTURE_STALL_PATH": "1", "FIXTURE_PEER_RUNS": "1", "WAA_IEEE80211_SYS": str(self.root / "sys")})
        paths = [dict(x.split("=", 1) for x in r.split()[1:]) for r in rows if r.startswith("stall_path ")]
        held, lost, timer, _ = paths
        # Two consecutive 640 ms bins. A run 30 ms before onset survives a
        # higher-retry single failure, and stays out of the in-stall worst.
        self.assertEqual(lost.get("runs"), "-560/9/53/0/0")
        self.assertEqual(timer.get("runs"), "-320/0/0/3/1")
        self.assertEqual(held.get("runs"), "-600/1/10/0/0")
        self.assertEqual((held["pm"], held["old"], lost["worst"], lost["good"]),
                         ("1/5/800", "790", "3/7", "3000"))
        txq = next(r for r in rows if r.startswith("txq "))
        self.assertIn(" run9=2/9", txq, "one qualifying bin outside the stalls, no overlap double-count")

    def test_recovery_at_minute_flush_keeps_later_ack_and_picture(self):
        _, _, rows = self.tcp_stall_session("disconnected", {"FIXTURE_BOUNDARY_JOIN": "1"})
        row, = [r for r in rows if " at=1000059000 " in r and " pic=" in r]
        self.assertIn(" pic=2050", row)
        self.assertIn(" ack_from=2000 ack=3000", row)
        self.assertTrue(row.startswith("stall_path "))

    def test_stall_paths_join_to_their_cores_after_a_missed_socket_sample(self):
        _, _, rows = self.tcp_stall_session("disconnected", {"FIXTURE_ONE_DIAG_MISS": "1"})

        def records(kind):
            return [dict(field.split("=", 1) for field in r.split()[1:]) for r in rows
                    if r.startswith(kind + " ") and " at=1000040000 " in r]

        def key(record):
            return record["at"], record["ms"], record["end"]

        cores, paths = records("stall"), records("stall_path")
        self.assertEqual((len(cores), len(paths)), (2, 2))
        sockets = {key(p): p["sock"] for p in paths}
        self.assertEqual(len(sockets), 2, "join key collapsed two paths during the same silence")
        self.assertCountEqual([(c["ms"], c["end"], sockets[key(c)]) for c in cores],
                              [("2100", "gone", "1000/205/0/1"), ("18000", "cap", "3000/205/0/1")])

    def check_completed_stall_sync(self, rotate=False, previous=False):
        active, sealed = self.root / "daemon.log", self.root / "daemon.log.1"
        if rotate:
            # Replayed boundary: the core fits and later minute rows trigger rotation.
            active.write_bytes(b" " * (self.SEG - 3248 - 1) + b"\n")
        if previous:
            with sealed.open("wb") as f:
                f.truncate(self.SEG)
        trace = self.root / "synced-log"
        trace.touch()
        self.tcp_stall_session("disconnected", {"FIXTURE_BOUNDARY_JOIN": "1", "FIXTURE_STOP_AT_SYNC": "1"})
        found = [(segment, row) for segment in (active, sealed) if segment.exists()
                 for row in segment.read_bytes().splitlines() if b" at=1000059000 " in row]
        self.assertEqual(len(found), 1, "only the completed core is due at this minute sync")
        segment, core = found[0]
        self.assertEqual(segment, sealed if rotate else active)
        self.assertIn(b" stall at=1000059000 ms=2000 end=data ", core)
        self.assertNotIn(b" sock=", core)
        st = segment.stat()
        self.assertIn(f"{st.st_ino} {st.st_size}", trace.read_text().splitlines(),
                      f"{segment.name} containing the completed core was not synced through its last byte")

    def test_completed_stall_survives_power_off_at_minute_sync(self):
        self.check_completed_stall_sync()

    def test_completed_stall_synced_on_first_rotation(self):
        self.check_completed_stall_sync(rotate=True)

    def test_completed_stall_synced_when_replacing_old_segment(self):
        self.check_completed_stall_sync(rotate=True, previous=True)

    def test_legacy_diag_stall_path_explains_missing_history(self):
        (self.root / "sys/phy0").mkdir(parents=True)
        (self.root / "sys/phy0/index").write_text("0\n")
        _, _, rows = self.tcp_stall_session("disconnected", {
            "FIXTURE_STALL_PATH": "1", "FIXTURE_LEGACY_DIAG": "1", "WAA_IEEE80211_SYS": str(self.root / "sys")})
        paths = [r for r in rows if " sock=" in r]
        self.assertEqual(len(paths), 4)
        for row in paths:
            self.assertIn(" history=n/a why=legacy-132", row)

    def test_supported_empty_history_has_no_unsupported_reason(self):
        (self.root / "sys/phy0").mkdir(parents=True)
        (self.root / "sys/phy0/index").write_text("0\n")
        _, _, rows = self.tcp_stall_session("disconnected", {
            "FIXTURE_STALL_PATH": "1", "FIXTURE_EMPTY_HISTORY": "1", "WAA_IEEE80211_SYS": str(self.root / "sys")})
        paths = [r for r in rows if r.startswith("stall_path ")]
        self.assertEqual(len(paths), 4)
        for row in paths:
            self.assertNotRegex(row, r" (history|why|pm|good|worst)=")

    def test_stall_rows_tell_a_held_stall_from_a_lost_one(self):
        """The first drive's car->phone stalls (0.2-1.7 s, one of 4 s that ended the session) could be the
        radio firmware HOLDING frames for a phone it thinks asleep or frames LOST with TCP's backoff on top;
        a driver_state read once in 10 s could not tell. A stall (no inbound data for 300 ms or more, or a
        retransmission timeout in progress, seen at the per-second lookup) is sampled every 100 ms for its
        duration (at most 15 s), driver_state twice a second (at most 20 reads), and ends in ONE row: held
        and lost give different rows."""
        marks, who, rows = self.tcp_stall_session("disconnected")
        lookups = lambda a, b: marks[b][0] - marks[a][0]
        reads = lambda a, b: marks[b][1] - marks[a][1]
        # Outside a stall, the map shares the one-second lookup. The
        # fixture's observation at each first mark can serve one extra read.
        self.assertEqual((lookups(500, 9500), lookups(56500, 59500)), (9, 3))
        self.assertIn(reads(500, 9500), (9, 10), "a separate power-save wake between link samples")
        self.assertIn(reads(56500, 59500), (3, 4), "a separate power-save wake after the stall")
        stalls = [r for r in rows if r.startswith("stall ")]
        self.assertEqual(len(stalls), 3, rows)
        held, lost, capped = (dict(f.split("=", 1) for f in r.split()[1:]) for r in stalls)
        # held: silence 10.2-12.0 s, seen at the 11 s lookup; the phone's bit set at both reads, three frames
        # inside the firmware, two in the host queue, no retransmission, no failed frame
        self.assertEqual({k: held[k] for k in ("ms", "end", "tcp", "ps", "fw", "bt")},
                         dict(ms="1800", end="data", tcp="0/0/0", ps="11", fw="3/3/2", bt="0/2"), stalls[0])
        # beside each read: did wl12xx interrupt since the read before (the driver refreshes the cached map only
        # then)? None in the held stall: both reads stale. The host's own map (ap_ps_map) was clear. The chip's
        # statistics: read at the start, not again 1 s later (the driver's 1 s cache would answer): fx=-
        self.assertEqual((held["psi"], held["aps"], held["fx"]), ("00", "0", "-"), stalls[0])
        self.assertEqual(held["sta"].split("/")[1], "0")
        with self.subTest(contract="core fields"):
            self.assertEqual({k: held.get(k) for k in ("dr", "ar", "una", "ina")},
                             dict(dr="800/0", ar="800/0", una="2/1", ina="800/30"))
        paths = [r for r in rows if " sock=" in r]
        self.assertEqual(len(paths), 3)
        self.assertIn("sock=800/205/0/2", paths[0])
        for row in paths:
            self.assertIn(" history=n/a why=no-node", row)
        # lost: silence 20.4-23.5 s, three timeouts with backoff, frames failed after all their retries, the
        # phone never in power save, nothing held in the firmware
        self.assertEqual({k: lost[k] for k in ("ms", "end", "tcp", "ps", "fw")},
                         dict(ms="3100", end="data", tcp="3/3/3", ps="00000", fw="0/0/5"), stalls[1])
        # fresh reads; the statistics from the stall's start to its end: no exchange expiry, the FCS errors
        # that arrived in the stall (rx_fcs_err is cumulative on this image: the difference of two reads,
        # not the end read's answer), no stuck event, 17 retries, 5 excessive ones
        self.assertEqual((lost["psi"], lost["aps"]), ("11111", "0"), stalls[1])
        exp, fcs, stuck, retry, xretry = map(int, lost["fx"].split("/"))
        self.assertEqual((exp, stuck, retry, xretry), (0, 0, 17, 5), stalls[1])
        # rx_fcs_err is 7*t/1000 in the fixture: the two stall reads are 17 errors apart. A constant
        # counter (FIXTURE_FCS_CONSTANT) gives 0 here.
        self.assertEqual(fcs, 17)
        retried, failed = map(int, lost["sta"].split("/"))
        self.assertGreaterEqual(failed, 4)
        self.assertGreater(retried, int(held["sta"].split("/")[0]))
        # the silence longer than the cap: 15 s of sampling, then nothing until data flows again
        self.assertEqual((capped["end"], capped["ms"], len(capped["ps"])), ("cap", "16000", 20), stalls[2])
        self.assertEqual(capped["bt"], "20/20")
        self.assertEqual(capped["aps"], "20", stalls[2])
        _, cfcs, cstuck, cretry, cxretry = map(int, capped["fx"].split("/"))
        self.assertEqual((cstuck, cretry, cxretry), (0, 0, 0), stalls[2])
        # the capped stall's fresh reads at 40.5 s (283) and 55.5 s (388): 105, not the raw end value
        self.assertEqual(cfcs, 105)
        for row in stalls:
            self.assertNotIn("7a:11", row)
            self.assertNotIn("FIXTURE-NETWORK-NAME", row)
        # in a stall: every 100 ms; driver_state still twice a second (the stall's reads are the 2 Hz ones)
        self.assertEqual((lookups(10500, 12500), reads(10500, 12500)), (2 + 9, 4))
        self.assertEqual((lookups(20500, 23999), reads(20500, 23999)), (3 + 9 + 9 + 5, 7))
        self.assertEqual(reads(40500, 56500), 32)
        self.assertLessEqual(lookups(40500, 56500), 15 * 10 + 1)
        # the minute's link row counts every stall (n/sum ms/longest ms) and the TcpExt counters of a lost
        # head: spurious timeouts, DSACKs received, undone losses (present on the car's 3.0.35)
        link = next(r for r in rows if r.startswith("link "))
        self.assertIn(" stall=3/20900/16000 ", link)
        # the power-save map: samples at 1 / samples / 0->1 edges (the held stall, the long silence) /
        # samples with a wl12xx interrupt since the one before / samples with the host's map set
        ones, n, edges, fresh, host = map(int, re.search(r" ps2=(\d+)/(\d+)/(\d+)/(\d+)/(\d+) ", link).groups())
        self.assertEqual(edges, 2, link)
        self.assertTrue(72 <= n <= 92 and 25 <= ones <= 43 and n - 6 <= fresh + 4 <= n and 24 <= host <= 38, link)
        # the chip's statistics per minute: 3 exchange expiries (in the held stall), the FCS errors that arrived
        # in the minute (rx_fcs_err is cumulative: a difference between reads, not a sum of raw answers, which
        # grew with the counter), the driver's retries; rd=<fw-statistics reads>/<the longest, ms>
        wlfw = next(r for r in rows if r.startswith("wlfw "))
        fx = re.fullmatch(r"wlfw fx=(\d+)/(\d+)/(\d+)/(\d+)/(\d+) rd=(\d+)/(\d+)", wlfw)
        self.assertTrue(fx, wlfw)
        self.assertEqual((fx[1], fx[3], fx[4], fx[5]), ("3", "0", "20", "6"), link)
        # the minute's end read at 60 s is 4,200 from the session baseline, not a sum of reads
        self.assertEqual(int(fx[2]), 420)
        self.assertRegex(link, r" srto=\d+ dsack=\d+ lundo=\d+ ")
        # the end as the connection saw it: the phone's FIN (CLOSE_WAIT) 1.5 s after its last data
        self.assertEqual(who, " quiet_ms=1500 tcp=close_wait")
        # an end that is not an orderly stop: the last 15 s of the per-second ring, oldest first
        ring = [r for r in rows if r.startswith("tcp_end ")]
        self.assertEqual(len(ring), 1, rows)
        self.assertRegex(ring[0], r"^tcp_end why=disconnected at=\d+ secs=15 backoff=0{15} tmo=0{15} retx=0{15} "
                                  r"data_ds=150,160,170,180,190(,0){10} ack_ds=150,160,170,180,190(,0){10} "
                                  r"unacked=(1,){14}1$")
        # once a session the connection's TCP options on the active resources row
        self.assertRegex(next(r for r in rows if r.startswith("resources sample=active")),
                         r" tcpopt=\S+$")

    def test_a_quiet_gap_without_a_car_side_timeout_is_no_freeze(self):
        """q26f: a still screen without music detects about one 'stall' a second, but the car's TCP had
        nothing it could not deliver. stall= counts every detected event (also events shorter than
        300 ms); sto= counts only the minute's events with a car-side retransmission timeout in
        progress, so a quiet gap keeps stall= above zero and sto= at 0/0. FIXTURE_CENSUS alternates
        one-second silences with no backoff and no tcpi_retransmits (storage_fixture.c car)."""
        self.env["FIXTURE_CENSUS"] = "1"
        _, rows = self.car_session(2)
        links = [r.decode() for r in rows if b" link " in r]
        self.assertTrue(links, rows)
        for link in links:
            count = int(re.search(r" stall=(\d+)/", link).group(1))
            self.assertGreater(count, 0, link)
            self.assertIn(" sto=0/0 ", link)

    def test_an_event_with_a_car_side_timeout_counts_in_sto_with_its_ms(self):
        """The tcpstall session's lost event (20.4-23.5 s, tcp=3/3/3) is the one event of its minute
        with a car-side retransmission timeout in progress; the held (10.2-12.0 s, tcp=0/0/0) and
        capped (40-56 s) ones are quiet gaps. stall= counts all three, sto= only the lost one, with
        its own milliseconds."""
        _, _, rows = self.tcp_stall_session("disconnected")
        link = next(r for r in rows if r.startswith("link "))
        self.assertIn(" stall=3/20900/16000 ", link)
        self.assertIn(" sto=1/3100 ", link)

    def test_sto_resets_with_the_minute_like_stall(self):
        """The car fixture's bad minute repeats every minute: one held stall (seconds 10-11) and one
        lost one (seconds 40-41, tcpi_retransmits 1 then 2 with the backoff). Every link row of the
        session must read the same sto=1/2000, never a carry-over 2/4000."""
        _, rows = self.car_session(2)
        links = [r.decode() for r in rows if b" link " in r]
        self.assertTrue(links, rows)
        for link in links:
            self.assertIn(" stall=2/5000/3000 sto=1/2000 ", link)

    def test_a_constant_firmware_counter_cannot_satisfy_the_delta_assertions(self):
        """The fixture's counter must rise between the two reads: with FIXTURE_FCS_CONSTANT the exact
        deltas are zero, so the assertions in test_stall_rows_... would fail for a constant answer."""
        marks, who, rows = self.tcp_stall_session("disconnected", {"FIXTURE_FCS_CONSTANT": "1"})
        stalls = [dict(f.split("=", 1) for f in r.split()[1:]) for r in rows if r.startswith("stall ")]
        deltas = [int(s["fx"].split("/")[1]) for s in stalls if "/" in s["fx"]]
        self.assertEqual(deltas, [0, 0])
        wlfw = next(r for r in rows if r.startswith("wlfw "))
        self.assertEqual(wlfw.split("fx=")[1].split("/")[1], "0")

    def test_a_counter_reset_invalidates_the_baseline(self):
        """The counter dips within the minute but stays above the opening boundary."""
        marks, who, rows = self.tcp_stall_session("disconnected", {"FIXTURE_FCS_RESET": "1"})
        wlfw = next(r for r in rows if r.startswith("wlfw "))
        self.assertRegex(wlfw, r"^wlfw fx=\d+/-/\d+/\d+/\d+ rd=\d+/\d+$")

    def test_an_end_within_the_statistics_copy_prints_no_zero_delta(self):
        """When the session ends within 1,050 ms of its minute row there is no second chip read. The end
        row must print -, not subtract the same snapshot from itself (rd=0/0 with five zeroes)."""
        log, rows = self.car_session(2, short_end=True)
        wlfw = [r.split(b" ", 1)[1].decode() for r in rows if b" wlfw " in r]
        self.assertTrue(wlfw, rows)
        for row in wlfw:
            self.assertNotIn("fx=0/0/0/0/0", row)
            self.assertNotIn("00000", row)
        self.assertTrue(any(" rd=0/0" in row and "/-/" in row for row in wlfw), wlfw)

    def hold_session(self, features, expected, permits=0):
        node = bytearray(132)
        node[0:4] = b"WTR2"
        node[12:16] = features.to_bytes(4, "little")
        (self.root / "debug/ieee80211/phy0/wl12xx").mkdir(parents=True)
        (self.root / "debug/ieee80211/phy0/wl12xx/txdiag_v2").write_bytes(node)
        (self.root / "sys/phy0").mkdir(parents=True)
        (self.root / "sys/phy0/index").write_text("0\n")
        _, _, rows = self.tcp_stall_session("disconnected", {
            "FIXTURE_NL80211": "1", "WAA_IEEE80211_SYS": str(self.root / "sys"), "WAA_RADIO_PICK": "/nonexistent",
            "FIXTURE_HOLD": str(expected), "FIXTURE_PERMIT": str(permits)})
        self.assertTrue(any(r.startswith("fwgate n=") for r in rows), rows)
        stalls = [r for r in rows if r.startswith("stall ")]
        self.assertEqual(len(stalls), 3, rows)
        return stalls

    def test_stall_hold_once_only_for_pending_frames(self):
        stalls = self.hold_session(0x107, 2)
        first, second, empty = [dict(x.split("=", 1) for x in r.split()[1:]) for r in stalls]
        for row, slot in ((first, 0), (second, 3)):
            begin, end, limit, peer = map(int, row["hold"].split("/"))
            self.assertTrue(300 <= begin <= end < int(row["ms"]), row)
            self.assertEqual((limit, peer), (100, slot))
        self.assertNotIn("hold", empty)

    def test_stall_ptx_for_a_queued_peer_without_a_retry_hold(self):
        first, suspended, empty = self.hold_session(0x10f, 2, 1)
        row = dict(x.split("=", 1) for x in first.split()[1:])
        _, done, _, held = map(int, row["hold"].split("/"))
        begin, end, slot, allowed = map(int, row["ptx"].split("/"))
        self.assertEqual((held, slot, allowed), (0, 3, 0))
        self.assertTrue(done <= begin <= end < int(row["ms"]), first)
        self.assertNotIn(" ptx=", suspended)
        self.assertNotIn(" ptx=", empty)

    def test_stall_ptx_can_be_open_with_cached_power_save(self):
        self.env["FIXTURE_ALLOW"] = "1"
        first, _, _ = self.hold_session(0x10f, 2, 1)
        self.assertIn(" ps=1", first)
        self.assertRegex(first, r" ptx=\d+/\d+/3/1 ")
        self.assertLessEqual(len(first.split(" fx=")[1].split(" gate=")[0]), self.WIDTH["fx"])

    def test_stall_ptx_skips_a_clear_host_queue(self):
        self.env["FIXTURE_NO_BACKLOG"] = "1"
        first, _, _ = self.hold_session(0x10f, 2)
        self.assertIn(" hold=", first)
        self.assertNotIn(" ptx=", first)

    def test_stall_ptx_omits_ambiguous_registration(self):
        self.env["FIXTURE_TWO_PEERS"] = "1"
        self.assertFalse(any(" ptx=" in r for r in self.hold_session(0x10f, 2, 1)))



    def test_stall_hold_ends_before_the_next_poll(self):
        self.env["FIXTURE_END_AT_READ"] = "1"
        early, later, empty = self.hold_session(0x10f, 2)
        self.assertIn(" ms=800 ", early)
        self.assertNotIn(" hold=", early)
        self.assertIn(" hold=", later)
        self.assertNotIn(" hold=", empty)

    def test_stall_hold_fits_beside_the_firmware_counters(self):
        # The 383 B maximum leaves 39 characters for fx and any hold together.
        self.env["FIXTURE_SATURATE"] = "1"
        first, full, _ = self.hold_session(0x107, 2)
        self.assertIn(" fx=- hold=", first)
        self.assertIn(" fx=" + "/".join(["999999+"] * 5) + " gate=", full)
        for row in (first, full):
            self.assertLessEqual(len(row.split(" fx=")[1].split(" gate=")[0]), self.WIDTH["fx"])

    def test_an_early_stall_keeps_its_gate_samples(self):
        """With the diagnostic driver every stall row ends with the coexistence gate's 2 Hz samples from 1 s before
        the stall to its end (fwread.c). The ring holds 64 samples, about 32 s, and the rows are written at the
        minute's end: a stall in the minute's first half found its samples gone (gate=-). The samples are kept
        with the stall when it ends. storage_fixture.c FIXTURE_NL80211 answers every gate read (word clear)."""
        stalls = self.hold_session(0x103, 0)  # old diagnostic module, no new selectors
        self.assertFalse(any(" hold=" in r for r in stalls))
        gates = [r.rsplit(" gate=", 1)[1] for r in stalls]
        # held 10.2-12.0 s and lost 20.4-23.5 s: more than 32 s before the minute's rows; the capped one 40-56 s
        held, lost, capped = gates
        self.assertTrue(4 <= len(held) <= 6 and set(held) == {"0"}, stalls[0])
        self.assertTrue(7 <= len(lost) <= 10 and set(lost) == {"0"}, stalls[1])
        self.assertTrue(30 <= len(capped) <= 33 and set(capped) == {"0"}, stalls[2])

    def test_boundary_reuses_the_fresh_stall_read(self):
        self.env["FIXTURE_BOUNDARY_STALL"] = "1"
        _, rows = self.car_session(3)
        fx = [r.split(b" fx=")[1].split()[0] for r in rows if b" wlfw " in r]
        # Stall end at 59 s, then every 60 s. The partial end at 222 s covers 43 s.
        self.assertEqual([v.split(b"/")[1] for v in fx], [b"11800", b"12000", b"12000", b"8600"])

    def test_missing_boundary_costs_two_minute_deltas(self):
        self.env["FIXTURE_MISSING_BOUNDARY"] = "1"
        _, rows = self.car_session(4)
        fx = [r.split(b" fx=")[1].split()[0] for r in rows if b" wlfw " in r]
        minute = b"2220/12000/60/3000/660"
        self.assertEqual(fx[:4], [minute, b"-/-/-/-/-", b"-/-/-/-/-", minute])

    def test_stall_counter_dips_after_a_boundary_read(self):
        self.env.update(FIXTURE_BOUNDARY_STALL="1", FIXTURE_STALL_DIP="1")
        _, rows = self.car_session(2)
        stall, = [r for r in rows if b" stall " in r]
        self.assertEqual(stall.split(b" fx=")[1].split(b"/")[1], b"-", stall)

    def test_session_stall_overflow_counts_every_omitted_long_event(self):
        self.env["FIXTURE_CENSUS"] = "1"
        _, rows = self.car_session(3)
        census = sum(int(r.split(b" stall=")[1].split(b"/")[0]) for r in rows if b" link " in r)
        kept = sum(b" stall_path " in r for r in rows)
        receipt = [r for r in rows if b" stall_overflow " in r][-1]
        match = re.search(rb" n=(\d+) budget=(\d+)", receipt)
        self.assertIsNotNone(match, receipt)
        n, budget = map(int, match.groups())
        self.assertEqual(census, kept + n)
        self.assertEqual(kept + budget, 64, "the first 64 were eligible for a path")

    def test_busy_stall_paths_preserve_every_minute_of_core_and_bulk_rows(self):
        (self.root / "sys/phy0").mkdir(parents=True)
        (self.root / "sys/phy0/index").write_text("0\n")
        self.env.update(FIXTURE_BUSY_STALLS="1", FIXTURE_PEER_RUNS="1", WAA_IEEE80211_SYS=str(self.root / "sys"))
        self.capture_road_ap()
        _, rows = self.car_session(24)
        refused = [r.decode().strip() for r in rows if b" log_rate_limited " in r]
        self.assertEqual(refused, [], "the feature displaced ordinary writer rows")
        paths = [r for r in rows if b" stall_path " in r]
        self.assertTrue(any(b" runs=" in r for r in paths))
        for r in paths:
            self.assertRegex(r, rb" tx_pool=\d+/9/21/9/2/28/0\n$")  # BT set, transmit busy clear
        self.assertTrue(any(b" run9=0/" in r for r in rows if b" txq " in r))
        start = int(rows[0].split()[0])
        saved_paths = omitted = 0
        for minute in range(1, 25):
            batch = per_minute_rows(rows, start, minute)
            self.assertTrue(any(b" stall=14/9599/1653 " in r for r in batch))
            pick = [int(re.search(rb" ms=(\d+)", r)[1]) for r in batch if b" stall " in r]
            self.assertEqual(pick, [1258, 1236, 1653], minute)
            saved_paths += sum(b" stall_path " in r for r in batch)
            for r in batch:
                if b" stall_overflow " in r:
                    omitted = int(re.search(rb" n=(\d+)", r)[1])
            self.assertEqual(saved_paths + omitted, minute * 7, f"missing loss count at minute {minute} sync")
        counts = collections.Counter(r.split()[1] for r in rows)
        for kind, count in ((b"ap_checkpoint", 1), (b"ap_snapshot", 1), (b"video_gap", 72), (b"cpu", 25), (b"task", 25), (b"wlan", 26),
                            (b"irq", 12), (b"tcp", 26), (b"memory", 26), (b"stall", 75)):
            self.assertEqual(counts[kind], count, kind)
        receipt = [r for r in rows if b" stall_overflow " in r][-1]
        match = re.search(rb" n=(\d+) budget=(\d+)", receipt)
        self.assertIsNotNone(match, receipt)
        n, budget = map(int, match.groups())
        self.assertGreater(budget, 0)
        self.assertEqual(counts[b"stall_path"] + budget, 64)
        # The session-end tail with 1 Hz samples also contributes long events.
        tail, = [r for r in rows if b" link " in r and int(r.split()[0]) > start + 24 * 60000]
        long_tail = int(tail.split(b" stall=")[1].split(b"/")[0])
        self.assertEqual(counts[b"stall_path"] + n, 24 * 7 + long_tail)
        self.assertLessEqual(max(map(len, rows)), 383)


    def test_one_second_stall_census_survives_minute_boundary(self):
        # Five completed long events before the minute, then the sixth crosses it.
        self.env["FIXTURE_CAP_CROSSING"] = "1"
        _, rows = self.car_session(2)
        stalls = [row for row in rows if b" stall_path " in row]
        self.assertEqual(6, len(stalls), "all six long events need their own record")
        self.assertEqual(6, len({r.split(b" at=")[1].split()[0] for r in stalls}))

    def test_stall_start_skipped_at_cap(self):
        self.env["FIXTURE_CAP_CROSSING"] = "1"
        _, rows = self.car_session(2)
        start = int(rows[0].split()[0])
        stall, = [r for r in per_minute_rows(rows, start, 2) if b" stall " in r]
        self.assertIn(b" fx=- gate=", stall)

    def test_writer_saturates_all_five_deltas(self):
        _, _, rows = self.tcp_stall_session("disconnected", {"FIXTURE_SATURATE": "1"})
        saturated = "/".join(["999999+"] * 5)
        for kind in ("stall", "wlfw"):
            with self.subTest(kind=kind):
                fx = [r.split(" fx=")[1].split()[0] for r in rows if r.startswith(kind + " ")]
                self.assertIn(saturated, fx)

    def test_chip_statistics_missing(self):
        """A driver without fw-statistics: n/a, the stall rows as before."""
        marks, who, rows = self.tcp_stall_session("disconnected", {"FIXTURE_NO_FWSTATS": "1"})
        self.assertEqual(sum(r.startswith("stall ") for r in rows), 3)
        self.assertIn("wlfw fx=-/-/-/-/- rd=0/0", rows)
        self.assertTrue(all(" fx=-" in r for r in rows if r.startswith("stall ")))

    def test_stall_at_an_orderly_stop(self):
        """A stall still running at the session's end gets its row (end=session); an orderly stop
        (session-stopped) writes no 15 s ring."""
        marks, who, rows = self.tcp_stall_session("stopped", {"FIXTURE_TAIL_PIC": "1"})
        stalls = [r for r in rows if r.startswith("stall ")]
        self.assertEqual(len(stalls), 4, rows)
        self.assertIn(" ms=4000 end=session ", stalls[-1])
        tail, = [r for r in rows if " at=1000066000 " in r and " pic=" in r]
        self.assertIn(" pic=-1", tail)
        self.assertEqual([r for r in rows if r.startswith("tcp_end ")], [])
        self.assertEqual(who, " quiet_ms=4000 tcp=est")

    def test_receiver_connection_is_the_aps_and_survives_a_brief_miss(self):
        """The per-second queue lookup takes the established connection on the receiver's port at the AP's
        own address (another flow on that port is not the phone's: adv14 C1), keeps it through two missing
        answers, drops it after three and finds the new one at the next minute."""
        proc = self.root / "proc"
        (proc / "net").mkdir(parents=True)
        (proc / "net/tcp").write_text(
            "  sl  local_address rem_address   st tx_queue rx_queue\n"
            "   0: 0500000A:14A8 0700000A:C000 01 00000000:00000000 00:00000000 00000000 0 0 7 1\n"
            "   1: 0135A8C0:14A8 6435A8C0:C350 01 00000000:00000000 00:00000000 00000000 0 0 8 1\n")
        (self.root / "wlan/statistics").mkdir(parents=True)
        env = dict(self.env, FIXTURE_DIAG="1", FIXTURE_DIAG_PEER="6435A8C0")
        r = subprocess.run([FIXTURE, "select", "-"], cwd=self.root, env=env, capture_output=True, text=True,
                           timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.split("\n"), [
            "ok 10", "ok 20", "ok 30", "gone -", "gone -", "ok 60",  # two misses: still the same tuple
            "gone -", "gone -", "gone -", "ok -", "ok -",            # three: dropped until the minute
            "minute", "ok 120", ""])

    def test_receiver_queue_only_from_the_established_tuple(self):
        """adv14b2 codex L3: 3.0's exact inet_diag lookup can answer with the listener when the established
        child is gone, or with a TIME_WAIT record; each was taken as the receiver's queue and reset the miss
        count. Only an answer describing the requested IPv4 ESTABLISHED four-tuple counts."""
        proc = self.root / "proc"
        (proc / "net").mkdir(parents=True)
        (proc / "net/tcp").write_text(
            "  sl  local_address rem_address   st tx_queue rx_queue\n"
            "   1: 0135A8C0:14A8 6435A8C0:C350 01 00000000:00000000 00:00000000 00000000 0 0 8 1\n")
        (self.root / "wlan/statistics").mkdir(parents=True)
        r = subprocess.run([FIXTURE, "select-state", "-"], cwd=self.root, env=dict(self.env, FIXTURE_DIAG="1"),
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.split("\n"), ["ok 10", "listen -", "tw -", "listen -", "ok -", ""])

    def test_video_gap_context_fits_the_row_at_the_largest_values(self):
        """The longest video_gap row a car session can write (ten-digit times, seven-digit sizes, RTO and
        RTT at TCP's 120 s ceiling, a seven-digit queue) with its context stays within storage.c's
        384-byte row, the context within 180 bytes (H9 adds idle), cut only between fields."""
        rows = self.context_rows("65500/99999/9999999/999/99999/999/99999/1/9999999/99999", "max")
        self.assertEqual(len(rows), 1)
        context = rows[0].split(" quiet=9999999 ", 1)[1].rstrip("\n")
        self.assertLessEqual(len(context), 180, context)
        # cut between fields: the receive queue (last) goes first
        self.assertRegex(context, r"^ps=1 bt=1 st=-4 kbps=99999/99999/99999 tmo=15/15/15 rtx=\d+/\d+/\d+ "
                                  r"rto=120000/120000/120000 rtt=120000/120000/120000 una=9999/9999/9999")
        # C6 (adv17 codex F8): the gap's kept copy holds the producer's whole 180-byte context: the last
        # field is whole (three seconds), not cut at byte 151
        self.assertRegex(context, r" \w+=[^ /]+/[^ /]+/[^ /]+$", "the context was cut inside a field")
        self.assertLess(len(rows[0]), 384)
        self.assertTrue(rows[0].endswith("\n"))

    # The widest value each row field can hold on the car (hy4 item 2 notes, adv14b2 codex "Row sizes"), with
    # its bound: a CMU start (one aap_service, whose counters these are) shorter than a day, so an event
    # counted at most once a millisecond (a frame, a push, a gap) stays within 8 digits (the producers' %u
    # would allow 10: codex's envelope, which no car start reaches); bytes of a day's 48 kHz stereo PCM 11
    # digits (12 kept); a duration in ms 11; CLOCK_MONOTONIC ms within three years of uptime 11; the 802.11n
    # radio's kbit/s 5; a minute's deltas 7. A field missing here fails the test: a new field needs a width.
    WIDTH = {
        "counter": 8, "aac_err": 9, "bytes": 12, "ms": 11, "time": 11, "connected_ms": 8, "pid": 5,
        "mode": 5, "xml": 7, "media": 4, "next": 5, "why": 18, "media_player": 4, "armed": 1, "offer": 5,
        "first": 3, "asc": 11, "state": 15, "file": 5, "transport": 8, "sample": 6, "load": 6, "kib": 7,
        "hz": 4, "playing": 1, "key": 1, "context": 151, "advert": 5, "path": 5, "session": 8,
        "stream_selftest": 64, "stream_selftest_result": 4, "gen": 5, "sess": 8, "switch_why": 12,
        "own_sched": 15, "own_aff": 10, "boot": 36, "n": 1, "u1": 1, "u2": 2, "u3": 3, "u4": 4, "u7": 7, "u8": 8, "l10": 10,
        "own_fail": 9, "strike_boot": 5, "xml_why": 15, "strike_why": 23, "commit": 4,
        "guidance": 4,  # stream_setup: a codec number 0..999 or none (stream.c setup_line)
        "cov": 4,  # stream_setup: ok or lost
        "vdrop": 5,  # video_session, video_first: the preload's word (off, miss, error, -), at most 5 (video.c vdrop)
        # stall (resources.c stall_row): a byte of tcp_info 3 digits; driver_state reads of a stall at most 20
        # (one character each); frames and queue sums clamped to 5 digits; Bluetooth reads 2 digits
        # fx: five saturated deltas and four separators. An optional hold shares these 39 characters.
        "u3": 3, "psbits": 20, "fw": 5, "n2": 2, "stall_end": 7, "fx": 39,
        # stall gate= (fwread.c fwr_stall_gate): one character per 2 Hz gate sample, at most 33
        "gatebits": 33,
        # peer (fwread.c): bytes of the add-peer command; radio_confirm: the witness bits; fwread: its why
        "u8": 3, "identity": 7, "witness": 3, "breach": 7, "fwmode": 4,
        # tcp_end (resources.c tcp_end_row): 15 seconds, one character each, or a number of at most 3 digits
        # and its comma
        "s15": 15, "s59": 59,
    }
    FIELD = {  # field name -> width class, per conversion of that field in order
        "aac_frames": "counter", "aac_starts": "counter", "gap200": "counter", "gap1000": "counter",
        "push_wait": "counter", "wait_run": "counter", "misses": "counter", "slot_moved": "counter",
        "reactivated": "counter", "defaulted": "counter", "unknown": "counter", "frames": "counter",
        # vidmon.c begin_locked clears ended and deinit sets it to 1. The reader's unknown is -1.
        "starts": "counter", "sid": "counter", "ended": "u2", "keys": "counter", "fails": "counter",
        "frame_max": "counter", "in_gaps": "counter", "out_gaps": "counter", "probe": "counter",
        "before": "counter", "after": "counter", "size": "counter", "quiet": "ms", "logw": "counter",
        "aac_bytes": "bytes", "pcm_bytes": "bytes", "bytes": "bytes", "audio_ms": "ms", "gap_max": "ms",
        "gap_at": "time", "at": "time", "from": "time", "first_ms": "time", "last_ms": "time", "in_max": ("ms", "time"),
        "out_max": ("ms", "time"), "self_ms": "ms", "free_buf_cache_kib": "kib", "ms": "ms",
        "own_units": "counter", "own_pcm": "bytes", "own_first_ms": "ms", "rescued": "counter", "switch": "playing",
        "own_wait": "counter", "offer_why": "why", "gen": "pid", "sess": "counter", "resc_ok": "counter",
        "resc_wait": "counter", "own_drop": "counter", "own_cpu_ms": "ms", "first_write_ms": "ms",
        "win_units": "counter", "win_out": "bytes", "xrun": "counter", "own_q_max": "counter",
        "switch_why": "switch_why", "verdict_why": "why", "own_sched": "own_sched", "own_aff": "own_aff",
        "idle_err": "counter", "own_err": "counter", "verdict": "why", "verdict_ms": "time", "boot": "boot", "n": "n",
        "strike": "n", "own_rebuild": "u7", "stop_ms_max": "l10", "dev_nz": "l10", "own_nz": "u7",
        "own_skip": "u7", "own_fail": "own_fail", "strike_boot": "strike_boot", "pcm": "n", "first_why": "why",
        "stops": "u7", "rx": "u7", "act_ms": "l10", "act_max": "l10",
        "dur": "l10", "stop_ms": "l10", "units": "u7", "commit": "commit",
        "in": "counter", "out": "counter", "pi": "n", "pcm_vote": "n",
        "dur": "l10", "stop_ms": "l10", "units": "u7",
        "end": "stall_end", "tcp": ("u3", "u3", "l10"), "dr": ("l10", "l10"), "ar": ("l10", "l10"),
        "una": ("l10", "l10"), "ps": "psbits", "fw": ("fw", "fw", "fw"), "bt": ("n2", "n2"), "sta": ("ms", "ms"),
        "ina": ("l10", "l10"), "psi": "psbits", "aps": "n2", "fx": "fx", "gate": "gatebits",
        "hlid": "u8", "aid": "u8", "ac": ("u8", "u8", "u8", "u8"), "sp": "u8", "wmm": "u8", "errno": "u3",
        "ident": "identity", "read_us": "l10", "radio_confirm": "witness",
        "secs": "n2", "backoff": "s15", "tmo": "s15", "retx": "s15", "data_ds": "s59", "ack_ds": "s59",
        "unacked": "s59",
    }
    # The preload saturates every numeric state key (U7/L10 in aacfix.c:publish_locked), so the stream rows
    # carry bounded counts, not the %u envelope the conservative classes above assume. Using the real widths
    # is what leaves room for own_skip/own_fail under storage.c's 383-byte cut (adv16 opus-b item 10d).
    REAL = {
        "aac_frames": "u7", "aac_err": "u7", "aac_starts": "u7", "aac_bytes": "l10", "pcm_bytes": "l10",
        "audio_ms": "l10", "gap200": "u7", "gap1000": "u7", "gap_max": "l10", "gap_at": "l10",
        "push_wait": "u7", "wait_run": "u7", "misses": "u7", "sess": "u7", "idle_err": "u7",
        "own_units": "u7", "own_pcm": "l10", "own_first_ms": "l10", "rescued": "u7", "resc_ok": "u7",
        "resc_wait": "u7", "own_wait": "u7", "own_drop": "u7", "own_cpu_ms": "u7", "first_write_ms": "l10",
        "win_units": "u7", "win_out": "l10", "xrun": "u7", "own_q_max": "u7", "own_rebuild": "u7",
        "stop_ms_max": "l10", "dev_nz": "l10", "own_nz": "u7", "own_nz0": "u7", "own_skip": "u7",
        "stops": "u7", "rx": "u7", "act_ms": "l10", "act_max": "l10",
        "ag": "u7", "zr": "u7",
    }
    TAILS = {  # the optional %s fields at a row's end: their longest text
        # a stock start never rewrites the mode, so xml_why and write=failed cannot both be on this row
        "stream": [" xml_why=derived-corrupt"],
        "stream-aac": [" sample=minute"], "stream-aac2": [" sample=minute"],
        "vwin": [" video_pid=99999", " excused=", "shim-identity-changed", " write=failed"],
        "resources": [" temp_c=-99 temp_ms=999"],
        "video_session": [" d=!p"], "video_hold": [" d=!p"],
        "video_gap": [" lag=4294967295o", " ", "x" * 180], "video_secs": ["9" * 199], "video_worst": [" lag=4294967295o", " ", "x" * 80],
    }

    def row_max(self, kind, fmt):
        """The longest on-flash length of a row of this format: an 11-digit timestamp, a space, the body
        with every field at its widest, a newline."""
        if kind == "resources":
            fmt = fmt.replace("%ssample=", "transport=wired sample=").replace("kib=%ld%s", "kib=%ld hz=%ld")
        tails = list(self.TAILS.get(kind, []))
        pieces = re.split(r"(%[a-z]+)", fmt)
        conversions = [i for i, p in enumerate(pieces) if p.startswith("%")]
        tail_at = dict(zip(conversions[len(conversions) - len(tails):], tails)) if tails else {}
        out, name, index = [], kind, 0
        for i, piece in enumerate(pieces):
            if not piece.startswith("%"):
                out.append(piece)
                m = re.search(r"(\w+)=[^ =]*$", piece)
                if m:
                    name, index = m[1], 0
                continue
            if i in tail_at:
                self.assertEqual(piece, "%s", f"{kind}: the tail is not a %s")
                out.append(tail_at[i])
                continue
            cls = (self.REAL if kind.startswith("stream") else self.FIELD).get(name, self.FIELD.get(name, name))
            if isinstance(cls, tuple):
                cls = cls[min(index, len(cls) - 1)]
            self.assertIn(cls, self.WIDTH, f"{kind}: field {name} has no width")
            out.append("9" * self.WIDTH[cls] if piece != "%s" else "x" * self.WIDTH[cls])
            index += 1
        return len("1" * 11 + " ") + len("".join(out)) + 1

    def test_minute_sync_after_all_minute_rows(self):
        """H1: the single minute fsync must come AFTER every minute row. Today
        stream_minute_row() writes the AAC evidence after log_sync(), so a power
        cut in that minute loses the whole minute's audio rows."""
        main = (Path(__file__).resolve().parents[2] / "daemon/main.c").read_text()
        fn = re.search(r"static void minute_sample\([^)]*\)\s*\{(.*?)\n\}", main, re.S)
        self.assertIsNotNone(fn, "minute_sample not found")
        body = fn.group(1)
        self.assertEqual(body.count("log_sync()"), 1, "one fsync per minute, not one per row")
        keys = ("resource_sample", "stream_session_check", "stream_minute_row", "log_sync")
        for key in keys:
            self.assertIn(key + "(", body, f"minute_sample lost {key}")
        pos = {key: body.index(key + "(") for key in keys}
        self.assertLess(pos["resource_sample"], pos["log_sync"], "the resources row must precede the sync")
        self.assertLess(pos["stream_session_check"], pos["log_sync"], "the verdict row must precede the sync")
        self.assertLess(pos["stream_minute_row"], pos["log_sync"], "the AAC rows must precede the sync")

    def test_early_sample_is_one_timer_edge_and_one_extra_sync(self):
        """H2/H3: the early sample is armed on the daemon's existing activation
         * and wired-detection edges, runs on its main timer (never a stock
         * thread or a new poll), and issues one extra log_sync counted in logw."""
        main = (Path(__file__).resolve().parents[2] / "daemon/main.c").read_text()
        self.assertGreaterEqual(main.count("d.next_early = now + 20000"), 1, "wireless activation edge")
        self.assertGreaterEqual(main.count("d.next_early = wpp_now_ms() + 20000"), 1, "wired detection edge")
        fn = re.search(r"if \(d\.next_early && \(d\.active \|\| d\.wired\)\) \{(.*?)\n        \}", main, re.S)
        self.assertIsNotNone(fn, "early sample is not on the main poll")
        body = fn.group(1)
        self.assertIn("stream_early_sample(", body)
        self.assertEqual(body.count("log_sync()"), 1, "one extra sync, not one per row")
        self.assertIn("d.next_early = 0", body, "one sample per session")

    def test_link_formatter_cannot_silently_drop_late_fields(self):
        """H15: link_minute()'s private buffer is smaller than the writer's row
        cap, and its `at` accumulator uses snprintf's would-be length, so an
        unexpectedly wide value can make the next size argument underflow and
        silently lose the late `sta`/`cpu_ms` fields."""
        resources = (Path(__file__).resolve().parents[2] / "daemon/resources.c").read_text()
        fn = re.search(r"static void link_minute\([^)]*\)\s*\{(.*?)\n\}", resources, re.S)
        self.assertIsNotNone(fn, "link_minute not found")
        body = fn.group(1)
        m = re.search(r"char row\[(\d+)\]", body)
        self.assertIsNotNone(m, "link_minute's private buffer")
        self.assertGreaterEqual(int(m.group(1)), 384, "the private buffer is smaller than the row cap")
        self.assertIn("at < (int)sizeof row", body)
        self.assertRegex(body, r"if \(at > \(int\)sizeof row - 1\).*at = \(int\)sizeof row - 1",
                         "the accumulator is not clamped before the next snprintf")

    def test_cpu_at_the_stutter_is_sampled_once_a_second(self):
        """H9: one small /proc/stat read per active second (in link_second,
         * which the 1 s poll calls only while a session runs), carried in the
         * gap context as idle= and in the minute task row as top=."""
        resources = (Path(__file__).resolve().parents[2] / "daemon/resources.c").read_text()
        fn = re.search(r"static void link_second\([^)]*\)\s*\{(.*?)\n\}", resources, re.S)
        self.assertIsNotNone(fn, "link_second not found")
        self.assertEqual(fn.group(1).count("stat_idle(r->idle)"), 1, "exactly one stat read per second")
        context = re.search(r"const char \*video_gap_context\([^)]*\)\s*\{(.*?)\n\}", resources, re.S)
        self.assertIsNotNone(context, "video_gap_context not found")
        self.assertIn('" idle=', context.group(1))
        task = re.search(r"static void task_row\([^)]*\)\s*\{(.*?)\n\}", resources, re.S)
        self.assertIsNotNone(task, "task_row not found")
        self.assertIn('" top=', task.group(1))
        self.assertIn("if (d[j].watched)\n                continue;", task.group(1), "top= must name unwatched tasks only")

    def test_video_worst_context_keeps_the_cpu_idle(self):
        """C6 (adv17 codex F8): the video_worst row's context is cut to 80 bytes; the CPU idle of that
        second (H9's idle=, the last field of the context) must survive the cut."""
        (self.root / "proc").mkdir(exist_ok=True)
        (self.root / "wlan/statistics").mkdir(parents=True, exist_ok=True)
        (self.root / "aac").mkdir(mode=0o700, exist_ok=True)
        r = subprocess.run([FIXTURE, "worstidle", "40"], cwd=self.root, env=dict(self.env, FIXTURE_DIAG="1"),
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r)
        rows = [row for row in (self.root / "daemon.log").read_text().splitlines() if " video_worst " in row]
        self.assertEqual(len(rows), 1, rows)
        context = rows[0].split(" kib=25 ", 1)[1]
        self.assertLessEqual(len(context), 80, context)
        self.assertTrue(context.endswith(" idle=90/90"), rows[0])

    def test_idle_counts_every_busy_tick_and_skips_the_first_sample(self):
        """F5 (adv17): idle= is idle over ALL the ticks of the second (user, nice, system, idle, iowait,
        irq, softirq, steal). A second with 50 % Wi-Fi softirq and 50 % idle is idle=50, not 100. The
        first sample after link_start is the average since boot: no idle= from it."""
        (self.root / "proc").mkdir(exist_ok=True)
        (self.root / "wlan/statistics").mkdir(parents=True, exist_ok=True)
        first = "cpu0 100 0 100 800 0 0 0 0 0 0\ncpu1 100 0 100 800 0 0 0 0 0 0"
        # second 2: +50 idle and +50 softirq on cpu0; +25 iowait, +25 irq, +50 idle on cpu1
        second = "cpu0 100 0 100 850 0 0 50 0 0 0\ncpu1 100 0 100 850 25 25 0 0 0 0"
        r = subprocess.run([FIXTURE, "idle", f"{first}|{second}"], cwd=self.root, env=self.env,
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r)
        lines = r.stdout.splitlines()
        self.assertEqual(len(lines), 2, r.stdout)
        self.assertNotIn("idle=", lines[0], "the first sample is the average since boot")
        self.assertIn(" idle=50/50]", lines[1])

    def test_durable_renames_sync_their_directory(self):
        """C5 (adv17 codex F7): the strike and mode files are replaced by a rename after the file's fsync;
        the rename itself reaches flash only with the directory's fsync, which must follow it (as the
        strike file's removal already does). H4: once the rename is visible the write is done; a failed directory
        fsync is handed to sync_parent_after (one row, a backed-off retry), never turned into a failed write."""
        daemon = Path(__file__).resolve().parents[2] / "daemon"
        for file, fn in (("stream.c", "strike_write"), ("storage.c", "mode_write_boot")):
            text = (daemon / file).read_text()
            body = re.search(r"\nstatic int " + fn + r"\([^)]*\)\s*\{(.*?)\n\}|\nint " + fn +
                             r"\([^)]*\)\s*\{(.*?)\n\}", text, re.S)
            self.assertIsNotNone(body, fn)
            body = body.group(1) or body.group(2)
            self.assertRegex(body[body.index("rename("):], r"sync_parent_after\([^;]*\);\s*(/\*.*?\*/\s*)?return 0;",
                             f"{fn}: no directory fsync after the rename, or the visible rename is not the write")

    def test_no_row_can_be_cut(self):
        """storage.c cuts a row at 383 bytes on flash (char line[384] with the newline): a cut row mis-parses,
        worse than a missing field. Each row kind at its widest must fit (hy4 item 2, adv14b2 codex Row
        sizes). The single-format rows come from their note() format strings; video and link are built
        piece by piece and are computed from the same widths below."""
        daemon = Path(__file__).resolve().parents[2] / "daemon"
        widest = {}
        for file, kind in (("stream.c", "stream"), ("stream.c", "stream-repair"), ("stream.c", "stream-aac"),
                           ("stream.c", "stream-aac2"), ("stream.c", "stream-aac3"), ("stream.c", "stream-cush"),
                           ("stream.c", "stream_stop"), ("video.c", "video_worst"), ("video.c", "video_secs"), ("stream.c", "stream_verdict"), ("stream.c", "stream_verdict_stale"), ("stream.c", "stream_strike"),
                           ("stream.c", "stream_mode_write_failed"), ("stream.c", "stream_selftest"),
                           ("stream.c", "stream_selftest_result"), ("stream.c", "stream_selftest_repair"),
                           ("stream.c", "stream_lowered"), ("stream.c", "stream_setup"), ("vwin.c", "vwin"),
                           ("resources.c", "resources"), ("video.c", "video_session"), ("video.c", "video_hold"), ("video.c", "video_gap"),
                           ("resources.c", "stall"), ("resources.c", "tcp_end"), ("fwread.c", "peer"),
                           ("fwread.c", "fwread"), ("fwread.c", "radio_confirm")):
            text = (daemon / file).read_text()
            fmts = ["".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m[1])) for m in
                    re.finditer(r'\bnote\(\s*((?:"(?:[^"\\]|\\.)*"\s*)+)', text)]
            fmts = [f for f in fmts if f.startswith(kind + " ")]
            self.assertTrue(fmts, kind)
            if kind == "stream-aac3":
                # The full early/end form includes every minute counter plus the gap and identity fields.
                fmts = [f for f in fmts if f.startswith("stream-aac3 gen=")]
                self.assertTrue(fmts)
            if kind == "stream-aac2":
                # SPEC3: the four new keys belong to the second evidence row, at the real 7/10-digit
                # widths the preload prints (U7/L10), not the older conservative 8/11/12 classes.
                for key in ("own_rebuild=", "stop_ms_max=", "dev_nz=", "own_nz="):
                    self.assertIn(key, fmts[0], f"stream-aac2 is missing {key}")
            if kind == "stream-aac":
                # own_skip fits here (own_fail does not); on stream-aac2 it would cut sample=minute.
                self.assertIn("own_skip=", fmts[0], "stream-aac is missing own_skip")
            if kind == "stream":
                self.assertIn("own_fail=", fmts[0], "stream is missing own_fail")
            widest[kind] = max(self.row_max(kind, f) for f in fmts)
        # video (video.c minute_row): n/idle <= 128 s, lost <= 5 digits, frames a second 3 digits, the sums of
        # 128 s 5, KiB a second 5, a frame's KiB 4, times 11
        t, c3 = "9" * 11, "999"  # (frames a second: 3 digits)
        widest["video"] = 12 + len(
            f"video transport=wireless n={c3} idle={c3} lost=99999 in={c3}/{c3}/{c3}/{c3} out={c3}/{c3}/{c3}/{c3}"
            f" in_lt={c3}/{c3}/{c3}@{t} out_lt={c3}/{c3}/{c3}@{t} all={c3}/{c3}/{c3}/{c3} zero={c3}/{c3}@{t}"
            f" frames=99999/99999 burst_kib=99999@{t} fmax_kib=9999 b500={c3}/99999@{t} span=9999"
            f" g={c3}/{c3}/{c3} keys={c3} first={t}") + 1  # first=: once a session (C12)
        # link (resources.c link_minute): kbit/s 5 digits, a queue 7, minute deltas 7, signal -100, six
        # driver_state reads a minute, BCA statuses 2 digits, the daemon's CPU ms of a minute 5; stall=
        # and sto= take stall='s own count/total digits (events begin at the once-per-second lookup,
        # so a count stays two digits even in a late flush; the totals mirror stall=)
        d7 = "9" * 7
        before_sta = len(
            f"link kbps=99999/99999/99999 rxq={d7}/{d7} ps=6/6 txq=999/999 bt=6/6 sig=-100/-100/-100/6 n=64"
            f" stall=99/999999/99999 sto=99/999999 ofo={d7} dack={d7} to={d7} fr={d7} prune={d7} bldrop={d7} srto={d7}"
            f" dsack={d7} lundo={d7} hfp=1 bca=1.99,2.99,4.99,6.99,16.99"
            " ps2=999/999/999/999/999 tcpopt=ts,sack,ws,ecn")
        # link_minute omits station counters if the preceding fields leave too little room.
        reserve = int(re.search(r"\*wl\.sta && at < \(int\)sizeof row - (\d+)",
                                (daemon / "resources.c").read_text())[1])
        with_sta = min(before_sta, 384 - reserve - 1) + len(f" sta={d7}/{d7}/{d7}/{d7}/{d7}")
        widest["link"] = 12 + max(before_sta, with_sta) + len(" cpu_ms=99999") + 1
        # Five saturated deltas, ten stall reads plus the boundary read, and a uint32 millisecond cost.
        widest["wlfw"] = 12 + len("wlfw fx=" + "/".join(["999999+"] * 5) + " rd=11/4294967295") + 1
        # fwgate, txq, radio_pick (fwread.c, built piece by piece): counts of a minute 3 digits (2 Hz), ms and
        # firmware microsecond ages 10, the streak byte 3, read cost 10; completions a minute 7, 10 buckets;
        # radio_pick: CMU TUNE's line (car/radio-pick: driver, reason, out) and the record's retirement
        widest["fwgate"] = 12 + len(
            f"fwgate n=999/999 set=999 set_ms={d7}9999 edges=999 bits=3 err=999 to=999 clear_ms={'9' * 10}"
            f" arm_ms={'9' * 10} bfs=255 mode=1min ready=0 breach=p99 cost_max_us={'9' * 10}") + 1
        # txq: five minutes (completions 8 digits), every status bucket present
        widest["txq"] = 12 + len(
            f"txq min=5 n={'9' * 10} res_ms={'9' * 10}/{'9' * 10} old_ms={'9' * 10} st=" +
            ",".join(f"{i}:{'9' * 8}" for i in range(10)) + f" ps=ffffffff/{'9' * 10}/{'9' * 10}"
            f" run9={'9' * 10}/{'9' * 10}") + 1
        # Price even the longest text the selector reader accepts, plus daemon fields.
        reader = (Path(__file__).resolve().parents[2] / "daemon/fwread.c").read_text()
        pick_cap = int(re.search(r"static char pick_line\[(\d+)\]", reader)[1])
        self.assertGreaterEqual(pick_cap, 182, "widest producer row with newline and NUL")
        label_growth = len("unconfirmed=") - len("out=")
        widest["radio_pick"] = 12 + (pick_cap - 1) + label_growth + len(" retired=two-unconfirmed fwid=01234567/89abcdef ident=refuted") + 1
        print("row maxima (bytes on flash):", dict(sorted(widest.items())), file=sys.stderr)
        for kind, n in widest.items():
            self.assertLessEqual(n, 383, f"{kind} can reach {n} bytes")

    def test_one_segment_holds_ten_hours_at_the_limit(self):
        """The owner requires 10 h of the car's logs at all times. Just after a
        rotation only the sealed segment is left: it must hold 10 h of rows at
        the sustained rate limit after a full burst (arithmetic on storage.c's
        own constants, so a change of the rate or the size breaks it)."""
        source = (Path(__file__).resolve().parents[2] / "daemon/storage.c").read_text()
        consts = re.search(r"enum \{ LOG_SEGMENT = (\d+) \* (\d+), BURST_BYTES = (\d+), "
                           r"BYTES_PER_SEC = (\d+) \};", source)
        reserve = re.search(r"const off_t reserve = (\d+);", source)
        self.assertTrue(consts and reserve, "storage.c constants not found")
        debt = re.search(r"enum \{ KEY_DEBT = (\d+) \};", source)
        self.assertTrue(debt, "storage.c KEY_DEBT not found")
        segment = int(consts[1]) * int(consts[2])
        # the least a rotation seals, less a burst and the most the session rows may borrow
        sealed = segment - int(reserve[1]) - int(consts[3]) - int(debt[1])
        # plus the uncharged count row a refused row may write alone, once per COUNT_ALONE_MS (its longest)
        alone = int(re.search(r"enum \{ COUNT_ALONE_MS = (\d+) \};", source)[1])
        count = len("1000000000 log_rate_limited dropped=4294967295 bulk=4294967295\n")
        path_burst = re.search(r"PATH_BURST = (\d+)", source)
        self.assertIsNotNone(path_burst, "charge the separate path burst to retention")
        sealed -= int(path_burst[1]) + count  # a spare receipt may use the preceding minute at rotation
        # Every one-off burst the writer can hold must be charged here, not just
        # one it starts with: the short budget fills from discarded refill at any
        # time in the session, so it can be full when a 10-hour window begins.
        # A bootstrap is still forbidden: it would spend the same flash twice.
        seed = re.search(r"static int64_t short_credit(?:\s*=\s*([^;]+))?;", source)
        self.assertIsNotNone(seed, "charge the short credit to retention")
        self.assertTrue(not seed[1] or seed[1].strip() in ("0", "0LL"),
                        "a short-credit bootstrap spends flash twice")
        short_burst = re.search(r"SHORT_BURST = (\d+)", source)
        self.assertIsNotNone(short_burst, "price the short burst to retention")
        sealed -= int(short_burst[1])
        # DNS receipts have their own room. Price every minute, plus sixteen
        # sessions (both recorded 10 h cadences have twelve), each with eight
        # full names, two boundary rows and a monitor start. Allow a long row
        # at rotation, where the previous 384-byte bound was sufficient.
        dns_minute = len("1000000000 dns n=4294967295 names=- naver=4294967295 "
                         "session=1000000000 ready=0 unnamed=1\n")
        names = 8 * 254
        sealed -= 600 * dns_minute + 16 * (names + 2 * dns_minute + 32) + names
        # The session-start window's own allowance: its burst and its rate for ten hours (storage.c SWIN_*).
        swin = re.search(r"enum \{ SWIN_BURST = (\d+), SWIN_PER_SEC = (\d+) \};", source)
        self.assertIsNotNone(swin, "price the session-start window's allowance to retention")
        sealed -= int(swin[1]) + 36000 * int(swin[2])
        music = re.search(r"enum \{ MUSIC_BURST = (\d+), MUSIC_PER_SEC = (\d+) \};", source)
        self.assertIsNotNone(music, "price music history independently of the start window")
        sealed -= int(music[1]) + 36000 * int(music[2])
        # A previous burst can still be waiting in RAM at rotation.
        writer = (Path(__file__).resolve().parents[2] / "daemon/swin.c").read_text()
        sealed -= int(re.search(r"music_buf\[(\d+)\]", writer)[1])
        # Preserve at least 1.8 B/s for keeper, AP and teardown receipts
        # and the rotation marker, beyond one worst-case minute count.
        hours = sealed / (int(consts[4]) + count * 1000 / alone + 1.8) / 3600
        self.assertGreaterEqual(hours, 10, f"one segment holds {hours:.4f} h at the limit")
        self.assertEqual(self.SEG, segment, "the tests' segment size differs from storage.c")
        # The installer's flash budget counts both segments.
        space = (Path(__file__).resolve().parents[3] / "aa-dr/packaging/waa_space.sh").read_text()
        self.assertEqual(int(re.search(r"echo \$\(\((\d+)\*1024 \+", space)[1]) * 1024, 2 * segment)

    def test_writer_retains_ten_hours_with_mandatory_receipts(self):
        # Boots 85 and 87, 2026-11-29. The keeper fixtures retain each
        # physical receipt width and round its relative time to a second.
        # Each drive has one session. Model the AP checkpoint and final stall
        # receipt at its lifecycle edges, since those rows are absent here.
        drives = (
            (85, 3216, 3205, (
                (36, 131), (155, 109), (305, 109), (607, 109), (846, 109),
                (1057, 110), (1297, 111), (1747, 111), (2017, 111), (2227, 111),
                (2377, 112), (2557, 112), (2858, 112), (3038, 112), (3215, 112),
            )),
            (87, 3200, 3190, (
                (2, 106), (35, 131), (120, 109), (270, 109), (420, 109), (660, 107),
                (691, 109), (961, 110), (1261, 111), (1591, 111), (1891, 111),
                (2191, 111), (2461, 111), (2701, 109), (2731, 111), (2971, 109),
                (3001, 112), (3122, 112), (3199, 110),
            )),
        )
        for boot, period, finish, keeper in drives:
            with self.subTest(boot=boot):
                self.check_saturated_window(period, finish, keeper)

    def check_saturated_window(self, period, finish, keeper):
        duration = 36_000_000
        start = 1_000_000_000
        def row(kind, width):
            return (kind + " pad=").ljust(width - len(f"{start} \n"), "x")

        active = self.root / "daemon.log"
        sealed = self.root / "daemon.log.1"
        # The first write rotates an existing pair, so the marker is charged
        # to the space in the new segment. Idle refill fills the short burst.
        for path, size in ((active, self.SEG - 64), (sealed, self.SEG)):
            with path.open("wb") as file:
                file.truncate(size)
        trace = [row("radio", 88), "+60000", row("radio", 88)]
        trace += [row("stall_path", 210)] * 7 + ["!stall_final"]
        trace += [f"short_path {m} " + self.short_row(m) for m in range(1, 6)]
        trace += ["!short_final"]
        # Spend the 33 KiB burst and 8 KiB key borrow, then write exactly
        # 280 B per five seconds. None of the subsequent ordinary refills
        # can pay for the refused event or a closing row at the borrow floor.
        trace += [row("radio", 280)] * 149 + [row("radio", 176)]
        events = [(ms, row("radio", 280)) for ms in range(5000, duration + 1, 5000)]
        events += [(ms, "bca refused=1") for ms in range(0, duration + 1, 60_000)]
        # The first eight permitted full-length hostnames once per drive, even
        # with a lookup in every minute and an extra closing row at disconnect.
        names = ",".join((("a" * 63 + ".") * 3 + "b" * 60 + str(i)) for i in range(8))
        dns = "dns n=4294967295 names={} naver=4294967295 session=1000000000 ready=1 unnamed=1"
        events += [(ms, "!dns " + dns.format("-")) for ms in range(60000, duration + 1, 60000)]
        for offset in range(0, duration, period * 1000):
            events.append((offset, "!dns " + dns.format(names)))
            when = start + 60_000 + offset
            events.append((offset, f"ap_checkpoint ap_ready_ms={when} dial=0"))
            for i, (second, width) in enumerate(keeper):
                ms = offset + second * 1000
                if ms < duration:
                    # The recorded drives had no pending counts on keeper
                    # receipts. Exercise one under saturation per drive period.
                    if i == 0:
                        events.append((ms, "!detail cpu sample=minute"))
                    events.append((ms, "!keeper " + row("oem_keep why=tick", width)))
            # Align the teardown to a refill tick after its ordinary write.
            ms = (offset + finish * 1000) // 5000 * 5000
            if ms < duration:
                events += [(ms, "!dns dns n=0 names=- naver=0 session=1000000000 ready=1 end=1"),
                           (ms, "finish reason=disconnected"), (ms, "!stall_final"),
                           (ms, "!final disconnected")]
        events += [(duration, "exit reason=sigterm"), (duration, "!final exit")]
        now = 0
        for ms, line in sorted(events, key=lambda item: item[0]):
            if ms > now:
                trace.append(f"+{ms - now}")
            now = ms
            trace.append(line)

        messages = self.rows_at(trace)
        contents = active.read_bytes()
        first = int(contents.split(b" ", 1)[0])
        if first != start:
            rotated_at = (first - start - 60_000) / 3_600_000
            self.fail(f"writer rotated after {rotated_at:.4f} h of saturation")
        print(f"retained 10 h with receipts: {len(contents)} B, "
              f"seal threshold {self.SEG - 384} B", flush=True)
        self.assertLessEqual(len(contents), self.SEG - 384)
        self.assertEqual(sum(len(line) for line in contents.splitlines(keepends=True)
                             if b" radio " in line), 88 + 33792 + 8192 + 56 * 36000)
        self.assertEqual(sum(s.startswith("log_rotated_unexported ") for s in messages), 1)
        self.assertEqual(sum(s.startswith("dns ") for s in messages), sum(s.startswith("!dns ") for s in trace))
        self.assertEqual(sum(s.startswith("ap_checkpoint ") for s in messages),
                         sum(s.startswith("ap_checkpoint ") for s in trace))
        self.assertEqual(sum(s.startswith("oem_keep ") for s in messages),
                         sum(s.startswith("!keeper ") for s in trace))
        self.assertEqual(sum(s.startswith("stall_overflow ") for s in messages),
                         trace.count("!stall_final"))
        self.assertEqual(sum(" end=disconnected end_row=dropped" in s for s in messages),
                         trace.count("!final disconnected"))
        self.assertIn(b" end=exit end_row=dropped\n", contents)
        self.assertRegex(contents, rb"log_rate_limited dropped=\d+ bulk=[1-9]\d*\n\d+ oem_keep ")
        self.assertNotIn("bca refused=1", messages)

    def test_hour_of_reconnects_keeps_session_evidence(self):
        # The four-reconnect daemon test supplies the row order and sizes.
        # Repeat its second connection, as in review v130s2. Its synthetic
        # keeper receipt has the widest recorded tick payload (148 B).
        sections = [line for line in Path(__file__).with_name("reconnect_rows.txt").read_text().splitlines()
                    if not line.startswith("#")]
        split = sections.index("")
        boot, attempt = sections[:split], sections[split + 1:]

        def replay_rows(rows, when, dial=1):
            for row in rows:
                offset, width, kind = row.split(" ", 2)
                command, sep, name = kind.partition(" ")
                if not sep:
                    command, name = "", command
                width = int(width) - 12  # ten-digit timestamp, space and LF
                if name == "rfcomm":
                    width += len(str(dial)) - 1
                payload = name + f" probe={dial}" if name in kinds else name + " pad="
                yield when + int(offset), command + (" " if command else "") + payload.ljust(width, "x")
                if name == "finish":
                    yield when + int(offset), "!final disconnected"

        kinds = ("projection_activated", "tcp_accepted", "shim_ended", "video_session", "finish")
        keeper = "!keeper " + "oem_keep why=tick ".ljust(148, "x")
        # Reference counts from the master's product writer with this trace.
        # Its key borrow also fills in these sustained loops. The 33 KiB burst
        # admits one more keeper row of the kinds nearest the floor: 22→23
        # shim_ended and video_session at the 20 s interval, 32→33 finish at 30 s.
        for interval, expected in ((20, [180, 360, 23, 23, 22]), (30, [120, 240, 120, 120, 33])):
            with self.subTest(interval=interval):
                events = list(replay_rows(boot, 0))
                for dial in range(1, 3600 // interval + 1):
                    when = 5000 + (dial - 1) * interval * 1000
                    events.extend(replay_rows(attempt, when, dial))
                    if interval == 30:
                        events.append((when, keeper))

                trace = []
                now = 0
                for when, row in sorted(events, key=lambda event: event[0]):
                    if when > now:
                        trace.append(f"+{when - now}")
                    now = when
                    trace.append(row)

                log = self.rows_at(trace)
                (self.root / "daemon.log").unlink()
                counts = collections.Counter(row.split()[0] for row in log)
                actual = [counts[kind] for kind in kinds]
                print(f"reconnect {interval} s: journal rows={len(log)}, {dict(zip(kinds, actual))}", flush=True)
                self.assertEqual(actual, expected, kinds)
                kept = collections.defaultdict(list)
                for row in log:
                    if match := re.fullmatch(r"(\S+) probe=(\d+)x*", row):
                        kept[match[1]].append(int(match[2]))
                # These are the exact attempts master kept, including both
                # TCP accept rows on each dial and the end rows before the
                # sustained attempt stream reaches the key floor.
                for kind, count in zip(kinds, expected):
                    copies = 2 if kind == "tcp_accepted" else 1
                    self.assertEqual(kept[kind],
                                     [dial for dial in range(1, count // copies + 1) for _ in range(copies)],
                                     kind)

    # fable-b F6: the feature stays on for every start for months; a full log
    # drops its oldest segment and keeps the newest rows within the same cap.

    def full_logs(self):
        """Both segments at capacity: daemon.log one row from its rotation."""
        old, active = self.root / "daemon.log.1", self.root / "daemon.log"
        old.write_bytes(b"1000 oldest_row\n" * (self.SEG // 16))
        active.write_bytes(b"2000 middle_row\n" * (self.SEG // 16 - 8))
        return old, active, active.read_bytes()

    def test_full_log_drops_the_oldest_segment_and_keeps_logging(self):
        old, active, middle = self.full_logs()
        self.run_fixture("row", "newest_row_1")
        self.assertEqual(old.read_bytes(), middle)
        self.assertEqual([r.split(" ", 1)[1] for r in active.read_text().splitlines()],
                         [f"log_rotated_unexported bytes={self.SEG}", "newest_row_1"])
        self.assertNotIn(b"oldest_row", old.read_bytes() + active.read_bytes())
        # A flood across starts keeps rotating; flash never holds more than the cap.
        for _ in range(4):
            self.run_fixture("burst")
            self.assertLessEqual(active.stat().st_size, self.SEG)
            self.assertLessEqual(old.stat().st_size + active.stat().st_size, 2 * self.SEG)
        self.run_fixture("row", "newest_row_2")
        text = old.read_bytes() + active.read_bytes()
        self.assertTrue(active.read_text().endswith(" newest_row_2\n"))
        self.assertNotIn(b"middle_row", text)
        self.assertIn(f" log_rotated_unexported bytes={self.SEG - 128}\n".encode(), active.read_bytes())
        self.assertNotIn(b"log_capacity_reached", text)

    def test_exported_closed_segment_is_released_and_rotates_without_a_marker(self):
        old, active, middle = self.full_logs()
        (self.root / "export.verified").write_text(
            "mx5dr-wireless-export-v1\nmx5dr-logs-test.tar\n" + "a" * 64 + "\n"
            + hashlib.sha256(old.read_bytes()).hexdigest() + "  daemon.log.1\n")
        self.run_fixture("reclaim")
        self.assertFalse(old.exists())
        self.run_fixture("row", "after_export")
        self.assertEqual(old.read_bytes(), middle)
        self.assertEqual(active.read_text().split(" ", 1)[1], "after_export\n")

    def test_a_kill_during_the_rotation_leaves_a_usable_log(self):
        # One rename replaces the oldest segment: a kill at any step leaves
        # either the old pair or the new pair, never no log and never more
        # than the cap. A kill after the rename but before the marker row
        # loses only that row (daemon.log then starts with the next row).
        for cut in ("before-rename", "after-rename", "before-dir-sync", "after-dir-sync", "partial"):
            with self.subTest(cut=cut):
                for p in self.root.glob("daemon.log*"):
                    p.unlink()
                old, active, middle = self.full_logs()
                oldest = old.read_bytes()
                self.run_fixture("row", "killed_row", cut)
                self.assertIn(old.read_bytes(), (oldest, middle))
                if old.read_bytes() == oldest:
                    self.assertEqual(active.read_bytes(), middle)
                size = old.stat().st_size + (active.stat().st_size if active.exists() else 0)
                self.assertLessEqual(size, 2 * self.SEG)
                self.run_fixture("row", "next_row")
                self.assertEqual(old.read_bytes(), middle)
                self.assertTrue(active.read_text().endswith(" next_row\n"))
                self.assertLessEqual(old.stat().st_size + active.stat().st_size, 2 * self.SEG)
                if cut == "before-rename":
                    self.assertIn(f" log_rotated_unexported bytes={self.SEG}\n", active.read_text())

    def test_ten_hours_then_saturation_keeps_the_newest_rows(self):
        (self.root / "aac").mkdir(mode=0o700)  # the preload's video state (storage_fixture.c video_state)
        proc = self.root / "proc"
        (proc / "net").mkdir(parents=True)
        (proc / "loadavg").write_text("1.20 1.30 1.40\n")
        (proc / "meminfo").write_text("MemFree: 120000 kB\nBuffers: 2000 kB\nCached: 320000 kB\n")
        (proc / "net/snmp").write_text("Tcp: InSegs OutSegs RetransSegs\nTcp: 12345678 23456789 12345\n")
        (proc / "stat").write_text("".join(f"{cpu} 1000 1 20 12345 0 0 43 0\n"
                                            for cpu in ("cpu", "cpu0", "cpu1")))
        (proc / "interrupts").write_text("           CPU0 CPU1\n" + "".join(
            f"{i}: 120000 230000 GIC {name}\n" for i, name in enumerate(
                ("wl12xx", "sdio", "usb-ehci", "uSDHC", "mmc", "ci_hdrc", " VPU_CODEC_IRQ"), 31)))
        # A wireless session's link sources: TCP extensions, the receiver's
        # connection, the decoder's interrupt and debugfs (wl12xx, a station).
        (proc / "net/netstat").write_text(
            "TcpExt: PruneCalled DelayedACKs TCPTimeouts TCPFastRetrans TCPOFOQueue TCPBacklogDrop\n"
            "TcpExt: 12 34567 89 1234 5678 0\n")
        (proc / "net/tcp").write_text(
            "  sl  local_address rem_address   st tx_queue rx_queue\n"
            "   1: 0135A8C0:14A8 6435A8C0:C350 01 00000000:0001F400 00:00000000 00000000 0 0 8 1\n")
        dbg = self.root / "debug"
        (dbg / "ieee80211/phy0/wl12xx").mkdir(parents=True)
        (dbg / "ieee80211/phy0/wl12xx/driver_state").write_text(
            "tx_queue_count[0] = 12\ntx_queue_count[1] = 0\nflags = 0x80a\nap_fw_ps_map = 0x8\n")
        (proc / "mounts").write_text(f"none {dbg} debugfs rw 0 0\n")
        stats = self.root / "wlan/statistics"
        stats.mkdir(parents=True)
        for counter in ("rx_bytes", "rx_packets", "rx_dropped", "tx_bytes", "tx_packets", "tx_dropped"):
            (stats / counter).write_text("1234567890\n")
        # Four application processes and eight kernel workers. Duplicate
        # aap_service models the daemon's memory/task row at a stable fixture PID.
        for pid, comm in enumerate(("aap_service", "L_jciAAPA", "hostapd", "aap_service",
                                    "wl12xx", "sdio", "ksoftirqd/0", "ksoftirqd/1",
                                    "irq/wl12xx", "ksdioirqd", "wl12xx_wq", "sdio_worker"), 100):
            task = proc / str(pid)
            task.mkdir()
            (task / "stat").write_text(f"{pid} ({comm}) S " + "1000 " * 19 + "\n")
            (task / "cmdline").write_bytes(b"/jci/sm/sm_svclauncher\0-l\0jciAAPA\0/jci/aapa/blmjciaapa.so\0")
            (task / "status").write_text("VmRSS: 10000 kB\nVmHWM: 11000 kB\n")
        self.run_fixture("retention")
        current, closed = self.root / "daemon.log", self.root / "daemon.log.1"
        # Ten session hours fit in one segment: what is left after a rotation.
        self.assertFalse(closed.exists())
        history = current.read_bytes()
        self.assertIn(b"first_session_row", history)
        self.assertIn(b"last_session_row", history)
        self.assertEqual(history.count(b"sample=minute"), 600)
        # Every row of the session within the sustained rate: nothing dropped,
        # with the minute fields of the Bluetooth share, BCA's services and noise.
        self.assertNotIn(b"log_rate_limited", history)
        for field in (b" bt=6/6 ", b" noise=-92 "):
            self.assertGreaterEqual(history.count(field), 600, field)
        self.assertEqual(history.count(b" bca=1.3,2.3,4.0,6.3,16.3 "), 1)
        # The video rows at their car length: one a minute and the session's end rows (waa/daemon/video.c).
        # The first observed frame is halfway through the session's first second.
        for seconds, count in ((59, 1), (60, 599)):
            self.assertEqual(history.count(f" video transport=wireless n={seconds} idle=0 lost=0 in=30/30/30/30 ".encode()), count)
        self.assertEqual(history.count(b" b500=31/1180@"), 600)
        self.assertEqual(history.count(b" video_session transport=wireless sid=1 "), 1)
        self.assertEqual(history.count(b" video_gap sid=1 "), 10)
        self.assertEqual(history.count(b" video_out_gaps sid=1 "), 1)
        # The ten-hour fixture must actually write and charge the measurement row:
        # a run where the row is enabled and a run where it is disabled both used
        # to pass here with zero video_short bytes.
        self.assertGreaterEqual(history.count(b" video_short "), 590,
                                "the retention fixture must publish completed histograms")
        costs = collections.Counter()
        for row in history.splitlines(keepends=True):
            costs[row.split()[1].decode()] += len(row)
        print("simulated 10h bytes by row", sorted(costs.items()), "total", len(history), flush=True)
        # Saturation drops the ten-hour session's oldest segment, not new rows: about 670 KB a flood at
        # the sustained rate, seven of them past the two 2,209 KiB segments after the session's 0.6 MB.
        for _ in range(7):
            self.run_fixture("burst")
        self.assertIn(b"log_rate_limited", current.read_bytes())
        self.assertNotIn(b"first_session_row", closed.read_bytes() + current.read_bytes())
        self.assertIn(b" log_rotated_unexported bytes=", closed.read_bytes() + current.read_bytes())
        self.assertLessEqual(current.stat().st_size, self.SEG)
        self.assertLessEqual(current.stat().st_size + closed.stat().st_size, 2 * self.SEG)
        self.assertNotIn(b"log_capacity_reached", current.read_bytes())

    # The car's log writer budget (storage.c BYTES_PER_SEC): what a minute may spend for ever.
    BUDGET_PER_MINUTE = 56 * 60

    def car_audio_rows(self):
        # Price the real encoder and daemon formatter, then let the simulated writer add its timestamp.
        work = self.root / "arrival-gaps"
        work.mkdir()
        for name in ("aac", "state"):
            (work / name).mkdir(mode=0o700)
        subprocess.run([FIXTURE.with_name("gap_test"), work, "budget"], check=True, timeout=30, capture_output=True)
        env = dict(self.env, WAA_DIR=str(work), WAA_STATE=str(work / "state"), WAA_AAC_DIR=str(work / "aac"),
                   WAA_STREAM_MODE=str(work / "mode"), WAA_AAC_STRIKE=str(work / "strike"), WAA_BOOT_ID="b")
        subprocess.run([FIXTURE.with_name("stream_fixture"), "agap", work / "budget.gaps"],
                       env=env, check=True, timeout=30, capture_output=True)
        rows = [row.split(b" ", 1)[1] for row in (work / "state/daemon.log").read_bytes().splitlines(keepends=True)
                if b" agap " in row]
        self.assertIn(b" n=128/18/0 ", rows[0])
        self.assertRegex(rows[0], rb" q=[0-9A-Za-z_-]/0/0 z=3,58500/220 ")
        self.assertIn(b" tail=7 ad=59000/4800 ", rows[0])
        self.assertEqual(len(b"".join(re.findall(rb" p=([0-9A-Za-z_-]+)", b"".join(rows)))), 36)
        (self.root / "car-agap").write_bytes(b"".join(rows))
        log = work / "state/daemon.log"
        log.unlink()
        subprocess.run([FIXTURE.with_name("stream_fixture"), "budget-minute"], env=env, check=True, timeout=30)
        music = [row.split(b" ", 1)[1] for row in log.read_bytes().splitlines(keepends=True)
                 if b" stream-aac" in row and b" sample=early" not in row]
        self.assertEqual([r.split()[0] for r in music], [b"stream-aac", b"stream-aac2", b"stream-aac3"])
        path = self.root / "car-audio"
        path.write_bytes(b"".join(music + rows))
        return str(path)

    def capture_road_ap(self):
        # Feed the accelerated writer the coordinator's actual messages. The workload
        # clock supplies the journal timestamps at readiness and the first live snapshot.
        wanted = self.root / "road-radio.log"
        probe = subprocess.run([sys.executable, str(Path(__file__).with_name("test_daemon.py")),
                                str(FIXTURE.with_name("waa-daemon"))],
                               env=dict(os.environ, WAA_TESTS="Trial.road_radio_rows", WAA_ROAD_RADIO_ROWS=str(wanted)),
                               capture_output=True, text=True, timeout=100)
        self.assertEqual(probe.returncode, 0, probe.stdout + probe.stderr)
        rows = wanted.read_text().splitlines()
        for kind in ("ap_checkpoint", "ap_snapshot"):
            message, = [row.split(" ", 1)[1] for row in rows if row.split()[1] == kind]
            self.env["FIXTURE_" + kind.upper()] = message

    def car_session(self, minutes, extra=(), idle=False, reconnect=False, short_end=False):
        """A car session with the car's row mix (cmu-20261123-f7c4, the v1.6.3 session, daemon.log lines
        663-915): two CPUs, the car's seven matched interrupts with their names, ten sampled processes (six
        with memory rows) and the counters' growth per minute as the car showed them; synthetic values."""
        (self.root / "aac").mkdir(mode=0o700)
        # One wide synthetic startup read. Cost five such rows in the half-hour
        # road mix; the drive under investigation had five Plays per session.
        (self.root / "aac/video-starts").write_text(
            "9000001500 2147483647 " + ",".join(["Lffffffff"] * 8) + " 2147483647\n")
        base = self.root / "car-proc"
        dbg = self.root / "debug"
        (dbg / "ieee80211/phy0/wl12xx").mkdir(parents=True)
        # Same driver_state_read counters as storage_fixture.c:tcp_scenario.
        pool = ("tx_blocks_available = 2\ntx_allocated_blocks = 28\ntx_frames_cnt = 9\n"
                "tx_allocated_pkts[0] = 9\n") if self.env.get("FIXTURE_BUSY_STALLS") else ""
        (dbg / "ieee80211/phy0/wl12xx/driver_state").write_text(
            pool + "tx_queue_count[0] = 21\ntx_queue_count[1] = 0\nflags = 0x80a\nap_fw_ps_map = 0x8\n")
        sta = dbg / "ieee80211/phy0/netdev:wlan0/stations/7a:11:22:33:44:55"
        sta.mkdir(parents=True)
        (sta / "flags").write_text("AUTH\nASSOC\nAUTHORIZED\nWME\n")
        # the car's readable cumulative statistics: five- to six-digit values, deltas of thousands
        fw = dbg / "ieee80211/phy0/wl12xx/fw-statistics"
        fw.mkdir(parents=True, exist_ok=True)
        for name in ("isr_pci_pm", "rx_fcs_err", "event_tx_stuck"):
            (fw / name).write_text("0\n")
        for name in ("retry_count", "excessive_retries"):
            (dbg / "ieee80211/phy0/wl12xx" / name).write_text("0\n")
        (sta / "last_signal").write_text("-83\n")
        for name in ("tx_retry_count", "tx_retry_failed", "rx_duplicates", "rx_dropped", "tx_filtered"):
            (sta / name).write_text("123456\n")
        stats = self.root / "wlan/statistics"
        stats.mkdir(parents=True)
        for counter in ("rx_bytes", "rx_packets", "rx_dropped", "tx_bytes", "tx_packets", "tx_dropped"):
            (stats / counter).write_text("12733\n")
        irqs = ((35, "GIC  VPU_JPG_IRQ", 0), (44, "GIC  VPU_CODEC_IRQ", 3712), (55, "GIC  mmc0", 113503),
                (56, "GIC  mmc1", 1437), (72, "GIC  usb_wakeup, fsl ehci pre interrupt, ehci_hcd:usb2", 0),
                (75, "GIC  usb_wakeup, fsl-usb2-otg, fsl ehci pre interrupt, ehci_hcd:usb1, fsl-usb2-udc", 809),
                (378, "GPIO  wl12xx", 7279), (29, "GIC  mxc_epit", 6000), (61, "GIC  imx-ipuv3", 3600))
        tasks = ((3, "ksoftirqd/0", 0, 17), (9, "ksoftirqd/1", 0, 3), (3308, "wl12xx_wq", 0, 0),
                 (3309, "irq/378-wl12xx", 0, 306), (3733, "aap_service", 277, 182), (3734, "L_jciAAPA", 69, 119),
                 (5380, "hostapd", 0, 1), (5512, "udhcpd", 0, 0), (6366, "test_storage", 0, 2),
                 ("daemon", "waa-daemon", 1, 9), (1200, "sm", 1, 1), (1911, "bds", 3, 4))
        if idle:  # G8: every task of the ticks= list idle; only an unwatched process works
            tasks = tuple((pid, comm, 0, 0) for pid, comm, _, _ in tasks if comm != "bds") + ((1911, "bds", 3, 4),)
        tasks += tuple(extra)
        rss = {3733: 7496, 3734: 9460, 5380: 1652, 5512: 664, 5560: 828, 6366: 916, "daemon": 1100}
        for m in range(minutes + (9 if reconnect else 2)):
            proc = base / str(m)
            (proc / "net").mkdir(parents=True)
            (proc / "loadavg").write_text(f"{7 + m % 3}.66 4.86 2.02 3/180 {7000 + m}\n")
            (proc / "meminfo").write_text("MemFree: 120000 kB\nBuffers: 2000 kB\nCached: 300180 kB\n")
            (proc / "net/snmp").write_text(f"Tcp: InSegs OutSegs RetransSegs\nTcp: {9236 + 19785 * m} "
                                           f"{9240 + 15800 * m} {11 * m}\n")
            (proc / "net/netstat").write_text(
                "TcpExt: PruneCalled DelayedACKs TCPTimeouts TCPFastRetrans TCPOFOQueue TCPBacklogDrop\n"
                f"TcpExt: 0 {256 * m} {2 * m} {9 * m} {3 * m} 0\n")
            (proc / "net/tcp").write_text(
                "  sl  local_address rem_address   st tx_queue rx_queue\n"
                "   1: 0135A8C0:14A8 6435A8C0:C350 01 00000000:00000000 00:00000000 00000000 0 0 8 1\n")
            (proc / "mounts").write_text(f"none {dbg} debugfs rw 0 0\n")
            (proc / "stat").write_text("".join(
                f"{cpu} {base_user + 900 * n} {30 * n} {1750 * n + skew} {idle + 3000 * n} {75 * n} 0 {35 * n} 0\n"
                for cpu, base_user, idle, n, skew in (("cpu", 1000, 12345, 2*m, int(m >= 2)),
                                                       ("cpu0", 600, 4000, m, 0), ("cpu1", 400, 8345, m, 0))))
            (proc / "interrupts").write_text("           CPU0       CPU1       \n" + "".join(
                f"{n:3}: {start + step * m:10} {0:10}       {name}\n" for n, name, step in irqs
                for start in (1013,)))
            for pid, comm, user, system in tasks:
                proc_id = LINUX_PID_LIMIT + pid if isinstance(pid, int) else pid
                task = proc / str(proc_id)
                task.mkdir()
                fields = ["S"] + ["0"] * 19
                fields[11:13] = [str(user * m), str(system * m)]
                fields[19] = "499"
                (task / "stat").write_text(f"{proc_id} ({comm}) {' '.join(fields)}\n")
                argv = (b"/jci/sm/sm_svclauncher\0-l\0jciAAPA\0/jci/aapa/blmjciaapa.so\0" if pid == 3734 else
                        b"/jci/sm/sm_svclauncher\0-l\0other\0/jci/other.so\0" if comm == "sm_svclauncher" else b"x\0")
                (task / "cmdline").write_bytes(argv)
                # aap_service grew 7.5 MB to 30.6 MB in the car's session; jciAAPA a little, now and then
                grow = {3733: 2304 * m, 3734: 68 * (m // 3)}.get(pid, 0)
                if pid in rss:
                    (task / "status").write_text(f"VmRSS: {rss[pid] + grow} kB\nVmHWM: {rss[pid] + grow + 512} kB\n")
        # FIXTURE_DIAG: the receiver's queue and TCP_INFO every second, as the car's kernel answers them
        (self.root / "thermal_temp").write_text("61250\n")
        # (a bad car minute: one held and one lost stall a minute, storage_fixture.c "car")
        self.env.update(FIXTURE_PROC=str(base), WAA_DEBUGFS=str(dbg), FIXTURE_DIAG="car",
                        WAA_THERMAL=str(self.root / "thermal_temp"), FIXTURE_CAR_FWSTATS="1",
                        FIXTURE_CAR_AUDIO=self.car_audio_rows())
        if short_end:
            self.env["FIXTURE_SHORT_END"] = "1"
        if reconnect:
            self.env["FIXTURE_RECONNECT"] = "1"

        r = subprocess.run([FIXTURE, "car", str(minutes)], cwd=self.root, env=self.env, timeout=300)
        self.assertEqual(r.returncode, 0)
        log = (self.root / "daemon.log").read_bytes()
        return log, log[log.rfind(b"\n", 0, log.index(b" first_session_row\n")) + 1:].splitlines(keepends=True)

    def test_cpu_omits_only_an_exact_two_core_sum(self):
        # v1.6.13, survey of boots 97–109: one aggregate differed from the core sum.
        _, rows = self.car_session(2)
        cpu = [r for r in rows if b" cpu " in r]
        self.assertEqual(len(cpu), 3)
        self.assertEqual([b" cpu=" in r for r in cpu], [False, True, False])
        self.assertIn(b" cpu=1800,60,3501,6000,150,0,70,0 ", cpu[1])
        for row in cpu:
            self.assertIn(b" cpu0=900,30,1750,3000,75,0,35,0 cpu1=900,30,1750,3000,75,0,35,0", row)

    def test_irq_windows_preserve_totals_at_five_minutes_and_a_brief_end(self):
        _, rows = self.car_session(7, short_end=True)
        baseline = [r for r in rows if b" irq irq=" in r]
        deltas = [r.split(b" irq ")[1].strip() for r in rows if b" irq " in r and b" d=" in r]
        # car_proc selects snapshot 8 at end, at the same clock tick as minute 7.
        self.assertEqual(len(baseline), 7)
        self.assertEqual(deltas, [
            b"elapsed_ms=300000 d=44:18560,55:567515,56:7185,75:4045,378:36395",
            b"elapsed_ms=120000 d=44:11136,55:340509,56:4311,75:2427,378:21837",
        ])

    def test_irq_windows_rebase_resets_and_reappearing_lines(self):
        # Same /proc/interrupts layout as car_session. One counter resets and
        # passes its old value within five minutes. Another line disappears.
        for m, (vpu, mmc) in enumerate(((10, 900), (20, 910), (5, None), (21, 7),
                                       (25, 9), (30, 10), (40, 12), (None, None))):
            proc = self.root / str(m)
            proc.mkdir()
            if vpu is not None:
                lines = f"CPU0 CPU1\n 44: {vpu} 0 GIC VPU_CODEC_IRQ\n"
                if mmc is not None:
                    lines += f" 55: {mmc} 0 GIC mmc0\n"
                # USB disappears before the first checkpoint. Keep its last increase.
                if m < 3:
                    lines += f" 75: {2 * m} 0 GIC usb\n"
                (proc / "interrupts").write_text(lines)
        self.env["FIXTURE_PROC"] = str(self.root)
        self.run_fixture("irq-windows")
        irq = [r.split(" irq transport=wired ")[1] for r in (self.root / "daemon.log").read_text().splitlines()
               if " irq transport=wired " in r]
        self.assertEqual(irq, [
            "irq=44 count=10 name=GIC VPU_CODEC_IRQ", "irq=55 count=900 name=GIC mmc0",
            "irq=75 count=0 name=GIC usb", "irq=44 count=5 name=GIC VPU_CODEC_IRQ",
            "irq=55 count=7 name=GIC mmc0", "elapsed_ms=300000 d=44:25,55:3,75:4", "elapsed_ms=60000 d=44:10,55:2",
        ])

    def test_fwgate_windows_keep_changes_and_the_largest_read(self):
        for command, changes, maxima in (
            ("rows", [1, 10, 20, 30, 31], [6364, 2000, 2000, 2000]),
            ("rows-slow", [1, 10, 20, 30, 31], [9000] * 4),
            ("rows-changes", list(range(1, 32)), [100] * 4),
        ):
            with self.subTest(command=command):
                out = subprocess.check_output([FIXTURE.with_name("test_fwread"), command], text=True, timeout=30)
                gates = [(int(m), dict(w.split("=", 1) for w in words)) for m, kind, *words
                         in map(str.split, out.splitlines()) if kind == "fwgate"]
                self.assertEqual([m for m, _ in gates], changes)
                self.assertEqual([(m, int(f["cost_max_us"])) for m, f in gates if "cost_max_us" in f],
                                 list(zip((10, 20, 30, 31), maxima)))
                self.assertFalse(any("cost_us" in f for _, f in gates))
                for m, f in gates:
                    if 1 < m <= 30:
                        self.assertEqual(int(f["n"].split("/")[0]), 1 if command == "rows-slow" else 120)
                    if command == "rows-changes" and m <= 30:
                        self.assertEqual(int(f["set"]), 120 if m % 2 == 0 else 0)

    def test_minute_reader_keeps_only_observed_or_recoverable_fields(self):
        from runpy import run_path
        reader = run_path(str(Path(__file__).resolve().parents[2] / "tools/daemon_rows.py"))
        # Writer order is link, gate if due, resources. IRQ deltas follow resources.
        rows = """0 resources sample=active
60 link n=60
61 fwgate n=120/130 set=2 err=1 mode=2hz
62 resources sample=minute
120 link n=60
122 resources sample=minute
123 irq elapsed_ms=300000 d=44:5000
180 link n=60
181 fwgate n=120/130 set=0 mode=2hz cost_max_us=7000
182 resources sample=minute
240 link n=60
241 log_rate_limited dropped=1 bulk=0
242 resources sample=minute
300 link n=60
302 resources sample=end
303 finish
360 link n=60
362 resources sample=minute""".splitlines()
        self.assertIn("minute_observations", reader.keys())
        minutes = list(reader["minute_observations"](rows))
        self.assertEqual([(n, s) for n, s in minutes if " fwgate " in s],
                         [(3, rows[2]), (5, "120 fwgate set=2 err=1 mode=2hz"), (9, rows[8])])
        self.assertFalse(any(" d=44:" in s for _, s in minutes))
        self.assertIn((7, "123 irq transport=wireless elapsed_ms=300000 d=44:5000"),
                      list(reader["observations"](rows)))
        old = ["60 fwgate n=12/13 set=0 cost_us=300/500 mode=2hz", "61 irq transport=wireless d=44:50",
               "120 link", "121 resources transport=wireless sample=minute hz=100"]
        self.assertEqual(list(reader["minute_observations"](old)), list(enumerate(old, 1)))

    def test_link_and_wlan_repeat_state_at_reconnect_and_only_on_change(self):
        _, rows = self.car_session(3, reconnect=True)
        data = [dict(x.split(b"=", 1) for x in r.split()[2:] if b"=" in x)
                for r in rows if b" wlan " in r]
        # Initial value, unchanged minute, changed RX alone, then TX alone.
        with self.subTest(row="wlan"):
            self.assertEqual([(d.get(b"rx_drops"), d.get(b"tx_drops")) for d in data[:4]],
                         [(b"12733", b"12733"), (None, None), (b"12734", None), (None, b"-1")])
        links = [next((x for x in r.split() if x.startswith(b"bca=")), None) for r in rows if b" link " in r]
        self.assertEqual(links[:4], [b"bca=1.3,2.3,4.3,6.3,16.3", b"bca=1.3,2.3,4.0,6.3,16.3", None, None])
        self.assertEqual(sum(b"rx_drops" in d and b"tx_drops" in d for d in data), 3)
        self.assertEqual(sum(x is not None for x in links), 4)

    def test_daemon_reader_expands_sparse_observations(self):
        from runpy import run_path
        path = Path(__file__).resolve().parents[2] / "tools/daemon_rows.py"
        self.assertTrue(path.is_file(), "missing shared reader for compact daemon.log measurements")
        records = run_path(str(path))["observations"]
        trace = """1 startup
2 resources sample=active
3 wlan rx_drops=9 tx_drops=-1
4 stream-aac3 gen=7 sess=1 starts=0 rx=0 sample=early session=wireless
60 link bca=1.3
61 resources sample=minute
62 wlan tx_drops=1
63 cpu elapsed_ms=60 cpu0=1,2,3,4,5,6,7,8 cpu1=8,7,6,5,4,3,2,1
120 link
121 resources sample=minute
122 wlan rx_drops=0
123 stream-aac3 starts=1 rx=12
180 link
181 resources sample=minute
183 stream-aac gen=7 sess=1 own_units=2
190 resources sample=end
200 resources transport=wired sample=active
201 wlan transport=wired rx_drops=0 tx_drops=2
260 resources transport=wired sample=minute
261 stream-aac3 starts=0 rx=0 session=wired
262 stream-aac2 gen=7 sess=1 own_sched=1/0 session=wired
300 startup
301 resources sample=minute
302 link
303 wlan rx_bytes=4
310 resources sample=active
311 stream-aac3 gen=8 sess=2 rx=9 sample=early session=wireless
370 resources sample=minute
371 stream-aac3 state=unavailable
430 resources sample=minute"""
        rows = list(records(trace.splitlines()))
        def fields(kind):
            return [dict(x.split("=", 1) for x in line.split()[2:] if "=" in x)
                    for _, line in rows if line.split()[1] == kind]
        self.assertEqual([r.get("bca") for r in fields("link")], ["1.3", "1.3", "1.3", None])
        self.assertEqual([(r.get("rx_drops"), r.get("tx_drops")) for r in fields("wlan")],
                         [("9", "-1"), ("9", "1"), ("0", "1"), ("0", "2"), (None, None)])
        self.assertEqual([(r["sample"], r["session"], r["rx"]) for r in fields("stream-aac3") if "rx" in r],
                         [("early", "wireless", "0"), ("minute", "wireless", "0"),
                          ("minute", "wireless", "12"), ("minute", "wireless", "12"),
                          ("minute", "wired", "0"), ("early", "wireless", "9")])
        self.assertEqual(fields("cpu")[0]["cpu"], ",".join(["9"] * 8))
        self.assertTrue(all(r["hz"] == "100" for r in fields("resources")))
        self.assertEqual(fields("stream-aac")[0]["sample"], "minute")
        self.assertNotIn("sample", fields("stream-aac2")[0])  # full wired end row
        # Legacy minutes without an audio row already meant no observation.
        old = ["1 resources transport=wireless sample=active hz=100",
               "2 stream-aac3 gen=7 sess=1 rx=2 sample=early session=wireless",
               "3 resources transport=wireless sample=minute hz=100"]
        self.assertEqual([s for _, s in records(old)], old)

        # The IRQ name is the kernel's raw text. Existing text readers also
        # match 'hz=<n> self_ms=<n>' and the original order of audio tags.
        core = "1,1,1,1,1,1,1,1"
        compact = ["1 irq irq=33 count=600 name=GIC  VPU_CODEC_IRQ",
                   "2 resources sample=active load=1 hz=250 self_ms=1",
                   "3 resources sample=minute load=1 self_ms=2",
                   f"4 cpu elapsed_ms=60000 cpu0={core} cpu1={core}",
                   "5 wlan rx_bytes=0 rx_drops=4 tx_bytes=0 tx_drops=2",
                   "6 wlan rx_bytes=5 tx_bytes=6",
                   "7 link n=60 bca=1.3 sta=0/0/0/0/0 cpu_ms=1",
                   "8 link n=60 cpu_ms=1",
                   "9 stream-aac gen=1 sess=2 own_units=3",
                   "10 stream-aac2 gen=1 sess=2 xrun=1 session=wired"]
        expected = ["1 irq transport=wireless irq=33 count=600 name=GIC  VPU_CODEC_IRQ",
                    "2 resources transport=wireless sample=active load=1 hz=250 self_ms=1",
                    "3 resources transport=wireless sample=minute load=1 hz=100 self_ms=2",
                    f"4 cpu transport=wireless elapsed_ms=60000 cpu=2,2,2,2,2,2,2,2 cpu0={core} cpu1={core}",
                    "5 wlan transport=wireless rx_bytes=0 rx_drops=4 tx_bytes=0 tx_drops=2",
                    "6 wlan transport=wireless rx_bytes=5 rx_drops=4 tx_bytes=6 tx_drops=2",
                    "7 link n=60 bca=1.3 sta=0/0/0/0/0 cpu_ms=1",
                    "8 link n=60 bca=1.3 cpu_ms=1",
                    "9 stream-aac gen=1 sess=2 own_units=3 session=wireless sample=minute",
                    "10 stream-aac2 gen=1 sess=2 xrun=1 session=wired sample=minute"]
        self.assertEqual([s for _, s in records(compact)], expected)

    def test_native_dhcp_resources(self):
        dhcp = LINUX_PID_LIMIT + 5560
        _, rows = self.car_session(1, extra=((5560, "waa-dhcp", 158, 380),))
        tasks = [r.decode() for r in rows if b" task " in r]
        self.assertTrue(any(re.search(r" ticks=[^ ]*waa-dhcp:158/380", row) for row in tasks), tasks)
        memory = [r.decode() for r in rows if b" memory " in r]
        self.assertTrue(any(f"waa-dhcp.{dhcp}:828" in row for row in memory), memory)

    def test_top_ranks_every_unwatched_process(self):
        """C6 (adv17 codex F8): top= names the busiest tasks we do not watch, ranked over every process of
        the minute's /proc walk, not only over the radio/softirq threads the task row keeps (the car's bds
        at 7 ticks a minute outranks ksoftirqd/1 at 3)."""
        log, rows = self.car_session(3)
        tasks = [r.decode() for r in rows if b" task " in r]
        self.assertTrue(tasks, rows)
        self.assertTrue(all(" top=irq/378-wl12xx:306,ksoftirqd/0:17,bds:7" in t for t in tasks), tasks)

    def test_task_row_keeps_its_suffix_and_ranks_launchers(self):
        """G8 (adv17b codex D7): the ticks= list is finished (its ",+k" for the tasks left out, or "-" when
        none had ticks) before top= is appended; an sm_svclauncher that is not jciAAPA's is an ordinary
        process in the top= ranking."""
        log, rows = self.car_session(1, extra=((4000, "sm_svclauncher", 0, 50),))
        tasks = [r.decode() for r in rows if b" task " in r]
        self.assertTrue(tasks, rows)
        for t in tasks:
            self.assertRegex(t, r" ticks=([^ ,]+:\d+/\d+,){3}[^ ,]+:\d+/\d+,\+\d+ top=", t)
            self.assertIn(" top=irq/378-wl12xx:306,sm_svclauncher:50,ksoftirqd/0:17\n", t)

    def test_task_row_with_every_task_idle(self):
        """G8: no task of the ticks= list had ticks: "ticks=-", then top= (it used to print
        "ticks= top=...-")."""
        log, rows = self.car_session(1, idle=True)
        tasks = [r.decode() for r in rows if b" task " in r]
        self.assertTrue(tasks, rows)
        self.assertTrue(all(t.endswith(" ticks=- top=bds:7\n") for t in tasks), tasks)

    def road_sample_messages(self, rows, driver_rows):
        # Keep one representative production row per kind. The padded rows in
        # the storage stress fixture are loads only; obtain those formats from
        # the stream, radio probe, firmware worker and archive keeper fixtures.
        external = {b"radio", b"radio_ap", b"radio_phy", b"radio_sta", b"radio_coex", b"bca",
                    b"stream-aac", b"stream-aac2", b"stream-aac3", b"stream_stop", b"oem_keep",
                    b"fwread", b"fwgate", b"txq"}
        messages = [row.split(b" ", 1)[1].rstrip(b"\n") for row in rows
                    if row.split()[1] not in external and (row.split()[1] != b"resources" or b"sample=minute " in row)]
        radio = [row.split(b" ", 1)[1] for row in (self.root / "road-radio.log").read_bytes().splitlines()]

        stream = self.root / "road-stream"
        stream.mkdir()
        for name in ("state", "aac", "shim"):
            (stream / name).mkdir(mode=0o700)
        env = dict(self.env, WAA_STATE=str(stream / "state"), WAA_DIR=str(stream / "shim"),
                   WAA_AAC_DIR=str(stream / "aac"), WAA_STREAM_MODE=str(stream / "mode"),
                   WAA_AAC_STRIKE=str(stream / "strike"), WAA_BOOT_ID="boot-1", WAA_AAP_PID="4242")
        fixtures = []
        for action, kinds in (("minute", {b"stream-aac", b"stream-aac2", b"stream-aac3"}),
                              ("h4", {b"stream_stop"})):
            log = stream / "state/daemon.log"
            log.unlink(missing_ok=True)
            subprocess.run([FIXTURE.with_name("stream_fixture"), action], env=env, check=True,
                           capture_output=True, timeout=30)
            fixtures.extend(row.split(b" ", 1)[1] for row in log.read_bytes().splitlines()
                            if row.split()[1] in kinds and (action == "h4" or
                                (b" sample=early" not in row and b" session=" not in row)))

        self.ring([40000])
        self.look()
        oem = self.rows()[-1].encode()
        fwread = subprocess.check_output([FIXTURE.with_name("test_fwread"), "rows-breach"], timeout=30).splitlines()
        # the voice-link reader's rows of one call (calllink_test.c "rows"): the widest row stands for all four
        call = subprocess.check_output([FIXTURE.with_name("test_calllink"), "rows"], timeout=60).splitlines()
        self.assertEqual(len(call), 4)
        call = [max(call, key=len)]
        self.assertRegex(call[0], rb"^call_link st=3 lt=2 ti=254 w=254 lat=65535 eff=255 pk=ffff role=1 mode=2$")
        samples = {}
        radio = [r for r in radio if r.startswith((b"radio sta=1 ", b"radio_ap ", b"radio_phy ",
                                                   b"radio_sta ", b"radio_coex ", b"bca service=6 status=3 "))]
        for row in messages + fixtures + [oem] + fwread + driver_rows + radio + call:
            kind, _, fields = row.partition(b" ")
            # video_short's compact fields have no '=': it is a production row too.
            if b"=" in fields or kind == b"video_short":
                # CPU milliseconds vary with the host. Use a fixed value width
                # for timing fields while keeping the formatter's field names.
                row = re.sub(rb"(?<= cpu_ms=)\d+|(?<= self_ms=)\d+", b"9", row)
                samples.setdefault(kind.decode(), row)
        return samples

    def measured_road_mix(self, rows, driver_rows):
        # Counts per 30 minutes and rounded newline-inclusive widths from the
        # 69 full boot-clock minutes of the first v1.6.6 upload (36 and 33).
        # The fourth column is the reference formatter width for the synthetic
        # sample. Price changes in its output against the observed car width.
        # The v1.6.13 survey found roughly 13 changing receive samples per 30
        # minutes and 5 useful periodic receipts per 7. The core-hour stress
        # case below still plays music and charges its counters every minute.
        mix = (
            ("link", 30, 237, 225), ("video_short", 30, 0, 0), ("video_gap", 33, 209, 226), ("video", 30, 188, 224),
            ("stream-aac3", 13, 166, 153), ("agap", 25, 0, 0), ("task", 30, 160, 166),
            ("resources", 30, 148, 146), ("cpu", 30, 142, 152), ("wlan", 30, 126, 129),
            ("video_worst", 26, 133, 144), ("stream-aac", 24, 127, 228), ("radio", 30, 95, 102),
            ("stream-aac2", 24, 114, 227), ("stall", 17, 149, 166),
            ("tcp", 30, 78, 76), ("wlfw", 30, 43, 49),
            ("oem_keep", 5, 109, 112), ("video_out_gaps", 12, 68, 195), ("memory", 9, 64, 198),
            ("txq", 6, 86, 75), ("bca", 6, 64, 68), ("stream_stop", 1, 191, 183),
            ("radio_assoc", 2, 95, 91), ("fwread", 3, 50, 54), ("radio_ap", 1, 170, 203),
            ("radio_phy", 1, 88, 92), ("radio_sta", 1, 70, 90), ("radio_coex", 1, 34, 38),
            # Not from the car yet: one call in the half hour (idle, connected, a changed link, idle), each
            # priced as the widest row the formatter can write.
            ("call_link", 4, 82, 82),
            ("input", 30, 0, 0), ("video_start", 5, 0, 0),
            ("stall_path", 17, 0, 0),
            ("ap_checkpoint", 1, 0, 0), ("ap_snapshot", 1, 0, 0),
        )
        samples = self.road_sample_messages(rows, [r.encode() for _, r in driver_rows])
        # Actual IRQ windows and diagnostic gate rows have unequal sizes and cadences.
        timed = collections.defaultdict(list)
        start = int(rows[0].split()[0])
        for m in range(1, 31):
            timed[m].extend(r.decode().split(" ", 1)[1].strip() for r in per_minute_rows(rows, start, m)
                            if b" irq " in r and b" d=" in r)
        for m, row in driver_rows:
            if m <= 30 and row.startswith("fwgate "):
                timed[m].append(row)
        self.assertEqual({kind for kind, _, _, _ in mix} - samples.keys(), set(), "missing production rows")
        start_bytes = 12 + len(samples["video_start"]) + 1  # 11-digit uptime + space + LF
        self.assertIn(b" c=2147483647 ", samples["video_start"])
        self.assertLessEqual(start_bytes, 133)
        input_row = samples["input"].decode()
        full_rows = {"input": [input_row], "agap": (self.root / "car-agap").read_text().splitlines(),
                     "video_start": [samples["video_start"].decode()],
                     "ap_checkpoint": [samples["ap_checkpoint"].decode()],
                     "ap_snapshot": [samples["ap_snapshot"].decode()]}
        trace = []
        expected = collections.Counter()
        for minute in range(30):
            trace.append("+60000")
            for row in timed[minute + 1]:
                trace.append(row)
                expected[row.split()[0]] += 1
            for family, count, car_width, reference in mix:
                copies = ((minute + 1) * count // 30) - (minute * count // 30)
                if family in ("ap_checkpoint", "ap_snapshot"):
                    copies = int(minute == 0)  # one AP start in this half hour
                sample = samples[family]
                # Baselines or changes: ~9% of link rows and ~3% of wlan rows on v1.6.13.
                if family == "link" and minute % 10:
                    sample = re.sub(rb" bca=\S+", b"", sample)
                if family == "wlan" and minute:
                    sample = re.sub(rb" (rx|tx)_drops=\S+", b"", sample)
                payload_width = car_width - reference + len(sample)
                messages = full_rows.get(family, [(family + " ").ljust(payload_width, "x")])
                if family == "video_short":
                    # A histogram is a measurement. Start asserting coverage once
                    # the first elapsed minute has supplied real surplus.
                    if minute:
                        trace.append(f"short_path {minute} " + samples[family].decode())
                    expected[family] += bool(minute)
                else:
                    trace.extend(messages * copies)
                    expected[family] += copies * len(messages)
        out = self.root / "road-mix"
        out.mkdir()
        subprocess.run([FIXTURE, "rows", "-"], cwd=out, env=self.env, text=True, check=True,
                       input="\n".join(trace) + "\n", timeout=60)
        log = (out / "daemon.log").read_bytes()
        self.assertNotIn(b" log_rate_limited ", log)
        self.assertLessEqual(max(map(len, log.splitlines(keepends=True))), 383)

        lines = log.splitlines(keepends=True)
        start = int(lines[0].split()[0])
        short_rows = [r for r in lines if b" video_short " in r]
        short_minutes = {(int(r.split()[0]) - start) // 60000 for r in short_rows}
        short_per_min = sum(map(len, short_rows)) / 30
        print(f"combined road mix input={expected['input']} agap={expected['agap']} "
              f"video_start={expected['video_start']} (widest {start_bytes} B)", flush=True)
        print(f"video_short road mix {len(short_minutes)}/29 after refill, "
              f"{len(short_minutes)}/30 overall; {short_per_min:.1f} B/min", flush=True)
        self.assertEqual(len(short_minutes), 29, "road mix short coverage after initial refill")
        self.assertEqual(short_minutes, set(range(1, 30)))
        self.assertEqual(collections.Counter(row.split()[1].decode() for row in lines), expected)
        self.assertNotIn(b" short_overflow ", log, "the road mix must leave the measurement funded")
        return len(log) / 30

    def test_pending_input_waits_for_writer_credit(self):
        aac = self.root / "aac"
        aac.mkdir()
        # One completed result from the preload's input1 format.
        (aac / "inputs").write_text("input1 4242 0\n1000001000 90 95 2 2 150 140\n")
        self.run_fixture("input-credit")
        rows = (self.root / "daemon.log").read_text().splitlines()
        inputs = [int(row.split()[0]) for row in rows if " input " in row]
        print(f"input journal timestamps={inputs}; spent=1000060000 refilled=1000240000", flush=True)
        self.assertEqual(inputs, [1000240000], "pending input must be written once, after refill")

    def test_car_session_fits_the_writer_budget(self):
        """The car's v1.6.3 session wrote 3.0-4.7 KB a wall minute before this build's rows; the writer
        allows 3,360 B a minute (and a 33 KiB burst). A 30-minute car session with every row of this build
        and three long video gaps every minute must lose no row. Price the ordinary input-bearing
        minutes individually and charge the full minutes, including the diagnostic rows, to the burst."""
        self.capture_road_ap()
        log, rows = self.car_session(30)
        per_minute = collections.defaultdict(collections.Counter)
        start = int(rows[0].split()[0])
        for row in rows:
            kind = row.split()[1].decode()
            minute = (int(row.split()[0]) - start + 59999) // 60000
            per_minute[minute][kind] += len(row)
        audio = [r for r in per_minute_rows(rows, start, 5) if b" stream-aac" in r]
        self.assertEqual(len(audio), 3, "price a minute of changing music counters")
        self.assertIn(b" own_units=9999999 ", audio[0])
        self.assertIn(b" own_cpu_ms=9999999 ", audio[1])
        self.assertIn(b" rx=9999999 ", audio[2])
        self.assertFalse(any(b" sample=minute" in r or b" session=wireless" in r for r in audio))
        busy = [len(r) for r in rows if b" input " in r]
        self.assertEqual(sum(b"input n=15 " in r for r in rows), 7)
        busy_minutes = [m for m, kinds in per_minute.items() if kinds["input"]]
        self.assertEqual(busy_minutes, list(range(4, 30, 4)))
        self.assertEqual(len(busy), len(busy_minutes), "one bounded input row per busy minute")
        print(f"input rows, busy {max(busy)} B, idle 0 B", flush=True)
        wide_lag = re.compile(rb" lag=\d{6}/204/987/3021/4567/13/[12]/149[01]/149[01]o")
        self.assertGreaterEqual(sum(1 for r in rows if wide_lag.search(r)), 29,
                                "budget must include the measured video delay")
        self.assertEqual(sum(b" video_gap " in r and b" lag=3021o" in r for r in rows), 90)
        self.assertTrue(any(b" video_worst " in r and b" lag=3021o" in r for r in rows))
        self.assertEqual(sum(b" video lag=" in r for r in rows), 3)
        self.assertLessEqual(max(map(len, rows)), 383)
        events = ("video_gap", "video_out_gaps", "video_worst", "bca", "oem_keep", "stall", "stall_path", "stall_overflow")
        ordinary = {m: sum(size for kind, size in per_minute[m].items() if kind not in events)
                    for m in range(3, 30)}
        average = sum(ordinary.values()) / len(ordinary)
        gap_minute = sum(size for kind, size in per_minute[5].items() if kind not in ("oem_keep", "stall", "stall_path", "stall_overflow"))
        bad_minute = sum(per_minute[5].values()) - per_minute[5]["oem_keep"]
        print(f"car minute (ordinary) {average:.1f} B; with three "
              f"gaps {gap_minute}, and two stalls {bad_minute}; budget {self.BUDGET_PER_MINUTE}", flush=True)
        shorts = [r for r in rows if b" video_short " in r]
        self.assertGreater(len(shorts), 0, "the budget must charge the short-gap rows")
        self.assertGreater(per_minute[5]["video_short"], 0, "the three-gap minute must price its short row")
        print(f"video_short rows {len(shorts)} (widest {max(map(len, shorts))} B) "
              f"in {len({(int(r.split()[0]) - start) // 60000 for r in shorts})}/30 minutes", flush=True)
        # No row master writes may be dropped: the measurement spends only surplus, and a refused one
        # is counted by its own receipt instead of a log_rate_limited row.
        self.assertEqual(log.count(b" log_rate_limited "), 0, "rows were dropped")
        self.assertTrue(rows[-1].endswith(b" last_session_row\n"))
        self.assertEqual(sum(row.count(b" video_gap ") for row in rows), 90)
        source = (Path(__file__).resolve().parents[2] / "daemon/storage.c").read_text()
        burst = int(re.search(r"BURST_BYTES = (\d+)", source)[1])
        reserve = int(re.search(r"enum \{ EVENT_RESERVE = (\d+) \};", source)[1])
        # with the diagnostic wl12xx.ko (CMU TUNE item radio): the rows fwread.c writes in a car-like 30-minute
        # session (waa/tests/daemon/fwread_test.c "rows": the real worker and formatting against its fake
        # nl80211 peer), each with this writer's timestamp, a space and the newline, added per minute
        for m in ordinary:
            fw, = [r for r in per_minute_rows(rows, start, m) if b" wlfw " in r]
            self.assertIn(b" fx=2220/12000/60/3000/660 ", fw)
        # Repeat the same two-stall, changing-music, busy-input minute for an hour.
        # IRQ and diagnostic rows keep their actual sizes and positions within it.
        core = gap_minute - sum(per_minute[5][k] for k in ("video_short", "short_overflow", "irq"))
        core += per_minute[5]["stall"] + max(busy)
        full_fields = sum(max(len(match[0]) for r in rows if (match := re.search(pattern, r))) for pattern in
                          (rb" bca=\S+", rb" rx_drops=\S+", rb" tx_drops=\S+", rb" cpu=\S+"))
        for command, mode in (("rows-changes", "changing gate"), ("rows-slow", "1min"), ("rows", "2hz")):
            with self.subTest(mode=mode):
                output = subprocess.check_output([str(FIXTURE.with_name("test_fwread")), command],
                                                 text=True, timeout=30).splitlines()
                diag = [(int(m), row) for m, row in (line.split(" ", 1) for line in output)]
                self.assertEqual(sum(m <= 30 and r.startswith("txq ") for m, r in diag), 6)
                diagnostic = collections.Counter()
                for m, row in diag:
                    diagnostic[m] += len(row.encode()) + len(rows[-1].split()[0]) + 2
                costs = [core + per_minute[m]["irq"] + diagnostic[m] for m in range(1, 31)] * 2
                allowance = self.BUDGET_PER_MINUTE + (burst - reserve) // 60
                headroom = (60 * self.BUDGET_PER_MINUTE + burst - reserve - sum(costs)) // 60
                print(f"core hour {mode}: {sum(costs)} B; headroom {headroom} B/min; "
                      f"peak {max(costs)} B, repeated peak headroom {allowance - max(costs)} B/min; "
                      f"with optional counters changing {headroom - full_fields} B/min", flush=True)
                # Replay the same hour with optional counters changing every minute.
                credit = burst
                for size in costs:
                    credit = min(burst, credit + self.BUDGET_PER_MINUTE) - size - full_fields
                    self.assertGreaterEqual(credit, reserve)
                priced = {m: size + diagnostic[m] for m, size in ordinary.items()}
                peak = max(busy_minutes, key=priced.__getitem__)
                print(f"largest ordinary input-bearing minute with driver {mode}: {priced[peak]} B (minute {peak})",
                      flush=True)
                total = sum(priced.values())
                print(f"ordinary with driver {mode}: {total}/{len(ordinary)} = {total / len(ordinary):.1f} B",
                      flush=True)

                # Charge even the exempt receipts, and spend an entire minute in one
                # batch after refill. This leaves less credit than spreading the rows out.
                credit = burst - sum(per_minute[0].values())
                for m in range(1, 31):
                    minute_bytes = sum(per_minute[m].values()) + diagnostic[m]
                    credit = min(burst, credit + self.BUDGET_PER_MINUTE) - minute_bytes
                    with self.subTest(minute=m, bytes=minute_bytes):
                        self.assertGreaterEqual(credit, 80 + reserve, "writer's detail reserve exhausted")
        # Full minutes from both v1.6.6 drives measured about 2,450 B/min.
        # This workload includes video, full audio observations, input every minute,
        # firmware, stalls and archive receipts together.
        road_mean = self.measured_road_mix(rows, diag)
        target = self.BUDGET_PER_MINUTE * 70 // 100
        print(f"car mix {road_mean:.1f} B/min against {self.BUDGET_PER_MINUTE} B/min "
              f"(70% target {target} B/min)", flush=True)
        self.assertLessEqual(road_mean, self.BUDGET_PER_MINUTE)
        # the largest minute (the session end) writes more than the sustained rate: the writer is a token
        # bucket, so the check that no row is lost is the log_rate_limited count above, not a per-minute cap
        self.assertLessEqual(gap_minute, self.BUDGET_PER_MINUTE)
        # the bad minute's two stalls are rows of their own (the held one and the lost one); such a minute may
        # write more than the sustained rate: the burst carries an hour of them before the detail rows yield
        self.assertEqual(sum(row.count(b" stall ") for row in per_minute_rows(rows, start, 5)), 2)
        self.assertEqual([m for m in range(1, 31) if per_minute[m]["irq"]], list(range(5, 31, 5)))

    def test_two_reconnects_within_two_minutes_keep_every_row(self):
        """The first drive (cmu-20261124) refused 70 detail rows and 9 others after its fatal stall: the
        session end, a 58 s session 8 s later (no cpu, task, wlan, tcp, irq or radio row at all) and another
        start 8 s after that spent the credit, and the bad minutes after it never gave it back. Two ends and
        two starts within two minutes after a long car session, with the stall rows and the end's 15 s ring,
        lose no row; the steady rate to flash stays 56 B/s (test_one_segment_holds_ten_hours_at_the_limit)."""
        log, rows = self.car_session(30, reconnect=True)
        shorts = sum(b" video_short " in r for r in rows)
        self.assertGreater(shorts, 0, "the replay must price the short-gap rows")
        print(f"reconnect short rows {shorts}", flush=True)
        self.assertEqual(log.count(b" log_rate_limited "), 0, "rows were dropped")
        self.assertEqual(sum(b" resources sample=end " in r for r in rows), 3)
        self.assertEqual(sum(b" tcp_end why=disconnected " in r for r in rows), 3)
        # the 58 s session never had a minute sample: its end sample of the minute rows
        ends = [i for i, r in enumerate(rows) if b" resources sample=end " in r]
        second = [r.split()[1] for r in rows[ends[1]:ends[2]]]
        for kind in (b"wlan", b"tcp", b"irq", b"cpu", b"task"):
            self.assertIn(kind, second[:12], kind)

    def _reconnect_rows(self, samples, no_short=False, timing=None):
        # A fresh temporary root per replay: car_session makes its own aac directory.
        # FIXTURE_NO_SHORT makes the fixture publish no short= field, which is the
        # master daemon's behaviour: short_rows returns at once on an absent key.
        self.setUp()
        self.env["FIXTURE_SHORT_SAMPLES"] = str(samples)
        if no_short:
            self.env["FIXTURE_NO_SHORT"] = "1"
        else:
            self.env.pop("FIXTURE_NO_SHORT", None)
        for key in ("FIXTURE_SEVEN_SECONDS", "FIXTURE_EXTRA_BCA"):
            self.env.pop(key, None)
        if timing == "seven":
            self.env["FIXTURE_SEVEN_SECONDS"] = "1"
        elif timing == "extra_status":
            self.env["FIXTURE_EXTRA_BCA"] = "1"
        _, rows = self.car_session(30, reconnect=True)
        return rows

    def test_reconnect_never_displaces_a_master_row(self):
        """The measurement row must never cost the log a row master writes. Compare
        by (timestamp, kind) against a replay with no short= field. Fresh player
        identities on each reconnect are the realistic case; the old fixture
        reused sid=1 so all the short rows came from the first session. The two
        timing changes are the ones that broke the 30,000 B floor: the second
        reconnect one second early, and one more ordinary status row."""
        def master_kinds(rows):
            return collections.Counter((r.split()[0], r.split()[1]) for r in rows
                                       if r.split()[1] not in (b"video_short", b"log_rate_limited",
                                                              b"short_overflow"))
        cases = ((None, "8 s"), ("seven", "7 s"), ("extra_status", "one more status"))
        for timing, label in cases:
            for samples in (3, 4):  # 158 of 166 owner-recorded minutes had four eligible gaps
                with self.subTest(timing=label, samples=samples):
                    master = master_kinds(self._reconnect_rows(samples, no_short=True, timing=timing))
                    branch_rows = self._reconnect_rows(samples, timing=timing)
                    branch = master_kinds(branch_rows)
                    self.assertEqual(master - branch, collections.Counter(),
                                     f"a master row was lost ({label})")
                    shorts = [r for r in branch_rows if b" video_short " in r]
                    self.assertGreater(len(shorts), 0)
                    widest = max(map(len, shorts))
                    print(f"{samples}-sample reconnect {label}: master {sum(master.values())} rows kept, "
                          f"lost {sum((master - branch).values())}, {len(shorts)} short rows, "
                          f"widest {widest} B", flush=True)
                    if samples == 4:
                        self.assertGreater(widest, 60, "the padded wide row must be priced")

    def test_spent_window_allowance_keeps_every_reconnect_row(self):
        """Codex review of the stall rows (4): a refused window or stall wrote swin_refused through note(), so
        with the window's allowance used up the reconnects' refusals spent the ordinary credit an existing row
        (stall_path) needed. The worst reconnect replay (two ends and two starts within two minutes) with the
        windows open from each accept and their allowance spent before each: every other row as without the
        window, and no row of the window at all (the refusals count on the next granted window row)."""
        def kinds(rows):
            return collections.Counter((r.split()[0], r.split()[1]) for r in rows
                                       if r.split()[1] not in (b"swin", b"swin_end", b"stall_air", b"music_air"))
        _, base = self.car_session(30, reconnect=True)
        self.setUp()
        self.env.update(FIXTURE_SWIN="1", FIXTURE_SWIN_SPENT="1")
        _, rows = self.car_session(30, reconnect=True)
        self.assertGreater(sum(r.split()[1] in (b"stall", b"stall_path") for r in base), 0,
                           "the replay must have stall rows")
        self.assertEqual(kinds(rows), kinds(base))
        self.assertEqual([r for r in rows if r.split()[1] in (b"swin", b"swin_end")], [],
                         "a window row was granted from a spent allowance")

    def _busy_rows(self, no_short=False):
        self.setUp()
        (self.root / "sys/phy0").mkdir(parents=True)
        (self.root / "sys/phy0/index").write_text("0\n")
        self.env.update(FIXTURE_BUSY_STALLS="1", WAA_IEEE80211_SYS=str(self.root / "sys"))
        if no_short:
            self.env["FIXTURE_NO_SHORT"] = "1"
        self.capture_road_ap()
        _, rows = self.car_session(24)
        return rows

    def test_busy_replay_keeps_every_master_row_and_stall_core(self):
        """A short row spends only surplus after the path budget is topped up. With every
        minute busy, paths have priority: enabling video_short must not change a single
        master row (by timestamp and kind), least of all a stall path or its core."""
        def master_kinds(rows):
            return collections.Counter((r.split()[0], r.split()[1]) for r in rows
                                       if r.split()[1] not in (b"video_short", b"short_overflow",
                                                              b"log_rate_limited"))
        def stall_rows(rows):
            # split()[1] has no trailing space, so compare the whole receipts.
            return [r for r in rows if r.split()[1] in (b"stall", b"stall_path", b"stall_overflow")]
        master_rows = self._busy_rows(no_short=True)
        master = master_kinds(master_rows)
        branch_rows = self._busy_rows()
        branch = master_kinds(branch_rows)
        self.assertEqual(master - branch, collections.Counter(), "a master row was lost")
        self.assertGreater(sum(v for (_, k), v in master.items() if k == b"stall_path"), 0,
                           "the baseline must contain stall paths")
        self.assertEqual(stall_rows(master_rows), stall_rows(branch_rows),
                         "a stall path, core or receipt changed")
        self.assertNotIn(b" log_rate_limited ", b"".join(branch_rows), "a short refusal wrote a loss report")

    def test_refused_short_rows_are_counted_once_a_minute(self):
        """At a fixed clock there is no refill, so every short row is refused and
        retried. A refusal writes no log_rate_limited row; it is counted once per
        gap minute in the surplus mechanism's own receipt, never once per retry.
        A teardown whose budget cannot pay for the receipt writes nothing and
        keeps the count for the first teardown that can pay."""
        lines = ["bca seed=1"]  # establish spend()'s clock; short credit starts at zero
        for minute in (2, 3, 4):
            lines += [f"short_path {minute} video_short {minute} 01000000 2t pad={i}"
                      for i in range(20)]
            lines += ["!short_final"]  # unfunded: no bytes outside the surplus budget
            lines += ["+60000"]
        lines += ["+600000", "bca refill=1", "!short_final"]  # discarded refill pays
        rows = self.rows_at(lines)
        self.assertEqual([r for r in rows if r.startswith("log_rate_limited")], [],
                         "a refused measurement wrote a loss report")
        receipts = [r for r in rows if r.startswith("short_overflow ")]
        self.assertEqual(len(receipts), 1, "only the funded teardown writes a receipt")
        n = int(re.search(r" n=(\d+)", receipts[0])[1])
        self.assertEqual(n, 3, "three gap minutes kept across three unfunded teardowns")
        print(f"fixed-clock refusals: 60 retries, 3 unfunded teardowns, "
              f"one short_overflow n={n}", flush=True)


def per_minute_rows(rows, start, minute):
    return [r for r in rows if (int(r.split()[0]) - start + 59999) // 60000 == minute]


if __name__ == "__main__":
    unittest.main(verbosity=2)
