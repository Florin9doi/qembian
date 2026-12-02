# hosted-arm64: architecture

How the Nokia 808 (Symbian Belle FP2) runs on a 64-bit ARM host (the Pixel 3a) as one Linux process: the EKA2
kernel as native arm64 code, the phone's unmodified ARM32/Thumb user side through our own translator. This page is the
map; the contract is `plan.md`, every shortcut and open question is in `hacks.md`, speed work in `perf-roadmap.md`.

![hosted-arm64 overview](architecture.svg)

## The idea in five lines

1. **No CPU emulation of the kernel.** The EPL EKA2 kernel, our memory model, board variant and stand-in drivers are
   compiled for arm64 with 32-bit pointers (ILP32, GCC 14 `-mabi=ilp32`), so its structures keep the ARM32 layouts.
2. **The nucleus** is a small 64-bit program that reserves the low 4 GB, loads the kernel image there and is the
   kernel's only way to the host's memory map. It also hosts the translator (64-bit C).
3. **The phone's user code never runs natively.** The translator turns ARM32/Thumb blocks into arm64 code on first
   use, keeps them in a code cache and on disk, and calls the kernel directly for every exec call (`svc`).
4. **One address space, two views.** Guest addresses are 32-bit values; the kernel sees user memory at its own
   addresses, translated code at `guest_base + address`, where the kernel range is not mapped: the MMU does the
   user/kernel check that the phone's MMU did.
5. **Exactness first.** Faults, stops and self-modifying code give exactly the ARM state the phone would show; speed
   comes from caching and chaining around that, never from dropping it.

## Where everything lives in memory

| Range | What | Who maps it |
|---|---|---|
| `0x00400000` | EXE .data/.bss of the current process | memory model (switched per process) |
| `0x01000000 – 0x3f000000` | local window: per-process chunks (heaps, stacks), one memory file per process | memory model (`mlocal.cpp`) |
| `0x40000000 – 0x70000000` | user window: global chunks, user stacks, the RAM drive | memory model (`lxwin32.cpp`) |
| `0x70000000 – 0x78000000` | RAM-loaded code (ROFS, C:, E: EXEs and DLLs), page-allocated, freed on unload | `mcodeseg.cpp` |
| `0x78000000 – 0x7e000000` | RAM DLL static data | `mcodeseg.cpp` |
| `0x80000000 – ` | the ROM, execute in place, fixed addresses | the board (ROM image, copied into the user memfd) |
| `0xC0000000 – 0xD0000000` | kernel data, heaps, "anywhere" host mappings (top-down) | nucleus |
| `0xD0000000` | the kernel image (ILP32 arm64 code + data) | nucleus loader |
| above 4 GB | the nucleus, the translator's code cache and tables | Linux |
| `guest_base` (4 GB aligned) | the guest view: every mapping below `0xC0000000` again, same pages | nucleus (`nu_map_user`) |

Anonymous user memory is one sparse memfd at offset = address, so both views share pages; protection changes and
decommits go through the nucleus (`hprotect`, `hdiscard`) and apply to both.

## Two worlds, one thread

Every Symbian thread is one Linux thread. The nanokernel lets exactly one of them run Symbian code at a time; the
others wait in futexes or are parked inside a signal handler (an "interrupt" parks the current thread with a signal,
runs the ISR on a host thread, and lets it go). A user thread spends its life inside `xlat_run`:

```mermaid
sequenceDiagram
    autonumber
    participant K as EKA2 kernel (ILP32, native)
    participant N as nucleus (LP64)
    participant R as translator runtime (rt)
    participant C as translated code (code cache)
    K->>K: thread entry: guest context (r0-r15, cpsr, VFP) on its user stack
    K->>N: nu_call7(xlat_thread, ctx) then xlat_run(handle)
    N->>R: xr_run(thread)
    loop until the kernel must act
        R->>R: lookup pc (lock-free), else load a unit record, else translate
        R->>C: enter the block (guest registers pinned in host registers)
        C->>C: chained exits, inline caches, shadow return stack: no dispatcher
        C->>K: svc: xg_k_exec(ctx, n) — the exec call, on the same host stack
        K-->>C: return: exec fast path continues in translated code (unless r15 changed)
        C-->>R: exit to the dispatcher (miss, stop request, fault)
    end
    R-->>N: XR_FAULT (exact state) / XR_STOP
    N-->>K: NU_XLAT_FAULT → xg_k_exception: delivered as the ARM kernel does
```

