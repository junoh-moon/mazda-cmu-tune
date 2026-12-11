#ifndef MX5_ADAPTER_FM_HOLD_H
#define MX5_ADAPTER_FM_HOLD_H
// FM hold (validation/FM_HOLD_2026-12-12.md). Stock NA 74.00.324A: the driver pauses Android Auto
// music, a guidance voice plays and ends, and the stock AA service (blmjciaapa.so AudioManager)
// then reports "audio focus lost" to the car, which switches the source to FM. These 20 code
// words, written into the loaded library at cold start (v74_install.cpp), keep that report back
// in exactly that case: a one-byte flag at AudioManager+0xbd (alignment padding the stock code
// never reads or writes) is set when the car was told that Android Auto holds the focus
// (0xab860), cleared when the phone asks for the focus again (0xa738c), and the report after a
// released focus is sent only while the flag is 1 (0xa751c). The three routines live in the
// level-6 debug log block 0xa7280..0xa72ec, which the first word now branches over.
//
// The file on disk is never changed: the wireless shim and its daemon pin its SHA-256.
// tests/adapter/fm_hold_words.py reads this table (one row per line, in this form).
#include <stdint.h>

namespace mx5 { namespace adapter { namespace fm_hold {
struct Word { uint32_t offset, stock, patched; };
const Word kWords[]={
    {0xa7280,0xe3a00006,0xea00001a}, // b 0xa72f0: over the debug log block
    {0xa7284,0xebfeaa6e,0xe5d030bd}, // report only if flagged: ldrb r3,[r0,#0xbd]
    {0xa7288,0xe1a03000,0xe3530000}, //   cmp r3,#0
    {0xa728c,0xe3530000,0x1a0010ff}, //   bne 0xab690 (NotifyAudioFocusStatus, tail call)
    {0xa7290,0x03a03000,0xe12fff1e}, //   bx lr
    {0xa7294,0x13a03001,0xe5832014}, // set the flag: str r2,[r3,#20] (the displaced stock store)
    {0xa7298,0xe20330ff,0xe593101c}, //   ldr r1,[r3,#28]
    {0xa729c,0xe3530000,0xe2411b02}, //   sub r1,r1,#0x800
    {0xa72a0,0x0a000012,0xe2411001}, //   sub r1,r1,#1
    {0xa72a4,0xe59f3528,0xe3510001}, //   cmp r1,#1
    {0xa72a8,0xe08f3003,0x93a01001}, //   movls r1,#1 (the car was told 0x801 or 0x802)
    {0xa72ac,0xe58d3000,0x83a01000}, //   movhi r1,#0
    {0xa72b0,0xe59f3520,0xe5c310bd}, //   strb r1,[r3,#0xbd]
    {0xa72b4,0xe58d3004,0xe12fff1e}, //   bx lr
    {0xa72b8,0xe59f351c,0xe3a02000}, // clear the flag: mov r2,#0
    {0xa72bc,0xe08f3003,0xe5c320bd}, //   strb r2,[r3,#0xbd]
    {0xa72c0,0xe58d3008,0xea0000fb}, //   b 0xa76b4 (the displaced stock branch)
    {0xa738c,0xea0000c8,0xeaffffc9}, // the phone asks for the focus: b 0xa72b8 (clear)
    {0xa751c,0xeb00105b,0xebffff58}, // the phone released the focus: bl 0xa7284 instead of bl Notify
    {0xab860,0xe5832014,0xebffee8b}, // the car was told a focus state: bl 0xa7294 (set)
};
enum { WORD_COUNT=sizeof kWords/sizeof kWords[0] };
} } }
#endif
