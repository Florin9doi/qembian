# The arm64 JIT calling convention (hosted-arm64 P3a step 1, 2026-12-01)

Plan 5.3 asks for this table before the emitter exists, tested on its own. The source of truth is
`src/hosted/xlat/a64/xb_a64_abi.h` (constants used by the stubs, the emitter, the fault handler and the tests); the stubs are
`src/hosted/xlat/a64/xb_a64_stubs.S`; the test is `src/hosted/xlat/a64/tests/l_jitabi.c`.

## Registers while translated code runs

| Host | Holds | Why |
|---|---|---|
| x19-x26 | guest r4-r11 | callee-saved in AAPCS64 and in the guest's AAPCS: they survive every helper and kernel call without a spill |
| x27 | the thread's `xg_context` (guest/guest.h) | spills, Q, GE, FPSCR, TPIDRURW/URO, the ldrex reservation |
| x28 | the translator's per-thread block (`xr_thread`) | stop request, dispatcher entry, helper table, the kernel's exec entry |
| x9-x15 | guest r0-r3, r12, sp, lr | caller-saved: the call stub stores them |
| x0-x8, x16, x17 | temporaries; x0-x7 call arguments | x8 = the guest view's base under `XB_OPT_GBASE` (speed round 2) |
| x18 | never touched | the kernel's diversion and exception stubs resume through it (P1) |
| x29, x30 | host frame pointer, link register | host unwinding through translated code |
| sp | the host thread's own stack (supervisor stack, below 4 GB) | 16-aligned; translated code pushes only the shadow return stack's entries (speed round 2) |
| NZCV | guest N Z C V | condition codes are the same sixteen (plan 5.3) |
| v8-v15 (low 64) | guest d8-d15 | AAPCS64 keeps exactly these low halves across calls |
| v16-v23 (low 64) | guest d0-d7 | caller-saved: the call stub stores them |
| v0-v7, v24-v31 | scratch; v0-v7 FP call arguments | |
| FPCR | the guest FPSCR's RMode, FZ, DN | the same bits (25:22) in both; set at enter and after every call |

Guest s(2n)/s(2n+1) are the 32-bit lanes of d(n)'s register, written with `ins v.s[k]` (a host `s` write would zero the
other lane). Guest addresses are w-register values: 32-bit operations zero the upper half, so `[xN]` is the guest address.

## Rules

