// The keysearch against simulated flaps, each with a keystream of its own: from its reports and
// check-ins alone it must learn the command key, set the flap's clock, and a lock command sent
// with that key must decode at the flap. Run alone: test_keysearch SEED MODE VERBOSE.
#include "flap.h"
#include "record.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t TK[64];
static const uint8_t HDR[2] = { 0x5a, 0x17 };
static uint8_t RAW5 = 0x3c;
static uint8_t q[64]; static size_t qn;
static int verbose = 0;
static void lg(void *c, const char *m) { (void)c; if (verbose && (!strncmp(m, "KEYSEARCH", 9) || !strncmp(m, "TIME", 4) || !strncmp(m, "LOCK", 4))) printf("  %s\n", m); }
static void pub(void *c, flap_pub_t w, int s) { (void)c; (void)w; (void)s; }
// The radio as main.c has it: a command goes out at the check-ins after it was queued, up to
// `qs` times until acknowledged; the flap only sends a report at a check-in without a command.
static int qs; static bool qbg;
static bool queue(const uint8_t *fr, size_t n, bool bg, int sends) { if (qs && !qbg) return false; memcpy(q, fr, n); qn = n; qs = sends; qbg = bg; return true; }
static bool sendrec(void *c, const uint8_t *fr, size_t n, bool bg) { (void)c; return queue(fr, n, bg, 3); }
static bool sendprobe(void *c, const uint8_t *fr, size_t n) { (void)c; return queue(fr, n, true, 1); }

// the flap's clock: date bits as the flap holds them, time of day from a base
static uint32_t fdate;          // bits 17..31
static int64_t ftod0, fset;     // time of day at fset (utc)
static uint32_t flap_packed(int64_t utc)
{
    int64_t tod = ((ftod0 + utc - fset) % 86400 + 86400) % 86400;
    return fdate | (uint32_t)(tod / 3600) << 12 | (uint32_t)(tod / 60 % 60) << 6 | (uint32_t)(tod % 60);
}
static uint16_t fnum = 0x40;

static void seal(uint8_t *p, size_t n, uint8_t *out, uint8_t seq)
{
    uint8_t c = 0xbe;
    for (size_t k = 4; k < n - 1; k++) if (k != 5) c ^= p[k];
    p[n - 1] = c;
    out[0] = 1; out[1] = seq; out[2] = HDR[0]; out[3] = HDR[1];
    for (size_t k = 4; k < n; k++) out[k] = p[k] ^ TK[k];
    out[5] = RAW5;
}
static void put_time(uint8_t *p, int64_t utc) { uint32_t v = flap_packed(utc); for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static flap_t f;
static int64_t ms;
static struct { uint8_t b[128]; size_t n; } up[16];     // the reports waiting at the flap
static int ups;
static void send(uint8_t *p, size_t n, int64_t utc)
{
    (void)utc;
    if (ups == 16) return;
    p[4] = (uint8_t)(n - 2);
    seal(p, n, up[ups].b, (uint8_t)rand());
    up[ups++].n = n;
}
static void upload(int64_t utc)
{
    if (!ups) return;
    flap_time_t t = { .valid = true, .utc = utc };
    uint8_t b[128];
    size_t n = up[0].n;
    memcpy(b, up[0].b, n);
    memmove(&up[0], &up[1], sizeof up[0] * (size_t)--ups);
    flap_handle_frame(&f, b, n, t, ms);
}
static void status(int64_t utc)
{
    uint8_t p[57] = { 0 };
    p[6] = 0x18; p[7] = 0x0c; p[9] = (uint8_t)fnum; p[10] = (uint8_t)(fnum >> 8); fnum++;
    put_time(p + 11, utc - 1);
    p[15] = 0x05; p[16] = 0x1a; p[19] = 0xf8; p[20] = 0x0c; p[23] = 0x21; p[24] = 0x01; p[31] = 0x18;
    for (int i = 32; i < 56; i++) p[i] = (uint8_t)(i * 7);
    send(p, 57, utc);
}
static const uint8_t BARRY[7] = { 0x39, 0x59, 0x75, 0x54, 0x42, 0xee, 0x01 };
static uint8_t long_gap;
static void passage(int64_t utc, bool blank, int in)
{
    uint8_t p[38] = { 0 };
    p[6] = 0x1e; p[7] = 0x13; p[9] = (uint8_t)fnum; p[10] = (uint8_t)(fnum >> 8); fnum++;
    put_time(p + 11, utc - 2);
    // 19..22: milliseconds since the flap was last used: 22 is not 0 after 4 h 40
    p[19] = (uint8_t)rand(); p[20] = (uint8_t)rand(); p[21] = (uint8_t)rand(); p[22] = long_gap;
    if (blank) { p[23] = 2; p[24] = 2; } else { p[23] = p[24] = (uint8_t)in; memcpy(p + 25, BARRY, 7); }
    send(p, 38, utc);
}

static int run(unsigned seed, int real_clock, int64_t utc);
// One flap: a new session with a restarted clock (mode 0) or the real time (1); then back in the
// same session after a restart (2), or in it with another key (3).
static int one(unsigned seed, int mode)
{
    srand(seed);
    for (int i = 0; i < 64; i++) TK[i] = (uint8_t)rand();
    flap_ops_t ops = { .publish = pub, .log = lg, .send_record = sendrec, .send_probe = sendprobe };
    flap_cfg_t cfg = { 0 };
    flap_init(&f, &cfg, &ops, NULL);
    fnum = 0x40;
    int64_t utc = 1798043590 + rand() % 3600;
    int r = run(seed, mode == 1, utc);
    if (mode >= 2) {
        if (verbose) printf("--- the flap restarts in the same session%s\n", mode == 3 ? ", with another key" : "");
        if (mode == 3) for (int i = 0; i < 64; i++) TK[i] = (uint8_t)rand();
        flap_state_t st = f.st;
        flap_init(&f, &cfg, &ops, &st);
        fnum = 0x40;
        r = r && run(seed, 0, utc + 86400);
    }
    return r;
}

// A key an earlier version marked as dropped is taken back once a report checks against it.
static int recovered(void)
{
    if (!one(7, 0)) return 0;
    flap_ops_t ops = { .publish = pub, .log = lg, .send_record = sendrec, .send_probe = sendprobe };
    flap_cfg_t cfg = { 0 };
    flap_state_t st = f.st;
    for (int i = 0; i < FLAP_LEARNT_KEYS; i++) st.learnt[i].valid = 0;
    st.records.key.valid = 0;
    memset(&st.chip_key, 0, sizeof st.chip_key);
    memset(&st.calib, 0, sizeof st.calib);
    flap_init(&f, &cfg, &ops, &st);
    if (flap_command_key_ready(&f)) return 0;
    ups = 0;
    long_gap = 1;
    passage(1798100000, false, 1);
    long_gap = 0;
    upload(1798100000);
    return flap_command_key_ready(&f);
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        verbose = argc > 3 ? atoi(argv[3]) : 1;
        return !one((unsigned)atoi(argv[1]), argc > 2 ? atoi(argv[2]) : 0);
    }
    verbose = 0;
    int failed = 0;
    for (int mode = 0; mode < 4; mode++) {
        for (unsigned seed = 1; seed <= 25; seed++) {
            if (!one(seed, mode)) {
                printf("FAIL keysearch seed %u mode %d\n", seed, mode);
                failed++;
            }
        }
    }
    if (!recovered()) {
        printf("FAIL a dropped key is not taken back\n");
        failed++;
    }
    if (!failed) printf("All keysearch tests passed\n");
    return failed != 0;
}

