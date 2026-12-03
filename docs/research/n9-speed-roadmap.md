# N9: the path from 8 fps to a smooth 808 UI (decision roadmap, 2026-12-02)

Inputs: `build/n9/chatgpt-question.md` (Q: the situation and numbers), `build/n9/chatgpt-answer.md` (R: the outside
review, taken as hypotheses), `docs/research/n9-hosted-808.md` "Progress log" (L), and the code named below. Nothing
here was run on the phone; every number is from Q or L. Markers: [verified] = read in the file/doc named,
[inferred] = a best guess with its reason, [doubt] = open, to check.

## 1. What we know, what we don't

- [verified, Q "Measurements"] 8.2 fps = 122 ms per frame; CPU 68% busy = **83 ms of CPU per frame**; SGX 37-39 ms per
  frame, 27-33% busy; idle 32% = **39 ms per frame with the CPU idle**.
- [verified, arithmetic on the line above; R 1] Removing every wait gives at most 1000/83 = **12 fps**. 25 fps needs
  CPU <= 40 ms per frame and GPU <= ~30 ms per frame. So three things are needed, and only the first is a "wait":
  (a) the 39 ms idle, (b) halving the CPU per frame, (c) GPU passes. We do not know the split of (b) at all.
- [verified, L 20:15 and "the SGX is not slow"] The renderer alone (panel-less journal replay, unpaced, a read-back
  per frame) does 14.6 fps: it has its own limit below 25, but that limit is not why the phone is at 8.
- [verified, `src/hosted/variant/hgl.cpp:416-537`] Every GL request is synchronous: one request slot
  (`GLCHAN_W_REQ_SEQ` / `RESP_SEQ`), spin up to 1 ms (`GLSPINUS`, :470-488), then `NKern::FSWait(&GlSem)` (:489-522);
  the wake-up is server bell -> `h-glhelper` -> `HostedRaiseIrq(KGlIrq)` -> ISR -> IDFC -> semaphore (:247-283).
- [verified, `src/standins/d_display/d_display.cpp:312-329` and `:393-398`] The guest driver holds one mutex (`GlLock`)
  across the whole request, the blocked wait included. **Every other GL client of the phone queues on that mutex
  while one request (a swap) waits for the GPU.** R did not know this; it is the first suspect for the 39 ms.
- [verified, `src/hosted/glserver/glserver.c:1731-1843`] The server runs one request per loop turn in one thread.
  `--deferred-swap` swaps after the answer but before it reads the next request (:1840-1842,
  `syborg_gl.c:3282-3286`, `:4433-4455`): the next request waits anyway. That is why it measured as a no-op.
- [verified, `glserver.c:1807-1836`] The server itself sleeps before answering an app's present (`VG_PRESENT`,
  `syborg_gl.c:3580`) until `SwapDue`, the next vblank on one grid shared by all apps (`VsyncHz` = 60 by default),
  inside the request, so under `GlLock`. [doubt] Whether this costs anything at 8 fps (two apps presenting inside one
  16 ms period would); `--vsync-hz 0` is not in Q's list of things tried.
- [verified, `src/hosted/glserver/kms_flipq.h` `kms_queue_frame`] Flips are queued: cur + next + queued + the buffer
  being drawn = 4 GBM buffers; a newer frame replaces a queued one. [doubt] That TI's GBM really hands out 4.
- [verified, `build/n9/kbuild/.config`] Our N9 kernel has `FTRACE`, `TRACING`, `CONTEXT_SWITCH_TRACER`, `KPROBES`,
  `UPROBES`, `PERF_EVENTS`, `HW_PERF_EVENTS`, `ARM_PMU`, `SCHEDSTATS`. perf runs from `/mnt/q/perfroot` (L 13:00).
