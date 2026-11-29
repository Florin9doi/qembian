# Tooling ideas

Missing tools that would have saved time, written down after long debugging loops. Reviewed
periodically by the project owner; implemented items move to "Done" with a pointer to the tool.

Format: one entry per idea: **what it is**, *which loop it would have shortened* (with a date), and
a rough cost.

## Open

- **Exec-call argument audit for the 9.2 personality**: list every 9.2 exec call whose argument
  types differ from ours (by value vs by reference, extra/missing args), by comparing the N95
  EUSER stubs' register set-up with our `execs.txt`. *2026-11-05: `TimerAt` passing `TTime&` cost
  the boot 140 s and was only found by stack-walking a spinning thread.* Cost: one day.
- **Undefined-instruction catcher**: report every UNDEF the guest takes with the instruction word
  and the module, so emulator decoding gaps (like the non-canonical `CLZ`) show up at once.
  *2026-11-05: the AknIconServer crash was first seen as a kernel fault with a confusing "far".*
  Cost: small (kernel trace in the undef handler or a QEMU TCG plugin).
- **DOS event log**: log every DosServer event raised (id, value, raising DSY) in the serial log, next
  to the `SYBPROP:` lines, so the ISI reply → DSY → DOS event → sae key chain shows in one run.
  *2026-11-05: the "no SIM" fix needed reading NokiaDSY and sae by hand to see that our 0x1C meant
  "card present" and that SEC cause 0x16 is ignored.* Cost: small (a `syb_gdb brk` preset on
  DosSrv's raise function, or a kernel-side hook on the DosServer session).

- **ISI reply-layout extractor**: for a client handler of a response, decode the ISIMSG field
  accessors it calls (`#165`/`#255`/... take a field id that maps to a fixed offset, `#303` finds a
  subblock) into "offset → accepted values", so a fake-modem reply can be written in one go.
  *2026-11-05: the RTC status reply `19 0B` took four boot-and-probe rounds because the field ids
  (0 → [10], 18 → sb+2) looked like raw offsets.* Cost: small (table of the ISIMSG accessor
  switch statements + a disassembly walk in `tools/isi.py`).

- **UI state probe**: one command that reports the foreground window group/app, whether the
  keyguard/screensaver/autolock is active (Avkon/SysAp P&S keys) and the last screen-update time
  (DisplayDriver ctl 9), so "screen frozen" vs "still locked" is decided from data, not from
  screenshots taken during a slow redraw. *2026-11-06: the keyguard investigation took 7 boots
  of key/screenshot guessing; the answer came from the code and the absence of ctl 9 lines.*
  Cost: small (extend `SYBPROP:` to the Avkon/SysAp categories + a `syb_report` section).

## Done
- `tools/syb_gdb.py` fixes (2026-11-05): stack reads clipped at the end of the supervisor stack (they
  failed silently, so `--stack` and kernel-symbol probes looked broken; the kernel .sym mapping was
  fine), user call site + 9.2 exec name at kernel-mode stops (replaces the "KERN-EXEC call-site
  logger" idea), probe address confirmation and gdb output on "no hits".
- `tools/syb_run.py` + `tools/syb_report.py` (2026-11-05): one-command boot/screenshots/keys and a
  structured report incl. the "likely blocked" IPC wait list.
- `tools/syb_gdb.py` (2026-11-05): leave tracer with module filter, breakpoints with kernel
  expressions (kernel DWARF loaded), current-thread names, symbolised sampling.
- `tools/isi.py` + `platform/isi/replies-bb5.txt + models/<id>/isi-replies.txt` (2026-11-05): ISI names, unanswered-request
  summary, reply table as data.

- `tools/syb_sym.py` (2026-11-05): address → module/export/function/literal, symbol search,
  callers of an export across all modules, string search with references, word dumps,
  per-function decompile.

## Ask the modem log first (2026-11-06)
The "frozen idle" hunt spent many runs on screensaver/keyguard timing before looking at unanswered
modem requests. Idea: `syb_run` report section "unanswered ISI requests" (resource, msg id, first
time, count, sending channel owner) so a missing fake-modem reply shows up on the first run.

## Log app error notes (2026-11-06)
"Carousel: Memory full" needed a manual hunt: a conditional breakpoint `User::Leave` with
`$r0 == -4`, then breakpoints on Hitchcock's EGL error paths. Idea: `sydb errnotes`, which logs every
Eikon error note as an event (app, error code, leave site). Breakpoints on `CEikonEnv::HandleError`
/ `CTextResolver::ResolveError`, or `User::Leave` with an error filter, plus the caller from LR. A
cheaper first step is `sydb dbg leaves CODE --thread T` (conditional Leave breakpoint and
backtrace as one command).

## Freeze and snapshot on panic ("fork on exception"), 2026-11-06
Hunting Carousel's USER-EXEC 3 (an integer divide by zero in Hitchcock that only happens with
some timing) took many runs: every breakpoint or watchpoint changed the timing and the bug went
away. Symbian has no fork(), but three things would give the same effect:
1. **Freeze on panic/exception** (kernel side, fits the phase-2 debug LDD): a DKernelEventHandler
   for EEventKillThread / EEventHwExc that, for a watched process, suspends the thread before it
   dies, prints registers, about 1 KB of stack with symbolised return addresses (SYBCODE/XIP map)
   and the faulting module, and raises a sydb event. Then `sydb dbg attach` sees the live state.
   It also catches User::Panic / RaiseException (USER-EXEC 3) through EEventKillThread.
2. **Snapshot on panic** (host side): the daemon sees `thread.panic` for the watched process,
   stops QEMU (QMP `stop`) and saves a snapshot (`savevm panic-N`; needs a qcow2 overlay for
   the drives). The moment can then be reloaded and inspected with gdb as often as needed,
   like a forked copy.
3. **Record/replay** for races: QEMU `-icount shift=auto,rr=record` and then `rr=replay` makes a
   failing run deterministic, so breakpoints no longer change the outcome.
1 is the cheapest and most useful first step; 2 builds on the daemon events we already have.
**Done 2026-11-06** as `sydb catch` + `sydb snap`/`fork` (docs/sydb.md "Catch, snapshots and
forks"), host side through gdb on cold paths (User::Panic, DThread::Die) plus QMP migration, with
no kernel change. Record/replay (3) is still open.

- **Disassemble a RAM-loaded (ROFS) DLL** (2026-11-07, 5730 NOKIATSY): `tools/e32load.py` does not read
  byte-pair compressed images. Workaround used: `elf2e32_next --dump=hc --e32input=X`, then turn the
  hex code dump into a binary and `objdump -b binary -m arm -M force-thumb` it (no import names).
  Wanted: byte-pair support in e32load.py, or `tools/fw/probe.py code NAME` doing the extract +
  decompress + ELF with import names in one step.
- **Find what start-up waits on**: the manual loop was syb_report on a log cut before the shutdown,
  then requests completed with -33/-3 to sysstart, then the next ISCPEER line. A `syb_report.py
  --until T --who sysstart` view (open requests of one client at time T, with the modem messages they
  caused) would make it one command.

- **Byte-pair compressed E32 images** (`0x102822AA`): `tools/e32load.py` reads only deflate/none, so
  ROFS executables of Symbian^3 (N8) cannot be loaded or symbolised; the composition research needed
  a throwaway decompressor. Add byte-pair decoding to e32load (and so to syb_sym for ROFS code).
- **Ghidra `fn` on N8 core DLLs** (`syb_sym.py fn gce.dll ...`) produced no `ghidra/*.c`; check the
  headless import for the N8 core image.
- **elf2e32_next `--libpath` with several entries looped forever** (it never advanced past the first);
  fixed in patches/elf2e32_next/0002-libpath-search.patch for the container build. The host build in
  ~/work/elf2e32_next is unpatched, so src/khr/build.sh links every import library into one directory.
- **`sydb wait-screen [--changed] [--stable MS] [--timeout S]`**: block until the screen changes and is
  stable, print the elapsed time. Timing UI steps (tap, then wait) was done with a scratch script that
  polled screenshot hashes; scripted flows also raced the first-boot wizard without it.
- **TLB/flush statistics on demand** (QEMU HMP command or QOM property): ASID context hits/misses,
  domain drops, large-page full flushes per index. Today they are printed to stderr every 5 s with
  `SYBORG_ASID_TLB_STATS=1`, and the large-page counter does not exist yet (docs/perf.md).

- 2026-11-09 (N8 Settings delay): `tools/ipc_latency.py` added (slow and open IPC requests from a KIPC-traced
  serial.log). Still missing: a way to keep the KIPC bit on without `sydb strace` (a `sydb trace ipc on|off`),
  catch thread filters that work for kernel-side breakpoints (thread names resolve to '?'), and a
  "who is this thread blocked on" query (wait object of a thread, from the kernel's NThread state).

- 2026-11-09 (5800 Settings root cause): IPC tracing needs message/session IDs,
  stable thread identity across renames, and notification-vs-synchronous labeling.
  `ipc_latency.py` currently pairs FIFO by client name/opcode, so cross-server
  collisions and gaps can produce misleading durations. A modem audit should flag
  mismatched service identifiers even when `deliver` exists. A request-semaphore
  wait alone must not be displayed as proof of an idle app. See the review in
  `docs/devices/nokia-n8-rm596/settings-delay.md`.

- 2026-11-10 (701/808 bring-up): a waiting thread's *user* call stack. In the flexible model gdb reads
  only the current process, so a thread blocked in User::WaitForRequest had to be caught with a hardware
  breakpoint inside EUser's WaitForRequest loop conditioned on its NThread (TheScheduler.iCurrentThread,
  0xC8000C28 on the syborgfx udeb kernel), then woken. A `sydb ustack THREAD` (switch to the thread's
  address space, dump and symbolise its stack from the saved user SP) would have made it one command.
  `tools/sydb/gdb/threads-blocked.gdb`'s "nstate" reads NThreadBase+77, which on this kernel is
  iTimer.iState (always 0); only its "nwait" (+40) is right. Also missing: `sydb mem` (free/total RAM
  pages; read here from TheMmu.iRamPageAllocator by hand) and a pending-sync-IPC list per thread
  (the scratch pairing script paired file-server messages wrongly).

- **ngage_sess: catches filtered by thread, and a cheap "who returned this error".** (2026-11-12, N-Gage
  Bluetooth) Finding where a -11 came from took many boots: a conditional catch on User::Leave or
  LeaveIfError is evaluated on every hit (~0.5-1 s each), which makes boot crawl, and the condition
  can't name a thread. Wanted: `--catch 'VA=LABEL?thread~SocketServer'` evaluated in the daemon from the
  current-thread word without a full register read, and an "exec return value" trace (kernel exec
  handler results != 0 per thread) to see failing kernel calls without breakpoints.

- **A BridgeServer/OPA decoder for `SYBCAIF:` lines, and failures that cannot be filtered away.**
  (2026-11-13, P1i APS-9 / CreateInstance) Each BServer message was decoded by hand from hex (type, proxy,
  request id, GUIDs) and matched to its reply by eye; a `tools/caif.py log SERIAL` (like `tools/isi.py log`:
  request/reply pairs, unanswered requests, GUIDs named from OpaClient's interface table) would have shown
  "every CreateInstance completed 0x80030000" at once. Two time sinks of the session: `device.py build`
  reports a stand-in compile failure as one "failed" line and keeps the previous binary in the ROM (two
  boots tested an old stand-in), and the trace report's "likely blocked" list is empty when the stall is
  an asynchronous wait (APS's five BServer requests), so it needs a "pending since boot, never completed"
  view per client.

- **`sydb strace` silently ends at `--max 200`; the N8's screen needs `frame.seq`, not `screenshot`.**
  (2026-11-13, N8 `*#0000#` hang) Two hours went to tracing the wrong thing: `sydb strace MATCH --secs S`
  defaults to `--max 200` events, and when the cap is hit it clears the kernel KIPC bit, so the trace
  stops after a few seconds *exactly when the app under investigation starts*. The default should be
  large (or none, with `--max` only for a bounded sample), and the end of a run should say why it
  stopped ("hit --max 200"). Likewise `sydb screenshot` returns a black picture on a host-composed phone
  (N8/701/808): the picture is only in `<session>/frame.seq` (magic `FSEQ`, seq at 4, w/h/on at 8, pixels
  at 4096, geometry from `hmp xp /17wx 0xc0005000`). A `sydb screenshot` that decodes the frame sequence
  when `syborg-gl` composes on the host (as `sydb phone` does) would have shown the spinner/black window
  at once. Scratch decoder: `/tmp/n8shot.py` during the session — worth making it a tool.

- **Who is blocked *without* an IPC request: `tools/sydb/kwalk.py` (added 2026-11-13).** The trace
  report's "likely blocked" list only covers IPC, so a thread parked in `RSemaphore::Wait`, a mutex or
  a message queue is invisible — which cost an hour on the N81 splash stall (FbServ's two threads
  deadlocked on one of its own semaphores, no IPC pending at all). `kwalk.py` walks the kernel's
  `DThread` objects (runtime vtable, anchored on `TheScheduler.iCurrentThread`) and prints, per
  thread, the kernel call it is blocked in, read from `NThreadBase::iSavedSP`. Two gaps left:
  `sydb catch --kind any --action dump` never fires for a *killed* process (`RProcess::Kill` does not
  reach `DThread::Die`), so there is still no user-stack dump of a live blocked thread; and the
  thread walk only covers the low 16 MB of kernel RAM (later processes' DThreads were not found by the
  vtable scan — find the heap anchor, e.g. `DProcess::iThreadQ` of each process, instead of scanning).
  Also: the kernel's `KSEMAPHORE` trace bit (`--trace 0x80000010`) logs every semaphore Wait/Signal
  with its count and is the fastest way to see a lost signal — worth a line in docs/tools.md.

- **`kwalk.py --user N` (done 2026-11-22, N95 linked to its modem firmware).** Closes the first gap above: per
  thread it prints the registers saved on top of the supervisor stack (user r13, the exec call's return address)
  and the first N code addresses on the user stack, read through the owning process's page directory (physical
  reads via `Qqemu.PhyMemMode`, as uidump.py), so `tools/syb_sym.py addr` names where a blocked thread of *any*
  process waits. Names are now "Process::Thread" (unnamed DevSound server threads show up as
  `MmfAudioServer.exe::?`). It found Idle inside `CAknKeySoundSystem::BringToForeground` -> a synchronous key
  sound server call -> DevSound, in minutes. Still wanted: the output gets cut when gdb's reply is long (run it
  with `--name`), and a `--frames` mode that keeps only addresses whose preceding instruction is a call (as the
  catcher's call-stack scan does).
- **An ABI checker that counted stubs as implementations.** (2026-11-13, N81 splash stall)
  `tools/personality/check.py` compared the firmware EUSER's used SWIs against `personalities/*/exec.map`
  and treated an `!invalid` slot as present, so `F0a`/`F0b` (the N81 calls them for
  `User::LockedInc/LockedDec`, i.e. every `RCriticalSection`) looked implemented while our handlers were
  no-op stubs returning 0. Lesson for the family: a checker must distinguish "mapped" from
  "deliberately not implemented", and a review of skipped slots is worth more than the count it prints.
  Fixed (`supported_execs()` skips `!invalid`); `tests/device_py_test.py::ExecMapTest` keeps it honest.
- **`kwalk.py` on the moving memory model (2026-11-17).** On the SE P1i (syborgmv) `kwalk.py` finds 0 threads
  (its DThread vtable anchor assumes the multiple model's layout). Needed: find threads through the kernel's
  object container (K::Containers[EThread]) instead, so it works for every memory model.
- **sydb fork/restore and gdb (2026-11-17, SE P1i).** (1) `fork`/`restore` take the device from `$SYBORG_DEVICE`, not
  from the snapshot's session, so a P1i snapshot restored as an N95 (RAM size mismatch). (2) A fork resumed only by
  gdb (`dbg continue`) keeps its block devices inactive; the first flash write asserts in QEMU
  (`bdrv_co_write_req_prepare: !(bs->open_flags & BDRV_O_INACTIVE)`). Workaround: `qmp cont` first, with gdb
  `set breakpoint always-inserted on`. (3) The daemon dropped the connection twice during `dbg wait` after a
  breakpoint hit in a fork. (4) A `dbg attach` after a session restart can talk to a stale gdb: breakpoints set,
  never hit. Wanted: fork/restore read the device from the snapshot, resume through QMP, re-attach gdb per QEMU pid.
- **ngage_sess (2026-11-18, Nokia 6600 bring-up):** (1) `break VA=~LABEL` on a running machine is accepted
  but the logging catch only arms after a `pause`/`cont`; it looked as if the code never ran. Wanted: arm
  at once, or say so. (2) No `key` op: scripted presses go through QMP by hand, and the 6600's ekeyb
  ignores presses shorter than about a second (debounce). Wanted: `ngage_sess key CODE [--hold S]`.
  (3) `stack` printed stale words; it now marks the saved SP (DThread+0x158).

## From the P910i bring-up (2026-11-18, eka1/tools/ngage_sess.py)

- **Breakpoint budget:** with more than about six breakpoints/catches none fired, silently. The daemon should
  check each `Z1` reply and refuse (or warn) past the limit.
- **Conditional logging catches:** `VA=~LABEL?EXPR` ignores EXPR and logs every hit (about 1 s each): apply the
  condition before logging.
- **`x` on another process's run address** fails while that process is not mapped; translate through the owning
  chunk's home address (DChunk +0x28) automatically, as `stack` does.
- **An OSE request decoder:** a tool that takes a signal number and prints its swbp.dll stub, the awaited reply
  signals and the decoder's reads (done by hand with grep over a listing, see docs/devices/se-p910i/how-it-was-done.md
  s. 3), and a `p910i-gsm:` log reader that lists UNANSWERED requests per run.
- **EKA1 ROM disassembler without a cross toolchain:** `docs/eka1-ngage.md` "Reading the firmware" names an ARM
  objdump under `~/gcc-builds` that is not on every machine. What worked (2026-11-26, the 7650 camera): wrap ROM.bin
  in a one-section ARM ELF at 0x50000000 (40 lines of Python) and use `gdb-multiarch -batch -ex 'x/Ni VA'`; plus
  an import-stub resolver (ARM `ldr ip,[pc]; ldr pc,[ip]` and Thumb `push {r6}; ldr r6,[pc,#8]` stubs -> module and
  ordinal through each module's export table) and a DLL-reference lister. *Half an hour rebuilt by hand.* Cost:
  small (`eka1/tools/rom_dis.py`). The Ghidra scripts now find the snap install themselves (`tools/ghidra/*.sh`).
- **Leave finder:** a one-shot "who left with code N" (the CPU-state trace on User::Leave's first block, filtered
  and symbolised) instead of grepping qemu.log by hand.

## sydb sis uninstall UID (agent app removal)
- Gap: `sydb sis` installs but cannot uninstall; removing a game/app means hand-deleting sisregistry files, which leaves a half-registered state (hit during N-Gage ONE reinstall: stale `sisregistry/2000afbf` -> Error -1, then -11).
- Fix: a `sisuninstall.exe` devagent helper doing silent SWI uninstall by UID (mirror sisinst.cpp: `Swi::RSWInstSilentLauncher::SilentUninstall(TUid)` or `Launcher::Uninstall`), plus `sydb sis uninstall UID`.
- Noted 2026-11-24.

## N-Gage 2.0 game install Error -1 (emulator-side, open)
- `.n-gage` game install via the Games app fails with Error -1 on a clean phone, with BOTH the official release app (v1.0.6) and our build - so not our build, not stale state, not the dump.
- SWI/installserver step succeeds (registers UID 2000afbf); NGI content-extraction to `private/2000afbf` fails quietly afterwards (no panic, no SecEnv/DRM calls in the trace). SecEnv DRM LDD is identity-stubbed (src/standins/secldd).
- Games that "ran" were pre-installed on the real phone and carried in the drive image; the emulator install path has likely never worked.
- Repro is flaky: the Games UI only auto-offers the install inconsistently on first launch, and is a rotated Flash UI (uiprobe/ui_tree do not read it; only blind taps). A deterministic NGI-install trigger + KLOCDRV/KIPC trace harness is needed to RE the failing op in ngiinstaller.dll/playserver.
- Noted 2026-11-24.

## E32 image inspector for import fixups, relocation types and the exception descriptor
- The clang guest toolchain (docs/research/clang-apps.md) produced images that loaded but misbehaved: inferred
  (type 3) relocations, an unrelocated exception-descriptor word, a descriptor without the prel31 bit. elf2e32 --dump
  shows none of these per entry; each needed a hand decode or the ROM's DRTAEABI.dll disassembly.
- Wanted: `tools/e32dump.py IMG` listing each import fixup (DLL, ordinal, addend, code offset), each code/data
  relocation with its type and the target it points at (symbolised against the ELF), and the exception descriptor's
  four words with their relocation state. tests/clang_toolchain_test.py has a minimal E32 reader to start from.
- Noted 2026-11-24.

- **rawdec.sh language choice** (2026-11-25, n95-cmt idle hunt): `tools/ghidra/rawdec.sh` always uses `ARM:LE:32:v5t`, so ARMv6 Thumb code (MCUSW on the ARM1136: `uxtb`, `uxth`) stops decompiling at the first such instruction ("bad instruction data"); done: `GHIDRA_LANG=ARM:LE:32:v6` (default unchanged). Also: Ghidra does not follow the ARM compiler's `__ARM_common_switch8` helper (MCUSW 0xf04963d0: byte count, offsets, default, target = table + 2*offset), so every switch needs its cases seeded by hand; a pre-script that decodes these tables would give whole functions.

- **A new firmware overlay's build dir is not linked by `device.py build`** (2026-11-27, 808 res15 experiment): a
  `firmware/<fw>~name/` overlay with its own device id gets an empty `build/roms/<id>/<key>/`; `device.py build`
  then fails the identity check ("sw.txt version None") and `src/gcebe/build.sh` dies on a missing core-flat.img.
  Fix used: `python3 -c "import device; device.link_firmware(device.load(ID))"` (tools/ on the path), as
  tools/fw/inventory.py does. Wanted: `device.py build` (or a `device.py link ID`) links the cache itself.
- **Ghidra names for ROM DLLs without SDK import libraries** (same session): xip2elf names exports from the SDK's
  .dso/.lib only; AknLayout2scalable.dll came out as `_ordNN`. The Foundation source has the EABI `.DEF` files
  (mangled name per ordinal): xip2elf could take `--def FILE` to name them.

- **ROFS DLL code patching and dead-space finding** (2026-11-29, 808 QML density): `tools/res808/gen.py` has
  `e32_code_patch` (an E32 image from ROFS -> uncompressed, code patches with old-byte and relocation checks, CRC) and
  ad-hoc scripts found trampoline space (unused exports, deprecated warning strings, private inline copies). An
  "unused export" must be checked against every export at the same address: export 53 of xn3layoutengine.dll is
  imported by nobody, but its C1/C2 alias 52 is (home screen KERN-EXEC 3). Wanted: `tools/e32patch.py` (apply a
  patch list to a ROFS module) and `tools/deadspace.py MODULE` (exports/aliases no ROM module imports, not
  referenced by words or branches, relocation-free, aligned).

- **`sydb fork SNAP` then `catch add` before `resume` kills QEMU** (2026-11-29, C6-00): qemu.err
  `block/io.c:1993: bdrv_co_write_req_prepare: Assertion '!(bs->open_flags & BDRV_O_INACTIVE)'`: something wrote
  to a drive while the incoming migration still held the block devices inactive. `fork --run` then `catch add`
  works. Fix: arm catches without touching the drives on a paused fork, or activate the drives first.

- **`sydb sis install` selects every SIS option** (2026-11-29): the N-Gage trial patch has two options writing the
  same file ("Patch TS" / "UnPatch TS"). Worked around by editing the package (option 2's condition -> false). Wanted:
  `sydb sis install --options 1,3` passed to sisinst's option dialog handler.

## From the 6630 camera (2026-11-27)
- **A DMA register trace for qemu-ngage:** the camera's channel set-up (CSDP/CCR/addresses/counts) was found by
  adding a `qemu_log_mask` to the build tree's `hw/dma/omap_dma.c` for one run. A `-d trace:omap_dma*`-style switch
  (or a `--debug dma` in ngage_sess.py) would make it one flag.
- **ngage_sess.py `stack` on a thread name with brackets / a library name** fails silently or times out; listing
  which container a name is in (thread, chunk, library) would have saved a detour (CAESTILLCONVERTER is a DLL).
- **Conditional breakpoints** (`VA=LABEL?EXPR`) stopped on the first hit regardless of EXPR here too (P910i note above).
- **The ARM objdump** is at `build/toolchains/arm-2009q3/bin/arm-none-symbianelf-objdump` on this machine (the doc's
  `~/gcc-builds` path does not exist); `nokia6630` now has a `panic` catch (RThread::Panic 0x500ce040).

## From the 9500 IrDA (2026-11-29)

- **A wizard runner for fresh 9500 boots:** every test needs a fresh flash and the start-up wizard (lid open, F9 x5
  with ~12 s between presses; faster presses were lost or hung the wizard). A `ngage_sess.py` recipe op ("keys
  F9:12s x5, then shot") or `ngage_phone.py --setup` would save ~3 minutes per run.
- **Catches that tell user faults from kernel faults:** `dabt` froze the phone on an ordinary user-thread fault
  (MMFControllerProxyServer KERN-EXEC 3 when an IR item arrived). A `dabt-kernel` variant (mode/address filter)
  would leave user faults to the kernel, as on the phone.
- **The crash summary needs no ROM manifest:** it died on the 9500 (no `output/rom/manifest.json`), so the first
  data abort left no registers. Fixed (`rom_namer` returns no names); a 9500 module list would give names.
- **pkill -f in a tool command** matched its own shell and killed it; use the PIDs (`pgrep -f ...` then `kill`).
- **EKA1 sessions, from the 9300 Startup hunt (2026-11-29):** `ngage_sess.py stack` printed no frames on the 9300 (the
  saved SP sits in the run-address window; a manual scan of the home address worked); `x` takes a decimal count only;
  no memory-write op (forcing a branch flag needed a whole new boot); logging catches on hot kernel paths
  (`DTimer::After`, the tick one-shot) from boot stalled the start-up, so add them later with `break` or use
  `?r2==N` conditions; no delta-queue walker (the frozen tick queue was found by walking links by hand).
- **From the 9210 boot clock (2026-11-29, H-rae3-rtc):** finding "where does the kernel keep the time" took a RAM diff
  by hand (two `dump`s 10 s apart, words that grew by 10 or by 10^7: a `ngage_sess.py ramdiff SECS` op would print
  them with their VAs); there is no physical-to-virtual lookup (`gva2gpa` the other way: 2048 monitor calls over the
  kernel's VA range found 0x8040476C; the offline page-table walk read the wrong TTB for the 9210, ngage_run.py's
  `ttb=0x03000000`); `cont` after a write watchpoint fired re-hit the same store (bootstrap clearing loop) for ever, so
  a watch on a word that a loop clears is useless without a "skip N hits" or "value != 0" condition; the 9210 catch-all
  logs only the first 16 accesses per word (`RAE3_LOGALL=1` added, minus the clock block's idle writes).
- **Live GL server on the N9, from the swap-wait hunt (2026-12-03):** gdb attached to the running server (SCHED_FIFO)
  stalls the phone (0-2 fps in the measured run), and a gdb killed by `timeout` with breakpoints inserted kills the
  server at the next hit (end with SIGINT, then `detach`). gdb can't unwind TI's libraries, and an address breakpoint
  in their Thumb code needs `set arm force-mode thumb` (ARM by default: the server crashed). What worked: the diag
  build's per-call-site counters (KICKTOT, every 300 presents). Missing: a sampled call-site profile of the server's
  GPU waits without ptrace (e.g. kickcount.so recording `__builtin_return_address` chains per EVENT_OBJECT_WAIT).
