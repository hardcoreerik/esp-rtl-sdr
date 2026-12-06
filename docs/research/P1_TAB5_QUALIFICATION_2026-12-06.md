# P1 EP0 Execution Engine & Prepared PLL Plans — Tab5 Qualification (2026-12-06)

## 1. Tested Revisions, Builds, and Bench Identity

- **Repository:** `hardcoreerik/esp-rtl-sdr`
- **Published P1 (`research/p1-ep0-execution-engine`):** `455979465415b3d58bdbf2ca3ca8bec78ebee07b`
- **Qualified P0 (`fix/p0-retune-recovery-handoff`):** `6208f01ec020507ede93fe5e68ba8bd24f11d6d0`
- **Merge base:** `abe6a83e2826cd74b34bf9a94ff71b9b62a234d9`
- **Local P0+P1 qualification branch (`local/qual-p0-plus-p1`):** `8f7f376262a43ce0c4c76209c1eb8fca2c313cf4` (clean cherry-pick of `110ff74`, `64de456`, `2e5f144`, `f4ad0ad`, `4559794` onto `6208f01`)
- **ESP-IDF:** `v5.5.4-dirty` (`735507283d5b2f9fb363a1901172dbd9e847945d`, dirty SDIO diff SHA-256 `FC75DE3734CDDD203E965A03603E00E8B21908EE686693224885FA41E55B4F9F`)
- **Board & Receiver:** M5Stack Tab5 (`ESP32-P4` rev `v1.3`, `COM17`, `USB\VID_303A&PID_1001`), `RTL-SDR Blog V4L` (`blog_v4l_r828s`, `usb=root`, `serial=00000001`, bias tee OFF)
- **Conducted RF Fixture:** FISH Ball PlutoSDR Rev.A (`fw_version v2.3`, `serial b0d85d89da56de55b2ee997b00499360`, `ip:192.168.1.228`), `TX1 -> cable -> 30 dB attenuator -> V4L` (no antenna).
  - Headless stationary pilot: `453.050 MHz` (`LO = 452.800 MHz`, `+250 kHz` complex CW at `2.4 MS/s`, `-6 dBFS`, `atten_db = 60.0` + `30 dB` pad, estimated `-77.0 dBm` at dongle).
  - Calibrated IQ sign & baseband offsets: `+` sign, `oa = 49835 Hz` at `453.000000 MHz`, `ob = 37310 Hz` at `453.012500 MHz` (`oa - ob = 12525 Hz`, matching the R828S fractional PLL step `57 * 219.7265625 = 12524.4 Hz`).

### Built Image & Config Hashes (SHA-256)

| Artifact | Binary SHA-256 | `sdkconfig` SHA-256 | Notes |
|---|---|---|---|
| Published P1 benchmark (`build-p1`) | `F0D09EF25DE1672B2096338C64CD919E36408D358E9AE481F7D99BEB3728F50C` | `F2BFB1C6EE2B3D0D2ADA8C86AF95CF97E8AD31414B7AE559D28A9FB5469B49BE` | `418,912 B`, `CONFIG_ESP_RTL_SDR_P1=y`, USB-Serial/JTAG console |
| Integrated `P0+P1` benchmark (`build-p0p1`) | `3168DF1BD0D8955B11323A3C739F359...` | `F2BFB1C6EE2B3D0D2ADA8C86AF95CF97E8AD31414B7AE559D28A9FB5469B49BE` | Adds benchmark-only same-block `guarded_rf_us` |
| Full normal OrcSDR `P0+P1` (`build-orcsdr-p0p1`) | `3081AE1B9EF55F539F1F4486E6BF31E22D9F0FAE8D2F0787F361C8AC804F9955` | `6C3A0C849B6E68A23A2E8B1F7024F1E9837823D4DAB613ED37A2C018FCF5E835` | Screen/LVGL ON + minimal lab `RTL_DV ACQ EP0 SYNC\|PROGRAM` selector |
| Standalone P0 OrcSDR reference | `0C729E5A8DC298FBB0D48561B17801F4B3C8AD0B088BA92944D6D032BDD090EA` | — | Screen/LVGL ON, `6208f01` driver |

