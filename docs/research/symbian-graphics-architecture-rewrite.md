# Symbian^3/Belle rendering and compositing: what a frame costs, and could the stack be rewritten under the same APIs?

Written 2026-12-03 for the owner's question during the N9 speed work (hosted 808 on a Nokia N9: OMAP3630, Cortex-A8
1 GHz, SGX530). Scope: **rendering** (how an app's drawing reaches its window or surface) and **compositing** (how
WSERV, ALF and GCE put windows and surfaces on the screen). Other parts (GOOM, Qt) appear only where they feed a frame.
Static work and existing measurements only; nothing was run for this document.

Markers: [verified] = read in the file or page named; [inferred] = a best guess, with its reason; [doubt] = open.
"L nnn" = `docs/research/n9-hosted-808.md` line nnn (the progress log).

## 1. Short answers

1. **The suspicion is half right.** The Belle stack is expensive by design: every Avkon pixel is drawn twice in two
   processes (recorded as commands, then replayed with OpenVG), a frame crosses four processes, and the screen is
   composed from a preserved, full-screen UI surface. It was designed for a weak CPU next to a multimedia chip with
   native OpenVG and a hardware compositor. But **most of the N9's frame time today is our emulation, not the
   architecture** [inferred: section 4]: OpenVG emulated with GLES 2 shaders, a GL server in another Linux process,
   and Symbian process switches that cost a futex and a remap each on one core.
2. **A rewrite under the same APIs is feasible** and the seam for it exists (the WSERV render-stage chain). It
   replaces about 0.85 MB of ARM code (roughly 45-75 thousand lines). For Nokia it was a job of 1-2 years for a team
   [inferred]. The hard parts are effects, the ALF client API and bitmap semantics, not WSERV itself.
3. **For us:** measure the split first (three counters, section 6). The largest structural gain open to us is a
   render stage that forwards WSERV's drawing to the host, where one compositor draws it: it removes two guest
   processes and the OpenVG emulation from an Avkon frame. It is a feature built on the recovered interfaces, not a
   recovery, and it loses ALF effects unless they are rebuilt.

## 2. How a frame is drawn and composed on the 808

### 2.1 The chain

| step | where | what happens | evidence |
|---|---|---|---|
| 1 | app process | `CCoeControl::Draw` -> `CWindowGc` calls are packed into the client buffer of Ws32.dll and sent to `!Windowserver` on flush | [verified] Ws32.dll is the only client of the server: `docs/research/belle-wserv-source-assessment.md:40` |
| 2 | EwSrv.exe | WSERV keeps each window's drawing as stored commands (the redraw store) and plays them into the first render stage's `MWsGraphicsContext` when the window is redrawn or uncovered | [inferred: EPL lineage of EwSrv (`belle-wserv-source-assessment.md` section 2); EwSrv itself is not recovered] |
| 3 | EwSrv.exe, render stages | chain from wsini: `sssrenderstage alf compositor platformcompositor` | [verified] `belle-wserv-source-assessment.md:116-117` |
| 4 | `alf` stage (alfrenderstage.dll) | **draws nothing**: writes every GC call and window-tree event as a command into a chunk shared with alfredserver; `End()` hands the frame's completion to alfredserver | [verified] `src/recovered/alfrenderstage/README.md` "What the module does", "From a window draw call to alfredserver" |
| 5 | alfredserver.exe (hitchcock.dll) | reads the stream; one canvas visual per window; `CHuiCanvasWsHwGc` replays the commands with OpenVG, optionally into a cached off-screen render buffer per window | [verified] `src/recovered/hitchcock/src/huicanvaswshwgc.cpp:2040-2075` (FindCachedRenderBuffer / CreateCachedRenderBuffer) |
| 6 | alfredserver.exe (huirenderpluginvg.dll) | draws the visuals into one EGL window surface: RGBA8888, OpenVG, `EGL_SWAP_BEHAVIOR = EGL_BUFFER_PRESERVED`, dirty rectangles; effects (blur, colourise, outline...) through off-screen buffers | [verified] `src/recovered/huirenderpluginvg/src/HuiVg10RenderSurface.cpp:203-210, 408-420, 478-484`; filters: the class table in its README |
| 7 | surface update server | `eglSwapBuffers` -> `SubmitUpdate(TSurfaceId, buffer, region)` to `!SURFACE_UPDATE_SERVER`, which tells the compositor and completes "available / displayed" notifications | [verified] `docs/research/surface-update-808.md` opcode table |
| 8 | `platformcompositor` stage (gcerenderstage.dll) -> gce.dll | WSERV's scene: one GCE layer per element (the UI surface, video, viewfinder, an app's own EGL surface); composes only if the scene changed | [verified] `src/recovered/gcerenderstage/README.md` "What it does" |
| 9 | BCM2763 | GCE's back end puts the layers on the panel | [inferred: gce.dll is 45% analysed; whether layers are blended by a GPU pass or by VideoCore's scan-out scaler is not read] |

