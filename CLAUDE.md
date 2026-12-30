# wfview / wfweb Development Guide

## Project Overview
Headless app for controlling amateur radio transceivers (Icom, Kenwood, Yaesu,
FlexRadio).
The only user interface is web-based (browser). There is no desktop GUI.

There are two builds, both browser-driven:
- **Server** — Qt5 C++ binary built from `wfweb.pro`. Connects to the rig over
  USB or LAN and exposes HTTP + WebSocket. Required for LAN rigs, classic
  FreeDV, reporter spotting, and unattended deployments.
- **Standalone** — pure-browser SPA, no C++ in the loop. Drives a USB Icom
  directly via Web Serial. Built by `tools/build-static.sh` into a static
  `dist/` directory (published to https://wfweb.k1fm.us by
  `.github/workflows/pages.yml`).

Both builds share the SPA frontend (see "Frontend layout — three forks" below).

---

## Build

```bash
# Server build — Linux. ALWAYS use wfweb.pro, NOT wfview.pro
qmake wfweb.pro && make -j$(nproc)

# Server flags: -b (daemon), -l (logfile), -s (settings file), -n (top-bar name tag)

# Windows GUI launcher (separate exe, Qt Widgets) — build.bat and the Windows
# CI job build it after the server; standalone:  cd launcher && qmake && nmake release

# Standalone build — pure browser bundle, no C++ toolchain needed
tools/build-static.sh dist/
tools/serve-static.py              # local test on port 8000 (fixed), always serves <repo>/dist (no-store)
```

See `BUILDING.md` for platform-specific prerequisites (Linux/Windows/macOS) and
more on the Standalone bundle.

---

## Architecture

### Core Signal Chain
```
Server build:
  Browser (WebSocket commands)
      -> cachingQueue (deduplication, prioritization)
      -> rigCommander (command encoding, CI-V protocol)
      -> serial port (USB) or icomUdpHandler (LAN)
      -> radio

Standalone build:
  Browser
      -> SerialRigTransport (resources/web-standalone/transport/serial-transport.js)
      -> in-browser CI-V codec (resources/web-standalone/civ/icom.js)
      -> Web Serial port
      -> radio
```

### Key Components
| Component | Role |
|-----------|------|
| `servermain` | Main app logic, web server init |
| `cachingQueue` | Command queue with dedup and priority |
| `rigCommander` | CI-V command encoding/decoding |
| `webServer` | HTTP + WebSocket server (separate QThread) |
| `rigCtlD` | Hamlib rigctld TCP server (port 4532, lives on webThread) |
| `ConsoleStatus` | Terminal status page (URLs, rig, ports) shown instead of the log on an interactive TTY; main thread |
| `audioConverter` | Codec conversion (rig format <-> PCM) |
| `icomUdpHandler` | LAN UDP transport (3 channels) |
| `radeProcessor` | RADE V1 modem encode/decode (separate QThread) |
| `freedvProcessor` | Classic FreeDV codec (700D/700E/1600, separate QThread) |
| `freedvReporter` | Socket.IO client for FreeDV Reporter (qso.freedv.org) |
| `rade_text` | Self-contained RADE EOO callsign encoder/decoder (C) |
| `direwolfProcessor` | Vendored Direwolf modem (300/1200/9600 baud, AFSK + G3RUH FSK) |
| `ax25LinkProcessor` | AX.25 connected-mode link state machine (own dispatch thread for DLQ) |
| `aprsProcessor` | APRS frame parser, station db, beacon scheduler (lives in webserver thread) |

### Web Server
- HTTP/HTTPS on port 8080, WebSocket on 8081 (configurable via `WebServerPort` in prefs)
- Set port to 0 to disable; enabled by default
- Frontend: vanilla JS SPA, bundled via Qt resources (`resources/web.qrc`)
- Backend: `src/webserver.cpp`, `include/webserver.h`
- REST API documented in `REST_API.md`
- The page's files are answered with keep-alive (`httpWait` / `httpAnswered`),
  everything else closes: with a connection per file (60-80 per load), one lost
  on the way left the page on LOADING for 20 s

### Frontend layout — three forks
The browser SPA lives in three sibling directories. **Each build pulls from a
specific subset; deleting or breaking a file in one fork cannot affect the
other.** No Direct/Server runtime gates: each `index.html` is single-purpose.

| Dir | Used by | Contents |
|-----|---------|----------|
| `resources/web/` | C++ server build (`wfweb.pro`) | Server-only `index.html`, `transport/websocket-transport.js`, `debug.html` |
| `resources/web-standalone/` | Static bundle (`tools/build-static.sh`) | Standalone `index.html`, `transport/serial-transport.js`, `civ/`, `wasm/` |
| `resources/web-shared/` | Both | `index.html`-side modules and pure assets: `theme.css` (design tokens + `.wf-*` kit), `packet.js`, `recorder.js` (+ vendored `lamejs/`), `needle-meter.js`, `rx-jitter.js`, `cw-keyer.js`, `transport/rig-transport.js` (base class), CW decoder JS family, `ggmorse-wasm.js`, JS8 family (`js8.mjs`, `js8-panel.mjs`, `js8-panel.css`), `models/`, `digits/`, `digits-sprite.png` |

Build inputs for `ggmorse-wasm.js` (the `.cpp` wrapper + license) live in
`resources/ggmorse-src/`, alongside `resources/build-ggmorse-wasm.sh`. The
script fetches upstream ggmorse itself at the commit pinned in `GGMORSE_COMMIT`
(no submodule; bump the hash to update, rebuild, commit the WASM). None of
these are browser assets, so they're kept out of the SPA dirs entirely.

Build mechanics:
- **Server**: `web.qrc` aliases keep runtime URLs at `/web/...` regardless of
  whether the file lives under `web/` or `web-shared/`. C++ never sees the
  source-dir distinction.
