# VM-only (test harness, never on a CMU): reduce the sm.conf that the boot chain is about to hand to
# the ORIGINAL Service Manager to the partial service graph this VM can run, the same graph that
# mkconf.py wrote to /waa/sm.conf (-v ref=/waa/sm.conf). Runs in the guest with the stock BusyBox awk
# AFTER the product's guard has selected/staged the file, so every product edit inside a kept
# service block (LD_PRELOAD environ_var, bds -configFilePath, ...) passes through byte for byte.
# Per service block of the input:
#   - not in ref                  -> dropped (as mkconf.py drops it);
#   - a stub in ref (/waa/stub.sh) -> replaced by ref's stub block (hardware the VM lacks);
#   - otherwise                   -> kept verbatim, except reset_board="no" on the tag (mkconf --probe)
#                                    and <dependency>/<connection> lines to dropped services removed.
# Text outside service blocks (header, <services> defaults, tail) is kept verbatim.
# Comments (<!-- -->, also multi-line) are honoured: services inside comments are not services.
function scan(line,   out, p, q) {
    out = ""
    while (line != "") {
        if (incomment) {
            q = index(line, "-->")
            if (!q) { line = ""; break }
            line = substr(line, q + 3); incomment = 0; out = out " "
            continue
        }
        p = index(line, "<!--")
        if (!p) { out = out line; break }
        out = out substr(line, 1, p - 1); line = substr(line, p + 4); incomment = 1
    }
    return out
}
function attr(s, a,   r) {
    if (match(s, "[ \t]" a "=\"[^\"]*\"")) {
        r = substr(s, RSTART + length(a) + 3, RLENGTH - length(a) - 4)
        return r
    }
    return ""
}
function opens(m) { return m ~ /<service[ \t]/ }
function closes_on_tag(m) { return m ~ /<service[ \t][^>]*\/>/ }
BEGIN {
    if (ref == "") { print "vm_reduce: -v ref= missing" > "/dev/stderr"; bad = 1; exit 2 }
    incomment = 0; inblk = 0
    while ((getline l < ref) > 0) {
        m = scan(l)
        if (!inblk && opens(m)) {
            cur = attr(m, "name"); keep[cur] = 1; nkeep++
            if (m ~ /[ \t]path="\/waa\/stub\.sh"/) stub[cur] = 1
            refblk[cur] = l "\n"
            inblk = !closes_on_tag(m)
            continue
        }
        if (inblk) { refblk[cur] = refblk[cur] l "\n"; if (m ~ /<\/service>/) inblk = 0 }
    }
    close(ref)
    if (nkeep < 5 || inblk) { print "vm_reduce: unusable ref " ref > "/dev/stderr"; bad = 1; exit 2 }
    incomment = 0; inblk = 0
}
{
    m = scan($0)
    if (!inblk && opens(m)) {
        cur = attr(m, "name"); seen[cur] = 1
        inblk = !closes_on_tag(m)
        if (!(cur in keep)) { drop = 1; next }
        drop = 0
        if (cur in stub) { printf "%s", refblk[cur]; skipstub = 1; next }
        skipstub = 0
        if (m ~ /[ \t]external="([Tt]rue|[Yy]es)"/) { print; next }
        line = $0
        if (line ~ /[ \t]reset_board="[^"]*"/) sub(/[ \t]reset_board="[^"]*"/, " reset_board=\"no\"", line)
        else sub("[ \t]name=\"" cur "\"", " name=\"" cur "\" reset_board=\"no\"", line)
        print line
        next
    }
    if (inblk) {
        if (m ~ /<\/service>/) inblk = 0
        if (drop || skipstub) next
        if (m ~ /<(dependency|connection)[ \t]/) {
            t = attr(m, "value")
            if (!(t in keep)) { dropped++; next }
        }
        print
        next
    }
    print
}
END {
    if (bad) exit 2
    for (n in keep) if (!(n in seen)) { print "vm_reduce: kept service missing from input: " n > "/dev/stderr"; exit 3 }
}
