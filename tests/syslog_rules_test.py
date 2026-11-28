#!/usr/bin/env python3
"""The stock log pattern database with CMU TUNE's rules (item logquiet, patches/syslog_rules.py), run through
the car's own syslog-ng 3.3.5 under qemu-arm: the stock rewrites and templates of /etc/syslog-ng.conf, the
RAM log path and the flash error log path (f_errors, f_useless) as the stock configuration has them.
Messages go in raw, as the car's sources give them (JCI lines in the common_log.c form the stock "jci"
rule parses, kernel lines from /proc/kmsg, stdout/stderr pipes).

Checks: with the patched rules every line renders in the RAM log exactly as with the stock rules; the
flash error log loses exactly the lines meant (and keeps every other error line). With the console item's
edit of syslog-ng.conf (the real car/lib.sh console_on on a copy of the stock file: the stock user filter
f_user on the RAM log path) the RAM log loses exactly the maintenance chain's Info lines, and the stock
lines other features read (AA DR and wireless: PASCD wheel sentences, AAPA session states, ACC ON) stay.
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


# 1012 -> 1001 was observed on the car on 2026-11-27. The new rows use the
# same synthetic header and flags as the existing 1015 -> 1010 fixture.
CONTEXT_TRANSITIONS = [(1015, 1010), (1012, 1001), (1001, 1023), (1023, 1012)]


# (source, priority, raw message)
GUI_READY = '* * * * * Sending InitializeGuiComplete event to MMUI_System. * * * * *'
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
    # item 9: the maintenance chain (Info): out of the RAM log with the console item's filter
    ('ji', 'info', jci('VWM', 'Info', 'vwm_hmi_interface.c', 'VWM_HMI_SendMaintenanceLatestData', 3337, 'Sending latest data 12 34')),
    ('ji', 'info', jci('VBS_BUS_VWM', 'Info', 'mod_vwm_manage_svc.c', 'VBS_VWM_SchMnt_Oil_B_Rq_svc', 4095, 'Posting SchedOilMaint request with value 0')),
    ('ji', 'info', jci('MMUI_SCHEDMAINT', 'Info', 'uia_schedmaint_dbus.c', 'schedMaintDistanceCB', 464, 'distance 1234')),
    ('ji', 'info', jci('MMUI_COMMON', 'Info', 'uia_common_events_lib_gen.c', 'UIA_COMMON_InjectEvent_StatusUpdateSchedMaint', 5040,
                       'Injecting event StatusUpdateSchedMaint from "schedmaint" to "common":')),
    ('ji', 'info', jci('MMUI_EMNAVI', 'Info', 'uia_emnavi.c', 'UIA_EMNAVI_ContextChangeNotificationCallback', 498, 'EndStateSbn_NextTurn')),
    ('ji', 'info', jci('MMUI_SYSTEM', 'Info', 'uia_system.c', 'UIA_SYSTEM_EventCallback', 776,
                       'PrevContextId:1010 > CurrentContextId:1010 [turnBackLightOn:0 updateDisplayMode:0 updateSystemSettingsDisplay:0]')),
    # Same-context Info rows observed on the car on 2026-11-27, with all three flags zero.
    *[('ji', 'info', jci('MMUI_SYSTEM', 'Info', 'uia_system.c', 'UIA_SYSTEM_EventCallback', 776,
                        f'PrevContextId:{context} > CurrentContextId:{context} [turnBackLightOn:0 updateDisplayMode:0 updateSystemSettingsDisplay:0]'))
      for context in (1015, 1001, 1023, 1012)],
    # kept: context changes, the turn callback's other line, the same function at Warn, other features' lines
    *[('ji', 'info', jci('MMUI_SYSTEM', 'Info', 'uia_system.c', 'UIA_SYSTEM_EventCallback', 776,
                        f'PrevContextId:{prev} > CurrentContextId:{current} [turnBackLightOn:0 updateDisplayMode:0 updateSystemSettingsDisplay:0]'))
      for prev, current in CONTEXT_TRANSITIONS],
    ('ji', 'info', jci('MMUI_EMNAVI', 'Info', 'uia_emnavi.c', 'UIA_EMNAVI_ContextChangeNotificationCallback', 480, 'uiaId=43')),
    ('jw', 'warning', jci('VWM', 'Warn', 'vwm_hmi_interface.c', 'VWM_HMI_SendMaintenanceLatestData', 3337, 'Sending latest data failed')),
    ('ji', 'info', jci('VBS_BUS_BCM', 'Info', 'mod_bcm_manage_svc.c', 'VBS_BCM_Update_PASCD_WheelSpeed', 2557,
                       '[CORE_MAZ]135:$PASCD,15.350,C,P,0,10,0.00,0.000,0.14,0.000,0.17,0.000,0.28,0.000')),
    ('ji', 'info', jci('BLM_AAPA', 'Info', 'RaceAap.cpp', 'SessionStatusCb', 77, 'eCurStatus=AAP_SESSION_STATE_CONNECTED, iStatus=0')),
    ('ji', 'info', jci('GUI_FRAMEWORK', 'Info', 'BaseApp.js', '', 320, GUI_READY)),
]
DROPPED = {0, 3, 6}   # from the error log with the patched rules
QUIET = set(range(8, 18))   # from the RAM log with the patched rules and the console item's filter


def run(rules, d, user=None):
    os.makedirs(d, exist_ok=True)
    srcs = {}
    for i, (s, pri, m) in enumerate(MSGS):
        srcs.setdefault((s, pri), []).append(m)
    lines = ['@version: 3.3', 'options { use_dns(no); stats_freq(0); keep_timestamp(no); };']
    prog = {'k': 'kernel', 's': 'Std', 'je': 'jcilog', 'ji': 'jcilog', 'jw': 'jcilog'}
    names = []
    for (s, pri), ms in srcs.items():
        f = os.path.join(d, f'in_{s}_{pri}.txt')
        open(f, 'w').write('\n'.join(ms) + '\n')
        names.append(f's_{s}_{pri}')
        lines.append(f's_{s}_{pri}'.join(['source ', ' { file("%s" program-override("%s") flags(no-parse) default-priority("%s") follow_freq(1)); };'
                                          % (f, prog[s], pri)]))
    lines += [block('filter', 'f_jci'), block('filter', 'f_nonjci'), block('filter', 'f_errors'), block('filter', 'f_useless'),
              'parser p_jci { db_parser(file("%s")); };' % rules, block('rewrite', 'r_nonjci'), user or block('filter', 'f_user'),
              'destination d_ram { file("%s" template("${jci_zone}[${jci_pid}] ${jci_level} (${jci_file}:${jci_line} ${jci_func}) ${jci_msg}\\n")); };'
              % os.path.join(d, 'ram.txt'),
              'destination d_err { file("%s" template("${jci_zone}[${jci_pid}] ${jci_level} (${jci_file}:${jci_line} ${jci_func}) ${jci_msg}\\n")); };'
              % os.path.join(d, 'err.txt'),
              'log { %s parser(p_jci); rewrite(r_nonjci); log { %sdestination(d_ram); }; log { filter(f_errors); filter(f_useless); destination(d_err); }; };'
              % (' '.join(f'source({n});' for n in names), 'filter(f_user); ' if user else '')]
    open(os.path.join(d, 't.conf'), 'w').write('\n'.join(lines) + '\n')
    p = subprocess.Popen(['env', '-i', 'LC_ALL=C', QEMU, '-L', RF, os.path.join(RF, 'usr/sbin/syslog-ng'), '-F', '-f', os.path.join(d, 't.conf'),
                          '-R', os.path.join(d, 'persist'), '-p', os.path.join(d, 'pid'), '--no-caps'],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    want = len(MSGS) - (len(QUIET) if user else 0)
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
# the console item's edit (car/lib.sh console_on, the car's own code) on a copy of the stock syslog-ng.conf
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
croot = os.path.join(tmp, 'root')
for sub in ('tmp', 'data/log', 'data_persist/cmu-tune'):
    os.makedirs(os.path.join(croot, sub))
open(os.path.join(croot, 'data/log/syslog-ng.conf'), 'w', encoding='latin-1').write(CONF)
r = subprocess.run(['sh', '-c', '. "$1/car/lib.sh"; err() { echo "ERR $*"; }; console_on', '_', REPO], env=dict(os.environ, CMUTUNE_ROOT=croot),
                   capture_output=True, text=True)
EDITED = open(os.path.join(croot, 'data/log/syslog-ng.conf'), encoding='latin-1').read()
diff = [(a, b) for a, b in zip(CONF.split('\n'), EDITED.split('\n')) if a != b]
check(r.returncode == 0 and len(diff) == 3 and any('d_dummy' in b for a, b in diff) and
      any(b.startswith('        filter(f_user); destination(d_ram_log);') for a, b in diff) and
      any(b.startswith('        not tags("cmutune_quiet")') for a, b in diff), f'console_on: three lines of syslog-ng.conf, the RAM log through f_user ({r.stdout.strip()} {diff})')
m = re.search(r'(?ms)^filter f_user\s*\{.*?^\};', EDITED)
USER = m.group(0) if m else None
ram0, err0, o0 = run(STOCK_RULES, os.path.join(tmp, 'stock'))
ram1, err1, o1 = run(PATCHED, os.path.join(tmp, 'patched'))
check(len(ram0) == len(MSGS) and len(err0) == sum(1 for m in MSGS if m[1] == 'err') - 1, f'the stock rules: every line in the RAM log, the errors (not the stock useless one) in the error log ({len(ram0)}, {len(err0)}) {o0[:200]}')
check(ram1 == ram0, 'the patched rules: every line renders in the RAM log exactly as with the stock rules' + ('' if ram1 == ram0 else f' {sorted(set(ram0) ^ set(ram1))}'))
gone = sorted(set(err0) - set(err1))
check(not set(err1) - set(err0) and len(gone) == len(DROPPED) - 1 and any('hub 2-0:1.0: hub_events state 7 ports 1 chg 0000' in g for g in gone) and
      any('Invalid UTCtime' in g for g in gone), f'the error log loses the bus-2 hub_events state 7 line and CarPlay\'s Invalid UTCtime, nothing else ({gone})')
check(any('state 5' in e for e in err1) and any('hub 1-0' in e for e in err1) and any('Invalid date' in e for e in err1) and
      any('AAP_SESSION_STATE_CONNECTED' in e for e in err1), 'other hub states, the other bus, other CarPlay errors and other zones stay in the error log')
ram2, err2, o2 = run(PATCHED, os.path.join(tmp, 'quiet'), USER)
ramq = sorted(set(ram1) - set(ram2))
check(USER is not None and not set(ram2) - set(ram1) and len(ramq) == len(QUIET) and err2 == err1,
      f'with the console item\'s filter the RAM log loses exactly {len(QUIET)} chain lines, with the same error log ({len(ramq)} dropped) {o2[:200]}')
check(sorted(re.findall(r'PrevContextId:(\d+) > CurrentContextId:\1 ', '\n'.join(ramq))) ==
      ['1001', '1010', '1012', '1015', '1023'], 'all five same-context Info rows leave the RAM log')
for prev, current in CONTEXT_TRANSITIONS:
    marker = f'PrevContextId:{prev} > CurrentContextId:{current} '
    stock = [line for line in ram0 if marker in line]
    quiet = [line for line in ram2 if marker in line]
    check(len(stock) == 1 and quiet == stock, f'context transition {prev} -> {current} stays unchanged in the RAM log')
check(any('Warn (vwm_hmi_interface.c' in x for x in ram2) and any('uiaId=43' in x for x in ram2),
      'kept in the RAM log: the same function at Warn and the turn callback\'s other line')
check(any('$PASCD' in x for x in ram2) and any('AAP_SESSION_STATE_CONNECTED' in x for x in ram2) and any('ACC ON' in x for x in ram2),
      'kept in the RAM log: the PASCD wheel sentences, the AAPA session states and ACC ON (AA DR, wireless, the profiler read them)')
ready = 'GUI_FRAMEWORK[3531] Info (BaseApp.js:320 ) ' + GUI_READY
check(all(ready in rows for rows in (ram0, ram1, ram2)), 'stock and logquiet RAM logs preserve the GUI completion used by probation')
print(f'{fails} failed')
sys.exit(1 if fails else 0)
