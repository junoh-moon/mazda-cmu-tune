"""Negative controls for the jciAAPA shim gate (run.sh --mutations). Each entry patches a disposable
copy of waa/shim/waa_shim.c in the gate's temporary build directory; the product source and Makefile
carry no fault-injection code. Every (old, new) pair must match exactly once, otherwise the control
is reported as STALE (an error, never as caught).

Entry: id -> (what it breaks, levels that must catch it, [(old, new), ...])."""

CHAIN = ["L2", "L3", "L4", "L5"]

MUTATIONS = {
    1: ("H5 leaves the stop's transport at USB", CHAIN, [
        ("        *(uint32_t *)(st + WAA_DEVCONN_DEVINFO + WAA_DEVINFO_TRANSPORT) = WAA_TRANSPORT_WIFI;\n", "")]),
    2: ("H2 forwards the fake handle to the real devmgr", CHAIN, [
        ("if (handle == FAKE_HANDLE && out && g_pin == PIN_OK) {", "if (0) {")]),
    3: ("BLM worker blocked 5 s in H5 during a wireless stop", CHAIN, [
        ("        push(EV_DEVCONN_WIFI, *(uint32_t *)st, 0);\n",
         "        push(EV_DEVCONN_WIFI, *(uint32_t *)st, 0);\n"
         "        for (long long t0 = mono_ms(); mono_ms() - t0 < 5000;) {}\n")]),
    4: ("H1/H7 substitute callbacks under a failed pin", CHAIN, [
        ("reg && reg->mirror_ctl && pinned();", "reg && reg->mirror_ctl && (pinned() || 1);"),
        ("    int sub = pinned();\n", "    int sub = (pinned(), 1);\n")]),
    5: ("successor events released with the fake detach (round-0 behaviour)", ["L0"] + CHAIN, [
        ("#define HOLDING_LOCKED() (!O.retired && (O.state >= ST_STARTING || O.teardown))",
         "#define HOLDING_LOCKED() (!O.retired && O.state >= ST_STARTING)")]),
    6: ("shim timers on the wall clock (the BLM's time())", CHAIN, [
        ("    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t); /* glibc's clock_gettime needs librt here */\n",
         "    t.tv_sec = ((time_t (*)(time_t *))dlsym(RTLD_DEFAULT, \"time\"))(0);\n    t.tv_nsec = 0;\n")]),
    7: ("R1: no retirement at the service-stop boundary", ["L0", "L4"], [
        ("    if (g_pin != PIN_OK) return;\n    /* An `arm` in flight", "    if (1) return;\n    /* An `arm` in flight")]),
    8: ("R2: an end owes a teardown for a fake attach that never reached the BLM", ["L0"], [
        ("    if (prev < ST_STARTING || O.retired || !O.attach_posted) return;", "    if (prev < ST_STARTING || O.retired) return;")]),
    9: ("R2: a late status 0 during a wired session releases the wired record", ["L0"], [
        ("                if (O.unconfirmed && !O.wired_progress && !O.wired_down) {", "                if (0) {")]),
    10: ("R3: a departing device keeps its held CDRP store", ["L0"], [
        ("    for (unsigned i = g_hold_r; n && serial[0] && i != g_hold_w; i++) {",
         "    for (unsigned i = g_hold_r; 0 && serial[0] && i != g_hold_w; i++) {")]),
    11: ("R3: overflow drops the event (round-1 behaviour)", ["L0"], [
        ("        end_locked(END_OVERFLOW, h->info.handle);\n        direct = 1;",
         "        end_locked(END_OVERFLOW, h->info.handle);\n        direct = 0;")]),
    12: ("R4: wake-byte suppression flag cleared before the drain (round-1 behaviour)", ["L0"], [
        ("static int g_wake_r = -1, g_wake_w = -1;\nstatic void wake(void)\n{\n    int e = errno;\n"
         "    if (g_wake_w >= 0)\n        while (write(g_wake_w, \"w\", 1) < 0 && errno == EINTR) {}",
         "static int g_wake_r = -1, g_wake_w = -1;\nstatic volatile int g_wake_pending;\nstatic void wake(void)\n{\n"
         "    int e = errno;\n    if (g_wake_w >= 0 && __sync_bool_compare_and_swap(&g_wake_pending, 0, 1))\n"
         "        if (write(g_wake_w, \"w\", 1) < 0) {}"),
        ("        if (r > 0 && (p[1].revents & POLLIN)) {\n            char x[64];\n",
         "        if (r > 0 && (p[1].revents & POLLIN)) {\n            char x[64];\n            g_wake_pending = 0;\n")]),
    13: ("R5: an immediate start error keeps the wired claim", ["L0"], [
        ("    if (r && tracked) {", "    if (r && tracked && 0) {")]),
    14: ("R6: a losing arm publishes its identity", ["L0"], [
        ("    LOCK();\n    if (!why && O.state == ST_ARMING && !O.retired && O.owner != OWN_WIRED) {",
         "    LOCK();\n    snprintf(O.serial, sizeof O.serial, \"%s\", serial);\n"
         "    if (!why && O.state == ST_ARMING && !O.retired && O.owner != OWN_WIRED) {")]),
    15: ("T1: every arm does receiver IPC (no listener reuse)", ["L0"], [
        ("        if (g_lst_port == port && !strcmp(g_lst_ip, ip) && listener_alive(ip, port)) {",
         "        if (g_lst_port == port && !strcmp(g_lst_ip, ip) && listener_alive(ip, port) && 0) {")]),
    16: ("T1: listener reuse without the liveness check", ["L0"], [
        ("        if (g_lst_port == port && !strcmp(g_lst_ip, ip) && listener_alive(ip, port)) {",
         "        if (g_lst_port == port && !strcmp(g_lst_ip, ip) && (listener_alive(ip, port) || 1)) {")]),
    17: ("T2: the dispatcher delivers a queued fake attach without re-validating it", ["L0"], [
        ("        go = !O.retired && (h.kind == K_FAKE_DETACH || (O.state == ST_STARTING && O.attempt == h.token));",
         "        go = 1;")]),
    18: ("T2: a physical event ignores the delivery in flight", ["L0"], [
        ("    int direct = !live_locked() && !g_in_flight && !HOLDING_LOCKED();",
         "    int direct = !live_locked() && !HOLDING_LOCKED();")]),
    19: ("T2: retirement does not drain the delivery in flight", ["L0"], [
        ("    wait_flight_locked(1000); /* drain:", "    /* drain:")]),
    20: ("T3: a departure is swallowed when it cancelled any queued entry (round-2 behaviour)", ["L0"], [
        ("    for (unsigned i = g_hold_r; n && serial[0] && i != g_hold_w; i++) {",
         "    for (unsigned i = g_hold_r; serial[0] && i != g_hold_w; i++) {"),
        ("        if (!h->dead && h->kind == K_CDRP && h->type == 4 && !strcmp(h->serial, serial)) h->dead = 1;",
         "        if (!h->dead && h->kind == K_CDRP && h->type == 4 && !strcmp(h->serial, serial)) { h->dead = 1; n++; }")]),
    21: ("T4: readiness ignores the BLM's initialised byte", ["L0"], [
        ("         : !g_acm || g_acm[WAA_ACM_INITIALISED] != 1 ? \"blm-init\"", "         : 0 ? \"blm-init\"")]),
}


class Stale(Exception):
    pass


def apply(source, mutation):
    """Return the mutated text of waa_shim.c; raise Stale if a pair does not match exactly once."""
    _, _, pairs = MUTATIONS[mutation]
    for old, new in pairs:
        n = source.count(old)
        if n != 1:
            raise Stale(f"mutation {mutation}: pattern matches {n} times: {old[:80]!r}")
        source = source.replace(old, new)
    return source