Apps that draw with EGL themselves (OpenGL ES games, OpenVG, Qt with its OpenVG/GL graphics system, video) skip steps
2-6 for their content: their window is a hole in the UI, their surface a GCE layer, and each swap goes through steps
7-9 [verified for the public design: the ScreenPlay page, "Sources"; inferred for Belle's Qt: not read in the Qt
binaries]. The `compositor` stage (alfcompositorrs.dll, 57 KB) lets ALF control those layers
[inferred: named only, registry stage 10%].

### 2.2 What this design costs per frame, by construction

| cost | why it is in the design | marker |
|---|---|---|
| **Drawing is done twice.** WSERV decodes the app's commands and re-encodes them; alfredserver decodes them again and issues OpenVG | the `alf` stage was added on top of WSERV as a plug-in so that ALF could apply effects to any window without changing apps | [verified] README of alfrenderstage (the stage serialises, alfredserver replays) |
| **Four processes per UI frame**: app -> EwSrv -> alfredserver -> surface update server/GCE, and the completion travels back (alfredserver completes WSERV's `End`) | each layer was added as a server | [verified] alfrenderstage README step 6 (`SendAsynchronous(6, ...)`, `RunL` completes the frame); surface-update-808.md |
| **A full-screen UI surface with preserved contents** | dirty-rectangle drawing needs last frame's pixels; on a GPU without a cheap preserve this is a full-surface copy per swap | [verified] `HuiVg10RenderSurface.cpp:483`; the 808 sets "preserve allowed" unconditionally, where the EPL code asked for the Broadcom vendor string (`HuiVg10RenderPlugin.cpp:128-131`) |
| **One render target per window (cached render buffers) plus one per effect** | windows are re-used as images while they move or fade | [verified] `huicanvaswshwgc.cpp:2040-2075`, `HuiFxVg10OffscreenRenderbuffer.cpp` |
| **A composition step even with one layer** | the UI surface is only one GCE element | [verified] gcerenderstage README (element list; `End` composes when the scene changed) |
| **Bitmaps and glyphs come from CPU memory.** Fonts and icons are rasterised on the CPU into `CFbsBitmap`s and uploaded as VGImages | the GDI API has no "this bitmap changed" signal | [verified] `docs/research/808-resolution-experiments.md:298-300`; upload-per-change is [inferred] |
| **GPU memory pressure**: per-window buffers and per-app surfaces need a monitor that frees or kills (GOOM), fed by the `alf` stage | graphics memory was small and separate from system RAM | [verified] alfrenderstage README "GOOM feeding"; [inferred] the memory sizes |

What the design does **not** cost: fill rate. The screen is 360x640 = 0.23 Mpx. Even the SGX530 at 130 MHz blends
155 Mpx/s with a plain shader (L 396-398): one full-screen blended layer is 1.5 ms of pixels. The cost is the number
of passes and processes, and each pass's fixed cost.

### 2.3 Why Nokia's hardware hid these costs

- [verified] Every Symbian^3 phone had a Broadcom multimedia processor beside an ARM11: N8 = ARM11 680 MHz + BCM2727
  (VideoCore III); 808 = ARM11 1.3 GHz + BCM2763 with OpenVG 1.1 and OpenGL ES 2.0
  (https://en.wikipedia.org/wiki/Nokia_N8, https://en.wikipedia.org/wiki/Nokia_808_PureView).
- [inferred: from the stack's shape] The stack needs three things from the chip, and VideoCore has all three natively:
  an OpenVG implementation (ALF's renderer is OpenVG only on the 808: `EGL_OPENVG_BIT`,
  `HuiVg10RenderSurface.cpp:418-419`), a cheap preserved swap (the "Br" vendor test in the EPL code), and layer
  composition outside the 3D pipeline.
- [inferred] So "beefier GPU" is the wrong word for the S^3 phones: the BCM2727 was not a strong 3D chip. The
  architecture requires *a GPU of a particular kind* (native OpenVG, preserve, hardware layers), because the ARM11
  could not draw the UI itself. The move to the BCM2763 in the 603/700/701/808 came with Belle's heavier UI (more
  ALF effects, Qt Quick) and a faster ARM11 at the same time [doubt: no Nokia statement found on why the chip
  changed; the forum and news pages found give no numbers].
- [verified] Our N9 CPU is not weaker than the 808's: Cortex-A8 1 GHz against ARM11 1.3 GHz. [inferred: public
  DMIPS/MHz figures, about 2.0 against 1.25] So the Symbian code's own CPU work per frame should fit the N9 if it
  fits the 808.

## 3. The same frame on our hosts (N9), measured

Menu-grid scroll, the reference workload of the N9 work.

| quantity | value | evidence |
|---|---|---|
| Frame rate now | 20 fps drawing, 27 fps with the server's drawing off, CPU idle ~19% in both | [verified] L 653-656 |
| Drawing's share | ~12 ms per frame; without it ~37 ms of CPU and hand-overs remain | [verified] L 655-656 |
| GL round trips per frame (earlier trace) | alfredserver 9.1 (38.6 ms), surface update server 3.0 (32.8 ms), goom 5.6 | [verified] L 425-429 |
| Symbian process switches | 1447/s (at ~20 fps: ~70 per frame), each remapping DLL data before the fix | [verified] L 627 |
| Kernel time | 44% of all samples: futex 13.8%, mmap2 7.1%, clock_gettime 4.1%, process_vm_readv 3.5% | [verified] L 561-568 |
| GPU renders per present | 3.1 (the UI surface, a second surface, the composition into the window) | [verified] L 504-507 |
| GPU time per frame (130 MHz, corrected) | composition ~15.9 ms, UI surface ~13.7 ms | [verified] L 539-541 |
| Floor of one render on this driver | 360x640 FBO ~4.2 ms, 480x864 window ~7.8 ms (2.75 and 5.1 ms x 1.54) | [verified] L 512, L 539-541 |
| What ALF draws per frame | ~12 OpenVG image fills, 0.57 Mpx, 3/4 of it one whole-surface canvas copy; ~3 render-target changes; one composition layer, never opaque | [verified] L 464-466 |
| Cost of those fills | ~30 ms for ~4 ms worth of pixels: a per-fill cost, not per pixel | [verified] L 468-469 |
| Our OpenVG image paint against a plain quad | 9.6 against 155 Mpx/s before the shader fix | [verified] L 396-398 |
| Extra pass we added | the present thread: one more full-screen pass (replay 25.8 -> 23.2), live 15 -> 19 fps | [verified] L 613-614 |

Reading: the 808 sends very little per frame (12 fills, half a megapixel, one layer). The time goes into what
surrounds them.

## 4. Inherent to the design, or ours?

| part of the frame | inherent to Belle's design | added by our emulation | marker |
|---|---|---|---|
| App -> WSERV -> alf stage -> alfredserver, twice-encoded drawing | yes: guest CPU work in three processes | each process switch costs a futex hand-over and a data remap on our one-core hosted kernel | [verified] chain; [verified] L 561-568 for our cost |
| OpenVG fills | 12 fills per frame are ALF's | each fill is a GLES 2 shader draw with framebuffer binds that make TI's driver kick; a native OpenVG would batch them into one scene | [verified] L 488-490 (every glBindFramebuffer kicks; 1-7 kicks per fill) |
| Whole-surface canvas copy every frame | yes: the cached window buffer is drawn to the UI surface | - | [verified] L 465-466 |
| Preserved swap | yes: ALF asks for it | emulated by us with a copy when the driver cannot preserve | [verified] `HuiVg10RenderSurface.cpp:483`; L 392-393 (restores) |
| Composition of one layer into the panel | yes: GCE composes | scaling 360x640 to 480x864, blending a non-opaque layer, a second full-screen pass for the present thread | [verified] L 508, L 613 |
| GL request round trips (9 + 3 + 5.6 per frame) | the number of EGL/VG calls that need an answer is the 808's | each one is a blocking hop guest -> hosted kernel -> GL server process -> back | [verified] L 425-429, L 549-556 |
| GOOM's 5.6 GL round trips per frame | [doubt: why GOOM talks to GL in every frame; memory queries are the guess] | each is a hop | [verified] count only |

Estimate of the split for today's 50 ms frame [inferred, from the table in section 3; not measured as a split]:

- **GPU**: inherent floor on this SGX is two renders (UI surface 4.2 ms + window 7.8 ms = ~12 ms at 130 MHz, less
  at 195 MHz). We are near it after the present thread (~12 ms of drawing per frame), at the price of one extra
  pass. So the GPU side is now mostly the architecture's two passes on a driver with a high fixed cost per pass.
- **CPU and hand-overs (~37 ms)**: here the argument of section 2.3 applies. The real 808 runs the same Symbian
  code on a slower CPU and its UI is not a 27 fps UI [doubt: no measured frame rate of a real 808's menu scroll in
  the repo]. So the larger part of the 37 ms is ours: kernel time is 37-44% of the CPU (L 561, L 648), and the GL
  hops block a Symbian thread for 47-70% of the run (L 549-552, L 581). The guest's own user time is ~40% (~39 ms per
  frame at 10 fps, L 561-575) and is not yet split into ROM code and our user-mode code.

