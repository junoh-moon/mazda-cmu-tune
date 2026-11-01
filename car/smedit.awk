# cmu-tune: apply a service recipe to a JCI Service Manager config, on the car (BusyBox awk).
# Same edits as tools/sm_optimize.py (the host oracle; tests require byte-identical output):
#   * autorun="no" in the start tag of each disabled service (inserted after name="..." if absent)
#   * a <dependency type="service" value="X"/> on a disabled X is redirected (recipe "redirect X T",
#     when the owner is not T, does not already depend on T and T is not disabled) or removed:
#     the whole line when it is alone on it, else only the element (a trailing comment is kept)
# Text inside <!-- --> is never edited. Anything outside the supported shape fails closed:
# exit 1 with "smedit: <reason>" on stderr and no trustworthy output.
#
# Usage: awk -v RECIPE=<recipe> -f smedit.awk <in> <in> > <out>     (the input twice: two passes)
#        awk -v MODE=check -v RECIPE=<recipe> -f smedit.awk <out>   (verify a result)
#        awk -v MODE=names -f smedit.awk <file>                     (service names, one per line)
# Recipe lines: "disable NAME" | "redirect FROM TO" | "#..." | blank.

function die(msg) { print "smedit: " msg > "/dev/stderr"; failed = 1; exit 1 }
function spaces(n,   s) { s = ""; while (n-- > 0) s = s " "; return s }
# copy of s with comment text blanked; incom carries an open <!-- across lines
function mask(s,   out, p) {
    out = ""
    while (s != "") {
        if (incom) {
            p = index(s, "-->")
            if (!p) { out = out spaces(length(s)); s = "" }
            else { out = out spaces(p + 2); s = substr(s, p + 3); incom = 0 }
        } else {
            p = index(s, "<!--")
            if (!p) { out = out s; s = "" }
            else { out = out substr(s, 1, p - 1) spaces(4); s = substr(s, p + 4); incom = 1 }
        }
    }
    return out
}
function attr(tag, key,   r) {   # value of key="..." in tag ("" + attr_found=0 when absent)
    attr_found = 0
    if (match(tag, "[ \t\r\n]" key "=\"[^\"]*\"")) {
        attr_found = 1; attr_at = RSTART + 1; attr_len = RLENGTH - 1
        r = substr(tag, RSTART + length(key) + 3, RLENGTH - length(key) - 4)
        return r
    }
    return ""
}
BEGIN {
    MODE = MODE == "" ? "edit" : MODE
    if (MODE != "names") {
        if (RECIPE == "") die("no recipe")
        while ((getline ln < RECIPE) > 0) {
            if (ln ~ /^[ \t]*(#|$)/) continue
            n = split(ln, f, /[ \t]+/)
            if (f[1] == "disable" && n == 2) { dis[f[2]] = 1; ndis++ }
            else if (f[1] == "redirect" && n == 3) red[f[2]] = f[3]
            else die("bad recipe line: " ln)
        }
        close(RECIPE)
        if (!ndis) die("recipe disables nothing")
    }
    pass = MODE == "edit" ? 0 : 2
}
FNR == 1 { pass++; incom = 0; owner = ""; lines_in = 0 }
{
    line = $0; com_in = incom; m = mask(line); com_out = incom
    # every element we read must sit on one line: a dependency split over lines fails closed
    if (MODE != "names") {
        t = m; nd = gsub(/<dependency[^A-Za-z0-9_]|<dependency$/, "&", t)
        t = m; nf_ = gsub(/<dependency[ \t]+type="service"[ \t]+value="[^"]*"[ \t]*\/>/, "&", t)
        t = m; ng = gsub(/<dependency[ \t]+type="[^"]*"[ \t]+value="[^"]*"[ \t]*\/>/, "&", t)
        if (nd != ng) die("dependency element not on one line, line " FNR)
        if (ng > 1) die("more than one dependency on line " FNR)
    }
    # container defaults (sm_graph.py: a service without autorun inherits <services autorun=...>)
    if ((m ~ /<services[^A-Za-z0-9_]/ || m ~ /<services$/) && !match(m, /<services[^A-Za-z0-9_][^>]*>/))
        die("services tag not on one line " FNR)
    if (match(m, /<services[^A-Za-z0-9_][^>]*>/) && !have_default) {
        if (index(substr(line, RSTART, RLENGTH), "'") || substr(line, RSTART, RLENGTH) ~ /[ \t]=|=[ \t]/)
            die("unsupported attribute syntax on line " FNR)
        have_default = 1; default_auto = attr(substr(line, RSTART, RLENGTH), "autorun")
    }
    # start tag (one per line, on one line)
    tagpos = 0
    if (m ~ /<service[^A-Za-z0-9_]/ || m ~ /<service$/) {
        if (gsub(/<service[^A-Za-z0-9_]/, "&", m) > 1) die("two service tags on line " FNR)
        if (!match(m, /<service[^A-Za-z0-9_][^>]*>/)) die("service tag not closed on line " FNR)
        tagpos = RSTART; taglen = RLENGTH; tag = substr(line, RSTART, RLENGTH)
        # attributes only as name="value": other legal XML forms are refused, not half-understood
        if (index(tag, "'") || tag ~ /[ \t]=|=[ \t]/) die("unsupported attribute syntax on line " FNR)
        t_ = tag; if (gsub(/[ \t]autorun=/, "&", t_) > 1) die("autorun given twice on line " FNR)
        name = attr(tag, "name")
        if (!attr_found) die("service without a name on line " FNR)
        if (substr(tag, taglen - 1, 1) != "/") owner = name   # a self-closing tag owns nothing
        if (m ~ /<\/service>/) die("service start and end tags on one line " FNR)
    }
    if (MODE == "names") { if (tagpos) print name; next }
    if (tagpos) { svc[name] = 1; a_ = attr(tag, "autorun"); auto_of[name] = attr_found ? a_ : (have_default ? default_auto : "?") }
    if (pass == 1) {
        if (tagpos && (name in dis)) { if (++found[name] > 1) die("duplicate service definition: " name) }
        rest = m
        while (match(rest, /<dependency[ \t]+type="service"[ \t]+value="[^"]*"[ \t]*\/>/)) {
            d = substr(rest, RSTART, RLENGTH); sub(/^.*value="/, "", d); sub(/".*$/, "", d)
            if (owner != "") deps[owner SUBSEP d] = 1
            rest = substr(rest, RSTART + RLENGTH)
        }
        if (m ~ /<\/service>/) owner = ""
        next
    }
    if (pass == 2 && MODE == "edit" && FNR == 1) {
        for (x in dis) if (!(x in found)) die("service not found in config: " x)
        for (x in red) if (x in dis) {
            if (!(red[x] in svc)) die("redirect target not defined: " red[x])
            if (auto_of[red[x]] == "no") die("redirect target does not start: " red[x])
            if (auto_of[red[x]] == "?" || auto_of[red[x]] == "") die("cannot tell whether redirect target starts: " red[x])
        }
    }
    if (MODE == "check") {
        if (tagpos && (name in dis)) {
            seen[name]++
            if (attr(tag, "autorun") != "no") die("check: " name " is not autorun=no")
        }
        rest = m
        while (match(rest, /<dependency[ \t]+type="service"[ \t]+value="[^"]*"[ \t]*\/>/)) {
            d = substr(rest, RSTART, RLENGTH); sub(/^.*value="/, "", d); sub(/".*$/, "", d)
            if (d in dis) die("check: dependency on disabled " d " left on line " FNR)
            used[d] = FNR
            rest = substr(rest, RSTART + RLENGTH)
        }
        if (index(line, "/data_persist/mx5-aa-dr/")) die("check: foreign preload token on line " FNR)
        if (m ~ /<\/service>/) owner = ""
        next
    }
    # pass 2: edit
    if (tagpos && (name in dis)) {
        a = attr(tag, "autorun")
        if (attr_found) {
            if (a != "no") {
                p = tagpos + attr_at - 1 + length("autorun=\"")
                line = substr(line, 1, p - 1) "no" substr(line, p + length(a)); edits++
            }
        } else {
            attr(tag, "name"); p = tagpos + attr_at - 1 + attr_len
            line = substr(line, 1, p - 1) " autorun=\"no\"" substr(line, p); edits++
        }
        if (m ~ /<dependency[ \t]/) die("dependency on the start tag line " FNR)
    }
    if (match(m, /<dependency[ \t]+type="service"[ \t]+value="[^"]*"[ \t]*\/>/)) {
        ds = RSTART; dl = RLENGTH
        d = substr(m, ds, dl); sub(/^.*value="/, "", d); sub(/".*$/, "", d)
        if (d in dis) {
            if (substr(m, ds + dl) ~ /<dependency[ \t]/) die("two dependencies on line " FNR)
            if (m != line && (com_in || com_out)) die("comment boundary on an edited line " FNR)
            t = (d in red) ? red[d] : ""
            if (t != "" && owner != "" && t != owner && !((owner SUBSEP t) in deps) && !(t in dis)) {
                vp = ds + index(substr(m, ds, dl), "value=\"") + 6
                line = substr(line, 1, vp - 1) t substr(line, vp + length(d))
                deps[owner SUBSEP t] = 1; edits++
            } else if (substr(m, 1, ds - 1) ~ /^[ \t]*$/ && substr(m, ds + dl) ~ /^[ \t]*$/) {
                edits++
                if (index(substr(line, ds + dl), "<!--")) line = substr(line, 1, ds - 1) substr(line, ds + dl)
                else { if (m ~ /<\/service>/) owner = ""; next }      # the whole line goes
            } else {
                line = substr(line, 1, ds - 1) substr(line, ds + dl); edits++
            }
        }
    }
    if (m ~ /<\/service>/) owner = ""
    print line
}
END {
    if (failed) exit 1
    if (MODE == "check") {
        for (x in dis) if (seen[x] != 1) die("check: " x " found " (seen[x] + 0) " times")
        for (x in used) if (!(x in svc)) die("check: dependency on undefined " x " (line " used[x] ")")
        for (x in red) if ((x in dis) && (red[x] in used) && auto_of[red[x]] == "no") die("check: redirect target " red[x] " does not start")
    }
    if (MODE == "edit") print "smedit: " edits " edits" > "/dev/stderr"
}
