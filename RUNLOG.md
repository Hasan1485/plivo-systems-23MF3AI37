# RUNLOG — The Flaky Network

Language: C. Mechanism: proactive **systematic Reed-Solomon FEC over GF(256)**
(K data + 2 parity per block), no feedback path. All runs `--duration 20`
(1000 frames). Overhead = (up+down bytes)/(1000*160). Raw budget: 320 B/frame
across both relay directions.

Default build params: `FEC_K=3`, `FEC_S=1` (both overridable by env).

Practice profiles beyond the handout's A/B, written to probe the two things the
brief hints at (bursts, spikes):
- `C_burst`: Gilbert-Elliott, `p_enter=.04 p_exit=.35 p_loss_in_burst=.7` (~8% clustered loss)
- `D_spike`: `loss=.03`, `spike{prob=.04, extra_ms=130}` on a 15-60 ms base

## Phase 1 — baseline and single-XOR FEC

| # | profile | delay_ms | scheme | miss % | overhead | result | change & why |
|---|---------|---------|--------|--------|----------|--------|--------------|
| 0 | A | 40 | none | 4.00 | 1.02x | INVALID | Baseline forwards once, no recovery. Miss = 2% loss + jitter-tail lateness (A's delay_max = deadline = 40). |
| 1 | A | 40 | XOR G=3 S=2 | 3.00 | 1.38x | INVALID | Interleaved XOR. Loss recovered, but recovery latency `(G-1)*S*20 = 80ms` >> 40ms deadline. Lesson: interleave costs delay. |
| 2 | A | 55 | XOR G=2 S=1 | 1.00 | 1.55x | VALID | Block G=2 so parity lands right behind data (min recovery latency). |
| 3 | B | 110 | XOR G=2 S=1 | 0.60 | 1.55x | VALID | Buffer covers jitter (80) + 1 frame of recovery latency. |
| 4 | C_burst | 110 | XOR G=2 S=1 | 5.10 | 1.55x | INVALID | **Break case.** Two losses in one pair are unrecoverable by single XOR. |
| 5 | D_spike | 110 | XOR G=2 S=1 | 1.30 | 1.55x | INVALID | **Break case.** Spiked frame + spiked/lost partner = second erasure in the pair. |

Diagnosis: G=2 XOR corrects exactly **one** erasure per two frames. Both break
cases are simply "a second erasure landed in the same group". The remedy is not
more delay — it is a stronger code. Budget check: one data copy = 165 B, leaving
~155 B/frame, so a *second* parity is affordable only if it is amortised over
K>=3 frames.

## Phase 2 — Reed-Solomon, 2 parities per block (the change)

| # | profile | delay_ms | scheme | miss % | overhead | result | change & why |
|---|---------|---------|--------|--------|----------|--------|--------------|
| 6 | A | 110 | RS K=3 | **0.00** | 1.73x | VALID | Any 2 of 5 recoverable. Clean. |
| 7 | B | 110 | RS K=3 | **0.60** | 1.73x | VALID | Matches XOR's rate but with 2-erasure headroom in hand. |
| 8 | B | 110 | RS K=3 | 0.90 | 1.73x | VALID | Reseed. Residual is *parity lateness*, not loss: recovery latency 40ms + U(20,80) exceeds 110 for the unlucky tail. |
| 9 | D_spike | 110 | RS K=3 | **0.10** | 1.73x | **VALID** | 1.30% -> 0.10%. The fix lands exactly where predicted: spike+loss is a 2-erasure event. |
| 10| C_burst | 110 | RS K=3 | 4.00 | 1.73x | INVALID | Improved from 5.10% but still fails. |
| 11| C_burst | 160 | RS K=3 | 3.90 | 1.73x | INVALID | **Key experiment.** |
| 12| C_burst | 220 | RS K=3 | 3.90 | 1.73x | INVALID | Flat vs #11. Proves the failure is **code-bound, not delay-bound** — buying delay buys nothing. A burst >=3 long wipes 3 members of one contiguous block. |
| 13| C_burst | 160 | RS K=3 S=3 | 3.60 | 1.73x | INVALID | Interleaving spreads a burst across blocks in theory; in practice ~8% clustered loss still puts 3 erasures in a block often enough. Not worth the 120ms recovery latency. Left off by default. |
| * | **A** | **110** | **RS K=3 S=1** | **0.00** | **1.73x** | **VALID** | Final, default params. |
| * | **B** | **110** | **RS K=3 S=1** | **0.60-0.90** | **1.73x** | **VALID** | Final, default params. Grade here. |
| * | **D_spike** | **110** | **RS K=3 S=1** | **0.10** | **1.73x** | **VALID** | Final, default params. |

## Why K=3 with 2 parities is the right point in the budget
Raw = 160 B/frame; the 2x cap = 320 B/frame. Data copy = 165 B.
- K=2, M=2: `(2*165 + 2*167)/2` = 332 B/frame = **2.07x** — over the cap.
- **K=3, M=2: `(3*165 + 2*167)/3` = 276 B/frame = 1.73x — under, recovery latency `(K-1)*20 = 40ms`.**
- K=4, M=2: `(4*165 + 2*167)/4` = 248 B/frame = 1.55x — same cost as the old XOR
  scheme but 2-erasure strong; costs 60ms recovery latency instead of 40.

So K=3 is the strongest low-latency code the cap allows. Residual miss floor at
5% iid loss is `p * P(>=2 of the other 4 lost)` = `0.05 * 0.014` ~ **0.07%** —
an order of magnitude under the XOR scheme's 0.49% floor, which is why the
observed residual at B/110 is dominated by parity *lateness* rather than by
unrecoverable loss.

## Takeaways
- **Loss** -> FEC (no round trip). **Jitter/spikes** -> buffer only; FEC cannot fix a copy that is merely late.
- The single most useful experiment was #11/#12: holding the code fixed and sweeping delay to prove the residual was code-bound. That is what told us to spend bandwidth, not milliseconds.
- Going from 1 parity to 2 costs 0.18x of overhead and buys immunity to every *pair* of erasures — the failure mode that produced 100% of our INVALID runs on A/B/D.
- Interleaving (S>1) buys burst tolerance but raises minimum viable delay by `(K-1)*S*20ms`; at ~8% clustered loss it does not pay for itself.
- Lowest recommended grade point: **110 ms**, VALID on A, B and D_spike.