Verdict: the architecture explains **why a frame needs three renders and four processes at all**; our emulation
explains **why each of them costs several milliseconds**. On the N9 today the second effect is the larger one.

## 5. A rewrite that keeps the APIs

### 5.1 What stays, what goes

| layer | keep (compatibility contract) | replace |
|---|---|---|
| Client drawing | Ws32.dll's API and its IPC to `!Windowserver`; `CWindowGc`, `RWindow`, `RBackedUpWindow`, redraw events, `CCoeControl`, Avkon | nothing |
| WSERV core | window tree, ordinal positions, events, pointer and key routing, the redraw store, anim DLLs, CRP drawers (`CWsGraphicDrawer`), faders | the redraw store's playback target: per-window retained display lists instead of immediate GC calls |
| Render stages | the plug-in interface (`CWsRenderStage`, `MWsGraphicsContext`, `MWsScene`, tree observers), because Nokia's own stages use it | `alf`, `compositor`, `platformcompositor` -> one final stage that owns a scene graph and the GPU |
| ALF | the client API (alfclient -> alfappserver IPC: visuals, layouts, brushes, the `.fxml` effect files in themes) | hitchcock's roster/canvas/GC and huirenderpluginvg -> nodes of the same scene graph |
| Composition | `RSurfaceManager`, `TSurfaceId`, `RSurfaceUpdateSession` and its three notifications, EGL window surfaces on `RWindow`, EGL/OpenVG/GLES for apps | gce.dll and the hand-off to it; external surfaces become textures or overlay planes of the one compositor |
| Qt | QtGui's use of ws32 (ordinals 653/654 and the Belle additions) and EGL | nothing |

