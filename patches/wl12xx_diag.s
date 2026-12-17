@ The diagnostic copy of the car's Wi-Fi driver (item radio; patches/wl12xx_diag.py places this code
@ at the end of the stock wl12xx.ko's .text and hooks it in). ARM, GNU as (the pinned toolchain).
@ Every hook runs where the stock code already holds the driver mutex (wl+56), and returns to the
@ stock instruction after the one it displaced; the stock path's state, calls and bus traffic stay
@ as they were (tests/wl12xx_diag_test.py runs stock and copy side by side).
@
@ Private tail: the driver's private area grows by 3392 bytes (wl+3312; .devinit puts in the plan):
@   +0   status serial (one per AP status snapshot)   +4  jiffies of the latest snapshot
@   +8   epoch (snapshots delivered)
@   +12  interval: completions, +16/+20 completion value sum lo/hi, +24 its max, +28 invalid,
@        +32 attempts (failed ACKs), +36 the max's status|attempts<<8, +40..+79 ten status buckets
@        (0..8 and other)
@   +80  jiffies at allocation, one per TX id (16)
@   +144 host residence sum lo/hi, +152 max, +156 the max's status|attempts<<8
@   +160 airtime sum lo/hi, +168 max, +172 the longest frame's rate word
@   +176 pending snapshot flag, +180..+1851 pending 1672-byte record
@   +1852 sole AP station mask, +1856..+3391 thirty-two 64-tick history bins
@ Read-only debugfs node ieee80211/<phy>/wl12xx/txdiag_v2: 132, 1672 or 1740 bytes, once per open.
.syntax unified
.arm
.text
.balign 4

