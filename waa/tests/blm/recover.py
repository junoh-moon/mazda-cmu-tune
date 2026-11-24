"""L4 chains `recover` (shim only) and `recover-product` (shim : aa-dr : oem-aa-mod's libpatch with the car's
libpatch.conf, block_headunit_media_play = true): recovery after an unexpected end (CONTROL.md v3.7) on the real
BLM, libaap_interface and aap_service.

The phone stand-in holds the receiver's PingRequests: the stock ping watchdog ends the session (0x300/0x10f, as
twice on the first drive); the same phone redials. Evidence: the BLM's own log (its projection request toward the
HMI: "AAPA_VideoProjectionRequestFromMD signal send"), the AAP IPC boundary (`IPC key code=126 down=<0|1>`: a
key event the BLM process sent to aap_service, printed by peer_stubs' msgsnd tap) and the receiver's own row for it.

What the rig cannot produce and stands in for (peer_stubs.c, applied on the BLM worker), named in each PASS line:
  V (IsAAVideoInFocus): the phone's video focus request and the HMI's VideoProjectionEventToMD(3) are real; the
    receiver's AAP_PROJECTION_ON (its video player's first picture; no video is rendered here) is the BLM's own
    ReceiveProjectionStatus(0x401) called by the stand-in (`blm-projection-on`).
  A (IsAAMediaInFocus and IsAAMediaInPlaying): the audio manager service's grant and the phone's media stream are
    absent; the stand-in writes the two AudioManager fields the stock writes on them (`blm-media`). The stock's own
    end path (AbandonFocus -> NotifyAudioFocusStatus(false)) clears them again, as on the car."""
import os
import re
import shutil
import time

from chain import PHONE_MAC, free_port, shim_log
from peer import connect, version_request, client_hello, authenticate, discovery
from phone import Phone, pb

PROJECTION = r"AAPA_VideoProjectionRequestFromMD signal send"
PLAY = r"^IPC key code=126 down=(\d)$"
SETTLE_S = 12  # after the redial's activation: the shim's resume (next ping) and the stock's PLAY timers


def blm_state(r):
    mark = len(r.text("blm"))
    r.peer("blm-state")
    m = r.wait("blm", r"^PEER blm-state (.*)$", 5, mark)
    return {k: int(v) for k, v in (kv.split("=") for kv in m.group(1).split())}


def wait_blm(r, cond, what, timeout=8):
    deadline = time.monotonic() + timeout
    while True:
        st = blm_state(r)
        if cond(st):
            return st
        if time.monotonic() > deadline:
            raise r.Fail(f"recover: the BLM never reached {what}: {st}")
        time.sleep(0.3)


def session(r, port, key=PHONE_MAC):
    """arm, connect, authenticate, video sink, BT pairing request -> BTPairingResult(true) -> activation"""
    r.wait_state(lambda s: s["ready"] == "1", "ready=1", 30)
    st = r.ctl(f"arm {key} 127.0.0.1 {port} Fixture phone")
    if st["last_cmd"] != "arm-ok":
        raise r.Fail(f"recover: arm refused {st}")
    mark = len(r.text("blm"))
    peer = connect(port, 5)
    version_request(peer)
    tls, incoming, outgoing, _ = authenticate(peer, client_hello(peer), r.rig.tmp)
    discovery(peer, tls, incoming, outgoing)
    r.wait_state(lambda s: s["state"] == "active", "active")
    phone = Phone(peer, tls, incoming, outgoing)
    phone.open_channel(1)
    phone.video_setup(1)
    r.wait("blm", r"ReceiveVideoSinkSetup: Receive VideoSinkSetup callback", 15, mark)
    phone.open_channel(9)
    if phone.bt_pairing_request(9, key if ":" in key else PHONE_MAC):
        r.wait("blm", r"RequestBTPairing: Requesting BTPairing", 15, mark)
    rep = r.dbus(r.hmi_bus, "BTPairingResult", "boolean:true")  # BCA stand-in (as in L3 d)
    if rep.returncode:
        raise r.Fail(f"recover: BTPairingResult failed {rep.stderr}")
    r.wait("blm", r"ActivateAapSession: Notify BT Connection Complete", 15, mark)
    r.wait_state(lambda s: s.get("activated") == "1", "activated=1", 5)
    return peer, phone


def focus(r, phone, v, media_focus, playing):
    if v:
        phone.send(1, 0x8007, pb((2, 1), (3, 0)))  # VideoFocusRequest FOCUSED (the phone asks for the screen)
        wait_blm(r, lambda s: s["video"] == 2, "video state 2 (phase 1, the phone's request)")
        rep = r.dbus(r.hmi_bus, "VideoProjectionEventToMD", "uint32:3")  # the HMI grants the projection
        if rep.returncode:
            raise r.Fail(f"recover: VideoProjectionEventToMD failed {rep.stderr}")
        wait_blm(r, lambda s: s["video"] == 3, "video state 3 (phase 2)")
        r.peer("blm-projection-on")
        wait_blm(r, lambda s: s["video"] == 4, "video state 4 (AA in focus)")
    if media_focus or playing:
        r.peer(f"blm-media {media_focus} {playing}")
        wait_blm(r, lambda s: s["media_focus"] == media_focus and s["playing"] == playing, "the media stand-in")


