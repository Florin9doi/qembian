# N9 menu scroll: where a frame's 50 ms go (measurement plan, 2026-12-03)

Status: tools ready (`tools/hosted/n9/frametl.py`), not run yet. Owner's review point: the work so far measured totals
(fps, CPU %, system-call shares) and changed whatever was biggest; that cannot explain a frame that is short of both
CPU and GPU. This plan measures the frame itself, prices every probe before trusting it, and decides the next change
from numbers that predict its gain.

## What is known (and how well)

| fact | value | how sure |
|---|---|---|
| menu scroll, release build, warm runs | 20.1 fps mean (8 runs: 19.0-20.9); earlier builds 17.4-20.3 | [verified] uibench; the spread is wide: noise must be measured, not assumed |
| no drawing (measurement build, SIGUSR2) | 26.8-28.2 fps vs 19.5-21.2 drawing (paired) | [verified]; drawing costs ~12 ms a frame, the rest ~37 ms |
| CPU while scrolling | user ~42%, sys ~37-43%, idle 14-21% | [verified] /proc/stat |
| run-queue waits (runnable, not running) | alfredserver 22.6%, h-sndpump 11%, h-tick 9.1%, h-display 7.7%, homescreen 7.2%, EwSrv 6.5% of the run | [verified] schedstat in uibench (sc-1); **not looked at until now** |
| GL server | SCHED_FIFO priority 10; the hosted kernel's threads normal | [verified] e63bf7e2 |
| SGX clock | 195.2 MHz (patch 0006) | [verified] research log; each run records it again |
| GL round trips | ~208/s, ~10 a frame | [verified] counter |

## Hypotheses, and the number that decides each

Each frame is a chain; the timeline gives each microsecond one class (`frametrace.py`). For each hypothesis: the class
or number that would show it, and what change it points to.

| | hypothesis | shows as | points to |
|---|---|---|---|
| H1 | hand-overs: a request is open and nobody works on it (bell, helper thread, virtual IRQ, scheduling) | W_HOP large with the CPU idle | fewer hops per request (Fable step 2), direct wake-ups |
| H2 | CPU order, not CPU amount: runnable threads wait behind others (FIFO GL server, helper threads, ticks) | run-queue wait of the frame's threads (schedstat) large while W_HOP or RUN_* overlap; idle CPU and run-queue waits in the same frames | priorities / which thread runs first, not less work |
| H3 | the 808's own code (Symbian threads) | RUN_GUEST per frame ~ the no-draw remainder | the expensive Symbian path (by thread), ROM side |
| H4 | the GPU pipeline: the server waits for a frame slot, the GPU busy | W_SLOT large with gpu column ~100% | fewer/cheaper GPU passes (step 9) |
| H5 | Linux work outside the rings (helper threads h-*, the present thread, irqs, other processes) | the classes leave time "W_GUEST" or unexplained while Linux threads run (schedstat CPU of h-* threads) | the helper thread's own cost |
| H6 | the GL lock between guest threads | W_LOCK | lock split |
| H7 | panel/flip pacing | flip waits (FLIP -> FLIP_DONE) on the path, W_PT with gpu idle | flip handling |

A hypothesis is accepted when its class is >= 20% of the median frame AND a cross-check agrees (below); then a
what-if experiment predicts the gain before any real change (e.g. H2: run the GL server at normal priority, or the
frame's threads above the helpers, for one run; H4: the existing draw skips).

## Probes, and what each costs

Every probe takes CPU from the frame it measures (one core). So each is priced alone against the untraced release
build before its numbers are used, and the full timeline is only trusted when the combined cost is small.

| probe | what | cost source | needs |
|---|---|---|---|
| none | uibench: fps, per-thread CPU and run-queue wait (schedstat), kernel counters | reads /proc before and after | release GL server |
| kernel | kn_efile SCHEDTRACE + GLTRACE rings | one clock read per EKA2 switch (~1500/s) and per GL round trip | release GL server is enough |
| server | glserver SYBORG_GL_TRACE ring | one clock read per server event; the measurement build's own diagnostics | measurement GL server (DIAG=1) |
| gpu | HWPerf via tools/hosted/n9/hwperf | a read every 10 ms (HWPERF_POLL_MS) | any GL server |

Rules:
- A probe set is usable when its mean fps is within 5% of the untraced release build's (measured, not assumed). Between
  5% and 10%: usable for shares within the frame, with the cost written next to every number. Over 10%: not used; the
  probe is made cheaper first.
- The measurement build alone (DIAG=1, no probe) is priced too: it is the base of every server run.
- Cross-checks in every analysis (`frametl.py` prints them): frames in the server ring vs uibench's frame count; GL
  round trips in the kernel ring vs the GlRequests counter; EKA2 switches in the ring vs the Switches counter; GPU busy
  per frame vs the 3D times known from the replay. A probe whose cross-check is off by more than 10% is broken: fix it
  before reading its classes.
- Numbers: means of >= 4 runs per set, with the standard deviation and a 95% interval (`frametl.py overhead`); a
  change counts only when the intervals do not overlap. Single runs are never compared.

## Runs (about 1 hour; each restart ~5 min to settle, each run ~40 s)

| set | GL server | probes | runs | purpose |
|---|---|---|---|---|
| R0 | release | none | 6 | the baseline and its noise |
| R1 | measurement | none | 4 | the measurement build's own cost |
| R2 | release | kernel | 4 | kernel rings' cost; guest run vs wait per frame |
| R3 | measurement | server | 4 | server ring's cost; server busy, slot waits, present thread, frame intervals |
| R4 | release | gpu | 4 | HWPerf's cost; GPU busy per frame |
| R5 | measurement | kernel server gpu | 3 | the full timeline (only if R2-R4 each cost <= 5%) |

`frametl.py start --probes=... [--build=release|diag]`, then `frametl.py run LABEL --n=K`; `frametl.py overhead` for
the table; `frametl.py restore` at the end. The first run after each restart is a discarded warm-up.

## Then

1. The class shares per frame (median, p90) from R5, each with its probe cost; the run-queue waits from every set.
2. The hypothesis whose class is largest and cross-checked; a one-run what-if that predicts its gain.
3. Only then a change, kept on the roadmap's rule (> 1.0 fps, intervals not overlapping).

## Open doubts

- [doubt] HWPerf enable with the 808 running: a Menu open/close with qdiag=10 (as sgxclock.sh does with targetprobe).
- [doubt] the rings' capacity (SCHED 16384, GLREQ 4096, server 16384) against the time from the scroll's end to the
  dump: the analysis uses the window all rings cover; fewer than ~60 frames there means the rings are too small.
- [doubt] the microkernel HWPerf ring's size at a 10 ms read interval (hwperf.c warns once when a read is full).
- [inferred] the per-thread schedstat run-queue wait counts time runnable behind any Linux thread, including the GL
  server at FIFO priority: the reason H2 is on the list.
