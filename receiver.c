/* RECEIVER — dedup + reorder + Reed-Solomon erasure decode, deliver ASAP.
 *
 * Reads our wire format on 47002 (via the hostile relay) and emits each frame
 * to the harness player on 47020 as [seq:4 BE][payload:160] the instant it is
 * known — received directly, or decoded from parity. Nothing is ever held: the
 * playout buffer lives in the harness player's deadline, not in a queue here,
 * so we add zero delay of our own beyond decode time.
 *
 * Decode: a block is (base .. base+k-1) plus up to 2 parity packets.
 *   row 0 : sum(D_m)              = P0        (plain XOR)
 *   row 1 : sum(a_m * D_m)        = P1        a_m = gf_exp[m], distinct
 * With e erasures among the data:
 *   e==1, P0 present -> D = P0 ^ XOR(present)
 *   e==1, only P1    -> D = (P1 ^ sum(a_m D_m present)) / a_miss
 *   e==2, both       -> 2x2 solve; det = a_x ^ a_y != 0, always invertible
 *   otherwise        -> unrecoverable, frame is a miss
 * A decoded frame can complete a neighbouring block, so blocks are re-scanned
 * until nothing new resolves.
 *
 * The receive loop never blocks on anything but recvfrom: no timers, no
 * sleeps. A frame is delivered on the edge that makes it knowable.
 */
#include <arpa/inet.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define IN_PORT     47002
#define PLAYER_PORT 47020
#define PAYLOAD     160
#define WIN         16384         /* seq window for data + delivered flags */
#define BWIN        512           /* pending blocks kept */
#define MAXK        32

/* ---- GF(256) ---- */
static unsigned char gf_exp[512], gf_log[256];
static void gf_init(void) {
    int x = 1;
    for (int i = 0; i < 255; i++) {
        gf_exp[i] = (unsigned char)x;
        gf_log[x] = (unsigned char)i;
        x <<= 1;
        if (x & 0x100) x ^= 0x11d;
    }
    for (int i = 255; i < 512; i++) gf_exp[i] = gf_exp[i - 255];
    gf_log[0] = 0;
}
static inline unsigned char gf_mul(unsigned char a, unsigned char b) {
    if (!a || !b) return 0;
    return gf_exp[gf_log[a] + gf_log[b]];
}
static inline unsigned char gf_div(unsigned char a, unsigned char b) {
    if (!a) return 0;
    return gf_exp[gf_log[a] - gf_log[b] + 255];
}

/* ---- frame store ---- */
static unsigned char data_buf[WIN][PAYLOAD];
static uint32_t      data_seq[WIN];
static unsigned char have[WIN];
static unsigned char sent[WIN];

/* ---- pending blocks (ring keyed by base) ---- */
static uint32_t      b_base[BWIN];
static unsigned char b_k[BWIN];
static unsigned char b_s[BWIN];
static unsigned char b_used[BWIN];
static unsigned char b_phave[BWIN][2];
static unsigned char b_par[BWIN][2][PAYLOAD];

static int out_fd;
static struct sockaddr_in player;

static int slot(uint32_t seq) { return seq % WIN; }
static int known(uint32_t seq) {
    int s = slot(seq);
    return have[s] && data_seq[s] == seq;
}
static unsigned char *payload_of(uint32_t seq) { return data_buf[slot(seq)]; }

static void deliver(uint32_t seq) {
    int s = slot(seq);
    if (sent[s] && data_seq[s] == seq) return;   /* dedup: relay duplicates */
    unsigned char out[4 + PAYLOAD];
    uint32_t be = htonl(seq);                    /* network byte order out */
    memcpy(out, &be, 4);
    memcpy(out + 4, data_buf[s], PAYLOAD);
    sendto(out_fd, out, sizeof out, 0,
           (struct sockaddr *)&player, sizeof player);
    sent[s] = 1;
}

static void store_data(uint32_t seq, const unsigned char *p) {
    int s = slot(seq);
    if (have[s] && data_seq[s] == seq) return;
    data_seq[s] = seq;
    memcpy(data_buf[s], p, PAYLOAD);
    have[s] = 1;
    sent[s] = 0;
}

/* Find or create the block slot for `base`. */
static int block_slot(uint32_t base, int k, int s) {
    int idx = base % BWIN;
    if (!(b_used[idx] && b_base[idx] == base)) {
        b_used[idx] = 1;
        b_base[idx] = base;
        b_k[idx] = (unsigned char)k;
        b_s[idx] = (unsigned char)s;
        b_phave[idx][0] = b_phave[idx][1] = 0;
    }
    return idx;
}