---

## 2. Harness Controls (#1–#5) & Wire-Level Equivalence

All five harness controls passed before scoring P1:

1. **Correct-channel control (`4x4096`, `EP0 SYNC`, `oa=49835, ob=37310`):** `4/4 PASS` (`ctrl1-calibrated-pass.log`, `metadata_us p50 = 73.842 ms`, `rf_us p50 = 103.151 ms`; initial `16384`-byte confirm scored `>= 0.85` vs `0.0000` rival on both A and B).
2. **Negative controls + restore (`EP0 SYNC`):**
   - Swapped offsets (`--tones 37310 49835`, pilot ON): **FAIL** `0/4` (`ctrl2a-swapped-neg.log`, RF rejected while metadata/generation passed).
   - Muted pilot (`--tones 49835 37310`, Pluto muted): **FAIL** `0/4` (`ctrl2b-muted-neg.log`, `rf_us=-1`).
   - Restored fixture: **PASS** `4/4` (`ctrl2c-restored-pass.log`, `metadata_us p50 = 73.584 ms`, `rf_us p50 = 103.093 ms`).
3. **Timing sensitivity:**
   - Synthetic `+15.000 ms` replay shift: exact `+15.000 ms` on `metadata_us`, `guard_passed_us`, and `rf_us` with `n=10` unchanged.
   - Physical `4x4096` vs `4x16384` (`10` hops each, `EP0 SYNC`): `metadata_us p50` shifted `73.781 ms -> 175.744 ms` (`+101.963 ms`).
4. **Parser integrity:** `6/6` negative synthetic fixtures (missing hop, duplicate hop, failed `BENCH END`, wrong target, wrong generation, missing RF witness) flagged `FAIL` (`control-self-test.txt`).
5. **Mode identity & `DIAG ON` wire equivalence:**
   - **Published P1 (`4559794`):** `453000000/453012500` (`10` hops, `178/178` ops) and `27000000/30000000` HF route boundary (`4` hops, `85/85` ops): **`0` dropped trace rows, `0` setup/write/attempt/usb/result mismatches** across `SYNC` vs `PROGRAM` and `SYNC` vs `PREPARE` (only dynamic R828S status register `0x01` readback bytes differed). `SYNC` reported `programs=0`, `PROGRAM` reported `programs=4` (10 hops) / `200` (50 hops), and `PREPARE` reported `plan_hits=1` per hop (`50/50`).
   - **Integrated `P0+P1` (`8f7f3762`):** Same `178/178` + `85/85` `DIAG ON` comparisons yielded **`0` dropped trace rows and `0` mismatches**.

---

## 3. Result Set 1 — Published P1 (`4559794`, Headless `4x4096`, `GUARD 10000`)

4 paired boots × 50 hops alternating `SYNC <-> PROGRAM` (`PREPARE OFF`, `DIAG OFF`, `TRACE OFF`), plus 2 paired boots × 50 hops `PROGRAM (PREPARE OFF)` vs `PROGRAM (PREPARE 453000000 453012500)`. All `15/15` boots (including 3 × 10-hop sanity runs) passed `100%` with `0` errors, `0` stale/invalid/recovery blocks, `0` slot starves, `0` ring overruns, and `internal_free = 290,352–290,384 B`.

