# N8 (RM-596, 011.012) ISASW <-> Symbian: the sos_dispatcher and isa_dispatcher tables

Mock-level notes for running ISASW (the modem software that runs as a *partner OS* on the N8's
ARM1176) alone on the probe machine, with a stand-in for what Symbian gives it.
Sources: ISASW `build/n8-cmt/ISASW.bin` (VA 0xc6300400, Ghidra program `isasw_c6300400.bin`),
`build/n8-cmt/rom/sisa_wrapper.c` and `karap.c` (headless decompiles), core ROM `core-flat.img`.
[verified] = read in code; [inferred] = best guess, not checked.

## 1. How ISASW gets the table (entry contract)

- Entry 0xc6301000 saves host registers and calls `bse_pre_init_novirtual` = FUN_c63ef624(r0, r1, r2, r3).
  [verified]
  - r2 = address of the **hw_conf record list** (the only input that matters for the dispatcher).
  - r0, r1, r3 are stored unchanged at 0xc6801818 +0x0, +0x4, +0xc (block DAT_c63ef68c); +0x8 =
    0xc6801828 = the start of ISASW's own 0x800-byte **copy** of the hw_conf records (FUN_c63ef2ac
    copies them; ISASW uses the copy afterwards). Meaning of r0/r1/r3: not found [inferred: host
    context/cookies; any value works for start-up, pass 0].
- hw_conf record format (hw_conf_record.c, FUN_c63ef0c8) [verified]:
  `struct { u32 id; u32 size_bytes_incl_header; u32 payload[] }`, 4-byte aligned (asserts otherwise),
  walked by `p += size`; **id 2 = end of list**, **id 3 = link** (payload word +8 = address of the next
  record). find(id, n) returns the n-th record with that id or NULL.
- Records ISASW reads during pre-init [verified]:
  | id | name (assert text) | payload use |
  |----|--------------------|-------------|
  | 0x0a | `HW_CONF_TOC_POSITION_ID` | +8 -> stored at 0xc6801770 (flash TOC position); must exist (assert) |
  | 0x0b | `hw_conf_dispatcher` | **+8 = pointer to the sos_dispatcher table** (copied to 0xc6802828, the variable the wrappers test, DAT_c63efad0); **+0xc = address of a word where ISASW writes its own isa_dispatcher table pointer** (0xc66b2a68). Must exist (assert, bse_sisa.c:0x1a1). Done in FUN_c63efbf8, at the end of pre-init. |
  | 0x0d | (boot/reset flags) | +8 bit 13, bit 9, bits 24..27 checked in FUN_c63ef070; if none of them set, a reset-reason check runs. Optional (NULL skips it). |
  | 0x0f | aux record (0x24 bytes) | optional; FUN_c63ef2ac takes a different copy path if present. |
  So: the table pointer comes from **hw_conf record 0xb at entry**, not from a later call and not
  written by Symbian after start. [verified]
- Pre-init then calls FUN_c63ef5fc, which sets up a 16 KB stack 0xc6803000..0xc6807000 [verified].
- On the real phone the record list and the 0xb record are built by Symbian's side at
  `DSisaWrapper` start-up (sisa_wrapper.dll). The sos table it points to is the **initialized .data of
  sisa_wrapper.dll**: ROM image 0x8012e788 (31 words, slots 0x00..0x78), RAM copy at
  databsslin 0xc8013ed0 + 0x14 = 0xc8013ee4 [verified table contents; RAM address inferred from the
  E32 header]. The Symbian object `DAT_8012b390` keeps +4 = ISA thread/context object,
  +8 = isa_dispatcher table pointer, +0xc = a TDfc, +0x10 = a service object [verified].

Stand-in: build in guest RAM a record list `{0x0a,12,toc}`, `{0x0b,16,&sos_table,&isa_tab_slot}`,
`{0x02,8}`; put 31 function pointers in `sos_table` (entry stubs that trap into QEMU, e.g. an
`svc`/`bkpt` or an MMIO write per slot); call 0xc6301000 with r2 = list, r0 = r1 = r3 = 0.

## 2. sos_dispatcher slots (ISASW -> Symbian)

