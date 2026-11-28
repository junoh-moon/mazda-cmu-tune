#!/usr/bin/env python3
"""Item logquiet: rules added at the end of the stock log pattern database /etc/syslog-ng/rules/rules.xml.

The maintenance chain's repeated Info lines tagged "cmutune_quiet" (QUIET below), which the RAM log then
leaves out (car/lib.sh, console item). Warn and Error lines never match (the level is part of each rule).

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


def quiet(rid, zone, file, func, msg=None, line=None):
    """an Info line of zone from file/func (one line number, one whole message, when given) tagged
    cmutune_quiet: the RAM log leaves it out (car/lib.sh, console item: the stock f_user filter)"""
    tail = ('@NUMBER:jci_line@' if line is None else str(line)) + ', ' + ('@ANYSTRING:jci_msg@' if msg is None else msg)
    vals = [('jci_zone', zone), ('jci_level', 'Info'), ('jci_file', file), ('jci_func', func)]
    vals += [('jci_line', str(line))] if line is not None else []
    vals += [('jci_msg', msg)] if msg is not None else []
    return rule(rid, ['jci', 'cmutune_quiet'],
                '[@NUMBER:jci_days@.@ESTRING:jci_tstamp:]@, ' + zone + ', @NUMBER:jci_pid@, @ESTRING:jci_process:,@ '
                '@NUMBER:jci_tid@, Info, ' + file + ', ' + func + ' ' + tail, vals)


# The maintenance reminder chain, about once a second while the unit runs (2026-11-24 drive, 62 min:
# 67.7 % of the 260,985 lines of the stock RAM log, 64.2 % of its bytes, with the GUI side). Each rule is
# one zone, file and function, Info only; the context and turn rows only with their one repeated message.
QUIET_LINES = [
    ('VWM', 'vwm_hmi_interface.c', 'VWM_HMI_SendMaintenanceLatestData'),
    ('VWM', 'vwm_hmi_interface.c', 'VWM_ShortestRemainingDistanceAndTime'),
    ('VWM', 'vwm_vbs_interface.c', 'VWM_vbs_OilChangeDue'),
    ('VWM', 'vwm_vbs_interface.c', 'VWM_VBS_SendShortestRemTime'),
    ('VWM', 'vwm_vbs_interface.c', 'VWM_VBS_SendShortestRemDistance'),
    ('VWM', 'vwm_vbs_interface.c', 'VWM_vbs_TireMaintDue'),
    ('VWM', 'vwm_vbs_interface.c', 'VWM_vbs_SchdMaintDue'),
    ('VBS_BUS_VWM', 'mod_vwm_manage_svc.c', 'VBS_VWM_SchMnt_Oil_B_Rq_svc'),
    ('VBS_BUS_VWM', 'mod_vwm_manage_svc.c', 'VBS_VWM_SchMnt_Tyre_B_Rq_svc'),
    ('VBS_BUS_VWM', 'mod_vwm_manage_svc.c', 'VBS_VWM_SchMnt_Reg_B_Rq_svc'),
    ('MMUI_SCHEDMAINT', 'uia_schedmaint_dbus.c', 'oilLifeCB'),
    ('MMUI_SCHEDMAINT', 'uia_schedmaint_dbus.c', 'schedMaintDistanceCB'),
    ('MMUI_SCHEDMAINT', 'uia_schedmaint_dbus.c', 'schedMaintTimeCB'),
    ('MMUI_COMMON', 'uia_common_events_lib_gen.c', 'UIA_COMMON_InjectEvent_StatusUpdateSchedMaint'),
]
QUIET_MSGS = [   # (zone, file, func, line, the whole message)
    ('MMUI_EMNAVI', 'uia_emnavi.c', 'UIA_EMNAVI_ContextChangeNotificationCallback', 498, 'EndStateSbn_NextTurn'),
    ('MMUI_SYSTEM', 'uia_system.c', 'UIA_SYSTEM_EventCallback', 776,
     'PrevContextId:1010 > CurrentContextId:1010 [turnBackLightOn:0 updateDisplayMode:0 updateSystemSettingsDisplay:0]'),
    ('MMUI_SYSTEM', 'uia_system.c', 'UIA_SYSTEM_EventCallback', 776,
     'PrevContextId:1015 > CurrentContextId:1015 [turnBackLightOn:0 updateDisplayMode:0 updateSystemSettingsDisplay:0]'),
    ('MMUI_SYSTEM', 'uia_system.c', 'UIA_SYSTEM_EventCallback', 776,
     'PrevContextId:1001 > CurrentContextId:1001 [turnBackLightOn:0 updateDisplayMode:0 updateSystemSettingsDisplay:0]'),
    ('MMUI_SYSTEM', 'uia_system.c', 'UIA_SYSTEM_EventCallback', 776,
     'PrevContextId:1023 > CurrentContextId:1023 [turnBackLightOn:0 updateDisplayMode:0 updateSystemSettingsDisplay:0]'),
    ('MMUI_SYSTEM', 'uia_system.c', 'UIA_SYSTEM_EventCallback', 776,
     'PrevContextId:1012 > CurrentContextId:1012 [turnBackLightOn:0 updateDisplayMode:0 updateSystemSettingsDisplay:0]'),
]
QUIET = (''.join(quiet(f'cmutune-quiet-{i}', z, f, fn) for i, (z, f, fn) in enumerate(QUIET_LINES))
         + ''.join(quiet(f'cmutune-quiet-m{i}', z, f, fn, m, ln) for i, (z, f, fn, ln, m) in enumerate(QUIET_MSGS)))
RULES = USELESS + QUIET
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
