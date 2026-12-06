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