- [doubt] Where the ~45 ms of user CPU per frame goes (ROM code, our marshalling, TI's GL library); whether the
  "64 us per EKA2 switch" still holds (Q marks it "needs recheck"); what the dynamic tick changed (deployed, unmeasured).

## 2. Rules for every step

- **A result counts only as a mean of 3 `uibench` runs that moves by more than 1.0 fps** (run-to-run spread in Q:
  8.1-9.6). Anything inside that is "no effect": write it down and do not keep the change for speed reasons.
- Measurement must not disturb: in-memory rings and counters only, dumped after the run; sampling at <= 199 Hz;
  every traced run is paired with an untraced one, and **a trace whose fps is more than 10% below the untraced run
  is thrown away**. No per-event printing while the run is measured.
- Never software GL on the N9. Nothing reboots the N9 into Harmattan (the Harmattan numbers come from
  `~/work/harmattan-qemu` files only). N9-specific code stays in `tools/hosted/n9/`, `platform/hosts/nokia-n9/` and
  flags chosen by the host profile; anything true of every one-core ARM32 host goes into the shared hosted code with
  a hosted test. No hacks: every shortcut goes to `docs/hacks.md`; each fix gets its regression test.
- One change per measurement. A step's result (numbers, kept or reverted) is logged in
  `docs/research/n9-hosted-808.md` before the next step starts.

## 3. The roadmap

Order: steps 0-4 are measurements (about one day together) and decide everything after them. Steps 5-10 are fixes;
each is entered only by the rule that names it.

### Step 0. Baseline with the dynamic tick (0.5 h)
- Question: what are today's numbers, and how much CPU is background, not per-frame?
- Do: `tools/hosted/n9/uibench.py` 3 times as it is; then 3 runs of a new `idle` mode of `uibench.sh` (same counters,
  10 s on the menu grid, no input: about 10 lines added to the script).
- Rule: always go to step 1. Keep two numbers for later: `B` = CPU busy % stationary (the intercept), and
  `C` = (busy % scrolling - B) / fps in ms (the real CPU per frame). **If B > 15%, step 8 moves ahead of step 6.**
  If `h-tick` is still above 3% of the CPU, the dynamic tick is not working on the phone: fix that first (0.5 day).

### Step 1. Is our own present pacing in the chain? (0.5 h)
- Question: does the server's `SwapDue` sleep (`glserver.c:1807-1836`) hold `GlLock` for part of the 39 ms?
- Do: one A/B with `--vsync-hz 0` in the N9 start line (`tools/hosted/n9/bundle.py` `@GLARGS@`); read the server's
  `StPaced` count from its 2 s statistics for the paced run. Diagnostic only (unpaced starved loaders once:
  `glserver.c:1804-1806`).
- Rule: **if fps rises by > 1.0** -> the pacing is wrong for this panel: make `SwapDue` per presenting surface, not
  global, and never sleep in the request thread on one CPU (answer late through the flip event instead); shared code,
  test in `tests/` beside `glserver_panel_test.py`; then step 2 again from the new baseline. **Else** -> step 2.

### Step 2. The critical-path trace: what is the next frame's work waiting for? (1 day, the main step)
- Question (R's): at the end of an expensive ALF batch, is the next useful guest work runnable, waiting for a GL
  reply, waiting behind `GlLock`, or waiting for its own timer?
- Tools that exist: `GLTRACE=1` (`hgl.cpp:378-414`: 4096 round trips with start, length, register, thread, "blocked")
  and `SCHEDTRACE=1` (`ncsched.cpp:159-178`: 16384 EKA2 switches, about 10 s at 1531/s), both in memory, printed by
  the diagnosis dump (`src/hosted/tests/kn_efile.cpp:1184-1187`); the SGX timeline (`qdiag=10`, patch 0004);
  `SYBORG_GL_STATS`. Cost of the rings: two clock reads per event, about 1% [inferred from 2 us x ~4000 events/s].
- To build (small):
  1. a dump trigger usable on the phone after the run [doubt: the dump is tied to the test console's Ctrl+P; a
     request word in `phone.shm` written by `n9poke` is the clean way];
  2. the same kind of ring in the server (`glserver.c` loop + `gls_window_swap` in `syborg_gl.c`): per request seq,
     owner, start, end, the command that ended the kick, pacing sleep, `eglSwapBuffers` enter/exit, flip submit,
     flip event, buffer pointer; dumped on SIGUSR1;
  3. two counters in `d_display.cpp`: contended `GlLock` acquisitions and the time waited;
  4. `tools/hosted/n9/frametrace.py` (new, runs on the PC): merges the three dumps and the HWPerf lines on
     CLOCK_MONOTONIC [doubt: confirm `hnow_ns` and the server's `now_ns` use the same clock; 32 kHz source, so
     differences under 31 us mean nothing] and prints, per presented frame, how the 122 ms divide.
- **2026-12-03, updated for the present thread and the GPU**: `tools/hosted/n9/frametl.py` runs it all from the PC
  (`setup`, `start`, `run LABEL`, `start --untraced` + `run` for the pair, `restore`); classes W_SLOT (the server waits
  for a frame slot) and W_PT (only the present thread's swap) added, the SGX's own runs from HWPerf on the same clock
  (`--hwperf`, a "gpu" column per class) and a Perfetto timeline (`--json`). Files in `build/n9/frametl/LABEL/`.
- Output per frame, in ms (median and p90 over the scroll): `RUN` some guest thread or the server on the CPU;
  `W_GPU` CPU idle, a request outstanding, server inside `eglSwapBuffers` or an SGX wait; `W_LOCK` part of that with
  another guest thread waiting on `GlLock`; `W_PACE` CPU idle in the server's pacing sleep; `W_FLIP` waiting for a
  flip event or a free buffer; `W_GUEST` CPU idle, no request outstanding, SGX idle (the guest waits for a timer or
  for input); `HOPS` Linux switches between the server's answer and the requester running again.
- Rule (the 39 ms idle per frame is what is being divided):
  - **`W_GUEST` >= 15 ms** -> step 3 (pacing in the guest).
  - **`W_GPU` + `W_LOCK` >= 15 ms** -> step 4 (which wait), then step 5.
  - **`W_FLIP` >= 8 ms** -> step 7.
  - **all of them < 10 ms** (the idle is crumbs between hand-overs) -> skip to step 6; the waits are not a lever.
  - In every case step 6 follows: the 83 ms must be attributed whatever the waits are.
- Fallback if the rings disturb (> 10% fps): `perf sched record` for 5 s (kernel `sched_switch` only) as the
  cross-check; it cannot name the Symbian thread's reason for waiting, so it replaces only `RUN`/idle and `HOPS`.

### Step 3. Guest pacing (0.5-1 day; only from step 2 `W_GUEST`)
- Question: which timer or notification releases ALF's next frame, and is it late?
- Do: from the step 2 dump, the thread that runs first after each `W_GUEST` gap and what woke it (tick IDFC,
  `KGlIrq`, pointer). Counters that exist: `HostedTickWoken`, `HostedTickShortPlans`, `HostedTickWakes`
  (`nkhost.cpp:170-173`) through `uibench.sh` `CTR=`. A/B: `TICK_SKIP=0` (the old periodic tick, `nkhost.cpp:165`).
- Rule: **timer expiries late by >= 2 ms on average, or `TICK_SKIP=0` faster by > 1 fps** -> a dynamic-tick bug:
  fix in `nkhost.cpp` with a test beside `src/hosted/tests/nk_ticktimer.cpp`, re-run step 0. **Timers on time and the
  period itself is long** (ALF asks for ~100 ms) -> the guest's own refresh policy [doubt: ALF's frame-rate setting
  on Belle; read it in the ROM through Ghidra, do not patch blindly], stop and report to the owner. **Woken by
  `KGlIrq`** -> it was a GL wait after all: step 4.

### Step 4. Which GL wait, and would removing the GPU work help? (0.5 day; from step 2 `W_GPU`/`W_LOCK`)
- Question: is the frame bound by the GPU's work, by the swap's blocking shape, or by neither?
- Do, live phone, existing switches (picture is garbage, frames are still counted; run `uibench.sh` from the "measured
  run" line on, its screen check cannot work):
  - 4a `SYBORG_GL_SKIP_OP=<VG_FILL>` + `SYBORG_GL_COMPOSE_SKIP=1` (`syborg_gl.c:3261`): the SGX has almost nothing to
    draw; protocol, replies and swaps stay.
  - 4b a new `--no-flip` in `kms_after_swap` (`glserver.c:516-542`: swap, then release the buffer without a page
    flip, N9 diagnostic): rendering stays, the panel leaves.
- Rule:
  - **4a <= 12 fps** -> the GPU is not the limit today; CPU per frame is: step 6 now, step 9 only after it.
  - **4a >= 16 fps** -> the GPU wait is in the chain: step 5 (overlap it) and step 9 (shrink it), in that order if
    `W_LOCK` >= 10 ms, else step 9 first.
  - **4b faster than normal by > 1 fps** -> step 7; else the panel is cleared and step 7 is closed until 20 fps.

### Step 5. Let the guest work while the server waits for the GPU (3-5 days; only from step 4 "4a >= 16" or step 2 `W_LOCK` >= 10 ms)
- **Done in part (2026-12-03): the swap off the server's thread** (`glserver --present-thread`, host profile
  `[glserver] present_thread`; docs/research/n9-hosted-808.md "Where the server waits for the GPU"). The server waited
  ~21 ms per scroll frame inside eglSwapBuffers; now a present thread does the swap and the flip and the server answers
  the phone meanwhile. Menu scroll 15.4 -> 19.2 fps (4a ceiling 22.5). 5a/5b (reply-free batches, narrower GlLock)
  are still open; they matter once the CPU per frame comes down (step 6).
- Before any code (1 h): count in the server, per request, whether the guest needs anything back: `out` length 0, no
  write-log entries (`GLCHAN_W_WLOG_N`), result not read for a decision. **If < 70% of kicks between two presents are
  reply-free -> do only 5a.** Else 5a then 5b.
- 5a (1 day, shared code): the present itself stops blocking others. `d_display.cpp` releases `GlLock` once the
  request is posted and the present's answer is awaited per surface; the server answers the composition request
  before `eglSwapBuffers` (what `--deferred-swap` does) **and** the guest's next present of the same surface is the
  only thing that waits. This alone is useless while the server has one thread and one slot, so it comes with:
- 5b (2-4 days, shared code, protocol v4 in `syborg_glchan.h`): a bounded ring of batches in the channel (the 24 MB
  prefetch area is the natural home), reply-free batches return as soon as the batch and the memory it names are
  copied in; a request that needs a value drains the ring first; an error of an asynchronous batch is latched and
  returned by the next synchronous one; the bell rings only on empty -> non-empty; the server drains several
  batches per wake. Lead bounded to one frame per surface.
- Proof: in a new step 2 trace, guest `RUN` time overlaps SGX 3D time by >= 20 ms per frame and `HOPS` per frame
  falls by half. **fps gain > 1.0 -> keep; else revert 5b** (5a stays if tests pass) and go to step 6.
- Ceiling to expect: 12 fps until step 6 lowers the CPU per frame.

### Step 6. Attribute the 83 ms of CPU per frame (0.5 day measure; always reached)
- Do: `perf record -a -F 199 -e cycles` (fallback `cpu-clock`) for the scroll, from `/mnt/q/perfroot`, 10 s, to
  tmpfs; paired untraced run. New `tools/hosted/n9/perfmap.py` on the PC: buckets by (1) Linux kernel: futex +
  scheduler + signal delivery, (2) kernel: mmap/munmap/faults/cache flush, (3) kernel: `process_vm_readv`, pvr
  module, DRM, (4) `kn_efile` hosted layer (nkern, `hgl.cpp`, exec trampolines), (5) ROM code by module (the
  loader's module map), (6) glserver's own code, (7) TI's GL user space. Report ms per frame for each.
- Rule (several may hold; take them in order of ms):
  - (1) >= 15 ms/frame -> step 8a. (2) >= 8 ms/frame -> step 8b. (3)+(6)+(7) >= 20 ms/frame -> step 8c.
  - (5) >= 35 ms/frame -> step 10. (4) >= 10 ms/frame -> profile it by function and fix the top one (shared code).
  - nothing above its threshold and `C` from step 0 still > 40 ms -> the cost is spread: stop and report the table
    to the owner before choosing; do not start shaving.

### Step 7. Buffers and flips (1-2 days; only from step 2 `W_FLIP` or step 4b)
- Check first (1 h): the server's `kms:` statistics line (`glserver.c:1779`): flips/s against presents/s, "replaced
  while queued", `K.busy`, `K.late`; distinct buffer pointers in the step 2 ring.
- Rule: **fewer than 3 distinct buffers** -> the queue cannot hold a frame ahead: own pool of scan-out buffers as
  FBO targets (R 4.3) is the fix. **>= 3 and flips/s < 0.9 x presents/s with `K.busy` rising** -> the DSI update is
  the gate: a display worker thread for the flip ioctl and its events (no GL in it). **Else** close the step.

### Step 8. EKA2-on-one-core costs (each 1-2 days; only from step 6, or first if step 0 gave B > 15%)
- 8a hand-overs. Re-measure the EKA2 switch (the SCHEDTRACE ring against perf's futex share; Q's 64 us is unchecked).
  `SwitchThreads` is a futex wake plus a futex wait (`ncsched.cpp:179-207`); a GL answer costs server -> helper ->
  signal (53 us) -> IDFC -> semaphore -> switch. Fixes in order: on one CPU do not spin for the answer, hand the CPU
  to the server at once (Q: `GLSPINUS=0` alone was a no-op, so only together with:) wake the blocked requester
  straight from the bell when the kernel is idle, without the helper thread and the signal. Shared code, hosted tests.
  **Keep if `HOPS` halves and fps moves > 1.0.**
- 8b static-data remaps (mmap2 1100/s in Q). `WSDSTAT` (`kn_efile.cpp:1176`) names the modules swapped most; skip
  remaps when the same process returns, batch a process's modules into one mapping. Keep on > 1.0 fps.
  **Done 2026-12-03**: one WSD window, one file per process, one map per switch: maps 1273 -> 725/s, 19.1 -> 20.1 fps
  (docs/research/n9-hosted-808.md progress log).
- 8c server CPU: per-command host time from `SYBORG_GL_STATS` (`gls_op_ns`) on the replay; the 1240/s
  `process_vm_readv` + `getpid` pairs (one cached pid, wider prefetch for the commands that read most).
  **2026-12-03**: the pairs are gone (a fault-recovered copy, `LxCpuSafeCopy`): process_vm_readv 5.2% of the CPU ->
  0, sys 43% -> 37%, but 20.1 -> 19.8 fps (no effect). Kept for the CPU, not for speed.
- 8d background (if B > 15%): the threads of step 0's idle run by CPU share (`nfcserver` 2.8%, `h-sndpump`, `h-irq`
  in Q): each is a separate small fix; none is on the frame path, they only return CPU.

### Step 9. GPU passes (2-4 days; from step 4 "4a >= 16", and in any case before 25 fps: 37-39 ms caps at 26)
- Work on the journal replay with `qdiag=10`, target **<= 25 ms of 3D time per frame** on the replay before the phone.
  1. (0.5 h) Nokia's own settings on this chip [verified with debugfs on the Harmattan retail rootfs,
     `/etc/powervr.ini`]: `WSEGL_UseHWSync=1`, `ExternalZBufferMode=4`, `ParamBufferSize=2097152` (1 MB for
     mcompositor). Try `ExternalZBufferMode=4` in TI's `powervr.ini` on the replay [doubt: that TI's 1.17 build reads
     it; the parameter buffer is already cleared, HWPerf shows 0 partial renders]. Keep on > 5% replay fps.
  2. The per-target table (size, draws, clears, matched 3D ms) from `SYBORG_GL_STATS` + HWPerf; halve one target at a
     time: time falls with pixels -> fill cost; stays -> per-pass overhead (then merge passes, not shrink them).
  3. In the order the table gives: app surfaces' clear + one image draw per frame (~2.75 passes, L 21:00), composition
     limited to damage, unchanged layers reused.
  4. DSS scaling plane (360x640 buffer scaled by a video plane): only if the final pass measures **>= 8 ms** in
     HWPerf. Expected saving is the 1.78x pixel factor of one pass out of ~10, about 2-3 ms [inferred]. It needs a
     plane path (the server uses `drmModeSetCrtc`/`drmModePageFlip` only), N9-specific, behind the host profile.
     [doubt] OMAP3 video planes with XRGB8888 and DSI command mode under mainline omapdrm.