def drop(r, phone, peer):
    """the phone stops answering pings: the stock watchdog ends the session (0x300/0x10f)"""
    phone.hold = 10 ** 6
    st = r.wait_state(lambda s: s["state"] == "idle", "idle after the held pings", 30)
    if st["last_end"] != "disconnected" or st["last_detail"] != "0x10f":
        raise r.Fail(f"recover: expected the ping watchdog's end 0x300/0x10f, got {st}")
    peer.close()
    r.wait_state(lambda s: s["ready"] == "1", "ready=1 after the drop", 30)


def redial(r, port, key=PHONE_MAC):
    mark, smark = len(r.text("blm")), len(r.text("service"))
    peer, phone = session(r, port, key)
    time.sleep(SETTLE_S)
    text = r.text("blm")[mark:]
    plays = re.findall(PLAY, text, re.M)
    # the receiver's own row per key event it got (it then reports an error: the stand-in phone has no input channel)
    got = len(re.findall(r"Sending normal key event 126$", r.text("service")[smark:], re.M))
    if got != len(plays):
        raise r.Fail(f"recover: {len(plays)} PLAY edges left the BLM process, the receiver logged {got}")
    return peer, phone, mark, len(re.findall(PROJECTION, text)), plays


def rows(r, since):
    return [l for l in shim_log(r)[since:].splitlines() if " recover" in l]


