#!/usr/bin/env python3
"""Build the VM's sm.conf from the stock one: a partial graph of the real services that Android Auto
needs, under the original Service Manager.

- Keeps the services named by --root and their full dependency closure (plus --add), with every
  original attribute (type, path, args, ping/start timeouts, retry, reset_board, affinity) and every
  dependency edge between kept services. Edges to dropped services are reported (normally none).
- --stub NAME: that service runs /waa/stub.sh instead (stays alive, creates its ready_flag), type
  process. Use only for a service that fails for missing CMU hardware; the report lists every stub.
- --probe: reset_board="no" on every kept service so one run shows every failure without a reboot.
- --preload PATH: adds <environ_var LD_PRELOAD> to jciAAPA, as the product installer does.
External PID-file services are written to <out>.externals for the guest init to fake (no process).
Usage: mkconf.py <stock sm.conf> <out> [--root N]... [--add N]... [--stub N]... [--probe] [--preload P]
"""
import argparse
import re

p = argparse.ArgumentParser()
p.add_argument('src')
p.add_argument('dst')
p.add_argument('--root', action='append', default=[])
p.add_argument('--add', action='append', default=[])
p.add_argument('--stub', action='append', default=[])
p.add_argument('--probe', action='store_true')
p.add_argument('--preload')
a = p.parse_args()

text = open(a.src, encoding='utf-8').read()
masked = re.sub(r'<!--.*?-->', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), text, flags=re.S)
blocks = {}  # name -> (start, end) in text, of the whole <service ...>...</service> or <service .../>
for m in re.finditer(r'<service\s[^>]*?(/>|>.*?</service>)', masked, flags=re.S):
    name = re.search(r'\sname="([^"]*)"', m.group(0)).group(1)
    blocks[name] = (m.start(), m.end())


def deps(name):
    s, e = blocks[name]
    return re.findall(r'<dependency\s+type="service"\s+value="([^"]*)"', masked[s:e])


keep, todo = [], list(a.root or ['jciAAPA', 'aap_service']) + a.add
while todo:
    n = todo.pop(0)
    if n in keep:
        continue
    keep.append(n)
    todo += deps(n)
externals = [n for n in keep if re.search(r'\sexternal="(?i:true|yes)"', masked[slice(*blocks[n])])]
for n in a.stub:
    assert n in keep, f'stub {n} not in the kept set'

dropped_edges = []
out = []
head_end = min(s for s, _ in blocks.values())
tail_start = max(e for _, e in blocks.values())
out.append(text[:head_end])
for n in sorted(keep, key=lambda n: blocks[n][0]):
    s, e = blocks[n]
    blk, mblk = text[s:e], masked[s:e]
    # drop dependency/connection lines whose target is not kept
    def edge(m):
        tgt = m.group(2)
        if tgt in keep:
            return m.group(0)
        dropped_edges.append(f'{n}->{tgt}')
        return ''
    blk = re.sub(r'[ \t]*<(dependency|connection)\s[^>]*value="([^"]*)"[^>]*/>[ \t]*\n?', edge, blk)
    tag_end = re.search(r'>', blk).end()
    tag, body = blk[:tag_end], blk[tag_end:]
    if n in a.stub:
        tag = re.sub(r'\stype="[^"]*"', ' type="process"', tag, count=1)
        tag = re.sub(r'\spath="[^"]*"', ' path="/waa/stub.sh"', tag, count=1)
        rf = re.search(r'\sready_flag="([^"]*)"', tag)
        arg = n + (' ' + rf.group(1) if rf else '')
        if ' args="' in tag:
            tag = re.sub(r'\sargs="[^"]*"', f' args="{arg}"', tag, count=1)
        else:
            tag = tag.replace(' path="/waa/stub.sh"', f' path="/waa/stub.sh" args="{arg}"', 1)
    if a.probe and n not in externals:
        if ' reset_board="' in tag:
            tag = re.sub(r'\sreset_board="[^"]*"', ' reset_board="no"', tag, count=1)
        else:
            tag = tag.replace(f' name="{n}"', f' name="{n}" reset_board="no"', 1)
    if a.preload and n == 'jciAAPA':
        assert 'LD_PRELOAD' not in body
        env = f'\n            <environ_var env_name="LD_PRELOAD" env_value="{a.preload}"/>'
        if tag.endswith('/>'):
            tag = tag[:-2] + '>' + env + '\n        </service>'
        else:
            body = body.replace('</service>', env.lstrip('\n') + '\n        </service>', 1) \
                if body.strip().startswith('</service>') else re.sub(r'(\n\s*</service>)$', env + r'\1', body)
    out.append('        ' + tag + body + '\n\n')
out.append(text[tail_start:].lstrip(' \t').split('\n', 1)[1] if text[tail_start:].startswith('\n') else text[tail_start:])
conf = ''.join(out)
open(a.dst, 'w', encoding='utf-8').write(conf)
open(a.dst + '.externals', 'w').write(''.join(
    re.search(r'\spid_file="([^"]*)"', masked[slice(*blocks[n])]).group(1) + '\n' for n in externals))
print(f'kept={len(keep)} stubs={sorted(a.stub)} externals={externals} dropped_edges={dropped_edges} '
      f'probe={a.probe} preload={a.preload}')
print('services:', ' '.join(sorted(keep)))
