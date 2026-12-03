#define _GNU_SOURCE
#include "md5.h"
#include "operation.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define RADIO "/data_persist/cmu-tune/radio"
#define MODULE "/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko"
#define CAND RADIO "/wl12xx-diag.ko"
#define IMAGE "ti-connectivity/wl128x-fw-4-sr.bin"
#define FW "/lib/firmware/" IMAGE
static const char *prefix = "";
static char *format(const char *spec, ...)
{
    char *s = NULL;
    va_list ap;
    va_start(ap, spec);
    int n = vasprintf(&s, spec, ap);
    va_end(ap);
    if (n < 0)
        _exit(1);
    return s;
}
/* All absolute names are literals or the two owner-PID names. */
static const char *path(const char *s)
{
#ifdef RADIO_TEST
    if (*s == '/')
        return format("%s%s", prefix, s);
#endif
    return s;
}
static int is_file(const char *s)
{
    struct stat st;
    return !stat(path(s), &st) && S_ISREG(st.st_mode);
}
static int is_dir(const char *s)
{
    struct stat st;
    return !stat(path(s), &st) && S_ISDIR(st.st_mode);
}
static int exists(const char *s)
{
    struct stat st;
    return !lstat(path(s), &st);
}
static int regular(const char *s)
{
    struct stat st;
    return !lstat(path(s), &st) && S_ISREG(st.st_mode);
}
static char *first_line(const char *s)
{
    FILE *f = fopen(path(s), "r");
    if (!f)
        return NULL;
    char *line = NULL;
    size_t size = 0;
    ssize_t n = getline(&line, &size, f);
    fclose(f);
    if (n <= 0 || line[n - 1] != '\n') {
        free(line);
        return NULL;
    }
    line[n - 1] = 0;
    return line;
}
long radio_now(void)
{
    FILE *f = fopen(path("/proc/uptime"), "r");
    if (!f)
        return -1;
    unsigned long sec, cs;
    char end;
    int ok = fscanf(f, "%lu.%2lu%c", &sec, &cs, &end) == 3 && end == ' ' && sec <= 2147482;
    fclose(f);
    return ok ? (long)(sec * 1000 + cs * 10) : -1;
}
static long span(long a, long b) { return a < 0 || b < a ? -1 : b - a > 999999 ? 999999 : b - a; }
static long times[6] = {-1, -1, -1, -1, -1, -1};
static char *ms(long n) { return n < 0 ? "-" : format("%ld", n); }
static int uuid(const char *s)
{
    return s && strlen(s) == 36 && s[8] == '-' && s[13] == '-' && s[18] == '-' && s[23] == '-';
}
struct record {
    char *boot, *ret, *stock, *cand, *fw, *bad;
    int out;
};
static int out_count = -1;
static int get_record(struct record *r, struct actor *a)
{
    if (!regular("state"))
        return -1;
    FILE *f = fopen("state", "r");
    if (!f)
        return -1;
    char *v[9] = {0};
    size_t count = 0;
    for (;;) {
        char *line = NULL;
        size_t cap = 0;
        ssize_t n = getline(&line, &cap, f);
        if (n <= 0 || line[n - 1] != '\n') {
            free(line);
            break;
        }
        if (count == 9 || memchr(line, 0, n)) {
            free(line);
            fclose(f);
            return -1;
        }
        line[n - 1] = 0;
        v[count++] = line;
        /* ash publishes the out field it has already parsed even when
         * a later line or checksum makes the record unreadable. */
        if (count == 3 && (!strcmp(v[0], "cmutune-radio 1") || !strcmp(v[0], "cmutune-radio 2")) &&
            !strncmp(v[1], "boot=", 5) && (!strcmp(v[1] + 5, "-") || uuid(v[1] + 5)) &&
            strlen(line) == 5 && !strncmp(line, "out=", 4) && strchr("012", line[4]))
            out_count = line[4] - '0';
    }
    int err = ferror(f);
    fclose(f);
    if (err || !count)
        return -1;
    int old = !strcmp(v[0], "cmutune-radio 1");
    if (old ? count != 7 : count != 9 || strcmp(v[0], "cmutune-radio 2"))
        return -1;
    const char *fields[] = {"boot=", "out=", "retired=", "stock=", "cand=", "fw=", "bad="};
    for (size_t i = 1; i < count; i++) {
        const char *key = i + 1 == count ? "sum=" : fields[i - 1];
        size_t n = strlen(key);
        if (strncmp(key, v[i], n))
            return -1;
        v[i] += n;
    }
    *r = (struct record){v[1], v[3], v[4], v[5], old ? "stock" : v[6], old ? "-" : v[7], 0};
    if ((strcmp(r->boot, "-") && !uuid(r->boot)) || strlen(v[2]) != 1 || !strchr("012", *v[2]) ||
        (strcmp(r->ret, "-") && strcmp(r->ret, "two-unconfirmed")) || strlen(r->stock) != 32 ||
        strlen(r->cand) != 32 || !*r->fw ||
        strspn(r->fw, "abcdefghijklmnopqrstuvwxyz") != strlen(r->fw))
        return -1;
    if (strcmp(r->bad, "-") &&
        (!*r->bad || *r->bad == ',' || r->bad[strlen(r->bad) - 1] == ',' || strstr(r->bad, ",,") ||
         strspn(r->bad, "abcdefghijklmnopqrstuvwxyz,") != strlen(r->bad)))
        return -1;
    out_count = *v[2] - '0';
    struct answer sum = perform(a, BODY_HASH, "state", old ? "6" : "8", "record-read-hash");
    if (sum.status || strcmp(sum.sum, v[count - 1]))
        return -1;
    r->out = *v[2] - '0';
    return 0;
}

