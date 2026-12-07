# PROJECT_TRUTH — esp_rtl_sdr

**Authoritative current-state document.** When other docs disagree, this file
wins for *what is true right now*.

Same discipline as [TheOrc PROJECT_TRUTH](https://github.com/hardcoreerik/TheOrc):
claims need evidence labels; oversell is a bug; retract rather than spin.
The [status terminology](docs/STATUS_TERMINOLOGY.md) separates implemented device profiles from specific physical acceptance and calibration claims.

Snapshot date: **2026-12-06** (v0.99; hardware evidence retains its original dates)
Version: **0.99.0** (pre-1.0). Blog V4, V4L, V3c and Nooelec SMArt V5 profiles are implemented, with documented M5Stack Tab5 streaming/control and receiver RF evidence across the OrcSDR and standalone programs. The E4000/XTR profile is likewise **implemented and ESP32-P4 hardware-tested**: dated COM39 records include FM/RDS, multi-rate IQ, physical offset comparisons and bounded restart/hotplug exercises. Complete band, gain, endurance and RF-calibration acceptance remains open, and results from earlier candidate firmware do not certify 0.99.0 in every configuration. Absolute gain calibration, analog passbands, loaded bias-tee current and LF reception at all endpoints are not broadly measured. See the dated evidence entries and [receiver profiles](docs/PROFILES.md); support implementation and measurement coverage are separate claims.
The five active receiver references are [V4](docs/BLOG_V4_PROFILE.md), [V4 Lite](docs/BLOG_V4L_PROFILE.md), [V3/V3c](docs/BLOG_V3_PROFILE.md), [Nooelec SMArt V5](docs/NOOELEC_V5_PROFILE.md) and [E4000/XTR](docs/E4000_PROFILE.md).
The **E4000 profile is implemented** with model-specific probe, zero-IF tuning, IQ streaming, a captured manual gain ladder and tuner AUTO. The October 31 Tab5 records include FM audio/RDS, multi-rate IQ and bounded offset/lifecycle testing; remaining physical acceptance is explicitly scoped below. **Maintainer-confirmed in OrcSDR (2026-11-04):** E4000 works at frequencies its tuner supports. A dashboard targeting an unreachable band (e.g., AM broadcast without an appropriate converter) may open but OrcSDR does **not** send an invalid tune. This is a valid frequency-capability guard, not a failed integration; no E4000 HF reception is implied.

Local repo: `F:\Ai\ESP_RTL_SDR\`  
Remote: **https://github.com/hardcoreerik/esp-rtl-sdr**  
Open-source honesty: [docs/AI_DEVELOPMENT_DISCLOSURE.md](docs/AI_DEVELOPMENT_DISCLOSURE.md) ·
[docs/DOCUMENTATION_STANDARD.md](docs/DOCUMENTATION_STANDARD.md) ·
[SECURITY.md](SECURITY.md) · [CONTRIBUTING.md](CONTRIBUTING.md)

**Review gap map (2026-08 external review):** [docs/REVIEW_GAPS_2026-08.md](docs/REVIEW_GAPS_2026-08.md)

---

## Development honesty (read this first)

| Fact | Truth |
|---|---|
| Human maintainer | Erik / hardcoreerik — product direction, lab, release authority |
| How code is written | **AI-assisted** (Claude, Codex, Grok Build); human owns outcomes |
| Professional audit team | **No** — single maintainer + multi-AI review, not a firm |
| librtlsdr port? | **No** — clean-room measured Blog V4 path; different API |
| Production maturity | **0.x early** — API can still grow; fail-closed is a goal, not a warranty |
| Formal security audit | **None** |
| Stand-alone re-soak from this tree on P4 | **Still open** — procedure/template ready ([docs/SOAK.md](docs/SOAK.md)); filled log not yet in tree |
| Full API reference (params/returns/examples) | **Implemented** — [docs/API_REFERENCE.md](docs/API_REFERENCE.md) |
| Intentional hardware scope documented | **Implemented** — [docs/SCOPE.md](docs/SCOPE.md) |
| Git tags + published releases | **Implemented** — driver tag `v0.99` identifies component version `0.99.0`; [releases](https://github.com/hardcoreerik/esp-rtl-sdr/releases) |

If marketing copy contradicts this table, open a `truth:` issue.

---

## Evidence labels

| Label | Meaning |
|---|---|
| **Hardware-verified** | Observed on named physical hardware and recorded |
| **Build-verified** | Compiles / present as artifacts without hardware claim |
| **Implemented** | Present in source; acceptance may still be open |
| **Planned** | Accepted roadmap work, not implemented |
| **Deferred** | Intentionally out of current milestone |
| **Provenance** | Measured under another project; tables copied here; re-soak open |
| **Formula** | RTL ratio math programmed; continuous P4 soak not claimed |

---

## What this project is

**esp_rtl_sdr** is a **stand-alone ESP-IDF USB Host driver** for **RTL2832U-class**
SDR dongles (general multi-dongle direction: shared RTL2832U USB silicon;
profiles for board/tuner differences). It delivers continuous **CU8 IQ** with a
fail-closed, **capability-driven** C API (no user dongle picker), and is evolving
into a **dongle nervous system** (intent, health, on-host passport) — not a
librtlsdr port.

Product vision: **`docs/VISION.md`**. Silicon / DS map: **`docs/SILICON.md`**.

---

## Current capability truth

| Area | State | Boundary |
|---|---|---|
| Lifecycle install/start/stop/uninstall | **Implemented** | |
| Continuous bulk IQ (multi-URB) | **Implemented** | Blog V4, V4L, V3c and Nooelec SMArt V5 have documented Tab5 streaming; standalone Nooelec tests passed on 2026-10-29. E4000 also has dated Tab5 FM/RDS, multi-rate IQ and offset/lifecycle tests, but complete current-release multi-band/long-soak acceptance is still open. |
| In-stream `retune_hz` | **Implemented** | Drain bulk before EP0; **async from callback** (0.7.3) |
| Metrics | **Implemented** | `get_metrics` |
| Continuous sample rates (hardware windows) | **Implemented** | 225001–300000 ∪ 900001–3.2M. quantize mirrors resampler bit 27 into bit 28 before reporting Hz (low band was ~2×; #24) |
| Recommended rate list | **Implemented** | `get_supported_rates` |
| Rate passport (`probe_rates`) | **Implemented** | On-device soak; needs P4+dongle run |
| Host unit tests (policy + profiles) | **Implemented** | `tests/host` — both registered suites run through CTest; CI on push |
| CI truth/version hygiene | **Implemented** | `.github/workflows/ci.yml` |
| ESP-IDF P4 compile CI | **Implemented** | `examples/p4_serial_smoke` idf.py build esp32p4 |
| Full USB/RF CI | **No** | Needs P4 + dongle (lab only) |
| E4000 profile | **Implemented / in-range OrcSDR operation maintainer-confirmed** | Nooelec XTR/E4000 identity, zero-IF tune/stream, PLL, manual gain and tuner AUTO are implemented. October 31 COM39 2.4 MS/s FM audio/RDS, separately recorded 960 kS/s and 3.2 MS/s IQ, six physical offset captures and bounded lifecycle tests are documented; on 2026-11-04 the maintainer confirmed valid in-range OrcSDR operation with out-of-range dashboard tunes refused. Complete gain calibration, band-edge characterization, hardware lifecycle and long soak remain open. Tuner bandwidth, software-switchable bias tee, direct sampling and HF upconverter are not exposed; **RTL digital AGC is implemented** (v0.9.5), distinct from tuner AUTO. The user-reported XTR hardware bias tee may be always-on and is not a software control. [E4000 profile](docs/E4000_PROFILE.md). |
| `apply_need()` intent presets | **Implemented** | FM/ADSB/WX/HF/MAX_STABLE/LISTEN |
| `get_health()` / `EVT_HEALTH` | **Implemented** | Poll + delivery emit (change/periodic) |
| Gain / bias public API | **Implemented (measured V4)** | CAP_GAIN + CAP_BIAS_TEE **on**; P4 re-soak open |
| Tuner AGC AUTO | **Implemented (measured 2026-08-26)** | CAP_GAIN_AUTO; `set_tuner_gain_mode(AUTO)`; P4 re-soak open |
| RTL digital AGC | **Implemented (measured 2026-08-26)** | CAP_RTL_AGC; additive `set_rtl_agc`; not tuner AUTO |
| Gain/AGC/bias getters | **Requested-state shadow** | Live setters are **async** (delivery-task EP0). `get_*` is not a hardware register readback. Smoke can prove API + IQ/metrics around transitions, not that every URB landed. |
| Callback reentrancy | **Fix in tree (unreleased)** | `ERR_REENTRANT` is calling-task only. Tab5 L4 run 1 hit false REENTRANT on app-task MANUAL while IQ callbacks ran. |
| R828D IF / SDR# Bandwidth | **No USB** (2026-08-26 capture) | Software-only; no CAP_IF_FILTER |
| set/get center freq, rate, ppm | **Implemented** | |
| Sync `read()` | **Implemented** | |
| Delivery modes BOTH/CALLBACK/READ + lazy pull ring | **Implemented** | 0.7.4; CAP_DELIVERY_MODE |
| Multi-device select | **Implemented** | pick-one candidate per handle |
| Concurrent multi-handle USB session | **Implemented; four-device application provenance** | Exclusive USB-address claims; shared host lifetime; identity/stats APIs. [OrcSDR Headless one-hour run](docs/Test_reports/FOUR_DONGLE_2560K_EXTERNAL_POWER.md): four devices at 2.56 MS/s, zero new observed IQ drops/USB errors. Network-only evidence; watchdog, RF/audio and replug acceptance remain open. Standalone driver-example re-soak remains separate. |
| Multi-rtl hardware harness | **Implemented** | `examples/multi_rtlsdr_test/` — Gates 1–6 procedure; no soak log in tree |
| Blog V4 filter `0bda:2838` | **Implemented** | Exact `RTLSDRBlog` / `Blog V4` only — never bare VID/PID |
| Nooelec NESDR SMArt v5 `0bda:2838` | **Implemented** | Exact `Nooelec` + product contains `NESDR SMArt v5`; serial is evidence, not a whitelist. I2C `0x34`; model bounds 100 kHz–1750 MHz; Q below captured 24 MHz cutoff. [Capture record](docs/captures/nooelec_v5_2026-09-30.md), [merge/acceptance notes](docs/nooelec_v5_merge_notes.md). |
| Nooelec cold tuning / variable IF | **Implemented; host profile verified and P4 source compiled** | Cold/reinitialized filter `d3/6b` with matching PLL/demod IF 3.570 MHz; explicit native bandwidth AUTO uses `c3/8f`, 1.815 MHz. v0.9.1 left the demod at 1.815 MHz while calculating the Nooelec PLL with 3.570 MHz; its +1.755 MHz effective RF shift is consistent with the user receiving 99.1 at dial 97.3. Physical before/after acceptance remains open. |
| Nooelec gain / AGC / bandwidth | **Implemented** | All 29 nominal native/FM gain pairs captured; AUTO preserves gain nibbles; RTL AGC includes settle read. Seven native bandwidth choices at 2.4 MS/s keep PLL/demod IF paired. No effective tuner gain or bandwidth claim in Q mode; setters reject it. No bias tee or HF upconverter capability. |
| Nooelec Q-route RF evidence | **Implemented / bounded RF reception evidence** | First-party PC captures define Q/NCO transition, and owner accepted 7.074 MHz FT8 reception through OrcSDR on 2026-10-09. Full LF/AM gain calibration and every-band P4 test remain open; 24 MHz PC boundary reported a tuner PLL-lock warning. |
| Blog V3 / V3c / R820T2 / R860 identity probe | **Hardware-verified** (2026-09-11) | Exact V3 descriptors or completed chip-id (`0x96`/`0x69`) after `run_demod_bringup()` fix; identified a real V3c unit (bare `RTL2838UHIDIR` descriptor) reliably across repeated cold-boot and hot-swap cycles |
| Blog V3 IQ streaming (device up, no crash) | **Hardware-verified** (2026-09-11) | Streams without crash across repeated V4↔V3-family hot-swap and cold-boot testing on a real V3c unit |
| Blog V3 tune accuracy | **Hardware-verified on V3c; gain remains separate** | Measured 28.8 MHz crystal; tuner PLL and RTL2832 demodulator matched at 3.570 MHz using official-capture `38/11/12`. The exact candidate received the expected stations at displayed 96.100 and 99.100 MHz; 99.1 locked matching RDS with +13 kHz auto-centering and zero drops. V3c reattach restored the matched IF and 99.1 RDS, and a battery-only cold boot received the saved station correctly (user-observed; no COM17 by design). Blog V4 repeated both frequencies with matching RDS and its unchanged 1.814972 MHz IF. A sampled V3c 96.1 serial status had not yet locked RDS. |
| Blog V3 gain accuracy | **Provisional / maintainer-unverified** | The current registry advertises manual gain, tuner AUTO, RTL digital AGC and software bias tee for this family. These are **implemented controls**, not a physical gain-calibration or bias-load safety claim across every V3 revision; PC V3c controls/no-load bias and RF acceptance are separately dated. Q direct sampling bypasses tuner controls. |
| Dual-core USB/delivery | **Implemented** | |
| Tab5 / Waveshare Blog V4 RF | **Provenance** | OrcSDR |
| Re-verify from *this* tree on hardware | **Planned** | |
| Gain / bias-T hardware | **Implemented** (tables from PC USBPcap) | Lab 2026-08-12; **not** yet Hardware-verified from *this* tree on P4; no multimeter DC |
| Blog V4 HF/LF upconverter path CAP | **Implemented / RF evidence is band-specific** | Exact-Hz RF requests down to 24 kHz and RF+28.8 MHz route are implemented. Physical 7.074 MHz FT8 through OrcSDR has been accepted on V4 (2026-10-09); LF below 500 kHz and other frequency-edge calibration remain unqualified. |
| Blog V3/V3c direct-sampling LF/HF | **Implemented / RF acceptance frequency-specific** | PC controls/IQ captured Q-route points from LF through 23.999999 MHz, and owner accepted 7.074 MHz FT8 through OrcSDR on 2026-10-09. Direct sampling bypasses tuner gain. Not every LF edge or signal quality has been qualified. |
| R828D stage gain / input / notches | **Planned** | |
| Adaptive USB URB | **Planned** | |
| Beacon ppm learn | **Planned** | |
| librtlsdr ABI | **Deferred** | Not a goal |

---

## Versioning truth

| Version | Meaning |
|---|---|
| OrcSDR **0.4.1** | Historical `rtl_sdr_v4_esp` |
| **0.5.0** | Rename + Phase 1 freq/rate/read |
| **0.6.0** | Phase 2: expanded rates list + ppm + multi-device |
| **0.7.0** | Continuous rates + need + health + passport + docs (vision/silicon/lab) |
| **0.7.1** | Host tests / CI spine expansion |
| **0.7.2** | Runtime hardening (STARTING, join, ring transactional, Kconfig) |
| **0.7.3** | True async retune from callback + `EVT_RETUNED` |
| **0.7.4** | Delivery modes BOTH/CALLBACK/READ + lazy pull ring |
| **0.7.5** | Measured Blog V4 gain ladder + bias-T SYS EP0; CAP_GAIN/BIAS on |
| **0.7.6** | Async mid-stream gain/bias (bulk-pause queue); stall retries; desktop-gap map |
| **0.7.7** | HF upconverter CAP (RF+28.8e6) |
| **0.7.8** | Measured Tuner AUTO + RTL digital AGC; IF filter USB-silent |
| **0.7.9** | Auto pull-ring shrink for no-PSRAM Tab5; task-local REENTRANT |
| **0.7.10** | Quiet USB soak + Tab5 P4 rev defaults (immutable; soak blocked by #11) |
| **0.7.11** | Smoke soak_drain 16 KiB buffer off the 4 KiB task stack (#11) |
| **0.7.12** | Smoke SOAK evidence is scoped to the drain window (not pre-soak ring overflow) |
| **0.7.13** | Public metrics_delta / health_from_window from metric snapshots (honest soak/app window) |
| **0.7.14** | stop_stream_internal drains live URBs (shared with pause) before free_bulk_pool; avoids Tab5 HCD assert on band-switch stop→start |
| **0.7.15** | Composed Blog V4 Cable-2/GPIO5/Bias-T/gain routing; physical GPIO and RF acceptance pending |
| **0.8.0-rc1** | Unified multi-dongle profiles (V4 + provisional Nooelec + provisional V3 stream); EXPERIMENTAL prerelease |
| **0.8.0-rc2** | Hotplug/lifecycle hardening and removal of V4-only board controls from provisional R820T2/R860 initialization; hardware acceptance pending |
| **0.8.0-rc3** | V3c cold-start and LF/HF acceptance |
| **0.9.0** | PC-measured V4/V4L/V3c controls, V4L HF route, V4L/V4 direct HF route, deferred device-close retry; V3c and V4L no longer provisional. Never tagged or published; first published as 0.9.1 |
| **0.9.1** | Live tuner-bandwidth frequency/passband fixes verified on V3c/V4L/V4; first published 0.9 release |
| **0.9.2** | Complete existing Nooelec SMArt v5 profile from independent PC captures; fix mismatched cold IF and preserve native gain/mode across retunes and HF returns. Host checks and P4 build verified; Nooelec P4 RF acceptance remains open |
| **0.9.3** | R820T2 RF mux / tracking-filter band select (Blog V3, Nooelec; V4/V4L above 28.8 MHz) from our own vendor-DLL captures; unplug, failed-enumeration and control-transfer recovery; Nooelec manual-gain restart and low-band rate fixes. Host checks and P4 build verified; Tab5 band spot checks and five-cycle unplug tests passed on all four dongles; hubs untested |
| **0.9.4** | Initial published E4000/XTR profile and independent host/control bring-up; early release label “experimental” is historical, not the profile's present-day implementation status. |
| **0.9.5** | E4000 RTL2832U digital AGC control and restoration of requested state before streaming ([PR #65](https://github.com/hardcoreerik/esp-rtl-sdr/pull/65)); physical acceptance remains evidence-bounded. |
| **0.9.6** | Interrupted-start disconnect/reattach recovery ([PR #69](https://github.com/hardcoreerik/esp-rtl-sdr/pull/69)); host regressions/CI and a bounded patch-assisted Tab5 receiver-swap observation. Installing this driver does not install OrcSDR-local ESP-IDF USB patches. |

---

## Test lab (available gear)

See **`docs/TESTING.md`** and honest hobbyist guide **`docs/LAB_HOBBYIST.md`**.

| Asset | Use |
|---|---|
| Blog V4 on P4 hosts | Primary IQ path |
| 2× Heltec V4 | Prior LoRa decode work; controlled digital RF |
| Baofeng UV-5R | FM / carrier stimulus (legal TX only; power risk) |
| Flipper Zero | Test tones / interferer / protocol toys |
| **TinySA Ultra** | Spectrum + weak generator; **relative** RF only |
| PC USBPcap/Wireshark | Phase 3 USB capture (hobbyist) |

**Lab posture:** hobbyist desk, not a cal chamber. Enough for USB + multimeter +
relative RF if claims stay labeled.

---

## Clean-room truth

- Blog V4 EP0 tables: independent measurement, not librtlsdr.  
- Rules: `docs/CLEAN_ROOM.md`.  
- DS / R820T2 PDFs: insight only; new features need capture or soak.

---

## Relationship to OrcSDR

Stand-alone driver. **Do not modify OrcSDR / OrcSDR_Waveshare** from this workspace
unless a task explicitly says otherwise.

---

## Hardware matrix (hosts)

| Host | USB | Dongle | State |
|---|---|---|---|
| ESP32-P4 Tab5 | HS | Blog V4 | **Provenance** |
| ESP32-P4 Waveshare | HS | Blog V4 | **Provenance** |
| ESP32-S3/S2 | FS | — | **Not claimed** |

---

## How to use this document

1. Update the snapshot date when truth changes.
2. Move Planned → Implemented only when source lands.
3. Move Implemented → Hardware-verified only when *this* tree is exercised on
   named hardware with a log reference.
4. `Roadmap.md` tracks direction; this file tracks what is true **now**.
5. Follow [docs/DOCUMENTATION_STANDARD.md](docs/DOCUMENTATION_STANDARD.md).
6. If a release oversold something, **retract in CHANGELOG** — TheOrc-style.

## Related truth docs

| Doc | Role |
|---|---|
| [docs/AI_DEVELOPMENT_DISCLOSURE.md](docs/AI_DEVELOPMENT_DISCLOSURE.md) | Who writes code; trust rituals |
| [docs/CLEAN_ROOM.md](docs/CLEAN_ROOM.md) | No librtlsdr source paste |
| [docs/SILICON.md](docs/SILICON.md) | DS / cousins; what we refuse |
| [docs/VISION.md](docs/VISION.md) | Direction (not all Implemented) |
| [docs/TESTING.md](docs/TESTING.md) | Lab gear disclosure |
| [SECURITY.md](SECURITY.md) | Vulnerability reporting |
| [CONTRIBUTING.md](CONTRIBUTING.md) | PR rules |

## Unreleased external-findings maintenance branch (2026-10-29)

**Implemented / host-verified:** USB teardown ordering/error retention, atomic
worker-exit gates, shared-session cleanup and partial-init rollback checks,
required transfer allocation before optional CPU rings, bounded internal auto
pull allocation, and explicit smoke board PASS/FAIL/SKIP profiles. Host CTest:
14/14 on Windows and Linux; existing Nooelec trace: 7990 checks. **Build-verified:**
ESP-IDF 5.5.4 and 6.1 ESP32-P4 smoke; 6.1 uses managed USB 1.6.0. No driver version,
tag, consumer pin or hardware evidence label was changed.

**Release blocked:** ambiguous empty device lists retain the USB host and return
an error, including no-dongle uninstall; enumeration-idle teardown, late attachment
and physical single/multi-dongle acceptance remain open. Failed uninstall retains
a cleanup-only handle; failed install can return one if rollback cannot complete.
AUTO clipping is unverified; no gain tables/defaults changed. Findings reported by
**Przemek Godek — https://github.com/pgodek**; fixes independently implemented,
no external implementation code reused. Full evidence, compatibility changes,
release-note draft and pending tests:
[2026-10-29 investigation](docs/reviews/EXTERNAL_DRIVER_FINDINGS_2026-10-29.md).

Nooelec NESDR SMArt v5 status: **Implemented**, per maintainer direction on
2026-10-29; not experimental/provisional. Evidence now includes the standalone
Tab5 smoke (45 baseline and 48 opt-in checks) on Nooelec. Separately, a Waveshare shared-host run used V4 plus a
V3/R820T2-profile receiver with independent rates, epochs, retune/restart/release
and zero reported metadata errors, known loss, USB errors or ring loss over
60 seconds; that shared run is not Nooelec evidence.
This does not claim calibrated gain, every RF band or every host configuration.
See `docs/acquisition-reliability/IMPLEMENTATION_REPORT.md` for exact scope.

Standalone acquisition refinement: Waveshare V4 + V3/R820T2 completed 900003ms with zero metadata/USB errors and successful final cleanup. The continuous 2.4-MS/s receiver crossed 4GiB (4320247806 delivered bytes); one known lost pair was reported. Retune/restart/peer-release passed. No lossless or physical RF clock/coherence claim. Details: [implementation report](docs/acquisition-reliability/IMPLEMENTATION_REPORT.md).

Subsequent reauthorized Tab5/Nooelec regression check: latest IDF5.5.4 default
46/46 and acquisition48/48; IDF6.1 acquisition48/48. All reproduced baseline
960kS/s quiet-window throughput with zero drops/overruns. IDF6.1's auto ring was
smaller (139264 versus245760bytes), so buffering-margin qualification remains.
[Exact regression evidence](docs/acquisition-reliability/COM39_REGRESSION_2026-10-29.md).

## 0.9.4 release boundary

E4000 gains and hardware offset are implemented; startup gain-history correction passed one fixed-14 dB raw restart pair (0.088 dB difference versus prior ~1.85 dB). Broader gain/AUTO serial smoke timed out; RF calibration and serial reliability remain open. Installed-device control reads now use the disconnect-safe mutex path. No SDK HAL patch is included or applied. Maintainer explicitly requested version/tag v0.9.4 despite the additive pre-1.0 API.

## Unreleased P0 research candidate (2026-12-05)
Host qualification: Windows and GCC Linux 35/35 CTest, 1M stress, 37930 mocked trace checks; ESP-IDF 5.5.4 benchmark compile/link passed. IDF 6.1 and physical acceptance outstanding. No released firmware or measured RF/throughput improvement is claimed. See HANDOFF.md and docs/research/P0_CONTROL_SYNCHRONIZATION_IMPLEMENTATION.md.


See [independent P0 qualification](docs/research/P0_FINAL_QUALIFICATION.md) for the candidate, host stress, sanitizers, native builds and outstanding device evidence.