### Step 10. ROM code and VFP (1 day measure; only from step 6 bucket 5)
- Do: the hot modules and functions from `perfmap.py`; disassemble the top blocks in Ghidra. **If >= 30% of the
  samples of the hottest module sit in VFP arithmetic** -> read FPSCR on that thread and test RunFast (flush-to-zero
  + default NaN) for those threads only, as a host-profile option with a pixel comparison; else the cost is the
  UI's own work per frame: check that it is per frame (step 0's `C`) and whether ALF draws more than the screen
  needs (effects, `goom`), and report; recompiling ROM code is out of scope.

### Step 11. Close the loop
After every kept fix: step 0 again (new baseline), then the step 2 trace once more. Stop when 3 runs give >= 25 fps,
or when CPU per frame <= 40 ms and GPU <= 30 ms and the trace shows no wait class above 5 ms: what is left then is
step 3's guest policy.

## 4. Where the review does not fit our code

- **"Rotate 2-3 offscreen targets, no presentation" (R 2, row 1)**: no such mode exists. Without `--kms` the server
  reads the frame back into the channel (`syborg_glchan.h`, "The composed screen"), which is a different and slower
  path. Step 4b (`--no-flip`) answers the same question with ten lines.
- **"Unpaced replay" (R 2, row 3)**: already done: 14.6 fps panel-less (L, last entry). That branch is decided: the
  renderer needs step 9 for 25 fps, and it is not the cause of 8.
