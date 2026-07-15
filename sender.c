/* SENDER — proactive systematic Reed-Solomon FEC over GF(256), no feedback.
 *
 * Reads harness frames on 47010 (4B big-endian seq + 160B payload), forwards
 * each one to the relay on 47001, and for every block of K data frames emits
 * M=2 parity packets. Any 2 losses among the K+2 packets of a block are
 * recoverable, so a 2-long burst (or a spike + a loss) is survivable -- which
 * single-XOR parity fundamentally is not.
 *
 * Retransmission is not used: a NACK plus its reply each cross the hostile
 * relay, so a repair costs ~2x the one-way jitter and cannot beat a 20ms
 * frame clock. FEC pays its cost in bandwidth, up front, one direction only.
 * The 2x cap is exactly what buys it.
 *
 * Tunable at launch (env): FEC_K (default 3).
 *   K=3 -> 3*165 + 2*167 = 829 B per 3 frames = 1.73x raw   (recovery lat 40ms)
 *   K=4 -> 4*165 + 2*167 = 994 B per 4 frames = 1.55x raw   (recovery lat 60ms)
 *
 * Wire format (ours, on 47001):
 *   DATA   : [0x00][seq:4 BE][payload:160]              (165 bytes)
 *   PARITY : [0x02][base:4 BE][k:1][idx:1][code:160]    (167 bytes)
 *            block members = base + m, m in [0,k); idx in [0,2)
 */
#include <arpa/inet.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define IN_PORT     47010
#define RELAY_PORT  47001
#define PAYLOAD     160
#define RING        1024          /* recent payloads kept for parity build */
#define MAXK        32

/* ---- GF(256), primitive polynomial 0x11d ---- */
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

int main(void) {
    gf_init();

    int K = 3, S = 1;
    const char *e;
    if ((e = getenv("FEC_K"))) K = atoi(e);
    if ((e = getenv("FEC_S"))) S = atoi(e);
    if (K < 1) K = 1;
    if (K > MAXK) K = MAXK;
    if (S < 1) S = 1;
    long SB = (long)K * S;   /* superblock: S interleaved blocks of K frames */

    /* Encoding matrix rows. Row 0 = all ones (plain XOR). Row 1 = distinct
     * nonzero field elements a_m = gf_exp[m]. Any 2x2 minor [[1,1],[a_x,a_y]]
     * has determinant a_x ^ a_y != 0 for x != y, so ANY two erasures in the
     * block are solvable. That is the whole point. */
    unsigned char a[MAXK];
    for (int m = 0; m < K; m++) a[m] = gf_exp[m];

    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(IN_PORT);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47010"); return 1;
    }

    int out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in relay = {0};
    relay.sin_family = AF_INET;
    relay.sin_port = htons(RELAY_PORT);
    relay.sin_addr.s_addr = inet_addr("127.0.0.1");

    static unsigned char ring[RING][PAYLOAD];
    unsigned char pkt[1 + 4 + 1 + 1 + PAYLOAD];
    unsigned char in[2048];

    for (;;) {
        ssize_t n = recvfrom(in_fd, in, sizeof in, 0, NULL, NULL);
        if (n < 4 + PAYLOAD) continue;
        uint32_t seq;
        memcpy(&seq, in, 4);
        seq = ntohl(seq);                     /* network byte order in */
        unsigned char *payload = in + 4;
        memcpy(ring[seq % RING], payload, PAYLOAD);

        /* DATA — forward immediately; never hold a frame at the sender. */
        pkt[0] = 0x00;
        uint32_t be = htonl(seq);
        memcpy(pkt + 1, &be, 4);
        memcpy(pkt + 5, payload, PAYLOAD);
        sendto(out_fd, pkt, 5 + PAYLOAD, 0,
               (struct sockaddr *)&relay, sizeof relay);

        /* Last frame of a block? All K members are in the ring now, so emit
         * both parities. Parity for the block's FIRST frame therefore trails
         * it by (K-1)*20ms — that is the recovery latency the playout buffer
         * must cover, and the reason K is kept small. */
        long sbase = ((long)seq / SB) * SB;
        long off   = (long)seq - sbase;
        if (off < (long)(K - 1) * S) continue;      /* block not complete yet */
        uint32_t base = (uint32_t)(sbase + (off - (long)(K - 1) * S));

        for (int r = 0; r < 2; r++) {
            unsigned char code[PAYLOAD];
            memset(code, 0, PAYLOAD);
            for (int m = 0; m < K; m++) {
                unsigned char *mp = ring[(base + (uint32_t)(m * S)) % RING];
                if (r == 0) {
                    for (int k = 0; k < PAYLOAD; k++) code[k] ^= mp[k];
                } else {
                    unsigned char c = a[m];
                    for (int k = 0; k < PAYLOAD; k++)
                        code[k] ^= gf_mul(c, mp[k]);
                }
            }
            pkt[0] = 0x02;
            uint32_t bb = htonl(base);
            memcpy(pkt + 1, &bb, 4);
            pkt[5] = (unsigned char)K;
            pkt[6] = (unsigned char)(r | (S << 2));   /* idx in low 2 bits */
            memcpy(pkt + 7, code, PAYLOAD);
            sendto(out_fd, pkt, 7 + PAYLOAD, 0,
                   (struct sockaddr *)&relay, sizeof relay);
        }
    }
    return 0;
}
