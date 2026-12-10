#!/usr/bin/env python3
"""Every line car/touch.sh can put on a screen fits the CMU dialog's 36 columns (adv14c E6).

The texts are taken from the script itself: every word given to a dialog function (show_progress,
ask_two, ask_three, note, waa_ask, cannot), every word assigned to a screen-text variable, and the
texts the text functions print (reg_msg, waa_reason_text, waa_latch_text). A part filled in from a
variable is rendered with every value the script can give it (its own texts) or with the longest
value the code allows (the table below; a value the code builds elsewhere comes as NAME=value on
the command line). A variable that stands for whole lines of its own (its texts are checked where
they are assigned) counts only where it fills whole lines. A part this file has no value for is a
failure: a new variable in a screen text needs its longest value here.

Usage: touch_screen_width.py <touch.sh> [NAME=value ...]; prints each line over 36 columns (or an
unknown part) and exits 1; otherwise prints how many texts and lines were checked.
"""
import itertools
import re
import sys

WIDTH = 36
DIALOGS = ('show_progress', 'ask_two', 'ask_three', 'note', 'waa_ask', 'cannot')
TEXT_VARS = ('W_TEXT', 'BLOCK', 'msg', 'w_text', 'l5', 'what', 'fr_msg', 'why', 'CT_RADIO_NOTE', 'install_done')
TEXT_FUNCS = ('reg_msg', 'waa_reason_text', 'waa_latch_text')
# variables that hold whole lines of a screen (checked where they are assigned)
WHOLE = {'1', 'msg', 'W_TEXT', 'BLOCK', 'what', 'w_text', 'l5', 'why', 'n'}
# the longest value the code allows for a part inside a line
LONGEST = {
    'STEP_N': ['5'], 'STEP_M': ['5'],                      # five steps at most (do_all STEPS)
    '$(lbl "$1")': ['DRIVE TOUCH'],                        # the longest step name
    '$(car_version)': ['1.2.16.10'], 'u': ['1.2.16.10'],   # versions as long as test build 1.2.16.10 (first-screen row test)
    '$(basename "$dir")': ['logs-b0000-01234567-99'],      # logs_dir: b<boot>-<boot id>[-n]
    'ct': ['partial', 'skipped', 'failed', 'saved', 'saving'], 'dr': ['skipped', 'failed', 'saved', 'unchecked'],
    'left': ['402'],                                       # the SAVE LOGS wait: 400 s + one step
    'eta': ['Under a minute.', 'About 999 min.'],          # save_eta: 9 s per MB (999 min: 6.5 GB)
    'dw': ['waiting', 'skipped'],
    '${fr_p%|*}': ['CMU TUNE', 'AA DR'],
    'CT_RADIO_NOTE': [''],                                 # each piece starts with a newline and is checked at assignment
    'fr_msg': [''],                                        # its pieces end in \n (checked where added)
    'head': [''],                                          # first-screen rows, each ending in \n (row test)
    'list': ['\\n[>] DRIVE TOUCH (restarts by itself)'],   # step_begin: the longest step line
}


def word_at(s, i):
    """The shell word starting at s[i]: a list of ('lit', text) and ('sub', expr) parts, and the end."""
    parts = []
    while i < len(s) and s[i] not in ' \t\n;|&)':
        c = s[i]
        if c == "'":
            j = s.index("'", i + 1)
            parts.append(('lit', s[i + 1:j]))
            i = j + 1
        elif c == '"':
            i += 1
            while s[i] != '"':
                if s[i] == '\\' and s[i + 1] in '"$`\\':
                    parts.append(('lit', s[i + 1]))
                    i += 2
                elif s[i] == '$':
                    e = sub_end(s, i)
                    parts.append(('sub', s[i:e]))
                    i = e
                else:
                    parts.append(('lit', s[i]))
                    i += 1
            i += 1
        elif c == '$':
            e = sub_end(s, i)
            parts.append(('sub', s[i:e]))
            i = e
        else:
            parts.append(('lit', c))
            i += 1
    return parts, i


def sub_end(s, i):
    """End of the expansion $name, ${...} or $(...) at s[i]."""
    if s[i + 1] == '(':
        depth, j = 0, i + 1
        while True:
            if s[j] == '(':
                depth += 1
            elif s[j] == ')':
                depth -= 1
                if depth == 0:
                    return j + 1
            elif s[j] in '"\'':
                j = s.index(s[j], j + 1)
            j += 1
    if s[i + 1] == '{':
        return s.index('}', i) + 1
    m = re.match(r'\$([A-Za-z_][A-Za-z0-9_]*|[0-9#?$!@*])', s[i:])
    return i + len(m.group(0))


def name_of(expr):
    m = re.fullmatch(r'\$\{?([A-Za-z_][A-Za-z0-9_]*|[0-9])\}?', expr)
    return m.group(1) if m else expr


def code_lines(text):
    """The script without comment lines and without trailing comments (outside quotes, roughly)."""
    out = []
    for line in text.split('\n'):
        if line.lstrip().startswith('#'):
            out.append('')
            continue
        out.append(re.sub(r'\s+#\s[^\'"]*$', '', line))
    return '\n'.join(out)


