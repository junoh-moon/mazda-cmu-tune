"""Test helper: the derived receiver attribute files made by the REAL installer code.

Runs aa-dr/packaging/common.sh `waa_derive` in a marked fixture root, so a
gate that needs a derived file gets exactly what the installer would write on the car; a change of
the derivation changes every gate that uses it (AGENTS.md, rule 7). No copy of the logic here.
"""
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[2]
PACKAGING = REPO / "aa-dr/packaging"


def derive(live, mode, out):
    """out <- the derived file of `live` for mode aac. Raises if the installer refuses."""
    live, out = Path(live), Path(out)
    with tempfile.TemporaryDirectory(prefix="waa-derive-") as name:
        root = Path(name)
        (root / ".mx5dr-fixture").touch()
        work = root / "work"
        work.mkdir()
        shutil.copyfile(live, work / "live.xml")
        script = f'. "{PACKAGING}/common.sh"; HERE="{PACKAGING}"; waa_derive "$1" "$2" "$3"'
        r = subprocess.run(["sh", "-c", script, "derive", str(work / "live.xml"), mode, str(work / "out.xml")],
                           env={"PATH": "/usr/bin:/bin", "MX5DR_FIXTURE_ROOT": str(root)},
                           capture_output=True, text=True, timeout=60)
        if r.returncode or not (work / "out.xml").exists():
            raise RuntimeError(f"waa_derive {mode} refused {live}: rc={r.returncode} {r.stderr.strip()}")
        shutil.copyfile(work / "out.xml", out)
    out.chmod(0o600)
    return out


def oem_video_layout(factory):
    """Use the 0.10.0 resources' video shape with the factory fixture's other services.

    Evidence: compare video in resources/aap_system_attributes{,_UCP}.xml of oem-aa-mod
    0.10.0 with etc/aap_system_attributes{,_UCP}.xml of NA 74.00.324A.
    """
    fps = b"<fps>60</fps>"
    depth = b"<decoder_additional_depth>3</decoder_additional_depth>"
    assert factory.count(fps) == factory.count(depth) == 1
    return (factory.replace(b"\n            " + fps, b"", 1)
            .replace(b"\n                " + depth, b"", 1)
            .replace(b"\n            </resolution>",
                     b"\n                <real_density>141</real_density>"
                     b"\n                <par>10670</par>"
                     b"\n                " + fps + b"\n                " + depth
                     + b"\n            </resolution>", 1))


def with_aac_header(live, body):
    """Add the recorded source and body digests, even for a deliberately unsupported body."""
    header = "<!-- waa-derived mode=aac src-sha256=%s body-sha256=%s -->\n" % (
        hashlib.sha256(live).hexdigest(), hashlib.sha256(body).hexdigest())
    declaration, rest = body.split(b"\n", 1)
    return declaration + b"\n" + header.encode() + rest


def legacy_aac30(live):
    """v1.6.8's factory XML layout, from c174bf72."""
    depth = b"<decoder_additional_depth>3</decoder_additional_depth>"
    body = (live.replace(b"<type>PCM_48KHZ_2</type>", b"<type>AAC_LC_48KHZ_2</type>", 1)
            .replace(b"\n            <fps>60</fps>", b"", 1)
            .replace(b"\n                " + depth, b"", 1)
            .replace(b"<density>141</density>", b"<density>160</density>", 1)
            .replace(b"\n            </resolution>",
                     b"\n                <fps>30</fps>\n                " + depth + b"\n            </resolution>", 1))
    return with_aac_header(live, body)
