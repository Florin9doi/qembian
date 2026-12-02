# Host-bridge service `audio` (PCM play and record)

Task `pixel-audio-hwdevice` (objective pixel-phone). Guest side: our PCM16 hardware device
`src/adaptation/audiobridge` (rawhwdevice.dll's place under A3F's audiocodec). Daemon side:
`tools/hostbridge/services/audio.py`. Transport: the host bridge (docs/hosted-eka2/host-bridge.md "As built"),
message mode. Tests: `tests/hostbridge_test.py` (`AudioServiceFake`, `AudioServiceReal`, `AudioDaemon`); guest
program `src/n95apps/pcmtest`.

**Status 2026-12-01: playback and record work in QEMU through our aamdaif.dll.** Where it is on:
- **Pixel bundle**: ROM variant `pixel` (the default ROM + H-audio-hostbridge), chosen by the host profile
  (platform/hosts/google-sargo.toml `[bundle] rom_variant`; tools/hosted/device-bundle.py `--variant`, new).
- **QEMU default ROM: unchanged** (the original aamdaif on the DSP stand-in), because a QEMU phone plays through
  syborg-snd (`sydb ... --audio host` / the phone window): with our links its sound would go to the daemon's WAV files
  instead, a regression for QEMU use. `--variant audio-hostbridge` (or `pixel`) turns it on for a session.
- The rawhwdevice.dll experiment never goes into a ROM ("Blocker").

