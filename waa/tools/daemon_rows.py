"""Read legacy and compact wireless AA measurements in journal order.

observations yields (physical line number, text without LF). An implied music
sample uses its resources minute's timestamp and line number. For byte counts,
receipt inventories or exact write times, use the physical lines instead.
"""

MEASURED = {"irq", "resources", "wlan", "tcp", "cpu", "task", "memory", "input"}
MUSIC = ("starts", "stops", "rx", "aac_bytes", "pcm_bytes", "act_ms", "act_max",
         "own_fail", "own_nz0", "pcm_vote")


def _insert_field(line, field, *following):
    """Restore the writer's field order for readers that also match the row as text."""
    pos = min((at for key in following if (at := line.find(" " + key + "=")) >= 0), default=len(line))
    return line[:pos] + " " + field + line[pos:]


def observations(lines):
    """Pass rotated segments oldest first, using one iterator per journal."""
    drops, music, compact = {}, {}, {}
    bca = None
    pending = None
    buffered = []
    for number, raw in enumerate(lines, 1):
        line = raw.rstrip("\n")
        parts = line.split()
        kind = parts[1] if len(parts) > 1 and parts[0].isdigit() else ""
        # The next sample or boundary closes the previous audio observation.
        if pending and kind in {"resources", "link", "startup", "finish", "exit"}:
            yield pending
            yield from buffered
            pending, buffered = None, []

        fields = dict(w.split("=", 1) for w in parts[2:] if "=" in w)
        transport = fields.get("transport", "wireless")
        session = fields.get("session", "wireless")
        phase = fields.get("sample")
        if kind == "startup":
            drops.clear()
            compact.clear()
            music.clear()
            bca = None
        elif kind == "resources":
            compact[transport] = "transport" not in fields or "hz" not in fields
            if phase in ("active", "end"):
                if phase == "active":
                    drops.pop(transport, None)
                music.pop(transport, None)
                if transport == "wireless" and phase == "active":
                    bca = None
        elif kind == "finish":
            music.pop("wireless", None)
            drops.pop("wireless", None)
            bca = None

        if kind in MEASURED and "transport" not in fields:
            line = line.replace(kind, kind + " transport=wireless", 1)
        if kind == "resources" and "hz" not in fields:
            line = _insert_field(line, "hz=100", "self_ms")
        elif kind == "cpu":
            if fields.get("cpu") == "-":
                line = line.replace(" cpu=-", "")
            elif ("cpu" not in fields and ("transport" not in fields or compact.get(transport)) and
                  {k for k in fields if k.startswith("cpu")} == {"cpu0", "cpu1"}):
                cores = [fields[k].split(",") for k in ("cpu0", "cpu1")]
                if all(len(c) == 8 and all(v.isdecimal() for v in c) for c in cores):
                    total = ",".join(str(int(a) + int(b)) for a, b in zip(*cores))
                    line = _insert_field(line, "cpu=" + total, "cpu0")
        elif kind == "link":
            if "bca" in fields:
                bca = fields["bca"]
            elif bca is not None:
                line = _insert_field(line, "bca=" + bca, "sta", "cpu_ms")
        elif kind == "wlan":
            previous = drops.setdefault(transport, {})
            for key in ("rx_drops", "tx_drops"):
                if key in fields:
                    previous[key] = fields[key]
                elif key in previous:
                    field = key + "=" + previous[key]
                    line = _insert_field(line, field, "tx_bytes") if key == "rx_drops" else line + " " + field
        elif kind in ("stream-aac", "stream-aac2", "stream-aac3"):
            # The full first two end rows have no sample tag even in old logs.
            end_key = {"stream-aac": "own_wait", "stream-aac2": "own_sched", "stream-aac3": "pi"}[kind]
            music_row = kind == "stream-aac3"
            if phase is None and end_key not in fields:
                phase = "minute"
                following = ("session",) if music_row else ()
                line = _insert_field(line, "sample=minute", *following)
            if "session" not in fields and phase == "minute":
                following = () if music_row else ("sample",)
                line = _insert_field(line, "session=wireless", *following)
            if music_row:
                if pending and pending_session == session and phase == "minute":
                    yield from buffered
                    pending, buffered = None, []
                if phase in ("early", "minute") and "rx" in fields:
                    music[session] = " ".join(k + "=" + fields[k] for k in MUSIC if k in fields)
                else:
                    music.pop(session, None)

        if pending and kind == "log_rate_limited":
            # A refused row could be the changed observation for this minute.
            yield from buffered
            pending, buffered = None, []
        if pending:
            buffered.append((number, line))
        else:
            yield number, line
        if kind == "resources" and phase == "minute" and compact[transport] and transport in music:
            pending_session = transport
            pending = number, f"{parts[0]} stream-aac3 {music[transport]} sample=minute session={transport}"

    if pending:
        yield pending
        yield from buffered


def minute_observations(lines):
    """For minute joins, omit windowed IRQ deltas and carry only unchanged gate fields.

    An implied gate sample uses the link row's time and line number. The next
    wireless resources row closes that sample, after any physical fwgate row.
    A physical cost_max_us always describes the whole 10-minute or end window.
    """
    gate = link = None
    for number, line in observations(lines):
        words = line.split()
        kind = words[1] if len(words) > 1 and words[0].isdigit() else ""
        if kind == "link":
            link = number, words[0]
        elif kind == "fwgate":
            fields = dict(w.split("=", 1) for w in words[2:] if "=" in w)
            gate = None
            if "cost_us" not in fields and "mode" in fields and "set" in fields:
                gate = " ".join(k + "=" + fields[k] for k in ("set", "err", "to", "breach", "mode") if k in fields)
            link = None
        elif kind in ("startup", "finish", "exit", "log_rate_limited"):
            gate = link = None
        elif kind == "resources" and "transport=wireless" in words:
            if gate and link and ("sample=minute" in words or "sample=end" in words):
                yield link[0], f"{link[1]} fwgate {gate}"
            link = None
            if "sample=active" in words or "sample=end" in words:
                gate = None
        elif kind == "irq" and any(w.startswith("elapsed_ms=") for w in words):
            continue
        yield number, line


