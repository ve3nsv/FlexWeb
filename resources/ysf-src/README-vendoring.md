# resources/ysf-src — YSF digital voice (punch list 100)

The C station behind FlexWeb's YSF mode ("digital voice, Yaesu System Fusion
compatible"). Built into the server by `wfweb.pro`; tested on its own by
`tests/test_ysf.py` (`tests/ysf_loop.c`, `tests/ysf_dn.c`, plain gcc).

| Path | Origin | Licence |
|------|--------|---------|
| `ysf/ysf_modem.c/.h`, `ysf/ysf_modem_tables.inc` | DM32-nxdn-p25 `src/ysf` (github.com/donttellmeimcute/DM32-nxdn-p25): C4FM modulator / demodulator at 8 kHz, 5/3 samples per symbol, RRC 0.2, Gardner timing, level and DC tracking | GPL-3.0-or-later |
| `ysf/ysf_frame.c/.h`, `ysf/ysf_tx.c/.h`, `ysf/ysf_voice.c/.h` | DM32-nxdn-p25 `core/ysf`: RadioFoundry pin e89121e9 plus the `integration/current` patch series (staged with its `tools/build_current.py prepare()`) | GPL-3.0-or-later |
| `fec/` (Golay, Hamming, IMBE 88), `air/air_syms.h`, `dmr/ambe/ambeFec.*` | RadioFoundry | MIT |
| `mbe/` (IMBE encoder / decoder, MBE synthesis and estimator), `dsp/fxp.h` | RadioFoundry, written from TIA-102.BABA; decoder tables from mbelib (`mbe/THIRD_PARTY`) | MIT (+ ISC tables) |
| `mbelib/` | szechyjs/mbelib: AMBE+2 decode for DN and V/D-1 (decode only) | ISC (`mbelib/COPYRIGHT`) |
| `ysf_host.c/.h` | FlexWeb: the whole station at 8 kHz — receive with its own frame sync and header look-back, DG-ID squelch, VW transmit (header, communication frames, terminator) | GPL-3.0-or-later |
| `p25/p25.h`, `p25/p25_unit.c`, `fec/bch63.*`, `fec/gf64.*`, `fec/rs63.*`, `fec/imbe_frame.*` | RadioFoundry d7e27d9a: P25 Phase 1 data units and their codes | MIT |
| `p25_host.c/.h`, `p25/p25_config.h` | FlexWeb: P25 station at 8 kHz (modem, framing, call tracking, transmit) | GPL-3.0-or-later |

All are compatible with FlexWeb's GPL-3. Keep every file's notice.

## FlexWeb changes to the vendored code

- `dsp/fxp.h`: MSVC shim — GCC attributes compile to nothing,
  `__builtin_clz` comes from `_BitScanReverse`, and C11's `_Static_assert`
  (unknown to cl.exe's default C dialect, CI 194) becomes a negative-size
  array typedef, so the check still holds (the Windows build compiles C
  with cl.exe).
- Every `.c` file: `#pragma optimize("", off)` under `_MSC_VER`. CI 193's
  Windows build hung in cl.exe's code generation (`/O2`) on the `ysf/` batch
  for over 40 minutes, where gcc takes under a second per file. The whole
  tree runs at 8 kHz, so unoptimized code costs nothing that matters; gcc /
  clang builds stay optimized.
- `ysf/ysf_voice.h`: `#include "../fec/imbe88.h"` (was relative to the tree
  root), so only `resources/ysf-src` goes on the include path and mbelib's
  `config.h` cannot shadow Dire Wolf's.
- `ysf/ysf_modem.c/.h`: an adaptive equalizer after the matched filter
  (`ysf_eq`: T/2 spaced, +-3 symbols plus an offset, a least-squares fit
  over the frame syncs of the last ~2 s and, at a tenth of the weight, the
  data decided with margin near them), with receive polarity found on the
  syncs (two in a row inverted flip it). The FLEX-6400's DFM audio through
  a 2 m transverter (2026-12-02) came out inverted with the eye closed
  (29 % symbol errors, no frame decoded); with it, every frame. The
  timing loop runs on the equalized output once the fit is solved, and the
  levels are the fit's. Output lags the matched filter by 3 symbols; after
  an acquisition the 3 lagging symbols take no part in it. Data joins the
  fit only after a sync that came out on its levels; a sync off the fit's
  level (0.7-1.4x) rescales the taps; each acquisition restarts the outer
  level from the fit's; a symbol swing far under the levels held reacquires
  (a quiet over after loud open-squelch noise).
  `ysf_demod_copy_eq` / `ysf_demod_polarity` / `ysf_demod_set_polarity`.
- `ysf_host.c/.h`: the header look-back's demodulator takes the main one's
  equalizer; `ysf_host_rx_polarity` / `ysf_host_set_rx_polarity`; transmit
  `invert` (the modulation upside down, for a radio that inverts it).
- `p25/p25.h` / `p25/p25_unit.c`: the unit layer only; the framer's, the call
  layer's and trunking's parts are left out. `fec/gf64.h` and `fec/rs63.h`
  include `p25/p25_config.h` in place of the firmware's `config.h`.
- The test programs `loop.c` / `dn.c` moved to `tests/ysf_loop.c` /
  `tests/ysf_dn.c`; `loop.c` no longer writes to a fixed path
  (`YSF_LOOP_OUT=<file>` instead), `dn.c` checks its arguments.

## Limits

- P25 is C4FM only (no LSM / CQPSK simulcast, trunking, Phase 2 or
  decryption). Checked against four recordings of real transmissions (not in
  the repo), not yet against a
  Flex. Transmit: the spectrum and peaks match those recordings; not yet on
  the air.
- Transmit is VW only (full-rate IMBE). DN transmit needs an AMBE+2 encoder;
  none is vendored (punch list 100e).
- The AMBE+2 codec has a history of patent claims; mbelib decodes it. Noted
  for the user in punch list 100.
- Checked on the air only against a recorded Yaesu DN over (decoded first
  try); not yet against the Flex DFM path (punch list 100d).