- **"Null renderer"**: a full one would break read-backs and queries; the existing skip switches (step 4a) are enough.
- **"Async ring to the existing glserver" (R 3)**: right direction, wrong place for the first cut. The guest holds
  `GlLock` across each request and the channel has one slot, so a ring in the transport alone changes nothing; the
  lock scope in `d_display.cpp` is part of the change. And "own the inputs" is not free here: commands name guest
  memory that the server reads in place during the request (`process_vm_readv`, prefetch only for the descriptor and
  command words, `hgl.cpp:351-374`), so asynchronous batches mean more copying on a slow memory bus: hence the 70%
  check before building 5b.
- **"Verify three BOs; eglSwapInterval(0) as a diagnostic" (R 4)**: the queue is built for 4 buffers and the window
  already runs at swap interval 0 (`syborg_gl.c:2974-2980`, set where the window surface is created) [verified]. What R
  could not see is our own pacing sleep (step 1).
- **"ftrace as the main tool" (R 1)**: available, but Linux `sched_switch` cannot say why a Symbian thread waits
  (mutex, semaphore, timer are all one futex). The in-process rings know the Symbian thread and the request; ftrace
  and `perf sched` are the cross-check only.
- **"Finish the dynamic tick" (R 6)**: done and deployed; step 0 measures it.
- **"Reconcile glserver 14.8% on CPU with 88% in futex_wait" (R 1)**: no conflict, 12% awake against 14.8% run time
  is within the two methods' error; not a step.
