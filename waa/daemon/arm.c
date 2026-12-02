/* Wait for this boot's Wi-Fi setup before launching the AP. */
#include "daemon.h"
#include "arm.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>

static int pending;

static int selector_report_ready(const char *boot)
{
    /* The report includes optional path and CPU measurements. Keep room for
       earlier tagged reports. Timing fields do not participate in readiness. */
    char line[256];
    if (read_text(setting("WAA_RADIO_PICK", "/tmp/cmutune-radio"), line, sizeof line) <= 0)
        return 0;
    line[strcspn(line, "\n")] = 0;
    const char *tag = strstr(line, " boot=");
    if (tag && (strcspn(tag + 6, " ") != 36 || strncmp(tag + 6, boot, 36)))
        return 0;
    /* Stock init_cmu mounts a fresh /tmp tmpfs. The packaged selector's
       untagged report therefore belongs to this Linux boot. */
    return !strncmp(line, "radio_pick ", 11);
}

int wifi_boot_available(const char *boot)
{
    const char *dir = setting("WAA_RADIO_DIR", "/data_persist/cmu-tune/radio");
    return (access(dir, F_OK) && errno == ENOENT) ||
           selector_report_ready(boot) || !access(setting("WAA_WIFI_READY", "/var/run/start_wifi_ready"), F_OK);
}

int wifi_boot_pending(void)
{
    return pending;
}

int wifi_boot_send(const char *boot, int fd, enum wifi_boot_action action)
{
    int wait = action == WIFI_BOOT_CHECK && !wifi_boot_available(boot);
    if (action == WIFI_BOOT_TIMEOUT)
        note("radio_arm_selector_timeout fw=unknown");
    return write(fd, &wait, sizeof wait) == sizeof wait ? 0 : -1;
}

int wifi_boot_take(int *fd)
{
    if (*fd < 0)
        return 0;
    int wait;
    ssize_t n = read(*fd, &wait, sizeof wait);
    close(*fd);
    *fd = -1;
    if (n != sizeof wait)
        return -1;
    pending = wait;
    return 0;
}