@ TX completion (stock .text 0xcb9c, r3 = result record - 8, r4 = wl, r5 = skb): fold the
@ result into the interval and the host residence of its TX id.
fold:
    add r8, r5, #24                @ the displaced stock instruction
    add ip, r4, #3312
    ldr r0, [r3,#12]
    ldrb r1, [r3,#9]
    ldrb r2, [r3,#21]
    push {r3,r5}
    ldrh r5,[r3,#10]
    ldr r3,[ip,#160]
    adds r3,r3,r5
    str r3,[ip,#160]
    ldrcs r3,[ip,#164]
    addcs r3,r3,#1
    strcs r3,[ip,#164]
    ldr r3,[ip,#168]
    cmp r5,r3
    strhi r5,[ip,#168]
    ldr r3,[sp]
    ldrb r3,[r3,#8]
    add r5,ip,#80
    ldr r3,[r5,r3,lsl #2]
    ldr r5,jiffies_ptr
    ldr r5,[r5]
    sub r5,r5,r3
    ldr r3,[ip,#144]
    adds r3,r3,r5
    str r3,[ip,#144]
    ldrcs r3,[ip,#148]
    addcs r3,r3,#1
    strcs r3,[ip,#148]
    ldr r3,[ip,#152]
    cmp r5,r3
    strhs r5,[ip,#152]
    orrhs r3,r1,r2,lsl #8
    strhs r3,[ip,#156]
    ldrhs r3,[sp]
    ldrhhs r3,[r3,#10]
    strhs r3,[ip,#172]
    ldr r3, [ip,#12]
    add r3,r3,#1
    str r3,[ip,#12]
    ldr r3,[ip,#32]
    add r3,r3,r2
    str r3,[ip,#32]
    cmp r0,#0
    bmi invalid
    ldr r3,[ip,#16]
    adds r3,r3,r0
    str r3,[ip,#16]
    ldrcs r3,[ip,#20]
    addcs r3,r3,#1
    strcs r3,[ip,#20]
    ldr r3,[ip,#24]
    cmp r0,r3
    strhs r0,[ip,#24]
    orrhs r3,r1,r2,lsl #8
    strhs r3,[ip,#36]
    b bucket
invalid:
    ldr r3,[ip,#28]
    add r3,r3,#1
    str r3,[ip,#28]
bucket:
    cmp r1,#8
    movhi r1,#9
    add r3,ip,r1,lsl #2
    ldr r5,[r3,#40]
    add r5,r5,#1
    str r5,[r3,#40]
    pop {r3,r5}
    @ Stock already checked id, skb and dummy. Its success path at +0xcbb4
    @ sets IEEE80211_TX_STAT_ACK only if TX_CTL_NO_ACK (bit 2) is clear.
    ldr r0,[r5,#24]
    tst r0,#4
    bne fold_done
    ldr r0,[r5,#0xa8]              @ skb->data still starts with the 16-byte TX descriptor
    ldrb r0,[r0,#14]               @ HLID written by stock at +0xd894
    mov r1,#1
    mov r1,r1,lsl r0
    ldr r0,[ip,#1852]
    cmp r1,#0
    beq fold_done
    cmp r1,r0
    bne fold_done
    push {r3,lr}
    ldr r0,jiffies_ptr
    ldr r0,[r0]
    bl history_bin
    ldr r3,[sp]
    ldrb r2,[r3,#9]                @ severity: 3 retry exhaustion, 2 other failure, 1 success
    @ Consecutive peer results with status 3 and ten failed ACKs, within
    @ one tick. The private PS word holds PS in bit 0, tick in 1..6,
    @ run in byte 1, peak (count << 8 | latest tick) in the top half.
    cmp r2,#3
    ldrbeq ip,[r3,#21]
    cmpeq ip,#10
    bne run_clear
    ldrb ip,[r1,#24]
    and lr,r0,#63
    cmp lr,ip,lsr #1
    ldrbeq r3,[r1,#25]
    movne r3,#0
    cmp r3,#255
    addlo r3,r3,#1
    strb r3,[r1,#25]
    and ip,ip,#1
    orr ip,ip,lr,lsl #1
    strb ip,[r1,#24]
    orr ip,lr,r3,lsl #8
    ldrh r3,[r1,#26]
    cmp ip,r3
    strhhi ip,[r1,#26]
    b history_failure
run_clear:
    mov ip,#0
    strb ip,[r1,#25]
    cmp r2,#0
    bne history_failure
    and r3,r0,#32
    add r3,r1,r3,lsr #3
    and r2,r0,#31
    mov ip,#1
    ldr lr,[r3,#4]
    orr lr,lr,ip,lsl r2
    str lr,[r3,#4]
    mov r2,#0
    mov ip,#1
    b history_result
history_failure:
    cmp r2,#3
    moveq ip,#3
    movne ip,#2
history_result:
    ldr r3,[sp]
    ldrb r3,[r3,#21]
    and r0,r0,#63
    orr r0,r0,r2,lsl #8
    orr r0,r0,r3,lsl #16
    orr r0,r0,ip,lsl #24
    ldr r2,[r1,#12]
    cmp r0,r2
    strhi r0,[r1,#12]
    mov r2,r0,lsr #16
    cmp r2,#0x100                   @ clean success already represented by the tick bitmap
    beq history_finish
    add r3,r1,#32
    add lr,r1,#48
history_detail:
    ldr r2,[r3]
    cmp r2,#0
    beq history_put
    eor ip,r2,r0
    tst ip,#63                      @ several completions on one tick: keep the worst
    beq history_same_tick
    add r3,r3,#4
    cmp r3,lr
    blo history_detail
    b history_finish                @ full: bin maximum still covers the complete bin
history_same_tick:
    cmp r2,r0
    bhs history_finish
history_put:
    str r0,[r3]
history_finish:
    pop {r3,lr}
fold_done:
    b stock_fold_return

@ TX id allocation (stock .text 0xd65c, r4 = wl, r3 = slot, r5 = skb, r7 = id): stamp jiffies per id.
submit:
    str r5,[r4,r3,lsl #2]          @ the displaced stock instruction
    ldr ip,jiffies_ptr
    ldr ip,[ip]
    add r3,r4,#3312
    add r3,r3,#80
    str ip,[r3,r7,lsl #2]
    b stock_submit_return

@ AP status snapshot (stock .text 0x3aac, r4 = wl): status serial and its time, so an unchanged
@ power-save bitmap can still be told fresh.
stamp:
    add ip,r4,#3312
    ldr r3,[ip]
    add r3,r3,#1
    str r3,[ip]
    ldr r3,jiffies_ptr
    ldr r3,[r3]
    str r3,[ip,#4]
    add r8,r7,#28                  @ AP station_hlid_map; stock iterates its 12 bits next
    push {r0-r2,lr}
    ldr r1,[r8]
    sub r2,r1,#1
    tst r1,r2
    movne r1,#0                    @ ambiguous peer
    str r1,[ip,#1852]
    cmp r1,#0
    beq stamp_done
    push {r4-r8,lr}
    mov r0,r3
    mov r6,r1
    bl history_bin
    @ Keep the latest status, including a fresh observation of an unchanged PS bit.
    @ Coalesce same-tick reads: peer ages have 10 ms resolution.
    ldr r3,[r4,#0xc68]
    tst r3,r6
    movne r7,#1
    moveq r7,#0
    add ip,r4,#3312
    ldr r3,[ip]
    str r3,[r1,#16]
    ldr r2,[r1,#20]
    cmp r2,r0
    bne stamp_store
    cmp r2,#0
    beq stamp_store
    ldrb r3,[r1,#24]
    and r3,r3,#1
    cmp r3,r7
    beq stamp_pop
stamp_store:
    str r0,[r1,#20]
    ldrb r3,[r1,#24]
    bic r3,r3,#1
    orr r3,r3,r7
    strb r3,[r1,#24]
    add r2,r4,#0x1a8
    ldr r5,[r4,#0x1f8]
    add ip,ip,#80
    mov r7,#0
    mvn r8,#0                      @ -1: no outstanding peer frame
stamp_oldest:
    ldr r3,[r2,r7,lsl #2]
    cmp r3,#0
    cmpne r3,r5
    beq stamp_next
    ldr r3,[r3,#0xa8]
    ldrb r3,[r3,#14]
    mov r4,#1
    mov r4,r4,lsl r3
    cmp r4,r6
    bne stamp_next
    ldr r3,[ip,r7,lsl #2]
    sub r3,r0,r3
    cmn r8,#1
    moveq r8,r3
    cmp r8,r3
    movlo r8,r3
stamp_next:
    add r7,r7,#1
    cmp r7,#16
    blo stamp_oldest
    str r8,[r1,#28]
stamp_pop:
    pop {r4-r8,lr}
stamp_done:
    pop {r0-r2,lr}
    b stock_stamp_return

@ r4=wl, r0=jiffies. Return r1=bin. A nonzero tag identifies its epoch
@ across both slot reuse and jiffies rollover. All callers hold the mutex.
history_bin:
    mov r2,r0,lsr #6
    and r1,r2,#31
    add ip,r4,#3312
    add ip,ip,#1856
    add r1,r1,r1,lsl #1
    add r1,ip,r1,lsl #4    @ 48 bytes per bin
    add r2,r2,#1
    ldr ip,[r1]
    cmp ip,r2
    bxeq lr
    str r2,[r1]
    mov r2,#0
    str r2,[r1,#4]
    str r2,[r1,#8]
    str r2,[r1,#12]
    str r2,[r1,#16]
    str r2,[r1,#20]
    str r2,[r1,#24]
    str r2,[r1,#28]
    str r2,[r1,#32]
    str r2,[r1,#36]
    str r2,[r1,#40]
    str r2,[r1,#44]
    bx lr

@ debugfs setup (stock .text 0x1a1ac, r5 = wl, r6 = the driver's debugfs directory): one more
@ read-only file; its failure is ignored (the stock init still succeeds).
register_diag:
    adr r0,node_name
    mov r1,#256                    @ 0400
    mov r2,r6
    mov r3,r5
    adr r4,ops
    str r4,[sp]
    bl debugfs_create_file
    mov r4,#0
    b stock_init_return

@ read(file, user, length, offset): one complete legacy or extended record per open (offset 0 only), taken
@ and rotated under the driver mutex. A failed user copy leaves that snapshot pending while
@ completions accumulate in the new interval. Short buffer: -EMSGSIZE, nothing lost.
@ Record (little-endian words): magic "WTR2", the AP power-save bitmap (wl+0xc68), now (jiffies),
@ features|witness (bits 0-1 as before, bit 2 AP hold, bit 3 PS eligibility; 0x100 the cached firmware is stock, 0x200
@ the comparator image), the private tail's first 80 bytes, residence sum lo/hi/max/max's status,
@ the oldest outstanding TX id's age (jiffies), airtime sum lo/hi/max, the longest frame's rate.
reader:
    push {r4-r10,lr}
    sub sp,sp,#1760
    mov r8,r1
    mov r9,r2
    mov r10,r3
    ldr r4,[r0,#128]
    ldr r0,[r3]
    ldr r1,[r3,#4]
    orrs r0,r0,r1
    movne r0,#0
    bne finish
    cmp r9,#132
    mvnlo r0,#89                   @ -EMSGSIZE
    blo finish
    add r5,r4,#56
    add r6,r4,#3312
    mov r0,r5
    bl mutex_lock
    ldr r0,[r6,#176]
    cmp r0,#0
    beq take_snapshot
    add r0,r6,#180
    add r1,sp,#8
    bl copy_snapshot
    b to_user
take_snapshot:
    add r3,sp,#8
    ldr r1,magic
    str r1,[r3]
    ldr r1,[r4,#0xc68]
    str r1,[r3,#4]
    ldr r1,jiffies_ptr
    ldr r1,[r1]
    str r1,[r3,#8]
    push {r3,lr}
    mov r0,r4
    adr lr,reader_cache_done
    b cache_id
reader_cache_done:
    orr r1,r0,#15
    pop {r3,lr}
    str r1,[r3,#12]
    add r2,r3,#16
    mov r0,#0
copy_record:
    ldr r1,[r6,r0]
    str r1,[r2,r0]
    add r0,r0,#4
    cmp r0,#80
    blo copy_record
    add r0,r6,#144
    ldm r0,{r1,r2,r4,r7}
    add r0,sp,#104
    stm r0,{r1,r2,r4,r7}
    sub r4,r5,#56
    ldr r2,[sp,#16]
    ldr r7,[r4,#0x1f8]             @ the dummy packet: not a frame
    add r0,r4,#0x1a8               @ tx_frames[16]
    add r1,r6,#80
    mov ip,#0
    mov r4,#0
oldest:
    ldr r3,[r0,r4,lsl #2]
    cmp r3,#0
    cmpne r3,r7
    beq next_id
    ldr r3,[r1,r4,lsl #2]
    sub r3,r2,r3
    cmp r3,ip
    movhi ip,r3
next_id:
    add r4,r4,#1
    cmp r4,#16
    blo oldest
    str ip,[sp,#120]
    add r0,r6,#160
    ldm r0,{r1,r2,r4,r7}
    add r0,sp,#124
    stm r0,{r1,r2,r4,r7}
    ldr r0,history_magic
    str r0,[sp,#140]
    add r0,r6,#1856
    add r1,sp,#144
    mov r2,#384
    bl snapshot_word
    add r0,sp,#8
    add r1,r6,#180
    bl copy_snapshot
    mov r0,#1
    str r0,[r6,#176]
    mov r1,#0
    mov r2,#12
clear_interval:
    str r1,[r6,r2]
    add r2,r2,#4
    cmp r2,#80
    blo clear_interval
    str r1,[r6,#144]
    str r1,[r6,#148]
    str r1,[r6,#152]
    str r1,[r6,#156]
    str r1,[r6,#160]
    str r1,[r6,#164]
    str r1,[r6,#168]
    str r1,[r6,#172]
to_user:
    mov r0,r5
    bl mutex_unlock
    @ Split out the peaks only on the outgoing copy. A failed read leaves
    @ a single pending record for either reader, including the old PS bit.
    add r0,sp,#1680
    ldr r2,run_magic
    str r2,[r0],#4
    add r1,sp,#168
    mov ip,#32
copy_runs:
    ldr r2,[r1]
    mov r3,r2,lsr #16
    strh r3,[r0],#2
    and r2,r2,#1
    str r2,[r1],#48
    subs ip,ip,#1
    bne copy_runs
    add r3,sp,#8
    movw r7,#1740
    cmp r9,r7
    movwlo r7,#1672
    cmp r9,r7
    movlo r7,#132
    str r7,[sp]
    mov r0,r8
    mov r1,r9
    mov r2,r10
    bl simple_read_from_buffer
    cmp r0,r7
    bne finish
    mov r7,r0
    mov r0,r5
    bl mutex_lock
    ldr r0,[r6,#8]
    ldr r1,[sp,#32]              @ epoch in the copied snapshot
    cmp r0,r1
    bne unlock                   @ a concurrent reader already delivered this snapshot
    add r0,r0,#1
    str r0,[r6,#8]
    mov r1,#0
    str r1,[r6,#176]
unlock:
    mov r0,r5
    bl mutex_unlock
    mov r0,r7
finish:
    add sp,sp,#1760
    pop {r4-r10,pc}

@ r0 = source, r1 = destination. Both are private or on the kernel stack.
copy_snapshot:
    movw r2,#418
snapshot_word:
    ldr r3,[r0],#4
    str r3,[r1],#4
    subs r2,r2,#1
    bne snapshot_word
    bx lr
.balign 4
jiffies_ptr: .word jiffies
magic: .ascii "WTR2"
history_magic: .ascii "WSH1"
run_magic: .ascii "WSR1"
node_name: .asciz "txdiag_v2"
.balign 4
ops:                               @ struct file_operations of 3.0: owner, llseek, read, ..., open
    .word __this_module,0,reader
    .space 32
    .word wl1271_open_file_generic
    .space 56

@ End of ADD_PEER (stock .text 0xa498, r4 = the 24-byte command, r5 = its status): on success one
@ kernel line with what the phone negotiated: HLID, AID, the four access-category bytes (BE, BK,
@ VI, VO), max service period, WME. Numbers only.
peer_success:
    cmp r5,#0
    bne peer_done
    push {r0-r3,ip,lr}
    sub sp,sp,#8
    ldrb r0,[r4,#0x15]
    str r0,[sp]
    ldrb r0,[r4,#0x16]
    str r0,[sp,#4]
    adr r0,peer_format
    ldrb r1,[r4,#10]
    ldrb r2,[r4,#11]
    ldr r3,[r4,#12]
    bl printk
    add sp,sp,#8
    pop {r0-r3,ip,lr}
peer_done:
    mov r0,r4                      @ the displaced stock instruction
    b stock_peer_return
peer_format:
    .asciz "waa_peer hlid=%u aid=%u ac_bytes=%08x sp=%u wmm=%u\n"
    .balign 4

@ The testmode interrogate call (stock .text 0x1bc1c, a BL to wl1271_cmd_interrogate(wl, id, buf,
@ len), mutex held, chip awake): ordinary ACX ids go to the stock function; selectors 0xf0-0xfa read
@ one fixed firmware field with CMD_READ_MEMORY (10) into the driver's own 0x240-byte
@ buffer. The caller cannot name an address, a length or data. Only while the cached firmware is
@ an admitted image; anything else: -EOPNOTSUPP before any bus access.
fixed_row:
    cmp     r1, #0xf0
    blo     wl1271_cmd_interrogate
    cmp     r1, #0xfa
    bhi     wl1271_cmd_interrogate
    sub     r1, r1, #0xf0
    cmp     r3, #0x240
    bne     invalid_fixed
    push {r0-r3,ip,lr}
    adr lr,field_cache_done
    b cache_id
field_cache_done:
    cmp r0,#0
    pop {r0-r3,ip,lr}
    beq invalid_fixed
    push    {r4, lr}
    sub     sp, sp, #8
    mov     r4, #0
    mov     ip, r2
zero_buffer:
    str     r4, [ip], #4
    subs    r3, r3, #4
    bne     zero_buffer
    adr     ip, fields
    ldr     ip, [ip, r1, lsl #2]
    str     ip, [r2, #4]
    cmp     r1, #4
    moveq   r4, #1                 @ the beacon failure streak is one byte
    movne   r4, #4
    cmp     r1, #9
    moveq   r4, #64                @ AP failure threshold, peer flags and timers
    cmp     r1, #10
    moveq   r4, #24                @ AP power-save eligibility and registration
    str     r4, [r2, #8]
    cmp     r4, #4
    addhi   r4, r4, #12            @ 12-byte header + 64 or 24 bytes
    movls   r4, #16
    str     r4, [sp]
    mov     r3, #12
    mov     r1, #10
    bl      wl1271_cmd_send
    add     sp, sp, #8
    pop     {r4, pc}
invalid_fixed:
    mvn     r0, #94                @ -EOPNOTSUPP
    bx      lr
fields:     @ gate word, device clock, last clear, arm, beacon failure streak, pre-filter input, local request
    .word   0x2000991c, 0x80305560, 0x200079a0, 0x20009d14
    .word   0x20007f4c, 0x20007980, 0x20009904
    .word   0x0000de5c, 0x00019318  @ first code word at the psi and tim edits
    .word   0x20009104              @ 7.3.10.0.142 AP failure state (0x25cd0, 0x25dec)
    .word   0x20007b28              @ AP peer masks (0xddf0, 0xe71e, 0xdd10)

@ Which firmware image the driver cached (r0 = wl; mutex held): r0 = 0x100 stock or psi,
@ 0x200 tim, 0 unexpected length or bytes at tim's edit. The on-chip code words are separate.
cache_id:
    mov r1,#0
    ldr r2,[r0,#0xb8]
    ldr ip,=373172
    cmp r2,ip
    bne cache_done
    ldr r2,[r0,#0xb4]
    cmp r2,#0
    beq cache_done
    ldr ip,=0x19324
    ldr r3,[r2,ip]!
    ldr r2,[r2,#4]
    ldr ip,=0xd0582801
    cmp r3,ip
    ldreq ip,=0x2202a809
    cmpeq r2,ip
    orreq r1,r1,#0x100
    ldr ip,=0x800ea909
    cmp r3,ip
    ldreq ip,=0xe002b958
    cmpeq r2,ip
    orreq r1,r1,#0x200
cache_done:
    mov r0,r1
    bx lr
.ltorg
