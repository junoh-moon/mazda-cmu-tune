# cmu-tune: exact text edits on the car (BusyBox awk), fail-closed.
# Usage: awk -v RECIPE=<recipe> -f textedit.awk <in> > <out>
# Recipe lines (tab separated):  OP <TAB> START <TAB> END <TAB> OLD <TAB> NEW
#   OP    line: a line equal to OLD is replaced by NEW;  sub: the text OLD inside a line is replaced;
#         file: the whole file must equal OLD (lines joined by \n) and becomes NEW (START/END "-")
#   START "-" = whole file; "=TEXT" = the region begins at the only line equal to TEXT;
#         otherwise at the only line containing START
#   END   "-" = to the end, "=TEXT" = before the next line equal to TEXT,
#         "^TEXT" = before the next line starting with TEXT
#   OLD must occur exactly once in the region; NEW may hold \n (more lines). Escapes: \n \t \\
# Lines starting with # and blank lines are ignored. Any mismatch: exit 1, "textedit: ..." on stderr.

function die(msg) { print "textedit: " msg > "/dev/stderr"; failed = 1; exit 1 }
function unesc(s,   out, c, i) {
    out = ""
    for (i = 1; i <= length(s); i++) {
        c = substr(s, i, 1)
        if (c == "\\" && i < length(s)) {
            i++; c = substr(s, i, 1)
            if (c == "n") c = "\n"; else if (c == "t") c = "\t"; else if (c != "\\") die("bad escape \\" c)
        }
        out = out c
    }
    return out
}
function count(hay, needle,   n, p) {   # non-overlapping occurrences
    n = 0
    while ((p = index(hay, needle)) > 0) { n++; hay = substr(hay, p + length(needle)) }
    return n
}
BEGIN {
    if (RECIPE == "") die("no recipe")
    FS = "\t"
    while ((getline ln < RECIPE) > 0) {
        if (ln ~ /^[ \t]*(#|$)/) continue
        nf = split(ln, f, "\t")
        if (nf != 5 || (f[1] != "line" && f[1] != "sub" && f[1] != "file")) die("bad recipe line: " ln)
        nops++; op[nops] = f[1]; rs[nops] = unesc(f[2]); re[nops] = f[3]
        old[nops] = unesc(f[4]); new[nops] = unesc(f[5])
        if (old[nops] == "" && op[nops] == "sub") die("empty sub text")
    }
    close(RECIPE)
    if (!nops) die("recipe has no edits")
}
{ L[NR] = $0 }
END {
    if (failed) exit 1
    n = NR
    for (k = 1; k <= nops; k++) {
        if (op[k] == "file") {
            whole = L[1]; for (i = 2; i <= n; i++) whole = whole "\n" L[i]   # BusyBox 1.19: no "x (y)"
            if (whole != old[k]) die("edit " k ": file is not the expected shape")
            n = 1; L[1] = new[k]; continue
        }
        a = 1; b = n + 1
        if (rs[k] != "-") {
            hits = 0
            exact = substr(rs[k], 1, 1) == "="; want = exact ? substr(rs[k], 2) : rs[k]
            for (i = 1; i <= n; i++) if ((exact && L[i] == want) || (!exact && index(L[i], want))) { hits++; a = i }
            if (hits != 1) die("region start found " hits " times: " rs[k])
            if (re[k] != "-") {
                kind = substr(re[k], 1, 1); t = substr(re[k], 2)
                if (kind != "=" && kind != "^") die("bad region end: " re[k])
                for (i = a + 1; i <= n; i++)
                    if ((kind == "=" && L[i] == t) || (kind == "^" && index(L[i], t) == 1)) { b = i; break }
            }
        }
        hits = 0
        for (i = a; i < b; i++) {
            if (op[k] == "line") { if (L[i] == old[k]) { hits++; at = i } }
            else { c = count(L[i], old[k]); if (c) { hits += c; at = i } }
        }
        if (hits != 1) die("edit " k " found " hits " times: " old[k])
        if (op[k] == "line") L[at] = new[k]
        else { p = index(L[at], old[k]); L[at] = substr(L[at], 1, p - 1) new[k] substr(L[at], p + length(old[k])) }
    }
    for (i = 1; i <= n; i++) print L[i]
}
