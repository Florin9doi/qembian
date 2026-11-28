@ The partner-OS host for the N8's modem software ISASW on the n95-cmt probe machine: what Symbian (karap.dll,
@ sisa_wrapper.dll) does around ISASW on the real phone, cut down to what ISASW needs to run on a CPU of its own
@ (docs/research/n8-cmt-emulation.md "Host", docs/research/n8-sos-dispatcher.md). The work is in C in the machine
@ (syborg_cmtprobe.c, "host" stubs in the boot ROM window); this file only sequences it:
@   stacks -> HOST_INIT (page table, sos_dispatcher table, hw_conf record 0x0b) -> MMU on, high vectors ->
@   ISASW entry (r0..r3 from the parameter block) -> loop { isa_dispatcher[+8] (run the ISA scheduler) until it
@   returns 0 (its idle task 0x30 reached); wait for an interrupt }; IRQ -> isa_dispatcher[+0] (interrupt
@   context), HOST_IRQ (which handler ISASW bound to the pending line) -> call it with r0 = 0 -> again until
@   none -> isa_dispatcher[+4] (leave). Bug fixed: sleeping after one scheduler pass that returned 1 starved
@   the ISA tasks and its watchdog task fired ("MTC:ASIC WD reset is about to happen", event 0x1c8).
@ Build: tools/cmt/build-n8host.sh -> build/n8-cmt/n8host.bin, loaded at 0x1fd00000 (map n8-isasw.map).

        .equ HOST_INIT,   0xfffd9041
        .equ HOST_IRQ,    0xfffd9081
        .equ HOST_FAULT,  0xfffd90c1
        .equ HOST_RETURN, 0xfffd9001
        .equ HOST_RX,     0xfffd9101    @ the length of the next message from the phone (isilink), 0 = none
        .equ HOST_RXCOPY, 0xfffd9141    @ copy it into the ISA block in r0, drop it from the queue
        .equ PARAMS,      0x1fe00200    @ r0, r1, r2, r3, entry, sp, ttbr (written by the machine)
        .equ ISAPTR,      0x1fe00100    @ ISASW writes its isa_dispatcher table pointer here (record 0x0b +0xc)

        .text
        .arm
        .global _start
