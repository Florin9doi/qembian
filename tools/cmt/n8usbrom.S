@ The N8's (RAPU, BB5) boot ROM, the part a USB flash needs: a stand-in for the on-chip ROM (not in any file) on the
@ n95-cmt probe machine (map "usbrom", syborg_cmt_usbrom.h; docs/research/n8-usb-flash.md). The work is in C in the
@ machine ("host" stubs in the ROM window); this file is the guest side that must run on the CPU:
@   - reset: wait until the PC has loaded a secondary boot (2nd) over USB (vendor request 0x57) and the machine
@     checked it, then start it;
@   - the ROM's service table, Thumb entries two bytes apart [V: the 2nd's and the algorithm's veneers: 0xfffd1209
@     security, 0x120b ?, 0x120d function service, 0x120f usb_init(callback), 0x1211 usb_poll, 0x1213 ?, 0x1215
@     usb_send(buffer, length, 0)];
@   - usb_poll: calls the caller's USB callback cb(event, descriptor) for each step of a control transfer the PC sent
@     (events 1 setup, 3 buffer, 4 maximum length, 2 done [V: the 2nd's callback 0x30001425]), as long as the machine
@     has one; the security service can start an image (the 2nd's command FB: verify and run the algorithm).
@ Build: tools/cmt/build-n8usbrom.sh -> build/n8-cmt/n8usbrom.bin (loaded at 0xfffd1000).

        .syntax unified
        .cpu    arm1176jzf-s
        .thumb

        .equ H_WAIT,  0xfffd9201        @ -> r0 = the 2nd's entry (Thumb, odd) once loaded and checked, else 0
        .equ H_SEC,   0xfffd9241        @ 0xfffd1209 (r0-r3 as given) -> status
        .equ H_JUMP,  0xfffd9281        @ -> r0 = an image the security service started (ARM entry), else 0
        .equ H_SVC,   0xfffd92c1        @ 0xfffd120d
        .equ H_UINIT, 0xfffd9301        @ usb_init(r0 = callback)
        .equ H_UPOLL, 0xfffd9341        @ -> r0 = the next event for the callback, -1 = nothing (poll ends)
        .equ H_UCB,   0xfffd9381        @ -> r0 = the callback
        .equ H_URES,  0xfffd93c1        @ r0 = what the callback returned
        .equ H_USEND, 0xfffd9401        @ usb_send(r0 = buffer, r1 = length, r2)
        .equ H_U0B,   0xfffd9441        @ 0xfffd120b (role unknown: logged)
        .equ H_U13,   0xfffd9481        @ 0xfffd1213 (role unknown: logged)
        .equ DESC,    0xfffd1800        @ the transfer descriptor the machine fills (+2: the USB setup packet)
        .equ ROM_SP,  0x3003d000        @ the ROM's own stack (internal SRAM, below the boot info)

        .text
        .global _start
_start:                                 @ 0xfffd1000 (the machine starts the CPU at 0xfffd1001, Thumb)
        ldr     r0, =ROM_SP
        mov     sp, r0
1:      ldr     r4, =H_WAIT
        blx     r4
        cmp     r0, #0
        beq     1b
        mov     r4, r0
        movs    r0, #0
        movs    r1, #0
        movs    r2, #0
        movs    r3, #0
        bx      r4
        .ltorg

        .org    0x208
table:                                  @ 0xfffd1208: entries at 0x1209, 0x120b, ... (Thumb)
        b       sec
        b       u0b
        b       svc
        b       uinit
        b       upoll
        b       u13
        b       usend

sec:    push    {r4, lr}
        ldr     r4, =H_SEC
        blx     r4
        push    {r0}
        ldr     r4, =H_JUMP
        blx     r4
        cmp     r0, #0
        beq     2f
        mov     r12, r0                 @ the image (ARM entry), with r0-r3 = the caller's four stack arguments
        add     r4, sp, #12             @ (the 2nd: {-1, -1, its boot info list, -1}) [V: the algorithm's main keeps
        ldmia   r4!, {r0-r3}            @ r0-r3 and walks a boot info list; I: the ROM's rule]
        ldr     r4, =start_arm          @ with the MMU and caches off (ARM: cp15)
        bx      r4                      @ does not come back
2:      pop     {r0}
        pop     {r4, pc}

svc:    push    {r4, lr}
        ldr     r4, =H_SVC
        blx     r4
        pop     {r4, pc}

uinit:  push    {r4, lr}
        ldr     r4, =H_UINIT
        blx     r4
        pop     {r4, pc}

usend:  push    {r4, lr}
        ldr     r4, =H_USEND
        blx     r4
        pop     {r4, pc}

u0b:    push    {r4, lr}
        ldr     r4, =H_U0B
        blx     r4
        pop     {r4, pc}

u13:    push    {r4, lr}
        ldr     r4, =H_U13
        blx     r4
        pop     {r4, pc}

upoll:  push    {r4, r5, r6, lr}
1:      ldr     r4, =H_UPOLL
        blx     r4
        adds    r1, r0, #1
        beq     2f
        mov     r5, r0
        ldr     r4, =H_UCB
        blx     r4
        mov     r6, r0
        mov     r0, r5
        ldr     r1, =DESC
        blx     r6
        ldr     r4, =H_URES
        blx     r4
        b       1b
2:      pop     {r4, r5, r6, pc}
        .ltorg

@ start an image as the ROM does: MMU, D- and I-cache off, TLBs invalidated, then r12 (ARM) with r0-r3 as they are.
@ [V: the algorithm rebuilds its page table at 0x10000000 in place, as the 2nd does at its own start (FUN_30001950,
@ with the ROM's MMU off); under the 2nd's MMU that faulted at 0x10000800 once the entry for 0x100xxxxx was zeroed.
@ I: what else the ROM resets]
        .arm
        .align  2
start_arm:
        mrc     p15, 0, r4, c1, c0, 0
        bic     r4, r4, #0x1000
        bic     r4, r4, #0x5
        mcr     p15, 0, r4, c1, c0, 0
        mov     r4, #0
        mcr     p15, 0, r4, c8, c7, 0
        mcr     p15, 0, r4, c7, c5, 0
        bx      r12
        .ltorg
