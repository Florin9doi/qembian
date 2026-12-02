# Nokia C6-00 d_display.ldd posting (overlay) API: what a stand-in must answer (2026-11-29)

Scope: mock-level. Just enough of the C6-00's own `d_display.ldd` (RM-612 42.0.004) to make our stand-in
(`src/standins/d_display/d_display.cpp`) answer N-Gage's posting surface the same way. Background:
`docs/research/ngage-c6-bounce-kernexec3.md`. Sources: Ghidra text in `build/ngage/c6/re/g/`
(`d_display.ldd.c`, `r_display.dll.c`, `PostingSurfaceFactory.c`, `PostingSurfaceFactory.elf` for vtables),
data words from the core image. [V] = read in code/data, [I] = inferred.

Names: `P` = posting object = device+0x530 (all `P+x` offsets below), `S` = the screen object
(`*(dev + 0x6f0 + 4*screen)`), `ch` = the logical channel. Our game's numbers in *italics*.

## 0. The game's request, decoded

Source (9 words = 0x24 bytes, `P+0x44`) [V layout from the checks]:

| w | value | meaning |
|---|---|---|
| 0 | 0x1111 | flags: bit0 double-buffer (2 buffers; else 3) [V `P[0x51]`], 0x10, 0x100, 0x1000; no 0x200 (driver-side ring), no 0x2000 (user-supplied buffers) |
| 1 | 1 | "buffering"/type: must be 1, 2, 4, 8, 0x10 or 0x11 else -19 [V] |
| 2,3 | 320, 240 | source width, height (must be >0, even; w*h*bpp <= 0xe1000) |
| 4 | 0x01000004 | format; FUN_8012b7d0 gives **4** for it (bytes per pixel used for the 0xe1000 limit and the stride) [V value; "bytes per pixel" I] |
| 5 | 0x00010001 | two shorts (aspect?), both must be nonzero else -41 [V] |
| 6..8 | 0, 1, 0x000a0004 | not checked by create [V] |

Destination (15 words = 0x3c bytes, `P+0xa4`), byte offsets [V from FUN_8012b880]:

| off | game | meaning |
|---|---|---|
| +0x00 | 1 | "dest rect valid" |
| +0x04/+0x06 | 80 / 480 | x, width (shorts) |
| +0x08/+0x0a | 0 / 360 | y, height |
| +0x0c/+0x0e | 0 / 320 | source crop x, width |
| +0x10/+0x12 | 0 / 240 | source crop y, height |
| +0x14 | 0 | (feeds the stride choice, `P+0xb8`) |
| +0x18 | 0 | rotation 0..3 (>3: -13) |
| +0x1c/+0x1e | 100 / 100 | two signed shorts, each must be in -100..100 |
| +0x20..+0x26 | 0,320,0,240 | second crop rect (x,w,y,h), same checks as +0x0c |
| +0x28.. | 1, 0... | not checked |

## 1. Controls and requests

DoControl switch FUN_8012fd8c, DoRequest FUN_80130a34 (0x2002 = DAT_801312c0 [V]).

### ctl 15 (0xf) create [V]
- a1 -> 8 words: `{TAny* src (0x24 bytes), TAny* dst (0x3c bytes), TInt screen, ...}`. Reads a1 (0x20), then
  src (0x24) and dst (0x3c) from user memory; a read fault returns its error.
- Calls FUN_8012ba38(P, src, dst, screen); on 0: `dev+0x534 = ch` (owner), `ch+0x68 = screen`. Nothing is
  written back. Return value = the walk in section 3.

### ctl 16 (0x10) capabilities [V]
- a1 = out (10 words), a2 = screen. screen >= 1 -> -25. Else writes 0x28 bytes:
  `0xe1000, 0x300, 0x300, 0x3311, 0x03000335, 3, 1, 1, 0, 0` (max bytes, max w, max h, supported flags,
  supported formats bits?, max buffers?, ... [field names I]). Returns 0 (or the write error).

### ctl 17 (0x11) get buffer (FUN_8012c2d8) [V]
- a1 = out, 3 words, written **only on success**:
  - w0 = `P+0x124 + 12*P[0x164]` = **linear address of the buffer** (see section 2); 0 if user-buffer mode (flag 0x2000).
  - w1 = stride in bytes (thunk_FUN_80133d18, below).
  - w2 = `P+0x12c + 12*idx` (third table word; never written in the paths read -> 0 [I]); 0 in user-buffer mode.