1. **During any call out of translated code** (a helper, the kernel's exec) **the context holds the complete guest state**:
   the call stub `xb_a64_call` stores every guest register, NZCV and d0-d15, calls, and reloads all of them. A fault or a
   signal inside a call finds the exact state in one place; the callee may change guest state (the kernel's exception
   delivery, `msr`, `vmsr`, a debugger) and the change takes effect. The emitter stores r15 before a call that needs it
   (exec: the address after the svc).
2. **Inside translated code** (outside the stubs) a signal handler finds guest r0-r14 in the registers of the table, NZCV
   in the host flags, d0-d15 in v16-v23/v8-v15, and the rest in the context. The fault tables (plan 5.5) map the host pc to
   the guest pc and say what the instruction had committed.
3. **Leaving** goes through the dispatcher entry in `xr_thread` (P3a: `xb_a64_exit` for every exit) with w0 = the reason
   and w1 = the guest target, bit 0 = Thumb; the exit stores the guest state and returns from `xb_a64_run`.
4. **Stops**: backward branches and exits test the thread block's stop word (`ldr w16, [x28]; cbnz w16, ...`) and leave
   with `XB_EXIT_STOP` at an exact guest state (plan 5.5).
5. Calls from translated code into the ILP32 kernel pass fixed-width values (32-bit values zero-extended); both sides
   keep x19-x28 and d8-d15 as AAPCS64 says (verified in P0.1's crossing test).

## Verified (2026-12-01)

`l_jitabi`, 14 checks, on qemu-aarch64 (PC, `tests/xlat_a64_abi_test.py`), in the htest arm64 VM without COMPAT
(`htest --arch a64 l_jitabi`) and on the Pixel 3a's Cortex-A55 and A75 cores [verified]:
enter/exit round trip with the Thumb state; a helper that clobbers everything AAPCS64 allows (x0-x17, v0-v7, v16-v31,
the upper halves of v8-v15, NZCV, FPSR) keeps all guest state and sees the complete state in the context; a callee's
context changes are taken over (r4, flags, d9, FPSCR -> FPCR); s1 as d0's high lane keeps s0 across a call; FPCR follows
FZ and RMode; a loop with a stop check on its backward branch stops on a signal's request with the exact count, and every
signal sample inside the loop found the guest registers where the table says.

## Step 2 additions (the emitter, 2026-12-01)

`xr_thread` gained fields emitted code reaches through x28 (offsets in `xb_a64_abi.h`, asserted): `call` (xb_a64_call:
emitted code calls out with `ldr x17, [x28, #XR_OFF_CALL]; blr x17`, x16 = the function), `fault`/`fault_addr` (a fault
exit's XG_EXC_* | instruction index << 8 and its address, w0 = XB_EXIT_FAULT), `aux` (a helper's Q/GE/FPSCR word, x3
points at it), `nzcv_save` (the committed guest NZCV while the host flags hold a computed value) and `spill[64]`
(temporaries). Rule 2 holds at every host access of emitted code (a64/README.md, fault table).

## Step 3 additions (the run time, 2026-12-01)

`xr_thread` gained the run time's words after the spill slots (`XR_OFF_RT` = 664: machine, cur_block, the thread list
links, rt_flags, retry_key, retries; `XR_THREAD_SIZE` 712); emitted code and the stubs never read them. The stubs gained
`xb_a64_flush_icache` (a plain AAPCS64 leaf). A write fault in translated code resumes at the exit stub as a branch exit
to the faulting instruction (`xb_a64_retry_resume`): its state is exact there for the same reason a fault exit's is
(rule 2). `src/hosted/xlat/rt/README.md`.

## P3b additions (the optimised configuration, 2026-12-01)

`xr_thread` gained five words after the run time's (`XR_THREAD_SIZE` 752, asserted): `epoch` (`XR_OFF_EPOCH` 712: the
machine epoch the thread last announced, or `XR_EPOCH_OFFLINE`), `link_site` (720: written by emitted exit stubs, read
and cleared by the dispatcher), `lookup` (728: `xb_a64_lookup`), `svc` (736: `xb_a64_svc_exit`), `seen_retires` (744,
run time only). Used only when the runtime turns the matching switch on (`XR_OPT_*`, rt/README.md).