def functions(src):
    """name -> body of each top-level function `name() {` ... `}`."""
    bodies, cur = {}, None
    for line in src.split('\n'):
        m = re.match(r'([a-z_0-9]+)\(\) \{', line)
        if m and cur is None:
            cur, buf = m.group(1), [line]
            if line.rstrip().endswith('}') and line.count('{') == line.count('}'):
                bodies[cur] = line
                cur = None
            continue
        if cur is not None:
            buf.append(line)
            if line == '}':
                bodies[cur] = '\n'.join(buf)
                cur = None
    return bodies


def main():
    src = code_lines(open(sys.argv[1]).read())
    given = dict(a.split('=', 1) for a in sys.argv[2:])
    funcs = functions(src)
    values = {k: list(v) for k, v in LONGEST.items()}
    for k, v in given.items():
        values[k] = [v.replace('\\n', '\\n')]
    texts = []   # (where, word parts)
    # the text functions: what each prints
    for f in TEXT_FUNCS:
        words = []
        for m in re.finditer(r"printf '%s' ", funcs.get(f, '')):
            w, _ = word_at(funcs[f], m.end())
            words.append(w)
        if not words:
            print(f'no texts found in {f}()')
            sys.exit(1)
        values[f'$({f})'] = words
        texts += [(f'{f}()', w) for w in words]
    # WAA_ text constants
    for m in re.finditer(r'^(WAA_[A-Z_]+)=', src, re.M):
        w, _ = word_at(src, m.end())
        values.setdefault(m.group(1), []).append(w)
        if ' ' in ''.join(t for k, t in w if k == 'lit'):   # a text, not a path
            texts.append((m.group(1), w))
    # a word cut to N columns for a screen (scr_word)
    for m in re.finditer(r'\$\(scr_word "[^"]*" ([0-9]+)\)', src):
        values[m.group(0)] = ['x' * int(m.group(1))]
    # the notes step_fail adds below its first lines (one per line)
    values['n'] = [[('lit', t)] for t in re.findall(r"echo '([^']*)'", funcs.get('step_fail', ''))]
    values['n'] += [[('lit', t)] for t in re.findall(r'print "([^"]*)"', funcs.get('compare_to_start', ''))]
    # r= in waa_turn_on (the reason after "Auto: ")
    for m in re.finditer(r"\br=('[^']*')", funcs.get('waa_turn_on', '')):
        values.setdefault('r', []).append(word_at(m.group(1), 0)[0])
    # every dialog call and every screen-text assignment
    for m in re.finditer(r'(?<![A-Za-z_$])(%s) +(?=[\'"$])' % '|'.join(DIALOGS), src):
        w, _ = word_at(src, m.end())
        texts.append((f'line {src.count(chr(10), 0, m.start()) + 1} {m.group(1)}', w))
    # (an assignment starts a command: a line, or after ; { then else do || &&)
    for m in re.finditer(r'(?:^|[;{]|\bthen|\belse|\bdo|\|\||&&)[ \t]*(%s)=(?=[\'"$])' % '|'.join(TEXT_VARS), src, re.M):
        w, _ = word_at(src, m.end())
        texts.append((f'line {src.count(chr(10), 0, m.start()) + 1} {m.group(1)}=', w))

    bad = []
    checked = lines_n = 0

    def render(parts, where, depth=0):
        """Every rendering of a word: a list of strings (\\n kept as the two characters)."""
        alts = []
        for k, (kind, t) in enumerate(parts):
            if kind == 'lit':
                alts.append([t])
                continue
            name = name_of(t)
            before = ''.join(x for kk, x in (parts[j] for j in range(k)) if kk == 'lit')
            after = ''.join(x for kk, x in parts[k + 1:] if kk == 'lit')
            at_start = (k == 0 or (parts[k - 1][0] == 'lit' and before.endswith('\\n')))
            at_end = (k == len(parts) - 1 or (parts[k + 1][0] == 'lit' and after.startswith('\\n')))
            if name in values or t in values:
                vs = values.get(t, values.get(name))
                out = []
                for v in vs:
                    out += render(v, where, depth + 1) if isinstance(v, list) else [v]
                alts.append(out)
            elif name in WHOLE and at_start and at_end:
                alts.append([''])
            else:
                bad.append(f'{where}: no longest value for {t}')
                alts.append([''])
        return [''.join(c) for c in itertools.product(*alts)]

    for where, w in texts:
        if not any(kind == 'lit' for kind, _ in w):
            continue   # a variable alone: checked where it is assigned
        for r in sorted(set(render(w, where))):
            checked += 1
            for line in r.split('\\n'):
                lines_n += 1
                if len(line) > WIDTH:
                    bad.append(f'{where}: {len(line)} columns: {line}')
    for b in sorted(set(bad)):
        print(b)
    print(f'{checked} texts, {lines_n} lines checked')
    sys.exit(1 if bad else 0)


main()
