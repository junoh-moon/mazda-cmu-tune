"""Gate profiles (adv1 A9). `stock`: the reference firmware as the gates always ran it. `car`: the owner's
car as configured (fable-b F3): aap_service preloaded with oem-aa-mod's libpatch-aap_service.so, the car's
libpatch.conf (use_protocol_v1_6 = true: the receiver announces GAL 1.6), oem-aa-mod's AA attribute XMLs,
and a phone that behaves like Gearhead 17.9: on a wireless connection with a bonded car and a head unit
at protocol minor >= 6 it skips the in-session Bluetooth pairing request
(aa-dr/tools/aa-jadx/.../rph.java, "Bypassing the initial pairing request on purpose").
The private inputs come from $WAA_CAR_PROFILE (default <main>/private/car-profile, see run.sh):
libpatch.conf, libpatch-aap_service.so, aap_system_attributes_UCP.xml.
sm.conf differences do not reach these chains (blm_host starts jciAAPA directly); its preload lines are
reproduced here (libpatch-blmjciaapa.so in the product chain, libpatch-aap_service.so in aap_service)."""
import os
import shutil
import struct
from pathlib import Path

import peer

CAR_FILES = ("libpatch.conf", "libpatch-aap_service.so", "aap_system_attributes_UCP.xml")
AAP_SERVICE_PATCH = "/data_persist/oem-aa-mod/libpatch-aap_service.so"


def name():
    return os.environ.get("WAA_PROFILE", "stock")


def car():
    return name() == "car"


def car_dir():
    return Path(os.environ.get("WAA_CAR_PROFILE", ""))


def missing():
    """The car profile's private inputs that are absent (empty list: complete)."""
    d = car_dir()
    return [f for f in CAR_FILES if not (d / f).is_file()] if str(d) else list(CAR_FILES)


def attributes_xml(stock_root):
    return car_dir() / "aap_system_attributes_UCP.xml" if car() else Path(stock_root) / "etc/aap_system_attributes_UCP.xml"


def install(data_persist):
    """Into the rig's /data_persist/oem-aa-mod (next to libpatch-blmjciaapa.so, where libpatch reads its conf)."""
    if not car():
        return
    d = Path(data_persist) / "oem-aa-mod"
    d.mkdir(exist_ok=True)
    for f in ("libpatch.conf", "libpatch-aap_service.so"):
        shutil.copy(car_dir() / f, d / f)


def service_preloads(base, extra=""):
    """`extra` is prepended, as on the car: libwaa-aacfix.so comes first in aap_service's LD_PRELOAD."""
    return (extra + ":" if extra else "") + base + (":" + AAP_SERVICE_PATCH if car() else "")


# ---- the phone model ------------------------------------------------------------------------
HU = {"minor": None}  # the head unit's protocol minor of the current connection


def _version_request(sock):
    header = struct.unpack(">BBH", peer.read_exact(sock, 4))
    if header != (0, 3, 6):
        raise ValueError(f"unexpected VersionRequest header {header}")
    request = struct.unpack(">HHH", peer.read_exact(sock, 6))
    if request[:2] != (1, 1) or request[2] not in (5, 6):
        raise ValueError(f"unexpected VersionRequest payload {request}")
    HU["minor"] = request[2]
    print(f"VersionRequest 1.{request[2]}", flush=True)


def _client_hello(sock):
    """The phone answers with the head unit's version (as Gearhead does), then expects the TLS hello."""
    minor = HU["minor"] or 5
    sock.sendall(struct.pack(">BBHHHHH", 0, 3, 8, 2, 1, minor, 0))
    channel, flags, size = struct.unpack(">BBH", peer.read_exact(sock, 4))
    body = peer.read_exact(sock, size)
    if (channel, flags) != (0, 3) or body[:2] != b"\0\x03":
        raise ValueError(f"unexpected TLS frame {channel} {flags} {body[:4].hex()}")
    record = body[2:]
    if (len(record) < 11 or record[0] != 22 or record[1] != 3
            or int.from_bytes(record[3:5], "big") + 5 != len(record)
            or record[5] != 1 or int.from_bytes(record[6:9], "big") + 9 != len(record)):
        raise ValueError("expected one complete TLS ClientHello")
    print(f"ClientHello record={len(record)} legacy_version={record[9:11].hex()}", flush=True)
    return record


def phone_skips_pairing():
    """Gearhead 17.9 (rph.java): wireless connection, head unit major > 0 and minor >= 6, bonded car.
    The fixture phone is always bonded to the car (BCA's pairing exists before the dial)."""
    return (HU["minor"] or 5) >= 6


# The phone model applies in both profiles: in the stock profile the receiver announces 1.5 and the
# phone sends the request as before. Modules that import these names later get the model.
peer.version_request = _version_request
peer.client_hello = _client_hello
