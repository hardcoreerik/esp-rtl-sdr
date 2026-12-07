# What happened to the DMR calls the scanner heard?

In the two completed full-UI runs, SYNC heard 29 calls and identified 11. PROGRAM heard 22 and identified 11. That leaves 18 and 11 calls, respectively, with DMR evidence and no identification. The poller recorded zero holds on all 29 of those arm/trial observations. The logs narrow the next investigation to the transition from decoder evidence to a scanner hold.

Both arms used OrcSDR build `3081AE1B`, 445.000 MHz truth, the same 40-call schedule and seed 1. The interrupted PROGRAM run is excluded. See the [Tab5 qualification report](P1_TAB5_QUALIFICATION_2026-12-06.md) for the fixture and driver revisions.

## Call duration

| Nominal call | Calls per arm | SYNC heard / identified | PROGRAM heard / identified |
|---|---:|---:|---:|
| 1.32 s | 10 | 4 / 0 | 2 / 1 |
| 2.04 s | 10 | 5 / 4 | 1 / 1 |
| 3.48 s | 10 | 10 / 5 | 9 / 4 |
| 6.36 s | 10 | 10 / 2 | 10 / 5 |

All ten 6.36-second calls generated decoder evidence in both arms. SYNC identified two and PROGRAM five. For 2.04-second calls, SYNC heard five and identified four; PROGRAM heard and identified one. The direction changes by call length in this single replay.

## Trials with decoder evidence and no hold

Each cell gives the decoder event increment, followed by the first serial status poll that showed the increment (local time / sampled MHz). A dash means the trial did not meet this column’s heard-without-hold criterion. The channel reported at poll time can already be on the next visit. It cannot establish the channel or time of the first decoded burst.

| Trial | Call length | SYNC | PROGRAM |
|---:|---:|---|---|
| 0 | 3.48 s | — | 11 events, 13:35:30 / 445.0000 |
| 4 | 6.36 s | 21 events, 13:15:47 / 445.0000 | 19 events, 13:36:18 / 445.0000 |
| 5 | 6.36 s | 21 events, 13:16:06 / 445.0000 | — |
| 7 | 1.32 s | 9 events, 13:16:31 / 445.0000 | — |
| 9 | 3.48 s | 10 events, 13:16:53 / 445.0000 | — |
| 11 | 3.48 s | 18 events, 13:17:23 / 445.0000 | — |
| 12 | 6.36 s | 21 events, 13:17:35 / 445.0000 | — |
| 13 | 3.48 s | — | 10 events, 13:38:21 / 445.0000 |
| 14 | 3.48 s | 11 events, 13:18:05 / 445.0000 | 11 events, 13:38:36 / 445.0000 |
| 15 | 3.48 s | — | 20 events, 13:38:51 / 445.0000 |
| 17 | 6.36 s | 20 events, 13:18:47 / 445.0000 | 17 events, 13:39:19 / 445.0000 |
| 19 | 6.36 s | 21 events, 13:19:16 / 445.0000 | 21 events, 13:39:47 / 445.0000 |
| 20 | 6.36 s | 23 events, 13:19:28 / 445.0000 | — |
| 22 | 3.48 s | 14 events, 13:19:56 / 445.0000 | — |
| 23 | 2.04 s | 3 events, 13:20:08 / 445.0000 | — |
| 26 | 1.32 s | 2 events, 13:20:43 / 445.0000 | — |
| 29 | 1.32 s | — | 6 events, 13:41:48 / 445.0000 |
| 31 | 3.48 s | — | 11 events, 13:42:10 / 445.0000 |
| 33 | 3.48 s | 16 events, 13:22:09 / 445.0000 | — |
| 34 | 6.36 s | 21 events, 13:22:23 / 445.0000 | 20 events, 13:42:55 / 445.0000 |
| 37 | 1.32 s | 18 events, 13:22:51 / 445.0000 | — |
| 38 | 6.36 s | 18 events, 13:23:00 / 445.0000 | 26 events, 13:43:35 / 445.0000 |
| 39 | 1.32 s | 7 events, 13:23:17 / 445.0000 | — |

## Timing and attribution limits

The capture assigned events using the difference in cumulative decoder counters before transmission and after its observation window. For each completed arm we checked trial order and call durations against the truth manifest, summed the increments (618 SYNC, 778 PROGRAM), verified monotone serial counters, matched the final totals, and located the first status poll within each nonzero trial counter interval. The identified flag counts an increase in the decoder identity counter. The per-trial records do not contain a decoded identity tuple to independently compare against every truth identity.

The serial wrapper stored wall time to one second. The per-trial records give on-air duration and first observed hold delay when there was a hold. They lack a shared high-resolution timestamp for RF onset/end, first decoder evidence, dwell expiry, and the decision to promote or leave. These data cannot distinguish a late burst just before dwell expiry from an early burst that failed promotion criteria. To distinguish those mechanisms, record visit ID, channel, monotonic timestamp, dwell deadline, decoder evidence and hold decision/reason on the same timeline as the generator edges. Compare the same trial IDs across multiple matched boots.

## Input fingerprints

Files are in the qualification evidence directory under `logs/`. SHA-256 fingerprints allow independent replay without publishing raw serial sessions.

- `orcsdr-p0p1-truth-seed1.json` — `b07d33dfd84ef57dedd676c38ff04ccd9944a71e7e5ce555774b1674a2bfd374`
- `orcsdr-p0p1-sync-b1.jsonl` — `00744d2179c75b65b30e77f657363f72d0ba9a6a56ce418b59bf88d228f985b3`
- `orcsdr-p0p1-sync-b1-tab5-serial.log` — `cb4df2aed3484445f1224351247287779602a5dd7ec938c83902cb2511a54d21`
- `orcsdr-p0p1-prog-b2.jsonl` — `d1b699f274639c8e9012f96ddd9f8d6980b0a6f9513896df381fb9dc14d06938`
- `orcsdr-p0p1-prog-b2-tab5-serial.log` — `808cf200398778a9578a45b86a82ca6021587800ca7e7ebdafbe6175f5ae1e67`
