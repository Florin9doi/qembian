# GLES speed on hosted EKA2 (Pixel 3a): plan (2026-11-28)

Written as a plan from the code, the docs and the measurements of 2026-11-28 (section Status: what was done since).
[V] = read in the cited code/doc or in the cited public source; [I] = inferred (reasoning or estimate).
It continues `gl-transport-design.md` (steps 0-8 there made one round trip cheap: bells, direct reads, prefetch).
This plan is about **making fewer round trips** and about what remains after that.
Trigger: re3 (GLES 2, 640x360 window) at 2-3 fps in 3D scenes on the Pixel 3a; 808 Belle FP2 ROM, hosted.

## Status (2026-11-28, evening)

Implemented and measured with glplay (re3's recorded frames, `tools/glprobe/`, `src/n95apps/glplay`) on the Pixel 3a;
owner's check in the game: 2-3 fps -> ~40 fps in 3D, rain/traffic ~30.

| Phase | State | Commit | Measured |
|---|---|---|---|
| P0 | GLSTAT (exists), GLWAIT histogram + EXE-data maps/KB copied (hgl.cpp), glserver `--replay-fps` | 7e1ab22, 3ec4a94 | - |
| P1 | done: payload journal (SYBORG_GL_JOURNAL_PAYLOADS), `glserver --replay`, `glcap.py cut [--full]`, glplay (boot hook, landscape, streamed whole recordings) | bab6603, 5a40265 | host-only replay on the Pixel: 140-170 fps for re3's 3D frames |
| - | not in the plan, found with the probe: request spin 60 us -> 1 ms (H-gl-spin) | 3ec4a94 | 3.6 -> 15.8 fps |
| P2 | done (gl*Pointer batched) | bab6603 | requests/frame 1189 -> ~500 (fps unchanged until the spin) |
| P3 | done: EXE data >= 16 KB mapped, not copied (H-exe-data-map) | 5740f91 | kn_efile EXEMAPMIN=0: every switch mapped |
| P4 | done (uniforms, vertex attribs, glBufferSubData, glDelete* inline up to 4 KB) | bab6603 | - |
| P5 | done in the guest library (owner's choice; H-gl-guest-arrays), ES 2 and ES 1.1 | f92f075, 5740f91 | 18 -> 50 fps (800 frames); whole recording 75 fps average |
| P6 | binding shadows, no capture lock, no context switch per batch, errors drained once a second | 3ec4a94, 7e1ab22 | replay 3.50 -> 3.41 s (PC) |
| P7 | locations answered in the guest (H-gl-loc-cache) | 91f062d | re3: ~1 waiting call per frame left in its 3D frames |
| P8 | not needed: ~10-20 waits per frame left | - | - |
| - | not in the plan, found by profiling the probe: no exec calls per GL/VG call (thread id cached by TPIDRURW, the library lock a benaphore; H-khr-thread-id / H-khr-lock) | 931649c | exec calls 300,000/s -> 2,000-8,000/s; whole recording 75.7 -> 78.4 fps; QEMU probe 50-85 -> 145-333 fps |
| Section 4 | profiled during the replay's 3D part (perf on kn_efile, HSTAT): 1,300-3,800 thread switches/s, ~1,000 EXE data maps/s, 2,000-8,000 exec calls/s; no kernel-side hot path left. The game's own CPU (physics, audio mixing, streaming) is not in the probe: profile re3 itself next | - | - |

Rejected on measurement: Mesa glthread (no gain while contexts switch per batch; slower in one run).

## 0. Summary

| # | Phase | Effort | Expected [I] |
|---|---|---|---|
| P0 | Measure: sync calls by function, latency histogram, EXE-data switch bytes, host time per GL function; two zero-code A/Bs (`GLSPINUS`) | 0.5 day | decides the order below |
| P1 | GL probe: capture with payloads + deterministic replayer (the A/B instrument and the test oracle) | 1-2 days | none itself |
| P2 | `gl*Pointer` calls are batched (they never read memory) | 1 h | round trips per draw 5 -> 2; 3 fps -> ~7 |
| P3 | EXE data switched by mapping, not by copying, for large EXEs | 0.5 day | removes the re3 thread's memcpy (74% of its CPU) if 2.2 is right |
| P4 | Small constant payloads inline in the batch (uniforms, matrices, parameter vectors, small buffer data) | 1 day | round trips per draw 2 -> 1; ~14 fps |
| P5 | Posted kicks: draws and uploads do not wait; client arrays snapshotted by the board at the kick | 3-5 days | 1-5 waits per frame; limit becomes host GL time (~25 fps today) |
| P6 | Host replay cost: binding shadows, streamed vertex buffer, redundant-state filter | 1-2 days | host time per frame down 1.5-3x |
| P7 | Queries without a round trip (error latch, constant gets, locations), guest-chosen names | 1 day each, only if P0 shows them | small for re3 |
| P8 | Only if kernel entries then dominate: user-mapped ring, kick without the kernel | 2-3 days | 1-3 ms per frame |

In-process GL (32-bit Mesa inside the Symbian process) is rejected, section 3.9.

## 1. The path of one synchronous GL call today

1. App -> stub `khr2_<name>` (generated, `tools/gen-gles.py`): `khr_gl_call` takes the process mutex and appends
   `{op, words, thread id, fn, args}` to the 1 MB batch [V src/khr/gles.c, hostgl.cpp khrHostEmit].
2. `sync = has a pointer parameter OR returns a value OR name in {glDrawArrays, glFinish}` [V gen-gles.py:57,181].
   A sync stub calls `khr_gl_sync` -> `khrHostFlush` -> `DoControl(0x7f12, &gKick)` [V hostgl.cpp].
3. d_display: `GlLock`, `WriteReg` PID, FLAGS, KICK, `ReadReg` KICK [V d_display.cpp:335-346]. On hosted PID/FLAGS are
   deferred and the read is cached: one `Request()` per kick [V hgl.cpp Request].
4. `Request()`: `PrefetchKick` copies the descriptor and the command words into the channel (two
   `process_vm_readv` on itself) [V hgl.cpp:334-358], rings the server, spins up to 60 us (`GLSPINUS`), then blocks
   on `GlSem`; blocked requests are woken through the IRQ thread [V hgl.cpp:400-500].
5. glserver replays the batch (`syborg_gles.h`); every pointer is read with `gles_in` -> `process_vm_readv` on the
   board (seqlock-validated) [V syborg_gles.h:19, glserver.c:202-270]; results go to the write log.
6. Response; the board applies the write log (`memcpy` to a bounce buffer + `process_vm_readv` on itself per entry)
   [V hgl.cpp ApplyWlog].

On QEMU the same stub kicks the device in place (an MMIO exit, no thread hand-over) [V hostgl.cpp gRegs / 0x7f12].

## 2. Diagnosis model

`T_frame = N_wait * t_rt + N_entry * t_entry + T_switch + T_host + T_app`

- `N_wait`: kicks the caller waits for; `t_rt`: their mean latency. `N_entry`: kernel entries (`DoControl`).
- `T_switch`: process-switch work charged to the app thread (2.2). `T_host`: glserver time that is real GL work.

### 2.1 What the numbers already say

- 6000-7800 requests/s at 140-180 us = 0.85-1.4 s of waiting per second: the re3 thread is inside `Request()`
  practically all the time [I from the measurement]. 3.2 fps x ~2000 = 6400/s: **frame time = N_wait x t_rt**
  (2000 x 156 us = 312 ms). Host GL is not the limit: glserver busy 9-16%.
- 9-16% busy at 3.2 fps is still 30-50 ms of server time per frame [I]. With every wait removed and nothing else
  changed the ceiling is ~20-30 fps. That number includes per-request overhead (wake, one `process_vm_readv` per
  array, `glGetIntegerv` per pointer call and per draw [V syborg_gles.h gles_pointer, gles_draw_arrays]); the probe's
  offline replay (P1) gives the real GL part.
- 140-180 us is above the 60 us spin, so most requests take the blocked path (IRQ thread hand-overs)
  [I from hgl.cpp]. The design expected 30-80 us [V gl-transport-design.md 6.2].
- Per draw re3 issues ~3 `glVertexAttribPointer` + 1 `glDrawArrays` (151908 : 50636 in the QEMU capture) plus,
  probably, 1-2 `glUniform*v` [I]. At 5 sync calls per draw, 2000 per frame is ~400 draws.
- `glVertexAttribPointer` is sync only because it has a pointer parameter. The host does **not** read memory in
  it: `gles_pointer` stores the address; the data is read at the draw [V syborg_gles.h:314-336, 843-850].
  These round trips (about 60% of all [I]) buy nothing.

### 2.2 The 74% memcpy: a candidate

`MM::DoProcessSwitch` -> `ExeDataSwitch` copies the outgoing process's whole EXE `.data+.bss` to its alias and the
incoming one's back, with `memcpy`, on every process switch [V mutils.cpp:240-272]; the comment calls it "a few KB".
re3 has large static data (pools, arrays) [I: megabytes; check the E32 header]. Every blocked GL request lets
another process run, so re3's data is copied out and in again around it [I]. That fits "memcpy, called from an
anonymous rw region" (the hosted kernel image [I]) and the heavy-scene regime (500-1000 requests/s at 1-1.6 ms).
Not proven: P0 item 3 decides. Large DLL data is already switched by mapping (`procData.iFd`) [V mutils.cpp:190-206].

### 2.3 What to measure first (P0)

1. **Sync calls by GL function.** `st_end[]` counts kick enders for VG and EGL only [V syborg_gl.c:165, 2409].
   Add GL1/GL2 function numbers (two arrays of `GL*_FN_COUNT`), printed with `SYBORG_GL_STATS`.
   Gives N_wait by cause: pointer setters, draws, uniforms, gets, `glGetError`, gens.
2. **Latency histogram** on the board (planned in gl-transport-design.md 3, check whether it exists): buckets
   <50, <100, <200, <500 us, <1 ms, more; split "answered in the spin / blocked". Per request also the server's own
   time (response carries it), so `t_rt = wake + service + wake back` is split.
3. **EXE-data switch counter**: bytes and ns in `ExeDataSwitch`, per second, next to `HostedWsdCopied`
   [V mutils.cpp:165]. And `perf record -g` on the re3 thread, symbolised with `tools/hosted/profsym.py`.
4. **Host time per GL function**: `syborg_gl_fn_ns` covers VG/EGL [V syborg_gl.c:1085]; add GL1/GL2, plus bytes read
   per function (`st_in_direct`/`st_in_copied` exist as totals [V syborg_gles.h:26-33]).
5. **Kernel entry cost**: ns from `DisplayCtl` entry to `Request()` entry and back, averaged (`t_entry`).
   Decides P5 "board front" against P8.
6. Two A/Bs with no code: `GLSPINUS=0x200` (spin 512 us: does `t_rt` fall to the service time when the caller
   never blocks?) and the threads' core placement (re3 thread and glserver on the two big cores).
   Run them on the probe's replay (P1) once it exists; before that, on the same saved scene.

### 2.4 The GL probe and how this plan uses it

Today's capture (`syborg_gl_capture.h`, SYGLCAP1) records command words only; pointer payloads are missing
[V], so it cannot be replayed and cannot tell array sizes.

- **Capture** (server side, both targets): per kick, the command words plus every guest read the replayer made
  `{va, len, bytes}` and every result/write `{va, len, bytes}`, plus a frame mark at each present. The read hook
  is one place: `gs_mem`/`gles_in` on hosted, `gmem_rw`/`user_map_read` in QEMU. Format SYGLCAP2 =
  SYGLCAP1 records + a payload table per record; `tools/gpu_capture.py` reads both.
- **Replay 1, offline** (`glserver --replay FILE [--frames a-b] [--loop]`): the records go through the same replay
  code with a memory provider that serves the recorded reads; no board, no phone. Gives `T_host` per frame =
  the frame rate if the transport were free. Runs on the PC and on the Pixel.
- **Replay 2, through the channel** (`glplay`, a small 32-bit client using the channel as the board does;
  `tests/glserver_test.py` already has a fake board with guest memory [V gl-transport-design.md 4]): replays the same
  capture with a chosen policy (all sync as recorded / pointers batched / inline / posted). **This is the A/B
  instrument**: identical calls and payloads, only the transport differs. The inline experiment was lost to
  an A/B over different scenes; no change in this plan is judged on live gameplay alone.
- **Oracle**: the reads recorded per command are the truth the P5 front half must predict (5.2 test).
- **Static what-if**: `tools/gpu_capture.py --sync-report`: per frame, waits under each policy (today, P2, P4, P5).

## 3. Industry approaches mapped to our code

All remoting GL stacks converge on the same four things: (a) the client copies what the call may read before it
returns, (b) nothing waits except results, (c) the little state needed to size the copies is tracked on the
sending side, (d) the transport is a shared ring with a wake only when the other side sleeps.

| System | What it does | Source |
|---|---|---|
| Broadcom khronos client (Raspberry Pi userland, same code built for Symbian) | `RPC_CALL*` = queued, in order, no wait; `*_RES` = wait. Attribute pointers are client state; a draw computes the index range on the client, puts the client arrays into a server-side cache (`khrn_cache_lookup`) and sends the draw as a non-waiting control message; `glGetError` returns a client-side latch | [V glxx_client.c, khrn_client_rpc.h] |
| Android goldfish/gfxstream encoder | `GLClientState` tracks arrays and bindings; draws send array data (`glVertexAttribPointerData`); index range cache with shadow copies of buffers; flush at swap and at calls with results | [V GLClientState.h exists; rest from memory, I] |
| Mesa glthread | marshals calls into a queue for a second thread; uploads non-VBO vertices and indices at the draw so the draw need not sync; syncs when it cannot know the range | [V glthread_draw.c header comment, commit "upload non-VBO vertices and indices"] |
| Chromium command buffer | ring in shared memory with put/get offsets, transfer buffers for data, client-chosen ids, cached constant state, `glGetError` latch, flush at swap | [I, from memory] |
| virglrenderer / Venus, VMware SVGA | guest driver encodes into a command stream/FIFO; resources uploaded by transfer commands; fences for sync | [I, from memory] |

### 3.1 Pointer setters are not memory reads (P2). Gain large, effort trivial, no rule question

`gen-gles.py`: a set `NOREAD = {glVertexAttribPointer, glVertexPointer, glColorPointer, glNormalPointer,
glTexCoordPointer, glPointSizePointerOES, glMatrixIndexPointerOES, glWeightPointerOES}`;
`sync = (hasptr and name not in NOREAD) or ret != 'void' or name in SYNC`. Order is kept: the batch runs in order
before the draw that follows. Host unchanged. Works the same in QEMU (fewer MMIO kicks).
Host detail to fix with it: `gles_pointer` asks `glGetIntegerv(GL_ARRAY_BUFFER_BINDING)` per call [V]; keep the
binding in `Gl2HostCtx` (set at glBindBuffer/glDeleteBuffers).
Expected: 2000 -> ~800 waits per frame, 3.2 -> ~7-8 fps [I].

### 3.2 Inline constant payloads (P4): the reverted experiment, done with the probe

Precedent in our code: void OpenVG calls copy inputs up to 4 KB behind the command words, size computed from the
arguments (`khrVgPost`) [V gl-transport-design.md 9, vg2call.cpp].
- `gen-gles.py`: classify each size rule: **pure** = an expression over the call's scalars and constant tables
  (`v_size`, `count*k*4`, `gl1_count_*(pname)`, fixed 16/64) [V RULES]; **state** = needs host state
  (`gles_pix_bytes(... GL_UNPACK_ALIGNMENT)`, `GLES_STRING`).
- A void call whose pointers are all `const` with pure rules and whose payload is <= 4 KB is emitted with the fn
  word flagged (0x40000000, as before) and the bytes behind the arguments; larger or NULL -> today's sync form.
  The host case takes the pointer from the command words when the flag is set and checks the length against its
  own rule (a mismatch = the call is dropped with the error the host would give; the host stays the authority).
- Covers glUniform{1-4}{f,i}v, glUniformMatrix{2,3,4}fv, glVertexAttrib{1-4}fv, glLoadMatrix/glMultMatrix,
  glLight/Material/Fog/TexEnv/TexParameter/PointParameter vectors, glClipPlane, glDrawTex*v, glDelete* name lists,
  small glBufferData/glBufferSubData.
- The count tables in the guest are a rule question ("sizes on the host"): they are marshalling facts of the
  header, not GL state; the host re-checks. Ask the owner once; without the tables the uniform/matrix/attrib/
  buffer cases (pure arithmetic) still go in.
Expected: one wait per draw remains: ~400 per frame, ~14-16 fps at today's `t_rt` [I].

### 3.3 Draws and uploads that do not wait (P5): snapshot at the kick

The draw must read `[first, first+count)` of each enabled client array (or `[min index, max index]`) before the
app continues; the app may free or rewrite the arrays right after. Every system above copies on the sending side.
Two places can do the copy here:

- **A. The board (recommended; the guest stays forwarding-only).** `hgl.cpp` already copies the kick descriptor
  and the command words in the caller's thread with its process in place (`PrefetchKick`) [V], and the server
  already looks every read up in the prefetch table before touching guest memory [V glserver.c gs_mem; 16 entries,
  2 used]. Extend that: a **front half** walks the batch's commands, tracks the few facts needed
  (per context: array buffer and element buffer binding, per attribute {enabled, size, type, stride, pointer,
  client or buffer}, `GL_UNPACK_ALIGNMENT`, the thread's current context from the eglMakeCurrent it sees), and
  appends the exact ranges each command will read to the record. The record is then self-contained and the kick
  becomes a **post**: written to a ring, the server woken only if it sleeps, the caller returns at once.
  - Guest: stubs get a third kind besides "batched" and "sync": **post** = void, all pointers const
    (draws, glBufferData/SubData, glTex(Sub)Image2D, compressed uploads). The stub calls control 0x7f14 (new) ->
    register `KGlPost`. QEMU's device treats `KGlPost` as `KGlKick` (it already runs in place). No GL knowledge
    enters the guest.
  - Board: `src/hosted/variant/hglfront.cpp` + generated `hgl_front_gl2.h` (from the same RULES; ES 1.1 arrays
    second). Anything the front cannot size exactly (strings, an element buffer whose contents it has not seen
    together with client arrays, an unknown context, ES 1.1 palette skinning) -> the kick is a plain waited kick, as
    today, and a counter says why. Ranges are read with one `process_vm_readv` (iovec list) per record.
  - Ring: `syborg_glchan.h` v4: a record ring (8-16 MB) with put/get words, single producer (all kicks are under
    `GlLock` [V d_display.cpp:340]), `SRV_WAITING`-style need-wake flag (exists for the bells [V glchan words]),
    back-pressure when full (the producer waits on `get`). A waited kick is a record with "reply wanted": the
    server reaches it in order, so results and errors keep stream order.
  - Server: posted records never read guest memory (a miss in the record's table = front bug: the command is
    dropped, `GL_OUT_OF_MEMORY` latched, counted). Waited records work as today.
  - Cost: one kernel entry and one copy per posted call; ~400-800 entries per frame x `t_entry` (P0 item 5;
    1-3 us expected [I]) = 1-3 ms.
- **B. The guest library** (as Broadcom, goldfish, Chromium do): the same tracker in `src/khr`, payload copied
  into the batch, one kick per frame at eglSwapBuffers. Fewer entries, helps QEMU as much as hosted, about half the
  work of A. It puts array state into the guest, against the "guest = forwarding only" rule (the VG matrix shadow
  `vgshadow.cpp` is the precedent). Needs the owner's word; not assumed here.
- The tracker itself (bind/pointer/enable/delete -> ranges at a draw) is written once as plain C without GL
  (`src/khr/shim`-style shared file), so A, B, the probe's what-if report and the unit tests use one copy.

Expected after P5: waits per frame = eglSwapBuffers + results the app asks for; frame time = `T_host` + ~3 ms [I].

### 3.4 Host replay cost (P6), measured on the offline replay

- Binding shadows instead of `glGetIntegerv` in `gles_pointer`, `gles_draw_arrays`, `gles_draw` [V three sites].
- Client arrays: today each draw re-specifies every attribute with a host client pointer and Mesa uploads them
  [V gles_draw_arrays]. Alternative: one streamed vertex buffer per context (append the draw's ranges with
  `glBufferSubData`, orphan when full), attributes pointing into it; re-specify only attributes whose
  {size, type, stride, source} changed. Decide by the replay's per-function time on freedreno.
- Redundant state filter on the host (same value set again: glDepthMask/glDepthFunc churn, glEnable/Disable of
  an attribute already in that state, glTexParameteri per bind, glBindBuffer(0) repeats): a small cache in
  `Gl2HostCtx`, the call skipped. Gain small per call (Mesa filters most itself [I]); do it only for calls the
  per-function table shows.
- Identical-array reuse (Broadcom's `khrn_cache`: hash the array, reuse the server copy [V]): only if the probe
  shows the same bytes drawn repeatedly; static world geometry in re3 likely is [I].

### 3.5 Queries without a round trip (P7)

Only what P0 item 1 shows in the steady state. Candidates in order of usual weight:
- `glGetError`: answered by the board/host latch when no posted record is outstanding and the latch is clean; when
  records are outstanding it is a waited record (it must see their errors). No heuristic "assume no error".
- Constant gets (`glGetString`, limits, `glGetShaderPrecisionFormat`): cached per context after the first answer;
  the cache lives where the tracker lives (board in A).
- `glGetUniformLocation`/`glGetAttribLocation`: cache per (program, name) until the next glLinkProgram of that
  program. Apps normally do this at load time; skip unless counted.
- Names (`glGen*`, `glCreate*`): the host already maps guest names to host names (`gl2_name`) [V]; guest-side
  allocation would make them posts, but a failed create must still return 0. Load-time only; last.

### 3.6 Flush policy

With P5 a frame's calls flow continuously; waits happen at: eglSwapBuffers (pacing), any call with a result or an
output pointer (glReadPixels, glGet*, glMapBufferOES), glFinish, every EGL call, every OpenVG call that is sync
today. glFlush becomes a post. The batch is still kicked when it is full (1 MB) [V hostgl.cpp].

### 3.7 Latency of the waits that remain

After P2-P5 `t_rt` matters only ~5 times per frame for re3, but the UI (OpenVG, alf) still lives on round trips.
Use P0 items 2 and 6: if a longer spin halves `t_rt`, make the spin adaptive (spin up to the recent median
service time, else block); find why answered-late requests go through the IRQ thread chain.

### 3.8 Transport without the kernel (P8), only if `N_entry * t_entry` shows up

The device's register page can already be mapped for user mode (control 0x7f13) but hosted refuses user kicks
[V hostgl.cpp gRegs, hgl.cpp "user mode never reaches this page"]. A user-visible ring would need the snapshot in
the guest (variant B). Not before the owner decides B, and not before P5 is measured.

### 3.9 glserver as a thread, or GL in-process: rejected

- The Symbian machine is one **32-bit, freestanding** Linux process: no libc, soft-float calls, raw `clone`
  threads, its own signal and seccomp set-up, an address space laid out for Symbian (ROM at 0x80000000, kernel at
  0xC8000000/0xD0000000) [V src/hosted/README.md, tests.md]. Mesa needs a libc with pthreads and TLS on every
  thread that calls it, hard-float armhf libraries, and several hundred MB of address space for itself and its
  mappings [I]. Loading a second libc world into that process is a port of its own, and the 3 GB address space
  is already the scarce resource (pixel heap, chunk placement).
- A thread is impossible across bitness (glserver is 64-bit); a 32-bit glserver process would gain nothing.
- pmOS on the phone is aarch64; armv7 Mesa would be a second package root to maintain [I]. freedreno through the
  compat ioctls probably works [I], untested.
- What in-process would buy is "no hand-over per call". P5 gets the same (no wait per call) with a copy per
  draw, which Mesa's own client-array path does anyway.

## 4. Other hot paths, same lens (what to measure first)

| Path | Why it may matter | First measurement |
|---|---|---|
| Process switch | EXE data copied both ways per switch (2.2); local-chunk remaps (`HostedLocalScanned`) [V mlocal.cpp:38] | bytes/ns per second in `ExeDataSwitch`, switches/s by process pair |
| Thread hand-over / IPC | every Symbian context switch is a futex hand-over between host threads; an IPC round trip is two or more [V README picture; roadmap.md:130: 109k switches] | switches/s and ns per hand-over under the UI load; cores used |
| Exec calls | direct calls now, but slow execs are frequent: 80,000 `ChunkBase`/s from fbscli seen [V roadmap.md:336] | exec count by number (exists [V roadmap.md:239]) x ns for the top five |
| Display posting | KMS mode has no mirror any more (memcmp removed) [V commit c68b7d3]; non-GL apps still copy rows (h-display) | bytes copied per second by h-display with a software-drawn app |
| Audio | re3 mixes on the CPU; the sound pump thread wakes at a fixed period [I] | pump wake-ups/s and its CPU; underruns |
| File server | texture/model streaming in re3 goes through efile and the media driver stand-in [I] | requests/s and ns per local-drive request while streaming (KLOCDRV-style counter) |
| `GlLock` | one mutex serialises every GL client; wserv/alf composition waits behind re3's kicks and the reverse [V d_display.cpp:340] | wait time on `GlLock` per client; with posts the hold time becomes a copy |

Order: process switch first (cheap to count, possibly the 74%), then hand-overs. The rest only when a profile
of the scene after P5 points at them.

## 5. Correctness traps

1. **Errors when deferring.** GL errors are latched and read later by design, so posting is legal as long as
   `glGetError` observes every earlier call: it is a waited record in stream order. Board-side refusals (range
   unreadable) must end up in the same latch: the front marks the record "bad range" and the server sets
   `GL_INVALID_VALUE`/logs as `gles_bad` does today [V syborg_gles.h:371].
2. **Client memory lifetime.** Posted records carry copies; the server must never read guest memory for them
   (5.2: no `process_vm_readv` fallback for posts). Buffer-offset "pointers" (a buffer is bound) are numbers, not
   reads: the front must use the binding at the time of the pointer call, as `gles_pointer` does [V].
3. **Index range.** glDrawElements with client arrays needs min/max of the indices: from the client index array
   (read it once, use it for both), or, with a bound element buffer, from the buffer's contents, which the front
   does not have: waited kick (the host reads the buffer back, `gl2_read_bound` [V]). Spread indices (0 and
   1000000) make a huge range: cap the snapshot (16 MB) and fall back to waiting.
4. **glReadPixels, glFinish, glGet*, glMapBufferOES, eglSwapBuffers, eglCopyBuffers, eglWaitGL**: waited, after
   everything posted before them. `glMapBufferOES` returns guest memory the host fills [V gles.c khr_gl_map]: its
   unmap carries a pointer whose data must be read: waited as today.
5. **Threads and contexts.** Every command carries its thread id; the batch buffer is per process under the
   process mutex [V gles.c, hostgl.cpp]; the ring has one producer under `GlLock`. Two threads of one process with
   two contexts interleave in one batch: the front keys its state by (process, context), and learns the
   thread -> context map from eglMakeCurrent (a waited call whose result it can read). Shared objects: deleting a
   bound buffer in another context of the share group does not unbind it here; deleting it in this context does.
   An unknown situation marks the context "untracked": all its draws are waited from then on (counted).
6. **Process death** with posted records outstanding: the server must drop that owner's records at SYGL owner
   teardown, and never touch its memory (it does not: posts are self-contained).
7. **EGL surfaces**: resize/destroy of a window surface while posted draws for it are queued: EGL calls are
   waited records in the same ring, so order holds.
8. **OpenVG on the same channel**: `khrVgPost` queues into the same batch [V]; VG records keep today's kinds
   (waited) until someone gives them post rules. A post kick whose batch contains a VG/EGL command the front does
   not know -> waited.
9. **The 0x7f11 copy path** (the device cannot reach the batch pages): inline payloads (P4) travel inside the
   batch and work; posts are refused there and run as waited submits [V hostgl.cpp fallback, d_display GlSubmit].
10. **QEMU parity.** P2 and P4 are guest+host changes shared by both. P5: QEMU accepts `KGlPost` as a kick; the
    generated stubs are the same binary for both targets, so nothing may depend on "post returns before the draw
    ran". The capture format and the replayer are shared.
11. **The address-space seqlock** stays for waited records only; a post is copied in the caller's thread before
    it can be switched out (as `PrefetchKick`, interrupts off [V hgl.cpp Request]). Copy cost with interrupts off:
    cap one record's payload (16 MB -> waited) so a big upload does not hold interrupts.
12. **Back-pressure**: a full ring must block the producer without holding interrupts off; `GlLock` is held, so
    other GL clients wait: acceptable (they wait today for the whole round trip).
13. **Write log**: only waited records produce guest writes; the "log applied before any callback and after the
    response" rule [V hgl.cpp] is unchanged.

## 6. Roadmap with a test per phase

| Phase | Files | Done when | Tests (new unless said) |
|---|---|---|---|
| P0 counters | `syborg_gl.c` (GL kick enders, per-GL-fn ns and bytes), `hgl.cpp` (histogram, entry cost), `mutils.cpp` (EXE switch bytes/ns) | one GLSTAT run of the re3 scene fills section 2.3's table | `tests/glserver_test.py`: "gl_kick_enders_counted" (a batch ended by glDrawArrays shows in the GL table); `src/hosted/tests/kn_gl.cpp`: histogram buckets sum to the request count |
| P1 probe | `syborg_gl_capture.h` (SYGLCAP2), `glserver.c` (`--replay`), `tools/gpu_capture.py`, `src/hosted/glserver/glplay.c` | a captured re3 scene replays offline on the PC and on the Pixel with the same frame hashes | `tests/gpu_capture_test.py` (extend): payload round trip, truncated file refused, SYGLCAP1 still read; `tests/gl_replay_test.py`: capture of a synthetic client-array scene replays to the same glReadPixels hash; replay with a payload removed fails loudly |
| P2 pointer setters batched | `tools/gen-gles.py` (NOREAD), `syborg_gles.h` (array-buffer shadow) | A/B on the replay (policy "recorded" vs "P2"): waits per frame down by the pointer calls | `tests/gen_gles_test.py`: the eight stubs contain no `khr_gl_sync`, every other pointer stub still does; glserver_test "attrib_pointer_batched_then_draw": pointer set in an earlier batch command, array bytes changed before the draw -> the draw uses the new bytes (the read is at the draw); "pointer_with_buffer_bound_is_offset" |
| P3 EXE data by mapping | `memmodel/linux/mutils.cpp` `ExeDataSwitch`, `mprocess.cpp` (memfd per process for EXE data above a threshold, as large DLL data) | switch bytes/s ~0 with re3; memcpy gone from its profile | `src/hosted/tests/kn_*`: "exe_data_switch_large_maps": two processes with 4 MB of EXE data keep their own values across 1000 switches, bytes-copied counter stays 0; small EXEs still copied |
| P4 inline payloads | `tools/gen-gles.py` (pure rules, flag), `src/khr/gles.c` (emit with payload), generated host cases | A/B on the replay: one wait per draw left | gen_gles_test: classification table pinned (pure vs state) for every ES 1.1 and ES 2 function; glserver_test "uniform_matrix_inline" (value used is the one at call time: guest bytes changed after the call), "inline_length_mismatch_dropped", "inline_over_4k_is_sync", "inline_null_pointer"; a 0x7f11-path case |
| P5 posts | `syborg_glchan.h` v4 ring, `hgl.cpp`, `hglfront.cpp` + generated table, `glserver.c`, `d_display.cpp` (0x7f14), `gen-gles.py` (post kind), QEMU `syborg_gl.c` (`KGlPost`) | re3 scene: waits per frame < 10; frame time within 20% of the offline replay | host unit test of the tracker against the probe oracle: for every command of a capture, predicted ranges == recorded reads (`tests/gl_front_test.py`); glserver_test: "post_arrays_freed_after_call" (memory overwritten right after the post, picture correct), "post_then_geterror_sees_error", "post_ring_full_blocks_then_drains", "post_unknown_command_waits", "post_owner_dies"; `kn_gl.cpp`: post from two threads/two contexts; `tests/glserver_bells_test.py`: no bell when the server is awake |
| P6 host cost | `syborg_gles.h`, `syborg_gl2.h` | offline replay ms/frame down, picture hashes equal | replay hash equality per change; "redundant_state_skipped_not_reordered" |
| P7 queries | where the tracker lives | counted gets no longer wait | "geterror_latch_with_posts_outstanding", "location_cache_invalidated_by_link" |

Rules for every phase: an off switch (env) for before/after; judged on the probe replay first, then on the live
scene; `tests/device-smoke.sh` and `tools/gl_bench.py` (UI) must not regress; the N95/E90 ES 1.1 path and the
N8/701/808 UI run once on QEMU after P2, P4, P5 (shared stubs and replayer).

## 7. Is 2000 calls per frame re3's fault?

No. It is ordinary immediate-style GLES 2 use, and the phone's own stack makes each such call cheap:
- **N8/808 (Broadcom BCM2727)**: the GLES/EGL client is the VideoCore khronos client, the code published in
  Raspberry Pi's userland. Its RPC header has a `__SYMBIAN32__` branch ("use functions defined in khrpc.cpp")
  [V khrn_client_rpc.h]. In it, attribute pointers are client state, draws go out as non-waiting calls with the
  client arrays put into a server cache, void calls are merged into one control message, `glGetError` has a
  client latch [V glxx_client.c, khrn_client_rpc.h]. Only results wait. That the shipped Symbian^3 binaries
  behave exactly like the published source is [I] (high confidence: same macros, same file names in the ROM DLLs
  would confirm it; not checked here).
- **N95/E90 (PowerVR MBX, GLES 1.1)**: the usual PowerVR layout is a user-mode driver in the app's process that
  builds the scene in memory shared with the kernel services and kicks the hardware at flush/swap; a GL call is
  a function call [I, from PowerVR's general architecture; the S60 3rd binaries were not read].
- So the app pays ~0.1-1 us per call there and ~150 us here. The plan above is the same design those client
  libraries have, placed where our rules allow it.

## 8. Not settled

- The share of each sync cause in gameplay (the capture was mostly loading/menu): P0 item 1.
- Whether 2.2 is the 74% memcpy; re3's EXE data size.
- Why `t_rt` is 140-180 us instead of the 30-80 us designed: P0 items 2, 6.
- `t_entry` (decides P8 and how much variant B would add over A).
- Real `T_host` per frame on freedreno (offline replay); whether client-array uploads dominate it.
- The owner's word on: count tables in the guest (P4), variant B (guest-side tracker).
- armv7 Mesa on the phone was not tried; rejected on structure, not on a test.
