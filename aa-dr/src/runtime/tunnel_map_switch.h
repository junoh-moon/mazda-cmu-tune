#ifndef MX5_RUNTIME_TUNNEL_MAP_SWITCH_H
#define MX5_RUNTIME_TUNNEL_MAP_SWITCH_H
// Owner off switch of the tunnel centreline steering
// (validation/TUNNEL_MAP_STEER_2026-11-14.md). Marker <root>/tunnelmap-off:
// present (any type, or an unreadable state) means no map is loaded while the
// marker exists, leaving the ordinary BETA tunnel replacement. Read once at
// worker start, like acc-cap-off.
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

namespace mx5 { namespace runtime {

static const char TUNNEL_MAP_OFF_NAME[]="tunnelmap-off";
// The same convention for the low-speed gyro
// (validation/ENTRY_HEADING_LOWSPEED_GYRO_2026-11-14.md): present = the 1.0.9
// outage heading (front wheels also in tight turns).
static const char LOW_GYRO_OFF_NAME[]="low-gyro-off";
// The same convention for the GPS lag shift
// (validation/GPS_LAG_SHIFT_2026-12-11.md): present = every position leaves
// as before the shift (the stock coordinates, the BETA estimate unadvanced).
static const char GPS_LAG_OFF_NAME[]="gpslag-off";
// The same convention for the wheel distance scale learner
// (validation/WHEEL_SCALE_2026-12-11.md): present = factor 1 as before the
// learner, no wheel_scale row and no write of logs/wheel-scale.v1.
static const char WHEEL_SCALE_OFF_NAME[]="wheelscale-off";
// The same convention for the FM hold (validation/FM_HOLD_2026-12-12.md), read
// once before the cold installation: present = the stock AA service's code is
// left as loaded (after a paused guidance voice the car switches to FM again).
static const char FM_HOLD_OFF_NAME[]="fmhold-off";

// Fail closed towards the earlier behaviour: anything except a definitely
// absent marker is present.
inline bool owner_off_marker(const char* root,const char* name) {
    char path[512];
    const int n=root&&name?snprintf(path,sizeof path,"%s/%s",root,name):-1;
    if(n<=0||size_t(n)>=sizeof path)return true;
    struct stat st;
    errno=0;
    if(lstat(path,&st)==0)return true;
    const int failed=errno;
    return failed!=ENOENT;
}
inline bool tunnel_map_off_marker(const char* root) { return owner_off_marker(root,TUNNEL_MAP_OFF_NAME); }

} }
#endif
