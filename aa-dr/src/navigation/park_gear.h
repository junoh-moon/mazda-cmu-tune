#ifndef MX5_NAVIGATION_PARK_GEAR_H
#define MX5_NAVIGATION_PARK_GEAR_H
#include <stdint.h>
namespace mx5 { namespace navigation {
// Both local processes use the same ABI. Source 0 loses the owner, 1 is the
// cached getter and 2 is a notification from the current unique owner.
struct ParkGear { uint64_t ns; uint32_t generation; uint16_t source, value; };
static_assert(sizeof(ParkGear)==16,"park gear packet");
} }
#endif