- Only if `P+0x17c` ("a req 0x2002 completed and its buffer not yet taken") != 0: clears it, `P+0x148++`, returns 0.
  Otherwise returns **-2** and writes nothing.
- w1 stride: if `P+0x1b4 == 0x40000000` (value after stop/initial, I) then
  - `P+0x1b0` set (effective rotation `(S+0x404 + dst.rot) & 3 == 0` and dst+0x14 == 0): **srcW * bpp = 320*4 = 1280**;
  - else (rotated): `bpp << 11` = 8192.
  - otherwise `srcW * (bpp / (flags&0x300 ? 2 : 1))` [ord685 = divide, I].
- User side ignores the return code: `r_display` ord16 copies the 3 zeroed locals even when ctl 17 fails [V].

### ctl 18 (0x12) / ctl 19 (0x13) post (FUN_8012c430) [V]
- ctl 18: a1 -> 3 words (only w0 is used, and only in user-buffer mode 0x2000: the user buffer address, must be
  nonzero else -39). ctl 19: no argument (zeros). `r_display` ord15 sends 18 if its object +0x84 != 0, else 19;
  the factory sets +0x84 = 0 -> **the game posts with ctl 19** [V].
- Order of checks: `P+0x178--` first (credits from req 0x2002); not created -> -18; `P+0x148 == 0`
  (no ctl 17 ever succeeded) -> -27; credit went negative -> -20; no postable buffer (FUN_8012c364 == 0) -> -1.
- Picks the buffer to show (driver ring, 0x200 clear): the one after the last shown (`P+0x16c`), normally the one
  ctl 17 handed out; marks it busy (`P+0x180+4*idx = 1`); first post also sets `P+0x16c = idx`.
  Then FUN_80126a68(S, idx) starts the transfer; returns its result (0 [I]).

