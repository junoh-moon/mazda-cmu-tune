#!/usr/bin/env python3
"""Apply a service-disable profile to a JCI Service Manager config with minimal text edits,
then statically validate the result against the input.

Edits made (and nothing else):
  * autorun="yes" -> autorun="no" in the start tag of each disabled service
    (or autorun="no" inserted when the tag has no autorun attribute);
  * removal of <dependency type="service" value="X"/> lines whose X is a disabled service,
    because the SM resolves a dependency only when the target is running (state 3), so a
    dependent of a never-started service would wait forever.

Usage: sm_optimize.py <in sm.conf> <profile.json> <out sm.conf>
Exit status is non-zero when any validation rule fails; the output is still written for review.
"""
import json, os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sm_graph import parse

FOREIGN_TOKENS = ('/data_persist/mx5-aa-dr/',)  # mazda-aa-dr preloads must never appear in a baseline


def comment_mask(text):
    """Same-length copy of text with every <!-- ... --> replaced by spaces (newlines kept)."""
    out, pos = [], 0
    for m in re.finditer(r'<!--.*?-->', text, flags=re.S):
        out.append(text[pos:m.start()])
        out.append(re.sub(r'[^\n]', ' ', m.group(0)))
        pos = m.end()
    out.append(text[pos:])
    return ''.join(out)


def service_spans(masked):
    """(start, end, name) of each non-self-closing <service ...>...</service> block."""
    spans = []
    for m in re.finditer(r'<service\b([^>]*?)(/?)>', masked):
        if m.group(2) == '/':
            continue
        nm = re.search(r'\sname="([^"]*)"', m.group(1))
        end = masked.find('</service>', m.end())
        if not nm or end < 0:
            raise SystemExit('unparsable service block')
        spans.append((m.start(), end, nm.group(1)))
    return spans


def apply(text, disabled, redirect=None):
    redirect = redirect or {}
    masked = comment_mask(text)
    spans = service_spans(masked)
    deps_of = {}
    for s0, e0, owner in spans:
        deps_of[owner] = set(re.findall(r'<dependency\s+type="service"\s+value="([^"]*)"', masked[s0:e0]))
    edits = []  # (start, end, replacement, description)
    found = set()
    for m in re.finditer(r'<service\b[^>]*>', masked):
        tag = text[m.start():m.end()]
        nm = re.search(r'\sname="([^"]*)"', tag)
        if not nm or nm.group(1) not in disabled:
            continue
        name = nm.group(1)
        if name in found:
            raise SystemExit(f'duplicate service definition: {name}')
        found.add(name)
        am = re.search(r'\sautorun="([^"]*)"', tag)
        if am:
            if am.group(1) == 'no':
                continue
            s = m.start() + am.start(1)
            edits.append((s, s + len(am.group(1)), 'no', f'{name}: autorun {am.group(1)} -> no'))
        else:
            s = m.start() + nm.end()
            edits.append((s, s, ' autorun="no"', f'{name}: autorun inserted = no'))
    missing = set(disabled) - found
    if missing:
        raise SystemExit(f'services not found in config: {sorted(missing)}')
    for m in re.finditer(r'<dependency\s+type="service"\s+value="([^"]*)"\s*/>', masked):
        if m.group(1) not in disabled:
            continue
        line_no = text.count('\n', 0, m.start()) + 1
        owner = next((n for s0, e0, n in spans if s0 <= m.start() < e0), None)
        target = redirect.get(m.group(1))
        if target and owner and target != owner and target not in deps_of.get(owner, set()) and target not in disabled:
            vs = m.start(1)
            edits.append((vs, vs + len(m.group(1)), target, f'{owner}: dependency {m.group(1)} -> {target} (line {line_no})'))
            deps_of[owner].add(target)
            continue
        ls = masked.rfind('\n', 0, m.start()) + 1
        le = masked.find('\n', m.end())
        le = len(masked) if le < 0 else le + 1
        if masked[ls:m.start()].strip() == '' and masked[m.end():le].strip() == '':
            # Element alone on its line (comments count as blank in the mask): drop the line,
            # unless an original comment sits on it, in which case keep the comment text.
            rest = text[m.end():le]
            if '<!--' in rest:
                edits.append((m.start(), m.end(), '', f'dependency on {m.group(1)} removed, trailing comment kept (line {line_no})'))
            else:
                edits.append((ls, le, '', f'dependency on {m.group(1)} removed (line {line_no})'))
        else:
            edits.append((m.start(), m.end(), '', f'dependency on {m.group(1)} removed in-line (line {line_no})'))
    edits.sort(key=lambda e: e[0])
    for a, b in zip(edits, edits[1:]):
        if a[1] > b[0]:
            raise SystemExit('overlapping edits')
    out, pos = [], 0
    for s, e, rep, _ in edits:
        out.append(text[pos:s]); out.append(rep); pos = e
    out.append(text[pos:])
    return ''.join(out), [e[3] for e in edits]