static struct actor worker = ACTOR_INIT;
static char fw_sum[33];
static int stock_fw(void)
{
    if (is_file("/lib/firmware/updates/3.0.35/" IMAGE) || is_file("/lib/firmware/updates/" IMAGE) ||
        is_file("/lib/firmware/3.0.35/" IMAGE))
        return 0;
    char pin[33] = "033a38e798f903769f281f516d932c20";
    FILE *f = fopen(path(RADIO "/fw.pins"), "r");
    if (f) {
        char *line = NULL;
        size_t cap = 0, total = 0;
        while (getline(&line, &cap, f) >= 0) {
            char *save = NULL, *key = strtok_r(line, " \t\n", &save),
                 *val = strtok_r(NULL, " \t\n", &save);
            if (key && !strcmp(key, "stock") && val) {
                size_t n = strlen(val);
                if (total + n > 32) {
                    total = 33;
                    break;
                }
                memcpy(pin + total, val, n);
                total += n;
                pin[total] = 0;
            }
        }
        free(line);
        fclose(f);
        if (total > 32)
            return 0;
    }
    if (!fw_sum[0]) {
        struct answer x = perform(&worker, FILE_HASH, path(FW), "", "stock-image-hash");
        if (x.status)
            return 0;
        memcpy(fw_sum, x.sum, 33);
    }
    return !strcmp(pin, fw_sum);
}

static int report(const char *driver, const char *reason, int check_fw)
{
    const char *fw = check_fw && stock_fw() ? "stock" : "unknown";
    char *timing = "";
    for (size_t i = 0; i < 6; i++)
        if (times[i] >= 0) {
            timing = format(" ms=%s/%s/-/%s/%s/%s/-/%s", ms(times[0]), ms(times[1]), ms(times[2]),
                            ms(times[3]), ms(times[4]), ms(times[5]));
            break;
        }
    char *line = format("- radio_pick driver=%s reason=%s out=%s fw=%s%s\n", driver, reason,
                        out_count < 0 ? "-" : format("%d", out_count), fw, timing);
    int rc = perform(&worker, REPLY, "", line, "result-row").status;
    stop_actor(&worker);
    return rc || strcmp(driver, "diag") ? 1 : 0;
}

static int update(const char *dest, const struct record *r)
{
    char *tmp = format("%s.new", dest);
    if (exists(tmp) && unlink(tmp))
        return -1;
    char *body =
        format("cmutune-radio 2\nboot=%s\nout=%d\nretired=%s\nstock=%s\ncand=%s\nfw=%s\nbad=%s\n",
               r->boot, r->out, r->ret, r->stock, r->cand, r->fw, r->bad);
    if (perform(&worker, WRITE_BODY, tmp, body, "record-write").status)
        goto fail;
    struct answer sum = perform(&worker, FILE_HASH, tmp, "", "record-checksum");
    if (sum.status ||
        perform(&worker, APPEND_SUM, tmp, format("sum=%s\n", sum.sum), "record-checksum-write")
            .status ||
        perform(&worker, SYNC, tmp, "", "record-fsync").status ||
        perform(&worker, RENAME, tmp, dest, "record-rename").status)
        goto fail;
    return perform(&worker, SYNC, ".", "", "admission-fsync").status;
fail:
    unlink(tmp);
    return -1;
}

/* The existing operation process coordinates the handoff. Its endpoint
 * may die in fsync or insmod independently of both decision makers. */
int coordinate(const char *entry, pid_t selector, struct answer *reply)
{
    struct actor endpoint = ACTOR_INIT;
    long start = radio_now();
    int rc;
    if (perform(&endpoint, RENAME, "prepared", "initializing", "handoff-rename").status ||
        perform(&endpoint, SYNC, ".", "", "handoff-fsync").status || kill(selector, 0) ||
        !is_file(entry)) {
        reply->handoff_ms = span(start, radio_now());
        if (!unlink("initializing"))
            perform(&endpoint, SYNC, ".", "", "directory-fsync");
        rc = -1;
    } else {
        long begin = radio_now();
        reply->handoff_ms = span(start, begin);
        rc = perform(&endpoint, INSERT, path(CAND), "", "insmod").status;
        reply->insert_ms = span(begin, radio_now());
    }
    stop_actor(&endpoint);
    return rc;
}

