# resources/rade-text-v2 - the callsign in RADE V2

FreeDV's text channel for RADE V2: a callsign (up to 32 characters) in LDPC(112,56)
blocks, one bit per modem frame, repeated all through the over. Taken from
freedv-backend 2.0.0 (github.com/freedv/freedv-backend, commit 43761e3,
`src/pipeline/`), the code freedv-gui 3.0 runs, so both ends agree. BSD 2-Clause;
the notice is in every file.

| File | Origin |
|------|--------|
| `rade_text_v2.cpp/.h` | `rade_text.cpp/.h` |
| `ldpc_code.h`, `HRA_56_56.h` | the same names, unchanged |

FlexWeb's changes to `rade_text_v2.*`: functions and types renamed
(`rade_text_*` -> `rade_text_v2_*`, so that they live beside V1's `src/rade_text.c`),
`std::mutex` for freedv-backend's audio spin lock, its logging compiled out, the bit
error statistics off by default.