### ctl 20 (0x14) settings (FUN_8012c5d8) [V]
- a1 -> 15-word dst (same layout as create's). Not created -> -18. `dst.rot != current rot` -> -46.
  Else adds the ctl 44 offset, re-runs FUN_8012b880 (section 3) against the stored source; returns its error,
  or stores the new dst and returns 0. Nothing written back. (The factory sends it from FUN_795f0f08.)

### ctl 21 (0x15) status (FUN_8012c76c) [V]
- a1 = out, 1 word. Not created -> -18; `P+0x194 == 0` -> -5 (0x194 is set by any create attempt that reached
  FUN_80133ebc). Else writes a hardware status word (vfunc 0x30 of `dev+0x16c`; meaning I) and returns 0.
  Stand-in: write 0.

### ctl 22 (0x16) cancel [V]
- If the pending 0x2002 belongs to this channel (`dev+0x54c == ch`): completes it with **-3** (KErrCancel), returns 0.
  Else returns -1.

### ctl 44 (0x2c) / ctl 45 (0x2d) posting origin offset [V]
- 44: a1 -> 2 words `{x, y}` stored in `S+0x32c/+0x330`. 45: writes those 2 words (8 bytes) to a1, returns 0.
- Create and ctl 20 add `x` to dst+0x04 and `y` to dst+0x08 before validating (FUN_80143388); the same to the
  rect at dst+0x34/+0x38. Initial value 0,0 [I]. The game reads it (45) twice and never sets it.

### req 0x2001 stop [V]
- Accepted only if `ch+0x74 == 0` and `dev+0x534 == ch` (owner); else DoRequest returns **-3**.
- No session -> -18. Else stores the status, `dev+0x534 = 0`, FUN_8012bec8: when the display is idle
  (`S+0x3e0 == 0 && S+0x3d0 == 0`) resets the session (`P+0xc = 0`, `P+0x1b4 = 0x40000000`); the status is
  completed with 0 from FUN_8012c7a4 when the stop is done [I where it is called].

### req 0x2002 buffer free / "wait for buffer" (FUN_8012c294 -> FUN_8012c200) [V]
- DoRequest: if `ch+0x70 != 0` (one already pending on this channel) -> -3. No session (`P+0xc == 0`) -> **-18**
  (completed at once). `P+0x1c != 0` (pending from any channel) -> -3.
- Else: `P+0x178++` (one post credit) and FUN_8012c06c looks for a free buffer:
  - found: completes the request **at once with 0**, `P+0x164 = P+0x168 = idx`, `P+0x17c = 1`.
  - none: request stays pending (`P+0x1c = ch`), completed with 0 by FUN_8012c178 from the display-done
    path (FUN_8012c7e8 / FUN_80126b08) when a buffer frees.
- Free buffer rule (2 buffers, ring mode): candidate = next after the last handed out (`P+0x164`), or 0 if
  nothing was ever handed out/posted. It is refused if it equals the last shown buffer (`P+0x16c`) or the one the
  display is scanning (`S+0x3e8`, 0xf000 when idle [I]).
- The completion value is always 0; errors only -18 (no session), -3 (busy / cancel).

## 2. Buffers [V unless marked]

- **Two** buffers (FUN_801424e8 fills 2 table entries; ring size `P+0x144 = flags&1 ? 2 : 3`, the game: 2).
- Allocated **once at driver init**, not at create: one physically contiguous block of
  `max(2*x, 0x1c2000)` bytes (FUN_801400ac/8014002c: `Epoc::AllocPhysicalRam` + `DPlatChunkHw::New`, attr
  0x44044), "No memory for PostingBuffer" if it fails. Linear base at `dev+0x64c`, physical at `dev+0x650`.
- Buffer i: linear = `base + i*0xe1000`, physical = `phys + i*0xe1000`, size **0xe1000** (921600 = 640*360*4) each,
  table `P+0x124 + 12*i = {linear, physical, 0}`.
- ctl 17 w0 = that **linear address, used directly by user code**: PostingSurfaceFactory's buffer object is
  `{vtbl, 1, w0, surfW(+0xac), surfH(+0xb0), w1}` (FUN_795f1f88); buffer vfunc 4 (export_4) returns +8 = **w0
  unchanged**; vfunc 0xc (export_5) returns +0x14 = **w1 (stride)**. No chunk handle, no offset, no mapping on
  the user side. So the mapping must be user-writable in every process (global) [I: attr 0x44044 decoded as user RW
  is not verified, but the API only works that way].
- Surface vfunc 0x20 (FUN_795f0cac) = r_display ord18 = DoRequest(0x2002); vfunc 0x24 (FUN_795f0cec) = r_display
  ord16 (ctl 17) with no error check, then wraps w0/w1; returns a NULL buffer object if surface+0x100 != 0.
- Stand-in consequence: allocate 2 x 0xe1000 contiguous at load (or at first create), map with
  `DPlatChunkHw::New(..., EMapAttrUserRw | EMapAttrBufferedC)` (as the stand-in already does for other buffers,
  d_display.cpp:762), and return its linear address. Display it by reading the physical/linear buffer at post.

## 3. Create validation with the game's exact request (FUN_8012ba38 -> FUN_80133ebc -> FUN_8012b880)

In order [V code; device state values I where marked]:

1. `S+0x26c` (UI rotated relative to the panel) set -> FUN_801344b4 may shrink the crop when downscaling;
   here crop 320 < dst 480, no change.
2. screen > 0 -> -25; `S+0x190 == 3` -> -25 (display state, I: off). Screen 0: pass if the display is on.
3. `S+0x110 != 0` -> -18 (another user of the display, e.g. TV-out/other overlay [I]). Assume 0.
4. `P+0xc != 0` (a session exists, from any channel, even our own) -> **-14**. First create: pass.
5. Flag sanity (0x1111): no 1&2, some of 7, not 0x10&0x20, some of 0x30, not 0x100&0x200, some of 0x300,
   not 0x1000&0x2000, some of 0x3000, not 1&0x200 -> pass (else -2).
6. w1 = 1 -> pass (else -19).
7. 320x240 > 0; 320*240*4 = 0x4b000 <= 0xe1000 -> pass (else -40); even -> pass (else -6).
8. Format 0x01000004 in {0x1000001,0x1000002,0x1000004,0x1000110,0x1000120,0x1000210,0x1000220,0x2000110,
   0x2000120,0x2000210,0x2000220} -> pass (else -13).
9. w5 shorts 1,1 nonzero -> pass (else -41).
10. FUN_80133ebc: sets `P+0x194 = 1`; format -> 0 (0x1000002 would give -4, unknown -13); flags: bit 4 (0x4) ->
    -2; needs 0x10 set, 0x20 and 0x2 clear -> pass.
11. Adds ctl 44 offset (0,0) to dst x/y.
12. FUN_8012b880:
    - dst valid: w 480, h 360 nonzero -> pass (else -43).
    - crop 320x240 >= 2x2, even, inside 320x240 source -> pass (else -6); 320*240*4 <= 0xe1000 (else -40).
    - second crop (+0x20) same -> pass.
    - rotation 0 <= 3 (else -13).
    - **screen bounds**: with `A = FUN_801434c8` (S+0x64, or S+0x68 if S+0x26c) and `B = FUN_80143494` (the
      other one): needs `480 <= A`, `80+480 = 560 <= A`, `360 <= B`, `0+360 <= B`; else **-40** (KErrTooBig).
      `S+0x64/+0x68` are swapped on 90/270 orientation changes (FUN_80128a?? at line ~4290), so A is the
      current horizontal extent. **Passes only if the driver sees a landscape 640x360 screen** (A=640, B=360).
      If it sees portrait 360x640: 560 > 360 -> -40, the factory leaves, no crash (and no game picture).
    - +0x1c/+0x1e (100,100) within -100..100 -> pass.
    - rotation 0, no 0x2000 -> pass. Scale limits: 480 <= 320*25, 360 <= 240*25 -> pass; src width 320 <= 0x300.
    - returns **0**.
13. Stores src/dst, mode flags (`P+0x15c` = 0x2000 = 0, `P+0x160` = 0x200 = 0, ring size 2), resets buffer state
    (`P+0x164/168/16c = 0xf000`, `P+0x170 = 0`, busy flags 0, `P+0x178 = 0`, `P+0x148 = 0`), fills the table,
    `P+0xc = 1`, enables the overlay; returns **0**.

Verdict: with the display on, no other session and a landscape screen as seen by the driver, the real driver
returns **0** for this request. The only state-dependent -40 is the landscape/portrait screen bounds check.
For our board: whatever `S+0x64/+0x68` the C6 driver would hold, our stand-in should validate against the
*current UI orientation* extents (640 wide x 360 high when the game runs landscape).

## 4. The double-buffer cycle (ring mode, 2 buffers) [V logic, timing I]

State: `next` (P+0x164), `shown` (P+0x16c, last buffer whose transfer completed or first posted),
`scan` (S+0x3e8), `credits` (P+0x178), `ready` (P+0x17c).

1. create: next = shown = none, credits 0.
2. req 0x2002 #1: credits 1; candidate 0 -> completes **at once, 0**; next = 0, ready.
3. ctl 17 -> buffer 0 (linear0, stride 1280). ctl 19 -> credits 0; posts 0 (busy[0]); shown = 0; transfer starts.
4. req 0x2002 #2: candidate 1 != shown(0) -> completes **at once, 0**; next = 1. ctl 17 -> buffer 1; ctl 19 posts 1.
5. Display-done of a buffer (FUN_8012c7e8): busy[idx] = 0, shown = idx, then retries a pending 0x2002.
6. req 0x2002 #3: candidate 0. If buffer 1's transfer has completed (shown = 1) -> completes at once with 0;
   else (shown still 0) -> pends, completes with 0 when buffer 1's transfer completes.
So: a 0x2002 completes when the buffer posted last has been taken by the display; it hands out the other buffer.

## 5. Proposed stand-in behaviour (sketch)

```cpp
struct TPost {                       // one per device (driver-wide, like dev+0x530)
  DLogicalChannel* owner;            // dev+0x534
  TBool created; TInt nbuf;          // 2 (flags&1) or 3 -> we keep 2 table entries like the phone
  TUint32 src[9]; TUint8 dst[0x3c];
  TInt next, shown, credits; TBool ready; TInt gets; TBool busy[2];
  TRequestStatus* wait; DThread* waitThread; DLogicalChannel* waitCh;   // pending 0x2002
  TInt offX, offY;                   // ctl 44/45
  DPlatChunkHw* chunk; TPhysAddr phys; TLinAddr lin;   // 2 x 0xe1000, EMapAttrUserRw, allocated at load
};
const TInt KNone = 0xf000, KBufSize = 0xe1000;

TInt Bpp(TUint f) { return f == 0x1000004 ? 4 : (f == 0x1000001 ? 2 : (f == 0x1000002 ? 3 : 2)); }

ctl15(a1): read {src*,dst*,screen}; read src(0x24), dst(0x3c);
  if (screen > 0) return -25;               // also -25 if display off
  if (p.created) return -14;
  r = FlagsCheck(src[0]) /* -2 */, Type(src[1]) /* -19 */, Size /* -40, -6 */, Format /* -13 */,
      src[5] shorts /* -41 */, Ebc(src) /* -2 / -4 / -13 */;     // first failing wins, order as section 3
  dst.x += offX; dst.y += offY;
  r = B880(src, dst, UiWidth(), UiHeight());  // -43, -6, -40, -13; screen bounds use current UI orientation
  if (r) return r;
  p.created = 1; p.owner = this; p.nbuf = 2; p.next = p.shown = KNone; p.credits = p.gets = 0;
  p.ready = 0; busy = {0,0}; return 0;
ctl16(a1,a2): if (a2 >= 1) return -25; write {0xe1000,0x300,0x300,0x3311,0x03000335,3,1,1,0,0}; return 0;
ctl17(a1): if (!p.ready) return -2;  p.ready = 0; p.gets++;
  write {p.lin + p.next*KBufSize, Stride(), 0}; return 0;     // Stride: rot==0 && dst[0x14]==0 ? srcW*Bpp : Bpp<<11
ctl18/19(a1): p.credits--; if (!p.created) return -18; if (!p.gets) return -27;
  if (p.credits < 0) return -20;
  idx = (p.shown == KNone) ? p.next : Next(p.shown);  busy[idx] = 1; if (p.shown == KNone) p.shown = idx;
  Present(idx);                 // copy/scale src rect of buffer idx into dst rect of the panel (or flag it)
  DisplayDone(idx);             // synchronous "transfer complete": busy=0, shown=idx, TryComplete()
  return 0;
ctl20(a1): read dst; if (!p.created) return -18; if (dst.rot != p.dst.rot) return -46;
  add offset; r = B880(...); if (!r) store; return r;
ctl21(a1): if (!p.created) return -18; write 0; return 0;
ctl22: if (p.waitCh == this) { Complete(p.wait, -3); p.wait = 0; return 0; } return -1;
ctl44(a1): read {offX, offY}; return 0;     ctl45(a1): write {offX, offY}; return 0;
req0x2001: if (p.owner != this) return -3 /*complete*/; if (!p.created) return -18;
  p.owner = 0; p.created = 0; complete 0;
req0x2002: if (p.wait && p.waitCh == this) return -3; if (!p.created) return -18; if (p.wait) return -3;
  p.credits++; p.wait = status; p.waitCh = this; TryComplete(); return 0;
TryComplete(): if (!p.wait) return;
  cand = (p.next == KNone) ? 0 : Next(p.next);           // Next = (i+1) % nbuf
  if (p.shown != KNone && cand == p.shown) return;        // still pending
  p.next = cand; p.ready = 1; Complete(p.wait, 0); p.wait = 0;
Close channel: cancel its pending 0x2002 (-3); if owner, stop the session.
```

Notes for the stand-in:
- With a synchronous DisplayDone the cycle never blocks (each 0x2002 completes at once), which matches a real
  phone whose transfer finishes within a frame. If the game must be paced, complete DisplayDone from a
  frame timer (~16 ms) instead.
- With this behaviour the game's sequence (15, 45, 11, 31, 45, req 0x2002, 17) gives ctl 17 = buffer 0's
  user-writable linear address, stride 1280: the NULL write cannot happen with the phone's own driver unless
  create failed (factory leaves, no crash) or req 0x2002 was not complete before ctl 17. So the real C6-00's
  KERN-EXEC 3 is most likely **not** a NULL address from ctl 17 [I]: candidates are the copy overrunning the
  buffer/stride (the game copies 0x9600 words linearly, 153600 bytes, fits 0xe1000), a non-user-writable
  mapping (attr 0x44044 unverified), or the NULL buffer object when surface+0x100 != 0 (a read at 0, not a write).
  A real-phone crash log (pc, FAR) would settle it.
