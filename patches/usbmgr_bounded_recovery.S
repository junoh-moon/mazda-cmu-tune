@ Bounded root-hub recovery for svcjciusbmgr.so (NA 74.00.324A, md5 413a2569...): replacement for
@ the tail of CUsbMgrUSBLogicalDeviceHubRoot::Ping from 0x9ec88 (up to 65 words, to 0x9ed8b), plus the
@ routine "dirty" the healthy path jumps to. Item usbquiet (patches/usbmgr_bounded_recovery.py assembles
@ it with the m3 toolchain and checks the result against its recipe rows; tests/usbquiet_test.py).
@ this = [fp,#-0x90] (kept in r4 here), result = [fp,#-0x94], root device = [fp,#-0x10]
@ C = this+0x7c (countdown, N=5 at +0x88), B = this+0x94 (attempts left, N=3 at +0xa0)
        .syntax unified
        .arm
        .text
        .global _start
_start:                                 @ 0x9ec88, r0 = &C (stock 0x9ec7c..0x9ec84 unchanged)
        bl      RD_IsEmpty              @ C empty = recovery of this root hub is stopped
        cmp     r0, #0
        bne     EXIT                    @ stopped: nothing at all (result stays 0)
        ldr     r4, [fp, #-0x90]
        add     r0, r4, #0x7c
        bl      RD_Pop                  @ stock: one step of the countdown
        add     r0, r4, #0x7c
        bl      RD_IsEmpty
        cmp     r0, #0
        beq     EXIT                    @ stock: countdown still running
        bl      PROC_GetInstance        @ Singleton<CUsbMgrProc>
        bl      PROC_GetUsbManager      @ +4
        ldrb    r3, [r0, #0x28c]        @ health manager (+0x1b8) recovery mode (+0xd4)
        cmp     r3, #0
        beq     trig                    @ recovery mode off: stock would queue nothing, no attempt is counted
        ldr     r0, [fp, #-0x10]
        bl      DEV_GetBus
        cmp     r0, #1
        beq     trig                    @ bus 1 (the sockets): stock for ever, never counted, never stopped
        add     r0, r4, #0x94
        bl      RD_IsEmpty              @ any attempt left?
        cmp     r0, #0
        bne     stop
        add     r0, r4, #0x94
        bl      RD_Pop                  @ one attempt consumed
trig:   ldr     r3, [fp, #-0x94]
        mov     r2, #1
        str     r2, [r3]                @ stock: *result = 1 (-> OnDeviceRecover in the caller)
        add     r0, r4, #0x7c
        bl      RD_Init                 @ countdown refilled; B is NOT refilled (stock refilled both)
        b       CONT                    @ stock continues: SetState(0x20), OnErrorStatusNotify
stop:                                   @ countdown ran out with no attempt left: say so once, C stays empty
        mov     r0, #5
        bl      LOG_Acceptable
        cmp     r0, #0
        beq     EXIT
        ldr     r0, [fp, #-0x10]
        bl      DEV_ToStringShort
        str     r0, [sp, #0xc]
        ldr     r3, [r4, #0xa0]         @ B.N = the number of attempts that were allowed (3)
        str     r3, [sp, #0x10]
        ldr     r3, _start + (0x9ef30 - 0x9ec88)
a_func: add     r3, pc, r3
        str     r3, [sp]
        mov     r3, #0x2e4              @ source line of the statement this replaces (740)
        str     r3, [sp, #4]
        ldr     r3, _start + (0x9ef34 - 0x9ec88)
a_fmt:  add     r3, pc, r3
        str     r3, [sp, #8]
        mov     r0, #5
        ldr     r1, _start + (0x9ef1c - 0x9ec88)
        ldr     r2, _start + (0x9ef38 - 0x9ec88)
a_tag:  add     r2, pc, r2
        ldr     r3, _start + (0x9ef3c - 0x9ec88)
a_file: add     r3, pc, r3
        bl      LOG_Write
        b       EXIT
dirty:                                  @ healthy path: 0x9edf4 bl Size(&C); 0x9edf8 ldr r4,[fp,#-0x90];
                                        @ 0x9edfc ldr r2,[r4,#0x88]; 0x9ee00 b dirty
        cmp     r0, r2
        bne     DIRTY_YES               @ countdown not full (stock IsDirty) or empty (stopped)
        add     r0, r4, #0x94
        bl      RD_Size
        ldr     r2, [r4, #0xa0]
        cmp     r0, r2
        bne     DIRTY_YES               @ an attempt was used
        b       DIRTY_NO
        .global a_func, a_fmt, a_tag, a_file, dirty, stop, trig
