#!/usr/bin/env python3
"""Item logquiet: rules added at the end of the stock log pattern database /etc/syslog-ng/rules/rules.xml.

Two repeated error lines tagged "useless_errors", which the stock filter f_useless keeps out of the flash
error log (they stay in the RAM log): together 73 % of the kept flash error log of the 2026-11-24 drive.
  - the kernel's "hub 2-0:1.0: hub_events state 7 ports 1 chg 0000 evt 0000" (the stock USB manager's
    endless recovery of the empty second root hub on this car, 660 of 1189 lines)
  - CarPlay's "LDS_DATA_GetNMEACallback(errstr = Error(Invalid UTCtime))" (131 lines). A common_log.c
    line, so the rule reads every field as the stock "jci" rule does and keeps its "jci" tag: the line
    renders as before (tests/syslog_rules_test.py runs the car's syslog-ng under qemu).
Fail-closed: the file must hold exactly one "        </rules>" line.
Usage: syslog_rules.py <in rules.xml> <out rules.xml>
"""
import sys

ANCHOR = '        </rules>'
JCI_HEAD = '[@NUMBER:jci_days@.@ESTRING:jci_tstamp:]@, @ESTRING:jci_zone:,@ @NUMBER:jci_pid@, @ESTRING:jci_process:,@ @NUMBER:jci_tid@, '


def rule(rid, tags, pattern, values=()):
    t = ''.join(f'<tag>{x}</tag>' for x in tags)
    v = ''.join(f'<value name="{k}">{x}</value>' for k, x in values)
    return (f"            <rule id='{rid}' class='system' provider='cmu-tune'>\n"
            f"                <tags>{t}</tags>\n"
            + (f"                <values>{v}</values>\n" if v else '')
            + f"                <patterns>\n                    <pattern>{pattern}</pattern>\n                </patterns>\n"
            f"            </rule>\n")


USELESS = (rule('cmutune-useless-hub2', ['useless_errors'], '[@ESTRING::]@ hub 2-0:1.0: hub_events state 7 ports 1 chg 0000 evt 0000')
           + rule('cmutune-useless-utctime', ['jci', 'useless_errors'],
                  JCI_HEAD + 'Error, ThreadLds.cpp, LDS_DATA_GetNMEACallback @NUMBER:jci_line@, '
                  'LDS_DATA_GetNMEACallback(errstr = Error(Invalid UTCtime))',
                  [('jci_level', 'Error'), ('jci_file', 'ThreadLds.cpp'), ('jci_func', 'LDS_DATA_GetNMEACallback'),
                   ('jci_msg', 'LDS_DATA_GetNMEACallback(errstr = Error(Invalid UTCtime))')]))
RULES = USELESS
EDITS = [(ANCHOR, RULES + ANCHOR)]   # (the line, what it becomes): car/textedit.awk "line" rows


def patch(text):
    for old, new in EDITS:
        if text.split('\n').count(old) != 1:
            raise SystemExit(f'expected exactly one {old!r} line')
        text = text.replace('\n' + old + '\n', '\n' + new + '\n')
    return text


if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    open(dst, 'wb').write(patch(open(src, 'rb').read().decode('latin-1')).encode('latin-1'))
    print('syslog rules: CMU TUNE rules added')