The kernel's own services reach back into the nucleus through `nu_call7` with fixed-width arguments: map, unmap,
protect, discard (memory), and the translator's host calls (`xlat_init/thread/run/signal/invalidate/stop/stats/flush`).
Faults inside translated code arrive as Linux signals: the kernel's handler asks the nucleus first (`xlat_signal`),
which maps the host pc back to the guest instruction and resumes as an exact guest fault, or retries a write to a page
the translator protected.

## The translator

```mermaid
flowchart LR
    G["guest bytes<br/>(ROM, RAM code)"] --> D["decode<br/>(generated from arm.isa)"]
    D --> L["lift → IR<br/>traces, call traces,<br/>literal folding"]
    L --> V{"verify"}
    V --> E["a64 emitter<br/>pinned registers, flags in NZCV,<br/>shared stubs, guest-base access"]
    E --> CC[("code cache<br/>regions of XLAT_CACHE_MB, epochs")]
    CC --> U[("units on disk<br/>one file per module,<br/>relocatable, checksummed")]
    U -. "next run / next launch:<br/>load + relocate, no translation" .-> CC
    E -. "refused (full window, limit):<br/>lift again smaller" .-> L
```

| Module | Prefix | Job |
|---|---|---|
| `xlat/decode` | `xd_` | one ARM/Thumb instruction → a fully explicit form; tables generated from `arm.isa` |
| `xlat/ir` | `xi_` | linear IR with ARM semantics; the lifter (blocks, traces across conditional branches and short calls) |
| `xlat/helpers` | `xh_` | rare instructions in C: saturating/parallel arithmetic, VFP as integer softfloat with exact flags |
| `xlat/a64` | `xb_` | the arm64 back end: encoder, emitter, the JIT calling convention (`jit-abi.md`), stubs, fault tables |
| `xlat/rt` | `xr_` | the runtime: dispatcher, code cache, chaining, inline caches, epochs, page states, signals, stats |
| `xlat/unit` | `xu_` | persistent translation units: format, store, relocation |
| `xlat/eval` | `xe_` | the IR evaluator: tests only, the reference every emitted block is compared with |

