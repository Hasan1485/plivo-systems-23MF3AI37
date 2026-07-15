# NOTES

Design: the sender forwards every 160-byte frame once, immediately
(`[0x00][seq:4][payload:160]`), and for each block of K=3 frames emits **two**
systematic Reed-Solomon parity packets over GF(256)
(`[0x02][base:4][k:1][idx|stride:1][code:160]`); row 0 is a plain XOR, row 1
weights frame m by the distinct field element `gf_exp[m]`, so every 2x2 minor
`[[1,1],[a_x,a_y]]` has determinant `a_x^a_y != 0` and **any two** erasures in
the 5-packet block are solvable. No feedback path is used, so recovery costs
zero round trips and the entire 2x budget goes to media (measured **1.73x**,
feedback 0 B). The receiver dedups by seq, reorders in a seq-indexed window,
delivers each frame to the player the instant it is knowable (directly or
decoded), and re-scans blocks because one decode can unlock another. Loss is
handled by FEC because a retransmission crosses the hostile relay *twice* and
cannot beat a 20 ms frame clock; jitter is handled purely by the playout buffer
because a late copy cannot be repaired by parity that arrives later still.
K=3/M=2 is the deliberate choice: 2 parities per 3 frames is the strongest code
the 2x cap allows (K=2 would be 2.07x, over) at only 40 ms recovery latency.
**Grade at delay_ms = 110** for a B-moderate-class network (VALID with margin:
0.6-0.9% miss, 1.73x); an A-mild-class network is clean (0.00%) at the same
point. What breaks it: (1) **heavy burst loss** — three or more losses inside
one block are unrecoverable by a 2-parity code, and this is code-bound, not
delay-bound (measured flat at ~3.9% from 110 ms to 220 ms), so only interleaving
(`FEC_S`) or a third parity would help, and neither fits the cap at this delay;
(2) **delay spikes larger than the buffer** — only a bigger `delay_ms` covers
them. `FEC_K` and `FEC_S` are env-tunable to trade overhead and burst tolerance
against delay on a known-bad link.