def recover(r, ok, product=False):
    Fail = r.Fail
    port = free_port()
    what = "shim : aa-dr : libpatch (block_headunit_media_play = true)" if product else "shim only"
    stand = "V: phone focus request + HMI VideoProjectionEventToMD(3) + stand-in PROJECTION_ON; A: stand-in fields"

    # (1) V=1, A=1 -> exactly one projection request and one PLAY pair at the receiver
    lg = len(shim_log(r))
    peer, phone = session(r, port)
    focus(r, phone, 1, 1, 1)
    drop(r, phone, peer)
    peer, phone, mark, proj, plays = redial(r, port)
    rx = rows(r, lg)
    # The stock resends the PLAY ("Retry AudioResume", its AudioResumePlay timer) while the media focus it waits
    # for does not come; it never comes in this rig (no audio manager). Without a filter the retry reaches the
    # receiver as in any stock resume; oem-aa-mod's filter swallows it: one pair only.
    retries = len(re.findall(r"Retry AudioResume", r.text("blm")[mark:]))
    want = ["1", "0"] * (1 if product else 1 + retries)
    if proj != 1 or plays != want:
        raise Fail(f"recover 1 ({what}): projection requests {proj}, PLAY edges at the receiver {plays} (want 1 and "
                   f"{want}; stock retries {retries})\nrows {rx}\n{r.text('blm')[mark:][-4000:]}")
    if "recover on" not in shim_log(r) or \
            not any("recover-play closed=pair passed=pair down_rc=0 up_rc=0" in l for l in rx):
        raise Fail(f"recover 1: the first PLAY pair did not pass the shim's window: rows {rx}")
    if not any("recover-latch end=ping v=1 a=1" in l for l in rx) or \
            not any("recover-resume called v=1 a=1" in l and "phone=same" in l for l in rx):
        raise Fail(f"recover 1: rows {rx}")
    ok("L4", f"recover 1 ({what}): picture + playing media, ping watchdog end 0x300/0x10f -> same phone redials -> "
       f"exactly one projection request toward the HMI; the stock's MEDIA_PLAY pair (down, up) through the shim's "
       f"window to the receiver (IPC); the stock's {retries} retry pair(s) "
       + ("swallowed by the mod" if product else "reach the receiver (no filter: stock behaviour)")
       + f"; rows {[l.split(' ', 1)[1] for l in rx]}; [{stand}]")
    # another car-generated PLAY (the HMI's play key -> InputKey(14)) after the window
    m = len(r.text("blm"))
    r.dbus(r.hmi_bus, "InputKey", "uint32:14", "boolean:true", "int32:0")
    time.sleep(3)
    later = re.findall(PLAY, r.text("blm")[m:], re.M)
    inputs = len(re.findall(r"InputKey keycode\[14\]|keycode\[14\]", r.text("blm")[m:]))
    if product and later:
        raise Fail(f"recover 1b: the mod let a later car PLAY through: {later}\n{r.text('blm')[m:][-3000:]}")
    if not product and later != ["1", "0"]:
        raise Fail(f"recover 1b: without the mod a car PLAY must reach the receiver: {later}\n{r.text('blm')[m:][-3000:]}")
    ok("L4", f"recover 1b ({what}): a later car PLAY (HMI InputKey 14, BLM log lines {inputs}) "
       + ("is swallowed by oem-aa-mod's filter (nothing at the receiver)" if product else "reaches the receiver as without the shim"))
    peer.close()
    r.ctl("end")

    # (2) paused media / no media focus: the projection only; (2c) neither: nothing
    for v, mf, pl, want_proj, label in ((1, 1, 0, 1, "media paused"), (1, 0, 0, 1, "no media focus"),
                                        (0, 0, 0, 0, "neither picture nor media")):
        lg = len(shim_log(r))
        peer, phone = session(r, port)
        focus(r, phone, v, mf, pl)
        drop(r, phone, peer)
        peer, phone, mark, proj, plays = redial(r, port)
        if proj != want_proj or plays:
            raise Fail(f"recover 2 {label}: projection requests {proj} (want {want_proj}), PLAY {plays}\n"
                       f"rows {rows(r, lg)}\n{r.text('blm')[mark:][-3000:]}")
        ok("L4", f"recover 2 ({what}, {label}): {want_proj} projection request, no PLAY; rows "
           f"{[l.split(' ', 1)[1] for l in rows(r, lg)]}")
        peer.close()
        r.ctl("end")
    if product:
        return

    # (3) a normal end: the phone closes the link (0x118) -> redial: nothing
    lg = len(shim_log(r))
    peer, phone = session(r, port)
    focus(r, phone, 1, 1, 1)
    peer.close()
    st = r.wait_state(lambda s: s["state"] == "idle", "idle after the phone's close", 30)
    if st["last_detail"] == "0x10f":
        raise Fail(f"recover 3: the phone's close ended as a ping timeout: {st}")
    peer, phone, mark, proj, plays = redial(r, port)
    if proj or plays or any("recover-latch" in l for l in rows(r, lg)):
        raise Fail(f"recover 3: {proj} {plays} {rows(r, lg)}")
    ok("L4", f"recover 3: the phone's own close (0x300/{st['last_detail']}) -> redial: nothing resumed, no latch")
    peer.close()
    r.ctl("end")

    # (4) another phone; a hands-free call; more than 45 s: nothing
    cases = (("another phone", "02:00:00:00:00:0b", None, 0),
             ("a hands-free call during the redial", PHONE_MAC, "call", 0),
             ("a redial after 46 s", PHONE_MAC, None, 46))
    for label, key, call, wait in cases:
        lg = len(shim_log(r))
        peer, phone = session(r, port)
        focus(r, phone, 1, 1, 1)
        drop(r, phone, peer)
        if call:
            rep = r.dbus(r.hmi_bus, "NotifyBTHFCallStatus", "boolean:true", "string:02:00:00:00:00:0a")
            if rep.returncode:
                raise Fail(f"recover 4: NotifyBTHFCallStatus failed {rep.stderr}")
        time.sleep(wait)
        peer, phone, mark, proj, plays = redial(r, port, key)
        rx = rows(r, lg)
        if proj or plays or not any("recover-resume cancelled" in l for l in rx):
            raise Fail(f"recover 4 {label}: projection {proj} PLAY {plays} rows {rx}\n{r.text('blm')[mark:][-3000:]}")
        ok("L4", f"recover 4 ({label}): nothing resumed; row {[l.split(' ', 1)[1] for l in rx if 'cancelled' in l]}")
        if call:
            r.dbus(r.hmi_bus, "NotifyBTHFCallStatus", "boolean:false", "string:02:00:00:00:00:0a")
        peer.close()
        r.ctl("end")

    # (4w) a wired attach after the drop
    lg = len(shim_log(r))
    peer, phone = session(r, port)
    focus(r, phone, 1, 1, 1)
    drop(r, phone, peer)
    m = len(r.text("blm"))
    r.peer("usb-aa-attach")
    r.wait("blm", r"StartSession: aap_start_session returns", 20, m)
    r.peer("usb-aa-detach")
    r.wait_state(lambda s: s["ready"] == "1", "ready=1 after the wired session", 40)
    peer, phone, mark, proj, plays = redial(r, port)
    rx = rows(r, lg)
    if proj or plays or not any("recover-resume cancelled why=wired" in l for l in rx):
        raise Fail(f"recover 4w: projection {proj} PLAY {plays} rows {rx}")
    ok("L4", "recover 4 (a USB AA phone's wired start after the drop): nothing resumed; cancelled why=wired")
    peer.close()
    r.ctl("end")


def install_block_conf(r):
    """The car's oem-aa-mod configuration (private input, WAA_LIBPATCH_CONF) beside the preloaded libpatch."""
    conf = os.environ.get("WAA_LIBPATCH_CONF", "")
    shutil.copy(conf, r.rig.dp / "oem-aa-mod/libpatch.conf")
    text = open(conf).read()
    if not re.search(r"^block_headunit_media_play\s*=\s*true", text, re.M):
        raise r.Fail(f"recover-product: {conf} does not set block_headunit_media_play = true")
