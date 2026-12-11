# FlexWeb next batch (aether-look branch)

Status: all items below are implemented in build 56 (dev-aether-look).

The previous 15-item batch shipped in 1.0.55.

Digital modes and FM get a clean receive path: JS8, FT8 / FT4, FreeDV RADE,
and FM / NFM.

1. USB always. The JS8 and FT8 panels switch to USB only when the mode is
   already known at open (`currentMode !== 'USB'`); after a page reload that
   restores an open panel the mode is not known yet and the switch is skipped.
   Enforce USB once the mode arrives and whenever it changes while the panel /
   mode is on (JS8 and FT8 are USB on every band).
   RADE / FreeDV follow the SSB convention instead (freedv.org/getting-started:
   "On bands below 10 MHz, LSB is used for FreeDV. On 10MHz and above, USB is
   used."): LSB below 10 MHz, USB from 10 MHz up, re-checked on band changes.
   Restore the previous mode when RADE is turned off.
2. Receive DSP off while JS8, FT8 / FT4 or RADE is on: NB, NR, ANF, NNR, APF,
   WNB, and on a Flex any TNF inside the passband; plus a receive filter wide
   enough for the mode (about 3 kHz). Remember each setting when the mode starts
   and put it back when it ends (saveVfoSnapshot / restoreVfoSnapshot pattern;
   the handoff between panels must not restore in between).
   - Classic FreeDV (700D / 700E / 1600): same treatment (user confirmed).
3. FM and NFM (and DFM on a Flex): the same noise filters off while the slice
   is in FM, put back when it leaves FM. NNR currently counts FM as a voice
   mode (flexCommander::nnrModeOk) - take FM, NFM and DFM out of it. Only the
   filter settings change here, not the mode or the receive filter width.
3b. Speech processor (PROC) off in FM, NFM (DFM on a Flex) and FreeDV RADE
   and every classic FreeDV mode (700D, 700E, 1600; user confirmed): remember PROC on/off
   and its level when the mode starts, turn it off, put it back when the mode
   ends. Same remember/restore pattern as the noise filters.
4. Scope that behaves like AetherSDR's panadapter (SpectrumWidget mouse handlers):
   - Drag an empty part of the spectrum or waterfall: pan the view (the
     panadapter's centre moves, the VFO stays); click / double-click tunes.
   - Drag inside the passband: drag the VFO (the marker follows the pointer).
   - Drag a filter edge (about 8 px grab zone): move that edge alone -> filter
     low / high cut (`filt <slice> lo hi`), any width, either side.
   - Drag the frequency scale: zoom the span (bandwidth) around the pointer.
   - Wheel: tune by the step. A VFO pushed off-screen scrolls the view.
   Needs a free-pan scope on the Flex (today the scope is CENTER mode and the
   panadapter is re-centred on every tune: recenterPan), a draggable passband
   with both edges, and touch versions of the same gestures for phones.
   Keep the current behaviour for CLASSIC / non-Flex rigs, and FUNC > DRAG.
5. From the user's recording (FlexWeb_…3755kHz_LSB.mp4, 2026-10-21) - fixed in
   the tree, ship with this batch:
   - Recording files were still named wfweb_<call>_…; now FlexWeb_<call>_….
   - The video sidebar (1.0.55) is removed again at the user's request: the
     recording is the header and a full-width scope, as before.
6. Update RADE. FlexWeb's RADE (submodule resources/radae_nopy) is at 712f2f6
   (2026-03-18). The project moved to github.com/freedv/rade_c (the old repo
   now only holds a redirect); rade_c HEAD c8a3dc1 (2026-10-07) is 89 commits
   newer and contains ours. Relevant for V1 (what FreeDV uses on air):
   a2d77e8 "V1 rx: enable phase renormalization to prevent long-run drift",
   plus Windows/macOS build fixes and API clean-ups (RadeAPIUse.md: removed
   functions - adapt radeprocessor.cpp / wfweb.pro). Keep RADE V1: V2 is a
   development waveform, "on-air use is not recommended" (rade_c README).
   Point the submodule at freedv/rade_c, rebuild, run the FreeDV/RADE tests
   (freedv-test skill) and the EOO callsign round trip.
   codec2 (classic 700D/700E/1600): 1.2.0 is the latest release; Windows CI
   builds drowe67/codec2 master, macOS uses Homebrew, Ubuntu 24.04 /
   Debian 13 ship 1.2, Debian 12 ships 1.0 (distro package) - fine for 700D/
   700E/1600, nothing to do.
7. RF2K-S tuner indicator (done in the tree, ships with this batch): green
   TUNER AUTO / MANUAL, amber TUNING, red TUNER BYPASS / OFF - applet header
   chip and amp panel tile (ampTunerState in index.html).

# Following batch

Status: items 1-8 implemented for build 57.

1. RF2K-S OPERATE indicator styled like the tuner chip (user, 2026-10-21):
   in the applet header (`ae-amp-head`, index.html ~6590) the OPERATE /
   STANDBY / OFFLINE text becomes a filled chip in the `.ae-tuner-chip`
   shape - green OPERATE, amber STANDBY, red OFFLINE - so the two sit as a
   matching pair. Check the amp panel's OPERATE button / state uses the same
   colours.
2. MUTE button (user, 2026-10-21): one tap mutes the receive audio in the
   browser, a second tap brings back the previous VOL level. Today the only
   way is dragging VOL to 0 (setRxVolume, index.html ~9207). Keep the mute
   separate from rxVolume (don't save 0 to wfRxVolume), show it on the
   rxVolIndicator ("MUTED"), and light the button red while muted. Recorder
   and the CW / FT8 / JS8 decoders keep running (they tap before
   audioGainNode). Place it beside VOL only (GAIN panel and AUDIO / TX
   overlay, wherever the VOL slider is) - user confirmed, no extra button
   elsewhere.
3. Tuning STEP setting (user, 2026-10-21): today the wheel (scope and
   frequency display, scopeWheel / freqDisplay wheel) and the arrow keys
   always use tuneStep = 1000 and tuneUp/tuneDown round to a whole kHz.
   Add a STEP control like AetherSDR / SmartSDR: 10, 50, 100, 500 Hz,
   1, 5, 10 kHz, saved in localStorage (wfTuneStep). The wheel and Up/Down
   keys tune by it and snap to a multiple of it (not to a kHz).
   Shift/Ctrl stays the fast step (10x the step, at least 10 kHz). Show the
   step near the frequency (tap to cycle) and in FUNC; the aeScope wheel
   uses it too.
4. Click-to-tune lands on the nearest 1 kHz (user, 2026-10-21): a click on
   the spectrum / waterfall now rounds to 100 Hz (scopeFreqAt ~10791,
   ~10879, aeScope click ~10984), so clicking beside a signal ends up a
   couple of hundred Hz off. Round clicks (all drag styles, CLASSIC and
   AETHER) to the nearest 1 kHz. Dragging (VFO drag, pan, filter edges)
   keeps its fine resolution.
5. PTT latching like AetherSDR's MOX (user, 2026-10-21): latching already
   exists as FUNC > PTT: HOLD / LATCH (pttLatchMode, wfPttMode, 5 min safety
   release) but defaults to HOLD, so the user didn't find it. Make LATCH the
   default with the AetherSDR look on a Flex (a saved wfPttMode choice still
   wins), keep the 5 min safety release, keep the spacebar as hold-to-talk,
   and show the latched state clearly on the PTT button (red, "TX" / "MOX")
   so a tap-on is obvious.
6. S-meter out of step with the synced scope (user, 2026-10-21) - fixed in
   the tree: the 'update' push of each S-meter reading bypassed scope sync
   while the periodic 'meters' message was delayed by the audio delay, so
   the meter flipped between the live and the delayed value. Both now go
   through syncedSMeter() (scopeSyncDefer). Verify on the radio: meter,
   scope and audio move together; SYNC SCOPE OFF makes all three live.
7. Scope labelled off-frequency (user, 2026-10-21, screenshots): VFO on
   14.225 with an empty passband, the audio heard came from a signal drawn
   at ~14.1885 (36.5 kHz off on a 100 kHz span); a drag of the scope fixed
   it. The server labels the FFT from its own panCenterMHz, set when it
   sends a move; the radio does not echo every move, so after a burst of
   moves the radio can sit elsewhere with nothing to say so. Fix in the
   tree: sendPanCenter() re-sends the settled centre 400 ms after the last
   move, and a reported centre that differs from ours is logged
   ("Flex: pan centre ... reported, scope had ..."). Verify on the radio;
   if it recurs, the log line tells which side was wrong.
8. SSTV (user approved the mockup, 2026-10-21). Browser-side like FT8 / JS8,
   both builds (resources/web-shared/sstv*.mjs), no server component.
   - Panel: SSTV button in the bottom bar next to FT8; replaces the scope
     like the FT8 / JS8 panels (closeOtherModes peer, saveVfoSnapshot /
     restoreVfoSnapshot), clean receive path (noise tools off, 3 kHz
     filter). Sideband follows the band, NOT always USB (user, 2026-10-21):
     LSB below 10 MHz, USB from 10 MHz (same rule as FreeDV).
   - Band picker with the calling frequencies (user's list): 3.845 LSB,
     7.171 LSB (7.170 - 7.171), 14.230 USB (main calling frequency),
     21.340 USB, 28.680 USB.
   - RX: FM demod of the 1200-2300 Hz tone (Hilbert / quadrature
     frequency estimate at 12 kHz), VIS detection (AUTO) or a fixed mode,
     sync tracking per line, slant correction (fit of the sync pulses,
     sound-card clock error), picture drawn line by line with progress.
     Modes: Robot 36 / 72, Martin M1 / M2, Scottie S1 / S2 / DX,
     PD 90 / 120.
   - Tuning strip: narrow waterfall with 1200 sync, 1500 black, 2300 white
     markers; SIGNAL tile with lock, SNR, frequency offset.
   - Gallery: finished pictures as thumbnails (IndexedDB, per browser),
     tap to view, save (PNG with time / freq / mode in the name), delete.
   - TX: pick an image, crop / scale to the mode, text overlay (callsign,
     grid, short message), mode choice, VIS + picture synthesis
     (continuous phase), SEND with time on air, through streamDigiAudio and
     the TX lock like FT8; STOP aborts.
   - Recorder: sstvView() in recorder.js shows the picture building up.
   - Phone: controls stack under the picture.
   - Tests: node round trip encode -> decode for every mode, with noise,
     a frequency offset and a 0.1 % clock error; decode of real off-air
     recordings if available.

# Next batch

Status: items 1-6 implemented for build 59.

1. Off-screen VFO indicator like AetherSDR (user, 2026-10-21, screenshot:
   VFO 7.185 LSB, scope panned to 7.456-7.556). When the VFO (and its
   passband) is outside the scope, show a marker at that edge of the
   spectrum: an arrow pointing left / right with "A 7.185.000 LSB" (and the
   distance, e.g. "-321 kHz"), in the slice colour. Click / tap it to bring
   the scope back to the VFO (panCenter = VFO, Flex free pan; a recentre on
   other rigs). Also for VFO B / split TX when shown. Both looks (Aether and
   CLASSIC); hidden while the VFO is on screen. Recorder video shows it too
   (it draws the scope canvases, so draw it on the spectrum canvas overlay).
2. Keep the scope visible with the SSTV panel open (user, 2026-10-21).
   Today body.sstv-open hides #spectrumCanvas / #waterfallCanvas and the
   panel fills #scopeArea. Instead: the spectrum + waterfall stay on top
   (about 35 % of the scope area, the scope's normal clicks / drags / passband
   still work, so you can see and click SSTV signals near 14.230), the SSTV
   panel sits under it. Phone: a short spectrum strip over the panel. The
   recorder's SSTV view gets the scope strip as well. FT8 / JS8 keep their
   full-panel layout (user confirmed).
3. NNR off while transmitting (user, 2026-10-21): flexCommander::handleRxAudio
   runs nnrFilter on the radio's audio stream regardless of TX, so the
   ON-AIR TX LISTEN (radio monitor) goes through the noise-reduction model.
   Bypass NNR while `transmitting` (pass the audio through unchanged, keep
   the filter's state so RX resumes cleanly: reset() on unkey), and report
   NR GAIN as inactive during TX. Test: test_nnr with xmit 1 -> samples pass
   unchanged.
4. Mic streams all the time (user, 2026-10-21, Task Manager: 1.1 Mbit/s up
   with the mic on, not transmitting). The capture worklet sends every mic
   frame as raw 48 kHz 16-bit PCM (768 kbit/s + WebSocket/TLS overhead)
   whenever the mic is enabled (index.html micWorkletNode.port.onmessage ->
   sendTxAudio), and the server passes it on toward the radio
   (onWsBinaryMessage -> TX converter / DAX, or the RADE / FreeDV encoder
   when FreeDV is on). Send mic frames only while this browser is keying or
   about to: from the PTT press (before setPTT true, so nothing is clipped)
   until the release drain ends (pttReleaseTimer), while latched, and while
   intercom TALK is on. The mic VU / LVL row stays local (micVuFeed), so it
   keeps working with nothing sent. Check: FreeDV / RADE TX start, packet,
   FT8 / JS8 (their own tagged stream, unaffected), TX LISTEN OPERATOR,
   the USB pre-TX buffer (100 ms) still fills before the device starts.
5. Opus for the mic too (user, 2026-10-21): with AUDIO > QUALITY OPUS, the
   browser also encodes TX mic audio with WebCodecs AudioEncoder (Opus,
   48 kHz mono, ~32 kbit/s, 20 ms frames) and sends a new frame type; the
   server decodes it with libopus (already linked for the receive Opus
   path) back to 16-bit PCM and feeds the same TX path as 0x03 (TX lock,
   modem-tag rule, intercom forwarding, FreeDV / RADE encoder, packet
   gating all unchanged). FT8 / JS8 / SSTV / packet / TUNE modem audio stay
   PCM (data modes must not go through a speech codec). Browsers without
   AudioEncoder fall back to PCM. Check the start-of-TX latency and the
   USB pre-TX buffer, and that the ON-AIR / OPERATOR listeners still hear it.
6. RF-KIT (RF2K-S) amp panel: bring FlexWeb up to the AetherSDR rfkit-tune
   branch (user, 2026-10-21; reference ve3nsv/AetherSDR@rfkit-tune 6392afe:
   src/core/RfkitProtocol.*, src/core/RfkitConnection.*, src/gui/RfkitApplet.*,
   docs/architecture/rfkit-amplifier-design.md). FlexWeb already has the
   port from before that branch (src/rfkitprotocol.cpp, src/rfkitconnection.cpp,
   webServer::configureRfkit, FUNC > AMP panel + RF-POWER applet, tuner and
   OPERATE chips). Already as asked: the server is the only client (the browser
   never talks to the amp), 250 ms poll, one request in flight, 4 s timeout,
   64 KiB body cap, OPERATE / STANDBY, antennas 1-4, status text, error +
   reset, FWD 0-1600 W, SWR, TUNER indicator. Amp: 10.0.0.25:8080 (--rfkit).
   To do:
   a. Tune (modified restServer.py only). Port TuneApi / classifyTuneProbe /
      startTune: after connecting, probe PUT /tuner {} (2xx or 400 =
      supported; 404 / 405 / 501 = not; anything else unknown, asked again up
      to 3 times per connection). startTune sends PUT /tuner
      {"tuner_mode":"START"} only when supported and the last tuner readback
      is AUTO or MANUAL (refused while OFF, BYPASS, already tuning, unread).
      The reply is not state: re-read /tuner and /data. Publish tuneApi to the
      page; the TUNE button is hidden unless supported, enabled only in AUTO /
      MANUAL, disables itself on click until the next status (one start per
      click), reads TUNING only from the amp's readback
      (AUTO_TUNING_FROM_AUTO = tuning). The panel never keys the radio: the
      amp tunes only while a tune carrier is on the air, so show "key TUNE
      first" while the radio is not transmitting. Port the protocol tests
      (tests/rfkitprotocol_test.cpp) and a probe test against a mock amp
      answering 400 / 405.
   b. Reflected power 0-200 W bar (the server already sends `ref`), SWR on the
      amp's 1 / 1.5 / 2 / 3 / 5 / inf scale, orange from 1.5:1 and red from
      2:1 (reflected uses the same ratios converted to watts from forward);
      REF and SWR held at baseline below 1 W forward; unset fields "-", never
      0. Error as a banner across the panel, not only a tile.
   c. Web gating: operate / standby, tune, antenna select and error reset are
      refused by the server (not just hidden) unless the request comes from a
      signed-in named user (web login) and no other browser holds the TX lock
      (pttClient); the page shows why ("TX: <user>" / "sign in"). The
      read-only status stays visible to everyone. With web login off (no
      named users) the amp panel is read-only (user, 2026-10-21): the
      controls are disabled with "create a web user to control the amp"
      and the server refuses the commands.

# Batch after build 59

Status: implemented for build 60.

1. RF-KIT to AetherSDR rfkit-tune 94b0496 (user's hand-off
   rfkit-tune-handoff.md, verified on the RF2K-S, firmware G200C267; user's
   decisions 2026-10-22).
   a. Port RfkitProtocol from 94b0496: "OFF" parses as Off; TunerPill /
      tunerPillLabel / tunerPillInUse; protocol test. Server publishes the
      pill (label + in-use) with the amp status.
   b. Tuner badge (status only): TUNER ON (AUTO and AUTO_TUNING*), TUNER
      MANUAL (green); TUNER MANUAL BYPASS (MANUAL with setup BYPASS), TUNER
      BYPASS, TUNER OFF (red); "TUNER -" neutral. Replaces TUNER AUTO /
      MANUAL / TUNING wording.
   c. Header: [amp name, shortened with "..." and full name on hover] [tuner
      badge] [CONNECTED badge]. Badges are status only (not clickable). The
      OPERATE / STANDBY state moves to the OPERATE button.
   d. Sidebar gets the controls: row 1 OPERATE (green OPERATE / amber
      STANDBY), TUNE, RESET at equal widths; row 2 ANT 1-4 and EXT (EXT an
      indicator, never switched). Same gating as now (signed-in user, no
      other TX lock, read-only without web users). FUNC > AMP panel uses the
      same two rows.
   e. TUNE: shown only when the probe found support; lit (blue) when ready -
      tuner mode AUTO or MANUAL (MANUAL BYPASS included), idle, not locked;
      dark otherwise; amber while /tuner reports AUTO_TUNING*. No result
      flash: a failed tune is not reported by the amp. "Key TUNE first" hint
      stays while the radio is not keyed.
   f. RESET: red when the amp reports an error, green when clear. Error =
      non-empty trimmed /data status OR non-empty /operational-interface
      error (the manual's eight messages; any non-empty status counts).
      Banner shows that text. One click, no confirmation; POST /error/reset
      only while red. Works during TX; the amp ends in STANDBY.
   g. Antennas stay ANT 1-4 (the amp's names are not in the API).
   Dropped from the earlier plan: tapping the STANDBY badge, a green / red
   flash after a tune, showing "Adjustment ok" (not in the API), antenna
   names.

# Next batch (after build 62)

From here on builds go by their GitHub Actions run number.

Next build (2026-11-03): item 61 done. The 2 s "no answer" is per request
(no bytes on the one in flight); the request still runs to its 15 s, and
that timeout now takes the link OFFLINE (noanswer) at once - it used to take
three of them (45 s and more). A wake with no answer still does not drop the
link (item 46). Tested by test_amp_silence_shown_early_offline_at_timeout.
Actions #98 failed that test: a request aborted at the 15 s timeout gets a
zero-byte downloadProgress from Qt, which was counted as "answering again"
just before the failure was judged, so the old three-strike rule applied.
Only new bytes count now (checked against a stub amp: OFFLINE at 15 s; the
unfixed build stayed connected through repeated 15 s failures).
Item 66b done (both branches): /data every 0.75 s in receive (was 1.5 s),
once in five TX polls (was never), and next after OPERATE dropping to
STANDBY by itself or FWD collapsing while keyed; the page renders a fault
change at once. Measured on a stub: a fault on the air is read in ~130 ms,
in receive within 0.75 s. test_amp_fault_shows_fast_in_tx_and_rx.
Item 64's CLASSIC fix (the side panels / PANELS key hidden) applies here too.
59 (NR2) and 60 (RN2) wait for their sources: this session cannot reach
AetherSDR / WDSP / Xiph on GitHub.

Next wizard-look build (2026-11-03): items 62, 63, 64, 65, 66a and 67 done.
62a / 65 are one mechanism: the top bar sheds text by levels until it fits
(CPU word, logo text, clock seconds, REC / LOG as icons, AUDIO word, user
name as an icon, full-screen key, radio name, CPU chip, logo, and on a phone
the gear and DISCONNECT - both in FUNC, which the menu key opens there);
keys and names in the side column take a short form ("RF-KIT AMP", "STBY",
"P.AMP +32") before a smaller font. Checked at 360, 390, 1000, 1100, 1320
and 1920 px: nothing past the edge, no ellipsis. 62b: the phone's AMP
readout moved left of the dB labels. 62c: phone meter 96 px, compact
geometry (arc lower, pivot under it, the S beside the arc end). 63: TUNE
left of MOX / PTT; the wizard bar now drops band keys when it must ("BAND:"
opens them all). 64: CLASSIC hides #applets / #slicePills / #aeZoom /
#aeDrawerBtn (the PANELS key leaked too); LOOK shows the three to choose
from. 66b (alarm latency) is server work, done on aether-look and merged.

Next build (2026-10-29): items 48-55 done, with these differences from the
plan. 51 / 52a: flexCommander's thread stays the radio's command link
(moving the TCP / SmartLink TLS socket to another thread was the larger
risk); what made it wait moved off it instead - NNR and the RX audio
conversion run on a "FlexRxDsp" thread (52b, c), the UDP loop takes at
most 64 packets per turn (52d), FFT / meter decoding stays (light). 54b's
stall line ("the radio thread could not run for N ms") shows whether that
thread still ever waits. 53a: PTT and TUNE go straight to flexCommander
(webServer::flexTx -> txRequest); every other Flex command leaves the
cachingQueue as soon as it is added (setDrainImmediate) instead of one per
70 ms tick. 53b-d: one lane each for PTT and TUNE, latest wins, one
command in flight (1 s cap), a key-up older than 300 ms dropped, unkey
always sent. 54a: logged for PTT / TUNE ("sent to the radio N ms after the
server got it", a warning over 50 ms); 54c: "Web: PTT / TUNE on|off from
<who>". 55: the page's TUNE is cleared when the radio link drops; the
QIODevice warning: own idle timer instead of setTransferTimeout (believed
to be the source - check the next timed-out amp request). 48: grace
[Amplifier] IdleGraceSecs, else the --on-demand time, else 30 s; the amp
is not contacted at all until the first browser. 49: offlineReason
refused / noanswer / noroute / notrfkit, logged once per change. 50: the
amp's 4xx reason and the class's own refusals (no tune API, tuner busy,
antenna out of range) to the sending browser as a notice.
Not covered by a CI test: the NNR overload pass-through, the stall line,
the stale-press drop (the mock answers at once).
That build is Actions #86 (tests failed: test_aether_scope - the pan's 50 ms
re-centre timer did not check free pan, exposed now that commands leave the
queue at once; fixed in the next). User's test of #86: every TUNE the server
received keyed and unkeyed within ~130 ms, no drops, NNR overload passed
through for ~200 ms a few times; but "a couple of times I couldn't unkey
TUNE": those presses never reached the server (TUNE stayed on 6-7 s). The
bottom bar and the applets were rebuilt for every amp reading while
transmitting, so a press and its release landed on different buttons and
no click happened. Fixed: the bar is rebuilt only when its keys change
(readings written in place); TUNE acts on the press (pointerdown), like PTT.

Next build (2026-10-29): items 46 and 47 done. 46 as extended (e-h);
not covered by a CI test: the backoff and the slow-answer pause (the stub
answers at once except the delayed wake). 47: Flex / SmartLink messages,
certificate CN (new certificates), REST page + realm + doc link (fork's
master), debug.html, WebSocket server name, ADIF header + PROGRAMID:7
FlexWeb, WSJT-X id, rigctld model, --help prose (command names stay
wfweb). Not changed: the Icom LAN client name suffix "-wfweb" (the radio
takes a short name; "-FlexWeb" would fill it - left as is).

Next build (2026-10-28): items 44 and 45 done. 44: amp messages carry
`keyed` (the radio's TX state), the page's pk is the over's maximum, kept
after unkey, reset at the next key-up; FWD / REF ballistics unchanged.
45: TxPollMs default 25 ms, [Amplifier] RxPollMs / TxPollMs, per-over log
line "RF-KIT: over N s, M /power reads = R/s (asked every T ms)", painter
on requestAnimationFrame while the bars move.

Next build (2026-10-28): items 42 and 43 are done. 42: the empty PUT
/tuner wakes the amp when a signed-in admin / operator (or anyone, login
off) connects, repeats every [Amplifier] KeepAwakeSecs (default 60, 0 =
wake only) while one is on; the connect-time probe is gone (the wake reply
sets TUNE support); chip shows AMP WAKING until the reply. 43: the antenna
list is read whole every 3 s (no /antennas/active parser yet). To check on
the amp: CPU (top) and rf-kit-gui.log while transmitting, FWD on voice
peaks against the amp's display.
That build is Actions #83. Checked by the user (2026-10-28): wake at sign-in
and TUNE support from the wake reply (server log), no amp errors through
TUNE and voice TX; amp main.py CPU ~14.1 % in receive (same as with
FlexWeb stopped) and ~14.8 % while transmitting; "meter is much more
responsive". The amp went to sleep on its own timer after the last user
left. Items 42 and 43 are confirmed on the user's amp.

Build 75 = Actions #82 (2026-10-28): item 41 (request access) is done, opt-in:
--allow-requests / [Web] AllowRequests=true / the launcher's "Request
access" box. Roles admin / operator / listener / suspended (users from
before roles are admins). FUNC > USERS (admins) and the launcher's Web
users tab approve, reject, change roles; the people chip shows a count.
ntfy: --ntfy-topic / [Notify] NtfyTopic (NtfyServer, default ntfy.sh).
Lookup: ISED's amateur_delim.zip, fetched weekly into the data folder;
its column order is taken from the file's header line, else the order
other tools use - not yet checked against the live file. HamQTH / QRZ
from [Lookup] HamQthUser / HamQthPassword / QrzUser / QrzPassword (no
launcher fields yet). Not done: email (SMTP), the approval mail to the
applicant. Station rules text: [Web] StationRules (a default otherwise).

Build 74 = Actions #81, cancelled; in #82 (2026-10-28): item 40 (listen & tune guests) is done:
--guest-tune / [Web] GuestTune=true / the launcher's "Guests may also
tune" box, with --guest-view. Not done from 40a: RIT (no command yet) and
FT8 / JS8 spotting to PSK Reporter (setDigiActive stays refused: spots go
out under the station's callsign; decoding in the browser still works).
Packet RX enable is allowed; packet TX is not.

Build 73 = Actions #80 (2026-10-28): items 38 (memory names) and 39 (Reporter callsign
while synced) are done. 39 is not covered by a test against the live
Reporter server (field names follow AetherSDR's FreeDvClient).

Build 72 (2026-10-27): items 36 (3 s pk) and 37 (FreeDV line placement)
are done; 36's rfkit-tune-pr part is not.

Build 71 (2026-10-27): the RADE EOO demod patch (34c root cause) and item
35 (RF2K-S ballistics) are done.

Build 70 (2026-10-27): item 34 a, b, c done. Item 6 (RADE from
freedv/rade_c c8a3dc1, with the V1 phase renormalisation) was already done
in build 63. 34c: our decoder reads the off-air freedv-gui EOO (VK5KVA in
FDV_offair.wav) at any level, so the user's missing callsigns were not a
decoder incompatibility; the new log lines will tell whether those stations'
EOOs arrived. Root cause found by the macOS CI run of that test: rade_c's
rade_ofdm_demod_eoo() writes 120 of the 180 EOO values (the rest is stack
garbage, huge on Windows / macOS) and uses a data symbol as the second
pilot - patches/rade_c-eoo-demod.patch, applied by CI and build.bat.
Also fixed: RECONNECT after DISCONNECT (30) was under
#powerOffOverlay.

Build 69 (2026-10-27): items 32 (RF2K-S peak hold) and 33 (narrow
window: sidebar / drawer) are done.

Build 68 (2026-10-27): items 27, 28, 29, 30, 31, 22's terminal names and
the FT-991A split are done (the split needs the user's test on the radio).

Build 67 (2026-10-27): 26h and 26i are done (TUNE no longer timed as a
key-up; RX stays muted through TX unless MON is on).

Build 66 (2026-10-27): item 26 (a-g) is done - TX / RX switching. The
Flex reports the interlock as {type:'onAir'}; the page's send() starts the
RX gate on any setPTT true (MOX, FT8, JS8, SSTV, packet) and TUNE, and
returns to RX on setPTT false / TUNE off.

Build 65 (2026-10-27): items 3 (FT-991A), 19c, 19d, 19f, 24 and 25 are
done. 19c needed nothing new: the off-screen VFO tab and click-to-tune to
the nearest 1 kHz already worked on every radio with a scope. 19f: the page
already shows controls by the rig file's commands; Flex-only controls
appear only with the Flex's flexDsp report, and a radio without a spectrum
says so. Still open from 19: a, b, e (with item 4).
FT-991A notes for the user's test: CAT rate (menu 031) is found by the
probe; the EX menu numbers differ from the FT-710's so FlexWeb sends none
(set the USB / DATA audio menus on the radio); split (FT2 / FT3) is not
mapped yet.

Build 64 (2026-10-27): items 7, 22 and 23 are done. Item 7 is measured in
the page (arrival times of audio, scope frames and meter readings on the
same WebSocket) rather than stamped by the server; the SDR / Kiwi sources
will feed the same estimator. 22's terminal status page names are not done.

Build 63 (2026-10-27, "quick wins"): items 1, 2, 9, 10, 11, 12, 13, 14,
16, 17 and 18 are done. Still open: 3, 4, 5, 6, 7, 8, 15, 19, 20, 21.
Not done from those items: 17's per-feature CPU shares (NNR, Opus) and the
terminal status page; 18c (the optional FFT S-meter) - only if 18b is not
enough on the radio; 18b's dBFS-only fallback (the FLEX-6400 reports dBm).

1. TUNE PWR slider in the TX applet (user, 2026-10-22): today it is only in
   the PROC... overlay (renderProcOverlay opt('TUNE PWR', 'tunePower')). Add a
   "TUNE" gain row under PWR / MIC / LVL / MON in #aeTxRows (0-100 %,
   flexDsp key tunePower, same slider style, orange like PWR), and in the
   classic GAIN panel's TX rows. Only when flexDsp.tunePower is known.
2. Guest view-only button on the login page (user chose option b,
   2026-10-22): "View only (no password)". Off by default; turned on by a
   server setting (settings file [Web] GuestView=true, a --guest-view flag,
   and a launcher checkbox). A guest gets a session like a user's, shown as
   "guest" in the top bar, and sees everything (scope, meters, audio,
   decoders) but every command that changes the radio, the amp or server
   settings is refused by the server (allow-list of read-only commands in
   handleCommand: audio on/off, codec, scope view settings, decoder panels'
   local actions), never holds the TX lock, cannot TALK on the intercom, and
   its controls are greyed with "View only". Guest sessions end when the
   setting is turned off; the lockout / rate limit applies to the guest
   button as to logins. No per-user view-only role (option a not wanted).
3. Yaesu FT-991A (user, 2026-10-22; user has the radio and will test).
   USB: CP210x dual COM (Enhanced = CAT, Standard) + USB audio codec. New
   rigs/FT-991A.rig adapted from FT-710.rig for yaesuCommander: MD codes
   (1 LSB, 2 USB, 3 CW-U, 4 FM, 5 AM, 6 RTTY-L, 7 CW-L, 8 DATA-L, 9 RTTY-U,
   A DATA-FM, B FM-N, C DATA-U, D AM-N, E C4FM), bands HF / 6 m / 2 m /
   70 cm, RM meter scales, filters / widths, default CAT baud, no CAT scope.
   Setup must point at the Enhanced COM port (say so in the launcher and
   the docs). Tests against a mock FT-991A CAT (tests/mock_serial_radio.py
   pattern) for frequency / mode / PTT / meters; then the user's radio.
4. RTL-SDR scope (user, 2026-10-22; has a dongle and an SDR T/R switch
   keyed from the radio, so the dongle is protected during TX). For radios
   without a CAT scope (FT-991A first; also older Icoms, TS-590SG).
   - Two inputs, one pipeline after the IQ:
     * built-in (default): the server opens the dongle with librtlsdr
       (the RTL-SDR Blog fork: V4 R828D + HF upconverter, works with plain
       dongles too). Windows needs the WinUSB driver once (Zadig), as for
       rtl_tcp.
     * remote rtl_tcp host:port (dongle on another machine, e.g. a Pi):
       "RTL0" header (tuner type, gain count), 5-byte commands (freq, sample
       rate, gain mode / gain index, ppm, direct sampling, AGC, bias-T),
       interleaved u8 IQ.
   - Every RTL2832U tuner: R820T / R820T2, R828D (V4), E4000, FC0012 /
     FC0013, FC2580; gain steps from the tuner's own table (reported by
     rtl_tcp / librtlsdr). HF: direct sampling (Q branch) below ~24 MHz on
     V3-style dongles, the V4's upconverter on a V4. Bias-T option.
   - Gain: AUTO (the highest gain that does not overload: watch the share of
     samples at 0 / 255 and back off on a strong signal) or a manual step.
   - Display: FFT server-side (window, average, dB) fed as scopeData through
     the existing scope path (like the Flex FFT), with the same noise-floor
     tracking that keeps the floor just above the bottom of the scope on any
     band / gain; the scope's level / range controls still apply. Spectrum,
     waterfall, passband, click / drag tuning, recordings, scope sync all
     unchanged.
   - Tuning follows the VFO with the Flex-style free pan (moves only near the
     edge); offset tune against the DC spike; span up to ~2 MHz (2.048 /
     2.4 MSPS), decimated for narrower spans; ppm correction (zero on WWV).
   - Timing: the dongle path adds ~20-60 ms; SYNC SCOPE already delays the
     scope to the audio, SYNC TRIM covers the rest. Hold the last frame while
     the radio transmits (server knows at once); protection is the user's
     switch.
   - Scope source selector: radio (CAT) / SDR / none; settings in the
     launcher (device or host:port, gain, ppm, bias-T, HF mode).
   - Build the input as a "scope source" interface so item 5 plugs in.
   - User's setup (2026-11-05): RTL-SDR Blog V4, plugged into the Windows
     server PC - so the built-in librtlsdr path first (rtl-sdr-blog fork,
     built in the Windows CI job, libusb from vcpkg; WinUSB via Zadig once,
     said in the launcher and the docs). HF on the V4 is its built-in
     upconverter, switched by the fork below ~28.8 MHz - no direct-sampling
     setting needed for it. rtl_tcp remains the second input.
5. Airspy and SDRplay as scope sources (user, 2026-10-22), after item 4 on
   the same interface:
   - Local: SoapySDR (Boost licence) with its device modules - Airspy R2 /
     Mini (libairspy), Airspy HF+ (libairspyhf), SDRplay RSP1A / RSPdx /
     RSPduo (SoapySDRPlay3 over the SDRplay API v3, which is closed source:
     the user installs SDRplay's API; FlexWeb cannot bundle it). Also picks
     up HackRF, LimeSDR, and RTL again through one path.
   - Remote: SpyServer client (Airspy / Airspy HF+ / RTL on another machine,
     compressed FFT or IQ); SoapyRemote as the generic alternative.
   - Their 12-14 bit ADCs give far more range than an RTL; higher sample
     rates (up to 6-10 MSPS) are decimated to the span to keep CPU modest;
     gain models differ per device (LNA / mixer / IF gains, Airspy
     "linearity / sensitivity" presets, SDRplay IFGR / LNA state) - map them
     to AUTO + manual.
   - Windows build: SoapySDR + modules via vcpkg or the PothosSDR binaries;
     the hardest part of this item. Testing needs the user's devices.
6. KiwiSDR as a scope source (user, 2026-10-22; Kiwi on the home LAN).
   On the item-4 scope-source interface. The server connects as a
   waterfall-only Kiwi client (WebSocket ws://host:8073/<ts>/W/F; SET auth
   [password], SET zoom / start, SET maxdb / mindb, SET wf_speed, SET
   wf_comp=0), receives the Kiwi's own 1024-bin waterfall lines and feeds
   them through the existing scope path with the same noise-floor placement.
   No IQ, ~20-30 KB/s, near-zero CPU. Follows the VFO (start / zoom); spans
   snap to the Kiwi's zoom steps (30 MHz / 2^z: ~1.9 MHz, 940, 470, 235,
   117, 59 kHz...). HF only (0-30 MHz): on 6 m / 2 m / 70 cm fall back to
   the RTL-SDR or no scope. Uses one Kiwi channel; a refusal (all channels
   busy, wrong password) shows in the scope status. Hold the display while
   transmitting. Expected latency ~100-300 ms on the LAN (not measured):
   item 7 lines it up with the audio.
7. Automatic scope / S-meter / audio sync (user, 2026-10-22). Server stamps
   audio packets and scope frames on arrival and subtracts the known
   pipeline delays (dongle buffer, FFT averaging, sound-card buffer) for a
   baseline; then measures the remaining offset by cross-correlating the
   radio audio's loudness envelope with the scope's power inside the RX
   passband (and the S-meter readings with the audio) over 10-20 s at
   ~100 Hz, updating only on a clear peak (real signal, not noise). Applies
   it as the scope-sync trim automatically ("Sync: auto -85 ms" shown),
   keeps the last good value, SYNC TRIM overrides. For the SDR / Kiwi
   sources and for the Flex's own scope and S-meter.
8. SDR scope status readout: source, tuner / device, sample rate, gain,
   overload, server CPU share and network rate of the scope source, in the
   scope bar / FUNC.
9. SSTV band buttons + editable frequencies (user, 2026-10-22: the band
   drop-down beside CLOSE looks like a status label and was not found).
   - Replace #sstvBandSel with a row of band buttons in the SSTV panel's top
     bar (80 / 40 / 20 / 15 / 10 by default, plus any the user adds), the
     current band lit, its frequency and sideband in the tooltip and under
     the label on wider screens; a click tunes there (sideband by band as
     now).
   - Editable list: add / change / remove entries (band label, frequency,
     optional sideband override), e.g. 7.170 instead of 7.171, or 6 m / 2 m
     for the FT-991A. Stored on the server (settings file [SSTV]
     Frequencies, pushed in rigInfo like the CW macros) so every browser
     sees the same list; RESET restores the defaults.
   - Phone: the buttons wrap / scroll horizontally in the panel header.
10. SSTV templates (user, 2026-10-22): CQ / Reply / 73 picture templates
    with QSSTV-style fields - %m my call, %l locator, %f / %n my name,
    %c their call, %o their name, %r RSV report (595 best), %t time,
    %d date, %x / %y / %z comments - filled at send time; %m / %l from the
    station settings, %c from the last received FSK ID (or typed), %r typed
    with RSV steps. Pick a template per send; templates editable (text,
    position, size, colour) and kept on the server with the SSTV settings.
    Reply / QSL layout from the user's decode (2026-10-22, KE5RS / KF0YCR):
    a header bar with boxes ("TNX" | "<their call> . <RSV>" | "73"), the
    picture received from them as an inset on the left (proof of copy; a
    field like %i = the selected / last gallery picture, cropped to fit),
    and a text column on the right: "QSL", their call, their locator,
    "RSV 595", a large "73". Built-in templates: CQ (own picture + "CQ de
    %m %l"), Reply/QSL (as above), 73.
11. SSTV FSK ID (MMSSTV / QSSTV / PySSTV format: 1900 Hz = 1, 2100 Hz = 0,
    22 ms per bit, 6-bit characters (ASCII - 0x20), framed 0x20 0x2A ...
    0x01) after the picture: decode it (gallery entry and the RX status get
    the sender's call, %c filled), and send ours after every picture
    (option, on by default). Tests: encode / decode round trip and a PySSTV
    add_fskid_text WAV.
12. SSTV SNR fix (user's screenshot showed "SNR -157 dB"): the estimate uses
    2500-2800 Hz as the noise reference, which a 2.7 kHz receive filter
    removes. Measure the noise inside the passband instead (e.g. the bins
    between the picture tones / a low percentile of 1100-2300 Hz over time,
    or the sync-pulse tone's spread), clamp to a sensible range, and show
    "-" when it cannot be estimated.
13. SSTV: noise on the last lines of a picture (user's Scottie S1 from K3DCR,
    14.230, 2026-10-22: the bottom rows are streaked). Analog SSTV has no
    end marker - the mode's line count (from the VIS) ends the picture - so
    find which of these it is: the sender stopped / faded before the last
    lines; the FSK ID or the next transmission landing in the final line;
    or our timing of the last line(s) (sync search window / fit at the end).
    Fix: stop at the last line found with a sync and signal, leave lines
    with no signal blank (black) instead of noise, trim a trailing FSK ID.
    Ask the user for a REC recording of a picture that shows it.
14. SSTV "Receiving" banner (user, 2026-10-22: a picture arrived while a
    saved one was open full size and seemed not to decode). While the
    gallery viewer (#sstvView) is open and a new picture starts, show a
    banner across the viewer - "Receiving Robot 36... line 12 / 240" with a
    small live thumbnail - updating with progress; a tap closes the viewer
    and shows the live picture. When the picture completes, the banner
    reads "New picture received - tap to view". The viewer is not closed
    automatically.
15. LOW PRIORITY - NetLogger NETS panel (user, 2026-10-22). Reference:
    netlogger-mcp 0.2.0 (github.com/qso-graph/netlogger-mcp, GPL-3.0, KI7MT),
    an MCP wrapper over NetLogger's public XML Data Service API 1.3
    (https://www.netlogger.org/api/<Routine>.php: GetActiveNets,
    GetCheckins ServerName+NetName, GetPastNets, GetPastNetCheckins
    +NetID; no key). FlexWeb's server is the only client: limits per minute
    GetActiveNets 1 / GetCheckins 3 / GetPastNets 1 / GetPastNetCheckins
    10, checked before sending; cache 60 s / 20 s / 60 s / 1 h; on HTTP 429
    stop all calls >= 60 s (Retry-After honoured, max 1 h); 15 s timeout;
    body cap; strict XML parsing; User-Agent "FlexWeb/<ver> (<callsign>;
    +https://github.com/ve3nsv/FlexWeb)"; >7 days of past nets needs a name
    filter. Page: active nets (filter band / mode / name; tap to tune, mode,
    FM offset / tone when the text gives them), "net on this frequency"
    banner with the live check-in list and the pointer (station being
    worked), own call highlighted when logged; past nets browser; optional
    logbook entry for a net check-in. Read-only: NetLogger has no check-in
    submission through this service.
16. RF-KIT to AetherSDR rfkit-tune-pr 934dcd6 (2026-10-24, the user's
    latest: one commit, same source as rfkit-tune 1199ed3; supersedes the
    v2 hand-off 53e95571; build 62 has 94b0496). Changes from v2, which
    win over a-h below: ATU MAN BYP / ATU BYP / ATU OFF neutral, not red
    (only NO TUNE is red); the ATU indicator leads the ATU line; RESET
    only while an error shows and asks for confirmation; OPERATE / TUNE /
    RESET equal width.
    Re-port RfkitProtocol / RfkitConnection / protocol test, then:
    a. Badge wording KPA1500-style "ATU" (replaces TUNER ON / MANUAL ...):
       ATU IN (AUTO, AUTO_TUNING*; green), ATU MAN (MANUAL + CL / LC;
       green), ATU MAN BYP (MANUAL + BYPASS; neutral), ATU BYP (BYPASS;
       neutral), ATU OFF (OFF; neutral), ATU NO TUNE (AUTO or MANUAL with
       setup NOT TUNED; red), "ATU -" neutral. BYPASS / OFF win over NOT TUNED; a tune in
       progress stays ATU IN. Info line "ATU <mode> <setup> L .. C ..".
    b. TUNE allowed in AUTO and MANUAL incl. MANUAL+BYPASS and NOT TUNED;
       not in BYPASS / OFF.
    c. Drive hint: outline TUNE in blue while /power forward is 4-39 W (the
       manual's tune drive range, 7.2); tooltip says 10 W or more is
       recommended below 10 W. Hint only, TUNE stays clickable.
    d. Fault banner "Error: <text>" = /data status plus the interface error
       when different; the plain STATUS tile goes. RESET enabled (red) only
       while a fault shows, disabled otherwise, with a confirmation.
    e. Connection fixes: commands ahead of queued polls but in the order
       issued (two antenna clicks arrive in order); a 10 s total deadline per
       request besides the 4 s inactivity timeout; a transfer broken after
       the headers is a transport failure (4xx / 5xx still are not).
    f. OPERATE disabled and "-" until /operate-mode has answered. A STANDBY
       can appear by itself (the amp's sleep timer).
    g. Antennas the amp does not list or that are disabled on this band are
       shown dimmed, not hidden (enabled antennas vary per band). EXT stays
       read-only (port 1-16 when reported).
    h. Keep from the manual for tooltips / help: "Not Tuned!" blocks TX with
       the tuner in line and no stored tuning (STANDBY, AUTO, carrier, Tune);
       the eight error messages and their causes; Reset leaves STANDBY.
    The user confirmed the ATU wording on 2026-10-23 (replaces TUNER ON).
17. Server CPU on the page (user, 2026-10-23). The server measures, every
    2 s: FlexWeb's own process CPU (Linux / macOS getrusage or
    /proc/self/stat, Windows GetProcessTimes; as % of one core and of the
    whole machine) and the machine's total CPU (Linux /proc/stat, macOS
    host_statistics, Windows GetSystemTimes), plus memory in use. Sent as
    {type:'serverLoad'}; the page shows a small chip in the top bar
    ("CPU 12%", amber above 70 %, red above 90 %) with a tooltip: FlexWeb vs
    whole machine, cores, memory; and, where cheap to count, the heavy parts
    (NNR, Opus encode, SDR scope once item 4 exists). Optional: hide the
    chip (FUNC). Easy.
18. S-meter still lags (user, 2026-10-23; medium). Measured from the user's
    recording (3.755 LSB): the spectrum is ~170 ms behind the recorded audio
    and the meter another ~130-200 ms behind the spectrum, ~330 ms in all.
    Two causes:
    a. Recording only: recorder.js records RX audio as it arrives, but the
       canvases it copies are delayed by scope sync (jitter buffer + output
       latency). Fix: delay the recorded audio by the same scope-sync delay,
       so the video matches what was heard.
    b. Real meter lag (~150 ms on the page): the Flex LEVEL meter's own
       averaging and rate, the server's 100 ms meter flush hold, and the
       200 ms periodic 'meters' message that re-sends the cached S value.
       Fix the AetherSDR way (user chose this, 2026-10-23; SMeterWidget,
       MainWindow_ReceiveSync): send each LEVEL reading at once (no flush
       hold), stop re-sending a stale cached sMeter, apply it through the
       same scope-sync delay as the spectrum / waterfall, and animate the
       needle / bar locally - attack ~45 ms, release ~180 ms, redrawn every
       frame; peak marker falls 0.5 dB per 50 ms, reset every 10 s. The
       radio's LEVEL stays the only source (dBFS-only radios: relative,
       marked uncalibrated).
    c. Optional, only if b is not enough on the radio: a fast S-meter from
       the panadapter FFT power in the passband, calibrated continuously to
       LEVEL (FUNC > METER > FAST). AetherSDR does not do this.
    Item 7 (auto sync check) measures the result.
19. CAT control / AetherSDR-style panadapter for all radio models (user,
    2026-10-23; hard, large). Today 16 isFlexRig gates in index.html keep
    the Aether scope (drag / free pan, off-screen VFO tab, filter-edge drag),
    NNR and some labels to the Flex. Replace them with per-rig capabilities:
    a. Icom scope: drag pans by retuning in centre mode or moves fixed edges
       (CI-V 27 1E) in fixed mode; zoom maps to the span list; recenter
       policy as AetherSDR recenter-policy.md.
    b. Filter-edge drag maps to filter width / PBT / IF shift where the rig
       has them (Kenwood, Yaesu SH/IS commands).
    c. Off-screen VFO tab and click-to-tune nearest 1 kHz on every rig.
    d. NNR moved from flexCommander into the generic webServer RX audio
       path, so every radio gets it.
    e. Radios without a scope (FT-991A etc.) use the SDR scope sources
       (items 3-5, RTL / Airspy / SDRplay / KiwiSDR) with the same UI.
    f. Controls shown per capability, from the rig files (as AetherSDR
       icom-capability-profiles.md / radio-capabilities-map.md).
    Test on the virtual rig and the user's FT-991A; Icom needs a tester.
20. All amplifiers AetherSDR supports (user, 2026-10-23; medium each).
    Port like RF-KIT (protocol + connection classes, server-side gating
    ampControlAllowed, status-only badges, OPERATE / TUNE / RESET, antenna
    row, FUNC > AMP), one --amp flag per type:
    - Acom 600S (AcomConnection / AcomProtocol)
    - Elecraft KPA500 (+ fault history, maintenance), KAT500 tuner,
      KPA1500, KXPA100
    - SPE Expert 1.3K / 1.5K / 2K, new and legacy protocol (LCD scheduler)
    - FlexRadio PowerGenius XL (PGXL) and TunerGenius XL (TGXL)
    - Vkamp
    - LP-100A wattmeter (meter only)
    Source: AetherSDR src/core/*Connection / *Protocol and
    docs/architecture/*-design.md. Unit tests per protocol and a stub amp
    per type, as tests/test_rfkit.py. Order by what users own (the user
    has the RF2K-S, already done).
21. Radio picker with hand-off for clubs (user, 2026-10-27; replaces the
    first draft; medium-hard). A RADIOS page on the club ("hub") FlexWeb
    lists every radio the club can use; picking one hands the user to the
    FlexWeb that should run it.
    a. Who runs a radio:
       - The radio already has a FlexWeb running at its site (registered
         with the hub, see b): hand off - open that server's page (same
         sign-in, see d). The hub never connects to that radio itself.
       - No FlexWeb at the radio and the hub can reach it (Flex over
         SmartLink or LAN, Icom LAN rigs over the network): the hub connects
         and runs it. The hub is then busy: every other radio that would
         need the hub shows "Hub busy - in use on <radio> by <user>" until
         the hub releases it (last user leaves + idle timeout, or the
         operator presses RELEASE; never while transmitting).
       - USB / serial radios (FT-991A, Icom USB, Kenwood ...) can only be
         run by a FlexWeb on the computer they are plugged into; listed when
         that server is registered, else not at all.
    b. Finding radios:
       - FlexWeb servers register with the hub (hub URL + club key in their
         settings): heartbeat every 30 s with server URL, radio model,
         serial / name, frequency, mode, signed-in users, TX holder,
         capabilities. Missing 3 heartbeats = offline.
       - Flex radios the hub can reach: SmartLink account list
         (--smartlink-radios path) and LAN discovery (UDP 4992). Matched to
         registered servers by radio serial; SmartLink's client list
         (gui_client_programs) also shows "FlexWeb" when one is connected.
       - Icom LAN rigs: entered by the admin (address, port, user).
    c. The page: one card per radio, Flex and non-Flex alike - model, name /
       callsign of the station, location, online / offline, frequency and
       mode, users and who has TX, "runs on <its server>" or "hub can run
       it". Capability badges from items 3, 4-6 and 19: CAT, SCOPE (built-in
       panadapter) or SDR SCOPE (RTL / Airspy / SDRplay / Kiwi feeding the
       panadapter), AMP, TX allowed for you. Buttons: OPEN (hand off), RUN
       HERE (hub hosts it; greyed when the hub is busy), VIEW (guest, item 2).
    d. Accounts across servers: sign in once on the hub; the hand-off passes
       a short-lived token signed with the club key, which the radio's
       server exchanges for its own session. Per-radio permission (view /
       RX / TX) set on the hub; each radio's own server can still refuse.
       Usage log on the hub: who used which radio, when, TX time (for the
       station licensee).
    e. Later, optional: the hub starts a separate FlexWeb process per radio
       it runs (own port), so it is not limited to one; booking of time
       slots.
    Depends on 19 (CAT / panadapter for all radios) for the non-Flex cards
    to be useful, and on 2 (guest view-only).
22. Who is connected (user, 2026-10-27; easy). The server pushes
    {type:'clients'} whenever a browser connects, signs in or leaves: one
    entry per browser with its user name (or "guest", or the address when
    login is off), whether it has audio on, holds TX or is talking. The
    page shows a small chip in the top bar ("3" with a people icon; hidden
    when this browser is alone), and a tap lists them: "tom (you)", "amy -
    TX", "2 guests". Guests see the count and the named users but not other
    guests' addresses. Also on the terminal status page (names instead of
    just the browser count).
23. Guests hear the transmitting operator (user, 2026-10-27; easy). Today a
    guest hears nothing while someone transmits: TX LISTEN is set by the
    page's setTxListen, which guests may not send, and the server's default
    for a browser that never sent it is OFF. Fix: a guest starts on
    OPERATOR (the operator's microphone straight through) at its own LISTEN
    VOL, like a signed-in user's default; guests may send setTxListen with
    OPERATOR or OFF (added to guestAllowed / GUEST_CMDS) but not ON-AIR,
    which switches the radio's monitor on. LISTEN VOL and DIGI LISTEN stay
    local to the guest's browser.
24. Fine step for Left / Right (user, 2026-10-27; easy). Today Left / Right
    tune a fixed 50 Hz (HZ_STEP), while Up / Down follow STEP and
    Shift + Up / Down the fast step. Give Left / Right their own FINE STEP
    setting (10 / 50 / 100 / 500 Hz, default 50), shown with the STEP pill
    (e.g. "STEP 1k / 50") and under FUNC > STEP, kept per browser like STEP.
    The on-screen fine-tune arrows use it too.
25. No sync delay while the user is acting (user, 2026-10-27; easy-medium).
    Scope sync holds the spectrum, waterfall and S meter back by the audio
    delay (200-400 ms), so dragging the scope, tuning (knob, wheel, keys,
    click-to-tune), changing band / mode / filter / span or zoom answered
    that much later than with audio off. Fix: any such input from this
    browser flushes the scope-sync and meter queues and shows them live;
    sync stays off until 1.5 s after the last input, then eases back in
    (the existing slew, ~50 ms per second, so the waterfall never jumps).
    While live, the scope is ahead of the audio by the audio delay - the
    trade the user chose. Inputs that do not change what the radio
    receives (volume, mute, panels) leave sync alone. The audio delay itself
    stays (it is the jitter buffer that stops dropouts).
    Switchable (user, 2026-10-27): FUNC > AUDIO > LIVE TUNING ON (default) /
    OFF, per browser (localStorage), next to SYNC SCOPE and SYNC TRIM; OFF =
    today's behaviour (always in sync). SYNC SCOPE OFF still turns sync off
    altogether, as in wfweb / AetherSDR.
26. TX / RX switching delays and the MOX blip (user, 2026-10-27; medium).
    Seen on the FLEX-6400 + RF2K-S, 3.578 USB JS8 (video
    FlexWeb_VE3NSV_20261027_181956_3578kHz_USB.mp4) and the server log
    (radio on the air 47-127 ms after xmit 1). Seven parts:
    a. TUNE: toggleTuneCarrier does not call flushAudio, so 200-400 ms of
       buffered RX audio keeps playing after TUNE starts. Flush there too.
    b. MOX release: releasePTT waits a fixed 300 ms before setPTT false.
       Wait only for the mic audio actually still in flight (what was sent
       minus what the radio has played), then unkey.
    c. RX after TX: the jitter buffer refills to its full target before RX
       audio is heard again. On TX -> RX flush and fast-start with a short
       fade-in.
    d. MOX blip: on PTT press the page flushes, but the radio keeps
       streaming RX audio until it is on the air (47-127 ms), and that
       slice plays alone as a blip. Server tells the page when the
       interlock reports TRANSMITTING (and when it drops); the page mutes
       RX audio from the PTT press until then and through the TX.
    e. Held mic audio: flexCommander holds DAX TX audio until on the air,
       then sends it at once. One press held 336 ms for a 100 ms key-up
       (mic started before xmit 1), leaving the voice ~1/3 s behind for the
       whole over and risking a cut tail at unkey. Keep only the last
       key-up's worth (drop older held packets).
    f. JS8 trailing silence: js8.mjs synthesize() returns a full slot, so
       the last frame of every TX carries ~2 s of silence (Normal 15 s slot,
       signal ends 13.1 s; Fast / JS8 40 ~2 s; Slow ~4.4 s), plus the 200 ms
       wait in streamDigiAudio's finish(), before setPTT false and the
       panel's return to RX. Trim the silence after the last frame's final
       symbol (keep the gaps between frames, they hold slot alignment).
       JS8Call unkeys right after the last tone.
    g. Jitter buffer growth: the deliberate flush on PTT / TUNE / digital TX
       is counted as an underrun ("[Audio] underrun #15: 61 ms gap, buffer
       132 -> 135 ms"), so the target creeps up a little every over. Do not
       count a flush (or the TX gap after it) as an underrun.
    Follow-up after build 66 (user's log and screen recording, 15:21-15:23):
    h. Key-up time polluted by TUNE: TUNE (and anything else that keys the
       radio without our xmit 1) logged "on the air 3190 / 5510 / 6635 /
       9211 ms after xmit 1" - timed from the last MOX. Those readings go
       into keyDelayMs (capped 2000), which drives txTailMs (MOX release up
       to 500 ms) and the FT8 / JS8 TX lead (up to 1.5 s early). Time only
       a key-up we asked for (txRequested), once, then invalidate the timer.
    i. Blip still there, smaller and later: RX audio cuts at the press,
       then ~150-300 ms later a 50-100 ms burst of RX, then silence. The
       Flex's RX audio stream runs behind its interlock, so a few RX packets
       still arrive after TRANSMITTING. Keep RX silent through the whole TX
       when MON is off (the stream carries only zeros then); with MON on,
       open 250 ms after on-air. End the gate on unkey, on onAir false and
       on the rig's own return to RX (TX timeout).
27. Panel buttons toggle (user, 2026-10-27; easy). The AUDIO button in the
    TX applet (desktop layout) opens FUNC > AUDIO / TX, but clicking it
    again does nothing - only the panel's exit button closes it. Make it a
    toggle: open when closed, close (back to the default view) when that
    panel is already open; the exit button keeps working. Every tab /
    button that opens a panel behaves alike (user: "other tabs also").
    Already toggle: MODE..., FUNC, the gain tile, MEMORIES. To change:
    AUDIO, PROC..., NNR..., EQ, RX DSP, ANT, BAND, AMP, SPAN and the
    frequency entry - one helper, togglePanel(name), used by all of them.
    Show the button lit while its panel is open.
28. CLICK TO START needs several clicks (user, 2026-10-27; easy). The
    splash (#startupOverlay, index.html ~2428) is drawn before ten
    synchronous scripts (rig-transport.js ... cw-keyer.js, ~3171-3181) and
    the main inline script; the click listener is attached at the very end
    (~16189). Over the WAN each script is a round trip, so clicks in the
    first seconds hit a button with no listener and are lost. Fix: the
    button reads "LOADING..." (dimmed) until the main script runs, then
    "CLICK TO START"; an inline onclick records an early click and the
    start handler runs it as soon as it is attached (the click gives the
    page user activation, so the AudioContext may still start). One click
    always works.
29. Launcher shows the rig connected after --on-demand released it (user,
    2026-10-27; easy). LogParser only knows "Loading Rig: ..." (RigModel);
    nothing classifies "On-demand: no browser for N s, releasing the rig"
    or "On-demand: browser connected, connecting to the rig", so the
    launcher keeps the radio shown as connected until restart. Add both
    lines to LogParser::classify (new events, e.g. RigReleased /
    RigReconnecting) and show "Released - waiting for a browser" / the
    radio again in the main window; tests in tests/launcher_test.cpp. Note
    for the user: any open FlexWeb tab holds the rig, even one on the
    CLICK TO START splash (the WebSocket connects before the click).
30. DISCONNECT button in the browser (user, 2026-10-27; easy-medium).
    Today the only way off is closing the tab, and the only "Disconnect
    LAN" button (#lanConnBtn, disconnectLan) sits on the "Radio is powered
    off" screen. Add DISCONNECT to the top bar (next to the people / CPU
    chips) and FUNC:
    - This browser: stop RX audio and the mic, unkey if it holds TX, close
      the WebSocket and show a "Disconnected - RECONNECT" screen (no
      automatic reconnect while it is shown). The tab then no longer holds
      the radio for --on-demand.
    - Last browser on the server: also release the radio at once
      (disconnectLan) instead of after the --on-demand idle time, so the
      Flex is free for SmartSDR / another client right away. Ask first
      when other browsers are connected ("2 others are on - disconnect only
      this browser?"); never release the radio from under them.
    - Guests get the same button (it only affects their own session).
    - RECONNECT reopens the WebSocket; with --on-demand that reconnects the
      radio as today.
31. Movable divider between spectrum and waterfall (user, 2026-10-27;
    easy-medium). Today the split is fixed: #spectrumCanvas 35 % / waterfall
    65 % in CSS (index.html ~478-495, #spanEdgeLeft/Right at top: 35 %)
    and resizeCanvases() (~10887, spectH = availH * 0.35, also used with
    the CW bar). Add a drag bar on the line between them (a few px tall,
    row-resize cursor, a grip mark; touch too): drag sets the spectrum
    share, clamped 15-80 %, kept per browser (localStorage wfSpecSplit);
    double-click resets to 35 %. One variable drives the CSS (a --spec-split
    custom property), resizeCanvases and the span-edge labels, and the CW
    bar case keeps working. As AetherSDR's panadapter / waterfall splitter.
    Also under FUNC > SPAN as a tile (SPLIT 25 / 35 / 50 / 65 %) for
    keyboard-only use.
32. RF2K-S forward power peak marker (user, 2026-10-27; easy). The FWD
    bar in the AMP applet (aeRenderAmp, index.html ~7181) and in FUNC > AMP
    (ampBar, ~7867) shows only the latest reading, so on SSB it jumps
    around and the peaks are hard to read. Add a peak marker like the
    S-meter's: a thin bright tick at the highest FWD seen, held ~1.5 s,
    then falling smoothly (about 400 W/s) toward the current reading;
    cleared at unkey (FWD back under 1 W). Show the peak in the value too
    ("620 W  pk 980"). Page-only: the peak is kept from each {type:'amp'}
    update (the server polls the amp every kPollIntervalMs), and the
    marker is drawn on its own element so it can fall between updates
    without rebuilding the applet. Same marker on REF.
33. Sidebar disappears when the browser is shrunk (user, 2026-10-27;
    medium). The desktop layout (slice strip + 320 px applet sidebar) only
    applies while AE_DESKTOP_MQ matches: (min-width: 1100px) and
    (min-height: 560px) and landscape (index.html ~6744); below that (a
    narrowed window, a portrait tablet, a short window) the page falls back
    to the classic layout and the RX / TX / EQ / AMP applets are gone.
    Fix, keeping the phone layout (portrait, <= 600 px) as it is:
    - Desktop layout from 700 px wide and 420 px tall, either orientation.
    - Sidebar width follows the window: 320 px from 1280 px, 260 px from
      1000 px (applet rows tighten: smaller fonts / gaps in aether.css).
    - Under 1000 px the sidebar becomes a drawer over the right of the
      scope: a PANELS (&#9776;) button at the right end of the slice strip
      opens / closes it, Escape or a click on the scope closes it, and the
      last state is kept per browser. Same applets, same ids (moved, not
      copied, as today).
    - aeLayout() re-runs on resize (matchMedia listeners), so dragging the
      window edge switches cleanly; resizeCanvases() follows.
34. FreeDV callsign not shown while someone talks (user, 2026-10-27;
    easy). Two causes:
    a. RADE (V1) sends the callsign only in its end-of-over frame (EOO): it
       is decoded when the station unkeys ("Web: RADE decoded callsign:"
       in the log), shown, and cleared 5 s later (radeCallsignClearTimer,
       webserver.cpp ~6563). While that station talks again nothing is
       shown. Keep the last callsign heard on screen - bright for 10 s
       after the decode, then dimmed with its age ("VE3ABC 2m") until a
       different one is decoded or 10 minutes pass; a tap lists the last
       10 heard (callsign, time, SNR). Late joiners get it from the
       server's state on connect.
    b. Classic FreeDV (700D / 700E / 1600) sends the callsign in its text
       channel during the over and the server decodes it
       (FreeDVProcessor::txtRxCallback -> onFreeDVRxCallsign), but only
       logs it and reports it to FreeDV Reporter: it never reaches the
       page, and the page draws #freedvCallsign only for RADE. Send it to
       the page (one {type:'freedvCallsign'} for both modes, replacing
       'radeCallsign') and show it the same way, live during the over.
    The recorder's freedvView reads radeRxCallsign: keep it working.
    c. Not decoded at all (user's log 18:39-18:43, 7.186 MHz, RADEV1): three
       overs synced at SNR 11-23 dB, the reporter sent rx_report with an
       empty callsign each time, and no "RADE: decoded callsign" line ever
       appeared - so the EOO callsign failed, not only its display. Our
       loopback test passes (same encoder and decoder on both sides), so a
       real-world difference is likely: (1) the RADE C code is 89 commits
       behind rade_c, including a2d77e8 "V1 rx: enable phase
       renormalization to prevent long-run drift" - these overs were
       ~30 s, and the EOO comes last, after any drift (do item 6 with
       this); (2) the station may not send a callsign. Add diagnostics:
       log "RADE: end of over seen" when rade_rx flags hasEoo, and "RADE:
       EOO callsign did not decode" when no text follows, so the log says
       which; then test against freedv-gui's own all_radev1.wav and an
       on-air station known to send its call.
35. RF2K-S FWD reads low on voice peaks (user, 2026-10-27; easy). User's
    recording (19:43, 80 m SSB) side by side with the amp's own screen:
    the amp shows 499 / 548 / 503 / 474 W where FlexWeb shows 267 / 270 /
    59 / 60 W at the same moment; FlexWeb's "pk" (565, 568) matches the
    amp. The REST "forward" value is one momentary sample every 250 ms, and
    FlexWeb draws that sample; the amp's display has meter ballistics (fast
    rise, slow fall), so on speech it sits near the peaks. Show FWD (bar
    and number) with the amp's kind of ballistics: rise at once, hold
    ~500 ms, fall ~1000 W/s - so it reads like the amp; REF the same.
    Keep the white "pk" tick (1.5 s hold) on top. FUNC > AMP gets a FWD
    PEAK / RAW choice (per browser, default PEAK).
36. RF2K-S "pk" holds 3 s (user chose option 3, 2026-10-27; easy). The
    user's second recording (20:27, build 71) shows the amp's own screen is
    momentary bar + number with a separate peak (yellow marker and
    "/ 6xx W") held for several seconds; FlexWeb's PEAK (item 35) sits near
    the voice peaks and "pk" matches the amp's peak but lets go after
    1.5 s. Keep PEAK as it is; make the white tick and "pk" the highest
    reading of the last 3 s (AMP_PEAK_HOLD_MS 1500 -> 3000), then glide
    down as now - the same window as the amp and as AetherSDR's
    setWindowPeakEnabled (SmartMtrExtremes::kWindowMediumSec = 3.0 s). REF
    the same. Then carry PEAK to the user's AetherSDR rfkit-tune-pr: only
    RfkitApplet::updateValueLabels' PWR / REF numbers (the gauge's peak
    marker already uses the 3 s window).
37. FreeDV indicator overlaps the scope's top-right controls (user's
    screenshot 20:37, desktop layout, 7.181.5 RADE; easy). #freedvIndicator
    is pinned at right:8px top:8px of #scopeArea with no background; with
    the callsign + age ("K8CHY 2m") it is wider and runs under the VFO
    flag ("A 7.181.500 LSB ANT1") and the -/+ zoom buttons (#aeZoom, also
    top-right): "FO 2.5" sits on "RPT", the flag on the callsign. Fix: on
    the desktop layout put it at the top left of the scope, after MIC ON
    (or under #aeZoom), on a solid tile like the other scope badges, above
    the VFO flag; the flag keeps its place. Narrow windows: let the
    indicator wrap to two lines instead of overlapping.
38. New Flex memory loses its name (user, 2026-10-27; easy). MEMORIES "+"
    (flexMemNew) asks for a name, then a group, and always sends both; with
    the group left blank flexCommander::flexMemoryCommand follows "memory
    create" with "memory set N name=<name> group=" - an empty value, which
    the radio refuses, and with it the whole line, name included (the mock
    accepts it, so test_radio_memories did not see it). Fix: send each field
    as its own "memory set" and skip empty ones on create (a blank group
    is the default); renaming to blank on an existing memory clears it with
    a single 0x7F. Log a refused "memory set" with the radio's code. Mock:
    refuse "key=" with no value as the radio does; test a create with a
    blank group.
39. Callsign from FreeDV Reporter while the over is on (user, 2026-10-27;
    medium). RADE sends the callsign once, in the end-of-over frame, so it
    is missed whenever the end of the over is weak (user's log 20:34-20:40:
    3 of 7 decoded; the misses had SNR -3..+0.5 dB at the EOO). freedv-gui
    has the same limit. But nearly every RADE station also reports to
    qso.freedv.org, and our FreeDVReporter is already connected there and
    ignores what the server pushes (freedvreporter.cpp: "Other events ...
    ignored for now"). Keep a station table from those events (bulk_update
    on connect, new_connection, remove_connection, freq_change, tx_report
    with transmitting + last_tx, rx_report) and, while RADE / FreeDV is
    synced, name the station that reports it is transmitting within
    +-1 kHz of our frequency: shown as "K8CHY?" (dimmed, a question mark:
    from Reporter, not off the air) until the EOO confirms it. Two or more
    candidates: the most recent tx. A decoded EOO always wins. The heard
    list marks which entries came from Reporter. Our own rx_report stays
    as now (only decoded callsigns are reported - Reporter's guesses are
    never reported back as heard).
40. "Listen & tune" guests, radio put back afterwards (user, 2026-10-28;
    medium). Today a guest (--guest-view) is view-only. Add a second guest
    level, chosen in the launcher / [Web] GuestLevel: VIEW ONLY (today) or
    LISTEN & TUNE: the guest may do everything on the receive side and
    nothing that transmits.
    a. Allowed (an allow-list in webServer::guestAllowed / GUEST_CMDS, not a
       deny-list, so a new command is refused until it is classified):
       frequency, VFO, band, mode, filter / width / shift, RIT, scope span /
       centre / ref, RX antenna, preamp / ATT, AGC, NB / NR / ANF / NNR /
       APF / notches, RX EQ, memory recall (not create / rename / delete),
       the receive decoders (FT8 / JS8 / SSTV / CW / packet RX, FreeDV RX).
    b. Refused, whatever the panel: PTT / MOX / TUNE, CW keying, any digital
       TX (FT8, JS8, SSTV, packet, FreeDV / RADE), mic / TALK / intercom,
       TX power, TX antenna, TX EQ / PROC / mic level, the amplifier, ATU,
       split / XIT, power on / off, LAN disconnect, the station callsign,
       reporter, logbook, CW macros, server settings. The page hides or
       greys these for the guest.
    c. Only while no signed-in user is connected: when one is, guests drop
       back to view-only (the signed-in user has the radio).
    d. Put back: when the first tuning guest arrives with no signed-in user
       on, the server snapshots the receive state (frequency, mode, filter,
       band, RX antenna, preamp / ATT, AGC, noise tools, scope span /
       centre); when the last guest leaves, or a signed-in user connects,
       it restores the snapshot (the user finds the radio as they left it).
       The guest sees "Tuning as guest - the radio is put back when you
       leave".
    Flex: a guest's changes go to the same slice; the snapshot is taken from
    flexCommander's state. Tests: guest may tune / cannot key (test_web_login),
    snapshot restored on guest leave and on user arrival (mock radio).
41. Request access / user registration (user, 2026-10-28, chose the
    suggested design; medium-hard; builds on 40).
    a. Sign-in page "Request access" form: callsign (becomes the user name,
       upper-cased, one request per callsign), name, email (optional),
       password (PBKDF2 like today's users, kept with the request), a note,
       and a checkbox agreeing to the station rules (text set by the admin,
       [Web] StationRules). Rate-limited per address; the password is never
       shown to the admin.
    b. Roles: admin (the station owner: today's existing users become admin
       on upgrade), operator (full access), listener (item 40's listen &
       tune), plus the anonymous guest. webauth gains a role per user;
       webServer checks the role where it checks guestAllowed today.
    c. Callsign lookup shown with the request: Canadian calls from ISED's
       public amateur database (name, qualifications Basic / Basic+Honours /
       Advanced / 5 wpm - HF access, address city); others from HamQTH
       (free, needs a HamQTH login in settings) or QRZ XML if the admin has
       a subscription. Lookup only informs the admin; it never approves.
    d. Pending until the admin decides: FUNC > USERS (admin only) and the
       launcher's Web users tab list requests with the lookup; Approve as
       LISTENER (default) / OPERATOR, Reject, and later Promote / Demote /
       Suspend / Remove. Until approved, signing in says "waiting for
       approval" (guest access at most).
    e. Notification to the admin: a badge on the people chip ("1 request")
       for a signed-in admin, and a push via ntfy (admin sets a private
       topic, [Notify] NtfyTopic / server; plain HTTPS POST "VE3ABC requests
       access - ISED: Advanced"), sent on each new request. Optional later:
       email (SMTP) and the approval mail to the applicant.
    f. Approved users start as LISTENER (item 40) until promoted to
       OPERATOR. Operators transmit under the station licence: the admin
       sees each operator's qualification from the lookup when promoting.
    Tests: request / approve / reject / role checks (test_web_login),
    ntfy POST against a local stub, ISED lookup parser on a saved sample.
42. RF2K-S: wake the amp when a user connects and keep it awake while they
    are on (user, 2026-10-28; small-medium). Found with the user's tests:
    the amp's REST server answers while the amp sleeps, and no GET wakes
    it (/info, /data, /power, /operate-mode, /antennas, /tuner,
    /operational-interface all tried); FlexWeb's 250 ms polling lets it
    sleep. What wakes it is PUT /tuner, even the empty {} tune-support
    check FlexWeb sends once per connect (400 "tuner_mode START required",
    no tune). PUT to an unknown path (/wake, 404) does not wake it. The
    API has no sleep state, so the page cannot show SLEEP.
    a. Wake: the empty PUT /tuner (no rest.py change needed). Sent when a
       browser that may transmit (signed-in admin / operator) connects.
       Guests and listeners cannot transmit and do not wake it.
    b. Keep awake: repeat it every 60 s while such a browser is connected
       ([Amplifier] KeepAwakeSecs, 0 = off). When the last one leaves the
       repeats stop and the amp's own sleep timer runs.
    c. The connect-time tune check goes: the wake replies double as it
       (400 / 2xx = TUNE supported, 404 / 405 / 501 = stock amp, which
       answers 405 and stays as today).
    d. The page: the amp chip shows AMP WAKING for the first wake until
       the reply; nothing else changes.
    e. Note in the code: the wake relies on the modified /tuner handler
       waking the amp before it checks the request. Same change wanted in
       AetherSDR rfkit-tune-pr (its connect check also wakes the amp).
    Tested by the user (2026-10-28): the empty PUT /tuner every 60 s kept
    the amp (3 min sleep timer) awake for the whole run; after the loop
    stopped it went to sleep on its own timer.
    Also measured (2026-10-28, user's amp): FlexWeb's 250 ms polling adds
    about 1-2 % of one core to the amp's main.py (13-14.5 % without the
    server, 15-16 % with it) and is not logged (rf-kit-gui.log has no
    request lines), so no slower idle polling is needed for the amp's sake.
    Not FlexWeb: the amp's CAT link to the Flex (USB, Flex6xxx) logs
    timeouts / late replies to rf-kit-gui.log - ~22 KB/min at 38400,
    ~4 KB/min at 19200 (now set on both sides), constant refusals while
    no client holds the radio (no TX slice). The log restarts with the
    amp's program. Left for RF-POWER (CAT reply timeout 0.5 s).
    Ready after a wake: 5 s (the user, 2026-12-05). It matches the wake
    request's own ~5 s answer, which is when the page's AMP WAKING ends, so
    the page already shows the amp ready when it is. RF does not wake it
    (the user, 2026-12-05), so keying while FlexWeb wakes it is refused:
    webServer::ampWakeRefuses on PTT (page, rigctld, YSF), TUNE and packet
    TX while ampWaking_ (the first wake of a session, this radio owning the
    amp) -> {type:'ampRefused', reason:'waking'} to whoever keyed; the page
    says "Amp waking - transmit in a few seconds", drops a PTT latch and
    stops a digital TX, and its PTT key checks ampState.waking first. Tests: mock RF-KIT server counts PUT /tuner - one at
    browser connect, repeats while connected, none after it leaves, none
    for a guest.
43. RF2K-S polling on a receive / transmit schedule (user, 2026-10-28;
    medium; modelled on the PgTG RF-KIT plugin v1.1.6, whose defaults the
    user read out of its DLL: RX one GET per 150 ms, ~5/s, power x3 /
    operate-mode / data x2 / antennas-active / tuner x4 in 14 slots; TX one
    per 15 ms, power x4 + tuner; no tune probe; 15 s timeout). The user
    sees FWD read low on voice peaks (item 35): /power was read 4x a second.
    a. One GET at a time, only when nothing is queued or in flight.
    b. Receive (~3.7 GETs/s, was 12): /tuner and /operate-mode 1/s, /power
       and /data every 1.5 s, the antenna list every 3 s,
       /operational-interface every 10 s.
    c. Transmit: /power 4 of 5, /tuner 1 of 5, one per 50 ms at most (up to
       16 power readings/s). Driven by the radio, not the amp (the API has no
       keyed flag): the rig's TX status, the Flex interlock (another client
       or a TUNE carrier too), and started by this server's PTT / TUNE
       request. Stays fast 3 s after unkey for the peak hold.
    d. Measured on the user's amp before the change: polling cost 1-2 % of
       one core and is not logged (item 42 notes).
    Not for rfkit-tune-pr until it is tested in FlexWeb (user, 2026-10-28).
    Tests: test_rfkit counts GETs on the stub (receive rate, /power during
    TX, no /data during TX, slow again after the hold).
44. RF2K-S "pk" works like the amp's own peak (user, 2026-10-28; easy;
    replaces item 36's 3 s hold). From the user's screen recording on
    Actions #83: FlexWeb's pk now matches the amp's peak within 1 W
    (700 / 701, 711 / 712), but it dropped to 376 when the 3 s hold ran out
    while the amp still showed 712, and FlexWeb clears pk at unkey while the
    amp keeps showing the last over's peak in receive ("0 W / 687 W").
    a. pk = the highest FWD (and REF) of the whole over: it only goes up
       while transmitting, no 3 s fall.
    b. At unkey it stays on screen (the bar goes to 0, pk shows the over's
       peak, e.g. "0 W pk 712") until the next key-up.
    c. The next key-up starts a new over: pk restarts from that over's
       readings.
    d. The FWD / REF bar ballistics (item 35) stay as they are.
    Check against the amp's display on a voice over and after unkey.
45. RF2K-S: shorter transmit poll interval (user, 2026-10-28; easy). Item
    43's transmit schedule asks at most every 50 ms (up to 16 /power reads
    a second); measured on the user's amp it cost under 1 % of one core and
    the peaks matched the amp within 1 W.
    a. Transmit interval 25 ms by default (up to ~32 requests/s, /power 4 of
       5). The amp's server answers one request at a time, so the real rate
       is capped by how fast it replies.
    b. Settings so the user can try values without a build: [Amplifier]
       TxPollMs (10-1000, default 25) and RxPollMs (100-5000, default 250).
    c. The page's ballistics / peak painter runs on a 50 ms timer (20
       frames/s): move it to requestAnimationFrame so faster readings show
       as smoother motion.
    d. A log line (the polling log idea from 2026-10-28, folded in here):
       once per over at unkey the server logs how many /power readings the over got and the rate
       ("RF-KIT: over 6.1 s, 172 /power reads = 28/s"), so the real rate the
       amp sustains is visible.
    Check on the amp: top during a 20-30 s over (was ~14.8 % at 50 ms),
    rf-kit-gui.log growth, and the meter against the amp's display.
46. RF2K-S wake times out on a sleeping amp (user's log on Actions #84,
    2026-10-28; easy). The first wake at sign-in got "transport error on
    /tuner Operation canceled" after 4 s ("wake request got no answer"); the
    keep-awake repeat a minute later was answered. Measured by the user: a
    PUT /tuner {} to the sleeping amp takes 5.1 s to answer (it wakes before
    replying); an awake amp answers at once. Every request has a 4 s transfer
    timeout (kRequestTimeoutMs) and a 10 s deadline.
    a. The wake request gets its own limits: 15 s transfer timeout and
       deadline (PgTG's RF-KIT plugin uses 15 s); ordinary polls keep 4 s.
    b. A timed-out wake does not count toward the 3 consecutive failures
       that drop the connection.
    c. No body read on a cancelled reply (the "QIODevice::read ... device
       not open" warning).
    d. AMP WAKING stays on the chip until the answer (up to the 15 s).
    Effect today: polling is paused while the amp wakes (its server answers
    one request at a time, so it could not answer polls meanwhile anyway),
    and TUNE support stays unknown until the first answered wake.
    Test: the stub amp delays its PUT /tuner {} reply by 5 s; the wake must
    be answered (tuneApi supported, no transport error, still connected).
    Extended (user's logs, 2026-10-29): the amp's web server went OFFLINE
    for minutes and once stayed stuck until the amp was restarted. Its log:
    67 BrokenPipeError since 2026-10-28 15:01 (the first right after a wake
    FlexWeb gave up on at 4 s) - wsgiref answering connections the client
    had closed. FlexWeb's log: twice the server stopped answering right
    after an abandoned wake (11:19:50, 11:34:42), then FlexWeb's /info
    retries every 9 s, each abandoned at 4 s, kept it busy for ~10 min.
    So, instead of a longer limit for the wake only:
    e. Every amp request may take 15 s (transfer timeout; 20 s deadline):
       no request is abandoned while the amp is merely slow.
    f. An answer slower than 1 s pauses polling for as long as it took
       (max 15 s); a failed request pauses it 5 s.
    g. Reconnect backoff 5, 15, 30, then 60 s while the amp stays
       unreachable (was every 5 s + a 4 s timeout).
    h. After the amp reconnects the wake waits 3 s (ordinary polls first).
47. FlexWeb name where item 15 (2026-10-21) missed it (user, 2026-10-28;
    easy). Text the user can see that still says wfweb:
    a. Page errors from the Flex: "The radio refused wfweb as a GUI client",
       "could not give wfweb a receiver (slice)" / "a panadapter"; SmartLink
       "wfweb cannot hole-punch yet" (flexcommander.cpp).
    b. Self-signed certificate CN "wfweb" (new certificates only - an
       existing wfweb-web.crt is kept, so browsers need not re-trust it).
    c. REST port page: "wfweb REST API" title / heading, the link to the
       upstream wfweb REST_API.md (-> this fork's), Basic realm "wfweb";
       debug.html title / heading "wfweb Web"; the WebSocket server name.
    d. ADIF export: "ADIF Export from FlexWeb", <PROGRAMID:7>FlexWeb (and
       PROGRAMVERSION) - shows in QRZ / LoTW imports. Existing logbook
       records unchanged.
    e. Remote log (WSJT-X UDP) client id "FlexWeb" / "FlexWeb - <name>".
    f. rigctld dump_caps model name "FlexWeb".
    g. --help text: describes the program as FlexWeb (the command stays
       wfweb, e.g. "wfweb --smartlink-login", since that is the file name).
    h. Icom LAN client name suffix "-wfweb" -> "-FlexWeb"; servermain's
       "Beginning search from wfweb" log line.
    Unchanged on purpose (item 15's keep list): settings locations
    (HKCU\Software\wfweb, %APPDATA%\wfweb, launcher log name), wfweb.exe /
    wfweb-launcher.exe and the command names in messages, localStorage
    keys, worklet / class ids, "based on wfweb" credit.
    Tests: grep the built strings in test_cpp_units / test_web_login where
    a test already reads them (logbook ADIF header, REST page).
48. RF2K-S: no amp traffic while no browser is connected (user, 2026-10-29;
    small). Today FlexWeb polls the amp ~4 GETs/s around the clock, with or
    without a browser; only the keep-awake stops. That gains nothing: after
    3+ minutes alone the amp is asleep anyway, so a browser that connects
    waits for the ~5 s wake either way. Supersedes item 42's "no slower
    idle polling is needed".
    Found on 2026-10-29 (root cause of the amp's web server and screen
    freezing since 2026-10-28): PgTg, left running on the user's work PC
    after reading its RF-KIT DLL, polled the amp over Tailscale around the
    clock (150 ms RX / 15 ms TX). The amp's REST server (wsgiref inside
    main.py) takes one connection at a time with no idle timeout; requests
    abandoned over the tunnel left it waiting on dead connections (ss on
    the amp: ESTAB with nothing queued, CLOSE-WAIT holding FlexWeb's
    unread GET /info, backlog full, new connects SynSent), so FlexWeb, the
    screen and CAT all stalled - with everything at home closed, and
    through amp reboots. Not FlexWeb's TxPollMs 10 (alone it sustained
    ~74 /power reads/s through 20 min of FT8 overs on 2026-10-28 22:20-
    22:40), not CAT, not the SD card (23 % full, no I/O wait), not CPU
    (main.py 13 % of a core idle). With PgTg closed the amp answers in
    3-17 ms.
    The amp's sleep timer (sleepTimer.py, user's amp): 3-60 min (default
    20, off by default), checked every 10 s; reset by a screen touch / key,
    by PTT seen by the amp, and by the modified PUT /tuner. wake_up() runs
    time.sleep(5) on the GUI main thread - the ~5 s wake, during which the
    screen and REST server answer nothing. KeepAwakeSecs 60 is inside the
    3-minute minimum, so it needs no setting from the amp.
    a. No browser connected (guests included): no requests to the amp at
       all - no polls, no reconnect attempts. The amp state is "idle", not
       offline.
    b. The first browser: connect (GET /info), read everything once, then
       the receive schedule; the wake as today (signed-in users only).
    c. The last browser leaves: stop after the --on-demand grace (30 s
       default), so a page reload does not reconnect.
    d. Log "RF-KIT amplifier: no browser, polling stopped" / "...resumed".
    Tests: test_rfkit - no GETs on the stub while no client is connected,
    /info + polls once one connects, none again after the grace.
49. RF2K-S: say why the amp is unreachable (user, 2026-10-29; small). The
    page shows one "offline" whatever the cause, so on 2026-10-29 CAT, the
    SD card and the polling rate were suspected before PgTg was found. The
    log already tells the cases apart (Actions #85 logs, 2026-10-29):
    a. "Connection refused" -> "amp program not running" (the amp's main.py
       is restarting or stopped; 12:31:28).
    b. Connected but no answer within the 15 s ("Operation canceled") ->
       "amp not answering - another program may be using it" (PgTg held
       the amp's one-at-a-time server; 13:13:03).
    c. No route / host unreachable -> "amp unreachable" (Pi off or off the
       network).
    d. The reason goes in the amp message (ampOffline: refused / busy /
       unreachable) for the panel's chip and tooltip, and in the log line,
       once per change of reason rather than on every retry.
    Tests: test_rfkit - stub closed (refused), stub that accepts and never
    answers (busy), each reported with its reason.
50. RF2K-S: show the amp's refusals on the page (user, 2026-10-29; easy).
    When the amp turns a command down, only the log says so; the button
    just does nothing (2026-10-28 22:26: "PUT /operate-mode refused: 409
    currently disabled"). Same for the tune refusals (not idle / no tune
    API) and the antenna range check.
    a. RfkitConnection reports a refused command (path, HTTP status, the
       amp's reason text) to the web server.
    b. The page shows it briefly next to the amp controls, e.g. "Amp refused
       OPERATE: currently disabled", to the browser that sent the command.
    Tests: test_rfkit - stub answers 409 to PUT /operate-mode; the sending
    client gets the refusal message.

Items 51-55: commands to the radio are never delayed inside FlexWeb (user,
2026-10-29: "I want to ensure all commands are never delayed"; large, one
design). Found with the user's --debug logs on Actions #85, 2026-10-29:
TUNE / PTT unreliable all afternoon while AetherSDR keyed every time (from
work, over the public address or Tailscale). The cause: flexCommander does
everything on one thread - the radio's TCP command link, the UDP streams
(FFT, waterfall, meters, audio) and the RX audio processing, NNR included.
udpReadyRead() loops while datagrams wait and runs NNR (handleRxAudio) on
each audio packet inside the loop; with NNR Premium on a busy PC the loop
barely ends, and the TCP replies and the commands queued for the thread
wait. Measured: 15:57:33.6-15:57:44.5 no radio reply was processed and no
command sent for 11 s while audio kept arriving; the TUNE press went out at
44.533 with 15 queued meter replies. Released backlogs reach the radio as
bursts of contradictory commands ("transmit tune 1/0/1/0/1/0/1" in 1 ms at
15:33:57.979; "tune 1, tune 0, slice set 0 tx=1, xmit 1" in 15 ms at
15:50:37.92) and the radio then drops the client ("client ... disconnected
forced=0", 0.4-0.8 s later) - every "connection to the radio lost" of the
day. With NNR off (15:56:54-15:57:24) every press went out within ms and
keyed cleanly; NNR back on, the 11 s stall. On 2026-10-28 (FT8 fine) NNR was
on Standard; on 2026-10-29 Premium, on a busier server PC. A power cycle of
the radio changed nothing.
AetherSDR (rfkit fork, 34f01c9) for reference: FlexBackend runs the TCP link
on its own "RadioConnection" thread, the UDP streams on "PanadapterStream"
(high QoS) and audio DSP, NNR included, on "AudioEngine" (MainWindow); a
command is posted to RadioConnection (invokeMethod, queued) and written at
once. TX goes through TxCoordinator: each key / unkey carries an operation
fence and a stale one is refused, not sent late (FlexBackend::sendTx,
fence.permitsDispatch); FlexPttWireSession tracks key / unkey against the
radio's replies.
51. Radio command link on its own thread. A connection object that only
    owns the TCP socket to the radio: writes commands, reads replies and
    status, the keepalive ping. Nothing else runs there, so a command goes
    out as soon as it is handed over. flexCommander's state stays where it
    is; the connection hands it parsed lines (queued) and takes commands
    (queued), like AetherSDR's RadioConnection.
52. UDP streams and audio processing off that thread.
    a. A stream thread reads the radio's UDP (FFT, waterfall, meters, RX
       audio) and hands the results on; it never blocks the command link.
    b. An audio thread runs NNR and the RX audio conversion, then sends to
       the browsers.
    c. If NNR cannot keep up (its backlog passes ~200 ms), the audio passes
       through unprocessed until it catches up, logged once per episode
       ("NNR overloaded - audio passed through"), instead of a backlog.
    d. Guard: udpReadyRead() handles at most a bounded number of datagrams
       per call and yields, so no stream can starve anything else.
53. Commands straight to the radio link, transmit fenced.
    a. PTT no longer goes through the cachingQueue (70 ms tick): setPTT and
       every Flex control command go directly to the command link.
    b. TUNE and PTT are sent as on / off, never as a toggle; the page sends
       the state it wants (no flexDsp.tune flip).
    c. Latest wins: a TX command older than ~300 ms when it would be sent
       is dropped and logged, never sent late; key and unkey are not sent
       while the previous one is unanswered, the newest pending state is
       sent when the radio answers (as TxCoordinator / FlexPttWireSession).
    d. Unkey is never dropped.
54. Measured, so "never delayed" is shown by the log.
    a. Every TX / control command logs browser receipt -> written to the
       radio; over 50 ms is a warning with the time.
    b. The command link logs any gap over 200 ms in which it could not run.
    c. Each setPTT / TUNE received from a browser is logged (who, value,
       time) - the logs of 2026-10-29 could not tell a page burst from a
       server backlog.
55. After a reconnect to the radio, the page takes TUNE, PTT and the other
    on / off states from the radio again (a dropped session left the page's
    TUNE inverted: the next press sent "off"). Also: the "QIODevice::read
    ... device not open" warning still logged after an amp request times out
    (Actions #85, 15:09:25) - item 46c missed one path.
Tests: tests/test_flex.py with mock_flex_radio.py - a slow NNR stub (or a
UDP flood) must not delay a TUNE / PTT command beyond 50 ms; bursts of
presses reach the radio as the latest state only; a stale TX command is
dropped; unkey always sent; command-latency log lines present. The page's
TUNE state after a mock radio reconnect matches the radio.
56. Page: live readings never rebuild controls (user, 2026-10-29; small).
    While transmitting, aeTick (every 300 ms) rebuilds the slice pills, both
    applets and (before Actions #87) the bottom bar because ampState - the
    amp's watts - is in its signature; the AMP and FUNC panels, when open,
    are rebuilt on every amp reading (25-40 ms). A click whose press and
    release land on different elements is lost (TUNE would not turn off on
    #86), and the browser spends CPU on it.
    a. aeTick's signature leaves out the live readings (FWD / REF / SWR /
       temperature / volts / amps, meter values); they are written into the
       existing elements in place, like the bottom bar's AMP key on #87.
    b. The AMP and FUNC panels: rebuilt only when their structure changes;
       bars and numbers updated in place.
    c. Every transmit control (TUNE, MOX / PTT, amp OPERATE, amp TUNE) acts
       on the press.
    Check: no rebuild of a panel while transmitting with nothing changed
    but readings (count in a debug counter); clicks on applet buttons during
    a long TUNE always register.
57. NNR never cuts out (user, 2026-10-29; small-medium). On Actions #86
    NNR Premium fell 200 ms behind a few times a minute on the user's
    server PC and the item 52c fallback passed the audio through
    unprocessed for 0.2-0.3 s - audible as the noise coming back. The user
    does not want NNR to drop out.
    a. The RX DSP thread runs at high priority (AetherSDR: its stream and
       audio threads at high QoS), so other programs on the PC do not
       pre-empt it.
    b. Premium falling behind steps down to Standard at once (NNR stays on;
       Standard drains the backlog). Logged ("NNR: Premium too slow on this
       PC, using Standard"); the page shows Standard as the model in use.
    c. Back to Premium after a stable minute (load under ~50 % of real
       time); a quick relapse doubles the wait before the next try.
    d. Pass-through only if Standard cannot keep up either, with a short
       crossfade in and out.
    e. Every 10 s the log gives NNR's load (CPU seconds per second of audio,
       model in use), so the headroom on a PC is visible.
    Tests: a slowed NNR stub steps down to Standard instead of passing
    through; steps back up after the stable period.
58. Transmit presses: safe on touch, unkey never waits (self-review,
    2026-10-29; small).
    a. Acting on the press (#87) let a finger that started a scroll on TUNE
       key the radio. Mouse and pen still act on the press; touch acts on
       the lift, if the finger stayed within 12 px and 1.5 s and the browser
       did not take the touch for a scroll; the keyboard acts on Enter/Space.
       One helper (txPressBind) for TUNE / MOX in the bottom bar and applets
       and amp OPERATE / TUNE.
    b. An unkey no longer waits for the radio to answer the previous TX
       command (up to 1 s): it is sent at once, still in order on the one
       TCP link.
    Built with 56 and 57: 56 a-c as written (aeTick, AMP and FUNC panels
    update readings in place; structure changes still rebuild). 57 as
    written, with these differences: Premium steps down on measured load
    (over 85 % of real time, or over 70 % while 200 ms behind), not on the
    first hiccup; step-up needs load under 35 % on Standard; pass-through
    only past 600 ms behind, the raw audio delayed by NNR's own latency so
    it lines up, crossfaded out and back in after an unheard warm-up; the
    same warm-up and fade when NNR resumes after TX or a non-voice mode.
    The page's NNR line says when Premium was stepped down. Not covered by
    CI (needs a slow NNR): the ladder and pass-through; check in the log
    ("Flex: NNR ... load N % of real time").

59. NR2, spectral noise reduction (user, 2026-10-29; small-medium). WDSP's
    emnr.c (Ephraim-Malah MMSE log-spectral amplitude, Warren Pratt NR0V),
    vendored next to resources/wdsp-nnr under the same licence. Runs on
    flexRxDsp like NNR; any rate; a fraction of NNR Premium's CPU, ~10-20 ms
    delay. Check first: fftw_shim.c covers the FFT calls emnr.c makes
    (real-to-complex / complex-to-real), else extend it.
    Page: NR2 beside NNR as in AetherSDR, one of NNR / NR2 / RN2 at a time,
    its controls where AetherSDR has them. Consider NR2 as a cheaper step
    of the item 57 ladder (after Standard, before pass-through).
    Tests: NR2 on lowers a noise-only stub's level; switching NNR -> NR2 ->
    off leaves no gap or click; the log line gives its load.
    Done (2026-11-05): ported from AetherSDR's SpectralNR (its C++ port of
    emnr.c) rather than emnr.c itself, with its own radix-2 FFT, so no
    fftw_shim change. Delay is one FFT frame, 43 ms at any rate (1024 at
    24 kHz, scaled), not the 10-20 ms first estimated. include/rxnr.h is
    the shared reducer interface (rxDenoiser), settings (rxNrConfig, still
    QSettings "wfweb"/"nnr", new keys nrKind + nr2*) and rxNrChain, which
    switches gap-free: the new reducer warms up unheard, one block is
    crossfaded, off fades into the plain audio, and a reducer switched off
    (TX, CW) is parked and comes back with its noise estimate. flexRxDsp
    and webServer's own flexRxDsp (non-Flex rigs; nnrStage until 1.0.238) both run the chain. Page: the NR overlay
    has NNR / NR2 (one at a time, the lit one turns it off) and AetherSDR's
    NR2 controls; RX applet NNR + NR2 keys. Not yet a step of the item 57
    ladder (NR2 is selected, not fallen back to) - since added (2026-11-05,
    user "Go for all"): Standard that still cannot keep up hands over to
    NR2, crossfaded, NNR retried after the step-up wait; the page says
    "NR2 for now". Tests:
    tests/test_rxnr.py (noise down ~28 dB, speech kept, switching has no
    gap or click, parked reuse), tests/test_flex.py test_nr2.
60. RN2, RNNoise (user, 2026-10-29; small-medium). Xiph RNNoise (BSD), the
    recurrent-network voice denoiser. 48 kHz only, 480-sample (10 ms)
    frames: resample the Flex audio up and back if it is not 48 kHz
    (resampler already in tree); ~10 ms delay; light on CPU. Runs on
    flexRxDsp; same page placement and one-at-a-time rule as 59; same
    load line and tests. Could also be a ladder step for item 57.
61. Amp off shows late (user, 2026-10-29; small). Since item 46 (#85) a
    request is given 15 s of silence before it is abandoned (was 4 s), so
    the PgTg-style slow amp is not dropped early; the cost is that an amp
    switched off or unplugged reads as online, with frozen numbers, for up
    to 15 s before OFFLINE. Keep the 15 s patience for the request, but
    tell the page sooner:
    a. RfkitConnection: silence on the request in flight for 2 s while
       polling (no bytes) -> signal "not answering" (with how long); any
       byte or reply -> answering again. The request is not abandoned.
    b. Page: AMP key and panel show "AMP - no answer N s" in amber at once,
       counting, with readings greyed (not zero); OFFLINE in red with the
       reason when the request does fail. While the amp is waking from its
       sleep timer (wake_up takes ~5 s) it says "waking" instead.
    c. TX gating unchanged (the amp's own state decides); the page just
       stops showing stale numbers as live.
    Tests: stub that stops answering mid-poll -> "no answer" within 2.5 s,
    OFFLINE (reason noanswer) at 15 s; answering again clears it.

62. Wizard look on a phone (user, 2026-10-31, screenshot on #97; small;
    wizard-look branch). Numbered after 59-61 on aether-look.
    a. The top bar runs off the right edge: LOG is cut, the gear, clock and
       power keys are off screen. On a phone: REC as the red dot only, LOG
       as its icon, clock HH:MM without seconds / UTC, the people chip
       compact; everything must fit at 390 px.
    b. The scope's "AMP STBY 0 W" readout sits on the +40 dB label: move it
       below the dB labels (or left of them).
    c. The S-meter panel leaves an empty band at the bottom (the S and the
       pivot hang under the arc): shorter face on a phone, arc and pivot
       closer, the room given to the waterfall.
    Check: render at 390 x 844 and 360 x 780 with the amp configured,
    nothing clipped or overlapping; the wizard still appears past S9.
    Confirmed on the phone (user, 2026-11-05, 1.0.105): c looks right; the
    wizard did not appear because the signal was S7, below S9.
63. TUNE beside MOX (user, 2026-10-31; small; wizard-look branch). The
    wizard look moved TUNE from the bottom bar into TX CONTROLS; put it
    back in the bottom bar immediately left of MOX (desktop) and left of
    PTT on the phone bar, same key as TX CONTROLS' (tune carrier on a Flex,
    acts on the press via txPressBind, red while tuning). TX CONTROLS keeps
    its TUNE too. Check: both keys show the same state; at 1320 px the bar
    still fits FUNC and MOX (the fit drops mode keys first).
64. LOOK: CLASSIC shows the side panels unstyled (user, 2026-10-31,
    screenshot; small; affects aether-look too). #applets, #slicePills and
    #aeZoom are hidden only by aether.css, which CLASSIC disables, so RX /
    TX / MEMORIES (with the memory list) spill under the bottom bar as bare
    headings. Hide them in index.html's own <style> (aether.css shows them
    in its layouts). Also: the LOOK key's cycle (WIZARD > AETHER > CLASSIC)
    is easy to step past; show the three as a choice instead of a cycle.
    Check: CLASSIC at 1320 x 620 and on a phone shows no applet content;
    AETHER and WIZARD unchanged.
65. Wizard look: labels cut off at ~1000 px wide (user, 2026-10-31,
    screenshot; small; wizard-look branch). Top bar: the radio name shows
    "Fl", the user chip "v..."; side column: "RF-KIT AMPLI...", amp
    "STAND...", "P.AMP/ATT +32...". Fix by width, not by ellipsis: the top
    bar drops the CPU word and the logo text before the radio name; the
    amp header becomes "RF-KIT AMP" when narrow; STANDBY / OPERATE and
    P.AMP/ATT keys use a smaller font or a short form ("STBY", "P.AMP
    +32") when the key is too narrow. Check: 1000, 1100, 1320, 1920 px
    with a real-length rig name, user name and P.AMP +32 dB: no ellipsis
    on any key or name.
66. Amplifier panel: tuner state missing, alarms show late (user,
    2026-10-31; small-medium; wizard-look, b also aether-look).
    a. Tuner state: the wizard look hides the tuner line (.ae-amp-tuner,
       my compaction for item 62's mock-up fit). Bring it back as one
       compact line under the readings: the tuner chip (ON / BYPASS /
       TUNING / tuned-elsewhere) plus L / C, the rest of the tuner detail in
       the AMP panel.
    b. Alarm latency: the amp's fault (High SWR, Overheating, ...) comes
       from /data, read every 1.5 s in receive and NOT AT ALL while
       transmitting (the TX schedule is /power x4 + /tuner), and the
       interface error only every 10 s. A fault on the air is therefore
       shown only after unkey. Fix:
       - TX schedule: /power, /power, /data, /power, /tuner (fault within
         ~250 ms at 50 ms ticks; FWD still 3 in 5).
       - RX schedule: /data every 0.75 s instead of 1.5 s.
       - Any sign of a trip - OPERATE dropping to STANDBY on its own, or
         FWD collapsing to 0 while the radio is still keyed - reads /data
         next, ahead of the schedule.
       - The page shows the fault the moment the message arrives: the
         error banner and RESET in the applet, AMP panel and bottom bar /
         phone tile, not on the next 300 ms aeTick.
    Tests (test_rfkit.py stub): a fault raised mid-TX reaches the page as
    ampError within 500 ms; a fault in RX within 1 s; OPERATE -> STANDBY by
    the amp triggers an immediate /data read. Wizard look: tuner chip
    visible in the applet.
67. ☰ (hide the side column) leaves an empty gap instead of widening the
    scope (user, 2026-10-31, screenshot at ~1000 px; small; wizard-look).
    Cause: in the 1000-1279 px media query the rule
    "body.wz.ae-desktop.meter-needle #radio { grid-template-columns: ... 265px }"
    has the same specificity as the side-hidden rule and comes later, so
    the column keeps its 265 px (empty, since #applets is hidden). Fix: one
    side-hidden rule that wins at every width (include .meter-needle, put
    it last), and resizeCanvases after the change. On a phone ☰ does
    nothing (no side column): make it open the FUNC menu there.
    Check: 1000, 1100, 1320, 1920 px, side hidden: scope, VFO and meter
    panels reach the right edge; shown again: column back.

68. FT8 TX audio ignores the receive audio controls (user, 2026-11-05;
    small; both branches). While FT8 / FT4 transmits (also JS8 and SSTV:
    every streamDigiAudio caller) the page plays its own copy of the
    generated tones as a local monitor at a fixed level (monGain 0.025,
    straight to the speakers from digiTxCtx), so VOL, MUTE and AF do not
    change or silence it. Make it follow them like the receive audio:
    a. Level = the fixed base x rxVolumeGain() (VOL squared, 0 when MUTE)
       x the rig's AF level (afGain / AF slider, as the receive audio is
       scaled by it), so it sounds at the same relative level as RX.
    b. Live: a VOL / MUTE / AF change during the over adjusts the playing
       monitor at once (keep the gain node, setTargetAtTime as
       setRxVolume does), not only the next over.
    c. MUTE silences it; VOL 0 / AF 0 too. The transmitted audio itself is
       untouched (the monitor is a local copy only).
    Tests: a page check that the monitor gain follows VOL, MUTE and AF
    before and during a digi TX (the fake AudioContext pattern of
    tests/cw_keyer_sim.mjs).
    Done (2026-11-05): digiMonGainNode / digiMonUpdate in index.html, level
    0.05 x AF x VOL^2 (0.025 at AF 50 %, VOL 100 %, as before), MUTE / VOL /
    AF changes reach the playing monitor; FT8 / FT4 / JS8 / SSTV stream and
    TUNE. tests/digi_monitor_sim.mjs via tests/test_digi_monitor.py.
    Server page only (the Standalone page keeps the fixed level).

103. KiwiSDR as a receive antenna (user, 2026-12-04: "How hard would it be
    to add kiwisdr support as a RX antenna like AetherSDR does?"). Listen through a KiwiSDR (on the LAN or
    a public one) instead of the radio's own receiver: RX ANT: RADIO / KIWI.
    - Server: a Kiwi audio client in webServer, QWebSocket like the FreeDV
      Reporter's: ws://host:8073/<ts>/SND, SET auth [password], SET mod /
      low_cut / high_cut / freq (kHz) following the VFO, mode and filter,
      SET agc, SET compression=0 (raw 16-bit PCM, ~12 kHz, instead of the
      default ADPCM), SET keepalive every few seconds. Its SND frames carry
      the audio and an S-meter reading. Resampled to the radio rate and fed
      where the radio's RX audio goes (the browser, the recorder, and the
      decoders: FT8 / JS8 / CW / SSTV / packet / FreeDV on HF).
    - S meter from the Kiwi while it is the antenna; the scope stays the
      Flex's (or item 6: the Kiwi's waterfall).
    - TX: the Kiwi hears our own transmission. While keyed, mute it or go
      back to the radio's audio (MON), as the RX gate does now.
    - Limits: HF only (0-30 MHz); one Kiwi channel (refusals: all channels
      busy, wrong password, time limit on public Kiwis - shown in the page);
      latency ~150 ms on the LAN, 0.5-1 s over the internet (rx-jitter
      absorbs the network; the scope / S-meter sync of item 7 lines it up).
    - Page: RX ANT choice, Kiwi host / password in the settings, a status
      line (connected, channel, users).
    - Effort: medium. The client is a few hundred lines; most of the work
      is routing (VFO follow, TX mute, the decoders' audio tap) and testing
      against a real Kiwi (a mock Kiwi server for tests, as
      tests/mock_flex_radio.py). Pairs with item 6 (the same connection
      setup, a W/F waterfall channel).
    AetherSDR v26.12.1 (read 2026-12-04, GPL-3 like FlexWeb, so portable as
    rfkit / flexprotocol were): src/core/KiwiSdrProtocol.{h,cpp} (~2.2k
    lines, pure Qt Core: frame headers, SND with RSSI / squelch flags, W/F
    lines, server messages, IP time limits; tests/kiwi_sdr_protocol_test),
    KiwiSdrClient (~4.3k: QWebSocket sound + waterfall channels, SET auth /
    compression / AR OK in=12000 out=24000 / mod / agc / keepalive,
    resampling, redirects, start-up trace), KiwiSdrManager (~2k: saved
    receivers, passwords, CSV, Web-888 as its own family), public receiver
    directory + picker, KiwiSdrTxMutePolicy (the TX mute latch), and ~2.8k
    lines of GUI (applet, panadapter wiring) - ~12.6k in all, far more than
    FlexWeb needs. Lessons from its changelog worth keeping: SET freq is the
    BFO point, not the dial, so CW needs the pitch offset (#4423); mute
    during TX without dropping the stream or resetting the jitter buffer and
    NR, or every unkey costs ~1 s of silence and a re-sync (#4380); a "resume
    after TX" delay so a far Kiwi's late copy of our own tail is not heard
    (#4571); the waterfall's start scale from the server's zoom_max (#5529,
    #5657).
    Plan: (1) port KiwiSdrProtocol and its test as is; (2) a sound-only
    client on webServer's thread from the parts of KiwiSdrClient that matter
    (connect, auth, SET commands, keepalive, SND decode, 12 k -> radio
    rate), RX ANT RADIO / KIWI, VFO / mode / filter follow, Kiwi S meter,
    the TX mute latch; (3) later item 6 (W/F waterfall as the scope) and the
    public directory. Effort with the port: medium; (1)-(2) is the bulk,
    the page side is small.
    UberSDR too (user, 2026-12-05, K3FEF's ubersdr.k3fef.com): a separate
    web SDR platform (madpsy/ka9q_ubersdr, Go server on ka9q-radio, GPL-3),
    API-driven and simpler to drive than a Kiwi. Read from its source and its
    own client (clients/python/radio_client.py); K3FEF's page itself could
    not be opened from the build container. POST /connection
    {user_session_id (a UUID), password?} says whether a session is allowed,
    then one WebSocket ws(s)://host/ws?frequency=&mode=&bandwidthLow=
    &bandwidthHigh=&user_session_id=&format=opus|pcm-zstd&version=&password=.
    Retune / mode / filter: JSON {type:'tune', frequency, mode, bandwidthLow,
    bandwidthHigh}; keepalive {type:'ping'}; server-side DSP (set_dsp /
    set_dsp_params). Audio: Opus (FlexWeb already links libopus for TX
    voice) or lossless PCM (protocol v4, a predictive codec - its Python
    decoder is ~1.1k lines to port); 12 kHz default rate, the server says
    which. A spectrum stream at /ws/user-spectrum (scope, as item 6), IQ
    modes up to 384 kHz. So: one "remote receiver" source in FlexWeb with
    two backends, Kiwi and UberSDR, behind the same RX ANT choice, VFO
    follow and TX mute. UberSDR with Opus is the smaller of the two.
    Adding a receiver (proposed, 2026-12-05): FUNC > RX ANT > ADD, admins
    only. Paste the receiver's own web link (a Kiwi's http://host:8073/, or
    an UberSDR link like https://ubersdr.k3fef.com/v2/?freq=...): FlexWeb
    takes the host and port from it, asks the server which kind it is (a
    Kiwi answers /status, an UberSDR /api/instance) and shows its name,
    location and free channels; the password if it needs one; a name for
    the menu. Kept on the server (QSettings("wfweb","receivers"), passwords
    as the amp's), shared by every user, per station not per radio. The RX
    ANT menu: RADIO, then each saved receiver with whether it answers (as
    item 95's radio reachability). Later: a browser of public receivers
    (the Kiwi directory AetherSDR mirrors, UberSDR's /api/nearby-receivers).
    Also --remote-rx "name=..;url=..;pass=.." for the launcher / command line.
    Done (ysf branch, 2026-12-05), first cut: FUNC > RECEIVER. RADIO plus the
    saved receivers; ADD = paste the link, CHECK (probes Kiwi /status, then
    UberSDR /api/description: kind, name, location, users), name, password,
    SAVE (admins, or anyone with login off). Server: RemoteRx
    (src/remoterx.cpp, wire helpers in src/remoterxprotocol.cpp), the
    radio's receive audio dropped while one is selected and the remote
    audio fed where it went (browser, packet, FreeDV / YSF decoders, NNR on
    non-Flex rigs). Follows frequency, mode, filter (the Flex's own edges,
    rxLo / rxHi in its DSP state) and CW pitch. MUTE ON TX (user,
    2026-12-05: "Give an option to mute RX during TX when on a SDR also"):
    on = silence while keyed and 300 ms after, the stream kept running; off
    = everyone hears this station on the remote receiver (the page's TX
    gate stands aside). Released when the last radio page leaves. Status
    line on the scope (name, state, dBm / dBFS). Tests: remoterxprotocol
    unit, tests/test_remoterx.py against mock Kiwi + UberSDR servers.
    Not yet: reachability in the menu, the S meter from the remote receiver,
    the remote waterfall, --remote-rx, public directories. Unverified on the
    air: UberSDR CW pitch (radiod's cwu preset is assumed to place it).
    Receiver voting (FUNC > RECEIVER > VOTE) followed; its notes are in the
    rxvoter.cpp row of CLAUDE.md. Done 2026-12-11 (user: "Go for all"), after
    the video of a net heard through the vote:
    - NR after the vote: on a Flex, with a remote receiver or the vote
      heard, its NNR / NR2 runs in webServer on what is heard, with the
      Flex's own settings, and the radio's RX DSP leaves its audio plain
      (flexCommander::setNnrRemote). Every receiver is denoised alike, and
      the voter no longer sees the Flex's hiss between words silenced -
      that had it pick K3FEF in the gaps between overs.
    - Common passband: every member band-limited to the receive filter's
      edges (high-pass from 300 Hz, 8th-order low-pass); the UberSDRs passed
      3.5 kHz where the Flex stopped at 2.9 kHz, and less bass.
    - GOOD ENOUGH (default 12 on the panel's SNR scale, about 17-20 dB
      true; OFF / 9 / 12 / 15): the radio is kept while it hears the
      station that well, the SDRs voted only for weaker signals.
    - HOLD default 1.2 s (simulated: needless flips in pauses 5 in 57 at
      0.8 s, 1 in 57 at 1.2 s).
    - LEVEL checked in the simulator: matched speech within 2 dB.
    Tried and dropped: comparing receivers on the same frames (each on its
    own voiced frames picked better in every simulated scenario).

102. More digital voice modes on the YSF groundwork (user, 2026-12-03:
    "What other digital modes could we support now with C4FM / YSF
    working?"; parked: "Punch list for now, idea for later", 2026-12-03).
    What YSF built that carries over: a 4-level FSK modem at 8 kHz with
    the adaptive equalizer, polarity detection, level and timing
    tracking (ysf_modem.c); the station thread and server wiring
    (YsfProcessor, PTT after the Flex interlock, terminator before the
    unkey, voice levelling, the status line); and on the Flex the
    DFM path made usable (TX EQ off, CTCSS off, MIC level at unity,
    receive inversion handled). Each mode below differs in symbol
    rate, deviation, pulse shape, framing and FEC, and - what decides
    transmit - its voice codec.
    a. M17 - the best fit. An open amateur standard: 4FSK 4800 symbols/s
       (RRC 0.5, outer +-2.4 kHz), voice in Codec2 3200, which FlexWeb
       already links for FreeDV. Receive AND transmit, no patent or
       closed-codec question. Needs M17 framing (LSF, Golay, convolutional
       code with puncturing, interleaver, randomizer) and its own pulse
       tables; the reference library's licence to be checked before
       vendoring (else written from the open spec). Used on simplex and
       through M17 reflectors / repeaters. Effort: medium.
    b. P25 Phase 1 (conventional) - receive AND transmit: its voice is
       IMBE full rate, the same codec our YSF VW already encodes and
       decodes. C4FM 4800 symbols/s at a lower deviation (outer
       +-1.8 kHz); framing HDU / LDU1 / LDU2 / TDU with NAC, Golay,
       Hamming, Reed-Solomon and BCH. The DM32-nxdn-p25 project the YSF
       modem came from has P25 code (GPL-3) to draw on. Some ham P25
       repeaters and simplex use. Effort: medium.
    c. NXDN (NXDN48 / NXDN96) - receive only: 4FSK at 2400 or 4800
       symbols/s, voice in AMBE+2 half rate, which mbelib decodes (as for
       YSF DN) but nothing open encodes. DM32-nxdn-p25 has NXDN code.
       Effort: medium, monitor only.
    d. DMR - receive only, and harder: 4FSK 4800 symbols/s in two TDMA
       time slots (burst sync, slot separation), AMBE+2 voice (decode
       only). The most used ham digital mode, so a monitor has value;
       transmit is out (no open encoder, and repeater TDMA timing through
       the radio's audio path is a further problem). Effort: medium-large.
    e. D-STAR - lowest value: GMSK rather than 4FSK (a different
       demodulator), AMBE 2400 voice that mbelib decodes but nothing
       open encodes, and the IC-9700 already does D-STAR itself (DV mode).
    Transmit for c-e hits the same wall as YSF DN: an AMBE+2 / AMBE
    encoder (punch list 100e: OP25 to check, md380-emu, or a DVSI chip -
    the user's call, with the patent history noted there).
    First step for any of them: generalize the YSF modem into one 4FSK
    modem (symbol rate, deviation, RRC roll-off, sync word as
    parameters) with the equalizer and polarity kept, so the existing
    tests guard YSF while the next mode is added.
    Recommended order: M17 (fully open both ways, codec already in the
    build), then P25 (both ways via IMBE), then DMR / NXDN as receive
    monitors.

101. AI voice operator, after Artner OE1GAQ, "Amateur Radio Interface for
    Artificial Intelligence Chatbots", QEX 356, May/June 2026 (user,
    2026-12-03: "How feasible is this?"; parked as an idea for later).
    The article: an SSB station ("Talos") that loops speech-to-text ->
    chatbot (gpt-3.5-turbo, a system prompt: "You are an amateur radio
    station", callsign, QTH, spelling alphabet, the licence rules) ->
    text-to-speech (gTTS) -> PTT + audio out, on an IC-7300 over USB,
    Python. First real QSO 2025-01-01 (G4NVY, 59+). The author's own
    findings: speech-to-text is the weak link - it worked only on 59+
    signals with little noise; it does not know the spelling alphabet
    ("Quebec", "X-Ray", "Zulu"), cannot separate a pileup, and a slow
    turnaround loses the other station (search-and-pounce in a contest
    failed). The chatbot hallucinated whole QSOs from noise and aborted
    QSOs on misheard fragments. Offline STT (Vosk) and Whisper were too
    slow or too poor on his laptop; he used Google Cloud STT.
    Feasibility in FlexWeb - the plumbing is already here:
    - Receive audio, PTT with the Flex interlock, and a modem's audio into
      the TX path exist (FreeDV / YSF use exactly that: a processor on its
      own thread with rxReady / txReady, keyed through setPTT).
    - Speech-to-text: whisper.cpp (MIT, C/C++, CPU) on the server is the
      natural fit; FlexWeb's NNR / NR2 ahead of it helps noisy SSB. Small
      English models run several times faster than real time on a desktop
      CPU; quality on weak signals stays the open problem the article
      names. A cloud STT (with the user's key) is the alternative.
    - Chatbot: an HTTPS call to a hosted model with the user's own API key
      (a setting, never in the page); about a second per turn.
    - Text-to-speech: Piper (MIT, local, fast) or the browser's speech
      synthesis sent as TX audio.
    - Regulation (the user is VE3NSV): a station replying on its own
      without a control operator is automatic control of a voice station,
      which ISED and FCC Part 97 do not allow on HF; an attended station
      where the operator stays in control is a different matter. So any
      transmit side would be operator-in-the-loop: the AI drafts, the
      operator approves each over (or it only runs while the operator is
      at the page with a hand on the stop key), with the ID rules kept.
    Verdict: technically feasible as a prototype in a week or two of work
    (STT + chatbot + TTS around the existing YSF / FreeDV processor
    pattern); a dependable unattended operator is not, both legally and
    because of speech recognition on weak signals. The parts that pay off
    on their own, with no transmit at all, are the best first steps:
    a) live captions of the received voice (whisper.cpp on the RX audio,
       a transcript strip on the page; also works on FM / YSF speech);
    b) callsigns picked out of the transcript (spelling alphabet and
       digits mapped to a callsign, checked against the log / a callbook)
       and offered for the log entry;
    c) later, an assisted-QSO mode: the model proposes the next over from
       the transcript and the log, the operator edits or sends it as TTS.
    To decide before starting: local STT (CPU load on the station PC,
    model size) vs a cloud service (key, privacy, latency); which model
    and whose key for the chatbot; whether transmit is wanted at all.
    2026-12-03, user: "Punch list for now, idea for later." Parked: no
    work until the user picks it up.
    2026-12-03, user: transmit yes; asked for recommendations. Proposed:
    - STT local: whisper.cpp in the server (no per-minute cost, no audio
      leaving the station, no network hop), base.en / small.en, run only
      on speech segments (squelch / voice activity), NNR or NR2 ahead of
      it; a cloud STT only if local accuracy proves too poor.
    - Chatbot: the Claude API over HTTPS (raw HTTP from Qt: no C++ SDK),
      the user's own Console API key kept in the server settings (never
      sent to the page). Model claude-opus-5-5 at effort low (thinking
      cannot be disabled on it), short max_tokens, the system prompt
      cached; speed "fast" if a turn is too slow. claude-haiku-5-5 is the
      cheaper, faster choice if the user prefers it.
    - TTS local: Piper.
    - Transmit operator-in-the-loop: the model drafts, the operator sends.

100. YSF digital voice, Yaesu System Fusion compatible (user, 2026-12-01;
    large). On the page "YSF", described as "digital voice, Yaesu System
    Fusion compatible" (not Yaesu's names as feature names). FLEX-6400 +
    Q5 Signal L144-28HP75 (144 MHz, 75 W; common IF, common RF HP; IF
    drive 0 to +20 dBm; PTT active low (GND); LO stability Standard;
    28 MHz IF, LO 116 MHz -> IF 28-32 MHz: one SmartSDR transverter entry
    or two, 144-146 / 146-148, as SmartSDR allows), 2 m simplex and
    repeaters, no AMBE dongle. The handoff's "shared 10 MHz reference, no
    drift tracking" does not hold: a Standard LO is the transverter's own
    crystal, so 2 m is off by its error and drifts with temperature.
    SmartSDR (the user's settings, not FlexWeb's): transverter max power
    within +20 dBm, a TX output keying the Q5's PTT with enough TX delay
    for its relay, the measured LO error as the transverter's frequency
    correction. FlexWeb already moves RX and TX to XVTA on 2 m (common IF). Receive and transmit both
    DN (AMBE+2, half rate) and VW (IMBE, full rate). Own branch `ysf` off
    aether-look with its own CI build; merged only once proven on the air.
    Source (resources/ysf-src, from the 2026-12-01 handoff): DM32-nxdn-p25
    YSF modem / framing (GPL-3+), RadioFoundry FEC and IMBE enc / dec
    (MIT), mbelib AMBE+2 decode (ISC); ysf_host.c the station at 8 kHz.
    Checked here 2026-12-01: builds with gcc, no warnings; loopback 33/33
    frames, 152 voice blocks, VE3NSV, speech rms 3094 in / 3109 out; DN
    and V/D-1 frames, callsigns and voice blocks; DG-ID squelch (own and
    0 pass, other blocked). Not yet: any real Fusion signal; DN speech
    (dn.c sends random AMBE bits - framing and FEC only).
    Steps:
    0. A real signal first: a few overs from a local Fusion repeater or a
       Yaesu radio, Flex in DFM, recorded from DAX RX to a WAV; ysf_host
       decodes it offline (lock, callsigns, VW and DN speech). Before any
       Qt work.
       2026-12-01, Yaesu_sys_fusion.wav (sigidwiki.com Yaesu System
       Fusion sample - another station's receiver, not the Flex; 9.3 s,
       48 kHz, decimated
       to 8 kHz): decoded first try - DN, src N8KDR-TERY, dest *****F0XHI,
       down / up W8USA, DG-ID 0, wide; 88 frames, 435 voice blocks
       (8.7 s), 3 bad, FICH failed 4; joined mid-call (late), callsign
       from frame 3. Inverted polarity decodes nothing. DC offset ~0.
       Speech level control peaks at 16000 (62 samples). Proves the
       modem, framing, FEC and DN decode on a real Yaesu signal; not the
       Flex DFM path, DAX levels or the Q5's LO offset. Still to check:
       the decoded speech by ear (sent to the user), a recording through
       the Q5 / Flex DFM / DAX (VW if possible). The sample is not in the
       repo: a CI fixture only if sigidwiki's terms allow it.
    a. Vendor into the build: wfweb.pro (C sources), README-vendoring.md
       with each origin and licence, loop.c / dn.c as CI unit tests (the
       test_cpp_units.py pattern; loop.c's hard-coded output path removed).
    b. YsfProcessor (own QThread, as FreeDVProcessor): speex resample
       radio rate <-> 8 kHz, RX speech FIFO (~120 ms prime, silence when
       idle), TX paced by a 20 ms timer, txFinished after the terminator.
       webServer: setYsf {enabled, txDgid, rxDgid, narrow, txLevel, dest,
       voice VW / DN}, QSettings("wfweb","ysf"); RX / TX taps as FreeDV;
       not with FreeDV / RADE; off outside FM / NFM / DFM; PTT keys, YSF
       TX starts on the Flex interlock (onFlexOnAir, 200 ms fallback),
       unkey after txFinished (2 s safety); {type:'ysfCall'} /
       {type:'ysfStatus'}; the station callsign. NNR / NR2 off in DFM.
       Repeater offset already in flexCommander - expose if the page
       lacks it.
    c. Page: YSF panel (.wf-* kit, own --mode-accent): enable, DG-ID TX /
       RX, Wide / Narrow, TX level, dest, TX voice VW / DN; sync / quality,
       caller src / dest / downlink, DN / VW of the call heard.
    d. On-air calibration: DFM TX deviation per DAX level (gain_q8 1536 is
       a guess) and RX discriminator level / flatness, against a Yaesu
       radio, then a repeater. The transverter's frequency error measured
       against a known signal and entered in SmartSDR; then whether its
       warm-up drift over a long over upsets RX lock or the repeater
       (if so, track it from the demodulator's DC estimate).
       C4FM is constant envelope: the Q5 runs at full output for the whole
       over - check its FM / digital duty-cycle rating; the panel gets a
       TX power cap for YSF (step c).
    e. DN transmit: needs an AMBE+2 (3600x2450) encoder. The handoff found
       no open one; OP25 (GPL-3) is believed to carry a software encoder
       for its DMR / P25 Phase 2 TX - confirm first (source, licence,
       quality). Else md380-emu (copied radio firmware, Linux only,
       legally grey) or a DVSI chip - the user's call. After VW works on
       the air.
    The AMBE+2 codec has a history of patent claims (mbelib decode, any
    encoder): the user's call, noted 2026-12-01.
    Done on the ysf branch (2026-12-02, user "build it without" a local
    recording; DN decode by ear: "sounds fine"): a - resources/ysf-src in
    wfweb.pro, README-vendoring.md, MSVC shim in dsp/fxp.h, tests/
    test_ysf.py (VW loopback clean / noise / offset / level / noise before
    the carrier, DN, V/D-1, DG-ID squelch; the server on / off / FM /
    no-callsign refusal against the mock IC-7610). b - YsfProcessor
    (checked here in a 48 kHz real-time TX -> RX harness: 33 frames, 152
    voice blocks, VE3NSV, header recovered) and the webServer wiring.
    c - MODE > YSF panel. d and e not started (on the air; DN TX encoder).
    2026-12-02, first try on the air (1.0.195, 145.210 MHz, user: "not
    transmitting or receiving"; the page's recording of the RX audio): the
    radio was in FM, not DFM. The audio is C4FM (a line at the 4800 Hz
    symbol rate 114x the background, flat 20 ms level) but voice-filtered
    and de-emphasised (nothing above 3 kHz) - not decodable either way up
    or with the de-emphasis undone. YSF only changed the mode from a non-FM
    mode, and FM passed. Fixed: on a rig with DFM, YSF needs DFM
    (webServer::ysfModeOk) - switching on moves FM / NFM to DFM, leaving
    DFM switches YSF off.
    2026-12-02, second try (1.0.197 = d46ca7c: DFM, CTCSS off; user's
    log + a REC of VE3ZMG in DFM, YSF off): five clean VW overs out (header
    after the interlock, terminator before the unkey), nothing decoded in.
    The recording is C4FM, V/D-1 from "RADIO 1" via VE3ZMG, and strong (the
    syncs correlate at 0.9) but upside down, and the Flex's DFM audio is
    not flat in phase: 29 % symbol errors, no frame, either way up. A
    linear equalizer trained on the syncs opens the eye completely. Done:
    an adaptive equalizer in ysf_modem.c (README-vendoring.md: a least-
    squares fit over the syncs and, lightly, the data decided near them;
    polarity from two inverted syncs in a row) - the recording decodes
    184 / 184 frames, FICH clean, either way up, at 0.1-3x level, after a
    minute of noise; the sigidwiki sample as before. Transmit: if the
    Flex (or the transverter's LO) inverts receive it most likely inverts
    transmit, and a Fusion repeater ignores C4FM upside down - setYsf
    txPolarity auto (as receive found, kept per rig model) / normal /
    invert, MODE > YSF > TX polarity. tests/test_ysf.py: test_polarity,
    test_equalizer (a simulated smeared channel: 0 frames before, 25-30
    of 33 now). Still to check on the air: that the repeater takes our
    VW with TX inverted (AUTO after hearing any Fusion call), and whether
    the Flex's DFM transmit path smears like its receive (a recording of
    our own over from another receiver would tell).
    2026-12-02, third try (1.0.198 = 80d588d): receive works (the log:
    "receive audio is inverted (found on the frame syncs)"). Transmit not:
    the user's SDR (W-FM, MP3) recorded our 24.7 s over on 144.61 (AUTO,
    so inverted) and, as the reference, their DM32 through VE3ZMG, which
    decodes 206 / 206 frames through the same chain. Against it our over
    is (1) inverted - the Flex inverts DFM receive only, so AUTO was wrong;
    (2) at the right deviation (within 10 %); (3) shaped: -10 to -20 dB
    below 500 Hz and -5 to -8 dB above 2 kHz against the band, which no
    equalizer opens (our modulator alone matches the DM32 within 4 dB).
    The cause: the Flex's TX EQ, on (eq txsc mode=1, 1000 Hz +10, 2000 Hz
    +10, the rest 0), applied to DAX audio in DFM. Done: YSF on turns the
    TX EQ off (txEqOn 0) and YSF off turns it back on; txPolarity is
    normal / invert by hand, no AUTO. To check: an over with the EQ off
    and NORMAL, recorded on the same SDR, and the DM32 or the repeater
    answering.
    2026-12-02, fourth try (df157b9): working both ways on the air - the
    Flex receives VE3ZMG, and the user's DM32 receives the Flex (TX EQ
    off, polarity NORMAL). Still open: d's deviation calibration against
    the DM32 (an SDR recording of an over), and e (DN transmit).
    2026-12-02, calibration (an SDR recording of a wide and a narrow over,
    against the DM32 through VE3ZMG on the same SDR): polarity upright,
    narrow exactly half of wide, but wide 9.4 dB under the DM32 - FlexWeb's
    own Flex MIC level (29 %, unity 75 % = -8.2 dB) scales the modem's
    audio too. Done: YSF holds it at unity while on (restoreFlexMicLevel),
    the operator's level back after (~1 dB under the DM32 expected; our
    modulator peaks at 0.85 of full scale, so no clipping). The recording
    also showed two receiver bugs, fixed in ysf_modem.c: after loud
    open-squelch noise the solved equalizer's outer level stayed dragged
    up and a quieter over never decoded (each acquisition now starts from
    the fit's level; a symbol-to-symbol swing far under the levels held
    reacquires before the fit is solved); and data decided on stale
    levels trained the fit (now only after a sync that comes out on its
    levels; a sync off the fit's level by more than 0.7-1.4x rescales the
    taps at once). The recording decodes 192 + 154 frames, every level;
    tests/test_ysf.py test_level_change.
    2026-12-02, DM32 direct beside the Flex (af5cc28, SDR Console WFM,
    full scale = +-75 kHz): DM32 +-2.1-2.2 kHz outer, the Flex +-2.55 kHz
    (+1.5 dB), both upright, the Flex's symbols as clean as the DM32's;
    the Flex rolls off 3 dB more at 2 kHz and 6-9 dB at 2.4-2.8 kHz (our
    modulator's shaping, harmless). Deviation calibrated: d done for the
    Flex. Receiver bug found on it: a weak sync accepted where one was due,
    in the noise 1 s after a DM32 over, read as a quiet signal (0.55x),
    rescaled the taps and dropped the fit, and the Flex over after it
    never locked. A weak sync off the fit's level now neither rescales nor
    trains; the recording decodes all four overs (47 / 111 / 55 / 157
    frames), every level.
    Voice level (the user's logs: a laptop mic, the page's capture with the
    browser's AGC off, speech peaking -35 to -40 dBFS into the IMBE
    encoder): YsfProcessor::voiceLevel holds peaks near -6 dBFS (down at
    once, up over 1 s, at most +30 dB, no rise while the input peaks
    under -46 dBFS, never clipping); "YSF: TX voice (last 5 s) ..." every
    5 s. Simulated -38 / -30 / -20 / -6 dBFS speech: -6 to -8 dBFS out.
    TX EQ left off (the user, 2026-12-04: AetherSDR showed the TX EQ off
    after a FlexWeb session): the restore ran only when YSF was switched
    off by hand. What YSF turns off on the Flex (TX EQ, CTCSS) is now owed
    in QSettings("wfweb","ysf") `Owed/<model>/FlexTxEq` / `FlexTone`,
    sent again on the first DSP state of each session with YSF off and
    forgotten only when the radio reports it on; on-demand release and a
    radio switch turn YSF off first (500 ms before the link goes).
    Review (2026-12-04, the user said yes to all): the TX level slider is
    gone (25-200 %; above ~115 % the outer symbols clipped, and with the
    voice levelled and the MIC held at unity nothing upstream needs it):
    the deviation is fixed at +-2.55 kHz wide. PTT pressed again while the
    terminator goes out used to be swallowed and the delayed unkey dropped
    the new over; now the radio stays keyed and the next header follows
    the terminator (ysfRekey). wizard.css no longer restyles .wf-field in
    the YSF panel (the kit's violet field, as every panel).
    Decoded voice too quiet (the user, 2026-12-04: could not turn the far
    end up): VW (IMBE) speech came out at the far end's mic level, with
    no gain; VOL is unity at most in the browser, and AF on a Flex is the
    slice level, which only feeds the demodulator. The decoded speech now
    goes through the same leveller as the TX voice (peaks near -6 dBFS,
    +30 dB at most), "YSF: RX voice (last 5 s) ..." in the log; the AMBE+2
    path already had its own gain and stays near unity.
    Review of the five changes above (2026-12-04): YSF off then straight
    on again before the radio answered the restore let the TX EQ come back
    on under YSF (the late "on"), as could YSF switched on before the first
    DSP state; onFlexDspState now turns the TX EQ / CTCSS off again when
    either comes on while YSF is on. A radio switch held for YSF's restore
    (500 ms) took no second switch and is dropped if someone keys meanwhile
    (radioSwitchHeld_).

99. IC-7610 TX / RX tone controls (user, 2026-11-29; small). "Can I adjust
    the TX audio tone settings on the 7610?" FUNC > TONE CTL (78) offers
    what the rig file declares, and IC-7610.rig had only TBW (16 58). 78
    named the IC-9700's gap but not the 7610's. Done: the twelve bass /
    treble items from the IC-7610 CI-V reference guide (1A 05 Tone
    Control, table checked row by row against the data column): RX SSB
    0002 / 0003, AM 0005 / 0006, FM 0008 / 0009; TX SSB 0013 / 0014, AM
    0018 / 0019, FM 0020 / 0021; 00-10 = -5..+5. Not added: the HPF / LPF
    items (0001 / 0004 / 0007 / 0010-0012, the page has no control for
    them) and the TBW edge frequencies (0015-0017). tests/test_tone_ctl.py
    (none existed for 78): the mock IC-7610's toneCtls, and each set as
    its 1A 05 frame. Still without tone controls: IC-9700, IC-7760, IC-785x
    and others - each needs its own guide's numbers.

98. Review of the IC-7610 logs (user, 2026-11-29: "Review all the code
    against the 7610 log now"; 1.0.182 log, 17:15-17:23, and the
    2026-11-25 1.0.164 log). Every value the 7610 reports was listed per
    receiver and followed to the page: everything Sub reports is now either
    dropped (97) or used for its own display (VFO B frequency), and every
    page set command targets the receiver the page shows. Found:
    a. After Power On the S meter came every 300 ms, not 140 (96's aim).
       startPowerProbe leaves a recurring Main frequency read at Highest;
       initPeriodicPolling put the polls back without removing it, so it
       took every other Highest turn (25 00 and 29 00 15 02 each a third of
       all frames). It happened on every Icom connection in both logs (each
       one found the radio in standby and Power On woke it). Done:
       initPeriodicPolling removes it first.
       tests/test_power_on_polling.py: off, on, then the frequency read at
       most a third as often as the S meter.
    b. The IC-7610 and IC-7760 polled RF Gain on both receivers at High,
       sharing that slot with TX status (TX status every 1.7 s); every
       other rig polls it at Medium for receiver 0, and the web server
       drops Sub's. Done: Medium, VFO 0. tests/test_rig_meter_slot.py.
    c. Not a bug, noted: the standby at each connect was real. A Power
       Off from the page (confirmed) went to the 7610 at 17:19:17, two
       seconds before the switch to the Flex. Punch list 94's reading
       ("the page shows powered off while the link opens") was not the
       cause of the Power On presses in these logs: the radios were off.

97. IC-7610: PRE cannot be changed, ATT looks on (user, 2026-11-29,
    video at 14.326 USB; small). The rig file polls Preamp, Attenuator,
    Antenna, RF / AF gain, squelch, NB, NR, AGC, IP+, filter and the scope
    settings on both receivers (VFO -1), and receiveCache pushed each
    reading to the page whatever its receiver. The page has one control
    each and sets Main (receiver 0), so Sub's reading overwrote it between
    polls: PRE set on Main went back to Sub's OFF, ATT showed Sub's. Done:
    receiveCache drops those readings from receiver 1, as it already did
    for the S meter. Same on the IC-9700, IC-7760, IC-785x, IC-7600 and
    IC-9100. Mode too ("Can't change modes"): RX Mode is polled on both
    receivers and Sub's mode put the button back after every change; now
    only the receiver the page operates (activeReceiver, which setMode
    targets) is shown, as for the frequency.

96. The IC-7610's S meter slow against the waterfall (user, 2026-11-29;
    small). The 1.0.180 log: the main S meter every ~420 ms, the scope
    every ~120 ms. The queue gives Highest every other tick (140 ms on
    LAN) and the IC-7610 rig file had three items there: S Meter on both
    receivers (VFO -1) and Overflow Status. The web server keeps
    receiver 0's S meter only and does not use Overflow Status. Done:
    IC-7610 S Meter VFO 0, Overflow Status High (as the IC-9700);
    IC-7760 S Meter VFO 0. tests/test_rig_meter_slot.py: a rig that polls
    the S meter at Highest polls it for receiver 0 only (or VFO -1 on a
    one-receiver rig) and nothing else at Highest.

95. Show the radios that do not answer (user, 2026-11-26; medium). "Can
    you have Flexweb ping the endpoints periodically and show them as down
    when they don't respond?" Steve's IC-7610 had dropped off his network
    (no ping from the PC or from steve-gw, its Tailscale route still
    advertised) and the only sign was "LAN: no answer" in the log. Done:
    `RadioReach` (src/radioreach.cpp, owned by webServer) checks every
    radio of the RADIO menu every 30 s while a radio page is open, in the
    radio's own protocol rather than ICMP (which needs privileges on
    Windows and says nothing of the control service): an Icom gets an "Are
    you there" on its control port (three over 1.2 s, any "I am here" in
    3 s; no login follows), a Flex at an address a TCP connect to 4992,
    closed at once; SmartLink and Flex "auto" are not checked. The radio
    in use is not probed while its link is up. rigInfo `radios[]` carries
    `reach` (up / down / "") and `reachWhy` (no answer / refused / no
    address); a change is broadcast as `{type:'radioReach'}`. Page: the
    RADIO choices (splash, Disconnected, power-off screens) show a radio
    that does not answer in red, dashed; FUNC > RADIO shows NO ANSWER /
    REFUSED; "Connecting to <radio>..." adds "It is not answering on the
    network". Log: "Radio check: "<name>" (<host>) is not answering (...)"
    / "is answering again", changes only. The amp is not probed (the
    RF2K-S takes one connection at a time; it has its own NO ANSWER).
    tests/test_radio_reach.py (mock Icom + a dead port; no check without a
    browser, no login); tests/power_overlay_sim.mjs.

94. "Radio is powered off" while the LAN radio is being opened (review of
    the 2026-11-25 logs; small). On demand the page opens the radio, so
    its first rigInfo has no rig and showed "Radio is powered off" with
    Power On - pressed on every page load (every Icom log since 11-03 has
    powerRigOn with the rig on, the cause of 92). Done: when the LAN link
    is up and the radio has not answered, the overlay says "Connecting to
    <radio>..." with the spinner and no Power On (`showRigConnecting`,
    the Power On wait reused: the status after rigConnected ends it, 30 s
    without an answer offers Power On with the reason, a link that closes
    shows Connect LAN at once). A radio that answers as off still gets
    "Radio is powered off". tests/power_overlay_sim.mjs via
    tests/test_power_overlay.py.

93. The RF2K-S on the IC-7610's page (user, 2026-11-25; small). "The
    RF2K should only be shown on the Flex 6400 or its own page." Since 89b
    the amp is the station's and stays configured with any radio, and the
    radio page showed it with all of them. Done: while the selected radio
    does not own the amp (`ampOwnedByRig_` false) the radio page's rigInfo
    has `ampConfigured` false (no AMP panel, indicator or AMP page button),
    amp / ampRefused messages go to the /amp page only, and amp commands
    from the radio page are dropped. /amp and the Flex's page are as before.
    tests/test_radio_switch.py.

92. The IC-7610's S meter slow (user, 2026-11-25; small). Every Icom log
    since 11-03 has "powerRigOn() called, current rigPoweredOn= true":
    Power On pressed on a rig that was on. powerRigOn started the power
    probe (queue cleared, one frequency read every 2 s) and only an off ->
    on change put the polls back, so for the rest of the session the S
    meter and every other polled value ran at that rate ("Periodic polling
    restored" never appears for an Icom). Done: Power On on a rig already
    on sends the command and keeps the polls ("Power On: the rig is already
    on - polling kept"); a rig not yet connected still gets them from
    receiveRigCaps. tests/test_power_on_polling.py. Not changed: on an
    IC-7610 the S meter shares the Highest slot with the second receiver's
    and the overflow read (~420 ms each, tests/test_meter_polling.py).

91. Steve's IC-7610 never connects over Tailscale (user logs, 2026-11-25,
    1.0.164; small). The route was fixed and the login accepted, the radio
    sent its capabilities ("Name: IC-7610 ... CIV: 98") and then nothing:
    no "Got Connection status", so the CI-V and audio streams never opened
    and "Searching for rig via LAN" repeated for ever. The first "I am here"
    took ~1.5 s, so three "Are you there" were answered; each answer sent
    "Are you ready" and each "I am ready" a login with a new token request
    (the three replies, 9001 / 40126 / 28385, were the same every run:
    rand() was never seeded). The 7610 granted all three logins and sent
    no status; the IC-9700 at .217, one answer away, connected. Done:
    icomUdpHandler sends one login per connection (`loginSent`; a later
    "I am ready" is logged as a duplicate), the token request comes from
    QRandomGenerator. tests/mock_radio.py `dup_handshake` answers every
    handshake packet twice and, like the 7610, withholds the status after
    a second login; tests/test_lan_slow_handshake.py.

90. The Flex's MIC level resets on every connection (user, 2026-11-17;
    small). On a Flex the MIC slider is FlexWeb's own gain on the browser
    mic (flexCommander::modLevel, 75 % = unity) - no radio setting holds
    it - and flexCommander is rebuilt on every connect (on demand, a RADIO
    switch), so it came back at 75 % each time. Done: webServer's
    setMicGain keeps it per radio profile in QSettings("wfweb","flex")
    MicGain/<profile>, and receiveRigCaps puts it back when a Flex
    connects ("Web: Flex MIC level N %" in the log). The FT8 / JS8 panels'
    temporary level is sent with temp and not kept. An Icom's USB MOD
    level is the radio's own setting and is untouched.
    tests/test_flex.py test_mic_level_kept_across_connections.
    2026-11-26 (CI 176, 177): the commander is reused across on-demand
    reconnects and kept the digital modes' temporary level (192); its own
    report could land after the restore and win ([100, 100, 192]). Now
    resetSession starts every connection at 75 % (modLevel 191), and for
    5 s after the caps receiveCache resends the saved level whenever
    another is reported (posted, three tries); a setMicGain from the page
    ends the restore.
    2026-11-29 (CI 182): still racy - [100, 191]: the old session's close
    (resetSession, 191) landed after the new session's caps had restored
    100, and the three tries had gone on earlier reports. The time window
    and the tries are gone: webServer::restoreFlexMicLevel runs when the
    caps arrive and again on flexCommander::linkState(true)
    (onFlexLinkState), which comes after the handshake; the commander only
    resets the level when a session closes, so nothing can follow it.
    2026-11-29 (CI 183 / 184): still [100, 191]. That last claim was wrong:
    resetSession also runs from tcpDisconnected, and the old socket's can
    come after the new link-up. The commander no longer resets the level at
    all; restoreFlexMicLevel sends the saved level, or 75 % when none is
    saved, on every session (caps and link-up), and is the only writer
    besides the page, so the order of the two sessions' events no longer
    matters.
    2026-11-29 (CI 187): [100, 100, 192] - wrong again: without a reset the
    commander kept the temporary 192 into the new session and reported it
    after the restore (the CI 176 failure back). Fifth fix, no ordering
    involved: webServer tells the commander the operator's level
    (flexSessionMicLevel -> flexCommander::setSessionModLevel, on the caps,
    the link-up and every non-temporary setMicGain) and resetSession goes
    back to that level. Any reset, early or late, now restores the right
    level, and a temporary level still ends with its session.

89. The amplifier on a page of its own (user, 2026-11-16; medium). The
    RF2K-S panel as a separate tab or a phone next to the amp, with the
    same rights as on the radio page, while someone else may be using the
    radio. Done: /amp (resources/web/amp.html, in web.qrc) - header and
    state, the fault banner, FWD / REF / SWR on the amp's scales with the
    PEAK ballistics and the over's peak, the tiles, OPERATE / TUNE / RESET
    (second tap) / ANT 1-4, EXT shown; the radio page's AMP panel has
    AMP PAGE > OPEN. Its WebSocket is "?amp=1" (webServer::ampOnly_): it
    keeps the amp polled and awake, controls it through the same
    ampControlAllowed (signed-in user, nobody else keyed), but it is not a
    radio user - no on-demand connect, not counted by the on-demand
    release, by DISCONNECT (leaveSession) or as an operator present for
    guest tuning, no scope frames, and of the broadcasts only amp,
    ampRefused, txState, serverLoad and radioSwitched (the page reloads).
    On connect it gets ampPageInfo (user, guest, login, amp configured)
    and the amp's last state. Signed out, /amp goes to /login?next=amp and
    sign-in returns there (only "amp" is honoured as next). The browser
    list tags it "amp page". tests/test_rfkit.py
    test_amp_page_does_not_hold_the_radio.
    b. User, 2026-11-17 (screen shots): with the IC-9700 selected the amp
       page said "no amplifier set up on this server", and the splash /
       power-off screen had no way to it. The amp went with the Flex's
       profile only (73b), so another radio left the server without one.
       Done: servermain::stationAmp - a profile's own amp, else the one amp
       another profile names - so the amp stays configured whatever radio
       is selected; a switch that keeps the same amp keeps its connection
       (configureRfkit returns early: no request dropped mid-way). Only the
       radio that owns the amp keys it (webServer::setAmpOwnedByRig: rig TX
       status, the Flex interlock and kickFast are ignored for another
       radio). The RADIO row of the splash, power-off and Disconnected
       screens has an AMP button (shown without a RADIO list too) that
       opens /amp.
    c. User, 2026-11-17: with the amp kept across radios (89b), anyone
       signed in on another radio would have kept the RF2K-S awake. Now
       (webServer::updateAmpAwake) it is woken and kept awake for a
       signed-in user only while the radio it belongs to is selected or
       from an amp page; with another radio selected it is only read and
       its own sleep timer runs. Polling still stops 30 s after the last
       browser (IdleGraceSecs), as before.
    d. User, 2026-11-17 (screen recording, Aether layout): the TX CONTROLS'
       TUNE button jumped a line each time it was pressed. The AMP applet's
       hint line ("Key TUNE first, then TUNE") was there only while not
       transmitting, so keying TUNE made the applet a line shorter and
       moved everything under it. Done: the line is always there (a fixed
       15 px, one line, empty when there is nothing to say).

88. "Powering on, please wait" spins for ever (user, 2026-11-16, screen
    shot of the IC-9700; small). A radio that never answers Power On left
    the spinner up with nothing to do but reload. Done: 30 s after Power On
    with no power state from the server the spinner goes, Power On / Connect
    LAN come back and the screen says "<radio> did not answer in 30 s.
    Check that it is in standby with Network Control on, then try again or
    choose another radio." (the RADIO row stays).

87. DISCONNECT releases the radio with other browsers on (user,
    2026-11-16; small). A radio nobody uses must not stay held by the
    server: until now DISCONNECT released it only for the last signed-in
    browser, and with another tab or PC open the radio stayed connected.
    Done: leaveSession releases whenever the radio is connected, except
    from a guest or while another browser is transmitting (the release
    would cut that over; leaveResult keyedBy, "the radio stays: X is
    transmitting"). The other browsers get {type:'radioReleased', by} and
    their power-off screen reads "Radio released by X" with Connect LAN and
    the RADIO choices. A browser that connects afterwards reopens it
    (--on-demand), as before. The confirm reads "RELEASE? N others on".
    A radio switch already closes the previous radio (punch list 73).
    tests/test_flex.py test_disconnect_button_releases updated.
    b. Not from another user (user, 2026-11-16): the release happens only
       when every other signed-in browser on belongs to the same user (or
       login is off). With a different user on, only this browser leaves
       and the radio stays (leaveResult otherUsers, "the radio stays with
       amy"); the confirm reads "LEAVE? N other user(s) keep(s) it". When
       that user's last browser closes, --on-demand releases it as before.
       tests/test_web_login.py test_disconnect_leaves_radio_to_other_user.

86. IC-9700 on the LAN: login fine, CI-V silent (user, 2026-11-15/16 logs;
    small). The 9700 (direct, 192.168.25.217, CI-V A2) logged in, opened its
    CI-V and audio streams, then never answered; Power On did nothing. The
    radio is reachable from Icom's own utility. The server's radio list
    names each radio's CI-V address ("CIV: a2", the 7300 "CIV: 94"), but
    icomUdpHandler stored it (civId) and nothing used it: with the CI-V
    address on auto (0) the identify probe and the power-on frame went to
    the broadcast 0x00, which a radio in standby does not act on.
    Done: icomUdpHandler emits haveCivAddress for the chosen radio;
    icomCommander::receiveLanCivAddr uses it while the address is still 0
    and no reply has come (a --civ / RigCIVuInt setting still wins). Log:
    "LAN: the server gives CI-V address 0xa2 for this radio - ...".
    Also: icomUdpCivData::watchdog's "already warned" flag was a function
    static shared by every stream, so after a silent stream the next
    radio's watchdog stayed quiet; now a member. Possibly related to 84.
    Not testable here (no 9700 mock with standby); check the next log for
    the line above, then "Got Radio" and replies from a2.
    b. 1.0.150 log (2026-11-15 21:02): the address is used (probe and
       power-on "fe fe a2 e1 ..."), the audio stream runs, and still not one
       CI-V byte comes back. Diagnostics: icomUdpCivData logs "Received I am
       ready", the first CI-V data, and every 5 s while silent what was sent
       (frames, open requests) and received on the stream by packet type,
       so the next log shows whether the radio acknowledges the open at all.
    c. 2026-11-16: wfview on the same PC shows the same thing (login and
       audio, no CI-V), while the radio's owner controls it from home with
       Icom's Remote Utility. So not FlexWeb's code; the difference is the
       path (this PC reaches 192.168.25.217 through a Tailscale subnet route;
       the radio sees it as 192.168.25.131) or the client. Next: Remote
       Utility from this PC over the same path, and how the owner connects.
    d. Found (user, 2026-11-16): wfview works once its CI-V address is set
       to A2 instead of Auto - this IC-9700 never answers the 19 00
       transceiver-ID query (no reply at 0x00 or at A2 in any FlexWeb log),
       and Auto waits for exactly that answer. Fix: when the LAN server's
       CI-V address is a known default address (a rig file has it),
       icomCommander::receiveLanCivAddr takes the model from it (setRigID,
       the same path as --civ) instead of querying; an unknown address still
       probes there. Log: "LAN: the server gives CI-V address 0xa2 for this
       radio (IC-9700) - using it without the ID query".
    e. 1.0.156 log (2026-11-15 21:54): the model loads from A2 at once,
       polling starts, audio runs, and the CI-V stream still gets nothing
       (37 s, 342 open requests, no retransmit request, no data). The
       difference from wfview: the guard in icomUdpCivData::send only
       waited for "I am here" (remoteId set), so a CI-V frame (16 44, at
       14.121) went out 25 ms before the radio's "I am ready" (14.146),
       ahead of our open request - it took the first inner sequence
       number, and the radio never opened the stream. 86d made polling
       start earlier, so the window was always hit; with Auto the 19 00
       probe could land in it the same way, which fits wfview failing on
       Auto too, and fits 84 (one reply, then silence, after a switch).
       Fix: send() drops frames until "I am ready" is in and the open
       request has gone (gotReady), as wfview orders it. Check the next
       log for "icomUdpCivData: first CI-V data from the radio".
    f. 1.0.158 log (2026-11-15 22:18): the gate works (one frame held
       back before "I am ready") and the radio is still silent on CI-V for
       41 s, Power On included. So 86e was not it. The CI-V stream code is
       now compared with upstream wfview (gitlab master, 2026-11-02): the
       same apart from FlexWeb's logging and the gate. Diagnostics: the
       silence report counts the radio's control packets by type, and the
       first 12 packets each way on the CI-V stream are logged in hex
       ("CI-V stream sent / sent open / received #n"). Also wanted: wfview
       with A2 on this PC again, with its log, to confirm it still gets
       CI-V now (rules out the radio being in standby / its LAN CI-V off).
    g. 2026-11-16, a Claude session on the user's PC: wfview (CI-V A2)
       and wfweb.exe (--civ 0xa2) run one at a time against the 9700 under
       a pktmon capture of UDP 50002. Both get login and audio, both send
       byte-for-byte the same open requests and CI-V frames (only session
       IDs and sequence numbers differ), and the radio answers neither: no
       CI-V data, no reply to any open request. The earlier wfview success
       was not repeated (its earlier runs used another address). So the
       radio side, not FlexWeb: next a power cycle of the 9700 and its
       CI-V / remote settings (SET > Connectors > CI-V, the USB/LAN ->
       REMOTE transceive address). No code change; 86e/86f stay (86f's
       hex dump shows the radio's answers in the next log).

85. No RADIO menu on the Disconnected screen (user, 2026-11-16, screen
    shot; small). After DISCONNECT (punch list 30) the screen offered only
    RECONNECT, which comes back to the same radio; choosing another radio
    took a browser refresh to reach the splash's list.
    Done: the Disconnected screen carries the RADIO choices (the same
    .radio-choices row as the splash and the power-off screen) when the
    server has several radios. A tap reconnects; a radio other than the
    last one is selected (selectRadio) once the reconnected socket's
    rigInfo is in (radioPickAfterReconnect), the current one just
    reconnects. With --on-demand the server opens the last radio on that
    connect and the switch then closes it, as a switch from the page does.

84. Icom LAN: after a RADIO switch the next radio's CI-V stays silent
    until the server is restarted (user, 2026-11-15, 1.0.146; medium,
    diagnosis open). 20:12 log: start on the IC-9700 (direct LAN, login,
    audio and "I am here" on the CI-V stream, but no CI-V data - the 9700
    probably off), switch to the IC-7300 via the Acer's RS-BA1 server:
    login, audio and CI-V "I am here" again, one CI-V reply 220 ms after
    the power-on command ("Valid response while rigPoweredOn=false"),
    then "CIV Watchdog: no CIV data received for 2s" and silence. Stop +
    start the server, IC-7300 first: it works. Same pattern at 19:24/
    19:31 (7300 -> 9700 -> 7300, then a fresh start that also failed).
    To find: whether the server-side session of the previous radio or
    something carried across switchRadio (queue, power-probe state,
    icomUdpCivData sequence / retransmit state, the "power off" state
    from the first radio) keeps the next radio's CI-V from flowing.
    Reproduce against two mock_radio.py instances: the first answers the
    login but never CI-V, switch, the second must identify within 5 s.

83. Icom LAN login refused: the page is not told, the probe never stops
    (user, 2026-11-15, 1.0.142 log; small). IC-9700 direct over a
    Tailscale route: "I am here" / "I am ready" from 192.168.25.217, then
    "Invalid Username/Password" - and nothing more. servermain::
    receiveError only logs it; the page shows a radio that never comes
    up, and "Searching for rig via LAN" (CI-V 19 00) goes on every
    500 ms for as long as a browser is open, on a link that has no
    session. Wanted: the error reaches the page ({type:'rigError'},
    "IC-9700 refused the user name or password - check MENU > SET >
    Network > Network User1 on the radio") and the probe stops until the
    next connect / RADIO switch. The launcher already shows it
    (LanLoginFailed). Same for a login that gets no answer at all
    (2026-11-15 19:24 log: IC-7300 via the Acer, "Sending login packet"
    and then silence for 28 s, no line saying so): after ~5 s without a
    login reply, log "LAN: <host> answered but did not reply to the
    login" and tell the page. Test: mock_radio.py answering a wrong
    login, and one that never answers the login.

82. Launcher kept "Rig: FLEX-6400" after the page's DISCONNECT (user,
    2026-11-12, 1.0.142; small). The server had released the Flex
    ("Web: DISCONNECT by ... releasing the radio", "disconnectLan()
    closing rig LAN session", no Flex traffic after), but LogParser only
    knew the on-demand timer's "On-demand: no browser for" line, so the
    status stayed on the rig-model hint, in green. Done: the
    "disconnectLan() closing rig LAN session" line - every release of a
    network rig goes through it (on demand, DISCONNECT, eviction) - is
    RigReleased too: "released, waiting for a browser". Test:
    tests/launcher_test.cpp.

81. TX meter refresh on polled rigs: Po fastest (user, 2026-11-11; small).
    IC-7300 over LAN, from the code: one command every 70 ms, the
    Highest slot every other one (140 ms). While keyed the slot rotates
    S, Po, SWR, ALC (plus COMP / Vd / Id if the second TX bar shows one),
    so Po refreshes every ~560 ms (~700 ms). wfview drops the S meter on
    PTT and polls Po alone by default (~140 ms); wfweb polled all four
    always. Wanted: while transmitting, no S meter poll, and Po every
    other Highest turn with SWR / ALC (/ the second-bar meter) sharing
    the turns between - Po ~280 ms, SWR and ALC ~560 ms each. Back to
    the S meter alone at unkey. In webServer::setTxMeterPolling /
    applyTxMeterPoll (posted, never from inside receiveCache); a .rig
    file that polls a meter itself keeps its poll; -S and the Flex
    untouched. Test: extend tests/test_meter_polling.py (no S meter reads
    while keyed, Po at least twice as often as SWR, S meter back after
    unkey).

80. IC-7300 TX audio level cannot be adjusted (user, 2026-11-11, 1.0.139/
    140, RS-BA1 LAN; small; diagnosis open). Screenshot: TX CONTROLS with
    USB MIC 56 %, LVL -23 dBFS. That slider sends setMicGain ->
    funcUSBModLevel (IC-7300.rig 1A 05 00 65, range 0-255, get + set) - the
    rig file and the server path look right. To tell apart: the slider
    springs back (the rig refuses / the read-back differs), the radio's
    level does not change (Remote Utility's own TX level, the PC's
    "Microphone (USB Audio CODEC)" level, or DATA OFF MOD not USB), or LVL
    does not move (LVL is the browser mic before the radio - USB MIC is the
    radio's gain after it and never moves LVL). Needs: what "cannot adjust"
    looks like, and a server log of one slider move (rigTraffic shows the
    1A 05 00 65 frame and the reply).
    Done (user asked for a local mic adjustment like the Flex's): PC MIC
    row in TX CONTROLS on every radio but the Flex, -10..+30 dB, applied
    in the browser's capture worklet before the audio is sent, so the
    radio, the recorder and LVL all see the scaled audio. A device
    setting, kept in this browser only (localStorage wfMicLocalDb, not in
    PAGE_PREF_SCOPE). USB MIC stays the radio's USB MOD level.

79. Tone control: + / - do nothing on the IC-7300 (user, 2026-11-11, screen
    recording; small). The panel read the rig (all 0) but a set never
    reached it: IC-7300.rig (and IC-7300MK2.rig) declare the 12 bass /
    treble items with Min=0 Max=0, and icomCommander::getCommand refuses
    a value outside the rig file's range without a word, so only "0"
    could be sent and the read-back put the panel back. Fixed: Max=10 on
    those 24 entries (TBW was already 0-2); setToneCtl now logs a warning
    when a value is outside the rig file's range. Other rig files with
    these items: none.

78. Tone controls on the page (user, 2026-11-07; medium). The IC-7300's
    MENU > SET > Tone Control / TBW is all in its rig file (via 1A 05)
    and the server can already set and read it - only the page is
    missing; wfview defines the commands with no control, wfweb 0.9.5
    has none.
    a. FUNC > TONE, built from the connected rig's caps: TX Bass / Treble
       for the current mode (SSB / AM / FM, -5..+5), SSB TX bandwidth
       WIDE / MID / NAR (16 58); RX Bass / Treble and HPF / LPF for the
       current mode (SSB, AM, FM, CW HPF/LPF). Read back from the rig,
       so the panel shows what is set; a key the rig file lacks is not
       shown (IC-9700 from its own rig file).
    b. Flex: its 8-band TX and RX equaliser (eq txsc / rxsc) in the same
       panel.
    c. Not in any rig file: the TBW edge frequencies of WIDE / MID / NAR
       (1A 05 menu items) - add to IC-7300.rig / IC-9700.rig if wanted.
    Tests: the panel against the mock IC-7610 / IC-7300 rig caps (keys
    present / absent), a set reaching the mock as the right 1A 05 frame.
    Done (2026-11-10, user "Go"): a - server kToneCtls (bass / treble TX
    + RX for SSB / AM / FM, SSB TBW), rigInfo toneCtls = what the rig file
    declares, getToneCtls (read when the panel opens - not polled),
    setToneCtl {key, value} + read-back, live "toneCtl" updates. Page:
    FUNC > TONE CTL, the panel for the current mode family (-5..+5 steps,
    TBW WIDE / MID / NAR). IC-7300 only so far: IC-9700.rig has none of
    these menu items (its 1A 05 numbers must be checked against the 9700
    manual before they are added - a wrong number would change another
    setting). b - already there: FUNC > EQ (the Flex's 8-band RX / TX EQ).
    c and HPF / LPF not done.

77. Speech compressor controls (user, 2026-11-07; small-medium). Port
    wfweb 0.9.4's #147 (FlexWeb is on 0.9.3): FUNC COMP tile, GAIN COMP
    level row (0-10 as on the radio, funcCompressorLevel 14 0E), a
    "COMP n" tile on the spectrum while on (hasCompressor / hasCompLevel
    in rigInfo, setCompressor / setCompLevel commands). Its digital-TX
    hold: COMP off for FlexWeb's own FT8/FT4, JS8, TUNE, FreeDV / RADE,
    packet and SSTV overs in USB / LSB and back on after
    (holdCompressorForDigitalTx / releaseCompressorHold) - only in SSB,
    never switched on if it was off, an operator COMP press during the
    over wins. Also its fix in the same release: the first PTT after
    connecting could be lost (the periodic status read deleted a pending
    set). Flex: PROC on/off + level (transmit speech_processor_enable /
    speech_processor_level) on the same tile and row.
    b. Later, optional: a browser / server-side TX compressor and EQ for
       any rig (wfview's TX audio processing: Dyson compressor +
       equaliser on the mic audio before it is sent).
    Tests: wfweb's #147 tests ported; the hold on the mock rig (COMP off
    at key, back at unkey, untouched when it was off).
    Done (2026-11-10, user "Go"): server - rigInfo / rigConnected
    hasCompressor / hasCompLevel, status + updates compressor / compLevel,
    setCompLevel (14 0E, 0-255). Page - FUNC COMP tile (level 0-10 or
    ON / OFF), GAIN COMP row, "COMP n" spectrum readout in USB / LSB; the
    data-mode hold is FlexWeb's clean receive path (modeCleanApply /
    Restore): COMP off while FT8 / FT4, JS8, FreeDV / RADE or SSTV is open,
    back after, never in FM, a COMP press meanwhile wins. The Flex keeps
    its PROC tile (already held off for FM / FreeDV). Not done: packet
    (its panel is not a clean-path profile), 77b, the first-PTT fix
    (FlexWeb's queue differs - not seen here).

76. Page settings per radio and per user (user, 2026-11-06; medium).
    Today the page keeps its view settings in the browser's localStorage
    (52 keys: wfSpeed, wfPalette, wfSpectFill, wfScopeRef, wfScopeMode,
    wfSpecSplit, wfScopeSync*, meter face, audio buffer, NR choice ...):
    one set per browser, shared by every radio, and a different set on the
    phone, the Mac and the shack PC. The operator switches Flex / IC-7300 /
    IC-9700 from the RADIO menu (item 73) and wants each radio to come back
    as it was - a 50 kHz Flex scope at MID is not what the 7300's 115200
    baud scope wants - and the same settings on every device he signs in
    from.
    a. Server-side store, keyed user x radio profile: QSettings("wfweb",
       "pageprefs") [<user>/<profile>] (guest: read-only, the operator's
       defaults). Sent in rigInfo as pagePrefs; the page writes back with
       {cmd:'setPagePrefs', key, value} debounced (~1 s), not on every
       drag. Not a guest command.
    b. Two scopes per key, decided per key in one table in index.html:
       per radio (scope span, ref, speed, palette, fill, split, mode, sync
       trim, meter face, filter / NR choice) and per user only (look:
       AETHER / CLASSIC, layout, keyer TONE, recorder options). Device-only
       stays in localStorage (audio buffer learned for this network, the
       scope-sync delay measured on this machine).
    c. Load order: server value for this user + radio, else this
       browser's current localStorage value (first run migrates it up),
       else the default. A setting changed on one device shows on another
       at its next page load (no live push needed; the RADIO switch
       reloads anyway).
    d. Server CLI single-radio: the profile key is the rig model, so a
       plain --lan / USB setup gets the same per-user memory.
    Tests: a node sim of the key table (scope per key, migration, guest
    read-only) and an e2e on the two-radio mock (test_radio_switch):
    waterfall speed set on the Flex, switch to the Icom (default speed),
    switch back (the Flex's speed), a second user sees their own.
    Done (2026-11-10, user "Go"): QSettings("wfweb","pageprefs")
    u/<user>/radio/<radio>/<key> and u/<user>/all/<key> (no login = "_";
    radio = the RADIO menu's profile, "default" on a one-radio server).
    rigInfo pagePrefs {radioKey, radio, user} (not to guests);
    setPagePrefs {radio, user} (null deletes). Page: PAGE_PREF_SCOPE (16
    per radio incl. band memory, 12 per user); localStorage.setItem /
    removeItem are wrapped at load so the page's own writes of those keys
    go up 1 s later; applyPagePrefs writes the server's values in and
    reloads once when they differ (15 s guard), uploads what the server
    lacks (first run / new radio); a RADIO switch flushes first. Device
    keys (audio buffer, codec, devices, volume, sync / FT8 latency) and
    the logs stay in the browser. Test: test_radio_switch (Flex setting
    stays with the Flex, the user's look follows to the Icom). Not done:
    guests seeing the operator's settings (they keep their own).

75. IC-7300 / Icom LAN interface review against wfweb 0.9.5 and wfview
    (user, 2026-11-06). FlexWeb is on wfweb 0.9.3; upstream wfweb's Icom
    code (icomcommander, the UDP classes, rigcommander) is unchanged since,
    apart from FlexWeb's own fixes (71, 72, 74); the IC-7300 .rig is ahead
    of wfview's (fixed-scope edge table, Meters\38 241 not wfview's 2410).
    wfweb 0.9.4 / 0.9.5 are modes (RTTY + DeepRTTY, DeepCW, CW paddle, SSTV
    on slowscan's decoder) - separate merge question. Findings for the
    operator's RS-BA1-over-Tailscale 7300 (1.0.117 log, 47 min):
    a. RX audio holes: on sustained network lateness icomUdpAudio drops
       one 20 ms packet in six ("Latency sustained -> flushing audio",
       nothing is flushed - wfview's flushAudio() is commented out); 112
       hard gaps in 47 min, in the packet-loss bursts. The browser's
       rx-jitter buffer already absorbs lateness (resample, crossfaded
       skip at a quiet moment): in the web build log, do not drop.
    b. Local RX playback: icomUdpAudio opens the PC's default output for
       RX as wfview's desktop does ("Output Cannot initialize audio
       device" here; where it opens, the server PC plays the rig). The
       browser is the RX sink: none, as 72 did for TX (externalRx).
    c. Shutdown / on-demand release waits for the UDP thread for ever
       (udpHandlerThread->wait()); wfview now waits 3 s, then forces it.
       With --on-demand and a lossy WAN this is the hang to avoid: port
       wfview's bounded wait.
    d. WAN tuning: rx / tx latency 150 ms (prefs) for a path with ~2000
       retransmit requests in 47 min; a launcher field (LAN audio buffer)
       so a WAN user can give the rig link 300 ms.
    e. Not FlexWeb's to change: scope 4 frames/s at the 7300's FAST - the
       CI-V path is the 7300's 115200 baud USB serial on the man-cave PC
       through Remote Utility, shared with every command; and any
       client's voice depends on Remote Utility's 7300 Mic device (72).
    Biggest gain without code: FlexWeb on the man-cave PC (as a client of
    Remote Utility on 127.0.0.1, or on the 7300's USB with Remote
    Utility's 7300 entry disconnected): the lossy UDP hop becomes the
    browser's WebSocket, which the page's jitter buffer is built for.
    Done (2026-11-06, user "Go, 75 first then 73"): a - logged at most
    every 10 s, not dropped, in the web build (-S keeps the drop); b -
    audioSetup::externalRx, no local playback device; c - stopUdpThread
    Bounded, 5 s then forced, both stop paths; d - --lan-buffer 50-1000 ms,
    [LAN] AudioBufferMs, launcher "Audio buffer" (0 = 150). Also found and
    fixed: startAudio() reran after the 30 s audio watchdog and started a
    second ping timer and a second TX keepalive (double TX stream); the TX
    thread setup named the RX thread (a null dereference once there is no
    RX thread). Not covered by a CI test: the late-network path and the
    forced stop (the mock answers at once); launcher test covers d.

74. IC-7300 S meter refresh (user, 2026-11-06; small). Measured in the
    user's 1.0.117 log: S meter 2.4 readings/s (every ~420 ms), scope 3.8
    frames/s. The S meter is polled (CI-V 15 02; the 7300 does not push
    it) at Highest, which comes every other 70 ms tick - but Po, SWR and
    ALC were also polled at Highest all the time (servermain, for every
    rig), so in receive, where they read zero, each of the three got one
    slot in three. Done: Po / SWR / ALC only while transmitting
    (webServer::setTxMeterPolling, from PTT and the rig's TX status,
    posted out of receiveCache); in receive the S meter alone, ~140 ms
    (~7/s). Faster still (every tick, ~14/s) is possible over LAN but
    shares the RS-BA1 link with tuning commands - not done. Test:
    test_meter_polling (no Po / SWR reads in receive, Po while keyed, gone
    after unkey).

73. One server, several radios, chosen on the page (user, 2026-11-05;
    medium). The operator has a FLEX-6400 (LAN / SmartLink), and an
    IC-7300 and an IC-9700 on one RS-BA1 server (Tailscale). Today one
    server = one radio; three servers work but cost 3x the CPU and their
    login cookies clash (one cookie per host, not per port).
    a. Radio profiles in the settings file: name, transport (Flex LAN /
       SmartLink / Icom LAN / USB) with its address, user, password, LAN
       radio (item 71), and per-profile extras - the amplifier (b), audio
       device, CI-V address. The launcher edits the list; the CLI flags
       still make a one-profile list as today.
    b. The RF2K-S belongs to the Flex profile only: polled, woken and
       shown (FUNC > AMP, the side-column amp section, top-bar AMP chip,
       scope readout) only while that profile is the active radio. Today
       --rfkit applies to whatever rig is connected - the 7300 log showed
       the amp polled and "keyed" on every 7300 over.
    c. Page: a RADIO menu (top bar / FUNC) listing the profiles, the active
       one marked; picking one unkeys first (PTT, TUNE, digi TX stopped),
       releases the rig (as --on-demand does) and connects the chosen one;
       every browser follows, with a "switched to <radio> by <user>" line.
       Guests cannot switch. Refused while another user is transmitting.
    d. Per-profile state: NR choice, scope settings, band memory, last
       frequency / mode come back with the radio; the logbook is shared,
       each QSO keeps its own rig.
    e. Same RS-BA1 server, other radio (7300 <-> 9700): one UDP session,
       setCurrentRadio, no new login.
    f. No radio connected until a browser is (user, 2026-11-05): the server
       starts with no rig session at all - no Flex client, no RS-BA1
       login, no amp polling. The first (non-guest) browser connects the
       last radio used (remembered in the settings; the first profile on a
       fresh install), or the page shows the RADIO menu if there is none.
       The last browser leaving releases the rig after the --on-demand
       grace (default 30 s), as today; a guest alone never connects one.
       So the RADIO menu only switches while someone is on.
    Tests: mock Flex + mock Icom LAN (two radios) in one server; switch
    Flex -> 7300 -> 9700 -> Flex: no command reaches the old rig after the
    switch, PTT never left keyed, amp messages only while the Flex is on,
    the page's rigInfo follows.
    Interim (no code): launch the 7300 / 9700 with the launcher's
    amplifier field empty, so the amp is not polled for them.
    Done (2026-11-06, user "Go, 75 first then 73"): a, b, c, f.
    include/radioprofile.h - a profile is one --radio "k=v;..." (name,
    type flex / smartlink / icomlan, host, user, pass, radio, amp, buffer,
    port, audioport; \; and \\ escapes; tests/radioprofile_test.cpp).
    With profiles, servermain::loadProfiles takes the last used
    ([Radios] Last) or the first, forces --on-demand (30 s if not given);
    switchRadio closes the commander and its thread (closeCurrentRig:
    closeComm, null caps through the web thread, thread stopped in 5 s),
    applies the profile, the amp (configureRfkit with the profile's amp,
    empty = none) and the name tag, opens the new rig. Web: selectRadio
    {index} (not for guests; refused while anyone is keyed, radioRefused),
    radioSwitching / radioSwitched to every browser, rigInfo radios +
    radioIndex. Page: FUNC > RADIO and a tap on the rig tag open the RADIO
    panel; on radioSwitched every page reloads. Launcher: "RADIO menu"
    tick - the Flex (LAN or SmartLink, the Flex amp) plus one Icom LAN
    profile per name in the LAN Radio field ("IC-7300, IC-9700", the Icom
    LAN amp). Test: tests/test_radio_switch.py (mock Flex + mock IC-7610,
    Flex -> Icom -> Flex, the amp follows the Flex, the old rig goes
    quiet). Not done: d (per-profile state), e (7300 <-> 9700 on one
    RS-BA1 session - today a new login, a few seconds), USB profiles.
    First test (user's 1.0.123 log, Flex -> Icom): the 7300 never
    answered. The commander's first ID probe left at 50.440, 12 ms before
    the CI-V stream's "I am here": stamped rcvdid 0, the RS-BA1 server
    discarded it, asked for it again ~40 times a second, our retransmits
    (the same bytes) were discarded too, and every later frame was held
    behind it - a race in any Icom LAN start, likelier after a switch.
    icomUdpCivData::send / icomUdpAudio::sendTxPayload now send nothing
    before the server's stream id is known. The page then showed "Radio is
    powered off" with no way back: the RADIO choice is now on the start
    and power-off screens too. The launcher gave the Icom entry the amp
    (the one amp field on screen is the current transport's): in RADIO
    menu mode only the Flex gets one. Two Icom entries need the LAN Radio
    field filled ("7300, 9700"); empty = one entry, the server's first.

72. IC-7300 over RS-BA1: TUNE works, voice TX silent (user, 2026-11-05;
    small; diagnosis open). USB MOD level 50 %. FlexWeb sets DATA OFF MOD
    to USB on MIC (no LAN input on a 7300; RS-BA1's Remote Utility feeds
    the rig's USB codec). icomUdpHandler disabled TX audio without a word
    when the server offered no TX sample rates; it now logs either "LAN:
    <radio> offers no transmit audio ..." or the RX / TX rates and codecs
    in use. Next: the user's log of one MIC press + one over - "Set DATA
    MOD OFF to USB for web mic", "LAN mic TX - first PCM frame", and the
    new audio line - decides between browser, FlexWeb and the RS-BA1 PC
    (Remote Utility TX audio device = the 7300's USB Audio CODEC, user
    rights).
    Cause found in the user's 1.0.111 log (FlexWeb side all fine: DATA
    OFF MOD -> USB, mic peaks -2 dBFS, "LAN mic TX - first PCM frame"):
    icomUdpAudio also opened a local capture device for TX (wfview's
    desktop path) - the PC's default input, "Line 4 (Virtual Audio
    Cable)", silent - and sent it on the same TX stream as the browser's
    audio, interleaved, at double the packet rate on one sequence counter.
    Fixed: audioSetup::externalTx (set unless -S): no local capture, the
    web server is the only TX source; also no more web TX lost when the
    30 s RX-audio watchdog drops the local capture. Test: test_lan_tx_audio
    (mock_radio now records TX audio packets and answers the audio port's
    handshake).
    1.0.115 (user, 2026-11-05): still no voice. Log: local capture off,
    server offers TX (0xff01, 48 kHz codec 4), mic peaks -3..-9 dBFS,
    DATA OFF MOD = USB acknowledged (1a 05 00 66 03 -> FB, reads back 03),
    test_lan_tx_audio passed on CI (packets on the audio port). So the
    audio reaches the RS-BA1 server PC and stops there or is not played
    into the 7300's USB codec. Added: "LAN TX audio: N packets, M bytes
    (T ms of audio) sent to ip:port" every 5 s while sending. To check on
    the server PC: Remote Utility's transmit audio device = Speakers (USB
    Audio CODEC); that device enabled, not muted, level up in Windows; the
    user's rights; and whether Icom's own RS-BA1 Remote Control (or
    wfview) transmits voice through the same server.
    Compared with upstream wfview (wf-group/wfview 0985685, 2026-09-27):
    the packet building, ident, sequence, 1364-byte split, stream request
    and codec handling are identical. The one difference: wfview's TX
    stream never stops (its mic is captured all the time), FlexWeb's ran
    only while keyed. A server that plays into the USB codec only once a
    steady stream runs would key with no voice. Now icomUdpAudio keeps the
    stream running with clock-paced silence after 250 ms without browser
    audio (LPCM 16-bit). test_lan_tx_audio checks the silence between overs
    at real time, the voice once with no silence inside the over.
    1.0.117 (user, 2026-11-05): still no voice. The log now proves the
    sending side on the user's PC: "LAN TX audio: ~500 packets, ~480 kB
    (2.3-5 s of voice, the rest silence) sent to 100.74.78.87:50003" per
    5 s - real time, continuous. The server offers TX rates 0xff01, which a
    wfview server never does (icomserver.cpp offers 0x8b01): it is Icom's
    RS-BA1 Remote Utility. FlexWeb now sends what wfview's client sends.
    Next, on the server PC (user): Windows Sound > Playback, "Speakers (USB
    Audio CODEC)" level meter while transmitting from FlexWeb - moving =
    Remote Utility plays it into the 7300 (then the rig side), still = it
    does not (Remote Utility's TX audio device / user rights); and Icom's
    RS-BA1 Remote Control or wfview as a client through the same server.
    Cause found (user's photo of Icom Remote Utility, 2026-11-06): the
    "IC-7300 Man Cave" entry has Speaker = Mic = ICOM_VAUDIO-1 (Icom
    Virtual Audio) - the "IC-9700 12252" entry's own Virtual Audio device -
    instead of the 7300's USB Audio CODEC (Mic = the device Remote Utility
    plays the client's TX audio into). The two entries are cross-wired, so
    no client's voice reaches the 7300. Not FlexWeb's to fix: in Remote
    Utility set the 7300's Mic to "Speakers (USB Audio CODEC)" and Speaker
    to "Microphone (USB Audio CODEC)" (the 7300's codec), then restart it.
    No port forwarding needed: Tailscale carries 50001-50003. Alternative:
    FlexWeb on the man-cave PC on the 7300's USB (COM4 + codec) directly.
    Open until the user confirms voice after the Remote Utility change.

71. RS-BA1 with two radios never connects (user log, 2026-11-05, 1.0.110;
    small). Over Tailscale (100.74.78.87) the server answered, logged in
    and listed "IC-7300 Man Cave" and "IC-9700 12252", then nothing: with
    more than one radio wfview opened a selection window
    (requestRadioSelection), which the headless server does not have, so
    no stream was requested and the CI-V ID query repeated for ever.
    Done: icomUdpHandler picks the radio - [LAN] Radio / --lan-radio /
    launcher "Radio" field (number from 1 or part of the name, case-
    insensitive; a name that matches none connects to none and says so),
    else the first; the log lists the radios and which is used; a busy
    radio is reported "in use by". Untested against a real RS-BA1 server
    (no two-radio mock); the next log should show "LAN: the server has 2
    radios ... - using 1" then "Got Radio 0".

70. NR ladder misfires on the operator's PC (1.0.110 log, 2026-11-05;
    small). NNR Standard averages 43 % of real time there, Premium 280 %.
    a. After every over NNR resumed and stepped up to Premium in the same
       millisecond (the step-up read the first block's near-zero load), and
       Premium at 280 % put the audio behind until it stepped down again
       (15:52, 15:54, 15:59). Now: no step-up in the first 10 s after a
       start or a TX gap (pause() restarts the clock), and none at all once
       Premium was measured slower than real time ("choose Premium again to
       retry").
    b. The NR2 fallback fired on a load spike (EMA 86 %) with the audio not
       behind. Now it needs the audio really behind (> 200 ms) as well.
    No automated test (flexRxDsp needs the server's audio types); check the
    next log: no "back to Premium" right after "NNR on", no "NR2 takes
    over" unless the audio is passed through or behind.

69. RS-BA1 / LAN address as typed (user, 2026-11-03 logs; small). The
    address "--lan mancave1.hopto.org" (and "http://.../") failed as
    "Invalid hostname" with no hint, and an address that did resolve but
    got no reply (port forwarding) left the log silent.
    Done (2026-11-05): include/lanhost.h cleanLanHost (servermain::
    tidyLanHost logs what it removed; a ":port" becomes the control port
    unless --lan-control is given), icomUdpHandler logs "LAN: no answer from
    host:port (ip) after N s - check ..." at 5 / 15 / 30 s, then every 30 s.
    tests/lanhost_test.cpp (test_cpp_units.py).