The target is what later systems did: each window is a retained list rasterised into its own texture only where it
is damaged; one compositor in one process blends the visible, damaged part once into the display buffer; opaque
layers are not blended; video and games go to overlay planes when the hardware has them; effects are extra passes
only while they run. UI frame: app -> WSERV (2 processes), 1-2 GPU renders, no preserved swap.

### 5.2 What is hard

| problem | why | marker |
|---|---|---|
| Redraw semantics | drawing outside Begin/EndRedraw, windows that never answer a redraw, backed-up windows, redraw-store discard under memory pressure: apps depend on the exact pixels and on when redraw events arrive | [inferred: EPL WSERV behaviour; EwSrv not recovered] |
| Transparent windows | per-pixel alpha windows, the transparency region, fading (`aknextendedfader`): must give the same result back to front | [verified] the fader plug-in exists (`belle-wserv-source-assessment.md:28`); semantics [inferred] |
| ALF effects | `.fxml` files in themes and apps drive a filter graph (blur, HSL, colourise, bevel, outline, and two 808-only filters, masked and organic): data, so every filter must exist with the same look | [verified] huirenderpluginvg README class table |
| ALF client API | hitchcock.dll is 479 KB, alfappservercore 143 KB: a whole scene-graph toolkit with a public API | [verified] registry sizes (`tools/registry.py status`) |
| Bitmaps | `CFbsBitmap` is CPU memory the app may change at any time; a GPU compositor must upload on every use or track changes; the same for glyphs | [inferred] |
| DSA and read-back | `RDirectScreenAccess`, `CWsScreenDevice::CopyScreenToBitmap`, screenshots, `GetPixel`: need a CPU view of composed pixels | [inferred] |
| Surface ownership | who frees a surface when its app dies, EGL_NOK extensions (the 701 black-UI bug came from one missing: `EGL_NOK_window_type_eglwindowbase`), the "displayed" notification timing | [verified] surface-update-808.md; project memory for the 701 case |
| Code inside WSERV | anim DLLs and CRP drawers are third-party code in the server; their ABI (vtables of `MWsGraphicsContext` and friends) is the contract | [verified] `belle-wserv-source-assessment.md:28-30` |
| GOOM | it reads ALF's and EGL's memory figures and kills apps; a new compositor must report equivalent numbers or GOOM misbehaves | [verified] alfrenderstage README "GOOM feeding"; consequence [inferred] |

