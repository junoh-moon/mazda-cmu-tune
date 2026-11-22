"""Test helper: the derived receiver attribute files made by the REAL installer code.

Runs aa-dr/packaging/common.sh `waa_derive` in a marked fixture root, so a
gate that needs a derived file gets exactly what the installer would write on the car; a change of
the derivation changes every gate that uses it (AGENTS.md, rule 7). No copy of the logic here.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[2]
PACKAGING = REPO / "aa-dr/packaging"


def derive(live, mode, out):
    """out <- the derived file of `live` for mode fps30|aac30. Raises if the installer refuses."""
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