| Metric (mean of 4 boot medians, 200 hops/arm) | `EP0 SYNC` | `EP0 PROGRAM` | Paired Delta (`PROGRAM - SYNC`) | `SYNC` p95 / max | `PROGRAM` p95 / max |
|---|---:|---:|---:|---|---|
| `control_us` (ms) | `65.706` | `65.190` | **`-0.516 ms` (`-0.79%`)** | `66.051 / 86.870` | `65.281 / 86.280` |
| `metadata_us` (ms) | `73.690` | `73.145` | **`-0.545 ms` (`-0.74%`)** | `74.189 / 94.896` | `73.458 / 94.101` |
| `guard_passed_us` (ms) | `132.546` | `131.941` | **`-0.605 ms` (`-0.46%`)** | `133.137 / 153.980` | `132.581 / 153.540` |
| `rf_us` (ms) | `103.104` | `102.506` | **`-0.598 ms` (`-0.58%`)** | `103.659 / 124.492` | `102.993 / 124.089` |
| `phase.drain_us` (ms) | `29.987` | `29.994` | `+0.007 ms` | — | — |
| `phase.tuner_us` (ms) | `24.885` | `24.447` | **`-0.438 ms`** | — | — |
| `phase.frontend_us` (ms) | `7.118` | `7.050` | `-0.068 ms` | — | — |
| `phase.fifo_us` (ms) | `3.357` | `3.341` | `-0.016 ms` | — | — |
| `phase.resume_us` (ms) | `0.283` | `0.286` | `+0.003 ms` | — | — |
| `phase.rx_obs_us` (ms) | `8.050` | `8.034` | `-0.016 ms` | — | — |

- **Cold (`i=0`) / Warm (`i>=1`) `metadata_us` p50:** `94.592 / 73.690 ms` (`SYNC`) vs `93.999 / 73.145 ms` (`PROGRAM`); `A->B / B->A`: `73.756 / 73.667 ms` vs `73.161 / 73.143 ms`.
- **Prepared plans (`2x50` hops, `plan_hits=50/50`):** `metadata_us p50` delta `+0.063 ms` (pair 1) and `-0.059 ms` (pair 2); `tuner_us` `-0.005` / `-0.010 ms` — **neutral**.
- **Witness-vs-guard observation:** In unmodified `4559794`, `rf_us` (`~102.5 ms`) fired before `guard_passed_us` (`~131.9 ms`) on `50/50` hops per boot.

---

## 4. Result Set 2 — Integrated `P0+P1` (`8f7f3762` on `6208f01`)

### Software Gates
- Windows MSVC Debug CTest: **38/38 PASS**
- WSL ASan/UBSan CTest (`UBSAN_OPTIONS=halt_on_error=1`): **38/38 PASS** *(note: `-Wall -Wextra -Werror` fails only on two unused symbols `hf` and `frontend_band_name` in generated `ep0_equivalence.cpp`)*
- `check_api_docs.py`: **PASS** (`126` symbols); `test_nooelec_runtime_trace.py`: **PASS** (`37,930` checks)

### Headless `4x4096` Paired Pilot (`2x50` `SYNC <-> PROGRAM` + `1x50` `PREPARE`, with same-block `guarded_rf_us`)

| Metric (mean of 2 boot medians, 100 hops/arm) | `EP0 SYNC` | `EP0 PROGRAM` | Paired Delta (`PROGRAM - SYNC`) |
|---|---:|---:|---:|
| `control_us` (ms) | `65.716` | `64.689` | **`-1.028 ms`** |
| `metadata_us` (ms) | `73.671` | `72.723` | **`-0.948 ms`** |
| `guard_passed_us` (ms) | `132.457` | `131.494` | **`-0.963 ms`** |
| `rf_us` (ms) | `103.081` | `102.008` | **`-1.072 ms`** |
| `guarded_rf_us` (same block `GUARD_PASSED` + valid RF tone) | `161.964` | `161.091` | **`-0.873 ms`** |

`PREPARE` vs `PROGRAM` (`1x50` hops, `plan_hits=50/50`): `metadata_us` `72.349 -> 73.068 ms`, `guarded_rf_us` `160.812 -> 161.227 ms` (neutral within boot jitter).

---

## 5. Result Set 3 — Full Normal OrcSDR (`3081AE1B`, Screen/LVGL ON)

40-call conducted DMR range scan (`444.95–445.05 MHz` @ `12.5 kHz`, `4x4096`, `metadata=1 grace=2 guard=10000 interval=280`, `seed=1`, `reuse=off`, `atten=60 dB + 30 dB pad`).