QEMU checks (isolated session build/sydb-audio; build/evidence/audio-hwdevice-2026-11-30/):
| check | result |
|---|---|
| WAV clip (playfile `z:\system\sounds\digital\basic_tone.wav`, 241 ms) | `play-NNN.wav` 48 kHz stereo: ~0.3 s engine lead-in silence, then a 0.25 s ~460 Hz tone [V] |
| AAC (playfile `Ahoy.aac`, 14018 ms) | 14.18 s WAV, music the whole length; 0.8 % of samples clip (the engine's output exceeds 24-bit full scale at that volume) [V] |
| ringtone preview (Settings > Profiles > General > Personalise > Ringtone > Tones > Alarm 1) | loops in the WAV with identical 16.00 s periods (rate right) [V] |
| record (`pcmtest record 2000`, 8 kHz mono) | 32000 bytes in 2.1 s, peak 8192, 4000 zero samples = exactly the fake's 1 kHz sine [V] |
| daemon down (`sydb hostbridge stop`) | data dropped in real time from the clock (Ahoy: 14133 ms for 14018), playback completes, OPEN retried every 2 s; after `hostbridge start` the next sound plays [V] |
| start-up tone | this seed's boot sound is a silent 0.5 s burst, the same on the stock path (`--audio wav`): nothing to compare [V] |

Record "failure" traced (2026-12-01): data flowed from the start; pcmtest asked for 4 KB per read and waited for
`MaiscRecordComplete` after `Stop()`, which S60 never calls (Stop completes the pending read with KErrAbort -39).
Test bug, fixed in pcmtest. The stock path really records nothing in QEMU (the DSP model has no capture data).
Daemon-down pacing bug fixed: one buffer per timer tick ran 1.56x slow (the 20 ms timer rounds to 31 ms ticks); the
link now counts buffers against the clock.

## The stream, in one picture

```
 DevSound / A3F audiocodec ──(CMMFHwDevice seam: Start/Stop/Pause, FillThisHwBuffer / ThisHwBufferFilled ...)──┐
   rawhwdevice.dll (ours) ── one channel per stream: OPEN, then WRITE per filled buffer (<= 8 KB, a copy at once)
                             at most 2 WRITEs waiting; last buffer -> DRAIN; its answer -> Stopped()
                             record: READ -> EmptyThisHwBuffer (sync) -> ThisHwBufferEmptied -> next READ
   hostbridge.ldd ── syborg-hostbridge (QEMU / hosted) ── hostbridged: service `audio`
                             fake: a WAV per stream (<session>/audio/play-NNN.wav), consumed in real time;
                                   record = a 1 kHz sine or HOSTBRIDGE_AUDIO_RECORD
                             real: ALSA (libasound via ctypes), non-blocking, polled by the daemon's timers
```

## Ops (request op, payload little-endian; reply status 0 or a Symbian error)

| op | name | request | reply | notes |
|---|---|---|---|---|
| 1 | OPEN | `u32 dir` (0 play, 1 record), `u32 rate` Hz, `u16 channels` 1/2, `u16 format` (1 = S16_LE, 2 = S24 in 32-bit LE words), `u32 period bytes`, `u32 periods`, `u32 transport` (0 = message), optional `u32 planar chunk` (frames per channel, left chunk then right; 0 = interleaved) | `u32 stream` (1), `u32 host buffer bytes`, `u32 ring` (0) | rates 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000; anything else, format != 1, transport != 0: KErrNotSupported; short: KErrArgument; ALSA busy: KErrInUse, ALSA refuses the format: KErrNotSupported, other ALSA open errors: KErrNotReady. OPEN on an open channel closes the old stream first |
| 2 | WRITE | PCM, interleaved | `u32 frames queued so far` (low word), `u32 xruns` | answered when the host has queued it (the pacing); a partial frame waits for the next WRITE; play streams only (else KErrArgument) |
| 3 | READ | `u32 max bytes` | PCM, whole frames, <= max, <= 8192 | answered once min(max, one period) is there; record streams only |
| 4 / 5 | PAUSE / RESUME | | | while paused no WRITE/READ/DRAIN is answered |
| 6 | DRAIN | | | answered when everything written has been played (record: at once) |
| 7 | STOP | | | drops queued data; waiting WRITEs answered KErrCancel; the stream stays open |
| 8 | CLOSE | | | closes the stream (waiting requests: KErrCancel). Closing the channel does the same |
| 9 | POSITION | | `u64 frames` played/captured, `u32 xruns`, `u32 delay frames` | |
| 10 | SET_VOLUME | `u32` 0..0x10000 | | fake: recorded; real: logged only (the gain path is task audio-gain-path) |
| 11 | SET_ROUTE | `u32 device id`, `u8 on`, `u8 output`, `name[30]` | | recorded (route events, audiodevicecontrolplugin's record); short: KErrArgument |

Without a stream (never opened, closed, lost) every op but OPEN and SET_VOLUME answers KErrNotReady.
A CANCEL drops the request without an answer (the LDD has already completed it).

NOTIFY (host to guest, unsolicited): **3 LOST** `{i32 error}` when the device fails while open; the waiting requests
are then answered with KErrDied and the stream is gone. Reserved for the ring: **1 PERIOD**, **2 XRUN**.

Underrun (play): the device runs dry and plays silence; counted when more data follows, never after the last buffer
(regression test `test_no_xrun_counted_after_drain`). Overrun (record): the oldest data is dropped and counted.

## Guest contract (what the hardware device does with it)

From src/recovered/rawhwdevice/README.md "Interface our replacement must implement":
- `SetConfig` before `Init`: the TTaskSampleRate bit (8000..48000, 12000, 24000; others keep the previous rate,
  default 8000) and stereo mode (1 mono, else 2). `CustomInterface` answers NULL for every uid.
- `Start(2 decode)` = play, `Start(1 encode)` = record: opens the channel and the stream (OPEN waits at most 2 s:
  a daemon that does not answer fails Start with KErrTimedOut). No daemon: KErrNotReady at once; no `audio` service:
  KErrNotSupported; nothing is posted to the observer then. Start while running: KErrAlreadyExists; after Pause:
  RESUME. Start before Init: KErrNotReady.
- Buffers: ~40 ms each (multiple of 4 bytes, 512..8192), one `CMMFDataBuffer` lent at a time through
  `FillThisHwBuffer`, always from an active object. A filled buffer becomes a WRITE (copied by the LDD at once); at
  most 2 WRITEs wait for the host. Last buffer (flag or length 0): DRAIN, then `Stopped()` once, asynchronously.
- Record: READ `{bytes of one buffer}`; its data goes to `EmptyThisHwBuffer` synchronously; the next READ after
  `ThisHwBufferEmptied`.
- `Stop` from any running state: cancels every request, closes the channel (the daemon drops the stream),
  `Stopped()` posted once. `Pause` only while running, else KErrNotReady. `StopAndDeleteCodec` / `DeleteCodec` /
  the destructor release silently.
- A request failing while running (daemon gone: KErrNotReady from the LDD; device lost: KErrDied): `Error(KErrDied)`
  once, then stopped.

## Modes and environment

| | fake (sydb sessions, tests) | real (the phone: run.sh starts `hostbridged --mode real`) |
|---|---|---|
| play | `HOSTBRIDGE_AUDIO_DIR`, else `<socket dir>/audio/`: `play-NNN.wav` per stream, header valid after every WRITE; a virtual device consumes in real time from a `HOSTBRIDGE_AUDIO_BUFFER_MS` (200) buffer | ALSA PCM `HOST_ALSA_PCM`, else `plughw:CARD=$HOST_ALSA_CARD` (host profile `alsa_card`), else `default`; latency `HOST_AUDIO_LATENCY_MS` (100); non-blocking; a sound shorter than the start threshold is started by DRAIN |
| record | 1 kHz sine at 1/4 full scale, or `HOSTBRIDGE_AUDIO_RECORD` (a 16-bit WAV, looped, first channel copied) | the same PCM, capture |
| log | `audio: op=open ...`, `op=drained`, `op=close ... secs= xruns=` in hostbridge.log | the same |

What the phone needs: **alsa-lib** (`libasound.so.2`; the service binds it with ctypes, nothing else beyond python3).
For the speaker on sdm670 the mixer routing must be set once (UCM: `alsaucm -c sdm670 set _verb HiFi set _enadev
Speaker`, package alsa-ucm-conf / alsa-utils) [inferred: not tried on the phone] [doubt: is UCM routing needed at
all, or does the default mixer state already reach the speaker?]. The card id `sdm670` in
platform/hosts/google-sargo.toml is [inferred] [doubt: a guess; check `cat /proc/asound/cards` on the phone]. PipeWire/PulseAudio holding the card makes
OPEN fail with KErrInUse; then set `HOST_ALSA_PCM` to a PCM that goes through them, or stop them.

## Blocker on the 808 (2026-11-30): the audio server wants the mixer link

Our device replaces rawhwdevice.dll correctly at the ECom level (it loads from ROFS3 instead of the XIP original:
QEMU session 2026-11-30, `SYBCODE: Z:\sys\bin\rawhwdevice.dll code=7bda4000`), but on the first PCM stream at boot
(EikSrvs' MMF controller, ~42 s) the **audio server thread panics `AudioServer -2`** before our `Start` is called:
- catch (sydb `catch add --category AudioServer`): `User::Panic` from saaudioserver.dll+0x9c66 in the RStreamCtrl
  handler, fn 5 (**Activate**) -> 0x80903584 -> 0x80908b28 [V Ghidra saaudioserver.dll.elf];
- 0x80908b28 sends an EAP control message `libeapcontrolup ord16(engine, {uid 0x4010000a, ...}, stream port +0x14c)`
  and panics -2 when it fails [V];
- with the original rawhwdevice the same stream works: hwdevicebase's `Init` creates `CAudioLink` -> aamdaif's
  factory -> for this route the **mixer link** (CMixerAudioLink, libeaplinkup), which attaches the stream to the ARM
  audio processing engine (EAP) inside the audio server; the EAP mixes everything at 48 kHz stereo into the DSP ring
  (`MdaifDriver stream 0 -> syborg-snd slot 0: 48000 Hz 2 ch`) [V log, I: that the attachment is what ord16 needs].

So a standalone CMMFHwDevice is not enough on this firmware: whatever replaces the data path must still satisfy the
server's Activate for mixer-routed streams. Options (for the owner / the next task):
1. Keep a **silent link**: our device also creates `CAudioLink` (AudioServerProxy ord4) at Init and answers its
   buffer requests with silence (as hwdevicebase does on underrun), sending the real PCM to the bridge. Server and EAP
   stay happy; costs the EAP's mixing of silence; still only PCM clients (AAC/MP3 ringtones and tones keep the old
   path, so "the ringtone preview" would still not reach the bridge).
2. Replace **aamdaif.dll** (task audio-aamdaif-replacement): same problem for mixer types unless the replacement link
   also attaches to the EAP; then every decoded format is caught.
3. Take the **EAP's output** (the MdaifDriver ring, already our stand-in) to the `audio` service: one 48 kHz stereo
   stream with everything (PCM, AAC, tones, key clicks) mixed and volume applied. Below the adaptation layer the
   owner wants replaced, but the cheapest complete path; the op set above fits it unchanged (one play stream).

## The aamdaif seam (2026-12-01)

Traced (Ghidra: saaudioserver, aamdaif, mixeraudiolink, audioprocessingengine; QEMU catches):
- The server's stream Activate needs the stream's EAP input attached: the stock CMixerAudioLink does it in ConstructL
  (`libeapcontrolup` ord24 with the handle RAudioLink Query returned). So mixer types 1..6 stay the original factory's.
- The EAP itself asks aamdaif (ord2, XIP import) for its device links: type 7 = 48 kHz stereo out, 8 = 48 kHz stereo in,
  9/11 = 8/16 kHz mono out, 10/12 = 8/16 kHz mono in (EAP config builder 0x808fc0da), then calls link slots 6 SetObserver,
  7 StartL, 8 StopL, 4 Params (TAudioLinkParams: rate/channels/bytes per sample read with aacommon ord28/29/35),
  10 / 11 buffer back. Its observer: slot 1 fill (0x808fba40), slot 2 consume (0x808fbb92); each works on whole
  blocks of 160/320/480 samples x bytes per sample, planar halves for stereo; the type-7 stream is 24-bit samples in
  32-bit words, chunks of 240 left then 240 right.
- Both importers of aamdaif are XIP, so ours is a ROM blob (tools/recovered/build.py, `[[rom.recovered]]` at 0x80380000,
  new build.py key `import_libs` for ROM DLLs without an SDK import library). A blob has no unwind tables: nothing
  leaves through its frames; mixer types are a tail call (assembly thunk) into the original factory, kept in the ROM.

Guest: `src/adaptation/audiobridge/aamdaif` (CHostLink: 2 buffers of ~20 ms, at most 2 WRITEs in flight, DRAIN at
StopL, the stream closes with the link). OPEN carries format 2 (S24 in 32) and a 7th word, the planar chunk; the
service converts to S16 interleaved (and back for record). SET_ROUTE (op 11) takes the payload proposed by the
audio-route-ads research: `{u32 device id, u8 on, u8 output (0 speaker 1 earpiece 2 headset 3 BT 4 HDMI 5 USB), name[30]}`;
recorded only, nothing sends it yet.

Bug fixed on the way (regression test tests/audiobridge_build_test.py): the observer interface declared in an anonymous
namespace with no implementation made GCC emit direct calls to `__cxa_pure_virtual` ("Pure virtual 174" in the EAP).

## Later: the shared ring (task hostbridge-pcm-ring)

OPEN's `transport` = 1 will ask for a ring: the reply's `ring` names the shared area (QEMU: pages the hostbridge LDD
owns and announces by physical address; hosted: a memfd page), header `{magic, size (power of two), write counter,
read counter, xrun counter}`, free-running byte counters (play: guest produces, record: host produces). WRITE/READ
are then unused; NOTIFY 1 PERIOD (at most once per period) wakes the guest, 2 XRUN counts; PAUSE/RESUME/DRAIN/STOP/
CLOSE/POSITION/SET_VOLUME stay as they are, so the guest device changes only its data path.