Bit-compatible: the Ws32 and ALF client ABIs (ordinals), the EGL/VG/GLES entry points, the render-stage vtables as
long as Nokia's stages remain, theme and effect file formats. Free to change: the alf stream format (private to two
Nokia modules), everything inside alfredserver's drawing, gce.dll.

### 5.3 Size

| module | code | fate |
|---|---|---|
| EwSrv.exe | 200 KB | kept; redraw playback and the stage chain changed |
| alfrenderstage.dll | 37 KB | removed |
| alfcompositorrs.dll | 57 KB | removed |
| hitchcock.dll | 479 KB | drawing half rewritten, API half kept |
| alfappservercore.dll | 143 KB | kept, rebound to the new scene |
| huirenderpluginvg.dll | 87 KB | rewritten (GLES 2 or OpenVG) |
| gce.dll | 38 KB | rewritten |

Sizes [verified: `tools/registry.py status`, 2026-12-03]. About 840 KB touched. Our recovered code runs at 11-19
bytes of ARM code per line (huirenderpluginvg: 87 KB, 7,938 code lines; alfrenderstage: 37 KB, 1,921) [verified:
line counts of `src/recovered/*/src`], so the affected code is about 45-75 thousand lines, of which perhaps half is
rewritten [inferred]. For Nokia: 15-30 people for 1-2 years including compatibility testing over the app catalogue
[inferred: no data; by the size of the code and the test surface]. Nokia did a change of this kind once already:
ScreenPlay itself replaced the CPU frame buffer under an unchanged WSERV API, and the `alf` stage was added as a
plug-in without changing apps [verified: the ScreenPlay page states that back ends do not affect the public API;
alfrenderstage README]. What Nokia chose next was not this rewrite but a new toolkit on top (Qt Quick in Belle)
[inferred: from the 73 ROM modules that import QtDeclarative, `808-resolution-experiments.md:301`].