| Metric | Standalone P0 (`0C729E5A`) | `P0+P1 SYNC` (`3081AE1B`) | `P0+P1 PROGRAM` (`3081AE1B`) |
|---|---:|---:|---:|
| `RTL_DV_ACQ_EP0` (`programs / subs / waits`) | n/a | `0 / 0 / 0` | **`5,320 / 21,726 / 5,320`** |
| Caught & Identified (of 40) | `9/40` | **`11/40`** | **`11/40`** |
| By call length (`1.32 / 2.04 / 3.48 / 6.36 s`) | `0 / 3 / 4 / 2` | `0 / 4 / 5 / 2` | `1 / 1 / 4 / 5` |
| Heard (`dmr_ev > 0`) | `30/40` | `29/40` | `22/40` *(aborted `b1` `20/28`)* |
| Missed: never heard / heard-no-hold | `10 / 21` | `11 / 18` | `18 / 11` |
| Wrong-channel / silent `idle_holds` | `0 / 0` | `0 / 0` | `0 / 0` |
| `seen_s` (onset to hold) median / p95 | `4.00 / 4.80 s` | `3.90 / 4.00 s` | `3.20 / 6.30 s` |
| Median quiet visit / passes | `300 ms` / `140` | `294 ms` / `143` | **`290 ms` / `147`** |
| `RTL_DV_ACQ_PHASE` `tuner` median | — | `24.468 ms` | `24.352 ms` (`-0.116 ms`) |
| `RTL_DV_ACQ_PHASE` `request_to_iq` median | `83.4 ms` *(rx-only)* | `84.232 ms` | **`83.488 ms`** (`-0.744 ms`) |
| `RTL_DV_ACQ_PHASE` `request_to_guard` median | — | `101.585 ms` | **`100.819 ms`** (`-0.766 ms`) |
| `usb_errors / ring_drops / gaps / loss / crashes` | `0 / 0 / 0 / 1 / 0` | **`0 / 0 / 0 / 0 / 0`** | **`0 / 0 / 0 / 0 / 0`** |

- **Paired catches (`trial 0..39`):** both `[10, 16, 30, 32]`; `SYNC`-only `[0, 8, 13, 15, 25, 31, 36]`; `PROGRAM`-only `[5, 9, 11, 12, 20, 33, 35]`.
- An earlier `PROGRAM` attempt (`orcsdr-p0p1-prog-b1`) aborted at trial `28/40` (`7` caught, `20` heard, `0` USB errors/ring drops) due to a Python serial-poller `ValueError` when an `ESP_LOG` line interleaved into `RTL_DV_STATUS`; the poller was patched and `orcsdr-p0p1-prog-b2` completed `40/40`.

---

## 6. Gate Verdicts

1. **Harness sensitivity:** **PASS** (Controls #1–#5 passed; calibrated `+` IQ sign `49835/37310`).
2. **Published P1 (`4559794`) wire equivalence:** **PASS** (`178/178` + `85/85` `DIAG ON` ops, `0` dropped rows, `0` write/setup/error mismatches).
3. **Integrated `P0+P1` (`8f7f3762`) software & wire equivalence:** **PASS** (`38/38` Win + WSL ASan/UBSan; `178/178` + `85/85` `DIAG ON` ops, `0` mismatches; minor generated-file `-Werror` warning in `ep0_equivalence.cpp`).
4. **Headless latency (`4x4096`):** **PASS — small real improvement** (`-0.545 ms` on `4559794`, `-0.948 ms` on `8f7f3762`; `PREPARE` neutral within `±0.06 ms`).
5. **RF validity:** **PASS** (`100%` witness pass rate; same-block `guarded_rf_us` improved `-0.873 ms` on `8f7f3762`).
6. **Full-firmware catch accuracy (`3081AE1B`, screen/LVGL ON):** **NEUTRAL / PASS (no regression)** (`11/40` vs `11/40`, `0` false holds, `0` USB errors/ring drops; secondary `EP0 PROGRAM` mix/real-capture/silent-false-lock sweep not run before bench release).
7. **Readiness for longer testing:** **READY**, but low ROI for scanner call-catch rate: the driver is no longer the bottleneck (`~83–84 ms` request-to-IQ, `~290 ms` visit); reducing missed calls requires scanner hold-on-sync/dwell promotion in OrcSDR (`11–18` heard calls per 40 did not promote to holds).