static int pick(const char *owner)
{
    if (is_dir("/sys/module/wl12xx"))
        return report("existing", "loaded", 0);
    if (!is_file("/data_persist/mx5-aa-dr/guard/waa-on"))
        return report("stock", "wireless-off", 1);
    if (is_dir("/tmp/cmutune-radio-cfg") ? !is_file("/tmp/cmutune-radio-cfg/nvs")
                                         : !is_file("/config-mfg/wl1271-nvs.bin"))
        return report("stock", "calibration", 1);
    if (!exists(RADIO "/state"))
        return report("stock", "not-armed", 1);
    char *id = first_line("/proc/sys/kernel/random/boot_id");
    if (!uuid(id) || strspn(id, "0123456789abcdef-") != 36)
        return report("stock", "boot-id", 1);
    if (chdir(path(RADIO)))
        return report("stock", "not-armed", 1);
    if (exists("initializing"))
        return report("stock", "retired-init", 1);
    struct record r;
    if (get_record(&r, &worker))
        return report("stock", "state-unreadable", 1);
    out_count = r.out;
    if (strcmp(r.ret, "-"))
        return report("stock", format("retired-%s", r.ret), 1);
    if (!strcmp(r.boot, id))
        return report("stock", "repeat", 1);
    if (r.out && regular("confirm")) {
        char *c = first_line("confirm");
        if (c && !strcmp(c, format("boot=%s", r.boot)))
            r.out = 0;
    }
    out_count = r.out;
    if (r.out && strcmp(r.fw, "stock") && !strstr(format(",%s,", r.bad), format(",%s,", r.fw)))
        r.bad = !strcmp(r.bad, "-") ? r.fw : format("%s,%s", r.bad, r.fw);
    if (r.out >= 2) {
        r.ret = "two-unconfirmed";
        return report("stock", update("state", &r) ? "state-unwritable" : "retired-two-unconfirmed",
                      1);
    }
    if (!is_file(CAND))
        return report("stock", "no-candidate", 1);
    struct actor lane = ACTOR_INIT;
    long start = radio_now();
    issue(&lane, FILE_HASH, path(CAND), "", "diag-hash");
    struct answer stock = perform(&worker, FILE_HASH, path(MODULE), "", "stock-hash");
    times[0] = span(start, stock.status == -2 ? radio_now() : stock.finished);
    issue(&worker, FILE_HASH, path(FW), "", "stock-image-hash");
    struct answer cand = collect(&lane);
    times[1] = span(start, cand.status == -2 ? radio_now() : cand.finished);
    stop_actor(&lane);
    struct answer fw = collect(&worker);
    strcpy(fw_sum, fw.status ? "none" : fw.sum);
    start = radio_now();
    if (stock.status || strcmp(stock.sum, r.stock))
        return report("stock", "stock-mismatch", 1);
    if (cand.status || strcmp(cand.sum, r.cand))
        return report("stock", "candidate-mismatch", 1);
    out_count = ++r.out;
    r.boot = id;
    r.fw = "stock";
    int rc = update("prepared", &r);
    times[2] = span(start, radio_now());
    if (rc)
        return report("stock", "state-unwritable", 1);
    char *entry = format("/var/run/cmutune-radio-fw/enter.%s", owner);
    int fd = open(path(entry), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || close(fd))
        return report("stock", "state-unwritable", 1);
    struct answer x = perform(&worker, HANDOFF, entry, format("%ld", (long)getpid()), "");
    times[3] = x.handoff_ms;
    times[4] = x.insert_ms;
    if (!is_file("initializing"))
        return report("stock", "state-unwritable", 1);
    if (x.status) {
        if (x.status == -2 || is_dir("/sys/module/wl12xx"))
            return report("existing", "init-unavailable", 0);
    } else {
        char *state = first_line("/sys/module/wl12xx/initstate");
        if (!state || strcmp(state, "live"))
            return report("existing", "init-unavailable", 0);
    }
    start = radio_now();
    rc = perform(&worker, RENAME, "initializing", "state", "finish-rename").status ||
         perform(&worker, SYNC, ".", "", "directory-fsync").status;
    times[5] = span(start, radio_now());
    if (rc)
        return report("existing", "state-unwritable", 0);
    return x.status ? report("stock", "insert-failed", 1) : report("diag", "armed", 1);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "check-v1")) {
        struct md5 ctx;
        char result[33];
        md5_start(&ctx);
        md5_update(&ctx, "abc", 3);
        md5_finish(&ctx, result);
        return strcmp(result, "900150983cd24fb0d6963f7d28e17f72") != 0;
    }
    if (argc != 3 || strcmp(argv[1], "prepare") || !*argv[2] ||
        strspn(argv[2], "0123456789") != strlen(argv[2]))
        return 1;
    signal(SIGPIPE, SIG_IGN);
#ifdef RADIO_TEST
    prefix = getenv("CMUTUNE_ROOT");
    if (!prefix || !*prefix)
        return 1;
#else
    (void)prefix;
#endif
    return pick(argv[2]);
}