Would it make the same apps fast on a weaker GPU? For Avkon apps yes [inferred]: 1-2 renders and 2 processes
instead of 3 and 4, and no OpenVG requirement. Not for ALF-effect-heavy screens (the effects are the passes) and
not for Qt Quick apps, which draw their own scene with their own passes.

## 6. What we can do within qembian's rules

Rules that apply: recovered code is 1-to-1 and is the base for fixes and features; a replacement module is not
coverage; guest-side code for a moved-out API only forwards, state lives on the host.

### 6.1 Measure the split first

| # | measurement | what it tells | cost |
|---|---|---|---|
| 1 | **Guest instructions per frame, per Symbian process** (app, EwSrv, alfredserver, surface update server, goom), user mode only: perf counters on the N9 (the kernel has `HW_PERF_EVENTS`, `docs/research/n9-speed-roadmap.md:32-33`) or QEMU's instruction counting on the PC | the architecture's own CPU cost, independent of our hops. Multiplied by the A8's rate it gives the ms the Symbian code needs; the rest of the 37 ms is ours | 1 day [inferred] |
| 2 | **Per-frame ledger**: IPC messages and process switches between the four processes, GL requests by client and by kind (answered or not), fills, render-target changes, pixels drawn against pixels damaged | how far the 808's frame is from the ideal (damaged pixels once, one process hop), in counts that do not depend on the host | counters exist (`SYBORG_GL_COUNTS`, frametrace, `sydb strace`); 1 day to join them |
| 3 | **A real 808's frame rate** on the same scroll (high-speed video of the owner's phone, or a frame counter through the on-phone recorder of `docs/real-phone-tracing.md`) | the anchor: what the unchanged architecture does on its own hardware | [doubt: whether the owner has a working 808 at hand] |
| 4 | **WSERV without ALF**: an isolated QEMU session with `RENDERSTAGES platformui platformcompositor` (EwSrv's built-in default chain, `belle-wserv-source-assessment.md:110-111`) | the frame with steps 4-6 removed: the cost of the ALF indirection itself | [doubt: whether Belle's home screen and Avkon come up without alfredserver; the UMA UI stage is not analysed]. Never on the owner's phones |

Numbers we already have for the other two corners: the journal replay is the GPU alone (21-26 presents/s, L 531),
the no-draw run is CPU and hops alone (27 fps, L 653).

### 6.2 Changes, smallest first

1. **Host only (no guest change).** Make the GL server match what ALF actually sends: draw a run of fills on one
   surface as one scene (no rebinds, L 488), treat the whole-surface canvas copy as the surface's new content
   instead of a blit, answer GOOM's and the update server's per-frame queries without a GPU wait. This is the
   current N9 work; the floor is the two renders of section 4.
2. **Fixes in recovered ALF code** (allowed: recovered code is the base for fixes and features). Candidates once
   the hitchcock canvas slice and huirenderpluginvg are complete and swappable (`tools/recovered/slicelink.py`):
   render-buffer policy (no cached buffer for a window that is redrawn every frame), no preserved swap when the
   whole surface is redrawn, fewer synchronous EGL queries. Each needs measurement 2 to show it matters.
   [doubt: huirenderpluginvg is "tested 90%" in the registry but hitchcock is 30%; alfredserver's own code
   (alfappservercore, 10%) holds the frame loop.]
