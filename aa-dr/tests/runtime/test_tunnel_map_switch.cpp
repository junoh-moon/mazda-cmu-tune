// The owner marker tunnelmap-off (validation/TUNNEL_MAP_STEER_2026-11-14.md):
// the tunnel centreline steering is ON by default inside the BETA tunnel
// replacement; while the marker exists (any type) the worker loads no map and
// keeps the ordinary DR. Host test, no OEM code.
#include "runtime/tunnel_map_switch.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace R = mx5::runtime;

static void write_file(const std::string& path, const char* text, size_t n) {
    FILE* f = fopen(path.c_str(), "wb");
    assert(f);
    assert(fwrite(text, 1, n, f) == n);
    fclose(f);
}

int main(void) {
    char tmpl[] = "/tmp/mx5dr-tunnelmap-XXXXXX";
    assert(mkdtemp(tmpl));
    const std::string root = tmpl, path = root + "/tunnelmap-off";
    // No root, no marker: the constraint stays on (off_marker false).
    assert(!R::tunnel_map_off_marker(root.c_str()));
    // No root argument: fail closed towards OFF.
    assert(R::tunnel_map_off_marker(0));
    // Present as a regular file, empty file, dangling symlink or directory:
    // the constraint is off for this boot.
    write_file(path, "off\n", 4); assert(R::tunnel_map_off_marker(root.c_str()));
    write_file(path, "", 0);      assert(R::tunnel_map_off_marker(root.c_str()));
    unlink(path.c_str());
    assert(symlink((root + "/missing").c_str(), path.c_str()) == 0);
    assert(R::tunnel_map_off_marker(root.c_str()));
    unlink(path.c_str());
    assert(mkdir(path.c_str(), 0700) == 0);
    assert(R::tunnel_map_off_marker(root.c_str()));
    rmdir(path.c_str());
    assert(!R::tunnel_map_off_marker(root.c_str()));
    // A root that is not a directory: lstat fails with ENOTDIR, not ENOENT.
    write_file(root + "/file", "x", 1);
    assert(R::tunnel_map_off_marker((root + "/file").c_str()));
    // The low-speed gyro marker (validation/ENTRY_HEADING_LOWSPEED_GYRO_2026-11-14.md):
    // the same reader under its own name.
    assert(!strcmp(R::LOW_GYRO_OFF_NAME, "low-gyro-off"));
    assert(!R::owner_off_marker(root.c_str(), R::LOW_GYRO_OFF_NAME));
    write_file(root + "/low-gyro-off", "off\n", 4);
    assert(R::owner_off_marker(root.c_str(), R::LOW_GYRO_OFF_NAME) && !R::tunnel_map_off_marker(root.c_str()));
    unlink((root + "/low-gyro-off").c_str());
    assert(mkdir((root + "/low-gyro-off").c_str(), 0700) == 0);
    assert(R::owner_off_marker(root.c_str(), R::LOW_GYRO_OFF_NAME));
    rmdir((root + "/low-gyro-off").c_str());
    assert(R::owner_off_marker(0, R::LOW_GYRO_OFF_NAME) && R::owner_off_marker(root.c_str(), 0));
    // The GPS lag shift marker (validation/GPS_LAG_SHIFT_2026-12-11.md): the
    // same reader under its own name; anything but a definitely absent marker
    // leaves every position as before the shift.
    assert(!strcmp(R::GPS_LAG_OFF_NAME, "gpslag-off"));
    assert(!R::owner_off_marker(root.c_str(), R::GPS_LAG_OFF_NAME));
    write_file(root + "/gpslag-off", "", 0);
    assert(R::owner_off_marker(root.c_str(), R::GPS_LAG_OFF_NAME) && !R::tunnel_map_off_marker(root.c_str()) &&
           !R::owner_off_marker(root.c_str(), R::LOW_GYRO_OFF_NAME));
    unlink((root + "/gpslag-off").c_str());
    assert(mkdir((root + "/gpslag-off").c_str(), 0700) == 0);
    assert(R::owner_off_marker(root.c_str(), R::GPS_LAG_OFF_NAME));
    rmdir((root + "/gpslag-off").c_str());
    assert(R::owner_off_marker(0, R::GPS_LAG_OFF_NAME));
    // The wheel scale marker (validation/WHEEL_SCALE_2026-12-11.md): the same
    // reader under its own name; anything but a definitely absent marker
    // keeps the learner off (factor 1, no store write).
    assert(!strcmp(R::WHEEL_SCALE_OFF_NAME, "wheelscale-off"));
    assert(!R::owner_off_marker(root.c_str(), R::WHEEL_SCALE_OFF_NAME));
    write_file(root + "/wheelscale-off", "", 0);
    assert(R::owner_off_marker(root.c_str(), R::WHEEL_SCALE_OFF_NAME) && !R::tunnel_map_off_marker(root.c_str()) &&
           !R::owner_off_marker(root.c_str(), R::GPS_LAG_OFF_NAME) &&
           !R::owner_off_marker(root.c_str(), R::LOW_GYRO_OFF_NAME));
    unlink((root + "/wheelscale-off").c_str());
    assert(mkdir((root + "/wheelscale-off").c_str(), 0700) == 0);
    assert(R::owner_off_marker(root.c_str(), R::WHEEL_SCALE_OFF_NAME));
    rmdir((root + "/wheelscale-off").c_str());
    assert(!R::owner_off_marker(root.c_str(), R::WHEEL_SCALE_OFF_NAME));
    // Unreadable marker state: a root that is not a directory, or none.
    assert(R::owner_off_marker((root + "/file").c_str(), R::WHEEL_SCALE_OFF_NAME));
    assert(R::owner_off_marker(0, R::WHEEL_SCALE_OFF_NAME));
    // The FM hold marker (validation/FM_HOLD_2026-12-12.md): the same reader under
    // its own name; anything but a definitely absent marker leaves the stock AA
    // service's code as it was loaded.
    assert(!strcmp(R::FM_HOLD_OFF_NAME, "fmhold-off"));
    assert(!R::owner_off_marker(root.c_str(), R::FM_HOLD_OFF_NAME));
    write_file(root + "/fmhold-off", "", 0);
    assert(R::owner_off_marker(root.c_str(), R::FM_HOLD_OFF_NAME) && !R::owner_off_marker(root.c_str(), R::GPS_LAG_OFF_NAME));
    unlink((root + "/fmhold-off").c_str());
    assert(symlink((root + "/missing").c_str(), (root + "/fmhold-off").c_str()) == 0);
    assert(R::owner_off_marker(root.c_str(), R::FM_HOLD_OFF_NAME));
    unlink((root + "/fmhold-off").c_str());
    assert(R::owner_off_marker(0, R::FM_HOLD_OFF_NAME) && R::owner_off_marker((root + "/file").c_str(), R::FM_HOLD_OFF_NAME));
    // Cleanup.
    unlink((root + "/file").c_str());
    rmdir(root.c_str());
    printf("test_tunnel_map_switch ok\n");
    return 0;
}