- R's point that "CPU and GPU never overlap" is unproven is right, and so is the 12 fps ceiling; both are used above.

## Open doubts

- [doubt] `--vsync-hz 0` untested on the N9; whether `SwapDue` waits happen at 8 fps (step 1 answers).
- [doubt] How to trigger the GLTRACE/SCHEDTRACE dump on the phone without the test console (step 2, item 1).
- [doubt] `hnow_ns` and glserver `now_ns` on the same clock id (step 2, item 4).
- [doubt] TI's GBM hands out 4 buffers to the window surface (step 7).
- [doubt] The 64 us EKA2 switch cost (step 8a re-measures).
- [doubt] TI's DDK 1.17 user space honours `ExternalZBufferMode` / `WSEGL_UseHWSync` (step 9.1).
- [doubt] OMAP3 video-plane formats and scaling in DSI command mode under mainline omapdrm (step 9.4).
- [doubt] ALF's own frame-rate policy on Belle FP2 (step 3).
- [inferred] `GlLock` held during a blocked swap is the main part of the 39 ms idle per frame: reason, the lock scope
  in `d_display.cpp` and the SCHED_FIFO result in Q (run-queue waits gone, idle up to 40%, fps the same).
- [inferred] The trace rings cost about 1% (two 2 us clock reads per event at ~4000 events/s).

