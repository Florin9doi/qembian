# Hosted GL path on the Pixel 3a: performance design (2026-11-28)

Design only: written from the code and the measurements in `pixel-3a-native-plan.md` (progress log, 2026-11-28),
no runs. [V] = read in the cited code, [I] = inferred (reasoning or an estimate, not measured).
Target: home swipe / list scroll near 60 fps, Menu open < 150 ms on the 808 at 3x (1080x1920).

Files: board side `src/hosted/variant/hgl.cpp`; server `src/hosted/glserver/glserver.c`; channel
`src/hosted/include/board/syborg_glchan.h`; device `src/qemu-syborg/hw/arm/syborg_gl.c`; host VG/EGL `src/syvg/`
(RI patched by `src/syvg/patches/`, built tree `build/syvg/ri/`); guest stubs `src/khr/`; memory model
`src/hosted/memmodel/linux/`.

## 1. Where the time goes (what the code says about the numbers)

| Evidence | Cause in the code |
|---|---|
| 0.5-0.7 ms per memory callback | A request that is not answered within 200 spin iterations (a few us) blocks on `GlSem` [V hgl.cpp Request]. From then on the helper never serves a callback itself; each callback goes: server writes CB_SEQ -> `h-glhelper` notices by polling (4000 spins, then 20 us sleeps) -> `HostedRaiseIrq(KGlIrq)` -> futex wake of `h-irq` -> ISR -> IDFC -> `GlSem.Signal` -> the requester is scheduled -> `ServeCallback` (a `process_vm_readv` on itself into the channel) -> the server notices by polling (`wait_eq`: 4000 spins, then 20 us sleeps). Four thread hand-overs and two polled stages [V]. |
| eglChooseConfig 20-30 ms a call | `attribs()` reads the attribute list **4 bytes per `syvg_guest_read`**, key and value separately [V syvg_egl.cpp:347-365]. The list is not in the prefetched areas (only the kick descriptor and the command buffer are [V hgl.cpp PrefetchKick]), so every word is a callback: ~20 pairs = ~40 callbacks x 0.6 ms [I]. The matching itself (`chooseConfigs`) is not the cost [I]. |
| vgAppendPathData 0.2-1.1 s per 5 s | Not queued: its `pathData` size needs the path's datatype, which only the host knows (`'(' in size expression` -> synchronous) [V tools/gen-vg2.py SIZES/queued]. Each call = 1 round trip + 2 callbacks (segments, coordinates) [V vg2 `GuestBuf`]. NVG icon decoding does CreatePath + AppendPathData per shape [I]. |
| "vgSetPaint(23)" 0.06-0.17 s | Function 23 is **vgGetMatrix** (vgSetPaint is 53) [V vg2_fn.h]. So these are misses of the guest matrix shadow (after vgRotate, unknown mode [V vgshadow.cpp header]); each miss costs a round trip and one callback, because `GuestBuf` reads an output area before writing it (`(void)in`) [V vg2.cpp GuestBuf]. |
| vgClearImage up to 0.77 s per 5 s | `Image::clear` = `khrHostSync` (read the texture back if the host copy is newer) + `writePixel` per pixel (colour packed per pixel, float) [V build/syvg/ri/riImage.cpp:618-644]. ~100-200 ms per 2 Mpx clear [I]; the image is then uploaded again at its next draw (`khrHostImage`, generation changed) [V vghost.cpp]. |
| eglCreatePbufferFromClientBuffer 0.06-0.56 s | `attribs()` (callbacks, as above) + `khrHostImageTarget`: `khrHostImage(img)` uploads the whole CPU image if its generation moved (typically right after vgClearImage), then SYGL_SURF + a copy fill [V vghost.cpp khrHostImageTarget]. Most of it is the consequence of the CPU clear [I]. |
| vgDrawPath -> `Path::fill` on the CPU | **Not rasterisation**: the RI's rasteriser is replaced, `Rasterizer::fill` only emits SYGL_VG_FILL [V vgraster.cpp, scripts/build-syvg.sh:26]. A fill into a drawable without a host surface is not drawn at all (logged), never CPU-rasterised [V vgraster.cpp fill]. The CPU time is the RI's tessellation: **every curve becomes 256 segments** (`RI_NUM_TESSELLATED_SEGMENTS 256`, quads, cubics, arcs [V riDefs.h:125, riPath.cpp:2012/2076/2244]), each an edge of 4 floats in the command and a stencil triangle on the GPU. |
| vgGetPixels up to 0.22 s | `khrHostRead`: glReadPixels of whole surface rows (SYGL_READ) into the CPU image [V vghost.cpp khrHostRead]; the image is uploaded again when drawn. A GPU -> CPU -> GPU trip that also stalls the GPU queue. |
| glserver: now_ns 14%, nanosleep 11% | The idle loop and `wait_eq` poll: 4000 spins with a `clock_gettime` each (main loop: `qemu_clock_get_ms` per iteration), then 20 us `nanosleep`s (real ~70 us with the default 50 us timer slack [I]) [V glserver.c main loop, wait_eq]. |
| h-glhelper 2.5 s CPU / 26 s | Its loop spins 4000 times then sleeps 20 us while a requester is blocked, 100 us-1 ms otherwise [V hgl.cpp HelperThread]. |
| memcpy 11% | vgImageSubData data: guest -> channel DATA (board) -> `GuestBuf` (server) -> RI image (blit) -> SYGL_TEX command words (`UploadFast`) -> glTexSubImage. Five copies of every uploaded pixel [V]. |

Already there, not to be redesigned: void VG calls with fixed-size inputs are queued in the guest (`khrVgPost`) and
sent with the next call that needs an answer [V src/khr/vg2call.cpp]; a kick is one round trip (PID/FLAGS deferred,
KICK's result cached for the read) [V hgl.cpp, d_display.cpp ctl 0x7f12]; all kicks are serialised by d_display's
`GlLock` mutex, so the channel carries one request at a time [V d_display.cpp:338-345].

A budget for the worst measured second [I, from GLSTAT]: server busy 711 ms (322 of it callback waits), plus
490 round trips x ~0.3-0.5 ms of polled hand-overs = 150-250 ms, plus the guest's own ~80 ms: the pipe is
saturated. Removing callbacks, hand-over latency and the CPU image clears leaves ~250-400 ms of work per second,
i.e. 2.5-4 times the frame rate. That alone may not reach 60 fps: steps 7-9 and a new measurement decide.

## 2. Order of work

| # | Change | Effort | Expected gain | Section |
|---|---|---|---|---|
| 0 | Measurement first: callbacks by op and by VG/EGL function, kick enders, round-trip latency histogram; CPU governor check | 1 h | none; decides 6-9 | 3 |
| 1 | Host-only callback cuts: attribute lists read in one piece; output buffers not read first | 1 h | eglChooseConfig 20-30 ms -> ~1 ms; vgGetMatrix misses and getters lose their callback | 4 |
| 2 | Direct guest memory reads by the server (`process_vm_readv`, guarded by an address-space sequence word); physical windows direct both ways | 0.5 day | callbacks ~450/s -> near 0: -58..322 ms/s; vgAppendPathData 0.2-1.1 s -> < 0.05 s per 5 s; 2 copies fewer per uploaded pixel | 5 |
| 3 | Futex bells instead of polling, bounded spins, big-core placement, cpufreq/cpuidle | 0.5 day | round trip ~0.3-0.5 ms -> 30-80 us [I]: -60..200 ms/s; h-glhelper 2.5 s -> ~0 CPU; glserver idle CPU -> ~0 | 6 |
| 4 | Image clears: packed-value fill, no read-back before a full overwrite | 2 h | vgClearImage 100-200 ms -> 3-5 ms per 2 Mpx; Menu open loses its largest single stall | 7.1 |
| 5 | Frame pacing phase-locked to the panel's vblank; a pending flip no longer blocks the server | 3 h | smoothness (no beat between the 60 Hz software grid and the panel), no 16 ms server stalls | 8 |
| 6 | GPU-resident image operations: clear on the texture, vgGetPixels as a GPU copy | 1 day | removes 2 Mpx uploads/read-backs (10-30 ms each) around every off-screen image | 7.2 |
| 7 | Adaptive tessellation (curve segments by on-screen size instead of 256) | 0.5 day | vgDrawPath CPU and edge count / GPU stencil work down 4-10x for curved paths | 7.3 |
| 8 | Only if step 0 still shows them as kick enders: vgAppendPathData and creates without a reply | 1 day, rule question | saves 2 round trips per NVG shape (~40 us each after step 3) | 9 |

Steps 1-5 are tonight's set. Each is independent and has an off switch; measure after each with
`tools/hosted/pixel/uiload.py` (frames per step), glserver's GLSTAT line and "host ms by function".

## 3. Step 0: measurement that is missing

- glserver `Stat`: count callbacks by op (READ_VIRT/WRITE_VIRT/READ_PHYS/WRITE_PHYS) and bytes; today only the total
  is printed. Whether physical callbacks (compose layers, command buffers) matter is **not known**.
- Callbacks per VG/EGL function: in `syborg_gl.c` next to `syborg_gl_fn_ns` add `syborg_gl_fn_cb[192]`, incremented
  through a hook the shim sets (glserver counts in `gs_mem`); print with the "host ms by function" line.
- Kick enders are already counted (`st_end[160]`, "kicks ended by VG fn" [V syborg_gl.c:164]): record them in the
  uiload run; they are the input for step 8.
- Board: GLSTAT already prints "us per request" [V hgl.cpp HostedGlStat]; add a 6-bucket histogram
  (<50 us, <100, <200, <500, <1 ms, more) split by "answered in the spin / blocked".
- On the phone, once: `cat /sys/devices/system/cpu/cpufreq/policy*/scaling_governor` and
  `/sys/devices/system/cpu/cpu7/cpuidle/state*/{name,latency}`. If the governor is schedutil, short bursty threads
  (ours, by construction) run far below 2.0 GHz [I]: see 6.4. **Not settled here**: nothing in
  `tools/hosted/pixel/` sets a governor, affinity or `HPIN` for the service [V grep; the service file was not read
  in full].

## 4. Step 1: host-only callback cuts (also help QEMU and the VM)

1. `src/syvg/syvg_egl.cpp attribs()`: read the list in one piece. Read `min(256 words, bytes to the end of the
   4 KB page of va)`; if EGL_NONE is not inside, read on from the next page. A read never crosses into a page the
   word-by-word code would not have touched before the terminator, so a list at the end of a mapping still works;
   if a chunk read fails, fall back to the present word loop. 40 callbacks -> 1.
2. `src/syvg/vg2.cpp GuestBuf`: honour `in`. Read first only for inputs and for image outputs (those with a
   `back` expression: bytes between rows must survive the write-back [V comment in GuestBuf]). Generator
   (`tools/gen-vg2.py` line ~197): pass a third state "out, no read" for outputs without the image helper
   (vgGetMatrix, vgGetfv/iv, vgGetParameterfv/iv, bounds, vguComputeWarp*). Trap: today a call the RI refuses writes back the bytes it read, i.e.
   leaves guest memory unchanged; a buffer that was not read would write garbage. Rule: fill the unread buffer
   with a sentinel pattern copy (keep a second copy), and after the call write back only if the buffer differs
   from the sentinel copy (the RI wrote something). A refused call then writes nothing, as now.
3. `syvg_egl.cpp:1175`: a name read one byte per call (`syvg_guest_read(a[0] + i, &name[i], 1)`,
   eglGetProcAddress): same page-bounded chunk. Rare; do it with the same helper.

Gain: eglChooseConfig 0.2-1.1 s per 5 s -> ~0.01-0.03 s; fn 23 (vgGetMatrix misses) halves.
Tests: `tests/glserver_test.py` gets a case "egl_attribs_one_callback": an eglChooseConfig kick with a 12-pair
list in fake guest memory, callbacks counted by the test's `serve_callbacks` <= 2, same configs as before; a list
whose terminator is the last word of a page with the next page unreadable (the fake RAM refuses it) still succeeds.
"vg_getmatrix_no_read_callback": vgGetMatrix through a kick: no READ_VIRT callback for the output pointer, 9 floats
written; a failing call (no context) leaves the 36 bytes unchanged.

## 5. Step 2: guest memory without callbacks

### 5.1 What the memory model allows

- All Symbian processes share one Linux address space. A user virtual address means the requester's memory only
  while the requester's process is the one "in place": local chunks (heaps, stacks, our command chunk) can be
  displaced by another process's chunk at the same address, EXE data is copied in and out, DLL data is remapped or
  copied, all in `MM::DoProcessSwitch` with the kernel locked [V mutils.cpp:166-213, mlocal.cpp header].
- A commit maps pages only when its process is the live one (`map = LiveSpace == s`) [V mlocal.cpp:410-411], so a
  non-running process cannot displace the live process's pages outside a switch [I for the remaining paths].
- A switch to a kernel thread does not change the address space (`proc == K::TheKernelProcess` returns early)
  [V mutils.cpp:176].
- Can a switch happen while a request is outstanding? **Yes**, as soon as the requester blocks on `GlSem`
  (interrupts on, other threads run) [V hgl.cpp]. Not during the first spin (interrupts off). That is why the
  helper refuses callbacks while `BlockedSeq` is set and wakes the requester instead.
- The local window's truth is the process's memfd at offset `va - KLocalWindowLo`; mappings are MAP_SHARED views
  of it [V mlocal.cpp MapRun]. Physical windows (board RAM memfd, 32 MB at 0x20000000) are mapped once at a fixed
  linear address for the life of the process [V hboard.cpp BoardRamInit].

### 5.2 Design: validated direct reads; writes stay in the log

**Reads (virtual).** The server reads with `process_vm_readv(board_pid, ...)` and validates with a sequence word
the board keeps:

- New channel words `GLCHAN_W_AS_SEQ`, `GLCHAN_W_AS_PID`. `MM::DoProcessSwitch`, after its two early returns:
  `AS_SEQ++` (odd), ... the existing switch ..., `AS_PID = proc->iId`, `AS_SEQ++` (even). The memory model does
  not know the channel: it writes through `volatile TUint32* HostedAsWords` (two static words by default);
  `HostedGlAttach` points it at the channel words (copying the current values) [design].
  `REQ_PID` is the same id (`iOwningProcess->iId`) [V hgl.cpp Request].
- Server, `gs_mem` for `GLCHAN_CB_READ_VIRT` after the prefetch lookup misses and only inside a request:
  `s1 = AS_SEQ; if (even(s1) && AS_PID == REQ_PID) { process_vm_readv; if (full length && AS_SEQ == s1) -> overlay
  the request's write log (below), done }`; anything else -> the callback as today. A read that raced with a
  switch is discarded, never used [seqlock]. Unmapped or decommitted memory gives a short count -> the callback
  path, which returns the authoritative error.
- Read-after-write inside one request: logged writes are not in guest memory yet. `wlog_add` already patches the
  prefetched copies [V glserver.c]; direct reads need the same: keep the request's log entries in a small array
  (addr, len, pointer into the log) and copy overlapping bytes, in order, over what was read. Above 256 entries
  keep only an address range and take the callback path for reads inside it (the board applies the log before
  serving [V hgl.cpp ServeCallback]).
- When the direct read is refused because another process is in place (the requester blocked and somebody else
  ran), the callback wakes the requester, which switches it in: the next reads of the same request are direct
  again. Expected to be the minority: Symbian threads use ~8% of a core [I]. If step 0's counters still show many
  virtual callbacks, the second tier is to read local-window addresses from the requester's memfd
  (`/proc/<pid>/fd/<n>` opened by the server, `pread` at `va - KLocalWindowLo`; valid whoever is in place);
  deviation: an uncommitted address reads zeros instead of failing. Not tonight.

**Writes (virtual): unchanged.** A direct write cannot be validated afterwards (a switch between the check and the
write puts the bytes into another process). The write log costs no round trip already (1000-3000 logged writes/s
with no callback [V evidence, wlog_add]). Writes larger than the 8 MB log stay callbacks (vgReadPixels /
vgGetImageSubData of big images: rare [I]).

**Physical reads and writes: direct both ways.** They do not depend on the process. The board publishes its
windows in the channel (`GLCHAN_W_PHYSWIN_N`, then {phys, size, linear} triples, up to 8); the server serves
READ_PHYS/WRITE_PHYS inside a published window with `process_vm_readv/writev` at `linear + (addr - phys)` and
falls back to the callback otherwise. The board adds a window to the table the first time a callback hits it
(`HostedPhysicalToLinear` succeeded), so no enumeration API is needed. This also takes the helper thread out of the
composed-frame path (callbacks outside a request) [V hgl.cpp HelperThread serves them today].

**Enabling it (same kernel only).** In the test VM the two sides are in different kernels (ivshmem), so this must
be negotiated:
- board at attach: `prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY)` (Yama; harmless without it), then publishes
  `GLCHAN_W_BOARD_PID`, a random nonce and the address of a private word holding the same nonce;
- server: started with `--same-host` (qembian.service; implied by `--kms`), reads that word with
  `process_vm_readv`; equal to the nonce -> direct access on, else off for good (logged once);
- `SYBORG_GL_NO_DIRECT`-style switch: glserver `--no-direct` / env `GLDIRECT=0`, for before/after numbers.

What must be pinned: nothing. No mapping of guest pages is kept across a switch; every read is a copy validated by
`AS_SEQ`. (Mapping guest pages into the server, as QEMU's `user_map_read` does, would need pinning against
displacement and is not proposed.)

Traps:
- `process_vm_readv` needs ptrace access: root or same uid + Yama's `PR_SET_PTRACER`. If the nonce read fails,
  the feature is off and everything works as today.
- The board is a 32-bit process; addresses are u32 on both sides, the syscall on the 64-bit side takes them as is.
- Another thread of the requester's own process may change the memory during a request. This is the app's own
  race, the same on QEMU and on the phone.
- `AS_SEQ` must be written with the kernel locked on the switching thread only (it is: DoProcessSwitch) and with
  release ordering; the server loads with acquire.
- The first spin phase (interrupts off): no switch is possible, the check passes trivially.
- Do not skip `ApplyWlog` ordering: the board still applies the log after the response and before any callback.

Gain: callbacks 68-449/s -> the few that race a switch; -58..322 ms/s of server time; vgAppendPathData, the
getters and vgImageSubData lose their hand-overs; two memcpy passes less per uploaded pixel (guest -> `GuestBuf`
directly). Expected per read: one syscall, 1-3 us + the copy [I].

Tests:
- `tests/glserver_test.py` "direct_read_seqlock": the test (the fake board) maps a buffer below 4 GB
  (`mmap` with a fixed low address through ctypes), publishes pid/nonce, issues a kick whose command reads it
  (vgSetfv synchronous path or an EGL attribute list): 0 callbacks. Then: `AS_PID` of another process -> callback
  taken; `AS_SEQ` odd -> callback taken; a thread flipping `AS_SEQ` during a large read -> either the callback or
  correct data, never the bytes of the "other process" (the test swaps the buffer's contents with the flip).
- "direct_read_sees_logged_write": a request that writes a guest word and reads it back gets the new value.
- "direct_phys": a kernel-run batch in fake physical RAM runs with 0 callbacks once the window is published; an
  address outside every window still calls back.
- Board: `src/hosted/tests/kn_efile.cpp` "local window" case extended: after each forced displacement and switch,
  `AS_SEQ` is even and `AS_PID` names the process in place; `kn_gl` (htest --gl) run with and without `GLDIRECT=0`.
- Regression named for the VM: "glchan_direct_off_without_same_host": no `--same-host` -> no `process_vm_readv` call.

## 6. Step 3: the transport without polling

### 6.1 Bells

Shared futexes (no FUTEX_PRIVATE) on words of the mapped file work across the two processes and across 32/64 bit;
the board already has `hfutex_wait/wake` for shared memory [V src/hosted/rt/hrt.h:73-80].

New words (channel v4; the server still accepts a v3 board by feature bits, so `GLCHAN_VERSION` can stay 3 with
`GLCHAN_W_FEAT_SERVER` / `GLCHAN_W_FEAT_BOARD` words: old boards read zeros):

| Word | Written by | Meaning |
|---|---|---|
| `SRV_BELL` | board (request posted, callback done), server's own input thread (redraw, screenshot) | bumped, then `FUTEX_WAKE` if `SRV_WAITING` |
| `SRV_WAITING` | server | 1 while it sleeps in `FUTEX_WAIT(SRV_BELL)` |
| `BRD_BELL` | server (response posted, callback posted) | bumped, then `FUTEX_WAKE` if `BRD_WAITING` |
| `BRD_WAITING` | board (`h-glhelper`) | 1 while the helper sleeps in `FUTEX_WAIT(BRD_BELL)` |

Sleep side: `WAITING = 1` (seq_cst); re-check the condition and the bell value; `FUTEX_WAIT(bell, value, timeout)`;
`WAITING = 0`. Wake side: bump the bell (seq_cst), then load `WAITING` and wake only if set. The store/load pairs
on both sides must be sequentially consistent (Dekker); with release/acquire only, a wake can be lost. Every wait
has a timeout (server: next timer / expected flip, at most 100 ms; helper: 100 ms) so a lost wake is a hiccup, not
a hang.

- Server main loop (`glserver.c main`): after a request, spin at most ~100 us (requests come in bursts; a
  `clock_gettime` every 64 iterations, not each one), then wait on `SRV_BELL` with the timeout
  `min(next_timer_ms, expected flip completion, 100 ms)`. `kms_events(0)`, screenshot and `KmsRedraw` checks run
  after each wake; the input thread bumps `SRV_BELL` when it sets `KmsRedraw`.
- `wait_eq` (callbacks): spin ~50 us, then wait on `SRV_BELL` (the board bumps it when it sets `CB_DONE`).
- Board `Request`: bump `SRV_BELL` after `REQ_SEQ`. Spin phase: bounded by time, not iterations: up to
  `GLSPINUS` (default 60 us, env, hex as the other htest values) with interrupts off, then block as today. Most
  calls that need an answer are short on the server (getters, creates, vgAppendPathData after step 2) and are
  answered inside the spin: no helper, no IRQ, no IDFC. Total interrupts-off time is bounded by 60 us x requests/s
  (< 30 ms/s at 490/s); the 2026-11-13 starvation came from whole requests (tens of ms) spinning [V roadmap.md:353].
- `h-glhelper`: no spinning. With a blocked requester: wait on `BRD_BELL`, then raise `KGlIrq` as today if a
  callback or the answer is there. Without one: wait on `BRD_BELL` and serve callbacks (after step 2 these are
  rare). The chain helper -> `h-irq` (futex) -> ISR -> IDFC -> semaphore stays [V hboard.cpp HostedRaiseIrq]; it is
  only walked for requests longer than the spin.
- Enabling: the server sets `FEAT_SERVER.FUTEX` with `--same-host`; the board enables it only if
  `hfutex_wake(&BRD_BELL, 0)` returns >= 0. On the VM's ivshmem BAR mapping (VM_PFNMAP, pages that cannot be
  pinned [V hgl.cpp comment on process_vm]) the futex call fails [I] and both sides keep today's polling loops,
  unchanged. Env `GLFUTEX=0` forces polling.

### 6.2 Expected latency [I]

| Path | Now | After |
|---|---|---|
| request picked up by the server | 0 (still spinning, < 0.4 ms after its last work) or ~70-100 us (20 us nanosleep + slack), 1 ms+ when long idle | 0 (spinning, < 100 us after its last work) or one futex wake: 15-40 us on an idle big core |
| answer back, short call | block: helper poll + h-irq + IDFC: ~200-400 us | caught in the 60 us spin: < 5 us |
| answer back, long call (> 60 us) | same ~200-400 us | helper futex + h-irq futex + schedule: 60-150 us |
| memory callback | 500-700 us [measured] | rare after step 2; 100-200 us |
| round trip total, typical | ~300-500 us | 30-80 us |

At 230-490 round trips/s: 70-250 ms/s -> 10-40 ms/s.

### 6.3 Placement

The SoC has two big cores (6, 7). Nanothreads are pinned to one CPU by `HPIN`, helpers to all the others
[V lxhost.cpp LxPinTo].
- Nanothreads: CPU 7 (`HPIN=7`; check that the service sets it: step 0).
- glserver main thread: CPU 6 (`sched_setaffinity` at start, `--cpu N`, default the second-highest capacity CPU
  read from `/sys/devices/system/cpu/cpu*/cpu_capacity`). Its input thread: unpinned minus 6 and 7.
- `h-glhelper` and `h-irq`: first try as now (CPUs 0-6); then pin both to CPU 6: when the server posts an answer
  it goes to sleep, so 6 is free exactly when the helper must run, and the wake stays on a warm big core. Keep the
  variant with the better "blocked" latency histogram (step 0). `h-tick` and the display thread: little cores.
- While the requester spins (CPU 7) and the server works (CPU 6) both big cores are busy by design; this is the
  case the spin is for.

### 6.4 Frequency and idle states

- cpufreq: threads that run for 20-100 us and sleep never raise schedutil's estimate. Options, cheapest first:
  `policy6` governor `performance` while Symbian mode is on (`qembian-mode`), or `sched_setattr` with
  `SCHED_FLAG_UTIL_CLAMP_MIN` = 1024 for the glserver main thread and the nanothreads. Take the governor tonight
  (one line in `qembian-mode`, restored by `qembian-mode phosh`).
- cpuidle: a futex wake into a deep idle state costs hundreds of us. glserver holds `/dev/cpu_dma_latency` open
  with a small value (e.g. 50 us) while requests arrive (opened at the first request, closed after 2 s without
  one), so idle power is unchanged when the phone shows a still screen.

Gain: unknown until measured; on this class of SoC a factor 1.5-2 on short bursts is common [I].

Tests: `tests/glserver_test.py` "bell_wakes_server": with `--same-host`, 200 register reads spaced 5 ms apart:
median round trip < 300 us on the PC (was ~70 us+ of sleep quanta; the bound is loose for CI) and the server's
CPU time over 2 s idle < 20 ms (`/proc/<pid>/stat`; was a spinning/1 ms-polling loop). "bell_lost_wake": the test
never wakes; the server still answers within its timeout (100 ms). "polling_without_feature": no `--same-host`:
the old path, same results. Board: `kn_gl` under `GLFUTEX=0/1` and `GLSPINUS=0/3c`; the existing
`HostedGlBlocked` counter must drop (most requests answered in the spin).

## 7. Hot functions

### 7.1 Step 4: image clears on the CPU, done properly (RI patch 0017)

`Image::clear` (riImage.cpp:618):
1. If the rectangle covers the whole image: no `khrHostSync` (nothing of the old pixels survives): set
   `root()->m_hostAhead = false` unless the image is a live render target (`m_hostLive`: then the clear must go to
   the target: use `khrHostClear` on the target surface when one exists, else keep today's path). Same rule in
   `Image::blit(const Image&)` and `Image::blit(const Surface*)` for a destination rectangle that covers the whole
   image, non-child images only.
2. Fill by packed value: convert and pack the colour once (the same `Color::pack` `writePixel` uses), then write
   rows by pixel size (1, 2, 4 bytes; 1-bit and 4-bit formats keep the old loop). Bit-exact with the old code by
   construction.

Gain: 100-200 ms -> 3-5 ms per 2 Mpx clear [I]; the read-back before a full clear (10-30 ms on the GPU) disappears.
The later upload (10-20 ms) remains until 7.2.
Test: `tests/vg_blit_fast_test.py`'s method: `tests/vg_clear_fast_test.py`, every image format x 5 colours x
(full, partial, clipped, empty) rectangles compared byte for byte with the unpatched loop compiled from the
pristine RI source; named "vgClearImage per-pixel pack: 2 Mpx clear took 100+ ms".

### 7.2 Step 6: images that stay on the GPU

The flags exist: `m_hostGen` (texture holds generation N), `m_hostAhead` (texture newer than the CPU copy),
`m_hostLive` (bound as a render target) [V patches 0002/0005, vghost.cpp]. Missing are host-side operations, so
every CPU-side operation pulls the pixels down and pushes them up again.

- New device command `SYGL_TEX_CLEAR` (key, w, h, x, y, cw, ch, abgr-premultiplied word): creates the texture if
  needed, attaches it to a scratch FBO, scissored `glClear`. `Image::clear` uses it when the image is not a child,
  has no live target and (the clear is full, or the texture is current: `m_hostGen == generation()` or
  `m_hostAhead`); then `touched()`, `m_hostGen = generation()`, `m_hostAhead = true`. The colour word must be what
  an upload of the CPU-cleared image would give: compute it by clearing a 1x1 image of the same format with the
  CPU path and converting it with the upload's conversion (`UploadFast` / blit to sABGR_8888_PRE): identical
  pixels by construction.
- vgGetPixels (`Image::blit(const Surface*)` -> `khrHostRead`): when the destination is a non-child image of
  format sARGB_8888_PRE (others lose or change bits in the texture's canonical format: keep the read-back) and the
  source is a host surface: `SYGL_VG_SURF2TEX` for the whole-surface case (exists: glCopyTexImage2D
  [V syborg_gl.c vg_surf2tex]) or a new rectangle form (`glCopyTexSubImage2D` after `khrHostImage(img)` made the
  texture current); then the same three flag updates. No glReadPixels, no upload.
- CPU readers keep working: `khrHostSync` reads the texture back on demand (`SYGL_VG_TEXREAD`) exactly as for
  images that were render targets.
- Both new commands go into `syborg_gl_proto.h` and the device, so QEMU gets them too ("full API on the host").

Traps: child images (share the parent's memory: excluded); MSAA surfaces must be resolved before the copy (use the
path `vg_surf2tex`/`bind_read` uses); row order (the RI stores bottom-up, `khrHostRead` documents it): compare
against the read-back path pixel for pixel in the test; an image in use as a paint pattern or glyph follows the
same generation rule and needs no extra work [I].
Gain: per off-screen 2 Mpx image: -1 upload (10-20 ms) per clear, -1 read-back and -1 upload per vgGetPixels.
Tests: `tests/glserver_test.py`-style host test through SYGL_VG2 calls: clear an image, draw it, read the surface:
equal to the CPU path for the same calls (env `SYVG_GPU_IMAGES=0` gives the reference); vgGetPixels then
vgGetImageSubData returns the surface's pixels; upload counter (`syvg_subdata_pixels`-style counter for SYGL_TEX
words) is 0 for the sequence create/clear/pbuffer/draw.

### 7.3 Step 7: tessellation

`RI_NUM_TESSELLATED_SEGMENTS` 256 for every quad, cubic and arc. Patch riPath.cpp at its three uses: segments =
clamp(ceil(k * sqrt(L)), 4, 256) where L is the control polygon's length (ellipse: the larger radius) in surface
pixels after `pathToSurface`, k chosen for a chord error <= 0.1 px (start with k = 2, i.e. a 100 px curve gets 20
segments). Icons at 3x are mostly curves of 10-100 px: 256 -> 8-20 segments, so `Path::tessellate` time, command
words and stencil triangles fall by ~10x for curved paths [I].
Traps: stroking uses the same flattening (joins between very short segments change slightly); dashing depends on
accumulated length: keep 256 when the stroke has a dash pattern. Pixels change within anti-aliasing noise: verify
with `tools/ui_compare.py` screenshots and an edge-count statistic, not bit-exactness.
Test: host unit test: a circle of radius 5, 50, 500 px: edge counts within the clamp and max radial error
<= 0.1 px; dashed stroke: edge count unchanged from the pristine RI.

### 7.4 Not proposed

- A guest-side cache for eglChooseConfig: the cost is the callbacks (section 4), not the matching; a cache would put EGL
  state in the guest (owner rule).
- vgAppendPathData itself is cheap in the RI; after steps 1-3 its cost is one short round trip (section 9).

## 8. Step 5: frame pacing and the page flip

Now [V]: an EGL window swap (SYGL_VG_PRESENT) is answered at the next multiple of 16.67 ms of CLOCK_MONOTONIC
(sleep + a 150 us busy tail, in the server's only thread, glserver.c after the request). The compose that follows
draws the screen and calls `kms_after_swap`, which **blocks in `kms_events(1)`** until the previous flip's event
(up to one refresh; 100 ms timeout) before `drmModePageFlip`. The software grid has an arbitrary phase against the
panel's vblank: when compose lands near a vblank, frames alternate between "flip free" and "wait a refresh", and
while the server waits nobody's GL request is served (one channel, `GlLock`).

Changes (glserver.c, KMS mode only; the windowed/VM path keeps the grid):
1. Vblank clock: `kms_flip_done` receives the flip's timestamp (sec, usec; CLOCK_MONOTONIC for DRM page-flip
   events): keep `K.last_vblank_ns` and the measured period. Pace a swap's answer to the first
   `last_vblank + n * period + 300 us` in the future (fall back to the grid when no flip happened in the last
   100 ms). The app then gets the whole refresh for render + compose, and compose lands just after a vblank.
2. No blocking flip wait: if a flip is pending when a new frame is ready, keep the new front buffer as
   `K.queued` (releasing an older queued buffer first; cur + next + queued + the one being drawn = the 4 buffers a
   GBM surface has [I: check `gbm_surface_has_free_buffers` before the swap, and skip the frame's swap when it
   says no]) and flip it from `kms_flip_done`. The main loop's futex timeout includes the expected flip time
   (6.1), or a 20-line thread polls the DRM fd and bumps `SRV_BELL`.
3. The busy tail of the pacing sleep goes (the vblank target has 300 us of slack; `nanosleep` with
   `prctl(PR_SET_TIMERSLACK, 1)` set once at start is exact enough).

Not tonight (needs d_display and a new device register): answering the swap at once and letting the requester
sleep outside `GlLock`, so other processes' GL calls run during the wait (today avg 8 ms per frame of a 60 fps
client). The compose of the same frame comes after the swap's answer, so this does not limit the main animation
[I]; it helps second GL clients (home-screen widgets).

Gain: no added frames; removes judder and the up-to-16 ms stalls. Counters to watch: uiload's presents vs flips per
step (equal when smooth), `K.late`, a new "frames replaced while queued" counter.
Test: `--selftest N` extended: a producer at 75 fps and one at 45 fps for 300 frames: flips = min(producer, panel)
within 2%, no blocking longer than 2 ms in the present path (timed), 0 lost events;
`tests/gl_present_layout_test.py` unaffected. Named "kms present blocked the GL server for a refresh".

## 9. Fewer round trips (step 8, after measurement)

What is already asynchronous [V gen-vg2.py `queued`, vg2call.cpp khrVgPost]: every void OpenVG/VGU call whose
pointer inputs have sizes the guest can compute from the arguments (vgSet*, vgSetParameter*, matrices, vgDrawPath,
vgDrawImage, vgClear, vgSetPaint, vgDestroy*, glyph calls, ...). Inputs up to 4 KB are copied behind the command
words. Order and errors are those of a synchronous stream: the host runs the batch in order, each command carries
its thread id, and anything with a result (vgGetError included) flushes first.

Still synchronous, and why:

| Call | Why | Can it be queued? |
|---|---|---|
| vgGetError, vgGet*, vgGetParameter*, vgPathBounds, vgGetString, vgHardwareQuery | result | no; vgGetMatrix has the shadow |
| vgCreatePath / Paint / Image / Font / MaskLayer, vgChildImage, vgGetPaint | handle result | only with guest-chosen ids; a failed create would hand the app a non-zero handle (it checks for VG_INVALID_HANDLE on out-of-memory): behaviour change. Not without the owner's word |
| vgAppendPathData, vgModifyPathCoords | data size needs the path's datatype (host state) | yes if the guest may remember each path's datatype from its own vgCreatePath call (a marshalling fact, like the matrix shadow) and inline the data when <= 4 KB; touches the "state on the host" rule: ask |
| vgImageSubData, vgWritePixels | size computable (`imageBytes` is a pure function of the arguments), data large | no: the host would read the app's buffer after the call returned |
| vgFlush, vgFinish, all EGL calls | completion / results / pacing | no |

After steps 1-3 a synchronous call costs ~30-80 us, so 600 NVG shapes (a Menu page of icons [I]) cost
~1200 round trips = 40-100 ms instead of ~1.2 s today (2 round trips + 2 callbacks each). Whether the remaining
40-100 ms matters for "Menu open < 150 ms" is what the kick-ender counters (step 0) decide. If it does, do
vgAppendPathData first (no error-semantics change: the host still validates everything; an unknown path id simply
goes the synchronous way).

Existing regression homes: `tests/vgshadow_test.py` (shadow arithmetic), `tests/syvg/` (host calls).

## 10. Other observations

- `h-glhelper` serving callbacks outside a request (composed frame, layers) reads the address space of whoever is
  in place; with 5.2 these become direct physical reads and the helper only relays wake-ups.
- `ServeCallback`'s write path copies channel -> `Bounce` -> guest because `process_vm_writev` cannot take pages
  of the VM's BAR mapping [V hgl.cpp]. On the phone the channel is an ordinary shared file: the bounce is not
  needed there, but after step 2 it is off the hot path; leave it.
- `publish_frame` and the frame file are unused in KMS mode [V glserver.c header comment]; nothing to gain.
- `present_window` clears the whole panel and redraws the key strip on every compose [V syborg_gl.c]; ~2 Mpx of
  fill per frame is cheap on this GPU [I]; leave it until a GPU profile says otherwise.
- The server is single-threaded on purpose (QEMU's device, unchanged). Nothing here needs a second GL thread.
- `GLCHAN_PF_ENTRIES` is 16 but only 2 are used (descriptor, command buffer) [V]. Prefetch hints from the guest
  for pointer arguments would cut callbacks in the VM as well; with direct reads on the phone it is not needed
  there, so it is left out.

## 11. Verification on the device (after each step)

1. `python3 tools/hosted/pixel/uiload.py` (same script, same phone state): frames per step for home swipes, Menu,
   list scroll, back. Record min/median/max per kind.
2. glserver GLSTAT line: req/s, busy us/s, callback wait us/s, cb/s (by op after step 0), prefetch hits, logged writes.
3. "host ms by function" and the new callbacks-by-function line; kick enders.
4. Board GLSTAT: us per request, the latency histogram, `HostedGlBlocked`.
5. Per-thread CPU over the run (glserver, h-glhelper, h-irq, alfredserver).

Expected after steps 1-5 [I]: cb/s < 20; callback wait < 10 ms/s; us per request < 100; glserver busy < 300 ms/s on
the same workload at the old frame rate (the frame rate then rises until something saturates again);
h-glhelper < 0.2 s per 26 s; no vgClearImage entry above 50 ms per 5 s.

## 12. Not settled

- Share of physical vs virtual callbacks, and which functions cause the virtual ones besides those named in 1
  (step 0 counts them).
- The phone's cpufreq governor and idle states, and whether the service sets `HPIN` (not visible in
  `tools/hosted/pixel/`).
- Function 23 in the evidence is vgGetMatrix, not vgSetPaint: either the label is wrong or the shadow misses
  100-300 times per 5 s (which calls invalidate it in alfredserver was not looked at).
- How often a direct read is refused because another process is in place while the requester is blocked (decides
  the memfd second tier in 5.2).
- Whether a shared futex really fails on the VM's BAR mapping (expected; the probe decides at run time either way).
- What paces frames when 0-4 are presented per step: the model in 1 says the GL pipe is saturated, but a guest-side
  limiter (alf's refresh timer, surface-update completion) is not excluded until the transport is fast.
- What alfredserver uses vgGetPixels for, and the image formats involved (decides how much of 7.2's GPU copy applies).
- GBM buffer count for the queued-flip scheme (4 assumed for Mesa's GBM surfaces).
- `Image::clear` on an image with a live render target: today's order of `khrHostSync` and the target's content was
  not traced; 7.1 keeps today's path for that case.
