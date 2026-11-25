#!/usr/bin/env python3
"""The stock log pattern database with CMU TUNE's rules (item logquiet, patches/syslog_rules.py), run through
the car's own syslog-ng 3.3.5 under qemu-arm: the stock rewrites and templates of /etc/syslog-ng.conf, the
RAM log path and the flash error log path (f_errors, f_useless) as the stock configuration has them.
Messages go in raw, as the car's sources give them (JCI lines in the common_log.c form the stock "jci"
rule parses, kernel lines from /proc/kmsg, stdout/stderr pipes).

Checks: with the patched rules every line renders in the RAM log exactly as with the stock rules; the
flash error log loses exactly the lines meant (and keeps every other error line).
Usage: syslog_rules_test.py <stock rootfs> <qemu-arm> <patched rules.xml>
"""
import os, re, subprocess, sys, tempfile, time

RF, QEMU, PATCHED = sys.argv[1:4]
STOCK_RULES = os.path.join(RF, 'etc/syslog-ng/rules/rules.xml')
CONF = open(os.path.join(RF, 'etc/syslog-ng.conf'), encoding='latin-1').read()
fails = 0


def check(cond, what):
    global fails
    print(('ok   ' if cond else 'FAIL ') + what)
    fails += not cond


def block(kind, name):   # a stock configuration block, as it is
    m = re.search(r'(?ms)^%s %s\s*\{.*?^\};' % (kind, name), CONF)
    assert m, (kind, name)
    return m.group(0)


def jci(zone, level, file, func, line, msg, pid=3531, tid=3540):   # the raw form of a common_log.c line
    return f'[0.43696], {zone}, {pid}, {zone}, {tid}, {level}, {file}, {func} {line}, {msg}'


# (source, priority, raw message)
MSGS = [
    ('k', 'err', '[  108.868171] hub 2-0:1.0: hub_events state 7 ports 1 chg 0000 evt 0000'),   # item 10: dropped from the error log
    ('k', 'err', '[  108.868171] hub 2-0:1.0: hub_events state 5 ports 1 chg 0002 evt 0000'),   # another state: kept
    ('k', 'err', '[  108.868171] hub 1-0:1.0: hub_events state 7 ports 1 chg 0000 evt 0000'),   # the other bus: kept
    ('je', 'err', jci('BLM_CARPLAY', 'Error', 'ThreadLds.cpp', 'LDS_DATA_GetNMEACallback', 26,
                      'LDS_DATA_GetNMEACallback(errstr = Error(Invalid UTCtime))')),             # item 10: dropped
    ('je', 'err', jci('BLM_CARPLAY', 'Error', 'ThreadLds.cpp', 'LDS_DATA_GetNMEACallback', 26,
                      'LDS_DATA_GetNMEACallback(errstr = Error(Invalid date))')),                # kept
    ('je', 'err', jci('BLM_AAPA', 'Error', 'aap.cpp', 'Session', 10, 'eCurStatus=AAP_SESSION_STATE_CONNECTED, x')),
    ('s', 'err', ' Compiled with SSL support, not using it'),                                     # stock rule: dropped either way
    ('ji', 'info', jci('SYSTEM', 'Info', 'hardware_signal_io.cpp', 'system_hsrm_AccPoller', 403, '<I> ACC ON')),
]
DROPPED = {0, 3, 6}   # from the error log with the patched rules


def run(rules, d):
    os.makedirs(d, exist_ok=True)
    srcs = {}
    for i, (s, pri, m) in enumerate(MSGS):
        srcs.setdefault((s, pri), []).append(m)
    lines = ['@version: 3.3', 'options { use_dns(no); stats_freq(0); keep_timestamp(no); };']
    prog = {'k': 'kernel', 's': 'Std', 'je': 'jcilog', 'ji': 'jcilog'}
    names = []
    for (s, pri), ms in srcs.items():
        f = os.path.join(d, f'in_{s}_{pri}.txt')
        open(f, 'w').write('\n'.join(ms) + '\n')
        names.append(f's_{s}_{pri}')
        lines.append(f's_{s}_{pri}'.join(['source ', ' { file("%s" program-override("%s") flags(no-parse) default-priority("%s") follow_freq(1)); };'
                                          % (f, prog[s], pri)]))
    lines += [block('filter', 'f_jci'), block('filter', 'f_nonjci'), block('filter', 'f_errors'), block('filter', 'f_useless'),
              'parser p_jci { db_parser(file("%s")); };' % rules, block('rewrite', 'r_nonjci'),
              'destination d_ram { file("%s" template("${jci_zone}[${jci_pid}] ${jci_level} (${jci_file}:${jci_line} ${jci_func}) ${jci_msg}\\n")); };'
              % os.path.join(d, 'ram.txt'),
              'destination d_err { file("%s" template("${jci_zone}[${jci_pid}] ${jci_level} (${jci_file}:${jci_line} ${jci_func}) ${jci_msg}\\n")); };'
              % os.path.join(d, 'err.txt'),
              'log { %s parser(p_jci); rewrite(r_nonjci); log { destination(d_ram); }; log { filter(f_errors); filter(f_useless); destination(d_err); }; };'
              % ' '.join(f'source({n});' for n in names)]
    open(os.path.join(d, 't.conf'), 'w').write('\n'.join(lines) + '\n')
    p = subprocess.Popen(['env', '-i', 'LC_ALL=C', QEMU, '-L', RF, os.path.join(RF, 'usr/sbin/syslog-ng'), '-F', '-f', os.path.join(d, 't.conf'),
                          '-R', os.path.join(d, 'persist'), '-p', os.path.join(d, 'pid'), '--no-caps'],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    want = len(MSGS)
    end = time.time() + 30
    while time.time() < end:
        ram = os.path.join(d, 'ram.txt')
        if os.path.exists(ram) and len(open(ram).read().splitlines()) >= want:
            break
        time.sleep(0.3)
    time.sleep(1.5)
    p.terminate()
    out = p.communicate(timeout=10)[0]
    read = lambda n: sorted(open(os.path.join(d, n)).read().splitlines()) if os.path.exists(os.path.join(d, n)) else []
    return read('ram.txt'), read('err.txt'), out


tmp = tempfile.mkdtemp(prefix='syslog-rules-')
ram0, err0, o0 = run(STOCK_RULES, os.path.join(tmp, 'stock'))
ram1, err1, o1 = run(PATCHED, os.path.join(tmp, 'patched'))
check(len(ram0) == len(MSGS) and len(err0) == len(MSGS) - 2, f'the stock rules: every line in the RAM log, the errors (not the stock useless one) in the error log ({len(ram0)}, {len(err0)}) {o0[:200]}')
check(ram1 == ram0, 'the patched rules: every line renders in the RAM log exactly as with the stock rules' + ('' if ram1 == ram0 else f' {sorted(set(ram0) ^ set(ram1))}'))
gone = sorted(set(err0) - set(err1))
check(not set(err1) - set(err0) and len(gone) == len(DROPPED) - 1 and any('hub 2-0:1.0: hub_events state 7 ports 1 chg 0000' in g for g in gone) and
      any('Invalid UTCtime' in g for g in gone), f'the error log loses the bus-2 hub_events state 7 line and CarPlay\'s Invalid UTCtime, nothing else ({gone})')
check(any('state 5' in e for e in err1) and any('hub 1-0' in e for e in err1) and any('Invalid date' in e for e in err1) and
      any('AAP_SESSION_STATE_CONNECTED' in e for e in err1), 'other hub states, the other bus, other CarPlay errors and other zones stay in the error log')
print(f'{fails} failed')
sys.exit(1 if fails else 0)