**Register map while translated code runs:** guest r4–r11 in x19–x26 (callee-saved on both sides), r0–r3, r12–r14 in
x9–x15, the guest context in x27, the translator's per-thread block in x28, the guest view base in x8, guest flags in
the host NZCV, d0–d15 in v16–v23 / v8–v15. x18 is never touched (the kernel's resume stubs use it).

**What makes it fast** (each a switch, measured, in `XR_OPT_P3B` unless noted; numbers in `perf-roadmap.md`):

- chaining (a constant exit is a direct branch once its target exists) and inline caches for indirect exits
- a shadow return stack (returns jump straight back) and the exec fast path (exec calls continue in translated code)
- traces across conditional branches and short calls (blocks of ~7 guest instructions instead of 3.5)
- guest-base addressing (the MMU checks kernel addresses: no software check per access)
- compact code: shared fault/link stubs, flag liveness, literal folding (ROM), shared checks — host code went from
  25.9 to ~9 bytes per guest byte
- lazy metadata: fault tables are not kept; on a rare fault the block is emitted again to rebuild them
- branchless conditionals (`XR_OPT_CSEL`, off until measured on the Pixel)

## Code that changes

```mermaid
stateDiagram-v2
    [*] --> plain
    plain --> translated: a block is made from the page<br/>(writable page: write access taken away)
    translated --> plain: a write faults<br/>(drop the page's blocks, give write back, retry)
    plain --> volatile: the page flipped too often
    volatile --> volatile: blocks check their bytes before running
    translated --> plain: IMB, unload, remap, decommit<br/>(the memory model tells the engine)
```

ROM and loaded code are read-only for user code anyway, so they cost nothing. The memory model calls
`HostedGuestMemChanged` before it commits, decommits, remaps (process switch) or releases user memory.

## Persistence

```mermaid
flowchart TB
    subgraph kernel["kernel: code identity (never blocks)"]
      ROM["ROM: one identity<br/>(header checksum, time)"]
      RAM["RAM-loaded module: its FILE<br/>(name, UIDs, version, sizes)<br/>+ where it is now"]
    end
    kernel --> ID["xl_code_id"]
    ID --> F["unit file<br/>&lt;id&gt;-rel-v4-o&lt;opts&gt;-c&lt;code ver&gt;-b&lt;build&gt;-h&lt;back end&gt;.xu"]
    F --> LD["lookup miss → index by module offset<br/>→ verify guest bytes → copy + relocate<br/>→ register as if just translated"]
    F --> AP["new translation → appended<br/>(buffered, checksummed records)"]
```

- Units are keyed by the module's identity, the translator build, the emitter options and the back end: a cache from
  another build or switch set is never misused. Records are verified against guest memory when loaded.
- RAM-loaded modules (apps, ROFS DLLs) are relocatable: one unit serves wherever the loader puts the module.
- At most 64 unit files are open at once (LRU); `tools/xlat/xlat_store.py list|order|prune` manages a store.
- Every ROM module is its own unit (1684 in the 808's ROM), like every RAM-loaded module.
- The store has a disk budget (`XLAT_STORE_MB`, default 1024): unused units go least recently used first, the units
  recent boots needed last, units the run has open never (`store-budget.md`).

## The kernel side, briefly

- `src/hosted/nkern/linux/{,a64}`: the nanokernel's Linux platform (threads, scheduler hand-off, interrupts as
  signals, diversions, exceptions); `a64/` holds the arm64 stubs (diversion hook, exception trampoline).
- `src/hosted/kernel/linux/{,a64}`: the kernel platform (exec dispatch, `Exc::Dispatch` delivering exceptions to user
  handlers as the ARM kernel does, supervisor calls run through the translator).
- `src/hosted/memmodel/linux`: the memory model (user and local windows, code segments, page rights for the
  translator, code identities).
- `src/hosted/guest`: the user-mode interface `guest.h` (`xg_engine`, `xg_context`, `xg_k_*`), `guest/xlat` the arm64
  engine that forwards to the nucleus, `guest/native` the ARM32 build's native engine (same interface).
- `src/hosted/nucleus`: the loader, the low-memory map and its guest view, the store, the translator's host calls.
- `src/hosted/variant`, `src/standins`: the board and the stand-in drivers (built into the kernel image).

The 32-bit ARM build (`htest`, the owner's earlier phone) shares everything above the CPU directories and runs the
same user code natively through `guest/native`.

## On the Pixel

| | |
|---|---|
| Unit | `qembian.service` at boot (since 2026-12-02 the drop-in `qembian.service.d/a64.conf`, `tools/hosted/pixel/qembian-a64.conf`, points it at `/opt/qembian/a64/run.sh`: the bundle copy with the a64 `kn_efile`; `qembian-mode symbian\|phosh` still switches it) |
| Drives | `/var/lib/qembian-a64-drives` (persistent, its own) |
| Translation store | `/var/lib/qembian-a64-xlat` (`XLAT_STORE`) |
| Display / input | the GL server on the panel (KMS), touch and buttons through it |
| Knobs | `XLAT_STORE_MB` (disk budget, decimal, default 1024), `XLAT_STORE_BOOT_S`, `XLAT_CACHE_MB` (decimal, default 64; the phone uses 128), `XLAT_OPTS` (hex switch set, bisecting), `XLAT_PLAIN=1`, `XLAT_PERFMAP=1` (perf names translated code by guest pc), `NUCLEUS_NOMIRROR=1` |
| Counters | `XLAT:` lines in the phone log every 60 s (translations, cache, units, chaining, exec fast path, faults) |
| Tools | `tools/xlat/xlat_metrics.py` (what ran, per module, hot guest functions from a perf report), `tools/xlat/xlat_store.py` |

## Numbers (Pixel 3a, the 808 translated, 2026-12-02)

| | |
|---|---|
| Boot to Wserv | ~10 s (from the store), ~11 s (empty store) |
| Second boot | 131k blocks loaded from disk in 1.2 s, ~10 translated |
| Host code | ~9× the guest bytes (was ~30× at the first boot) |
| Dispatcher | ~7k passes/s in a boot (was 3.6M/s in the plain configuration) |
| Exec calls | ~500k per minute continued in translated code, none through the dispatcher |
| Correctness | kn_efile 60 checks; the home screen, apps, device manager on the panel |

## Testing

Everything translator-side runs on the PC under qemu-aarch64 (`tests/xlat_*.py`: decoder against llvm-mc, IR against
qemu-arm as an ARM1176 oracle, the JIT against the evaluator for every switch alone and together, runtime, units,
relocation, sizes, benches). The kernel side runs in the htest VM (`tools/hosted/htest.py --arch a64`, a QEMU arm64
VM without 32-bit support) and on the Pixel as test-mode boots (`kn_efile` with a probe, beside the phone).