All wrappers are Thumb, in bse_sisa.c; each asserts the table pointer is non-null. Wrappers that
pass an address range give `(start & ~0x1f, start + len - 1)` (inclusive end). Symbian functions are
in sisa_wrapper.dll unless noted (karap = RAPU base port, egpio, power, empmIsaIf, ekern).

| slot | ISASW wrapper | name / meaning | args | Symbian impl | what the stand-in must do |
|------|---------------|----------------|------|--------------|---------------------------|
| 0x00 | c63ef6e0 | **IRQ bind** (`hw_irq_1.c`, id < 0x1a5 = MAX_INTERRUPT_HANDLERS) | (irq, isr, prio=2) | 8012bdd4 -> karap Interrupt::Bind(irq, isr, ptr=0) (800b524c), set priority (800b5358), enable; isr==NULL -> Unbind (800b52b4). Returns 0 / -14 (rebinds) / error | remember `isr[irq]`; when line `irq` of the emulated interrupt controller fires, call `isr(0)` in IRQ mode; return 0. NULL = forget. [verified] |
| 0x04 | c63ef70a | same function as 0x00 (second binding kind, e.g. FIQ) [inferred] | (irq, isr, prio) | 8012bdd4 | as 0x00; no ISASW callers seen |
| 0x08 | c63ef734 | **ResetGenerate(reason)** (`hw_reset_generate %d`) | (reason; bit7 = controlled) | 8012c020: writes reason to super page +0x6c (karap 800b51bc), powers/reset path; does not return in practice | log reason, stop the run (treat as "ISA asked for reset"). [verified] |
| 0x0c | c63ef756 | **Linear -> physical** (68 callers: DMA, drivers) | (va) | 8012c320 -> karap 800b82d8: page-table walk, returns PA or 0xffffffff | return the PA for the probe's mapping (identity or our VA->PA map); -1 if unmapped. [verified] |
| 0x10 | c63ef778 | **ISA idle / kick Symbian** (called by isa_dispatcher[2] when the ISA scheduler reaches its idle task 0x30) | () | 8012bee0: queues the TDfc at DAT_8012b390+0xc (from ISR or thread context) | the yield point: record "ISA idle" and return; the probe's run loop then waits for the next interrupt (see 3). [verified call site, inferred purpose] |
| 0x14 | c63ef796 | **send ISI message to Symbian** (caller FUN_c6352970) | (msg*) | 8012e090: length = u16 at msg+4 (+6 header), copies into a Symbian block (ekern 800ac448), hands it to DSisaExtension receive (vtable +8); returns 0 | copy `u16(msg+4)+6` bytes out to our modem-side bridge/log; return 0. Message stays owned by ISA (Symbian copies) [verified copy; ownership inferred] |
| 0x18 | c63ef7b8 | **GDMA channel alloc** (`hw_gdma.c`) | (0) | 8012c37c: one-entry pool, returns channel byte or -1 | return a fixed channel (e.g. 0, must be <= 5) once, -1 when taken. [verified] |
| 0x1c | c63ef7de | **GDMA channel free** | (ch) | 8012c3ec: 0 ok, -1 unknown | mark free, return 0. [verified] |
| 0x20 | c63ef804 | **HW power off** | (arg) | 8012c460: "SISA: HwPowerOff"; does not return | log, stop. [verified] |
| 0x24 | c63ef826 | karap call, 3 args | (a,b,c) | 8012c4f4 -> karap 800b4f68 | return 0. No ISASW callers. [inferred] |
| 0x28 | c63ef84e | karap call, 3 args | (a,b,c) | 8012c548 -> karap 800b4f78 | return 0. No callers. [inferred] |
| 0x2c | c63ef8a8 | **sleep test / sleep mode** | (mode; bit15 flag) | 8012c59c: "SISA: sleep test (%d)" -> power.dll | no-op. No callers. [verified impl] |
| 0x30 | — | service object vtable +0x18 (3 args) | (a,b,c) | 8012c6fc | return 0 [inferred] |
| 0x34 | — | service object vtable +0xc, returns out[0] | (a) | 8012c764 | return 0 [inferred] |
| 0x38 | — | service object vtable +0x10 (3 args) | (a,b,c) | 8012c7f0 | no-op [inferred] |
| 0x3c | — | service object vtable +0xc, returns out[1] | (a) | 8012c858 | return 0 [inferred] |
| 0x40 | — | service object vtable +0x14 (3 args) | (a,b,c) | 8012c8e4 | no-op [inferred] |
| 0x44 | — | service object vtable +0xc, returns out[2] | (a) | 8012c94c | return 0 [inferred] |
| 0x48 | — | service object vtable +8 (5 args) | (a..e) | 8012c9d8 | no-op [inferred] |
| 0x4c | c63ef8ca | **SisaResetReasonGet** (assert names it) | () | 8012c20c -> karap 800b51d8: super page +0x70 | return 0 (power-on); may assert if the slot is NULL. [verified] |
| 0x50 | — | DAT_8012b390+0x10 object vtable +0x24 | (a,b,c) | 8012c248 | no-op [inferred] |
| 0x54 | — | same object vtable +0x28, returns out | (a,b) | 8012c2b0 | return 0 [inferred] |
| 0x58 | c63ef8fc | **CleanDCache** (whole) | () | 8012ca54 -> karap 800b82b8 | no-op (QEMU has no cache) [verified] |
| 0x5c | c63ef92e | **InvalidateICache**(start,end) | (s,e) | 8012ca88 -> karap 800b844c | no-op; if the probe uses TCG and ISASW writes code, `tb_flush` not needed (QEMU snoops writes). [verified] |
| 0x60 | c63ef96c | **InvalidateDCache**(start,end) | (s,e) | 8012cac4 -> karap 800b8488 | no-op [verified] |
| 0x64 | c63ef9a8 | **CleanDCacheArea**(start,end) | (s,e) | 8012cb00 -> karap 800b84d8 | no-op [verified] |
| 0x68 | c63ef9e6 | **CleanInvalidateDCacheArea**(start,end) (c63efa24 = whole 4 GB in 4 calls) | (s,e) | 8012cb3c -> karap 800b8564 | no-op [verified] |
| 0x6c | c63efa4c | **GPIO interrupt bind** (caller binds pin 0x23 with a handler) | (pin, handler or 0) | 8012cbd8 -> egpio.dll: bind ISR 8012cb78 that calls `handler()` with no args; handler==0 unbinds | remember `gpio_isr[pin]`; call `handler()` on that GPIO's edge; wrapper always returns 0. [verified] |
| 0x70 | — | unsupported | — | 8012cdf8: returns -5 (KErrNotSupported) | return -5 [verified] |
| 0x74 | c63efa74 | **power-manager request** (`hal_power.c`, e.g. (1,100,0,0)) | (a,b,c,d) | 8012cd10 -> empmIsaIf.dll singleton vtable +0x18, returns its value; wrapper returns -1 if the slot is NULL | return 0 (or leave the slot NULL: ISASW then gets -1, which it tolerates at least at the call seen) [verified wrapper; result meaning inferred] |
| 0x78 | c63efaae | call a registered Symbian-side handler by id | (id) | 8012ce14: list lookup, calls handler | no-op. No callers. [verified impl] |

