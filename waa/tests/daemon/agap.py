"""Reader of the daemon's agap rows (waa/daemon/README.md "Every audio arrival gap"; the preload's records,
waa/aacfix/gaps.c). Usage: agap.py <daemon.log>... prints one line per record and its gaps.

A record is the part-1 row
  agap r=<rseq> t=<from>/<to> ms=<playing ms> n=<n100>/<n200>/<n1000> l=<list threshold> ov=<overrun>
       lost=<records never seen> g=<gen0> [h=<five short-gap counts>/<total ms>] k=<parts>
       c=<crc32 of the list> d=<list part 1|->
and k-1 rows `agap r=<rseq>.<i> d=<part i>`. The list: per gap three values, each in 5-bit groups least significant
first, one character per group from A64, every group but the last + 32: onset (the first relative to `from`, zigzag;
then from the previous onset), (length - 100) * 2 + lower-bound flag, generation (zigzag, from the previous; first
from g0). The histogram summarizes closed lengths of 100-199 ms in five 20 ms classes.
Published v1.6.6 histograms could include short lower bounds. Earlier records
may list these gaps and have no histogram."""
import sys
import zlib

A64 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_"


def values(text):
    v, shift = 0, 0
    for ch in text:
        g = A64.index(ch)
        v |= (g & 31) << shift
        shift += 5
        if g < 32:
            yield v
            v, shift = 0, 0
    if shift:
        raise ValueError("list ends inside a value")


def unzig(v):
    return -((v + 1) >> 1) if v & 1 else v >> 1


def decode_list(text, start, g0):
    vals = list(values(text))
    if len(vals) % 3:
        raise ValueError("list is not whole gaps")
    out, onset, gen = [], start, g0
    for i in range(0, len(vals), 3):
        onset += unzig(vals[i]) if i == 0 else vals[i]
        gen += unzig(vals[i + 2])
        out.append((onset, onset + 100 + (vals[i + 1] >> 1), gen, vals[i + 1] & 1))
    return out


def fields(row):
    words = row.split()
    return {k: v for k, _, v in (w.partition("=") for w in words[2:])}


def lead_ms(c):
    """Upper bin in ms. The first measured bin is below 1 ms."""
    code = A64.index(c)
    if code == 0:
        return None
    return ">1220" if code == 63 else (code - 1) * 20


def records(lines):
    """Every record of the agap rows, in order: dicts with from, to, ms, n (3), l, ov, lost, g0, gaps (list or None
    when a part is missing or the checksum fails), h (six values or None for old rows), complete."""
    heads, current = [], {}
    boot = None
    for line in lines:
        w = line.split()
        if len(w) >= 3 and w[1] == "startup":
            boot = fields(line).get("boot")
            current.clear()
        if len(w) < 3 or w[1] != "agap":
            continue
        f = fields(line)
        if "." in f["r"]:
            r, i = f["r"].split(".")
            if r in current:
                current[r][int(i)] = f
            continue
        a, b = f["t"].split("/")
        current[f["r"]] = {}
        heads.append(dict(parts=current[f["r"]], boot=boot, r=f["r"], start=int(a), end=int(b), ms=int(f["ms"]), n=tuple(int(x) for x in f["n"].split("/")),
                          l=int(f["l"]), ov=int(f["ov"]), lost=int(f["lost"]), g0=int(f["g"]), k=int(f["k"]),
                          h=tuple(map(int, f["h"].split("/"))) if "h" in f else None,
                          crc=int(f["c"], 16), d=f["d"], p=f.get("p", ""), q=f.get("q"), z=f.get("z"), tail=f.get("tail"), ad=f.get("ad")))
    out = {}
    for h in heads:
        key = (h["boot"], h["start"], h["end"])
        if key in out and out[key]["complete"]:  # a restarted daemon prints the file's records again
            continue
        got = h.pop("parts")
        text = "" if h["d"] == "-" else h["d"]
        complete = all(i in got for i in range(2, h["k"] + 1))
        if complete:
            text += "".join(got[i]["d"] for i in range(2, h["k"] + 1))
            complete = zlib.crc32(text.encode()) == h["crc"]
        h["gaps"] = decode_list(text, h["start"], h["g0"]) if complete else None
        pairs = h["p"] + "".join(got[i].get("p", "") for i in sorted(got))
        h["leads"] = None
        if complete and h["q"] and len(pairs) == 2 * len(h["gaps"]) and all(c in A64 for c in pairs):
            ms = [lead_ms(c) for c in pairs]
            h["leads"] = list(zip(ms[::2], ms[1::2]))
        h["complete"] = complete
        if complete or key not in out:
            out[key] = h
    return list(out.values())


if __name__ == "__main__":
    for path in sys.argv[1:]:
        with open(path, errors="replace") as fh:
            for rec in records(fh):
                print(f"{rec['start']}..{rec['end']} ms={rec['ms']} n={rec['n']} l={rec['l']} ov={rec['ov']} "
                      f"lost={rec['lost']} " + ("h=" + "/".join(map(str, rec["h"])) + " " if rec["h"] else "") +
                      f"{'gaps=' + str(len(rec['gaps'])) if rec['complete'] else 'INCOMPLETE'}")
                if rec["q"]:
                    q, drops, prefill = rec["q"].split("/")
                    print(f"  end_lead_ms={lead_ms(q)} cap_drops={drops} prefills={prefill} "
                          f"zero_runs={rec['z']} stop_tail_ms={rec['tail']} stock_delay_offset_ms/frames={rec['ad']}")
                for i, g in enumerate(rec["gaps"] or ()):
                    print(f"  {g[0]} {g[1] - g[0]} ms gen={g[2]}{' lower-bound' if g[3] else ''}" +
                          (f" lead_ms={rec['leads'][i]}" if rec["leads"] is not None else ""))
