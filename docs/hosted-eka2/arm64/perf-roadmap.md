# hosted-arm64: speed and size roadmap (owner's decision 2026-12-01)

Where the translator stands and what comes next. Numbers are estimates unless marked [measured]. Reference points
[inferred: published/community figures]: Rosetta 2 (x86 -> arm64, AOT + JIT) ~70-80% of native; FEX/box64 1.5-3x
slower than native; QEMU TCG 5-15x. A32/T32 -> A64 is an easier pair: a good translator reaches ~1.3-2 host
instructions per guest instruction, ~3-5 host bytes per Thumb byte (2x is the 2-byte -> 4-byte floor), metadata
under 1-2 bytes per guest byte.

## Where we are (2026-12-01)

| | P3b start | after the code-size round (agent, in progress) |
|---|---|---|
| host code bytes per guest byte (808 ROM blocks) | 25.9 [measured] | ~10.2 [measured, in progress] |
| metadata bytes per guest byte (headers, fault tables, sites) | ~28 [measured: region 54] | ~20 [measured] (being reduced) |
| host instructions executed per guest instruction (thumb-808 bench) | 6.80 [measured] | 6.16 [measured] |
| speed vs native ARM | not measured (owner: measure the optimised build) | |

## Now (owner 2026-12-01: "everything else looks like we need to do it now")

1. **Guest-base addressing** (kernel + emitter): user memory mapped a second time at a high base B; [B+0xC0000000,
   B+4 GB) unmapped; a guest access is `ldr wT, [xB, wA, uxtw]` (no extra instruction) and the MMU enforces the
   boundary. Removes every boundary check, the recheck/fault stubs and most fault-table entries. Kernel side: every
   user mapping fd-backed (memfd) and mirrored at B by the memory model (user window, local window incl. process
   switch, code segments, ROM, shared chunks), protection changes on both views. Estimate: code -25-35%, metadata
   -50%, executed -10-20% on memory-heavy code.
   **Status 2026-12-01: emitter + runtime done** (`XB_OPT_GBASE`, `xr_config.guest_base`; speed2-progress.md): code
   10.20 -> 8.06 bytes per guest byte (-21%), region 20.24 -> 18.08, thumb-808 bench 6.24 -> 5.64 host per guest insn
   [measured, qemu-aarch64]. The nucleus sets `.guest_base` (rt/README.md "Speed round 2").
2. **Lazy metadata**: translation is deterministic, so fault tables, copies and most site records need not be kept;
   on the rare fault the block is translated again with full metadata. Metadata ~20 -> ~1-3 bytes per guest byte;
   units shrink too.
   **Status 2026-12-01: done** (`XR_OPT_LAZY`, in `XR_OPT_P3B`): fault tables rebuilt on a fault, links into a dropped
   block found by a scan; metadata 10.02 -> 6.11 bytes per guest byte (header 40 per block + 8 per site: superblocks
   divide the per-block part), region 18.08 -> 14.16 [measured, static 808 workload].
   **Status 2026-12-02: split** (Pixel: drops O(region) under the link scan, 26% of the CPU while apps opened and
   closed): `XR_OPT_LAZY` keeps the refs (a drop costs its links), the scan moved to `XR_OPT_LAZYLINKS` 0x1000 (off, not
   in `XR_OPT_P3B`). Region 16.88 bytes per guest byte with LAZY (13.59 with LAZYLINKS, 17.72 kept); sites read per drop
   2 instead of O(region) [measured: tests/xlat_a64_size_test.py, test_regression_drop_cost_independent_of_region].
3. **Shadow return stack**: calls push the host return address, returns jump straight back (no lookup) with a guest
   check. -10-30% on call-heavy code (Symbian: descriptors, small methods).
   **Status 2026-12-01: done** (`XR_OPT_RSTACK`, in `XR_OPT_P3B`): a leaf called from 8 sites 9.04 -> 5.12 host insns
   per guest insn (-43%), thumb-808 5.64 -> 5.40; a return whose inline cache always hit costs ~2 more (arm-calls 3.52
   -> 3.89); code 8.06 -> 9.12 bytes per guest byte [measured, qemu-aarch64 / static 808].