3. **A forwarding render stage (a feature, not a recovery).** A final stage of ours replaces
   `alf compositor platformcompositor`: it sends WSERV's GC calls, window tree and scene elements to the host over
   the GL channel; the host keeps a texture per window and composes once, straight into the panel. The command
   vocabulary is already known from alfrenderstage (0x01-0x62, its README) and the stage interfaces from
   `src/recovered/_shared/inc/graphics/`. Effect on an Avkon frame: 2 guest processes instead of 4, no OpenVG, 1-2
   renders. Losses and risks: ALF transitions and effects disappear unless rebuilt on the host; apps that are ALF
   clients still need alfredserver (it could stay as an ordinary surface owner); GOOM loses its feed; text needs
   the glyph bitmaps forwarded. Size: 4-8 weeks [inferred: the stage is a serialiser like alfrenderstage's 1,900
   lines, the host side a small compositor plus a GDI command player; the long tail is pixel compatibility].
   This is the only option here that removes architecture cost rather than emulation cost.
4. **Not proposed:** rewriting hitchcock or EwSrv in the guest. It is the Nokia-sized job of section 5 and gives
   us nothing option 3 does not.

Order: measurements 1 and 2, then decide between continuing 1 (host) and starting 3. If measurement 1 shows the
Symbian code itself needs under ~15 ms per frame on the A8, the remaining gap is ours and option 3 is not needed
for 30 fps.

## Open doubts

- [doubt] How gce.dll composes on the BCM2763 (a GPU pass or the scan-out scaler); decides how "free" step 9 is on
  the real phone.
- [doubt] A real 808's frame rate on the menu-grid scroll; without it the claim "the Symbian side fits a slower
  CPU" rests on the phone's reputation, not a number.
- [doubt] Why goom makes 5.6 GL round trips per frame (L 429) and what it asks.
- [doubt] Whether Belle's Qt apps draw through WSERV's GC path or their own EGL surface on the 808 (decides whether
  option 3 helps them at all).
- [doubt] Whether the 808 boots to a usable UI with `RENDERSTAGES platformui platformcompositor` (measurement 4).
- [doubt] No Nokia source found for the reason of the BCM2727 -> BCM2763 change, or for the graphics memory sizes
  of either chip.
- [inferred] Most of the 37 ms no-draw frame is our hand-over cost: from the kernel share (37-44%) and the blocked
  time on GL hops (47-70%); measurement 1 would verify it.
- [inferred] EwSrv's redraw store and transparency handling follow the EPL NGA server; EwSrv.exe (200 KB) is not
  recovered, only its plug-in contract.
- [inferred] DMIPS/MHz figures for Cortex-A8 and ARM11 are from memory, not from a source fetched today.
- [inferred] The rewrite's line count and effort (section 5.3) and option 3's 4-8 weeks are estimates from code
  size only.
- [inferred] alfcompositorrs.dll's role (ALF's control of GCE layers) from its name and the MAlfCompositionController
  import in alfrenderstage; the module is not analysed.
- [inferred] Bitmap upload on every use: from the GDI API's shape, not read in hitchcock's texture cache.

## Sources

- Repo: `docs/research/n9-hosted-808.md` (progress log), `docs/research/n9-speed-roadmap.md`,
  `docs/research/belle-wserv-source-assessment.md`, `docs/research/gcerenderstage-808.md`,
  `docs/research/surface-update-808.md`, `docs/research/808-resolution-experiments.md`, `docs/recovered.md`,
  `src/recovered/{alfrenderstage,gcerenderstage,hitchcock,huirenderpluginvg}/`.
- The ScreenPlay Graphics Architecture (Symbian^3 developer library): https://akawolf.org/documentation/pdk/GUID-D93978BE-11A3-5CE3-B110-1DEAA5AD566C.html
  (read through the search summary only; the page itself returned 403 today).
- Graphics Composition Collection Overview: https://akawolf.org/documentation/pdk/GUID-0DC3E5AA-1706-5255-ACD6-E7AB732E1095.html
- https://en.wikipedia.org/wiki/Nokia_808_PureView , https://en.wikipedia.org/wiki/Nokia_N8 (chip names and CPU clocks).
