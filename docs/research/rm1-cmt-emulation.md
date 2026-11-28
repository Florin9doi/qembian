# Running the Nokia 6630's own modem software (MCUSW) on the n95-cmt probe

Owner's ask (2026-11-25): after the N8, take an old phone whose modem stand-in is weak and run its modem fully. The
6630 (RM-1, S60 2nd FP2, Symbian 8.0a EKA1, `-M nokia6630`) was chosen over the 6600: [V] the 6600's modem software
("NOS", DCT4) runs on the Symbian CPU and is scrambled in flash (docs/devices/nokia-6600-nhl10/bring-up.md, Q20),
while the 6630 is BB5 like the N95: a separate modem chip with NOLO + MCUSW + DSP0 plain in the core flash file,
and its phone side already talks SSI/ISI to a stand-in (H-rm1-modem). Its open bug is a stand-in limit (a second
boot from a kept NAND: Nokia.dsy asks `23 04` for a permanent-data item our table fixes to one value).

## State (2026-11-25) [V]

`tools/cmt/rm1-cmt.map` (includes n95-cmt.map), run line in the map's header; tests `tests/rm1_cmt_test.py`.
MCUSW runs on an emulated ARM926 to MTC's start-up: `BSE: bse_pre_init`, `MMU switched on, R/O offset
0xEFF00000`, `MTC:SU:main() / mon_init() / MTC_Prod_MandatoryInit() / os_init()`, then `hw_reset_generate`.

| Stall | Cause | Fix |
|---|---|---|
| undefined instruction at once | the probe started NOLO at the N95's NOR offset | `--nolo-code 0xa90` (record 0x6c0 + 0x3d0) |
| NOLO 0x1044 | PLL control 0x20032d20/40/60/80/a0, lock bit 0 | `orbits` |
| NOLO parks at 0x113e | with chip revision 0x11 it asks the ROM service 0xffff0808 fn 7 to start MCUSW | revision 1.0 (0x1000): NOLO jumps itself [I: the 6630's real revision] |
| undefined `mrc p15,0,pc,c7,c14,3` | the modem CPU is an ARM926 | `--cpu arm926` (MIDR 0x41069265) |
| DATA ABORT in our ROM stub | MCUSW maps the ROM read-only (tiny pages, AP 0) and 0xfffff000 invalid | `bootrom-io 0xffff1300` + a read-only stub (one load; the host takes r0-r3 and the entry from the CPU) |
| no trace | the XTI port is at 0x201ef000 / 0x201fd800 | `stream 0x201e0000 0x20000` |
| | SDRAM at 0x10000000 (page table 0x101c0000) | `ram` |

| `hw_reset_generate` after os_init | the trace window missed channel 0x2016b000; the reason: `pmm_data.c, 917 (status == 0x00) && (flash_dev_ok == 1)` | `stream 0x20100000 0x100000` |
| the same | MCUSW's flash id table gives Intel 0x8809 index 8; its PMM tables list devices 6, 3, 5 | `--nor-ids "0x89 0x8874"` (index 3) [I: the 6630's real part] |
| ROM call fn 0x00 | the service id (r0) is physical, read through the MMU it was zeros: function 0x18 (srvsec secure value read, a word at r2) | physical read; fn 0x18 answers 1 with 0 [I] |

Now (2026-11-26): `MTC:SU:pmm_init() .. NORMAL .. Execute startup selftests` -> `st_startup_selftests_run() == 12`,
`SELFTEST_FAIL:FATAL` (startup reason 8), core and product tasks resumed, `mtc_idle_loop()` with target state 0x0A.

MCUSW's own crash dump (registers, stack, instruction dump with "<-- Here!", CP15) comes out on the trace: read it
first.

## Next

1. The failing start-up self-test (the N95 needed board loop lines and a DSP sleep-clock answer; the 6630's
   tests are not traced by name yet).
2. Then the N95's way: each stall, the link to the phone (the 6630's SSI peer in `src/qemu-ngage` would carry ISI
   to the probe instead of answering from its table), fake DSP.