4. **Superblocks / traces**: blocks of 20-50 guest instructions along hot paths instead of 3.5; per-block fixed costs
   /5; room for flag liveness and register allocation. -15-25% executed.
   **Status 2026-12-01: conditional exits done** (`XR_OPT_TRACE`, in `XR_OPT_P3B`): blocks 3.5 -> 4.9 instructions,
   region 15.69 -> 13.59 bytes per guest byte; executed nearly unchanged because calls still end blocks. Next: go on
   after calls (the shadow stack's landing = the inline continuation).
   **Status 2026-12-02: traces across calls done** (speed round 3, `XR_OPT_CTRACE`, in `XR_OPT_P3B`;
   speed3-progress.md): a callee that returns within 12 instructions is lifted into its caller's block, its return a
   compare; 808 workload 4.95 -> 7.16 guest instructions per block (35% of blocks inline one), host code +2%, region
   -13% [measured statically, continuations of inlined calls left out: inferred]; executed thumb-808 5.36 -> 4.64,
   arm-calls 3.89 -> 2.77, thumb-poly-return 5.12 -> 3.73 [measured, qemu-aarch64]. Also fixed: inline caches first
   reached after their target existed were never filled. Next: nested callees, traces across svc (exec stubs).
5. **Branchless conditionals**: short conditional runs (ARM conditional ops) as csel/ccmp instead of branches.
   **Status 2026-12-01: not done** (speed round 2 ran out of time). Design: a prepass marks skips (fused CONDTEST +
   BRANCH_IFNOT ... LABEL) holding one instruction of pure ops ending in SET rN, turns off coalescing into rN there, and
   emits the value into a temp + `csel wN, wT, wN, cond`. Same instruction count as the fused `b.cond`; the gain is
   branch prediction on the A55/A75 only, so measure on the Pixel, not with the insn plugin.
   **Status 2026-12-02: built, off** (speed round 3, `XR_OPT_CSEL` 0x8000, not in `XR_OPT_P3B`): ARM conditional
   instructions and traces' short forward branches over one register-computing instruction become csel; same executed
   count on the PC, 3,097 conversions on the 808 workload (0.3% of guest instructions: Thumb-1 has none). Pixel: try
   `XLAT_OPTS` = P3B | 0x8000 with `perf stat -e branch-misses`.

Expected after 1-5: code ~4-6 bytes per guest byte, metadata ~1-3, executed ~2-3 host per guest instruction,
~35-60% of native speed [inferred].

## Later (documented opportunities, not now)

6. **Hot-code tier with whole-function analysis** (with P4 units and AOT): function boundaries, direct calls,
   guest registers kept in host registers across a function, dead guest-register writes dropped. -20-40% on hot code,
   paid once (persistent).
7. **Inline VFP with host floating point** (FPSCR semantics kept exact): 5-20x on float-heavy code (games, imaging).

8. **Code layout (owner's idea 2026-12-01)**: units rewritten at idle/shutdown sorted by hotness and chain order
   (BOLT / Pettis-Hansen style): a chained successor laid right after its block becomes a fall-through, hot blocks
   packed together (i-cache, iTLB: the A55 suffers most), a sorted unit loads/maps in one go. Est. 2-10% on the
   808's large footprint; overlaps with superblocks; done as a unit compaction step with use counts.

9. **Relocatable units (P4b)**: address constants in translated blocks recorded as base + offset (module code, its
   data/bss, imported DLLs), the unit identity from the unrelocated image, relocation applied at load. Units then match
   wherever the loader puts a module (removes the preferred-address [hack] in mcodeseg.cpp) and ROFS modules can be
   translated ahead of time. Folded literals that look like addresses are not folded in relocatable mode.
   **Status 2026-12-02: translator side done** (P4b subagent; `p4b-progress.md`): units of `XL_CODE_RELOCATABLE`
   modules keyed by the file identity, records by module offsets, every module-relative address listed
   (`XB_OPT_RELOC`) and moved at load; no literal folding at all for such units (pool words are loader-relocated);
   bounded open unit files (LRU, `unit_open_max`); unit names spell out the configuration; `tools/xlat/xlat_store.py`.
   PC: a load at another base 3.7-4.0 us per block vs 3.6-3.8 us at the same base vs 9.6 us to translate. Open: the
   kernel/nucleus side (file identity, data_base; drop the mcodeseg.cpp hint and the open-file-limit raise), the Pixel
   numbers, AOT units for ROFS modules, folding pool words the E32 relocation table leaves alone.

10. **Host-side overhead (the "Linux share", ~30% of CPU under load)** [measured 2026-12-02, Pixel, 808 translated]:
    idle phone with Calendar open: ~4000 syscalls/s: futex 2700/s (nanothread switches), tgkill + rt_sigreturn 335/s
    each (an interrupt suspends the current nanothread with a signal), getpid 335/s (fixed: cached), nanosleep 325/s
    (helper threads: h-sndpump 5 ms while the 808 keeps a stream running, h-display 10 ms, h-vsync 16.7 ms, h-tick).
    The running app thread took ~700 suspend signals/s. Next: per-interrupt-source counters; skip the suspend when the
    current nanothread is idle; event-driven display updates instead of a 10 ms poll; then the exec-call fast path
    (2.85M exec calls/min each leave translated code through the dispatcher).
    **Status 2026-12-02: exec-call fast path done** (speed round 3, `XR_OPT_SVCFAST`, in `XR_OPT_P3B`;
    speed3-progress.md): after exec the thread goes on in translated code unless the kernel moved it, a stop is pending
    or a region was retired meanwhile; svc-heavy bench 87.50 -> 52.13 host insns per guest insn, the 808 shape with an
    svc per 26 instructions 18.04 -> 12.46, no dispatcher pass per exec [measured, qemu-aarch64]. Pixel: not measured.

11. **Cleanup thread for flushes and store work (owner's idea 2026-12-02)**: a host thread on another core takes tasks
    from a ring buffer; the thread that hits the full cache only does what must be synchronous and queues the rest,
    and blocks only when the ring is full. A flush on the Pixel was 70 ms with the kernel's lock held (every Symbian
    thread stopped, ~4 frames), of which ~1 ms must stay synchronous: empty the hash and jump table, bump the epoch,
    give watched pages their protection back (0.2 ms), pick the next region (0.3 ms). The rest (marking ~390k blocks of
    the retired region dead, 69 ms) can be queued: the epoch rule already keeps a retired region from being reused
    until every thread has passed a quiescent point, so the cleanup only has to finish before region_pick may reuse
    it (a "cleaned" flag per region, waited on there). Same channel for the store: opening and indexing unit files
    ahead of use from the boot set (first use 5.8 ms under the lock), writing buffered records, eviction scans.
    Care: the dispatcher reads blocks without the lock, so what the cleaner writes must be invisible to readers
    (only blocks of a region no thread can enter); the fuzzer's schedule mode is the test for it. Alternative for
    the flush part only: no per-block mark at all, a block's death read from its region's state (rt/README.md
    "Flush cost").

## Already done

P3b (lock-free hits, chaining, inline caches), P4 (persistent units: second boot loads 187k blocks, translates 15
[measured, Pixel]), code-size round (shared stubs, flag liveness, literal folding, shared checks, immediate
addressing, inline exits through region trampolines: 25.9 -> ~10.2 bytes per guest byte [measured]).