- **Linked exits** (`XB_OPT_CHAIN`): a constant exit is `b stub` (a link site); the runtime patches it to `b target`
  (the target block's offset 0). At that point the host NZCV holds the guest's and every guest register is in its pinned
  register, exactly as at `xb_a64_run`'s entry, so a block is entered the same way from the dispatcher or from another
  block. The context's cpsr.T is **not** kept current across a linked or cached entry: every place that hands the
  context to someone (exits, fault exits, the svc exit, `read_state`) sets T itself.
- **Inline caches** (`XB_OPT_IC`): an indirect exit compares `w1` (target | Thumb) with an 8-byte slot in its block
  (key | rel << 32, `eor` + `cbnz`: flag-free) and branches to slot + rel; a miss sets `link_site`, passes the region's
  jump table in x2 and jumps to `xr_thread.lookup`. `xb_a64_lookup` keeps the guest state in registers and NZCV
  untouched; on a jump-table miss it leaves through `xr_thread.dispatch` as a branch exit.
- **svc exit** (`XB_OPT_SVC_EXIT`): `w1` = the exec number, `w2` = the next pc | Thumb, `br` to `xr_thread.svc`. The stub
  spills the guest state, writes r15 and cpsr.T, stores `XR_EPOCH_OFFLINE` into `epoch` (stlr), calls exec(ctx, n) and
  leaves to the dispatcher at ctx->r[15] | cpsr.T without reloading registers (exec's changes to the context win).
  Exec still runs on the host thread's stack with x27/x28 preserved (AAPCS64), as through `xb_a64_call`.

## Code-size additions (2026-12-01)

`xr_thread` gained (after `seen_retires`): `fault_stub`, `link_stub`, `ic_miss`, `jtab`, `recheck_stub`,
`link_inline` (`XR_OFF_FAULT_STUB` .. `XR_OFF_LINK_INLINE`, asserted). Shared stubs reached with `ldr x16|x17,
[x28, #off]; blr` (or `bl` to a region trampoline that does `ldr x16, [x28, #link_inline]; br x16`), x30 pointing at
the stub's data: `xb_a64_fault_stub` (exc | insn << 8 | areg << 24, pc | T; spills x0-x26 to the spill slots to pick
the address register), `xb_a64_link_stub` (key), `xb_a64_link_inline` (no data: `XB_EXIT_LINK`, the dispatcher reads
the site's key), `xb_a64_ic_miss` (slot at x30 - 16; checks the stop word: the inline compare ORed it in),
`xb_a64_recheck_stub` (pc | T: `XB_EXIT_RECHECK`). x30 is free in translated code (calls clobber it; the exit restores
the host's). None of them touches NZCV before the guest state is spilled. New exit reasons: 3 `XB_EXIT_RECHECK`, 4
`XB_EXIT_LINK`. `xb_fault_entry.addr_off`: the faulting address is the register + this. Block code is 8-aligned.

## Speed round 2 additions (2026-12-01)

- **x8 = the guest view's base** (`XB_REG_GBASE`, emitter option `XB_OPT_GBASE`): `xr_thread.guest_base`
  (`XR_OFF_GUEST_BASE`, `XR_THREAD_SIZE` + 8), loaded by `xb_a64_run` before it enters code and by `xb_a64_call` after
  every call (x8 is caller-saved in AAPCS64; `LOAD_GUEST` uses x17 as its scratch now). A guest access is `[x8, wA,
  uxtw]` or, for an access group, `[xH, #off]` with `xH = x8 + uxtw(wBase + lo)` in a free x0-x7. Without `XB_OPT_GBASE`
  x8 stays a per-op scratch (it then holds the same word between ops, unused). Choice: x8 rather than x29, so that x29
  stays the host frame pointer (unwinding through translated code, perf call graphs); the cost is one scratch register
  fewer (alignment checks use `tbnz` per bit instead of `and` + `cbnz`) and one `ldr` per call. `l_jitabi` check 7.
- **The host stack holds the shadow return stack** (`XB_OPT_RSTACK`): `xb_a64_run` moves sp to `rs_base` =
  ((sp - 2048) & ~2047) + 1008 below its frame and puts a sentinel entry there; translated code pushes 16-byte entries
  {x15 = return key, landing} down to rs_base - 1008 (bit 10 of sp set = overflow: `xb_a64_rs_ovf` or the region routine
  empties it) and pops them at returns. sp stays 16-aligned; calls (`xb_a64_call`) and signals use the stack below the
  entries; every exit restores the frame's sp. New fields `rs_base` (`XR_OFF_RS_BASE`), `rs_ovf` (`XR_OFF_RS_OVF`),
  `XR_THREAD_SIZE` 824. The region stubs are 44 bytes: link trampoline, then the push routine at +8.

## Speed round 3 additions (2026-12-02)

- **svc fast path** (`XB_OPT_SVC_FAST`): `w1` = the exec number, `w2` = the next pc | Thumb, `blr` to
  `xr_thread.svc_fast` (`XR_OFF_SVC_FAST`); the next word is the svc's constant exit. `xb_a64_svc_fast` keeps {x30, the
  thread's epoch, w2} in a 32-byte frame on the host stack (below the shadow stack's entries) across exec; it returns to
  x30 with the guest state reloaded (NZCV, FPCR, x8 as `xb_a64_call`), or leaves like `xb_a64_svc_exit` (offline, to
  the dispatcher at ctx->r[15] | T). New fields: `svc_fast`, `mepoch` (the machine epoch's address), `svc_fasts` (a
  per-thread count), `XR_THREAD_SIZE` 848. `XG_CTX_DIRTY_BIT` (1) is asserted against guest.h.
- **Inline-cache miss stub** (`xb_a64_ic_miss`): after the stop check it reads the slot's key (x16 = the slot); an empty
  slot (`XR_JTAB_EMPTY_KEY`) leaves to the dispatcher as a branch exit (`link_site` = the slot: the dispatcher fills it),
  a filled one goes to the jump table as before. NZCV untouched (`add` + `cbz`).
- **Traces across calls** (`XB_OPT_CTRACE`): no ABI change; an inlined callee's return compares its target with a
  constant in a scratch register (eor + cbz) before the return's usual exit.

## Open

- [inferred] the translator runtime (dispatcher, code cache, helpers) is LP64 code in the nucleus process, reached from
  the kernel through the nucleus's host-call table; `xr_thread` may live above 4 GB (only x28 points at it). P3a step 2
  wires the engine.
- [doubt] the guest's FPSCR cumulative flags vs the host FPSR: P3a's VFP runs through the softfloat helpers, which keep
  the guest's flags in the context; inline host FP (P3b) must merge FPSR into FPSCR at the points where guest code can read it.