## One-core hand-over and wait design (Fable, 2026-12-03, owner's instruction; nothing measured yet unless marked)
Live scroll after the SGX clock fix (195 MHz): 11.3-11.6 fps, CPU-bound (docs/research/n9-hosted-808.md, 2026-12-03).
Model per frame (81-100 ms): guest CPU ~41 ms, half of it sys [doubt: not attributed]; ~27 ms idle with a request
open (W_GPU 18.7 + W_HOP 8.4 from the step 2 trace) [inferred from the sum]; a blocked answer is server ring ->
h-glhelper -> HostedRaiseIrq -> h-irq -> LinuxInterrupt::Begin (tgkill SIGUSR2 + futex ack) -> ISR/IDFC -> End ->
SwitchThreads -> requester, 5-6 Linux switches and ~12 syscalls [verified in code]. The helper is woken after every
answer, also those caught by the spin (HelperSleep always sets BRD_WAITING) [verified in code]. Clock reads are
syscalls on the A8 (no generic timer: hrt.c hnow_ns_syscall) [verified in code; that the A8 takes this path:
inferred]. [doubt] eglSwapBuffers ~27 ms/frame against 3.4 ms/frame of bridge ioctls: where the server waits.
Ranked plan:
1. Priority hand-off: glserver SCHED_FIFO ~10, h-irq/h-tick/h-glhelper/symbian FIFO 5, nanothreads fair; Request()
   on one CPU with an RT server checks RESP_SEQ once and blocks (no timed spin, no MonoNs in the loop); a FEAT bit
   in FEAT_SERVER. Expect W_HOP 8 -> 2-3 ms, ~+1 fps [inferred]; an earlier FIFO-only run gave no fps (runq gone,
   idle 40%), so this is the base for 2 and 3. Proof: <200us bucket 15 -> >90/s, server run-delay ~0 (schedstat).