_start:
        msr     cpsr_c, #0xd2           @ IRQ mode, interrupts off
        ldr     sp, =0x1fe20000
        msr     cpsr_c, #0xd7           @ abort
        ldr     sp, =0x1fe18000
        msr     cpsr_c, #0xdb           @ undefined
        ldr     sp, =0x1fe18000
        msr     cpsr_c, #0xd3           @ SVC
        ldr     sp, =0x1fe30000
        ldr     r12, =HOST_INIT
        blx     r12
        ldr     r4, =PARAMS
        ldr     r0, [r4, #24]           @ ttbr
        mcr     p15, 0, r0, c2, c0, 0
        mvn     r0, #0                  @ DACR: every domain manager
        mcr     p15, 0, r0, c3, c0, 0
        mrc     p15, 0, r0, c1, c0, 0
        orr     r0, r0, #0x2000         @ V: vectors at 0xffff0000 (the machine's table)
        orr     r0, r0, #1              @ M
        mcr     p15, 0, r0, c1, c0, 0
        nop
        nop
        ldr     sp, [r4, #20]
        ldr     r12, [r4, #16]          @ entry (ARM)
        ldmia   r4, {r0-r3}
        blx     r12
        ldr     r12, =HOST_RETURN       @ logged by the machine
        blx     r12
loop:
        ldr     r12, =HOST_RX           @ messages from the phone first, as Symbian's DSisaExtension sends them:
        blx     r12                     @ an ISA block from isa_dispatcher +0x34 (AllocateBlock, sisa_wrapper
        cmp     r0, #0                  @ 8012b74c), the message copied in, isa_dispatcher +0x1c (SendMessage,
        beq     2f                      @ sisa_wrapper 8012b560) takes it
        ldr     r4, =ISAPTR
        ldr     r4, [r4]
        cmp     r4, #0
        beq     2f
        ldr     r1, [r4, #0x34]
        blx     r1                      @ r0 = size -> r0 = the block (0: none; HOST_RXCOPY drops the message)
        ldr     r12, =HOST_RXCOPY
        blx     r12
        cmp     r0, #0
        beq     loop
        ldr     r1, [r4, #0x30]         @ isa_dispatcher +0x30: the SOS media's receive (FUN_c6353072): media
        blx     r1                      @ control to the SOS media task, the rest to task 0x21 (the router side).
        b       loop                    @ (+0x1c and +0x14 took the blocks but nothing answered)
2:      ldr     r0, =ISAPTR
        ldr     r0, [r0]
        cmp     r0, #0
        beq     idle
        ldr     r1, [r0, #8]            @ isa_dispatcher +8: run the ISA scheduler; 0 = its idle task (0x30)
        blx     r1                      @ was reached (it called sos 0x10), 1 = more to run
        mov     r5, r0
        ldr     r0, =ISAPTR             @ isa_dispatcher +0x18: the SOS media task's drain (FUN_c6352b3e): what
        ldr     r0, [r0]                @ ISASW queued for Symbian leaves through sos 0x14 (Symbian runs it from
        ldr     r1, [r0, #0x18]         @ the DFC that sos 0x10 queues [I: the caller, sisa_wrapper 8012b19c])
        blx     r1
        cmp     r5, #0
        bne     loop
idle:
        ldr     r0, =ISAPTR             @ the host's idle: isa_dispatcher +0x20 ("may the modem sleep?", FUN_c63bb080:
        ldr     r0, [r0]                @ its idle/sleep processing FUN_c63c26e2 re-arms timers: the idle kick the
        cmp     r0, #0                  @ MTC watchdog wants; on the phone Symbian's power manager calls it
        ldrne   r1, [r0, #0x20]         @ through sisa_wrapper's export 8012b5c4 [I: the caller])
        blxne   r1
        cpsie   i
        mov     r0, #0
        mcr     p15, 0, r0, c7, c0, 4   @ wait for interrupt
        cpsid   i
        b       loop

irq:
        sub     lr, lr, #4
        stmfd   sp!, {r0-r4, r12, lr}
        ldr     r4, =ISAPTR
        ldr     r4, [r4]
        cmp     r4, #0
        ldrne   r12, [r4, #0]           @ isa_dispatcher +0: interrupt context entered
        blxne   r12
1:      ldr     r12, =HOST_IRQ          @ the handler ISASW bound to the pending line, 0 = none
        blx     r12
        cmp     r0, #0
        beq     2f
        mov     r12, r0
        mov     r0, #0
        blx     r12
        b       1b
2:      cmp     r4, #0
        ldrne   r12, [r4, #4]           @ isa_dispatcher +4: interrupt context left (1 = reschedule: the
        blxne   r12                     @ main loop runs the scheduler again after the WFI anyway)
        ldmfd   sp!, {r0-r4, r12, pc}^

        .macro fault type
        mov     r0, #\type
        mov     r1, lr
        mrs     r2, spsr
        mov     r3, sp
        ldr     r12, =HOST_FAULT
        blx     r12
        b       .
        .endm
f_und:  fault 1
f_swi:  fault 2
f_pabt: fault 3
f_dabt: fault 4
f_fiq:  fault 7

        .ltorg
        .org    0x400                   @ fixed: the machine copies 0x40 bytes from 0x1fd00400 (HOST_VECTORS)
        .global vectors                 @ to 0xffff0000: ldr pc, [pc, #0x18] x 8, then the handler addresses
vectors:
        .rept 8
        ldr     pc, [pc, #0x18]
        .endr
        .word   _start, f_und, f_swi, f_pabt, f_dabt, f_dabt, irq, f_fiq