B62 = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
# swin sample layout (README "Session-start window"): name, width, scale; the largest value of a width is "or more"
SWIN_FIELDS = (("data_ms", 1, 100), ("ack_ms", 1, 100), ("unacked", 1, 1), ("timeouts", 1, 1), ("retrans", 1, 1),
               ("rq_kib", 2, 1), ("rmem_kib", 2, 1), ("rx", 2, 1), ("dup", 1, 1), ("retry", 2, 1), ("failed", 1, 1))
SWIN_WIDTH = sum(w for _, w, _ in SWIN_FIELDS)


def swin_sample(text):
    """One 15-character sample as a dict (None: not read); '.' (a missed slot) gives None."""
    if text == ".":
        return None
    out, at = {}, 0
    for name, width, scale in SWIN_FIELDS:
        part = text[at:at + width]
        at += width
        if "-" in part:
            out[name] = None
            continue
        value = 0
        for c in part:
            value = value * 62 + B62.index(c)
        out[name] = value * scale
        out[name + "_sat"] = value == 62 ** width - 1
    return out


def _fields(words):
    return dict(w.split("=", 1) for w in words if "=" in w)


def windows(lines):
    """Session-start windows by (daemon start, number): the daemon numbers its windows from 1 at each start, so
    the key counts the startup rows before the window's rows (0: none in the lines given; pass rotated segments
    oldest first). Each: {"end": swin_end fields (with "time"), "slots": [sample or None] * 600,
    "stalls": [{"at", "ms", "end", "bins": [air_bin], "why"}], "over": n,
    "music": [like stalls, but at is the end, complete checks parts and coverage, refused counts prior losses]}."""
    out = {}
    boot = 0
    for raw in lines:
        words = raw.rstrip("\n").split()
        if len(words) < 2 or not words[0].isdigit():
            continue
        if words[1] == "startup":
            boot += 1
            continue
        kind, f = words[1], _fields(words[2:])
        if kind not in ("swin", "swin_end", "stall_air", "music_air") or "n" not in f:
            continue
        w = out.setdefault((boot, int(f["n"])), {"end": None, "slots": [None] * 600, "stalls": [], "over": 0,
                                                "music": []})
        if kind == "swin":
            slot, v = int(f["i"]), f["v"]
            while v and slot < 600:
                width = 1 if v[0] == "." else SWIN_WIDTH
                w["slots"][slot] = swin_sample(v[:width])
                v, slot = v[width:], slot + 1
        elif kind == "swin_end":
            w["end"] = dict(f, time=int(words[0]))
        elif "over" in f:
            w["over"] = int(f["over"])
        else:
            events = w["music" if kind == "music_air" else "stalls"]
            key = (int(f["at"]), int(f["ms"]), f["end"])
            stall = next((s for s in events if (s["at"], s["ms"], s["end"]) == key), None)
            if stall is None:
                stall = {"at": key[0], "ms": key[1], "end": f["end"], "bins": [], "why": f.get("why")}
                events.append(stall)
            if kind == "music_air":
                stall.setdefault("parts", []).append(f.get("k"))
                stall["refused"] = int(f.get("refused", 0))
            for entry in f.get("b", "").split(",") if "b" in f else ():
                stall["bins"].append(air_bin(entry))
    for w in out.values():
        for event in w["music"]:
            parts = event.pop("parts")
            event["complete"] = (parts == [f"{i+1}/{len(parts)}" for i in range(len(parts))]
                                 and _music_covered(event["bins"]))
    return out


def _music_covered(bins):
    """Only the requested interval matters, not unused ticks in the outer bins."""
    until = -4000
    for b in bins:
        if b["offset"] > until:
            return False
        until = max(until, b["offset"] + b["seen"])
        if until > 500:
            return True
    return False


def air_bin(entry):
    """One stall_air bin: offset (ms from the stall's at), state ('?' no read covered it, '-' no record, 'bin'),
    good (the 64 ticks with a clean car->phone exchange, tick 0 lowest), seen (ms of the bin read), result,
    details (the timed non-clean completions), ps (peer PS bit, status offset ms, oldest ms) or None.
    The oldest age is None when there was no pending frame. Each result
    and detail: grade << 24 | retries << 16 | status << 8 | its 10 ms tick in the bin (the low six bits)."""
    import re
    m = re.fullmatch(r"(-?\d+)(\?|-|:([0-9a-f]{16}))(?:~(\d+))?(?:r([0-9a-f]+))?(?:m([0-9a-f.]+))?"
                     r"(?:p(\d+)\.(\d+)\.(\d+|-))?", entry)
    if not m:
        raise ValueError(f"stall_air bin {entry!r}")
    state = "?" if m[2] == "?" else "-" if m[2] == "-" else "bin"
    ps = None
    if m[7]:
        oldest = None if m[9] in ("-", "4294967286") else int(m[9])
        ps = (int(m[7]), int(m[8]), oldest)
    return {"offset": int(m[1]), "state": state, "good": int(m[3], 16) if m[3] else 0,
            "seen": int(m[4]) if m[4] else (0 if state == "?" else 640), "result": int(m[5], 16) if m[5] else None,
            "details": [int(d, 16) for d in m[6].split(".")] if m[6] else [],
            "ps": ps}