static int run(unsigned seed, int real_clock, int64_t utc)
{
    // the flap restarted 0..20 s before the first frame: date zero, its clock from 00:00:00
    fdate = 0; ftod0 = 0; fset = utc - rand() % 20;
    if (real_clock) {
        uint8_t tp[4]; rec_pack_time(utc, tp);
        uint32_t v = (uint32_t)tp[0] | (uint32_t)tp[1] << 8 | (uint32_t)tp[2] << 16 | (uint32_t)tp[3] << 24;
        fdate = v & 0xfffe0000u; ftod0 = utc % 86400; fset = utc;
    }
    qn = 0; qs = 0; ups = 0;
    int steps = 0;
    int answer = 0, list_place = -1, time_acked = 0;
    uint16_t req_number = 0, cmd_number = 0;
    int done_at = -1;
    for (int i = 0; i < 4000; i++) {
        utc += 5; steps = i;
        ms = 1000 + 5000LL * i;
        // the command queued at the last check-in reaches the flap
        bool busy = qs > 0;
        if (qs) qs--;
        if (busy && rand() % 20) {      // one in twenty is lost
            uint8_t p[64];
            for (size_t k = 4; k < qn; k++) p[k] = q[k] ^ TK[k];
            uint8_t x = 0xb9;
            for (size_t k = 4; k < qn - 1; k++) if (k != 5) x ^= p[k];
            bool ok = x == p[qn - 1] && q[2] == (HDR[0] ^ 7) && q[3] == HDR[1] && p[4] == qn - 2;
            uint16_t num = (uint16_t)(p[8] | p[9] << 8);
            if (ok && p[6] == 0x01 && p[14] == 0x11) { answer = 1; req_number = num; }
            else if (ok && p[6] == 0x01 && verbose) printf("  flap: request of type %02x\n", p[14]);
            else if (ok && p[6] == 0x00 && list_place >= 0) answer = 2;
            else if (ok && p[6] == REC_TIME) {
                uint32_t v = (uint32_t)p[10] | (uint32_t)p[11] << 8 | (uint32_t)p[12] << 16 | (uint32_t)p[13] << 24;
                fdate = v & 0xfffe0000u; ftod0 = ((v >> 12) & 31) * 3600 + ((v >> 6) & 63) * 60 + (v & 63); fset = utc;
                if (verbose) printf("  flap: clock set to %02u:%02u:%02u date bits %08x\n", (v >> 12) & 31, (v >> 6) & 63, v & 63, fdate);
                cmd_number = num; time_acked = 1;
            } else if (ok && p[6] == 0x11) {
                if (verbose) printf("  flap: SETTING target %02x%02x%02x%02x%02x%02x%02x value %02x place %02x end %02x\n",
                       p[14], p[15], p[16], p[17], p[18], p[19], p[20], p[21], p[22], p[23]);
                done_at = i;
            } else if (!ok) {
                if (p[6] != 0x01 || verbose > 1) printf("  flap: frame refused (type %02x)\n", p[6]);
            }
            if (ok) {
                qs = 0;
                if (qbg) flap_background_acked(&f);
            }
        }
        // check-in
        uint32_t v = flap_packed(utc);
        uint8_t ci[15] = { 0x08, (uint8_t)i, 0x03, 0xd0, (uint8_t)((v >> 12) & 31), (uint8_t)((v >> 6) & 63) };
        flap_time_t t = { .valid = true, .utc = utc };
        flap_tick(&f, t, ms);
        flap_checkin(&f, ci, sizeof ci, t, ms);
        ms += 300;
        if (answer == 1) {
            // acknowledgement of the request, then the flap's own place 0 second
            uint8_t p[38] = { 0 };
            p[6] = 0x0b; p[7] = 0x00; p[9] = (uint8_t)req_number; p[10] = (uint8_t)(req_number >> 8);
            put_time(p + 11, utc - 1); p[15] = 0x01;
            p[18] = 0x12; p[19] = 0x11; p[21] = (uint8_t)fnum; p[22] = (uint8_t)(fnum >> 8); fnum++;
            put_time(p + 23, utc - 1); p[33] = 0x07; p[34] = 0x06; p[36] = 0x02;
            send(p, 38, utc);
            list_place = 0; answer = 0;
        } else if (answer == 2) {
            list_place++;
            if (list_place <= 6) {
                uint8_t p[26] = { 0 };
                p[6] = 0x12; p[7] = 0x11; p[9] = (uint8_t)fnum; p[10] = (uint8_t)(fnum >> 8); fnum++;
                put_time(p + 11, utc - 1);
                if (list_place == 1) { memcpy(p + 15, BARRY, 7); p[22] = 0x02; }
                else { p[21] = 0x07; p[22] = 0x06; }
                p[23] = (uint8_t)list_place; p[24] = 0;
                send(p, 26, utc);
            } else list_place = -1;
            answer = 0;
        } else if (time_acked) {
            uint8_t p[38] = { 0 };
            p[6] = 0x0b; p[7] = 0x00; p[9] = (uint8_t)cmd_number; p[10] = (uint8_t)(cmd_number >> 8);
            put_time(p + 11, utc - 1); p[15] = REC_TIME;
            send(p, 19 + 0, utc);
            time_acked = 0;
        } else if (i % 120 == 1 && (seed % 3 || i > 1000)) status(utc);  // some only after the search
        else if (i == 30) { long_gap = seed % 2; passage(utc, false, 1); long_gap = 0; }
        else if (i == 31) passage(utc + 1, true, 0);
        else if (i == 300) passage(utc, false, 0);
        if (!busy) upload(utc);
        // once the key is installed and the clock right, ask for a lock change
        if (f.ks.state == 5 && done_at < 0 && !f.time_set.pending && f.pending_target < 0 && i % 10 == 0) {
            flap_request_lock(&f, FLAP_LOCK_LOCKED, ms);
            done_at = 99999;
        }
        if (done_at >= 0 && done_at != 99999) break;
    }
    uint32_t v = flap_packed(utc);
    int64_t real = utc % 86400;
    if (verbose) printf("seed %u (%d check-ins): state %u, flap clock %02u:%02u:%02u real %02d:%02d:%02d, lock sent: %s\n", seed, steps, f.ks.state,
           (v >> 12) & 31, (v >> 6) & 63, v & 63, (int)(real / 3600), (int)(real / 60 % 60), (int)(real % 60),
           done_at >= 0 && done_at != 99999 ? "yes" : "no");
    // a passage long after the one before, then an odd report: the key must stay
    if (!flap_command_key_ready(&f)) return 0;
    ups = 0;
    long_gap = 2;
    passage(utc, false, 0);
    long_gap = 0;
    upload(utc);
    if (!flap_command_key_ready(&f) || f.ks.strikes) return 0;
    int64_t off = ((int64_t)(((v >> 12) & 31) * 3600 + ((v >> 6) & 63) * 60 + (v & 63)) - real + 86400) % 86400;
    return done_at >= 0 && done_at != 99999 && (off <= 20 || off >= 86400 - 20);
}