/* Try to decode one block. Returns 1 if it recovered anything. */
static int try_block(int idx) {
    if (!b_used[idx]) return 0;
    int K = b_k[idx], S = b_s[idx];
    uint32_t base = b_base[idx];

    uint32_t miss[2];
    int nmiss = 0;
    for (int m = 0; m < K; m++) {
        if (!known(base + (uint32_t)(m * S))) {
            if (nmiss < 2) miss[nmiss] = base + (uint32_t)(m * S);
            nmiss++;
            if (nmiss > 2) return 0;             /* beyond our 2-erasure code */
        }
    }
    if (nmiss == 0) { b_used[idx] = 0; return 0; }

    int p0 = b_phave[idx][0], p1 = b_phave[idx][1];

    if (nmiss == 1) {
        unsigned char rec[PAYLOAD];
        uint32_t mx = miss[0];
        if (p0) {
            memcpy(rec, b_par[idx][0], PAYLOAD);
            for (int m = 0; m < K; m++) {
                uint32_t sq = base + (uint32_t)(m * S);
                if (sq == mx) continue;
                unsigned char *mp = payload_of(sq);
                for (int k = 0; k < PAYLOAD; k++) rec[k] ^= mp[k];
            }
        } else if (p1) {
            memcpy(rec, b_par[idx][1], PAYLOAD);
            unsigned char am = 0;
            for (int m = 0; m < K; m++) {
                uint32_t sq = base + (uint32_t)(m * S);
                if (sq == mx) { am = gf_exp[m]; continue; }
                unsigned char c = gf_exp[m], *mp = payload_of(sq);
                for (int k = 0; k < PAYLOAD; k++) rec[k] ^= gf_mul(c, mp[k]);
            }
            for (int k = 0; k < PAYLOAD; k++) rec[k] = gf_div(rec[k], am);
        } else {
            return 0;
        }
        store_data(mx, rec);
        deliver(mx);
        b_used[idx] = 0;
        return 1;
    }

    /* nmiss == 2 : needs both parity rows */
    if (!(p0 && p1)) return 0;
    unsigned char s0[PAYLOAD], s1[PAYLOAD];
    memcpy(s0, b_par[idx][0], PAYLOAD);
    memcpy(s1, b_par[idx][1], PAYLOAD);
    unsigned char ax = 0, ay = 0;
    for (int m = 0; m < K; m++) {
        uint32_t sq = base + (uint32_t)(m * S);
        if (sq == miss[0]) { ax = gf_exp[m]; continue; }
        if (sq == miss[1]) { ay = gf_exp[m]; continue; }
        unsigned char c = gf_exp[m], *mp = payload_of(sq);
        for (int k = 0; k < PAYLOAD; k++) {
            s0[k] ^= mp[k];
            s1[k] ^= gf_mul(c, mp[k]);
        }
    }
    unsigned char det = ax ^ ay;                 /* nonzero: a_m distinct */
    if (!det) return 0;
    unsigned char dx[PAYLOAD], dy[PAYLOAD];
    for (int k = 0; k < PAYLOAD; k++) {
        dx[k] = gf_div(s1[k] ^ gf_mul(ay, s0[k]), det);
        dy[k] = s0[k] ^ dx[k];
    }
    store_data(miss[0], dx); deliver(miss[0]);
    store_data(miss[1], dy); deliver(miss[1]);
    b_used[idx] = 0;
    return 1;
}

static void resolve(void) {
    int progress = 1;
    while (progress) {
        progress = 0;
        for (int i = 0; i < BWIN; i++)
            if (b_used[i] && try_block(i)) progress = 1;
    }
}

int main(void) {
    gf_init();

    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(IN_PORT);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47002"); return 1;
    }
    out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&player, 0, sizeof player);
    player.sin_family = AF_INET;
    player.sin_port = htons(PLAYER_PORT);
    player.sin_addr.s_addr = inet_addr("127.0.0.1");

    unsigned char in[2048];
    for (;;) {
        ssize_t n = recvfrom(in_fd, in, sizeof in, 0, NULL, NULL);
        if (n < 1) continue;
        if (in[0] == 0x00 && n >= 5 + PAYLOAD) {
            uint32_t seq; memcpy(&seq, in + 1, 4); seq = ntohl(seq);
            store_data(seq, in + 5);
            deliver(seq);                 /* out the door before any decode */
            resolve();
        } else if (in[0] == 0x02 && n >= 7 + PAYLOAD) {
            uint32_t base; memcpy(&base, in + 1, 4); base = ntohl(base);
            int K = in[5], r = in[6] & 3, S = in[6] >> 2;
            if (K < 1 || K > MAXK || r > 1 || S < 1) continue;
            int idx = block_slot(base, K, S);
            b_k[idx] = (unsigned char)K; b_s[idx] = (unsigned char)S;
            memcpy(b_par[idx][r], in + 7, PAYLOAD);
            b_phave[idx][r] = 1;
            resolve();
        }
    }
    return 0;
}