- **Standalone**: `tools/build-static.sh` copies `web-standalone/` and then
  `web-shared/` into the same `dist/` layout (no collisions today; if there
  ever are, standalone wins because it's copied first).

When you want to share a file between both builds:
1. `git mv resources/web/<file> resources/web-shared/<file>`
2. Delete the duplicate from `resources/web-standalone/`
3. Update its `web.qrc` `<file alias=...>` line so the source path is `web-shared/<file>` (the alias stays the same — no C++ code changes)
4. Add it to the explicit file list in `tools/build-static.sh` — top-level `web-shared/` files are copied by name, not by glob (only its subdirectories are copied wholesale)

### Shared theme + component kit (`theme.css`)
`resources/web-shared/theme.css` is the single source of UI styling for both
builds (linked from each `index.html`, aliased in `web.qrc`, copied by
`build-static.sh` — same plumbing as `js8-panel.css`). Two layers:
- **Design tokens** (`:root`) — colors, type scale, spacing. Use these vars
  instead of hardcoded hex/px.
- **Component kit** (`.wf-*`) — one button / tab / field / progress shape for
  every mode panel. Each panel keeps its identity by setting `--mode-accent`
  via a `.mode-*` helper (`.mode-cw`, `.mode-digi`, `.mode-js8`, `.mode-packet`,
  …); the `.wf-*` components inherit that tint through `var()`.

Design intent is "one component kit, tinted per mode". Do **not** reintroduce
per-panel button/tab/input styling — set a `--mode-accent` and reuse `.wf-*`.

### BAND picker
The BAND overlay recalls the rig's band stacking register like the front-panel
key: the page sends `setBand {bsr, reg, save}` (CI-V `1A 01`), the transport
applies freq + mode + filter (`applyMemoryToVfo` on the server, the `1A 01`
branch of `serial-transport.js` on Standalone) and the normal readback
confirms. `bsr` comes per band in `rigInfo.bands[]` (rig-file `Bands\N\BSR`,
exported by `extract-rig-caps.py`; 0 = no register) and those bands fall back
to `setFrequency` with the page's `bandLastFreq`. Icom only: the Kenwood/Yaesu
rig files list band codes under the same "Band Stacking Reg" label, but their
commanders turn it into a native band-select (`BD`/`BU0`/`BS`) with no readable
record, so `addBandCaps` reports `bsr: 0` for them and the virtual rig. Data mode from the register is intentionally not applied
(wfweb owns data mode).

**The rig never stores the VFO into a register on CI-V tuning** — only its own
BAND key does (IC-7300 bench, 2026-10-09). So `save` names the register being
left (its `bsr` + the slot the page last recalled there, `bsrReg`) and the
transport stores the current VFO in it first, read-modify-write: a write
without the data/tone bytes gets NG, so the reply's bytes after the filter are
echoed back verbatim (`bandStackType.tail` / `parseBandStackReply().tail`),
which also keeps tones and sidesteps the per-rig layout of those bytes. On the
server, `queue->add()` echoes both the read and the write through
`receiveCache()` synchronously with the queue mutex held: the read echo has
freq 0, the write echo is flagged by `bsrWriteEchoPending` — touching the queue
on either deadlocks the server.

### Mode panels put the VFO back
FT8/FT4 and JS8 force USB and retune to their dial frequency on open. Both
`index.html` snapshot frequency + mode + filter first (`saveVfoSnapshot`) and
restore it on close (`restoreVfoSnapshot`) — skipped when the band was changed
inside the panel, and handed over instead of restored when one panel opens
straight over the other (`vfoSnapshotHandoff` in `closeOtherModes`). The
restore sends `setMode {value, filter}` as one command on purpose: a trailing
`setFilter` rebuilds from the server's mode cache before the mode reply is
back and would undo the mode. Packet and FreeDV do not use this.

FT8 / FT4 TX is taken off in one place, `digiDisarm()` (audio stopped,
`setPTT false`, nothing queued or armed): HALT TX, closing the panel (before
the VFO restore), FT8 <-> FT4, a band pick, ESC, and `digiTxWatch()` when the
dial leaves the frequency TX was armed on by over 1 kHz or the mode changes
(the panel's own QSY goes through `digiSetDial`). The first tone is 0.5 s into
the slot in both modes (`DIGI_START_S`). A call that is not standard is sent as
`<CALL>` (`digiMsgTo`) and compared without the brackets. A QSO is logged when
our RR73 is out. A TX AudioContext that does not run ends the over without PTT
(`streamDigiAudio` → `onDone('failed')`). `tests/digi_panels.mjs` (Playwright,
via `tests/test_digi_panels.py`) checks all this and JS8 on both pages - run it
after any change to the panels.

### Mode defaults are set once
`modeCleanCheck` (server page) sets a digital mode's sideband, 3 kHz filter and
squelch when it opens or the band asks for the other sideband (`modeClean.side`,
`modeClean.wide`); what the operator picks after that stands. Never write a
default as a check that keeps putting it back (USB on 40 m FreeDV was undone
twice a second, 2026-12-30). `tests/mode_settings_page.cjs` (test_flex.py)
covers every mode: a new mode goes in there.

### Operating reference (what each mode needs)
Custom is a starting point, not a rule: other stations do it differently, so
the operator can always pick something else.

| Mode | Usual sideband / mode | Audio it needs | Squelch | Exceptions seen |
|---|---|---|---|---|
| Voice SSB | LSB below 10 MHz, USB above; 60 m is USB | about 100-2900 Hz | operator's | data on any band is mostly USB |
| FT8 / FT4 / JS8 | USB on every band | 200-3000 Hz | open | frequencies: WSJT-X / JS8Call `FrequencyList.cpp` (40 m FT4 = 7.0475) |
| FreeDV / RADE | as voice | centred on 1500 Hz: V1 750-2250, V2 about 1075-1925 | open | USB on 40 m (7.177). RADE locks on the wrong sideband too and the speech is gibberish; V2 locks within about 30 Hz |
| SSTV | as voice | 1200-2300 Hz | open | FM on VHF (the ISS, 145.800) |
| Packet 300 | USB or LSB (HF) | 1600 / 1800 Hz tones | open | |
| Packet 1200 / APRS | FM (VHF) | 1200 / 2200 Hz tones | operator's on FM, open on SSB | |
| Packet 9600 | FM without emphasis (Flex: DFM) | flat | operator's | never plain FM |
| YSF / P25 | DFM | flat, no EQ, no CTCSS | open | |

A signal at dial D on USB and one at D + 3 kHz on LSB with its centre at
1500 Hz look the same on the scope: check the reporter's dial frequency.
Dial-side rule: USB audio lies above the dial, LSB below it. Data never goes
through noise reduction, EQ, compressor or speech processor, and has its own
fixed TX level.

### Meter faces
The top-bar meter (`#meterCanvas`) has two faces, picked in `drawMeter()`:
- **Bar** — the IC-7300 tile bar, inline in each `index.html` (`drawSMeter` /
  `drawTxMeters`): Po on top, a tap-to-cycle second row (SWR/ALC/COMP/Vd/Id).
  On the server page the RX bar is animated like AetherSDR's SMeterWidget
  (`meterAnimStep`: `meterShown` follows `meterVal`, 45 ms up / 180 ms down,
  peak `meterPeakDb` falls 10 dB/s, reset every 10 s). A Flex pushes every
  LEVEL reading at once (no flush window), and the periodic `meters`
  message leaves `sMeter` out on a Flex. Polled rigs: Po / SWR / ALC are in
  the queue only while transmitting (`webServer::setTxMeterPolling`, from
  PTT and the rig's TX status, posted - never from inside `receiveCache`);
  in receive the S meter has the Highest slot to itself (~140 ms on an
  IC-7300 over LAN, was ~420 ms). `-S` keeps the old always-on polls;
  `tests/test_meter_polling.py`.
- **Needle** — `resources/web-shared/needle-meter.js`, the IC-7610 screen
  meter. One pointer: S on RX, the selected reading on TX, so `po` joins the
  tap cycle there. The face is vector, from geometry measured off the rig's
  screen (scale arcs and needle have *different* centres); each scale is a
  `[reading → needle angle]` table, so the needle points at the printed value
  on any radio. Readings arrive ~5 Hz — the spring-damper in that file is what
  makes the motion continuous; it runs on `requestAnimationFrame` only while
  the needle is moving.

FUNC > METER cycles `AUTO / BAR / NEEDLE` (`localStorage wfMeterStyle`). AUTO
is the needle on the rigs in `NEEDLE_RIGS` (radios that draw this face
themselves), the bar elsewhere. `body.meter-needle` carries the layout: the
meter row of the `#radio` grid grows and the canvas takes the face's aspect.
The backends send the Power calibration table as `poCal` in `rigInfo` /
`rigConnected`; the page derives the rig's rated power from it for the Po %
scale of both faces.

### Mic clipping (server page)
The capture worklet (`startMic`) counts flat tops (3 samples in a row at full
scale) in what the browser hands over, ahead of any gain: `micClipped()` shows
CLIP on the mic VU and, while transmitting, a notice (once a minute). The MIC
slider cannot undo it - the input level of the operator's computer is too high.
PC MIC boost goes through a limiter at -1 dBFS. The server log's "mic audio"
line says "CLIPPED N times".

### Standalone runtime — what replaces the C++ server
Without a server, the browser does in JS / WASM what the Server does in Qt:

| Server (C++)                          | Standalone (browser) |
|---------------------------------------|----------------------|
| `cachingQueue` + `rigCommander`       | dedup FIFO + CI-V codec inside `serial-transport.js` and `civ/icom.js` |
| serial port / `icomUdpHandler`        | `transport/serial-transport.js` (Web Serial) |
| Per-rig `.rig` files in `rigs/`       | `civ/rig-caps.js` (generated from `rigs/*.rig` by `tools/extract-rig-caps.py`) |
| `freedvProcessor` / `radeProcessor`   | `wasm/{rade,direwolf}.{mjs,wasm}` — committed in tree; rebuild only when WASM source changes via `tools/build-{rade,direwolf}-wasm.sh` (Emscripten) |
| `aprsProcessor` / `ax25LinkProcessor` | Browser-side AX.25 stack in `resources/web-shared/packet.js` driving the Direwolf WASM modem |
| `tools/virtualrig` (off-air loopback) | `resources/web-shared/airbus.js` + `transport/virtual-transport.js` (same-origin BroadcastChannel between two tabs at `/?virtual=1&id=N`) |
| FreeDV 700D/700E/1600                 | _Server-only_ (no codec2 WASM port) |
| PSK / FreeDV Reporter                 | _Server-only_ (disabled in Standalone UI) |

`.github/workflows/pages.yml` builds the Standalone bundle on every push and publishes it to wfweb.k1fm.us. `tools/fingerprint-static.py` rewrites every local asset URL with `?v=<sha>` so a redeploy actually busts the Pages cache.

### Audio Binary Protocol
| Direction | MsgType | Format |
|-----------|---------|--------|
| RX (rig->browser) | `0x02` | `[0x02][0x00][seq_u16LE][rateDiv_u16LE][PCM_Int16LE...]` |
| TX (browser->rig) | `0x03` | `[0x03][0x00][seq_u16LE][reserved_u16LE][PCM_Int16LE...]` |
| TX voice, Opus (browser->server) | `0x09` | `[0x09][0x00][seq_u16LE][reserved_u16LE][opus packet]` - QUALITY OPUS; the server decodes to 48 kHz PCM and handles it as `0x03` (`txOpusDec`) |

### After a dropped WebSocket
The page keeps its AudioContext (`stopAudio(true)`), so RX audio and the mic
come back by themselves on reconnect (`audioStartPending`, `micBackWanted`);
a latched PTT and a running digital over do not. `tests/test_ws_drop.py`.

### RX jitter buffer (`rx-jitter.js`)
RX frames go from `handleAudioData` into `WfJitterBuffer`
(`resources/web-shared/rx-jitter.js`), which runs inside the playback
AudioWorklet (its source is shipped there as text by `wfRxWorkletUrl()`, the
`recorder.js` pattern) or on the main thread for the ScriptProcessor fallback.
It sizes itself to the jitter it measures: an underrun fades out, re-buffers
and grows the target from the measured gap; every 2 s the stall budget the
period needed is recorded and the target shrinks back to the largest one seen
in the last `hold` periods (60 s, doubling on repeat underruns up to 10 min).
The depth is steered onto the target by resampling (+2 % / -0.4 %, which also
absorbs rig-vs-sound-card clock drift) and, above 250 ms excess, by a
crossfaded skip at a quiet moment; a backlog that large already present when
playback starts (frames queued before the AudioContext ran) is dropped at
once. It reports every 2 s (`onAudioJbEvent`): underruns and skips go to the
console as `[Audio] ...`, the AUDIO / TX overlay (FUNC > AUDIO, or the AUDIO
OFF warning) has a BUFFER tile (AUTO, or pinned to 50/100/200/400 ms,
`wfAudioBufLock`), and the learned size persists in `wfAudioBufMs`. `tests/rx_jitter_sim.mjs`
(via `tests/test_rx_jitter.py`) drives it under node through jitter, stalls,
drift and TX gaps — run it after any change to the class.
RX <-> TX switching (server page, punch list 26): `send()` calls
`rxGateStart()` on any `setPTT` true (and TUNE): flush, and RX frames are
not played — through the whole TX while the rig's MON is off (the Flex's
RX stream runs behind its interlock, so RX packets still arrive just after
it is on the air), until 250 ms after on-air with MON on (the Flex's
interlock, `flexCommander::onAirChanged` → `{type:'onAir'}`, or another
rig's TX status; 1.5 s if neither comes). Only a key-up flexCommander asked
for (`txRequested`) is timed into `keyDelayMs`. `setPTT` false / TUNE off / onAir false / the rig's own return to RX → `rxTxEnd()`: `flush(true)` restarts at
half the target. A flush opens a 3 s window in which an underrun re-buffers
without counting or growing the target. `txTailMs()` is how long PTT stays
keyed after the last TX audio (MOX release, digital TX end): the Flex's
`keyDelayMs` + 60, other rigs the old fixed 300 / 200 ms. flexCommander
releases at most the key-up time of held DAX audio (`txPending`). MIC over 75 % on a Flex (`modLevel` > 192) goes
through `txLimiter` in `webTxAudio` (it was cut flat; `test_loud_mic_is_not_cut_flat`);
at 75 % and under the audio, every modem's too, passes untouched. The page's FM clean
path (`modeCleanCheck`) puts PROC / NR back only after FM has been gone 2 s, and
YSF / P25 keep PROC off (`tests/p25_proc_page.cjs`). **Nothing may shape a data signal**: while a
data mode is on (FT8 / JS8 / SSTV / packet from the page's `remoteVoteHold`, FreeDV
and YSF / P25 on the server) `webServer::flexFlatCheck` keeps the Flex's TX / RX EQ,
DEXP, PROC and a narrow TX filter off (`kFlatKeys`; owed in `Owed/<model>/...` until
the radio reports them back) and `dataTx` takes MIC
out (`test_nothing_shapes_data`, `tests/data_flat_page.cjs`). On a Flex each data
signal has one level, set where it is made: -2 dBFS peak on SSB (`dataTxGain`,
`flexPacketLevel`), 3 kHz of deviation for FM packet, about -3 dBFS for FreeDV
(`flexFreedvLevel`), YSF / P25 their modem's; `tests/test_tx_levels.py -s` prints
what every mode sends. On receive `modeCleanTools` keeps the noise tools off while
the mode lasts, and a vote passes the kept receiver on raw (`remoteForData`). A new data mode, or a new
audio treatment, belongs in there.

### Port Conventions
- 8080: HTTPS/web browser (with audio/mic support)
- 8081: HTTP REST API (scripts/microcontrollers)
- 50001-50003: UDP rig server mode

---

## Critical API Patterns (cachingQueue)

These patterns have caused bugs before. Follow them exactly:

```cpp
// ALWAYS use addUnique() for set commands (not add())
// add() creates duplicates; addUnique() deduplicates by command type
queue->addUnique(queuePriority::priorityImmediate, funcType, payload);

// Gain values MUST be QVariant::fromValue<ushort>(), NOT <uchar>()
queue->addUnique(pri, funcSetAfGain, QVariant::fromValue<ushort>(level));

// modeInfo.data MUST be explicitly set to 0 (no data mode)
// The default 0xff is INVALID and causes mode selection failures
modeInfo.data = 0;

// modeInfo.filter should default to 1 (FIL1)
modeInfo.filter = 1;

// EXCEPTION: funcMemoryContents is addressed by channel, so two of them are
// never duplicates. Use add() — addUnique() compares command+receiver only
// and would evict a queued read/write for a *different* channel (#108).
queue->add(priorityImmediate, queueItem(funcMemoryContents, QVariant::fromValue<memoryType>(mem), false, 0));
```

PTT (`funcTransceiverStatus`) goes out ahead of everything queued, unkey first,
and a read never evicts a queued set of the same command (`addUnique`);
`tests/cachingqueue_test.cpp`.

`cachingQueue::rigCaps` is read under the queue mutex (`getRigCaps`,
`checkCommandAvailable`, `getVfoCommand`) and swapped under it by
`setRigCaps`, which emits `rigCapsUpdated` unlocked (wfview 65dd18e0): never
call these with the queue mutex held (inside `receiveCache` echoes from `add()`).


---

## Key Files

| File | Purpose |
|------|---------|
| `wfweb.pro` | Qt project file |
| `src/main.cpp` | Process entry / CLI parser |
| `src/servermain.cpp` | Main app, web server + rigctld init |
| `include/servermain.h` | Main app header (contains `preferences` struct) |
| `src/webserver.cpp` | Web server backend |
| `include/webserver.h` | Web server header |
| `src/rigctld.cpp` | Hamlib rigctld TCP emulation (server build) |
| `include/rigctld.h` | rigctld header (signals: `pttRequested`) |
| `src/consolestatus.cpp` | Terminal status page: ANSI rendering, raw-mode keys, log ring buffer |
| `resources/web/index.html` | Server-build SPA (WebSocket transport only) |
| `resources/web-standalone/index.html` | Standalone-build SPA (Web Serial only) |
| `resources/web-standalone/civ/icom.js` | In-browser Icom CI-V codec (Standalone) |
| `resources/web-standalone/civ/rig-caps.js` | Generated per-rig caps for Standalone |
| `resources/web-standalone/transport/serial-transport.js` | Web Serial transport + dedup FIFO (Standalone). A framing / parity / overrun / break error only restarts the reader; a real one closes the port, opens it again every 3 s (`_reopenLater`: known baud, no power-on frame) and unkeys first. `close()` unkeys, then puts the modulation inputs back. No radio audio output found = no TX audio, never the default output. `tests/serial_transport_sim.mjs` |
| `resources/web-standalone/transport/virtual-transport.js` | Browser virtual-rig transport (Standalone) |
| `resources/web-standalone/wasm/` | Committed RADE + Direwolf + JS8 WASM modems (used by both builds; standalone owns the dir, server aliases `wasm/js8.*` via web.qrc) |
| `resources/web-shared/transport/rig-transport.js` | Transport base class (both builds) |
| `resources/web-shared/airbus.js` | Browser-side BroadcastChannel "air" for Standalone virtual rigs |
| `resources/web-shared/packet.js` | Browser-side AX.25 / APRS / YAPP stack (both builds) |
| `resources/web-shared/recorder.js` | Audio (MP3) / video recorder behind the top-bar REC button (both builds); an error part-way saves what was captured (`abort`, `tests/recorder_error_page.cjs`) |
| `resources/web-shared/needle-meter.js` | IC-7610-style needle meter face + needle ballistics; alternative to the tile-bar meter in `index.html` (both builds) |
| `resources/web-shared/rx-jitter.js` | Adaptive RX jitter buffer (worklet + ScriptProcessor fallback, both builds); simulated by `tests/rx_jitter_sim.mjs` |
| `resources/web-shared/cw-keyer.js` | CW keyer model: timing, pacing of the text to the rig's keyer, browser sidetone (both builds); `tests/cw_keyer_sim.mjs` under node, `tests/cw_bench.mjs` on the two-rig bench, both via `tests/test_cw_keyer.py` |
| `resources/web-shared/js8-panel.mjs` | JS8 messenger panel — markup + state machine, QSO tabs, RX/TX, CMD palette (both builds) |
| `resources/web-shared/sstv.mjs` | SSTV encoder / decoder (Robot, Martin, Scottie, PD); one line layout per mode drives both; VIS by tone energy, sync-fit slant; `tests/sstv_sim.mjs` via `tests/test_sstv.py` |
| `resources/web-shared/sstv-panel.mjs` | SSTV panel (both builds): RX via `window._sstvProcessAudioChunk`, gallery in IndexedDB, TX through `streamDigiAudio`; `body.sstv-open` = clean receive path profile 'sstv' (sideband by band, or an entry's own via `window.sstvSidebandFor`). Band list + picture templates: server `[SSTV] Frequencies / Templates` (JSON arrays, `setSstvSettings`, rigInfo `sstvFreqs` / `sstvTemplates`, `window.sstvServerSettings`), localStorage on Standalone. FSK ID (MMSSTV / PySSTV format) encoded and decoded in `sstv.mjs` |
| `resources/web-shared/js8.mjs` | JS8 WASM codec bridge — 8-FSK synth + encode/decode wrapper (both builds) |
| `resources/web-shared/` | Files shared by both builds (CW decoder, ggmorse, sprites, models) |
| `resources/web.qrc` | Qt resource file for the server build |
| `tools/build-static.sh` | Builds the Standalone static bundle into `dist/` |
| `tools/serve-static.py` | Local HTTP server for `dist/` with `Cache-Control: no-store` |
| `tools/fingerprint-static.py` | Cache-busts local asset URLs with `?v=<sha>` |
| `tools/extract-rig-caps.py` | Generates `civ/rig-caps.js` from `rigs/*.rig` |
| `launcher/launcher.pro` | Windows GUI launcher (Qt Widgets), separate exe next to `wfweb.exe`; see "Windows launcher" below |
| `launcher/src/launchconfig.cpp` | Form fields → wfweb command line (pure Qt5Core, unit-tested) |
| `launcher/src/logparser.cpp` | Parses the server's `-l` log lines and classifies the ones the launcher reacts to (pure Qt5Core, unit-tested) |
| `launcher/src/serverprocess.cpp` | QProcess wrapper: `q` on stdin to stop, Windows Job Object, no console window |
| `tests/launcher_test.cpp` | Unit test for the two pure launcher helpers (`tests/test_cpp_units.py`, Linux CI) |
| `tools/make-launcher-icon.py` | Regenerates `launcher/res/wfweb.{png,ico}` from `resources/web-standalone/favicon.svg` (resvg-py + Pillow; outputs are committed) |
| `tools/build-rade-wasm.sh` / `tools/build-direwolf-wasm.sh` / `tools/build-js8-wasm.sh` | Emscripten rebuilds of the browser modems (only when their C/C++ source changes) |
| `.github/workflows/pages.yml` | Publishes Standalone to wfweb.k1fm.us |
| `resources/ft8ts/dist/ft8ts.mjs` | FT8/FT4 decoder module |
| `resources/js8-src/` | Vendored JS8Call-improved subset — JS8 mode codec only, compiled to WASM (see `README-vendoring.md`) |
| `src/radio/flexcommander.cpp` | FlexRadio rigCommander: SmartSDR TCP API (4992), VITA-49 UDP (FFT, meters, remote_audio_rx in, DAX TX out); slice = VFO A, GETs answered from pushed status. Its thread is the radio's command link: nothing heavy may run on it (punch list 51-55) - NNR and the RX audio conversion are on `flexRxDsp` (`src/radio/flexrxdsp.cpp`, own thread, high priority; overload ladder: Premium steps down to Standard on measured load, Standard that still cannot keep up hands over to NR2 (`nr2Fallback`, page `nnrOnNr2`, NNR retried after the same doubling wait), pass-through only past 600 ms behind, latency-aligned and crossfaded), `udpReadyRead` handles 64 packets per turn, `checkStall` logs a thread stall. PTT / TUNE: `webServer::flexTx` -> `txRequest` (one lane each, latest wins, one in flight, key-up older than 300 ms dropped, unkey sent at once without waiting); page side: transmit controls bind through `txPressBind` (mouse on press, touch on lift), amp readings update in place via `ampLiveUpdate` / `ampStructSig` so panels are not rebuilt during TX; the cachingQueue drains immediate items at once for the Flex (`setDrainImmediate`). Link loss: 8 s without a byte from the radio (`kSilentTicks`) closes it and reconnects ("auto" searches again, same serial only); `linkTxOff` ends the TX state and `unkeyOnLink` sends xmit 0 / tune 0 first on the next session. Another station keyed on a MultiFlex radio (`tx_client_handle`) is `otherTxChanged`, never our TX. Lost RX packets are counted in the 10 s log and short gaps filled (`concealRxAudio`). `setPanBandwidth` keeps the scope axis at what the radio accepted. `tests/test_flex_link.py` |
| `src/radio/flexprotocol.cpp` | Pure Qt5Core Flex wire helpers (line parser, VITA-49 decode, DAX TX packets, filter edges), ported from AetherSDR; `tests/flexprotocol_test.cpp` |
| `rigs/FLEX-6000.rig` | The one Flex rig file (Manufacturer=3, CIVAddress=1); generated by `tools/make-flex-rig.py`, mode registers must match `kModes` in flexcommander.cpp |
| `src/mfj998connection.cpp` / `src/mfj998protocol.cpp` | Two links: a serial port, or `--mfj998 radio` = a USB-serial cable in the Flex's rear USB port (`radioLink_`; every byte goes through `tx()` / `feed()`). Radio side: flexCommander `sub usb_cable all`, `usbCable` / `usbCableData` signals (status `usb_cable <serial> data:base64=`, split on the first '='), slots `usbCableWrite` (`usb_cable write <serial> base64`), `usbCableSet` (only type=passthrough, speed=4800, 8, 1, none, none), `usbCableRefresh`; the bytes go tuner thread <-> rig thread directly (`webServer::wireTunerToRadio`), not through the web thread. `webServer::tunerCableStep`: the cable is set up only after the operator's `tunerCable {serial}` (page `tunerCableBox`, CAT cables ask first - the amplifier's band cable is a CAT cable), type first, one setting at a time, each confirmed by the radio's status (asked again with `sub usb_cable all`, 5 s), never repeated; a saved cable (`[Tuner] RadioCable`) is used at start only if it already reads passthrough 4800 8N1. Timing through the radio (its FA comes back 42-233 ms late): a read is ONE write of 21 zero bytes + the frame (44 ms on the wire at 4800); a command is 00, the FA, the FB, then 00 and the frame 55 ms later (`radioCommandWake`; no FA = not sent, never resent); on the air (L / C step, STORE, their read-backs, TUNE) 00 and the frame 55 ms later, not placed between the tuner's reports; a second copy of a reply and an FB under 100 ms after a frame are ignored; reply timeouts +300 ms. On-demand release waits for the leave-bypass (`onDemandTunerWaits_`); a report cut between two of the radio's status messages (~50 ms apart) is waited for `kRadioPartMs` (150; 30 on a COM port) before a read starts; the page's DISCONNECT (`leaveSession`) with the tuner via the radio sends that bypass at once and releases the radio when it is read back (`releaseRigAfterTuner`, 15 s at most). Every client on the radio gets the tuner's bytes: FlexWeb or AetherSDR on it, not both. `tests/test_tuner_radio_usb.py` (mock_flex_radio `add_usb_cable` bridged to the tuner simulator's pty). RESTORE is the tuner's own toggle and is offered whenever it reads bypass (the tuner keeps its last setting); what was read before the bypass (`bypassRef_`, on disk as `BypassRef*`) only checks the result: `noteRestored` -> status `restoreDiffers`, said on the page until the next tune. BYPASS WHEN I DISCONNECT has its counterpart: `webServer::tunerReturnRestore` sends RESTORE once when an operator is back (an operator = one on the radio the tuner is wired to: `operatorOnRadio` is false while another radio is selected, `setTunerOwnedByRig` runs `updateTunerLeave`, so selecting another radio is leaving and selecting the tuner's again is the return) (`tunerLeftSet` keeps `LeftBypassed` on disk across a restart; nothing sent = looked at again every 3 s, a toggle sent is never repeated); `tests/test_tuner_leave.py`. With several radios it belongs to the profiles with `tuner=1` (launcher "Belongs to", `LaunchConfig::tunerRadio` / `ampRadio`), else to the Flex (`servermain::tunerOwned` -> `setTunerOwnedByRig`): on another radio the radio page gets `tunerConfigured` false, no tuner messages, and its tuner commands are dropped; `/tuner` is unchanged. MFJ-998 tuner on a serial port (`--mfj998 COM12`), standalone: it acts only on the tuner's own measurements (RF, power, SWR, frequency, amp-enable flags) and the MFJ-998 manual's limits - nothing from the radio or the amplifier is fed in (`webServer` only passes the page's commands); serial at 4800 baud (on the bench tuner the other rates corrupted bytes or dropped, 2026-12-20; `COM12@<rate>` overrides; the tuner's own rate is never written). Runs on its own `Mfj998` thread (`webServer::configureMfj998` / `stopMfj`; `mfjCall` blocking for calls that return a result, `mfjPost` for the rest). Wire rules from the v0.7 handoff: frame 30 ms after the 00 and 5 ms after FA, 20 ms guard after FB (250 ms without one); on the air a read waits for the next FF report and goes 30 ms after its 00, a write 18 ms after its 00 with RF and the 20 W limit checked again; reply timeout 850 ms, a missed read read again twice, an FB before the frame abandons that wake; no write, step, toggle, tune or recall is ever resent (a lost one reads "not known whether it was done"); a 05 01 toggle needs a zero-power report under 1.5 s old and no RF for 1.2 s (a report older than 0.9 s: 10 43 read again, at most twice); a power report with a bad BCD digit is power unknown, never 0 W - every control waits 2 s; RESTORE survives a carrier and is cleared by a tune, a settings write, an antenna change, RF on another band (the tuner's own 11 80 reading, `noteTunerFrequency`), the network engaging by itself or a lost session; on a carrier L/C steps and STORE need 5 to under 20 W and no 20 W peak in 1.2 s (manual tuning under 20 W), TUNE 5 to 100 W (manual: 100 W while tuning with foldback; over 75 W only with SWR 3.0 or less), shown lit on the page while available (`tuneRefusal`, snapshot `tuneReady` / `tuneWhy`); while the tuner tunes the status pill and the panel's TUNE key flash amber for every viewer (`mfjFlashSync`), the pill naming who started it from the start message 06 01 xx: 01 AUTO TUNING, 02 STICKY TUNING, 00 TUNING (command / front panel); 06 01 01 00 is also our own TUNE, so a start within 3 s of one sent from here is `tuneBy` flexweb; 06 01 80+ yy is a refusal; STORE's echo is only an acknowledgement ("acknowledged by the tuner", memory cannot be read back), shown on the key for 3 s as green ACK'D, red NO REPLY or REFUSED (`mfjStoreAnswer`); BYPASS WHEN I DISCONNECT (`tunerBypassOnLeave {on}`, `QSettings("wfweb","tuner")` BypassOnLeave / BypassLeaveSecs 30): `webServer::updateTunerLeave` / `tunerLeaveBypass` send one BYPASS after the last operator's radio page has gone (or its DISCONNECT released the radio), never with RF since, a transmission or the APRS beacon on; nothing is put back by itself, the page says so (`leftBypassed`); the tuner panel has no hover text (the tuner's own power reports); STORE needs a carrier, the network in and SWR 3.0 or less; a write that got no or an unexpected reply locks the controls until the next read (`lockControls`, snapshot `locked`); the frame after FA waits for a 4 ms quiet line, up to 80 ms, else the tuner is woken again; the report rate (11 16) is the front panel's, never written; amplifier rules from the manual (Amplifier Protection) are about the tuner's AMP ENABLE OUT relay, which the tuner opens during a tune and above its amp bypass SWR: the page's AMP BYP ON / OFF key is Amplifier Bypass Control (the manual's "Amp Relay Enable", 11 06 / 21 06), locked against AUTO both ways (no OFF in AUTO, `relayauto`; no AUTO while OFF, `autorelay`; manual: AUTO MUST use it) and followed by a read of StickyTune (11 05), which the tuner turns off when it changes; OFF asks for confirmation and shows an amber warning, as the manual does ("not recommended", tuner and amplifier can be damaged; ON again at the tuner's power-up), AMP KEY tile BYP OFF; else the AMP KEY tile is ENABLED / BLOCKED from bit 0x04 of the newest report or 10 44; power from 1000 W comes as an A digit, whole watts over 1000 (A6 00 = 1600 W, top of scale, `watts()`), never bad data; over 1500 W is logged and shown (`overRated`), and the network bit dropping within 3 s of 1500 W or more is the tuner's overpower bypass (`overpowerBypassW`, logged; no status bit says so): the next key-up sees a high SWR and AUTO retunes at exciter power; the tuner's power is never scaled to the amp meter; the FF flags are taken from every report, also during our own reads (a stale network bit blocked RESTORE, 2026-12-20); a reply must match the request (a late one answers nothing); TUNE during background reads drops them and goes when the line is free; telemetry (21 16) only on the operator's request. Reads 11 80 (last RF, page LAST RF tile) and 11 15 (rate). Review of 2026-12-22 (logs, handoffs, manual): `rfRecent()` refuses every relay write, BYPASS and RESTORE in a pause of an over and for 1.5 s after the last power (the tuner sleeps in every SSB pause); an on-air L / C step, STORE and TUNE need `steadyCarrier()` (half a second of readings within 20 %, the key-down record left out - it repeats the last over), checked again just before the frame; the AUTO / AMP BYP lock needs the last read and the live flags to agree (0x08 clears with 11 06 off); FA is waited for 350 ms; an awake tuner silent for 2 s has lost its FB (`expireAwake`); a half-received report is never flushed. On a Flex the page's tuner TUNE key follows the radio's TUNE (`radioTuneOn()`), never MOX - page only, the connection still knows nothing of the radio. The tuner has no "failed" message for a search without a match: `06 00 00 ss` ends every tune with its SWR x10 (`lastTuneSwr`), and the page shows it on the TUNE tile, amber with NO MATCH above the target (`11 08`, else 1.5), until L or C reads differently (`lastTuneOld`: a memory recall sends no tune frame). A bad match kept across a band change can leave the tuner asleep under RF, sending nothing (radio SWR 37, 2026-12-22 13:20; manual step 10: bypass, then tune): after 1.5 s of the radio's TUNE on the air with a silent tuner the page says so (`mfjNoRfCheck`), nothing is pressed. Keyed and no power report = probably tuning (its start frame can be missed): an on-air read goes only right after a report, never blind, and `expireAwake` then waits 90 s; a tune start heard during a read ends the reads and is logged. Background reads are event-driven (refresh handoff 2026-12-22, `invalidate` / `armPump` / `startPoll`): each event marks the fields it may have changed pending with a generation per field (`pendingFields_`, `fieldGen_`); a busy line delays them, never drops them; a read clears its field only if no event marked it after the frame went (an older reply never clears newer work); a control's read-back counts. Causes: the tuner's own FA ... FB with no RF = a front-panel key (C, L, side, StickyTune; which key is never known; an FA between our reads too), key-down (C, L, side, 11 80, read after unkey), tune frames (the same + StickyTune, also with no RF), FF flag changes (antenna / network -> C, L, side; 0x08 -> 11 06), connect / reads on / a lock confirmation (everything; only a full round unlocks), the 60 s check (`kRoutineFields`: not what every report says - network, antenna, mode, amp enable are set from the flags in the tracker). **Nothing is asked on the air** (2026-12-30: ~8000 on-air requests told ~30 things the tuner had not, and the Flex's whole output stopped 1.3 - 2 s five times just after a usb_cable write): `airWaitMs()` holds every background read while `setRadioKeyed(true)` (`webServer::updateTunerTx`: any holder, TX status, interlock, another station - it says only when to be quiet, no reading or limit goes by the radio), and for 2 s after power with the radio not known to be keyed; on the air go only the operator's commands with their read-backs and, after their own TUNE, one C / L / side read. The page's tick box "No tuner reads while transmitting" (`tunerQuietOnAir`, `[Tuner] QuietOnAir`, `setQuietOnAir`) off = the old reads, for comparison. A press on the air sends nothing (72 s carrier), a memory recall neither. `flexCommander::noteUdpArrival` logs each silence of 0.8 s or more. A round goes 400 ms after the last byte with RF or a reply, the tuner asleep and not tuning; panel bursts within 500 ms merge (trailing deadline). A failed round: one retry after 2 s, then only the next event or the 60 s check; the field is `stale` (page: L / C dimmed). Snapshot `pending`, `stale`, `refresh` (counts; left out of the page's rebuild signature). `silentRounds_`: once the tuner has answered, NO ANSWER takes two failed rounds in a row. A BYPASS asked while a RESTORE is still queued goes behind it (`requestNativeBypass`). Our own wakes never start a refresh (the tracker leaves them out). `tests/test_mfj998.py -k refresh` replays the handoff's byte scenarios. `tests/mfj998protocol_test.cpp` (test_cpp_units); `tests/test_mfj998.py` drives the connection (`tests/mfj998conn_harness.cpp`, built with moc) against `tests/mfj998_sim.py`, a timed tuner on a pty; `python3 tests/test_mfj998.py --compare <rev>` prints an older revision's numbers beside the tree's |
| `src/rfkitconnection.cpp` / `src/rfkitprotocol.cpp` | RF-KIT (RF2K-S) amplifier over REST, ported from AetherSDR; owned by `webServer::configureRfkit` (`--rfkit`), pushed to the page as `{type:'amp'}`, FUNC > AMP; `tests/rfkitprotocol_test.cpp`, `tests/test_rfkit.py`. FlexWeb changes vs rfkit-tune-pr: one GET at a time on an RX / TX schedule (`setTransmitting` from the rig's TX status and the Flex interlock, `kickFast` on PTT / TUNE), and no tune probe on connect - `wake()` (empty PUT /tuner, wakes the amp; ready ~5 s later, when it is answered; RF does not wake it, so PTT / TUNE / packet TX are refused while `ampWaking_`, `ampWakeRefuses`, `{type:'ampRefused', reason:'waking'}`) is sent by `webServer::updateAmpAwake` while a non-guest browser is on, every `[Amplifier] KeepAwakeSecs`; poll intervals `[Amplifier] RxPollMs` / `TxPollMs` (250 / 25), a per-over rate log line at unkey. Amp messages carry `keyed` (rig TX status or Flex interlock): the page's "pk" is the over's maximum, kept after unkey (`ampPeakFeed`). Punch list 48-50: the amp is contacted only while a browser is connected (`webServer::updateAmpPolling`, `[Amplifier] IdleGraceSecs`); `offlineReason` (refused / noanswer / noroute / notrfkit) from `RfkitConnection::lastFailure`; punch list 61: 2 s without a byte on the request in flight -> `RfkitConnection::answering(false)` -> `noAnswerMs` in the amp message (page: amber "NO ANSWER N s", last readings greyed via `body.amp-noanswer`), the request still runs to the 15 s timeout, which then takes the link OFFLINE (noanswer) at once instead of after three failures; only new bytes end a silence (an abort reports zero-byte progress). Punch list 66b: /data (the fault text) every 0.75 s in RX, once in five TX polls, and next after an unasked OPERATE -> STANDBY or FWD collapsing while keyed (`m_dataNext`); `commandRefused` -> `{type:'ampRefused', reason:'amp', what, text}` to the sender. The RF2K-S's REST server takes one connection at a time with no idle timeout: never abandon a request early, never poll it from two programs |
| `resources/web/amp.html` | Punch list 89: the RF-KIT amp on a page of its own at `/amp` (AMP panel > AMP PAGE). WebSocket `?amp=1` = `webServer::ampOnly_`: amp messages only (`sendJsonToAll` filter, no `sendBinaryToAll`), amp controls with the radio page's rights, never a radio user (no on-demand connect / hold, not counted by `leaveSession` or `operatorPresent`). Sign-in from `/amp` returns via `/login?next=amp`. The amp is the station's: with profiles, `servermain::stationAmp` (the profile's own, else the one another names) keeps it configured whatever radio is selected, and `setAmpOwnedByRig` lets only the radio that owns it key it and show it on the radio page (punch list 93: on another radio the radio page gets `ampConfigured` false, no amp messages, and its amp commands are dropped; `/amp` is unchanged). AMP button in the `.radio-choices` row. The same file is the MFJ-998 tuner's page (`/tuner`) and the amp + tuner page (`/station`): the address picks the tab (`webServer::stationPage`), the tuner card follows the rules of `renderTunerApplet`, refusal texts are shared (`mfj-text.js`), `{type:'radioTune'}` carries the Flex's TUNE / on-air state, and the page of the user who holds TX keeps its controls (`holdsTx`). `tests/test_rfkit.py` |
| `src/radio/smartlinkclient.cpp` | SmartLink (Flex WAN): Auth0 sign-in, broker TLS session, radio list; refresh token + radio cert pins in `QSettings("wfweb","smartlink")`. `--smartlink-login` / `--smartlink <radio>` (prefs.ipAddress `smartlink:<radio>`); flexCommander's WAN path (`startWan`) does TLS to the radio, `wan validate`, `client udp_register` |
| `resources/web/wizard.css` / `resources/web/wizard-meter.js` | Wizard look (wizard-look branch, FUNC > LOOK: WIZARD, the default there): `wizard.css` restyles the AetherSDR layout under `body.wz` (`wzApplyLook`), `wizard-meter.js` is the analog S-meter face with the wizard (`wizard.jpg`, `wizard-bolts.jpg`) who fades in above S9 and grows with the signal (on TX with Po). METER: AUTO picks it in this look. VFO panel controls (`wzVfoControls`: STEP, RIT / XIT via flexDsp `ritOn`/`ritFreq`/`xitOn`/`xitFreq`, A / B / SPLIT / A>B / B>A), AUDIO chip, scope chips, `#applets` MOX delegated like the bottom bar's. Fit by width, never by ellipsis (punch list 62 / 65): top-bar items do not shrink, `wzFitTopBar` adds `wz-f1`..`wz-f12` to `#topBar` (order in wizard.css) until it fits, re-run by a MutationObserver on the bar (a reading's text changing may only shed more - `wzFitTopBar(true)` - so labels do not pop in and out on the air; resize, a key shown / hidden, or a second without new readings refits fully); a side-column key or name with `data-fit` (JSON list, longest first) gets the first variant that fits, then a smaller font (`wzFitSide`). TUNE sits left of MOX / PTT (`aeTuneKey`); on a phone the menu key opens FUNC |
| `resources/web/sync-estimator.js` | SYNC TRIM AUTO (server page): `WfSync.estimateLag` cross-correlates the audio loudness (per chunk, at arrival) with the scope's passband level and with the S meter; `scopeTrimMs()` / `meterTrimMs()` in index.html apply `-lag`, the meter through its own queue (`meterSyncDefer`); `tests/sync_estimator_sim.mjs` via `tests/test_sync_estimator.py` |
| `src/serverload.cpp` | Server CPU / memory sampler (pure Qt5Core; Linux /proc, macOS mach, Windows GetProcessTimes / GetSystemTimes / psapi) sent as `{type:'serverLoad'}` every 2 s for the page's CPU chip |
| Transmit guard (`webServer::unkeyNow` / `setTxHolder` / `txGuardTick`) | Punch list 104: everything that keys the radio has a holder - a browser (`pttClient`) or a program (`extTx_`: rigctld, REST through `externalPtt`). `unkeyNow` is the one way to end a transmission that is not the operator letting go (PTT + TUNE, YSF / RADE cleaned up): holder's browser gone or silent 5 s (`hb` every second, its audio counts), time limit (`[transmit] LimitSecs` in `QSettings("wfweb","transmit")`, 600 s, `setTxLimit`, FUNC > TX LIMIT, `WFWEB_TX_LIMIT_SECS` in tests), DISCONNECT, YSF / FreeDV off or mode change while keyed, holder made a listener; the page gets `{type:'txCut'}`. `txLockRefuses` is the one-operator lock for any command that transmits or disturbs a transmission. rigctld unkeys for a client that keyed and left after more than 3 s connected (a one-shot `rigctl T 1` stays keyed, under the limit). Amp antenna / OPERATE / RESET: `ampKeyedRefuses`, and `Request::relay` drops one still queued when the over starts. Never call `unkeyNow` inside `receiveCache` (queue mutex): post it. `tests/test_tx_guard.py`, `tests/test_ptt_keys.py` |
| `packaging/upgrade/` + `src/serverupgrade.cpp` | FUNC > SERVER (admins; `POST /api/server {action: log / upgrade / back, password}`, the password checked every time off the web thread, with the login's lockout). `flexweb-upgrade` is the root helper: started by `flexweb-upgrade.path` when FlexWeb leaves one word in `/var/lib/flexweb/request/go`; it takes nothing else from FlexWeb (that directory is not root's: files are read without following links), downloads from the release named in the root-owned `/usr/share/flexweb/build.json`, checks size and SHA-256 against `flexweb-latest-<distro>_<arch>.json` (`manifest.sh`, published by CI next to the package), packs the installed version as `old.deb`, installs, waits for `request/idle` (ServerUpgrade writes it while `remoteTxNow()` is false), restarts and waits for `request/ready` with the build number; otherwise puts `old.deb` back. `status.json` is what the page shows. `--setup` (postinst) gives the `User=` of flexweb.service the request directory. Only the Ubuntu 24.04 package has it (`add-to-deb.sh`). `ZipWriter` (`include/zipwriter.h`) makes the log ZIP. The page reloads when rigInfo's `version` changes. `keepOldLogs` (main.cpp) rotates `<log>.1`..`.5` at start and at 100 MB, not on Windows. `tests/test_server_upgrade.py` |
| `src/webauth.cpp` | Web login: users (PBKDF2 in `QSettings("wfweb","webusers")`), sessions by SHA-256 of the cookie token, lockout; pure Qt Core+Network, also linked by the launcher (Web users tab); `tests/webauth_test.cpp`, `tests/test_web_login.py`. `WFWEB_CONFIG_DIR` puts it (and SmartLink's store) in ini files for tests. Guest view-only (`--guest-view` / `[Web] GuestView`): the login page's "View only" button makes a session for `webAuth::kGuest` (`*guest`, never a valid user name); `webServer::guestAllowed` is the allow-list of commands a guest may send, binary frames from a guest are dropped, and a guest's non-GET `/api/` request is 403. A new command that only reads belongs in that list (and `GUEST_CMDS` in index.html). The REST header debug line (`webServer` "REST headers:") writes `Cookie` / `Authorization` as `<removed>` and skips the launcher's `GET /api/v1/radio/info` poll: never log a credential. Only this server's own page may use `/api/`, the forms and the WebSocket (`originAllowed`: Origin / Sec-Fetch-Site against Host / X-Forwarded-Host, `[Web] AllowedOrigins`; no Origin = a script, let through). REST keeps the page's roles (`mayOperate`). `checkClients` (1 s) follows role and password changes made by any program: the page is closed or demoted and `releaseTx` unkeys it. Limits: `kHttp*` in webserver.cpp; `wsBacklog` skips scope / audio for a browser that does not read, never messages. A damaged certificate / key pair is made again (`sslPairFault`, old files kept as .bad) |
| `webServer::nnrRx` | Receive NR for every radio other than the Flex, and on a Flex after the vote / a remote receiver: a `flexRxDsp` of webServer's own (log tag "Receive NR") on its own high-priority thread, the Flex's worker with its overload ladder (Premium -> Standard -> NR2, pass-through past 600 ms behind, step back up), fed by posted calls in order (`nnrInFlight_`) and sent by `onNnrAudio`, so the web thread never waits on it (on the web thread NNR Premium made the page unresponsive, 1.0.236). Voice modes (`nnrModeKind_`) and not transmitting (`nnrTx_`); settings `nnrCfg_` (`setNnr`, saved) or on a Flex the radio's flexDsp keys (`nnrAdoptFlex`, not saved); state from the worker's `nnrState` as `{type:'nnrState'}` or in the Flex's flexDsp (`flexNnrShown`); the page's `nnrObj()` / `nnrSend()` pick Flex or generic |
| `rigs/FT-991A.rig` | Generated by `tools/make-ft991a-rig.py` from `rigs/FT-710.rig` (ID 670, no scope, RT for RIT, SH0 + 2 digits, RMn + 3 digits, FT-991A widths, 2 m / 70 cm, no EX menus, split = FT: read 0/1, set 2/3 - the set is mapped in yaesuCommander for `funcSplitStatus` with String FT); edit the generator, not the file. `tests/test_ft991a.py` drives it against `tests/mock_yaesu_rig.py` on a pty. yaesuCommander (FT-710 / FT-991A): CW pitch is in Hz everywhere but on the wire (KP = 10 Hz steps from 300), TONE sends CT02 (CT01 is tone squelch), and each reply is matched on its own (an unknown one was decoded as the command before it) - wfview 2333669d / ffb6f888 / 76781750. Yaesu and Kenwood: a serial port that goes away ends the TX state and is opened again every 2 s, unkey first (`serialPortError`, `reopenPort`); `tests/test_serial_cat.py` |
| `include/rxnr.h` / `src/rxnr.cpp` | Receive noise reduction shared by the Flex (`flexRxDsp`) and the other rigs (webServer's own `flexRxDsp`, `nnrRx`): `rxDenoiser` (one interface for NNR / NR2), `rxNrConfig` (every `nnr*` / `nrKind` / `nr2*` key, clamped, `QSettings("wfweb","nnr")`), `rxNrChain` (switch gap-free: the new reducer warms up unheard then one block crossfades; off fades to the plain audio; a reducer switched off for TX / CW is parked and reused, keeping NR2's noise estimate). New keys go in `rxNrConfig::set` / `toJson` and the guest lists in webserver.cpp. RN2 (RNNoise) code is behind `WFWEB_RN2` (undefined; work on `nr2-rn2-wip`). The load the ladder in `flexRxDsp` goes by is `rxLoad` (`include/rxload.h`): unknown for the first 2 s of audio after a start, an over or a settings change. `tests/rxnr_test.cpp` via `tests/test_rxnr.py` |
| `include/radioprofile.h` | One server, several radios, one at a time (punch list 73): `--radio "name=..;type=flex/smartlink/icomlan;host=..;user=..;pass=..;radio=..;amp=..;buffer=..;port=..;audioport=.."` (repeatable; `\;` `\\` escapes; `tests/radioprofile_test.cpp`). `servermain::loadProfiles` (last used `[Radios] Last`, forces --on-demand, 30 s if unset; the page's start screen connects with `?standby=1` = `webServer::standby_`, not a radio user until CLICK TO START sends `wantRadio`, so landing never opens the radio) / `applyProfile` / `switchRadio` (`closeCurrentRig`: closeComm, `setRigCaps(nullptr)` through the web thread, then the rig thread stopped - the commander is rebuilt, so Flex <-> Icom works; the amp is the station's: the profile's own, else the one another profile names, `stationAmp` + `configureRfkit`, punch list 89b). Punch list 95: `RadioReach` (`src/radioreach.cpp`, owned by webServer) checks every profile every 30 s while a radio page is open - Icom "Are you there" on the control port, Flex TCP connect to 4992, a miss retried after 1 s before "not answering" (a VPN path dropped one probe in three), each Icom radio probed from one UDP socket for as long as the checks run and 60 s after the last page left (a new source port every 30 s was dropped in 5 s bursts by the VPN while ICMP lost nothing, punch list 95c); a failed radio is asked again after 5 s, 10 s, then every 30 s; a Flex on "auto" is up while a discovery broadcast (UDP 4992, port shared with flexCommander) was heard in the last 10 s, SmartLink by the radio list the commander holds (`smartLinkRadios`), else `none`, a SmartLink radio from the account's radio list - the link's own while it holds a session, else one the check asks for itself with the stored sign-in (`ownListUpdate`, one broker session while a page is open; `smartLinkClient` lets one token refresh run at a time in the process, `s_tokenBusy`), matched as the link will (`findRadio`) - never the amp, not the radio in use while its link is up - as rigInfo `radios[].reach` (up / down / checking / none; in words and colour on the buttons, `radioStateWord`) / `reachWhy` and `{type:'radioReach'}`; `radios[].power` (`on` / `off`) + `powerAt` is the rig's own power state as last seen on its link (`webServer::noteRadioPower` from `funcPowerControl`, kept per radio in memory, broadcast as `radioReach` when it changes; an Icom switched off still answers the reach probe), shown as OFF on the start page and in FUNC > RADIO; `tests/test_radio_reach.py`. Web: `selectRadio {index}` (guests no, refused while keyed: `radioRefused`; refused while another signed-in user is on a radio page - `radioHeldBy`, reason `inuse`, the same user on another device may, an admin may with `force` after a confirm; the 'clients' list carries `standby` so the start page shows "in use by X" and greys the other radios), `radioSwitching` / `radioSwitched` broadcast, rigInfo `radios` + `radioIndex`; the page (FUNC > RADIO, tap the rig tag) reloads on `radioSwitched`. Radio access: `;users=ann,bob` (lower case, `*guest`, `*admins` = admins only; empty = everyone, admins always) -> `webServer::setRadioAccess` / `userMayUseRadio`; a radio that is not the user's is `{hidden:true}` at its place in `radios` (indices stay the server's; the page's `radioCount()` skips them); a browser whose user may not use the radio in use is **barred** (`barred_`: never in `wsClients`, so no broadcast, audio or scope reaches it and it is no radio user; it gets `{type:'radioBarred'}` with its own list and only `selectRadio` is accepted), `onRadioSwitched` sends such browsers `radiosChanged` and closes them, REST `/api/` answers 403; `tests/test_radio_access.py`. `--radio-list stacked` = rigInfo `radioListStyle`: the start screen's radios one per line under FLEX / ICOM headings. Launcher: `LaunchConfig::radios` (the Radios tab's list; `usableOrder` / `usableRadios` = page order Flex then Icom, why one is left out; one radio = the plain single-radio flags, several or one with `users` = `--radio` profiles; a USB radio only on its own; `legacyRadios` turns settings from before the list - transport, `multiRadio`, `extraRadios`, `ampRadio` / `tunerRadio` - into it, and `tests/launcher_test.cpp` holds that the command line is unchanged). "More radios…" (`LaunchConfig::extraRadios`, `usableExtraRadios`, `MainWindow::editExtraRadios`): further flex / smartlink / icomlan profiles with names of their own (a taken or empty name is left out; SmartLink ones are radios of the one signed-in account), saved as `extraRadios/N/*`, offered in "Belongs to" (`radioMenuNames`); adding one ticks the RADIO menu. `tests/test_radio_switch.py` |
| Page heartbeat | The page sends `{cmd:'hb'}` every second (ignored by the server, in the guest lists): after a Wi-Fi roam the network learns the browser's new access point only from traffic it sends, and a page that was only listening got nothing for 10 s until reloaded (MacBook, 5 GHz -> 6 GHz roam) |
| Page settings per user + radio | Punch list 76: `PAGE_PREF_SCOPE` at the top of `resources/web/index.html` lists the localStorage keys kept on the server ('radio' / 'user'); the early script wraps `localStorage.setItem` / `removeItem` so the page's own writes go up (`setPagePrefs`, debounced 1 s); `applyPagePrefs` (rigInfo `pagePrefs`) writes the server's values in and reloads once (after its own load event). A radio switch reloads once: `radioSwitched` carries that page's `pagePrefs`, stored just before the reload, and from `radioSwitching` on nothing is sent up (`pagePrefsLive`), since the server already keys by the new radio. The page's files (`webServer::serveStaticFile`) have content-hash ETags (304 on a reload) and go out as `deflate`; `tests/test_web_login.py`. Server: `webServer::addPagePrefsTo` / `setPagePrefs`, `QSettings("wfweb","pageprefs")` `u/<user>/radio/<profile>/` and `u/<user>/all/`. A new setting that belongs to the radio or the user goes in `PAGE_PREF_SCOPE`; device ones (audio, devices, measured delays) stay out |
| `include/lanhost.h` | `cleanLanHost`: the LAN rig address as typed (a pasted `--lan host`, `http://host/`, `host:port`, spaces) reduced to a host or IP, applied by `servermain::tidyLanHost` after settings + CLI with a log line saying what was removed; `smartlink:` and `auto` pass through; `tests/lanhost_test.cpp`. `icomUdpHandler` logs "LAN: no answer from host:port ..." at 5 / 15 / 30 s and every 30 s while no "I am here" comes. A server with several radios (RS-BA1 with an IC-7300 and an IC-9700): wfview asked in a window, so headless it waited for ever; `icomUdpHandler::pickRadio` takes `[LAN] Radio` / `--lan-radio` / launcher "Radio" (number from 1 or part of a name; no match = none, never a guess), else the first, and logs the list. TX audio for a LAN rig comes from the web server only (`audioSetup::externalTx`, set unless `-S`): `icomUdpAudio` opens no local capture device - one used to send the PC's default input interleaved with the browser's audio (punch list 72) - and keeps the TX stream running with clock-paced silence (`sendTxKeepalive`, LPCM 16-bit only, after 250 ms without browser audio) as wfview's always-on mic stream does, ~96 kB/s at 48 kHz; "LAN TX audio: ..." every 5 s while voice goes out; RX goes to the web server only too (`audioSetup::externalRx`: no local playback device; on sustained network lateness the packet is no longer dropped - the browser's rx-jitter absorbs it, "LAN audio: the network is running N ms late" at most every 10 s); one login per connection however many "I am ready" a slow path brings back (`loginSent`, punch list 91: the IC-7610 granted three and never sent its status; `tests/test_lan_slow_handshake.py`); `startAudio()` reruns after the 30 s audio watchdog without a second ping timer or TX keepalive; `icomCommander::stopUdpThreadBounded` stops the link's thread within 5 s (then forced); `--lan-buffer` / `[LAN] AudioBufferMs` / launcher "Audio buffer" sets the rig link's audio buffer (default 150 ms); `tests/test_lan_tx_audio.py` checks it against `mock_radio.py`'s recorded TX packets. The link's 16-bit sequence numbers wrap at 0xFFFF: `icomUdpBase` counts missing ones in an `int` (a `quint16` loop never ended and froze the link after ~18 h of CI-V at 1 Hz, wfview 08df1b2b); `tests/test_lan_seq_wrap.py`. A LAN link silent for ~10 s, or a refused / expired session, is reopened by itself with a growing wait; the unkey goes out first when CI-V is back (`setUnkeyFrame`), and before any close (`unkeyBeforeClose`, USB too). MIC gain on a LAN rig is the LAN modulation level (`webServer::micLevelFunc`, page label LAN MIC). `tests/test_lan_reconnect.py` |
| `src/stationfront.cpp` / `src/stationlink.cpp` / `src/webstation.cpp` | One operator, one radio. With two or more `--radio` profiles (`--station on`, the default on Linux) `main.cpp` runs `StationFront` instead of `servermain`: it owns the web port (TLS, `webcert.cpp`) and the REST port and starts one worker, this same program, per radio (env `WFWEB_STATION*`, log `<log>-<radio>.log`, restarted with back-off). Every request is parsed and passed to the worker of its `?radio=<name>`; `X-Flexweb-*` headers from outside are stripped, and a worker (loopback, random port) answers nothing without the front's key; the peer address is `peerText(socket)`, never `peerAddress()`. `StationLink` = the local socket: status up (4 Hz, on change), every radio's status down, `stationShare("logbook"/"callsign"/...)` for what the radios have in common (a new station-wide setting needs one; the logbook file is locked and reloaded, `Logbook::setShared`). `webstation.cpp` (webServer): the claim (`claimUser_`, free on DISCONNECT, 2 min `claimHold_`), `listensOnly()` makes `isGuest()` true for everyone else on a radio page (not `/amp`), `takeOver` (admin, 30 s, waits for TX end), `lobby_` = start pages (`?standby=1`, `{type:'lobby'}`, not in `wsClients`). `claimTo` takes its user by value (it clears `takeUser_`). Login off = no claims. Page: `resources/web/station.js` / `station.css`, on only with `<body class="station">` (put in by `serveStaticFile`); the tab's radio is sessionStorage `wfStation`, page fetches go through `stationUrl()`. Tests with several `--radio` in one process pass `--station off`; `tests/test_station.py`, `tests/station_page.cjs` |
| `src/remoterx.cpp` / `src/remoterxprotocol.cpp` | Punch list 103: a KiwiSDR / Web-888 / UberSDR as the receive antenna (FUNC > RECEIVER). `RemoteRx` (web thread): Kiwi `/ws/kiwi/<session>/SND` (auth, ident_user, compression=0, AR OK, setup on sample_rate, `SET mod= low_cut= high_cut= freq=` with the CW BFO offset, keepalive 10 s; SND big-endian PCM + S meter), UberSDR POST `/connection` then `/ws?...&format=opus&version=4` (v4 Opus header; a jump in its timestamps is a gap the server skipped - in SAM it sends 72 % of real time - filled with Opus PLC then zeros by `uberGapSamples`, else the stream ran short and the vote restarted it every second; `{type:'tune'}`, ping 30 s); resampled to `rigSampleRate`; retries 10 / 30 s, a refused password stops, a refusal naming a limit (UberSDR "Daily time limit reached (240 minutes per 24 hours)", Kiwi `ip_limit`) waits 30 min (`kLimitRetryMs`; K1RA, 1.0.259, was asked every 30 s), remembered by link outside the object (`notBefore`) so a vote started again does not ask; a Kiwi's sound rate is taken only within 8-96 kHz (`kiwiAudioRate`) and frames up to 64 kB. UberSDR's `/connection` reply carries `daily_time_remaining_secs` (its rolling 24 h per-IP allowance): `RemoteRx::dailyLeftSecs` counts it down while listening, sent as `dailyLeftS` in `remoteRx` and each `remoteVote` member, shown on the VOTE row (amber under 15 min) and the receiver status line; a KiwiSDR does not say. While voting, webServer logs "Web: no RX audio went to the browsers for N ms" / "... was digital silence for N ms" (`sendRxPcmToClients`), so a gap in a recording can be placed on the server or the network. A site with several receivers is one entry (a pool: `Receiver.url` holds several links, typed as a list or `host:8073-8077`, `parseLinks` / `linksText`, at most 8): `connectNow` asks every one's `/status` and `pickPool` takes one with a channel free, best HF SNR (2 dB = the same), then fewest users; a refusal, kick or drop sets that one aside (2 min / 30 s) and the others are tried at once; logged "uses receiver N of M", detail "receiver N of M". A pool member that answers `too_busy=0` (no API clients) is set aside 30 min (`apiRefused_`, also in `notBefore` so a new vote keeps it aside) and the others tried; all refused = Waiting "all N receivers refused this program - trying again in 30 min" (page VOTE row REFUSED); a single receiver that does it still fails for good. `RemoteRx::probe` tells them apart (Kiwi `/status`, UberSDR `/api/description`). webServer: `remoteRxSelect` / `remoteRxMuteTx` / `remoteRxProbe` / `remoteRxAdd` / `remoteRxRemove` / `remoteRxMove` (the last four admin, or anyone with login off), `{type:'remoteRx'}` / `remoteRxLevel`; while selected `receiveRxAudio` / `readUsbAudio` drop the radio's audio and `onRemoteRxAudio` feeds YSF / FreeDV / `onRxConverted`; zeros while keyed with MUTE ON TX (`remoteTxNow`) and for `remoteMuteTailMs` after: 300 ms plus what the vote holds the radio, or a single receiver's lateness (an UberSDR's time stamps, else 700 ms), else `rxAudioWanted` passes it to every browser and the page's `rxGateStart` stands aside. Tuning mirrored in `receiveCache` (freq, mode, `funcFilterWidth`, `funcCwPitch`) and the Flex's `rxLo` / `rxHi` (publishDsp), coalesced 100 ms. Saved in `QSettings("wfweb","receivers")`. `tests/remoterxprotocol_test.cpp` (test_cpp_units), `tests/test_remoterx.py` (mock Kiwi + UberSDR, needs moc) |
| `src/rxvoter.cpp` | Receiver voting (FUNC > RECEIVER > VOTE, `remoteRxSelect {id:'vote'}`): the radio and up to four remote receivers heard at once, the best SNR played. `RxVoter` is pure C++: members lined up by cross-correlating their received level envelopes **by sample index as received** (high-passed, ±250 ms; an offset that stays put whatever the voter reads - measuring on the output fed back on itself; re-measures search ±2 s as the first does, keeping the peak within ±200 ms of D unless one further out is 0.1 better than it and every other peak - a Flex's slice made again on a band change lost 230 ms of the radio's audio, and a ±200 ms search never lined it up again: every switch to or from the radio jumped, 1.0.252; test `lose`), read at a common clock S + per-member offset D (a re-measure that moves D over 40 ms is taken only when the next one, 2 s on, agrees - a syllable-off match doubled or dropped a word on the next switch - and logged "Remote RX: vote re-lined X by N ms"; a stream started over is logged "vote restarted X"; LOST AUDIO: a lined-up member read dry by 0.3 s or more while its audio keeps arriving, and no nearer after 1.5 s, lost that audio (a Flex's UDP stream after its link dropped 2 s, 1.0.339: "no audio" for 2 min, then every other receiver held 2 s behind) - `restart` (`lostChkAt`, `lostN`, `lostMs`), logged "vote restarted X - about N ms of its audio was lost on the way"; test `lose2`), S kept 60 ms behind the tightest member and slewed only while the member heard carries no voice (a step back over 150 ms is taken only when two re-measures in a row ask for it, or just after a member was lined up - one stream's burst after a stall held every receiver up to 1 s late for a minute, 1.0.242; a step ahead over 150 ms is taken at once - webServer drops the time when voteTick stalls, logged "Remote RX: vote clock stalled N ms" - and the member heard then catches up only through quiet audio ahead, `quietCatch_`; tests `hiccup`, `clock`); TX: nothing is lined up while the compared stretch (10 s + the search) holds audio pulled while paused (`pausedAt_`: the SDRs hear my own over on the air, the radio its monitor - the radio went 979 ms off after an over and every receiver was held a second longer, 1.0.335), and the noise floor, MATCH and LEVEL learn nothing while paused; a re-measure moving a member over 300 ms (`kBigJumpS`) is taken after two measurements only when either stream had a break in the last 30 s (`breakAt`: a start over, 100 ms without audio), else after six in a row, and going back to the place before such a jump (`bigFrom`) needs no margin; test `tx`; SNR and activity from pitch strength (NCCF peak at 90-220 Hz lags, AGC- and static-proof; a frame whose NCCF dips under -0.9 is a steady tone - a carrier, a heterodyne - and not voice, `kToneNccf`: a 715 Hz whistle read 40 dB, 1.0.259, test `tone`), mapped onto the true SNR of voiced frames by `snrFromHarm`'s table (measured with the test's `CAL=1`: the raw ratio read ~0.8x and saturated at 12-13 by 20 dB, so a receiver 6 dB better read 1.5 dB better); vote DECIDE s into an over, move only in a gap quiet on every receiver for 160 ms and 3 dB better over 1 s (when the best is under 10 dB, `kWeakDb`: 4.5 dB better over 1 s and over 2 s - 1.0.242 hopped K1RA -> radio -> K3FEF in 16 s at 2-5 dB); LATE: a member arriving over 100 ms (`kLateMs`; at 60 a receiver 61 ms late went in and out 19 times in 49 min, 1.0.329) after all the others and not heard for 30 s is not waited for (`parked`, one at a time: S follows the rest, it is read at its own margin `Dp`, scored, never picked; page LATE, log "vote stops waiting for X" / "waits for X again"), a member waited for again is not set aside again for 2 min (`kReparkS`: K1VL's lateness jittered 116-232 ms and it went in and out three times in 23 s, each a step of S), and is waited for again when it is the over's best at DECIDE (1 dB, then moved to at the next gap, `wanted`), clearly better in a gap, locked, or caught up - S steps back by its lag at once and the one heard splices in its next pause; a switch (`moveTo`) starts the new member exactly where the one left is - S moves by how far that one still was from S + D (a step of S it had not yet made up in a pause), never closer than the margin to the new one's newest audio - logged "(joined N ms ahead|behind of the clock)" (1.0.245: switched to S + D, 100-230 ms played twice or dropped); STALLS: a stream that stops for over 250 ms and bursts back twice within 2 min (K1VL, a KiwiSDR, 1.0.245: 0.5-1 s every ~12 s) is not waited for (waiting held every receiver up to 1.5 s back, 1.0.255): S follows the others, the staller is read at its calm depth (`calmRef`, `loStall`) and ranks `kStallPenaltyDb` (1.5 dB) lower; when the member heard runs dry it loses the vote at once (`endFrame` failover, `failovers()`, 10 ms crossfade, to the best member with its audio and a join within 2 ms) and is `wanted` back at the next gap once it has 0.5 s of whole frames (`fullFrames`, no `minMoveS` wait); forgotten after 2 min without one; a gap another member had at the same time (still in it, or overlapping within 100 ms) has a shared cause (the station's internet path, a relay both use), not a stall, and neither counts it (`noteGap`, `sharedStalls()` in the timing log: K1RA and K3FEF stopped 1 s together, 1.0.259, test `link`); logged "X keeps stalling ... it loses the vote while its audio is stopped", page "stalls (up to N ms)"; test `kiwi`; LAGGING (`webServer::voteSlowUpdate`, every 250 ms): the lag is against the radio heard alone - the remote member that arrives last holds the radio back by as much as it trails it (no radio in the vote: by its lead over the next slowest); the radio is never flagged (often the last to arrive: the others wait for it at no cost to it); over 150 ms for 3 s (cleared under 100) it is `slowMs` in the member's `remoteVote` entry - amber on its VOTE row, the panel summary and the scope line ("+N ms") - and logged "Remote RX: X is lagging the vote - every receiver is held N ms longer for it"; over ends after HOLD s quiet on the one heard; an over starting within 0.3 s of the last one's end is the same speaker after a pause and keeps its receiver unless another is 1.5 dB better (`kResumeFrames` / `kKeepDb`, punch list 103c: it flipped on 0.0 dB twice a minute; the test's resumed overs count `flips`); a new over too keeps the receiver heard unless another is `kNewOverDb` (2 dB; `kNewOverWeakDb` 3 when the best is under 10 dB) better - a dB or two of SNR is inaudible, the change of receiver is not (builds 313 / 316: 516 changes in 87 min, half straight back); a receiver heard that is already GOOD ENOUGH (4 dB of hysteresis, `heardClear`) is kept, whichever it is, and one just left is not gone back to for 5 s unless 6 dB better over 1 s and 2 s (`mayReturn`; not after a stall); a member that re-joined (unpark or a burst-back `restart`) is held off being switched to for `kSettleFrames` (0.8 s, `levelReady`) so its MATCH gain and LEVEL trim re-settle its hiss first - `trimSettled` is no use, the trim value survives a park while the noise estimate goes stale (an AGC receiver stepped 11 dB, 1.0.259); tests `clearfade` / `midfade` (close, fading receivers: switches and straight-back changes counted), `close` and `agc` (hiss step 11 -> 4 dB); `setPaused` while transmitting. DROP-OUTS (1.0.319: all but one receiver, the radio too, read dry for a minute, then silence): a member that started over and is heard before it is lined up is lined up against the ones that still are (`period()`, `restarts > 0`), never made the anchor, which threw their places away; a member read dry only because S ran ahead is no stall (`arrivedLate`: its audio must be 0.3 s behind its own usual pace), and a repeat staller's usual depth counts for the big step back; test `trickle`; SILENT RECEIVERS (`webServer::voteStateLog`): one line when members stop sending audio (named together, with "at the same moment" when several do), one when a member has heard no voice for 10 s, one when they are back. WATCHDOG (`webServer::voteWatchdog`, 1.0.267: 10 s of digital silence from the vote while every member had audio, until VOTE was turned off and on): the vote's output all zeros for 2 s, not paused or transmitting, while a member brought a non-zero sample in the last 0.5 s (`voteInAt_`) (`RxVoter::silent`, before the volume: AF 0 is not a fault; at most one restart a minute) is logged with `RxVoter::debugState()` (S, each member's recv / pos / D / gain) and the vote started over (posted: `stopVote` + `startVote`); the browser-side "digital silence" line says whether the vote's own output was silent too, and skips the MUTE ON TX tail; test `allstall` (every member, the radio too, stops 1 s: the vote plays again within 1.6 s). MATCH (`Vote/Match`, on by default): the members whose audio did not come through ka9q-radio (the radio, a KiwiSDR; `setNeedsMatch`, an UberSDR is left alone) get ka9q-radio's linear-demod AGC in the voter - speech to -15 dBFS, gain capped so the passband noise stays 15 dB under, +20 dB/s, a 2 ms peak 3 dB over cuts at once - with n0.c's noise estimate on the passband bins (`setPassband`, off under 1 kHz wide = CW; a jump over 3 dB in a frame counts a tenth), every member heard one frame (20 ms) late so a frame's gain comes from itself; then LEVEL: every member, the UberSDRs too (they deliver about 5 dB under the nominal level), is trimmed (`trimDb`, within 12 dB, 1 dB/s) so its speech on strong voiced frames (pitch strength > 0.9) sits at one fixed level, `kLevelDb` = -15 dBFS, as a comparator's inputs are all set to one level; neither the trim nor MATCH's gain rise (3 dB/s, `kRecoveryHeard`, instead of 20) moves fast on the member heard during an over (R2); so a switch keeps the loudness and the hiss between words. OUTPUT: no gain of its own - the vote plays at the level every member is brought to (-15 dBFS speech), as a voting comparator's inputs are all set to one level (a fixed -12 dBFS played it about 8 dB over the radio alone; following the radio's speech level swung it 9 dB from over to over, 1.0.255); then the volume (`setVolume`), then a limiter at -1 dBFS (`include/peaklimiter.h`: 5 ms look-ahead, 20 dB/s back; one that cut at the peak itself clicked on every peak of loud FT8, test `limiter`; every member runs its own after LEVEL, trimmed or not, so all stay equally late; the mic worklet has a JS copy). AF while a remote receiver or the vote is heard (`webServer::remoteAf_`, taken from the radio's last AF `radioAf_` by `remoteAfSync` in `broadcastRemoteRx`) is only the volume of what is heard, never sent to the radio (turned down, the radio dropped out of the vote: 1.0.255 "match the radio +60 dB"), with the Flex's own taper, about 1 dB a step (`remoteAfGain`: AF - `remoteAfRef_` dB, the ref being `Vote/FlexLevel` when it started), so at the same AF the vote sounds like the radio alone; shown as the page's `afGain` (status, update, REST); when the radio is heard again it gets back the AF it had before the vote moved it (`remoteGiveBack`), with the AGC / RF gain held meanwhile: kept per radio in `Owed/<profile>/<model>/` until sent, so never to another radio, and sent before the link goes (`remoteOffBeforeRigGoes`: DISCONNECT, on-demand release, radio switch, shutdown; `releaseRig` waits 500 ms for it, never while keyed) or when that radio is next there (`remoteRigTalks`). While voting on a Flex with MATCH on, `webServer::voteFlexLevel` sets the radio's audio level to the last learned one (`Vote/FlexLevel`, else 50) and, between overs, steps it by half of `RxVoter::levelGap` (the radio's own speech level before MATCH against -15 dBFS; 5 s of its strong voiced frames, `resetRawLevel` after each step) until within 1.5 dB, so MATCH has little to correct; logged "the Flex's audio level A -> B". HOLD THE VOTE (`setHold`, `webServer::voteHoldUpdate`): on CW or a passband under 1 kHz, YSF, FreeDV / RADE, and a page's FT8 / JS8 / SSTV / packet (`remoteVoteHold`) it stays on the radio, or the locked member (`remoteVote` `hold`, page "CW: not voting"). Members come and go without touching the others (`syncVoteMembers`, `addMember` / `removeMember`); the vote ends under two. webServer: `startVote` / `stopVote` / `votePush` / `voteTick` (10 ms PreciseTimer on the PC clock) -> `remoteRxOut` (MUTE ON TX, YSF, FreeDV, `deliverRxPcm`); while voting the converter carries only the radio's audio (`onRxConverted` -> vote) and the decoders' output skips it; `remoteVoteMember` / `remoteVoteLock` / `remoteVoteSet`, `{type:'remoteVote'}` at 4 Hz (with `radioHoldMs`: how long the vote holds the radio's audio, smoothed; the page's `scopeSyncTarget` adds it via `voteHoldMs()`, so the radio's scope and S meter wait for the voted audio), one log line per pick / move (`voteLog`: "Remote RX: vote picked|moved to X - SNR, next best") and per over's end, and "Remote RX: vote timing - held ..." 10 s in and every minute (each member's `bufferMs`, the slowest, what voting adds to the radio), settings `Vote/*` in the receivers group. GOOD ENOUGH (`Vote/GoodDb`, true dB, `Settings::goodDb`, default 20, page choices 12 / 20 / 25; an old `Vote/Good` on the compressed scale 9 / 12 / 15 is carried over by `webServer::voteGoodDb`; 0 = off): the home member (`setHome`, the radio) is ranked first while its SNR over the over so far (`homeEst_`) is at least that, 4 dB less once it is heard (`scores()`); the pick is logged "(good enough: N dB over the over so far)" - that figure, not the last second's SNR shown before it, is what it went by. Every member goes through the same band filter (`bandApply`: 4th-order high-pass at max(low edge, 200 Hz) - the UberSDRs pass audio flat to ~50 Hz, 8th-order low-pass at the high edge; off under 1 kHz wide), before MATCH and LEVEL. HOLD defaults to 1.2 s. The member heard is read at most 0.3 % fast or slow (5 cents; up to 10 % in what its voice detector took for no voice pitch-shifted weak speech on K3FEF); more than 10 ms out is made up by one 10 ms crossfaded splice in a pause. A switch made in a pause glides 250 ms equal-power (`xfPow_`), cut to 10 ms when a voice starts on either (R7); a move is refused when its join would skip or repeat over 2 ms (`joinJump`), and `moveTo` steps S back rather than read a member still making up a step past its newest audio. FINE LINE-UP: each coarse match (20 ms envelope) is refined on a 1 ms envelope over the last 4 s within +-15 ms (`alignFine`; `fineOk` / `fineTried` / `fineResidMs` in the timing log). TONE AND TUNING (R8, `specFrame` / `specPair` / `specPeriod`): on frames strongly voiced on the home member, each other member's spectrum (128 ms, 3.9 Hz bins, only where it is 6 dB over its own noise) is cross-correlated with the home's - a peak off zero is a tuning offset (`tuneHz`; webServer moves that receiver's dial by it, kept in RF Hz whatever the sideband (`dialStep`) and dropped on another band (`bandOf`), USB / LSB only, `RemoteRx::setTuneOffset`, at most every 20 s, logged "X sounds N Hz higher|lower than the radio - its dial moved", page "retuned") - and its treble against its bass over the home's sets a 1 kHz high shelf within 6 dB (`eqDb`, `eqApply`, page "treble"); test `spec`. While the radio is in the vote its AGC and AGC threshold / RF gain are held (`webServer::voteHolds`, `{type:'voteHeld'}`), the change sent when the vote ends; a KiwiSDR's AGC is fixed on connect. SWITCH AUDIBILITY (test `report()`): every switch's level step, place in the speech and hiss step in a pause are measured; CHECKs: within 10 ms (3 over 5 ms at most), hiss within 3 dB (6 in `agc`), level over 1 dB on 3 switches at most (4.5 max, 3 in `close`) (level within 3 dB of its noise floor for 160 ms, `lowFrames`); the test reports `pitch` (speech heard off speed) and `splices`. NR after the vote on a Flex: while a remote receiver or the vote is heard, `webServer::nnrRx` runs the Flex's NNR / NR2 on what is heard (`nnrFlexRemote`, settings adopted from its flexDsp state, `nnrAdoptFlex`, shown in it by `flexNnrShown`) and `flexCommander::setNnrRemote` keeps the radio's own off, so the voter compares plain audio `tests/rxvoter_test.cpp` (test_cpp_units, -O2): and `tests/test_remote_vote.py` (server, mock Flex + KiwiSDRs); simulated net on four receivers with delays, jitter, AGC, static, fading, a stalled stream |
| `src/dsp/spectralnr.cpp` | NR2: AetherSDR's SpectralNR (WDSP emnr.c, MMSE-LSA) in C++17, own radix-2 FFT; FFT 1024 x rate / 24 k, overlap 4, delay one frame (43 ms) |
| `src/nnrfilter.cpp` | NNR (WDSP neural noise reduction) on the Flex RX audio, driven from flexCommander::handleRxAudio; settings in `QSettings("wfweb","nnr")`, page keys `nnr*` via flexDsp, NR GAIN as `{type:'nnrGain'}` |
| `resources/wdsp-nnr/` | Vendored WDSP 2.10 NNR subset + `comm.h` / `fftw3.h` shims (radix-2 FFT, no FFTW); `nnet.c` runs in single precision (`nnr_real`, as the models are stored; -131 dB from double, 40 % less CPU) and carries FlexWeb's speed changes (`nnr_gemm` for the convolutions, `nnr_matvec` for GRU / DPRNN: about 2x, output equal to -157 dB) - keep them on an update; see its README-vendoring.md |
| `tests/mock_flex_radio.py` | Mock SmartSDR radio (TCP + VITA-49) for `tests/test_flex.py`; runnable standalone |
| `src/ysfprocessor.cpp` | YSF digital voice, Yaesu System Fusion compatible (punch list 100, `ysf` branch): `ysf_host` on its own thread, radio rate <-> 8 kHz, RX speech FIFO (120 ms prime, silence between calls), TX paced by elapsed time; the voice into the encoder and the decoded voice out are levelled (`include/voiceleveller.h`, `txVoice` / `rxVoice`: speech to -20 dBFS rms from its own 20 ms level, +30 dB at most, pauses and pops do not move it, a limiter at -3 dBFS; the mic goes through `VoiceBassCut`, 12 dB / octave under 250 Hz (higher costs pitch errors in IMBE), first; `tests/voiceleveller_test.cpp`; logged every 5 s - the page captures the mic with the browser's AGC off; a VW call decodes at the far end's mic level, and neither VOL nor a Flex's AF reaches the decoded audio). webServer: `setYsf {enabled, txDgid, rxDgid, narrow, dest}` (TX deviation fixed, no level setting) / `getYsf`, `QSettings("wfweb","ysf")`, `{type:'ysfStatus'}` / `{type:'ysfCall'}` / rigInfo `ysf`; RX / TX taps ahead of FreeDV's (never both on), audio out through `onFreeDVRxReady` / `onFreeDVTxReady`; PTT: header after the Flex interlock (1 s fallback, 200 ms on other rigs), let go = `txEnd`, unkey on `txFinished` (2.5 s safety), PTT again during the terminator = no unkey, the next header follows it (`ysfRekey`); no station callsign = `ysfRefused`; YSF on turns CTCSS off (Flex `toneMode`, others `applyToneMode`) off, and `flexFlatCheck` the Flex's EQs (they shape DAX audio in DFM too, and a voice EQ made the over undecodable), YSF off puts both back (`ysfToneOff` / `ysfToneRestore`); what the Flex is owed survives the session (`Owed/<model>/FlexTxEq` / `FlexTone` in the ysf settings, resent from `onFlexDspState` until the radio reports it on; on-demand release and a radio switch turn YSF off first, `ysfOffBeforeRigGoes`). Polarity: the receiver finds it on the frame syncs (`ysf_host_rx_polarity`, kept per rig model in `[RxPolarity]` and seeded on YSF on); transmit is `setYsf {txPolarity: normal/invert}` by hand, never inferred from receive (the FLEX-6400 inverts DFM receive, not transmit). The demodulator's adaptive equalizer (`ysf_eq` in `ysf/ysf_modem.c`, README-vendoring.md) is what decodes the Flex's DFM audio at all: run `pytest tests/test_ysf.py` (`test_equalizer`, `test_polarity`) after any change to it. Page: MODE > YSF panel (`.mode-ysf`, the wizard frame in `wizard.css`), and while YSF is on a status line on the scope as FreeDV's (`#ysfIndicator`, `ysfIndicatorRender`: SYNC, quality, the caller bright on the air then dimmed 10 min, TX; tap = panel). `tests/test_ysf.py`. Other radios than the Flex are unproven on YSF: the panel says so and the first PTT per page session asks (that press never keys). The unkey after the terminator waits for the audio still in the rig link's buffer (`txAudioPendingMs`, inside the 2.5 s safety) |
| `resources/ysf-src/p25_host.c` / `p25/` | P25 Phase 1, the other mode of the YSF path: `setYsf {enabled, mode: 'p25', p25Nac (receive): hex or '', p25TxNac: hex, p25Tg, p25Id}`, `webServer::ysfP25` (`ysfEnabled` = either is on; same FM / DFM, tone, TX EQ and polarity handling), `YsfProcessor::init(rate, p25)`, `ysfStatus` / `ysfCall` carry `mode`, one page panel with two views (`ysfView`, `.mode-p25`). While YSF / P25 is on, `flexCommander::c4fmReceive` (flexDsp `c4fmWidth`) holds DFM at 12 / 10 kHz with the squelch open and puts both back; `trimClicks` limits the discriminator at 2.6 x its mean size (P25 only). Transmit: header, LDU1 / LDU2 with each voice frame put in as its turn comes (4 in hand first, silence when none is ready), six 15 ms terminators because the unkey cuts the last ~40 ms; `gain_q8` 1627 = 1800 Hz outer from YSF's measurement on the Flex; PTT without a radio ID is refused (`ysfRefused` reason `p25id`). The demodulator reads whole data units: a 24-symbol sync gives timing, level, offset and polarity at once, a T/2 equalizer is fitted to the unit (`read_unit`), or to one sync when the network ID does not read (`learn_head`); voice comes in 180 ms pieces, played behind a 60 ms cushion. A call joined late is silent until an LDU2 says it is clear. Units, FEC and IMBE are RadioFoundry's. `tests/p25_loop.c`, `tests/test_p25.py` (the mock Flex plays a call, `MockFlexRadio.rx_play`, and what it is given to transmit is decoded) |
| `resources/ysf-src/` | The C station: DM32-nxdn-p25 C4FM modem / framing (GPL-3+), RadioFoundry FEC + IMBE (MIT), mbelib AMBE+2 decode (ISC), `ysf_host.c`; see its README-vendoring.md. RX DN / V/D-1 / VW, TX VW. Only the tree root is on the include path (mbelib's `config.h` vs Dire Wolf's) |
| `src/radeprocessor.cpp` | RADE V1 / V2 modem processing |
| `src/freedvprocessor.cpp` | Classic FreeDV codec processing |
| `src/freedvreporter.cpp` | FreeDV Reporter Socket.IO client |
| `resources/rade-text-v2/` | RADE V2 callsign text, vendored from freedv-backend 2.0.0; see its README-vendoring.md |
| `src/rade_text.c` | RADE V1 EOO text encoder/decoder (self-contained C) |
| `include/rade_text.h` | RADE text public API |
| `include/spotreporter.h` | Base class for reporter services |
| `src/direwolfprocessor.cpp` | DireWolf modem wrapper (TX/RX audio plumbing, self-test) |
| `src/ax25linkprocessor.cpp` | AX.25 connected-mode state machine wrapper |
| `src/aprsprocessor.cpp` | APRS parser, station db, beacon scheduler. The periodic beacon runs without a browser but only on the frequency (1 kHz) and mode it was enabled on: `beaconGate` = `webServer::aprsBeaconOnFrequency`, which drops it otherwise and says so (`{type:'aprsBeacon', beacon, reason}`); its state is also in `aprsSnapshot`. Standalone: the same in `serial-transport.js`. `tests/test_aprs_beacon.py` |
| `src/logbook.cpp` | Station logbook (ADIF file + index, REST_API.md). wfweb's mode names inside, ADIF 3.1.4 MODE / SUBMODE in the file (`kAdifModes`; Standalone's `ADIF_MODES` is the same table), `APP_WFWEB_MODE` where that loses the name; fields it does not know are kept (`QsoRecord::extra`); another program's file is copied to `.bak` before the first rewrite; every write is flushed and checked (`QSaveFile::commit` alone misses a full disk), a failure goes to the page as `{type:'qsoSaveFailed'}`. `tests/logbook_test.cpp` |
| `resources/direwolf/` | Vendored Direwolf subset (modem + AX.25 only — see `README-vendoring.md`) |
| `tests/test_packet.py` | End-to-end packet self-test (wraps `--packet-self-test`) |
| `CHANGELOG` | Release changelog |

---

## Terminal Status Page

- `ConsoleStatus` (`src/consolestatus.cpp`) replaces the scrolling log with a
  status page **only when stdin and stdout are a TTY**. Pipes, systemd, `-b`,
  `TERM=dumb`, `--no-tui` and `WFWEB_NO_TUI=1` (set in the Docker image) keep
  the plain log, byte for byte. `l` toggles page / live log, `q` quits.
- Plain ANSI escapes, no curses — it has to build on MSVC. The Windows console
  branch (`SetConsoleMode`) is compiled only by CI.
- **Never write to stdout directly** (`std::cout`, `printf`) from server code:
  it lands on top of the page. Use `qInfo`/`qWarning`; `messageHandler` in
  `main.cpp` routes the line to the log file and to `ConsoleStatus::logLine`.
- The class has **no `Q_OBJECT`** on purpose: `tests/consolestatus_test.cpp`
  links it against Qt5Core alone. `render()` is pure — layout changes are
  tested there; `tests/test_console.py` drives the real binary on a pty.
- `servermain::consoleSnapshot()` runs on the main thread. It reads the cache
  map directly, **not** `getCache()`, which re-requests stale values from the
  rig — the page must not generate rig traffic. Web-server state crosses from
  the web thread through `std::atomic` members of `webServer`.
- `ConsoleStatus::restoreTerminal()` must stay async-signal-safe (`write` +
  `tcsetattr` only): it runs from the signal handlers and `atexit`.
- The POSIX SIGINT/SIGTERM handler in `main.cpp` only restores the terminal and
  writes a byte to a pipe; a `QSocketNotifier` does the real shutdown in the
  event loop. Do not log or call Qt from the handler — it deadlocked when the
  signal landed while the main thread was inside `malloc`.

---

## FreeDV / RADE Architecture

### Processing Threads
- `freedvProcessor` and `radeProcessor` each run in their own QThread
- Cross-thread communication uses Qt signal/slot (queued connections)
- For synchronous cross-thread fire-and-forget (e.g. PTT-off triggering an EOO),
  use `BlockingQueuedConnection` so the caller waits for the slot to start
  before returning — do NOT use `Q_RETURN_ARG`

### RADE EOO Callsign Flow
- **TX**: `prepareTxEooBits()` encodes callsign via `rade_text_generate_tx_string()` on first TX frame.
  On PTT-off (`setPTT: false`), webserver invokes `RadeProcessor::sendEoo()` via
  `BlockingQueuedConnection`. `sendEoo` calls `generateEooAudio()` and emits `txReady`,
  which is routed by `onRadeTxReady` through the same TX path as voice frames —
  USB-attached rigs (`freedvTxBuffer` → ALSA drain) and LAN-attached rigs
  (`emit sendToTxConverter` → audio converter → LAN UDP) both work. Radio unkey
  is delayed 300ms so the frame plays out.
- **RX**: `rade_rx()` detects EOO → `rade_text_rx()` decodes → `rxCallsign` signal → webserver → browser
- `tests/test_rade_eoo.py` (`wfweb --rade-rx-test`) decodes the off-air FDV_offair.wav
  callsigns. rade_c's own end-of-over bug that needed a patch here is fixed upstream in
  the submodule's commit (79e3374).
- **Important**: The callsign arrives AFTER sync is lost (EOO is the last frame). Do not gate
  reporter or UI updates on `freedvSync`.

### RADE V1 and V2
- Mode names: `"RADEV2"` (page "RADE V2", first in `webServer::freedvModeList()`, so the
  one FreeDV opens in) and `"RADE"` (V1). The two do not decode each other; FreeDV 3.0
  (December 2026) has V2 only. `webServer::isRadeMode` / page `isRadeMode` cover both;
  `RadeProcessor::init(rate, v2)`. Standalone has V1 only (its WASM is not rebuilt).
- V2 sends the callsign as one bit per modem frame all through the over (about 4.5 s for
  up to 8 characters, `resources/rade-text-v2`, freedv-gui's own code), so it arrives
  while synced and repeats: `onRadeRxCallsign` refreshes the page each time, but logs and
  reports it once per over. No bits in V2's end-of-over frame.
- V2 locks only within +-31 Hz: `rade_mistune()` (up to ~90 Hz off) goes to the page as
  `freedvMistune`, shown as TUNE UP / TUNE DOWN in place of NO SYNC, and large on the
  scope (`freedvTuneBanner`) and in recordings. `freedvScopeMark` draws where the signal
  belongs on the scope and waterfall (`FREEDV_EDGES`); LSB turns both round (`freedvSideSign`).
- V2's AGC wants a level near full scale / 2 (`V2_RX_SCALE`); TX level `txScale()` gives
  both versions the same peak. `wfweb --rade-loop-test v1|v2 <speech wav>` (transmit into
  receive), `--rade-v2-rx-test <wav>`.
- `modeCleanApply` opens the squelch for FreeDV, FT8 / FT4, JS8 and SSTV and
  `modeCleanRestore` puts it back.

### FreeDV Reporter
- Socket.IO Engine.IO v4 client over QWebSocket → qso.freedv.org
- A dropped connection is retried after 2 s, doubling to 60 s (`tests/freedvreporter_test.cpp`)
- Connects ONLY when FreeDV/RADE mode is active; disconnects on mode switch to SSB
- Reporter settings (callsign, grid, enabled) are saved regardless of mode
- RADE reports as `"RADEV2"` / `"RADEV1"` to the reporter service

### Web UI Command Flow
- `enableMic` — mic on/off (ALSA setup/teardown, DATA MOD switch)
- `setPTT` — radio TX on/off (CI-V command). EOO generation happens here, NOT in enableMic
- These are separate commands: mic stays enabled across PTT cycles

### Web UI Indicator Bar
- FreeDV indicator spans use stable IDs (`freedvSyncEl`, `freedvSnrEl`, `freedvCallsign`, `freedvFoEl`)
- The meters fast-path updates individual spans by ID — do NOT use `nth-child` selectors
  (the callsign span shifts all positions when present/absent)

---

## Recording Architecture

- Entirely browser-side, both builds (`resources/web-shared/recorder.js`); the
  server is not involved and stores nothing.
- The host page feeds PCM at three points, identical in both `index.html`:
  `Recorder.feedRx` in `handleAudioData` (on the server page through
  `recFeedRx`, which holds the RX audio back by the scope-sync delay
  `scopeSyncCur`, so the audio matches the delayed canvases it films), `Recorder.feedTx` in `sendTxAudio`
  (every 0x03 frame actually sent; with Opus TX voice the page passes the
  PCM it encoded), `Recorder.feedTxPcm` on the 0x04 packet-TX
  tee. New audio paths must pass through one of these to be recorded.
- A mixer AudioWorklet in its own 48 kHz context builds one mono timeline.
  **TX replaces RX while TX audio is queued** — a rig with MONITOR on loops TX
  back into the RX stream, and summing would record it twice. Mic frames are
  only kept while `isTransmitting` (the mic is sent only while keying or
  talking: `micSendWanted`).
- Audio → MP3 via vendored `lamejs/lame.min.js` in a Blob worker. Video → a
  composited 1280×720 canvas (header + `meterCanvas` / `spectrumCanvas` /
  `waterfallCanvas`) through `MediaRecorder`; MP4 where supported, else WebM.
- The video body switches by mode: FT8, JS8 and packet replace the scope (as
  their panels do on the page); CW and FreeDV add a panel under it. `cwView()`,
  `ft8View()`, `js8View()`, `packetView()`, `freedvView()` and `voteView()` in `recorder.js`
  are the only places that read page state for this (same pattern as
  `js8-panel.mjs` reading host helpers), so renaming any of these breaks the
  video view, not the page:
  - CW: `currentMode`, `CWDecoder.state.{enabled,textBuffer}`, `cwCharacters`,
    `cwSpeed`, `#cwScopeCanvas`, `#cwFilterBand`, `#cwQsoInput`. The RX/TX
    conversation is built per recording from the rolling decode buffer and the
    keyer's character list; text decoded while keyed is dropped (sidetone).
  - FT8/FT4: `digiBarVisible`, `digiMode`, `getDigiSlotInfo()`, `digiTxActive`,
    `digiTxFreq`/`digiRxFreq`, `#digiStatus`, `#digiDxCall`, `#digiWfCanvas`,
    `#digiWfLabelCanvas`, the two marker divs, and the **rendered rows** of
    `#digiRxPanel` / `#digiDirectedPanel` — row kind comes from the row's CSS
    classes (`cq-row`, `directed`, `highlight`, `tx-row`, `digi-tx-pending`,
    `digi-logged-row`, `digi-slot-divider`, `worked`).
  - JS8: all from the panel's DOM, since its state is module-private —
    `body.js8-open`, `#js8SubmodeSel`, `#js8ProgressBar`, `#js8Clock`,
    `#js8Status`, `#js8BandSel`, `#js8TxFreq`, `#js8WfCanvas`,
    `#js8WfTxMarker`, `#js8Stations .js8-station`, and the rows of `#js8Feed`
    (`.js8-feed-row` with `from-me` / `to-me`, `.ts` `.from` `.to` `.msg`
    `.snr` `.js8-tx-badge`).
  - Packet: `Packet.state` — `visible`, `mode`, `activeTab`, `txBusy`,
    `txActiveUntilMs`, `frames`, `terminal.{activeSid,sessions,compose}`,
    `aprs.stations` — plus `#packetScopeCanvas`.
  - SSTV: `body.sstv-open`, `#sstvImg`, `#sstvWf`, `#sstvState`, `#sstvInfo`,
    `#sstvSignal`, `#sstvFreq`, `#sstvTxPrev`, `#sstvTxInfo` (sstvView).
  - Receiver vote (server page): `remoteRx.selected === 'vote'`, `remoteVote`
    (the last `{type:'remoteVote'}`: members, heard, pick, lock, over),
    `rigModelName` (voteView); a panel under the scope with one lane per
    receiver over the last minute (heard / voice / my TX), when neither CW
    nor FreeDV has the space.
  - FreeDV/RADE: `freedvEnabled`, `freedvModeName`, `freedvSync`, `freedvSNR`,
    `freedvFreqOffset`, `radeRxCallsign`. `freedvMistune` (TUNE UP / DOWN). The page keeps only the latest
    callsign, so the heard list and the one-minute timeline are built per
    recording; the callsign is logged when it appears, never gated on sync.
- Video text uses filled tiles and light, low-saturation colours: thin
  saturated outlines smear in the encoder's chroma subsampling.
- The header meter is a copy of the page's `meterCanvas`, so the video shows
  whichever face is active. `getState().meterNeedle` only changes the layout:
  the needle face (`needle-meter.js`) takes the full header height and the top
  strip starts to its right; the bar face sits in the row under the strip.
- The page draws the scope, waterfall and meters on `requestAnimationFrame`,
  which stops in a hidden tab: while a recording runs, `recorder.js` backs
  every animation frame with a timer at the video's frame rate (whichever
  fires first runs it; those frames get negative ids for
  `cancelAnimationFrame`), so the video does not freeze when another tab is
  in front.
- The worker and worklet are built from Blob URLs, so the lamejs URL carries a
  hand-appended `?v=` (`fingerprint-static.py` does not rewrite runtime URLs).

---

## Packet (AX.25 / Direwolf) Architecture

### Components
- `DireWolfProcessor` — modem only (300 AFSK, 1200 AFSK, 9600 G3RUH). Wraps the
  vendored Direwolf subset under `resources/direwolf/`. Audio I/O, PTT, IGate,
  KISS, digipeater, FX.25/IL2P are intentionally NOT vendored — wfweb supplies
  its own audio bus and PTT path.
- `AX25LinkProcessor` — connected-mode link state machine. Owns its own dispatch
  thread that drains the data-link queue (DLQ) and services link timers. Slots are
  safe to call from any thread; signals are emitted from the dispatch thread, so
  receivers connect with auto/queued connections.
- `AprsProcessor` — UI-frame filter, position parser (uncompressed/compressed/MIC-E),
  in-memory station database, beacon scheduler. Lives in the webserver thread.
  Beacons keep firing with no browser attached — that's intentional.

### Direwolf process-global state — single instance only
- Direwolf's modem uses static state. `DireWolfProcessor::active()` returns the one
  currently-active instance; the C shims in `wfweb_direwolf_stubs.c` dispatch into it.
  Don't try to run two `DireWolfProcessor`s.
- `DireWolfProcessor::ensureDlqInitialized()` wraps `dlq_init()` in `std::call_once`.
  Calling `dlq_init()` twice re-runs `pthread_mutex_init` on already-initialized
  mutexes and corrupts the queue. Both the AX.25 link processor and the standalone
  self-test path need this called before any RX.

### TX coordination
- One TX at a time across packet / FreeDV / RADE. `packetTxBusy` is claimed at the
  start of a packet TX and released on completion; an active `freedvTxActive`
  blocks `packetTx` with `packetTxFailed`. The flag must be claimed BEFORE the
  audio is queued — otherwise a second `packetTx` arriving in the same event loop
  tick races through.
- `transmitFrame(monitor)` takes a TNC-style `SRC>DST[,PATH,...]:info` string for
  one-shot UI frames. `transmitFrameBytes(chan, prio, frame)` takes a fully-formed
  AX.25 frame and is the connected-mode path.

### YAPP file transfer
- Real YAPP framing per IW3FQG spec: control-byte-typed packets. Per-kind framing
  table and the HD→RF critical detail are in memory under `yapp_protocol.md` —
  consult it before touching `yappSendFile` / `yappSendRR` / `yappAbortSend`.

### Self-test
- `./wfweb --packet-self-test` runs the modem loopback (encode → demod → verify)
  for every supported baud. `tests/test_packet.py` wraps it for CI.
- Run this after any change to `direwolfprocessor.*`, the vendored subset under
  `resources/direwolf/`, or `wfweb_direwolf_stubs.c`. Compile-clean is not enough.

### CW keyer
- The model lives in `resources/web-shared/cw-keyer.js` (`WfCwKeyer`,
  `WfCwSidetone`, `CW_MORSE`, `cwTokenDuration`), one copy for both forks;
  each `index.html` only builds the two objects (`cwKeyer`, `cwSidetone`),
  renders the transcript (`cwCharacters` is the keyer's own array, mutated
  in place, recorder.js reads it) and wires the buttons. **Do not put timing,
  pacing or sidetone logic back into the pages.** Timing follows the Icom
  keyer: 1:3, one dot between elements, three between characters, seven
  between words (a space after a character adds four, the character gap
  being counted with the character); `PARIS ` takes exactly 60000 / WPM ms.
  A 10-dot word gap once put the transcript, the pacing and the sidetone
  three dots behind the radio on every word (#141).
- **The Icom keyer does not key 1200 / WPM.** Measured off the air on the
  IC-7300 (`tests/cw_rig_capture.mjs`, BK-IN OFF so nothing is radiated): every
  dot is an odd number of 1/6 ms ticks, up to 1.3 % off the textbook value
  and not monotonic in the setting (20 WPM = 60.17 ms, 30 WPM = 39.5 ms). The
  model keys that table (`CW_ICOM_DOT_TICKS`, `cwDotMs`) when
  `rigInfo.manufacturer` is Icom, 1200 / WPM otherwise; the virtual rig keys
  the same table (`kIcomDotTicks`), so the bench stays blind to a textbook
  model — re-run the capture on the real radio when the model's timing is the
  claim. The sidetone follows the model; a measured drift of 0 at every speed
  is the acceptance test (#141).
- The Icom keyer command (CI-V `17`) takes **at most 30 bytes per frame**; a
  longer frame is NG'd and nothing is keyed, and so is one that would
  overflow the keyer's finite buffer (#141). The keyer hands text over in
  frames of at most 20 bytes (a `^XX` prosign never split), each due when the
  rig is down to 6 units of what was queued before, in CHR mode as much as
  for a long macro: the rig never holds more than ~26 bytes and never runs
  dry. `icomCommander` and `civ/icom.js` still split a longer frame at 30
  bytes as a backstop. Characters the keyer cannot send (not in `CW_MORSE`)
  are dropped before they reach the model or the radio.
- Stop paths: `cwKeyer.stop()` (STOP, close: nothing keyed, nothing shown),
  `cwKeyer.cut()` (Escape, Backspace in CHR mode: cut the rig and the tone,
  drop what is pending, rewind the model clock to now so the next text starts
  at once). The characters already handed to the keyer cannot be taken back.
- Server build: the CW macros live in the settings file (`[CW]`
  `Macro1..Macro10`, `applyCwMacros`), pushed as `cwMacros` in `rigInfo` and
  `cwMacrosChanged`; the browser only migrates a pre-existing localStorage
  set to a server that has none. Standalone keeps them in localStorage.
- Two sidetones, one at a time. TONE in the CW bar (`WfCwSidetone`,
  `localStorage wfCwSidetone`, on by default) is keyed from the model's
  element times, one oscillator with a 5 ms envelope in an AudioContext of
  its own, parked only after the furthest scheduled element (a typed space
  schedules nothing); no settings of its own: pitch = the rig's CW PITCH
  (`cwPitch` in Hz in status / update messages: `funcCwPitch` on the server,
  the `0x14 0x09` read in `serial-transport.js`), level follows VOL. The
  rig's own sidetone (dffd32c9) comes back in the RX audio over USB only
  (IC-7300: ACC/USB AF Beep/Speech Output ON), never over LAN; it is the one
  that follows a paddle and gives true full break-in, with TONE off. The
  browser tone never enters the RX chain, so the CW decoder and the recorder
  do not see it.
- Tests: `tests/cw_keyer_sim.mjs` (node, virtual clock, fake AudioContext)
  checks timing, pacing, Backspace, unknown characters and the sidetone;
  `tests/cw_bench.mjs` runs on the two-rig bench and measures the model
  against the virtual rig's **actual keyed audio** (a bench that compares the
  tone with the page's own model cannot see a model error). The virtual rig
  emulates a 30-byte keyer buffer (`civEmulator::keyerPending`) and NGs an
  overflowing frame, so type-ahead bugs fail there. Run both after any change
  to the module (`pytest tests/test_cw_keyer.py`).

### Shared station callsign
- One callsign in the gear dialog feeds CW, FT8/FT4, JS8, FreeDV Reporter, APRS, and
  the AX.25 link. Do not add per-mode callsigns — the shared one is intentional.

---

## JS8 Architecture

### Browser-side, both builds
- JS8 is entirely browser-side, like FT8 — there is **no C++ server component**.
  The codec is a WASM module (`resources/web-standalone/wasm/js8.{mjs,wasm}`,
  source vendored under `resources/js8-src/`, built by `tools/build-js8-wasm.sh`).
- The panel and codec bridge live in `resources/web-shared/` (`js8-panel.mjs`,
  `js8.mjs`, `js8-panel.css`), so both the server and standalone SPAs load them.
  The server build reaches `wasm/js8.*` through a `web.qrc` alias; the standalone
  build gets it via `tools/build-static.sh`'s `web-shared/` copy step.

### Codec bridge (`js8.mjs`)
- `js8Init()` → wasm module; `encode()` → 79 tones; `newDecoder()` → push samples,
  drain decodes; `synthesize(tones)` → Float32 @ 12 kHz continuous-phase 8-FSK
  (phase accumulator MUST stay continuous across symbols or sync fails).
- Submodes mirror `JS8_Include/commons.h` and JS8Call 3.0.0 labels:
  Slow (30 s) / Normal (15 s) / Fast (10 s) / JS8 40 (6 s) / JS8 60 (4 s).

### Panel (`js8-panel.mjs`)
- Owns the full panel: markup (template literal), RX decoder loop, TX queue, CMD
  palette, QSO tab manager, group/@ALLCALL channels, HB scheduler, auto-replies,
  relay forwarding, and ADIF logging to the shared log.
- It's an **overlay peer of the FT8 DIGI bar** — opening one closes the other via
  `closeOtherModes('js8')`.
- **RX**: taps `int16` chunks via `window._js8ProcessAudioChunk`, which the host's
  audio path calls. **TX**: routes through `streamDigiAudio(...)` — the same sink
  FT8 uses (WebSocket on server, Web Serial on standalone).
- What transmits by itself (HB, HB ACK, auto-reply, RELAY) is off by default and
  passes `autoTxHold()`: on a JS8 dial (3 kHz), operator input in the last
  30 min; the reason shows in `#js8AutoNote`. No HB on JS8 40 / 60. Queued
  frames keep what they were packed from (`job`): a speed change packs them
  again and waits for a new slot (`setSubmode`).
- Reads host helpers off the page: `send`, `streamDigiAudio`, `haltDigiTx`,
  `initDigiTxCtx`, `startDigiTune`/`stopDigiTune`, `wfBuf`/`drawWfCanvas`,
  `closeOtherModes`. Everything else stays local to the module.

---

## Windows launcher (`launcher/`)

`wfweb-launcher.exe` is a **separate** Qt Widgets exe shipped in the Windows
zip. The server stays CLI-only: apart from `src/webauth.cpp` (below), nothing under `src/`, `include/` or
`wfweb.pro` is involved, and the launcher includes only `wfweb_version.h`.
It composes the same flags a user would type and supervises `wfweb.exe` as a
child. The contract it relies on, all verified against the server source:
- **One server file is linked:** `src/webauth.cpp` (pure Qt Core+Network) for the
  Web users tab, so users are added without running the server. SmartLink
  sign-in and the radio list go through `wfweb.exe --smartlink-login` /
  `--smartlink-radios` (no window, password on stdin).
- **Radios tab.** One list (`m_cfg.radios`, changed only by `editRadio` / the
  Web users grid, saved at once by `radiosChanged`); the station's amplifier
  address and tuner port are set once and ticked per radio. The Status column
  comes from `usableOrder`'s reasons and, while the server runs, from
  `radios` in `GET /api/v1/radio/info`.
- **Flags model.** Fields live in `QSettings("wfweb", "launcher")` and become
  CLI flags on every start (`LaunchConfig::toArguments`). The server never
  persists CLI overrides, so its own settings are untouched.
- **Stop = `q` on stdin.** The keyboard thread (`src/keyboard.cpp`) reads
  stdin even on a pipe; `q` runs the full teardown. Closing stdin does *not*
  quit; `kill()` skips teardown. The launcher writes `q`, waits 10 s, then kills.
- **Log via the `-l` file, not stdout.** stdout is block-buffered on a pipe;
  the log file is flushed per line (`messageHandler`, `src/main.cpp`), format
  `yyyy-MM-dd hh:mm:ss.zzz LVL category: msg`. stdout/stderr go to the null
  device. `LogParser::classify` matches exact server strings — if you reword a
  listening / serial / LAN log line, update the parser and `tests/launcher_test.cpp`.
- **--on-demand:** `LogParser` classifies the server's "On-demand: ..." lines
  (`RigOnDemand`, `RigReleased`, `RigReconnecting`) and `onStatus` treats a LAN
  rig with `lanConnected` false as not connected (its caps stay loaded).
- **Up via REST.** A bind failure does not exit the server, so readiness is
  `GET /api/v1/radio/info` on `webPort+1` (HTTPS mode) or `webPort` (plain
  HTTP fallback); whichever answers fixes the browser scheme.
- **Windows only, under `#ifdef Q_OS_WIN`:** `CREATE_NO_WINDOW` for the child
  and a Job Object with kill-on-close, so the server dies with the launcher.
- **Port conflicts** (`launcher/src/portowner.cpp`): the refusal dialog names the
  process listening on the web port (`GetExtendedTcpTable`, image name, command
  line read from its PEB) and offers to stop it only when it is `wfweb.exe`,
  with a warning for `--lan` instances. Never automatic, never for other programs.
- Built by `build.bat` and the Windows CI job only; the pure helpers are
  tested on Linux CI through `tests/test_cpp_units.py`. Dialog-showing paths
  must run inside the event loop (`--start` is deferred with a 0 ms timer).

## Workflow Rules

### 1. Plan First
- Enter plan mode for ANY non-trivial task (3+ steps or architectural decisions)
- If something goes sideways, STOP and re-plan immediately
- Write detailed specs upfront to reduce ambiguity

### 2. Subagent Strategy
- Use subagents liberally to keep main context window clean
- Offload research, exploration, and parallel analysis to subagents
- One task per subagent for focused execution

### 3. Self-Improvement Loop
- After ANY correction from the user: update `tasks/lessons.md` with the pattern
- Write rules for yourself that prevent the same mistake

### 4. Verification Before Done
- Never mark a task complete without proving it works
- Run the build to verify changes compile
- Ask: "Would a staff engineer approve this?"

### 5. Demand Elegance (Balanced)
- For non-trivial changes: pause and ask "is there a more elegant way?"
- Skip this for simple, obvious fixes - don't over-engineer

### 6. Autonomous Bug Fixing
- When given a bug report: just fix it. Don't ask for hand-holding
- Point at logs, errors, failing tests - then resolve them

---

## Core Principles
- **Simplicity First**: Make every change as simple as possible. Impact minimal code
- **No Laziness**: Find root causes. No temporary fixes. Senior developer standards

---

## Release Process
- When bumping the version, always update the CHANGELOG before committing
- Add a new section at the top of the CHANGELOG with the version and date
- Summarize commits since the last release into user-facing categories
- Check existing tags (`git tag -l`) to find the next available version number
- The version is set in `include/wfweb_version.h` (look for `#define WFWEB_VERSION "X.Y.Z"`).
  It moved out of `wfweb.pro` so Make's header-dependency tracking rebuilds every
  object that bakes in the version string (see the v0.7.1 reporter-version bug).