Minimum useful set for a first run: 0x00 (IRQ bind), 0x0c (VA->PA), 0x10 (idle), 0x14 (ISI out),
0x18/0x1c (DMA channel), 0x4c (reset reason), 0x58..0x68 (cache no-ops), 0x6c (GPIO bind),
0x74 (return 0), 0x08/0x20 (stop + log). Everything else: a stub that logs the slot and returns 0.

## 3. Scheduling between host and partner OS

- ISASW publishes its **isa_dispatcher** table (0xc66b2a68, 24+ entries) through record 0xb +0xc
  [verified]. Symbian keeps it at DAT_8012b390+8 and calls it from the exported DSisaWrapper
  functions [verified]. Entries seen:
  | off | ISA function | behaviour |
  |-----|--------------|-----------|
  | 0x00 | c63bb4f6 | set a flag (enter ISA / interrupts-from-host noted) [verified code, inferred meaning] |
  | 0x04 | c63bb500 | clear flag; return 1 = work pending, 0 = current task is idle task 0x30, 2 = other task running [verified] |
  | 0x08 | c63bb534 | **run the ISA scheduler** (context switch thunk c6683654); when it comes back on the idle task 0x30 it calls sos 0x10 and returns 0, else returns 1 [verified] |
  | 0x0c, 0x10 | c63bb562 / c63bb564 | empty / return 2 |
  | 0x14 | c63cdc18 | **ISI message in** (PhoNet router: length u16 at +4, resource byte at +3, total len+6) [verified] |
  | 0x18 | c6352b3e | Symbian export 8012b19c calls it with no args [verified call] |
  | 0x1c | c63c8498 | called with a message pointer **in the ISA context** (8012b560 runs it via FUN_8012d3c8 on the ISA thread object) [verified call, inferred = SendMessage path] |
  | 0x20, 0x24, 0x28, 0x2c, 0x38, 0x3c, 0x40, 0x48, 0x4c..0x64 | various | called 1:1 from DSisaWrapper exports (8012b5c4, b620, b67c, b6d0, b7e4, b83c, b8a8, b9e8, bab8, bb10, bb64, bbe4, bc2c, bc74, bcbc) [verified], meanings not examined |
  | 0x30, 0x34 | c63bb72c / c63bb734 | run in ISA context (8012b4a8, 8012b74c) [verified call] |