2. Shorter blocked path: ring the board only when the requester is blocked (one channel word, allocated with the
   other session; 176-181 are taken); the helper runs StartOfInterrupt/IDFC/EndOfInterrupt itself (no h-irq hop);
   [doubt, later] skip LxSuspend for the parked null thread (race around iWakeup=EIdle: storm test first).
3. [part done 2026-12-03: the swap on a present thread, 15.4 -> 19.2 fps] Overlap the guest with GPU and server work (roadmap step 5): answer the present before the swap
   (--deferred-swap), reply-free batches, a narrower GlLock in d_display; W_GPU 18.7 ms overlapped -> ~62 ms/frame
   [inferred]. Cheap first: what goom's 5.6 round trips per frame are.
4. Guest sys time after measuring it: cached clock in HostedTimerSync, static-data remaps (8b), thread switches
   (FUTEX_SWAP was never merged upstream; the real cure is one host thread for all nanothreads, 5-10 days, only if
   futex+scheduler+signal >= 15 ms/frame).
5. The tick: leave it (2.4%).
Measure first: M1 attribute the sys time (perf-style kernel samples; minflt deltas: > 5000/s -> WSD; > 10000
clock_gettime/s -> the clock); M2 one FIFO run with GLTRACE/SCHEDTRACE (GlBlocked/s, histogram, run-delay) and the
server across one eglSwapBuffers.
Sources: FUTEX_SWAP https://lwn.net/Articles/826860/ ; EEVDF wake-up preemption
https://lkml.iu.edu/hypermail/linux/kernel/2308.2/02205.html ; ARM vDSO needs the generic timer
https://lore.kernel.org/linux-arm-kernel/540A7251.8050708@mentor.com/T/
