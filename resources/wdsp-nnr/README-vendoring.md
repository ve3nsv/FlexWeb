# WDSP NNR subset (FlexWeb)

Neural Noise Reduction from WDSP 2.10 (Warren Pratt, NR0V; GPLv2 or later,
see LICENSE), TAPR/OpenHPSDR-wdsp commit
`b02d5bac675dd2f33ec2bab2b339f79a597c47dd`, as vendored by AetherSDR
(`third_party/wdsp/upstream`). Only the NNR block is built:

- `nnr.c`, `nnr.h`, `nnet_profile.h`, `nnr_model_0.c` (Standard), `nnr_model_1.c` (Premium) — unmodified.
- `nnet.c` — FlexWeb speed changes (marked "FlexWeb"), the same sums in
  another order: `run_conv2d` / `run_convt2d` go through `nnr_gemm` (a
  4 x 8 register-blocked matrix product; WDSP's innermost loops ran over
  the 5 kernel taps or wrote to every second output bin, and did not
  vectorise), the GRU and DPRNN matrix-vector products through
  `nnr_matvec` (4 rows, four interleaved sums). About 2x faster for both
  models (Premium 40 % -> 19 % of real time on one core of a 2.3 GHz
  Xeon, 48 kHz); the output matches the original to -157 dB (rounding).
  On an update, re-apply them or check the speed again.
- `nnet.c`, `nnet.h`, `nnio.c`, `nnio.h` - the network runs in single
  precision (`nnr_real`, in nnio.h), which is how the models are stored;
  WDSP widened it all to double. The normaliser's sums, the deep filter and
  everything in nnr.c stay double. About 40 % less processor again (Premium
  20 % -> 12 % of a core here, off-air SSB at 48 kHz); the output matches
  the double version to -131 dB, below 16-bit audio. Build with -O2: gcc 13
  at -O3 vectorises `nnr_gemm` the wrong way round and is slower than double.
- `comm.h` — FlexWeb shim replacing WDSP's comm.h: allocation, the `complex`
  sample type, a silent `dprintf`, and dummy `rxa[]` / `ch[]` so the RXA
  wrappers in nnr.c compile (they are never called).
- `fftw3.h`, `fftw_shim.c` — the four FFTW calls nnr.c makes, as a radix-2
  real FFT (NNR's transform is 512 points), so no FFTW dependency.

`src/nnrfilter.cpp` drives one NNR object directly, as AetherSDR's
`NnrFilter` does. To update: copy the files above from a newer WDSP and check
that nnr.c still uses only what comm.h / fftw3.h provide.