- The model [inferred from the above, matches the `MTC:SU:mtc_sisa_idle_loop()` string in the same
  file]: ISASW has its own task scheduler but no idle loop of its own on the phone. Symbian runs it
  from a high-priority kernel thread: call isa[0x08] (run); ISA runs tasks until only its idle task is
  left, calls sos 0x10 (Symbian queues a DFC) and returns. ISA interrupts reach ISASW only through
  ISRs it bound with sos 0x00 / 0x6c, which run on Symbian's interrupt path, make ISA tasks ready,
  and the host thread calls isa[0x04]/isa[0x08] again.
- Stand-in loop for the probe (cheapest):
  ```
  call 0xc6301000 (pre-init; returns)          ; [inferred: entry returns to the caller after pre-init]
  loop:
     isa[0x00](); r = isa[0x08]()               ; run until idle (sos 0x10 seen) 
     wait for an emulated IRQ line / GPIO edge / timer
     call the bound isr(0) or gpio handler() in IRQ mode
     if isa[0x04]() != 0: continue              ; work pending -> run again
  ```
  If the entry does not return but runs the scheduler itself, sos 0x10 becomes the point where the
  probe should idle (WFI-equivalent) until the next interrupt [inferred].

## 4. ISI messages across the boundary

- ISA -> Symbian: sos **0x14**(msg). msg = PhoNet frame: bytes 0..5 header, u16 at +4 = length of
  what follows, total = len + 6 [verified from both sides' use of `*(u16*)(msg+4) + 6`; byte order as
  read natively in both: inferred host order in memory]. Symbian copies it and gives it to
  DSisaExtension (isaaccessextension's receive path).
- Symbian -> ISA: DSisaExtension::SendMessage ends in sisa_wrapper export 8012b560(msg), which runs
  **isa[0x1c](msg)** on the ISA context [verified call]; isa[0x14] (c63cdc18) is the PhoNet router
  receive that dispatches by resource byte msg[3] (0x10, 0xd7, 0xd9, 0xdc, 0xe0, 0xd0..0xdf ...)
  [verified]. Block allocation for Symbian->ISA messages: not traced (DSisaExtension::AllocateBlock
  allocates from Symbian when "CMT down"; otherwise presumably from an ISA pool via another isa
  entry) [inferred].
- Stand-in: to inject an ISI request, write the frame into ISA RAM and call isa[0x1c](msg) (or
  isa[0x14] directly, which also copies the message into an ISA buffer via FUN_c63c7f46 when needed),
  then run the scheduler; replies arrive as sos 0x14 calls.

## Not done (budget)
- Meaning of r0/r1/r3 at entry, of the service-object slots 0x30..0x48/0x50/0x54, and of most
  isa_dispatcher entries.
- Whether the entry returns after pre-init (check: what follows the `bl FUN_c63ef624` in 0xc6301000).