def owner_of_deps(svcs):
    return {(v['name'], d) for v in svcs for t, d in v['deps'] if t == 'service'}


def validate(orig_text, new_text, disabled, redirect=None):
    redirect = redirect or {}
    errors = []
    _, a = parse_text(orig_text)
    _, b = parse_text(new_text)
    na = [v['name'] for v in a]; nb = [v['name'] for v in b]
    if na != nb:
        errors.append('service list or order changed')
    eb = {v['name']: v for v in b}
    for name in disabled:
        if eb[name]['eff'].get('autorun') != 'no':
            errors.append(f'{name} is not autorun=no')

    def violations(svcs):
        eff = {v['name']: v['eff'] for v in svcs}
        return {(v['name'], d) for v in svcs if v['eff'].get('autorun') != 'no'
                for t, d in v['deps'] if t == 'service' and eff.get(d, {}).get('autorun') == 'no'}
    new_v = violations(b) - violations(a)
    for s, d in sorted(new_v):
        errors.append(f'autorun service {s} still depends on disabled {d}')
    missing = {(s, d) for s, d in owner_of_deps(b) if d not in eb}
    if missing:
        errors.append(f'dependencies on unknown services: {sorted(missing)}')
    removed = owner_of_deps(a) - owner_of_deps(b)
    bad_removed = {(s, d) for s, d in removed if d not in disabled}
    if bad_removed:
        errors.append(f'unexpected dependency removals: {sorted(bad_removed)}')
    allowed_added = {(s, redirect[d]) for s, d in removed if d in redirect}
    added = owner_of_deps(b) - owner_of_deps(a)
    if added - allowed_added:
        errors.append(f'unexpected dependencies added: {sorted(added - allowed_added)}')
    for v in a:
        w = eb[v['name']]
        if v['env'] != w['env']:
            errors.append(f'environ_var changed for {v["name"]}')
        ka = dict(v['attrs']); kb = dict(w['attrs'])
        ka.pop('autorun', None); kb.pop('autorun', None)
        if ka != kb:
            errors.append(f'attributes other than autorun changed for {v["name"]}')
        if v['name'] not in disabled and v['eff'].get('autorun') != w['eff'].get('autorun'):
            errors.append(f'autorun changed for non-target {v["name"]}')
    for tok in FOREIGN_TOKENS:
        if tok in new_text:
            errors.append(f'foreign preload token present: {tok}')
    if new_text.count('<!--') != orig_text.count('<!--'):
        errors.append('comment structure changed')
    return errors


def parse_text(text):
    import tempfile
    with tempfile.NamedTemporaryFile('w', suffix='.conf', delete=False, encoding='utf-8') as f:
        f.write(text); p = f.name
    try:
        return parse(p)
    finally:
        os.unlink(p)


def main():
    if len(sys.argv) != 4:
        print(__doc__); return 2
    src, prof, dst = sys.argv[1:]
    text = open(src, encoding='utf-8', newline='').read()
    profile = json.load(open(prof, encoding='utf-8'))
    disabled = [s for g in profile['groups'] for s in g['disable']]
    redirect = {}
    for g in profile['groups']:
        redirect.update(g.get('redirect_dependents', {}))
    if len(set(disabled)) != len(disabled):
        raise SystemExit('profile lists a service twice')
    new, log = apply(text, set(disabled), redirect)
    with open(dst, 'w', encoding='utf-8', newline='') as f:
        f.write(new)
    for line in log:
        print('edit:', line)
    errors = validate(text, new, set(disabled), redirect)
    for e in errors:
        print('FAIL:', e)
    print(f'{len(log)} edits, {len(errors)} validation failures')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
