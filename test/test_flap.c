// Host unit tests for src/flap.c.
//
//   gcc -std=gnu11 -Wall -Wextra -Werror -I src src/flap.c src/record.c test/test_flap.c -lm -o test_flap && ./test_flap
#include "flap.h"

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)

static const uint8_t HDR[2] = { 0xa1, 0xb2 };
static uint8_t key(int i) { return (uint8_t)(0x37 + i * 13); }

static struct {
    int records, backgrounds;
    uint8_t record[REC_CURFEW_LEN], background[REC_CURFEW_LEN];
    bool record_busy;
    int publishes, pet_publishes, events, passages, keys, locks, failures, writes, revoked;
    int last_lock, last_reg, last_val;
    bool lock_ok, write_ok;
    uint8_t k4_11[8], chk12;
    char reason[128];
} spy;

static void on_publish(void *ctx, flap_pub_t what, int slot)
{
    (void)ctx; (void)slot;
    spy.publishes++;
    if (what == FLAP_PUB_PET) spy.pet_publishes++;
    if (what == FLAP_PUB_EVENT) spy.events++;
    if (what == FLAP_PUB_PASSAGE) spy.passages++;
}
static bool on_lock(void *ctx, int mode) { (void)ctx; spy.locks++; spy.last_lock = mode; return spy.lock_ok; }
static void on_key(void *ctx, const uint8_t hdr[2], const uint8_t k[8], uint8_t chk)
{
    (void)ctx;
    CHECK(!memcmp(hdr, HDR, 2));
    spy.keys++;
    memcpy(spy.k4_11, k, 8);
    spy.chk12 = chk;
}
static void on_failed(void *ctx, const char *target, const char *reason)
{
    (void)ctx; (void)target;
    spy.failures++;
    snprintf(spy.reason, sizeof spy.reason, "%s", reason);
}

static bool on_write(void *ctx, uint16_t reg, uint8_t val)
{
    (void)ctx;
    if (!spy.write_ok) return false;
    spy.writes++;
    spy.last_reg = reg;
    spy.last_val = val;
    return true;
}
static void on_revoke(void *ctx) { (void)ctx; spy.revoked++; }
static bool on_record(void *ctx, const uint8_t *frame, size_t n, bool background)
{
    (void)ctx;
    if (spy.record_busy) return false;
    if (background) {
        CHECK(n == REC_REQUEST_LEN);
        spy.backgrounds++;
        memcpy(spy.background, frame, n);
        return true;
    }
    CHECK(n == REC_SETTING_LEN || n == REC_TIME_LEN || n == REC_CURFEW_LEN);
    spy.records++;
    memcpy(spy.record, frame, n);
    return true;
}

static const flap_ops_t OPS = {
    .publish = on_publish, .send_lock = on_lock, .set_key = on_key, .command_failed = on_failed,
    .write_register = on_write, .revoke_key = on_revoke, .send_record = on_record,
};

static flap_t make(bool preload, bool toggle)
{
    memset(&spy, 0, sizeof spy);
    spy.lock_ok = spy.write_ok = true;
    flap_cfg_t cfg = { .toggle_on_in = toggle, .fallback_lock_min = 18 * 60 + 30, .fallback_unlock_min = 6 * 60 };
    CHECK(flap_parse_pets("1:Luna, 2:Milo", cfg.pets));
    flap_t f;
    flap_init(&f, &cfg, &OPS, NULL);
    if (preload) {
        flap_session_t *s = &f.st.sessions[0];
        s->used = s->verified = true;
        memcpy(s->hdr, HDR, 2);
        for (int i = 4; i < FLAP_KEY_LEN; i++) { s->k[i] = key(i); s->known |= 1u << i; }
        f.st.active = 0;
        f.st.next_session = 1;
    }
    return f;
}

static flap_time_t at(int h, int m, int s)
{
    return (flap_time_t){ .valid = true, .hour = (uint8_t)h, .min = (uint8_t)m, .sec = (uint8_t)s };
}

// Build a plaintext frame and XOR it with the session keystream.
static void frame(uint8_t *b, int n, unsigned reg, int rlen)
{
    memset(b, 0, n);
    b[0] = 0x01;
    b[4] = (uint8_t)(n - 2);
    b[5] = 0x84;
    b[6] = (uint8_t)(reg >> 8);
    b[7] = (uint8_t)reg;
    b[9] = (uint8_t)rlen;
}
static void encrypt(uint8_t *b, int n)
{
    memcpy(b + 2, HDR, 2);
    for (int i = 4; i < n; i++) b[i] ^= key(i);
}
static void send(flap_t *f, uint8_t *b, int n, flap_time_t t, int64_t ms)
{
    encrypt(b, n);
    flap_handle_frame(f, b, n, t, ms);
}

static void send_lock_report(flap_t *f, int code, flap_time_t t, int64_t ms, uint8_t *chk)
{
    uint8_t b[12];
    frame(b, 12, 36, 1);
    b[10] = (uint8_t)code;
    uint8_t x = 0;
    for (int i = 4; i < 11; i++) x ^= b[i];
    b[11] = x ^ 0x2C;
    encrypt(b, 12);
    if (chk) { *chk = 0; for (int i = 4; i < 12; i++) *chk ^= b[i]; }
    flap_handle_frame(f, b, 12, t, ms);
}

static void send_movement(flap_t *f, int h, int m, int dir, flap_time_t t, int64_t ms)
{
    uint8_t b[24];
    frame(b, 24, 1024, 13);
    b[11] = (uint8_t)h; b[12] = (uint8_t)m; b[13] = (uint8_t)dir;
    send(f, b, 24, t, ms);
}

static void send_battery(flap_t *f, int adc, int h, int m, flap_time_t t, int64_t ms)
{
    uint8_t b[14];
    frame(b, 14, 33, 3);
    b[10] = (uint8_t)adc; b[11] = (uint8_t)h; b[12] = (uint8_t)m;
    send(f, b, 14, t, ms);
}

static void pet_event(flap_t *f, int h, int m, int slot, int dir, int64_t ms)
{
    send_movement(f, h, m, dir, at(h, m, 0), ms);
    uint8_t b[14];
    frame(b, 14, 528 + 3 * (slot - 1), 3);
    b[12] = (uint8_t)dir;
    send(f, b, 14, at(h, m, 0), ms);
}

static void unknown_exit(flap_t *f, int h, int m, int64_t ms)
{
    uint8_t b[20];
    frame(b, 20, 621, 9);
    b[10] = (uint8_t)h; b[11] = (uint8_t)m;
    send(f, b, 20, at(h, m, 0), ms);
}

static void test_learns_key_and_pushes_after_parity(void)
{
    flap_t f = make(false, false);
    send_movement(&f, 14, 25, 0x61, at(14, 25, 0), 0);
    flap_session_t *s = &f.st.sessions[f.st.active];
    const int learned[] = { 4, 5, 6, 7, 8, 9, 11, 12 };
    for (int i = 0; i < 8; i++) CHECK((s->known & (1u << learned[i])) && s->k[learned[i]] == key(learned[i]));
    CHECK(!(s->known & (1u << 10)) && spy.keys == 0);

    uint8_t chk;
    send_lock_report(&f, FLAP_LOCK_KEEP_IN, at(14, 25, 10), 100, &chk);
    CHECK(s->k[10] == key(10));
    CHECK(f.st.lock_mode == FLAP_LOCK_KEEP_IN);
    CHECK(!s->verified && spy.keys == 0);

    send_battery(&f, 160, 15, 10, at(15, 10, 0), 200);
    CHECK(s->verified && spy.keys == 1 && spy.chk12 == chk);
    for (int i = 0; i < 8; i++) CHECK(spy.k4_11[i] == key(4 + i));
    CHECK(f.dirty);
}

static void test_skips_clock_near_top_of_hour_or_without_time(void)
{
    flap_t f = make(false, false);
    send_movement(&f, 14, 1, 0x61, at(14, 1, 0), 0);
    send_movement(&f, 14, 58, 0x61, at(14, 58, 30), 0);
    send_movement(&f, 14, 30, 0x61, (flap_time_t){ 0 }, 0);
    CHECK(!(f.st.sessions[f.st.active].known & ((1u << 11) | (1u << 12))));
}

static void test_timezone_mismatch_never_pushes_key(void)
{
    flap_t f = make(false, false);
    send_movement(&f, 14, 25, 0x61, at(15, 25, 0), 0);
    send_lock_report(&f, 1, at(15, 25, 10), 100, NULL);
    send_battery(&f, 160, 15, 10, at(16, 10, 0), 200);
    CHECK(!flap_key_verified(&f) && spy.keys == 0);
}

static void test_relearns_corrupt_clock_key(void)
{
    flap_t f = make(true, false);
    flap_session_t *s = &f.st.sessions[0];
    s->verified = false;
    uint8_t chk;
    send_lock_report(&f, 0, at(14, 20, 0), 0, &chk);
    s->k[11] ^= 0x40; s->k[12] ^= 0x40; s->k[10] = 0;
    send_movement(&f, 14, 25, 0x61, at(14, 25, 0), 10);
    CHECK(s->k[11] == key(11) && s->k[12] == key(12) && s->k[10] == key(10) && !s->verified);
}

static void test_resync_key(void)
{
    flap_t f = make(true, false);
    f.st.sessions[0].has_chk12 = true;
    f.st.sessions[0].chk12 = 0x64;
    flap_sync_key(&f);
    CHECK(spy.keys == 1 && spy.chk12 == 0x64);
    // state restored after a reboot pushes the same key
    flap_t g;
    flap_init(&g, &f.cfg, &OPS, &f.st);
    flap_sync_key(&g);
    CHECK(spy.keys == 2);
}

static void test_session_eviction_keeps_active(void)
{
    flap_t f = make(true, false);
    for (int i = 0; i < 20; i++) {
        uint8_t b[12];
        frame(b, 12, 36, 1);
        encrypt(b, 12);
        b[2] = 0x10; b[3] = (uint8_t)i;
        flap_handle_frame(&f, b, 12, at(10, 10, 0), i);
        CHECK(f.st.active >= 0 && f.st.sessions[f.st.active].hdr[1] == i);
    }
}

static void test_lock_report_and_dedup(void)
{
    flap_t f = make(true, false);
    send_lock_report(&f, 0, at(10, 0, 0), 1000000, NULL);
    CHECK(f.st.lock_mode == FLAP_LOCK_UNLOCKED);
    // the 12B report teaches chk12, which does not change on the following frames
    int first = spy.publishes;
    send_lock_report(&f, 0, at(10, 0, 3), 1003000, NULL);
    CHECK(spy.publishes == first);
    send_lock_report(&f, 0, at(10, 0, 6), 1006000, NULL);
    CHECK(spy.publishes > first);
}

static void test_battery(void)
{
    flap_t f = make(true, false);
    send_battery(&f, 160, 19, 0x80 | 45, at(19, 45, 0), 0);
    CHECK(f.st.battery.valid && f.st.battery.adc == 160);
    CHECK(flap_battery_volts(&f) > 5.709 && flap_battery_volts(&f) < 5.711);
    CHECK(flap_battery_pct(&f) == 82);
    CHECK(!strcmp(f.st.battery.clock, "19:45"));
    f.st.battery.adc = 0;
    CHECK(flap_battery_pct(&f) == 0);
    f.st.battery.adc = 255;
    CHECK(flap_battery_pct(&f) == 100);
}

static void test_16b_battery_updates_lock(void)
{
    flap_t f = make(true, false);
    uint8_t b[16];
    frame(b, 16, 33, 5);
    b[10] = 140; b[11] = 8; b[12] = 5; b[13] = 3;
    send(&f, b, 16, at(8, 5, 0), 0);
    CHECK(f.st.lock_mode == FLAP_LOCK_LOCKED && !strcmp(f.st.battery.clock, "08:05"));
}

static void test_curfew_schedule_and_telemetry(void)
{
    flap_t f = make(true, false);
    uint8_t b[17];
    frame(b, 17, 519, 6);
    b[10] = 2; b[11] = 19; b[12] = 0; b[13] = 6; b[14] = 30;
    send(&f, b, 17, at(12, 0, 0), 0);
    CHECK(f.st.curfew.valid && f.st.curfew.state_code == 2);
    CHECK(f.st.curfew.lock_min == 19 * 60 && f.st.curfew.unlock_min == 6 * 60 + 30);
    uint8_t c[27];
    frame(c, 27, 634, 16);
    c[10] = 0x02;
    send(&f, c, 27, at(22, 0, 0), 10);
    CHECK(f.st.flap_curfew == FLAP_CURFEW_OPEN && !flap_in_curfew(&f, at(22, 0, 0)));
    frame(c, 27, 634, 16);
    c[10] = 0x01;
    send(&f, c, 27, at(12, 0, 0), 20);
    CHECK(f.st.flap_curfew == FLAP_CURFEW_LOCKED && flap_in_curfew(&f, at(12, 0, 0)));
}

static void test_command_status_failures(void)
{
    flap_t f = make(true, false);
    f.st.lock_mode = FLAP_LOCK_CURFEW;
    flap_command_progress(&f, false);
    CHECK(!strcmp(f.cmd_status, "transmitted"));
    flap_command_progress(&f, true);
    CHECK(!strcmp(f.cmd_status, "acked"));

    flap_request_lock(&f, FLAP_LOCK_UNLOCKED, 1000000);
    CHECK(!strcmp(f.cmd_status, "sending Unlocked") && spy.locks == 1 && spy.last_lock == 0);
    flap_tick(&f, at(10, 0, 0), 1000000 + FLAP_CMD_TIMEOUT_MS - 1);
    CHECK(f.pending_target == FLAP_LOCK_UNLOCKED);
    flap_tick(&f, at(10, 0, 0), 1000000 + FLAP_CMD_TIMEOUT_MS);
    CHECK(f.pending_target < 0 && strstr(f.cmd_status, "failed: timeout"));

    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 2000000);
    send_lock_report(&f, 0, at(10, 0, 0), 2000000, NULL);
    CHECK(!strcmp(f.cmd_status, "failed: flap reported Unlocked instead of Keep In") && spy.failures == 2);

    flap_request_lock(&f, FLAP_LOCK_LOCKED, 3000000);
    send_lock_report(&f, FLAP_LOCK_LOCKED, at(10, 1, 0), 3000000, NULL);
    CHECK(!strcmp(f.cmd_status, "confirmed") && spy.failures == 2);

    spy.lock_ok = false;
    flap_request_lock(&f, FLAP_LOCK_CURFEW, 4000000);
    CHECK(f.pending_target < 0 && spy.failures == 3);

    flap_refuse_lock(&f, FLAP_LOCK_KEEP_OUT, "listening");
    CHECK(!strcmp(f.cmd_status, "failed: listening") && spy.failures == 4 && spy.locks == 4);    // not sent
    flap_refuse_lock(&f, 9, "listening");
    CHECK(spy.failures == 4);
}

// acknowledges the write in flight and lets the next one go
static void next_write(flap_t *f, int64_t ms)
{
    flap_command_progress(f, true);
    flap_tick(f, at(10, 0, 0), ms);
}

static void test_curfew_written_into_the_flap(void)
{
    flap_t f = make(true, false);
    flap_set_curfew_times(&f, 21 * 60 + 15, 7 * 60 + 30);
    flap_write_curfew(&f, 0);
    CHECK(spy.writes == 1 && spy.last_reg == 520 && spy.last_val == 21);
    CHECK(!strcmp(f.cmd_status, "sending curfew times"));
    flap_command_progress(&f, false);               // transmitted: wait for the ack
    flap_tick(&f, at(10, 0, 0), 1000);
    CHECK(spy.writes == 1);
    next_write(&f, 2000);
    CHECK(spy.writes == 2 && spy.last_reg == 521 && spy.last_val == 15);
    next_write(&f, 3000);
    CHECK(spy.writes == 3 && spy.last_reg == 522 && spy.last_val == 7);
    next_write(&f, 4000);
    CHECK(spy.writes == 4 && spy.last_reg == 523 && spy.last_val == 30);
    next_write(&f, 5000);
    CHECK(spy.writes == 4 && spy.locks == 0 && !strcmp(f.cmd_status, "curfew times written"));

    // turned on while writing: the state, then the lock mode, after the times
    flap_write_curfew(&f, 10000);
    flap_request_curfew(&f, true, 10000);
    CHECK(spy.locks == 0);
    for (int i = 1; i <= 4; i++) next_write(&f, 10000 + i);
    CHECK(spy.writes == 9 && spy.last_reg == FLAP_REG_CURFEW && spy.last_val == FLAP_CURFEW_STATE_ON);
    next_write(&f, 10010);
    CHECK(spy.locks == 1 && spy.last_lock == FLAP_LOCK_CURFEW);

    // saved again while writing: written again afterwards
    f.pending_target = -1;
    flap_write_curfew(&f, 20000);
    next_write(&f, 20001);
    flap_set_curfew_times(&f, 22 * 60, 7 * 60 + 30);
    flap_write_curfew(&f, 20002);                   // already writing
    CHECK(spy.writes == 11);
    for (int i = 0; i < 3; i++) next_write(&f, 20003 + i);
    CHECK(spy.writes == 14 && spy.last_reg == 520 && spy.last_val == 22 && spy.failures == 0);

    // another lock mode stops the writing
    flap_request_lock(&f, FLAP_LOCK_UNLOCKED, 30000);
    CHECK(!f.schedule.step && spy.failures == 1 && spy.locks == 2);
}

static void test_curfew_write_failures(void)
{
    flap_t f = make(false, false);                  // no verified key
    flap_write_curfew(&f, 0);
    CHECK(!spy.writes && spy.failures == 1 && strstr(spy.reason, "key verification"));

    flap_t g = make(true, false);
    flap_write_curfew(&g, 0);
    flap_tick(&g, at(10, 0, 0), FLAP_CMD_TIMEOUT_MS);
    CHECK(!g.schedule.step && spy.failures == 1 && strstr(spy.reason, "no answer"));
    spy.write_ok = false;                           // busy, or listening
    flap_write_curfew(&g, 100000);
    CHECK(!g.schedule.step && spy.failures == 2);
}

static void test_lock_refused_without_verified_key(void)
{
    flap_t f = make(false, false);
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 0);
    CHECK(spy.locks == 0 && strstr(f.cmd_status, "waiting for key verification"));
    flap_request_lock(&f, 9, 0);
    CHECK(spy.locks == 0 && spy.failures == 1);
}

static void test_in_out_looked_in(void)
{
    flap_t f = make(true, false);
    f.st.lock_mode = FLAP_LOCK_UNLOCKED;
    pet_event(&f, 10, 0, 1, 0x61, 100000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_IN);
    pet_event(&f, 10, 1, 1, 0x40, 200000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_LOOKED_IN);
    pet_event(&f, 10, 2, 1, 0x62, 300000);
    CHECK(f.st.location[0] == FLAP_LOC_OUTSIDE && f.st.last_event.dir == FLAP_DIR_OUT);
    char text[80];
    pet_event(&f, 18, 55, 1, 0x61, 400000);
    flap_format_event(&f, &f.st.last_event, text, sizeof text);
    CHECK(!strcmp(text, "Luna in \xc2\xb7 18:55"));
    pet_event(&f, 21, 14, 1, 0x61, 500000);
    flap_format_event(&f, &f.st.last_event, text, sizeof text);
    CHECK(!strcmp(text, "Luna in \xc2\xb7 21:14"));
    CHECK(spy.events == 5);
}

static void test_toggle_on_in(void)
{
    flap_t f = make(true, true);
    f.st.lock_mode = FLAP_LOCK_UNLOCKED;
    f.st.location[0] = f.st.location[1] = FLAP_LOC_INSIDE;
    pet_event(&f, 12, 0, 1, 0x61, 100000);
    CHECK(f.st.location[0] == FLAP_LOC_OUTSIDE && f.st.last_event.dir == FLAP_DIR_OUT);
    pet_event(&f, 12, 10, 1, 0x61, 200000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE);
    f.st.lock_mode = FLAP_LOCK_CURFEW;
    pet_event(&f, 20, 0, 1, 0x61, 300000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_IN);
    f.st.lock_mode = FLAP_LOCK_KEEP_IN;
    pet_event(&f, 12, 30, 1, 0x61, 400000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_IN);
}

static void test_unknown_exit_inference(void)
{
    flap_t f = make(true, true);
    f.st.lock_mode = FLAP_LOCK_UNLOCKED;
    f.st.location[0] = FLAP_LOC_INSIDE;
    f.st.location[1] = FLAP_LOC_OUTSIDE;
    unknown_exit(&f, 11, 15, 100000);
    CHECK(f.st.location[0] == FLAP_LOC_OUTSIDE && f.st.last_event.slot == 1 && f.st.last_event.inferred);
    CHECK(f.pending_unknown_exits == 0);
    f.st.location[0] = f.st.location[1] = FLAP_LOC_INSIDE;
    unknown_exit(&f, 11, 20, 200000);
    CHECK(f.st.last_event.slot == 0 && f.pending_unknown_exits == 1);
    pet_event(&f, 11, 25, 1, 0x61, 300000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_IN);
    CHECK(f.pending_unknown_exits == 0);
}

static void test_curfew_wrap_and_tried_to_go_out(void)
{
    flap_t f = make(true, false);
    CHECK(flap_in_curfew(&f, at(18, 30, 0)) && flap_in_curfew(&f, at(23, 59, 0)));
    CHECK(flap_in_curfew(&f, at(0, 0, 0)) && flap_in_curfew(&f, at(5, 59, 0)));
    CHECK(!flap_in_curfew(&f, at(6, 0, 0)) && !flap_in_curfew(&f, at(12, 0, 0)));
    CHECK(!flap_in_curfew(&f, (flap_time_t){ 0 }));
    f.st.curfew.valid = true;
    f.st.curfew.lock_min = 9 * 60;
    f.st.curfew.unlock_min = 17 * 60;
    CHECK(flap_in_curfew(&f, at(9, 0, 0)) && flap_in_curfew(&f, at(16, 59, 0)) && !flap_in_curfew(&f, at(17, 0, 0)));
    f.st.lock_mode = FLAP_LOCK_CURFEW;
    f.st.location[0] = FLAP_LOC_INSIDE;
    pet_event(&f, 10, 0, 1, 0x62, 100000);
    CHECK(f.st.last_event.dir == FLAP_DIR_TRIED_OUT && f.st.location[0] == FLAP_LOC_INSIDE);
}

static void test_set_pet_location(void)
{
    flap_t f = make(true, false);
    // a configured pet whose location is still unknown
    CHECK(flap_set_pet_location(&f, 1, FLAP_LOC_OUTSIDE, at(1, 2, 3)));
    CHECK(f.st.location[0] == FLAP_LOC_OUTSIDE && !strcmp(f.st.since[0], "01:02:03") && f.dirty);
    // the same location again is published, but keeps its time
    CHECK(flap_set_pet_location(&f, 1, FLAP_LOC_OUTSIDE, at(1, 2, 4)));
    CHECK(!strcmp(f.st.since[0], "01:02:03") && spy.pet_publishes == 2);
    CHECK(flap_set_pet_location(&f, 1, FLAP_LOC_INSIDE, at(1, 2, 5)));
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && !strcmp(f.st.since[0], "01:02:05"));
    // unknown pets and locations are refused
    CHECK(!flap_set_pet_location(&f, 0, FLAP_LOC_INSIDE, at(1, 2, 6)));
    CHECK(!flap_set_pet_location(&f, 9, FLAP_LOC_INSIDE, at(1, 2, 6)));
    CHECK(!flap_set_pet_location(&f, 3, FLAP_LOC_INSIDE, at(1, 2, 6)));
    CHECK(!flap_set_pet_location(&f, 1, FLAP_LOC_UNKNOWN, at(1, 2, 6)));
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.location[2] == FLAP_LOC_UNKNOWN && spy.pet_publishes == 3);

    CHECK(flap_location_from_name("inside") == FLAP_LOC_INSIDE);
    CHECK(flap_location_from_name("Outside") == FLAP_LOC_OUTSIDE);
    CHECK(flap_location_from_name("unknown") == -1 && flap_location_from_name("") == -1);
}

static void test_names_and_parsing(void)
{
    char pets[FLAP_MAX_PETS][FLAP_NAME_LEN];
    CHECK(flap_parse_pets("", pets));
    CHECK(flap_parse_pets(" 2 : Mr Tibbs ,8:Z", pets) && !strcmp(pets[1], "Mr Tibbs") && !strcmp(pets[7], "Z"));
    CHECK(!flap_parse_pets("0:A", pets) && !flap_parse_pets("9:A", pets) && !flap_parse_pets("Luna", pets));
    CHECK(!flap_parse_pets("1:", pets));
    uint16_t m;
    CHECK(flap_parse_hhmm("06:05", &m) && m == 365);
    CHECK(!flap_parse_hhmm("24:00", &m) && !flap_parse_hhmm("12:60", &m) && !flap_parse_hhmm("1200", &m));
    CHECK(flap_lock_from_name("keep in") == 1 && flap_lock_from_name("NotAMode") == -1);
}

// Report the flap clock at host hour h, the flap being off by `offset` hours.
static void clock_report(flap_t *f, int h, int offset, int minute)
{
    send_battery(f, 160, (h + offset) % 24, minute, at(h, minute, 0), h * 3600000LL + minute);
}

// A new session whose key is learned while the flap clock is off by `offset` hours.
static flap_t learned_with_offset(int start, int offset, int hours)
{
    flap_t f = make(false, false);
    send_movement(&f, (start + offset) % 24, 30, 0x61, at(start, 30, 0), 0);
    send_lock_report(&f, 1, at(start, 30, 5), 10, NULL);
    for (int i = 1; i < hours; i++) clock_report(&f, (start + i) % 24, offset, 30);
    return f;
}

static void test_key_proof_needs_enough_hours(void)
{
    // a correct clock is proven within 9 consecutive hours, whatever the start
    for (int start = 0; start < 24; start++) {
        flap_t f = learned_with_offset(start, 0, 2);
        CHECK(flap_key_verified(&f));
        int hours = 2;
        while (!flap_key_proven(&f)) {
            CHECK(hours < 9);
            clock_report(&f, (start + hours++) % 24, 0, 30);
        }
    }
}

static void test_wrong_offset_is_never_proven(void)
{
    // even offsets pass the even/odd check, but must never allow writing the clock
    for (int offset = 1; offset < 24; offset++) {
        for (int start = 0; start < 24; start++) {
            flap_t f = learned_with_offset(start, offset, 1);
            for (int i = 1; i < 48; i++) {
                clock_report(&f, (start + i) % 24, offset, 30);
                flap_tick(&f, at((start + i) % 24, 30, 10), i * 3600000LL);
                CHECK(!flap_key_proven(&f));
            }
            CHECK(spy.writes == 0);
        }
    }
}

static void test_false_verification_is_revoked(void)
{
    flap_t f = learned_with_offset(2, 2, 2);        // 02h and 03h with +2 h: passes parity
    CHECK(flap_key_verified(&f) && spy.keys == 1);
    clock_report(&f, 4, 2, 5);                      // near the top of the hour: ignored
    CHECK(flap_key_verified(&f) && spy.revoked == 0);
    clock_report(&f, 4, 2, 30);
    CHECK(!flap_key_verified(&f) && spy.revoked == 1);
}

static flap_t proven(void)
{
    flap_t f = learned_with_offset(0, 0, 9);
    CHECK(flap_key_proven(&f));
    return f;
}

static void test_clock_sync_sequence(void)
{
    flap_t f = proven();
    int64_t ms = 100000000;
    flap_command_progress(&f, true);
    CHECK(!strcmp(f.cmd_status, "acked"));
    snprintf(f.cmd_status, sizeof f.cmd_status, "confirmed");

    flap_tick(&f, (flap_time_t){ 0 }, ms);          // no time
    flap_tick(&f, at(10, 0, 10), ms);               // too close to the hour change
    flap_tick(&f, at(10, 58, 10), ms);
    flap_tick(&f, at(10, 20, 50), ms);
    CHECK(spy.writes == 0);
    flap_tick(&f, at(10, 20, 10), ms);
    CHECK(spy.writes == 1 && spy.last_reg == FLAP_REG_MINUTE && spy.last_val == 20);
    flap_command_progress(&f, false);               // transmitted: wait for the ack
    flap_tick(&f, at(10, 20, 15), ms + 5000);
    CHECK(spy.writes == 1);
    flap_command_progress(&f, true);
    flap_tick(&f, at(10, 20, 16), ms + 6000);
    CHECK(spy.writes == 2 && spy.last_reg == FLAP_REG_HOUR && spy.last_val == 10);
    CHECK(!f.clock.synced);
    flap_command_progress(&f, true);
    flap_tick(&f, at(10, 20, 22), ms + 12000);
    CHECK(f.clock.synced && !strcmp(f.clock.synced_at, "10:20:22"));
    CHECK(!strcmp(f.cmd_status, "confirmed"));      // lock command status untouched

    // nothing more until the daily resynchronisation
    flap_tick(&f, at(12, 20, 0), ms + 7200000);
    CHECK(spy.writes == 2);
    flap_tick(&f, at(10, 20, 22), ms + 12000 + FLAP_CLOCK_PERIOD_MS);
    CHECK(spy.writes == 3);
}

static void finish_sync(flap_t *f, int h, int m, int64_t ms)
{
    flap_tick(f, at(h, m, 10), ms);
    for (int i = 0; i < 2; i++) {
        flap_command_progress(f, true);
        flap_tick(f, at(h, m, 12), ms + 2000);
    }
    CHECK(f->clock.synced && !f->clock.step);
}

static void test_clock_sync_on_dst_and_wrong_flap_clock(void)
{
    flap_t f = proven();
    int64_t ms = 100000000;
    finish_sync(&f, 1, 30, ms);
    int writes = spy.writes, keys = spy.keys;

    flap_time_t summer = at(3, 30, 0);
    summer.dst = true;
    flap_tick(&f, summer, ms + 600000);             // daylight saving change
    CHECK(spy.writes == writes + 1);

    f = proven();
    finish_sync(&f, 1, 30, ms);
    writes = spy.writes;
    keys = spy.keys;
    clock_report(&f, 14, 1, 30);                    // the flap is one hour off
    CHECK(flap_key_verified(&f) && flap_key_proven(&f));    // a proven key is kept
    CHECK(spy.revoked == 0 && spy.keys == keys && f.clock.flap_wrong);
    flap_tick(&f, at(2, 0 + 15, 0), ms + FLAP_CLOCK_WRONG_MS - 1);
    CHECK(spy.writes == writes);
    flap_tick(&f, at(2, 31, 0), ms + 2000 + FLAP_CLOCK_WRONG_MS);
    CHECK(spy.writes == writes + 1);
}

static void test_clock_sync_failures(void)
{
    flap_t f = proven();
    int64_t ms = 100000000;
    spy.write_ok = false;                           // radio busy
    flap_tick(&f, at(10, 20, 0), ms);
    CHECK(!f.clock.step);
    spy.write_ok = true;
    flap_tick(&f, at(10, 20, 0), ms + FLAP_CLOCK_BUSY_MS - 1);
    CHECK(spy.writes == 0);
    ms += FLAP_CLOCK_BUSY_MS;
    flap_tick(&f, at(10, 21, 0), ms);
    CHECK(spy.writes == 1 && f.clock.step == 1);
    flap_tick(&f, at(10, 21, 40), ms + FLAP_CMD_TIMEOUT_MS);    // no answer
    CHECK(!f.clock.step && !f.clock.synced);
    flap_tick(&f, at(10, 22, 0), ms + FLAP_CLOCK_RETRY_MS - 1);
    CHECK(spy.writes == 1);
    ms += FLAP_CLOCK_RETRY_MS;
    flap_tick(&f, at(10, 31, 0), ms);
    CHECK(spy.writes == 2);
    flap_request_lock(&f, FLAP_LOCK_LOCKED, ms + 1000);          // lock has priority
    CHECK(!f.clock.step && spy.locks == 1);
    flap_command_progress(&f, true);
    CHECK(!strcmp(f.cmd_status, "acked"));
    flap_tick(&f, at(10, 41, 0), ms + FLAP_CLOCK_RETRY_MS);      // lock timed out first
    CHECK(spy.failures == 1);
}

static void test_rename_and_unnamed_pets(void)
{
    flap_t f = make(true, false);
    char name[FLAP_NAME_LEN], list[272], text[80];
    CHECK(flap_pet_known(&f, 1) && flap_pet_known(&f, 2) && !flap_pet_known(&f, 3));
    CHECK(!flap_pet_known(&f, 0) && !flap_pet_known(&f, 9));

    // a pet the flap reports without a configured name appears as "Pet <slot>"
    f.st.lock_mode = FLAP_LOCK_UNLOCKED;
    pet_event(&f, 10, 0, 3, 0x61, 100000);
    CHECK(flap_pet_known(&f, 3));
    flap_pet_name(&f, 3, name, sizeof name);
    CHECK(!strcmp(name, "Pet 3"));

    CHECK(flap_rename_pet(&f, 3, "  Chlo\xc3\xa9: \"the cat\"  "));
    flap_pet_name(&f, 3, name, sizeof name);
    CHECK(!strcmp(name, "Chlo\xc3\xa9: \"the cat\""));
    flap_format_event(&f, &f.st.last_event, text, sizeof text);
    CHECK(!strncmp(text, "Chlo\xc3\xa9", 6));
    CHECK(f.st.location[2] == FLAP_LOC_INSIDE);

    // the stored list round-trips
    flap_format_pets(&f.cfg, list, sizeof list);
    CHECK(!strcmp(list, "1:Luna,2:Milo,3:Chlo\xc3\xa9: \"the cat\""));
    char pets[FLAP_MAX_PETS][FLAP_NAME_LEN];
    CHECK(flap_parse_pets(list, pets) && !memcmp(pets, f.cfg.pets, sizeof pets));

    // refused names leave the pet unchanged
    CHECK(!flap_rename_pet(&f, 1, "a,b") && !flap_rename_pet(&f, 1, "a\nb"));
    CHECK(!flap_rename_pet(&f, 1, "0123456789012345678901234567890x"));
    CHECK(!flap_rename_pet(&f, 0, "x") && !flap_rename_pet(&f, 9, "x"));
    CHECK(!strcmp(f.cfg.pets[0], "Luna"));

    // the longest names of all slots fit in the stored list
    for (int slot = 1; slot <= FLAP_MAX_PETS; slot++)
        CHECK(flap_rename_pet(&f, slot, "0123456789012345678901234567890"));
    flap_format_pets(&f.cfg, list, sizeof list);
    CHECK(strlen(list) == sizeof list - 1 && flap_parse_pets(list, pets));

    // the default name removes the name; a located pet stays known
    CHECK(flap_rename_pet(&f, 3, "Pet 3") && flap_rename_pet(&f, 4, "Pet 4"));
    CHECK(flap_pet_known(&f, 3) && !flap_pet_known(&f, 4) && !f.cfg.pets[3][0]);

    // an empty name forgets the pet: name, chip and location
    f.cfg_dirty = false;
    CHECK(flap_rename_pet(&f, 3, "") && f.cfg_dirty);
    CHECK(!flap_pet_known(&f, 3) && f.st.location[2] == FLAP_LOC_UNKNOWN && !f.st.since[2][0]);
    static const uint8_t NUMBER[FLAP_CHIP_LEN] = { 1, 2, 3, 4, 5, 0 };
    CHECK(flap_rename_pet(&f, 5, ""));
    CHECK(!flap_add_pet(&f, NUMBER, "  "));
    int slot = flap_add_pet(&f, NUMBER, "Felix");
    CHECK(slot && (f.cfg.numbered & (1u << (slot - 1))));
    CHECK(flap_rename_pet(&f, slot, "   "));
    CHECK(!flap_pet_known(&f, slot) && !(f.cfg.numbered & (1u << (slot - 1))));
    // its chip is ignored, until a pet has it again
    CHECK(f.cfg.ignored_count == 1 && !memcmp(f.cfg.ignored[0], NUMBER, FLAP_CHIP_LEN));
    CHECK(flap_add_pet(&f, NUMBER, "Felix") && f.cfg.ignored_count == 0);
}

static void test_ignored_chips_are_stored(void)
{
    flap_cfg_t cfg;
    char list[136];
    CHECK(flap_parse_ignored("250.268500000001, 0a1b2c3d4e,,", &cfg) && cfg.ignored_count == 2);
    flap_format_ignored(&cfg, list, sizeof list);
    CHECK(!strcmp(list, "250268500000001,0a1b2c3d4e"));
    CHECK(flap_parse_ignored("", &cfg) && cfg.ignored_count == 0);
    // a malformed entry is left out, the others are kept
    CHECK(!flap_parse_ignored("12345,0a1b2c3d4e", &cfg) && cfg.ignored_count == 1);

    // the stored list holds them all; beyond, the oldest gives way
    flap_t f = make(false, false);
    for (int i = 1; i <= FLAP_MAX_IGNORED + 1; i++) {
        const uint8_t number[FLAP_CHIP_LEN] = { (uint8_t)i, 0, 0, 0, 0x80, 0x3e };    // 250...
        CHECK(flap_add_pet(&f, number, "Felix") == 3 && flap_rename_pet(&f, 3, ""));
    }
    CHECK(f.cfg.ignored_count == FLAP_MAX_IGNORED && f.cfg.ignored[0][0] == 2);
    flap_format_ignored(&f.cfg, list, sizeof list);
    CHECK(strlen(list) == FLAP_MAX_IGNORED * 16 - 1 && list[strlen(list) - 1] == '9');
    CHECK(flap_parse_ignored(list, &cfg) && !memcmp(cfg.ignored, f.cfg.ignored, sizeof cfg.ignored));
}

// One record of a long report: a pet at the flap. `event` makes the record unique.
typedef struct { int event, chip, out0, out1; } record_t;

// chips given by their number instead of a repeated byte
enum { BLANK = 0x100, LUNA, MILO, STRANGER, FELIX, MAKER };
#define NUMBERS "1:250.268500000001, 2:0a1b2c3d4e"

static const uint8_t STRANGER_NUMBER[FLAP_CHIP_LEN] = { 9, 8, 7, 6, 5, 0 };
static bool other_session;      // reports of a session with another header and key

static void put_chip(uint8_t *to, int chip)
{
    flap_cfg_t cfg;
    CHECK(flap_parse_chips(NUMBERS, &cfg));
    if (chip < BLANK) memset(to, chip, FLAP_CHIP_LEN);
    else if (chip == BLANK) memset(to, 0, FLAP_CHIP_LEN);
    else if (chip == STRANGER) memcpy(to, STRANGER_NUMBER, FLAP_CHIP_LEN);
    else if (chip == FELIX) CHECK(flap_parse_chip("250269500000002", to));
    else if (chip == MAKER) CHECK(flap_parse_chip("985000000000003", to));
    else memcpy(to, cfg.numbers[chip - LUNA], FLAP_CHIP_LEN);
}

static bool typed;             // with the lengths and types, which the command key checks
static void send_long(flap_t *f, const record_t *records, int count, flap_time_t t, int64_t ms)
{
    uint8_t b[127];
    int n = 7 + 31 * count;
    frame(b, n, 0, 0);
    for (int i = 0; i < count; i++) {
        uint8_t *r = b + 6 + 31 * i;
        if (typed) { b[4] = (uint8_t)(n - 2); r[0] = 0x1e; r[1] = 0x13; }
        r[3] = (uint8_t)records[i].event;
        r[17] = (uint8_t)records[i].out0;
        r[18] = (uint8_t)records[i].out1;
        put_chip(r + 19, records[i].chip);
    }
    encrypt(b, n);
    if (other_session) {
        b[2] ^= 0xff;
        for (int i = 4; i < n; i++) b[i] ^= (uint8_t)(0x5a + i);
    }
    flap_handle_frame(f, b, n, t, ms);
}

static const flap_passage_t *newest(const flap_t *f)
{
    return &f->passages[(f->passage_id - 1) % FLAP_PASSAGES];
}

static void send_one(flap_t *f, int event, int chip, int out, int64_t ms)
{
    const record_t r = { event, chip, out, out ^ 0x20 };
    send_long(f, &r, 1, at(14, 0, (int)(ms / 1000) % 60), ms);
}

static flap_t make_numbered(void)
{
    flap_t f = make(false, false);
    other_session = false;
    CHECK(flap_parse_chips(NUMBERS, &f.cfg));
    return f;
}

static void check_number(const flap_t *f, const flap_passage_t *p, const char *expected)
{
    uint8_t number[FLAP_CHIP_LEN];
    char text[FLAP_CHIP_TEXT];
    CHECK(flap_passage_number(f, p, number));
    flap_format_chip(number, text);
    CHECK(!strcmp(text, expected));
}

// Passages of the two pets, then the record without a chip: its value, which alone turns
// both others into configured numbers, is the key of the chips. Takes three events.
static void send_pets_and_blank(flap_t *f, int event, int out)
{
    send_one(f, event, LUNA, out, 1000);
    send_one(f, event + 1, MILO, out, 2000);
    send_one(f, event + 2, BLANK, 0x62, 3000);
}

static void test_long_report_needs_a_chip_number_and_a_direction(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, MILO, 0x60, 0);
    CHECK(f.passage_id == 1 && f.st.active >= 0 && spy.events == 0);
    CHECK(spy.passages == 1);       // published even before its chip is read
    CHECK(flap_passage_slot(&f, newest(&f)) == 0 && flap_passage_dir(&f, newest(&f)) == -1);
    CHECK(!strcmp(newest(&f)->time, "14:00:00"));
    CHECK(!flap_label_passage(&f, 1, FLAP_DIR_OUT));     // an unread chip cannot calibrate

    send_one(&f, 2, LUNA, 0x60, 1000);
    send_one(&f, 3, BLANK, 0x62, 2000);
    CHECK(flap_passage_slot(&f, &f.passages[0]) == 2);
    CHECK(flap_label_passage(&f, 1, FLAP_DIR_OUT));
    CHECK(f.dirty && flap_passage_dir(&f, &f.passages[0]) == FLAP_DIR_OUT);
    CHECK(spy.events == 0 && f.st.location[1] == FLAP_LOC_UNKNOWN);    // only the next ones

    send_one(&f, 4, MILO, 0x60, 100000);
    CHECK(spy.events == 1 && f.st.location[1] == FLAP_LOC_OUTSIDE);
    CHECK(f.st.last_event.slot == 2 && f.st.last_event.dir == FLAP_DIR_OUT);
    send_one(&f, 5, MILO, 0x61, 200000);    // lowest bit of both bytes flipped
    CHECK(spy.events == 2 && f.st.location[1] == FLAP_LOC_INSIDE);

    // another code, or a chip of no pet, moves nobody
    send_one(&f, 6, MILO, 0x62, 300000);
    send_one(&f, 7, STRANGER, 0x60, 400000);
    CHECK(spy.events == 2 && f.st.location[1] == FLAP_LOC_INSIDE && f.passage_id == 7);
    CHECK(spy.passages == 6);       // all but the record without a chip
}

static void test_long_report_labelled_when_coming_in(void)
{
    flap_t f = make_numbered();
    send_pets_and_blank(&f, 1, 0x61);
    CHECK(flap_label_passage(&f, 1, FLAP_DIR_IN));
    send_one(&f, 4, MILO, 0x60, 60000);
    CHECK(spy.events == 1 && f.st.location[1] == FLAP_LOC_OUTSIDE);
}

static void test_long_report_repeats_and_second_record(void)
{
    flap_t f = make_numbered();
    const record_t two[] = { { 1, LUNA, 0x60, 0x40 }, { 2, MILO, 0x17, 0x77 } };
    send_long(&f, two, 2, at(12, 0, 0), 0);
    send_long(&f, two, 2, at(12, 0, 5), 5000);      // the flap repeats the report
    send_long(&f, two, 2, at(12, 1, 0), 60000);
    CHECK(f.passage_id == 2 && spy.passages == 2);
    // each position has its own key and direction bytes
    const record_t swapped[] = { { 3, MILO, 0x60, 0x40 }, { 4, LUNA, 0x17, 0x77 } };
    const record_t blanks[] = { { 5, BLANK, 0x62, 0x42 }, { 6, BLANK, 0x15, 0x75 } };
    send_long(&f, swapped, 2, at(12, 2, 0), 120000);
    send_long(&f, blanks, 2, at(12, 3, 0), 180000);
    const flap_passage_t *first = &f.passages[0], *second = &f.passages[1];
    CHECK(flap_passage_slot(&f, first) == 1 && flap_passage_slot(&f, second) == 2);
    CHECK(flap_label_passage(&f, 2, FLAP_DIR_OUT));
    CHECK(flap_passage_dir(&f, second) == FLAP_DIR_OUT && flap_passage_dir(&f, first) == -1);

    const record_t back[] = { { 7, LUNA, 0x60, 0x40 }, { 8, MILO, 0x16, 0x76 } };
    send_long(&f, back, 2, at(12, 5, 0), 300000);
    CHECK(spy.events == 1 && f.st.location[1] == FLAP_LOC_INSIDE);
    CHECK(!flap_label_passage(&f, 8, FLAP_DIR_LOOKED_IN) && !flap_label_passage(&f, 99, FLAP_DIR_IN));
    CHECK(!flap_label_passage(&f, 0, FLAP_DIR_IN));
}

static void test_records_without_chip_move_nobody_and_reset(void)
{
    flap_t f = make_numbered();
    send_pets_and_blank(&f, 1, 0x60);
    CHECK(flap_label_passage(&f, 1, FLAP_DIR_OUT));
    const uint8_t out = f.st.calib.out[0][0];         // stored as received, encrypted
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    CHECK(!flap_label_passage(&f, 3, FLAP_DIR_IN));    // the calibration stays
    CHECK(f.st.calib.out[0][0] == out);

    // even with the bytes of a direction, such a record moves nobody
    send_one(&f, 4, BLANK, 0x60, 60000);
    CHECK(spy.events == 0 && f.st.location[0] == FLAP_LOC_UNKNOWN);

    f.dirty = false;
    flap_reset_calibration(&f);
    CHECK(f.dirty && flap_passage_slot(&f, newest(&f)) == 0 && flap_passage_dir(&f, &f.passages[0]) == -1);
}

// The calibration is the key of the direction bytes: a pet which did not go through is read too.
static void test_calibration_reads_a_pet_which_stays(void)
{
    flap_t f = make_numbered();
    send_pets_and_blank(&f, 1, 0x60);
    CHECK(flap_label_passage(&f, 1, FLAP_DIR_OUT));
    send_one(&f, 4, MILO, 0x60, 60000);
    CHECK(spy.events == 1 && f.st.location[1] == FLAP_LOC_OUTSIDE);
    CHECK(!flap_label_passage(&f, 4, FLAP_DIR_IN));        // already read

    // read on the outside, it did not come in: it stays there, and the event tells it
    const record_t outside = { 5, MILO, 0x62, 0x41 };
    send_long(&f, &outside, 1, at(14, 2, 0), 120000);
    CHECK(flap_passage_dir(&f, newest(&f)) == FLAP_DIR_STAYED_OUT);
    CHECK(spy.events == 2 && f.st.location[1] == FLAP_LOC_OUTSIDE);
    CHECK(f.st.last_event.slot == 2 && f.st.last_event.dir == FLAP_DIR_STAYED_OUT);
    char text[80];
    flap_format_event(&f, &f.st.last_event, text, sizeof text);
    CHECK(strstr(text, "Milo did not come in"));
    CHECK(!flap_label_passage(&f, 5, FLAP_DIR_OUT));       // it must not calibrate
    // read on the inside, it did not go out
    const record_t inside = { 6, LUNA, 0x62, 0x40 };
    send_long(&f, &inside, 1, at(14, 3, 0), 180000);
    CHECK(spy.events == 3 && f.st.last_event.slot == 1 && f.st.last_event.dir == FLAP_DIR_STAYED_IN);
    flap_format_event(&f, &f.st.last_event, text, sizeof text);
    CHECK(strstr(text, "Luna did not go out"));
    CHECK(f.st.location[0] == FLAP_LOC_UNKNOWN);           // still where it was

    // the value of a record without a chip tells nothing
    send_one(&f, 7, MILO, 0x62, 240000);                   // 02 02
    CHECK(flap_passage_dir(&f, newest(&f)) == -1 && spy.events == 3);
    // another one is read as well: nothing is left to tell
    send_one(&f, 8, MILO, 0x64, 300000);                   // 04 04
    CHECK(flap_passage_dir(&f, newest(&f)) == FLAP_DIR_NOT_THROUGH && spy.events == 4);
    CHECK(f.st.location[1] == FLAP_LOC_OUTSIDE && !flap_label_passage(&f, 8, FLAP_DIR_OUT));
}

// A pet read without going through tells the calibration as well, from either side.
static void test_calibration_told_by_a_pet_which_stays(void)
{
    const struct { int out1; flap_dir_t dir; } told[] = {
        { 0x40, FLAP_DIR_STAYED_IN }, { 0x41, FLAP_DIR_STAYED_OUT },
    };
    for (int i = 0; i < 2; i++) {
        flap_t f = make_numbered();
        send_pets_and_blank(&f, 1, 0x60);                  // going out is 60 40
        const record_t stay = { 4, MILO, 0x62, told[i].out1 };
        send_long(&f, &stay, 1, at(14, 1, 0), 60000);
        CHECK(flap_passage_dir(&f, newest(&f)) == -1);
        CHECK(!flap_label_passage(&f, 4, FLAP_DIR_NOT_THROUGH));
        CHECK(flap_label_passage(&f, 4, told[i].dir));
        CHECK(flap_passage_dir(&f, newest(&f)) == (int)told[i].dir);
        CHECK(flap_passage_dir(&f, &f.passages[0]) == FLAP_DIR_OUT);
        send_one(&f, 5, MILO, 0x61, 120000);
        CHECK(spy.events == 1 && f.st.location[1] == FLAP_LOC_INSIDE);
    }
}

static void test_calibration_belongs_to_a_session_and_survives_reboots(void)
{
    flap_t f = make_numbered();
    send_pets_and_blank(&f, 1, 0x60);
    CHECK(flap_label_passage(&f, 1, FLAP_DIR_OUT));

    flap_state_t saved = f.st;
    flap_t rebooted;
    flap_init(&rebooted, &f.cfg, &OPS, &saved);
    send_one(&rebooted, 4, LUNA, 0x60, 60000);
    CHECK(spy.events == 1 && rebooted.st.location[0] == FLAP_LOC_OUTSIDE);

    flap_passage_t other_session = *newest(&rebooted);
    other_session.hdr[0] ^= 0xff;
    CHECK(flap_passage_slot(&rebooted, &other_session) == 0 && flap_passage_dir(&rebooted, &other_session) == -1);
}

static void test_chip_numbers_parsing(void)
{
    flap_cfg_t cfg;
    char text[FLAP_CHIP_TEXT];
    CHECK(flap_parse_chips("", &cfg) && !cfg.numbered);
    // country 4, number 1: 4 * 2^38 = 2^40, little endian
    CHECK(flap_parse_chips(" 8 : 004-000 000.000001 ", &cfg) && cfg.numbered == 0x80);
    const uint8_t expected[FLAP_CHIP_LEN] = { 1, 0, 0, 0, 0, 1 };
    CHECK(!memcmp(cfg.numbers[7], expected, FLAP_CHIP_LEN));
    CHECK(flap_parse_chips("1:250268500000001,2:0A1B2c3d4e", &cfg) && cfg.numbered == 3);
    flap_format_chip(cfg.numbers[0], text);
    CHECK(!strcmp(text, "250268500000001"));
    flap_format_chip(cfg.numbers[1], text);
    CHECK(!strcmp(text, "0a1b2c3d4e"));
    CHECK(flap_parse_chips("1:999274877906943", &cfg));       // the largest microchip number
    flap_format_chip(cfg.numbers[0], text);
    CHECK(!strcmp(text, "999274877906943"));
    const char *bad[] = { "9:250268500000001", "0:250268500000001", "250268500000001", "1:25026850000000",
                          "1:2502685000000012", "1:25026850000000a", "1:999274877906944", "1:0000000000",
                          "1:000000000000000", "1:", "1:0a1b2c3d4g" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(!flap_parse_chips(bad[i], &cfg));
}

static void test_chips_recognised_by_number(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, LUNA, 0x60, 0);
    uint8_t number[FLAP_CHIP_LEN];
    CHECK(!flap_passage_number(&f, newest(&f), number) && flap_passage_slot(&f, newest(&f)) == 0);
    send_one(&f, 2, BLANK, 0x62, 2000);              // the record without a chip gives the key
    CHECK(f.dirty && flap_passage_slot(&f, &f.passages[0]) == 1);
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    check_number(&f, &f.passages[0], "250268500000001");
    check_number(&f, newest(&f), "0000000000");

    // only the direction is left to tell, then every configured pet moves by itself
    CHECK(flap_label_passage(&f, 1, FLAP_DIR_OUT) && spy.events == 0);
    send_one(&f, 3, MILO, 0x60, 10000);
    CHECK(spy.events == 1 && f.st.location[1] == FLAP_LOC_OUTSIDE);
    check_number(&f, newest(&f), "0a1b2c3d4e");
    send_one(&f, 4, LUNA, 0x61, 20000);
    CHECK(spy.events == 2 && f.st.location[0] == FLAP_LOC_INSIDE);

    // a chip of no pet shows its number, which adds one
    send_one(&f, 5, STRANGER, 0x60, 30000);
    CHECK(spy.events == 2 && flap_passage_slot(&f, newest(&f)) == 0);
    check_number(&f, newest(&f), "0908070605");
    CHECK(flap_add_pet(&f, STRANGER_NUMBER, "Felix") == 3 && flap_passage_slot(&f, newest(&f)) == 3);
}

static void test_chip_key_needs_the_record_without_chip(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, MILO, 0x60, 1000);
    send_one(&f, 3, STRANGER, 0x60, 2000);
    CHECK(!f.st.chip_key.known);
    send_one(&f, 4, BLANK, 0x62, 3000);
    CHECK(f.st.chip_key.known == 1 && flap_passage_slot(&f, &f.passages[0]) == 1 &&
          flap_passage_slot(&f, &f.passages[1]) == 2);

    // without any configured number nothing is learned
    flap_t g = make(false, false);
    send_one(&g, 1, LUNA, 0x60, 0);
    send_one(&g, 2, BLANK, 0x62, 1000);
    CHECK(!g.st.chip_key.known);
}

static void test_chip_key_recovers_from_an_unusual_order(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, BLANK, 0x62, 0);       // first alone: the pet then looks like the blank
    send_one(&f, 2, LUNA, 0x60, 1000);
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    send_one(&f, 3, BLANK, 0x62, 3000);    // more frequent: it is the one without chip
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET && flap_passage_slot(&f, &f.passages[1]) == 1);
    // and a rarer pet does not take its place afterwards
    send_one(&f, 4, LUNA, 0x60, 9000);
    CHECK(flap_passage_slot(&f, newest(&f)) == 1);
}

// One pet only: it and the record without a chip come as often as each other, so only their
// direction bytes tell them apart: those of the record without a chip never change.
static void single_pet(flap_t *f, int event, int way, int64_t ms)
{
    const record_t pet = { event, MAKER, way >> 8, way & 0xff };
    const record_t blank = { event + 1, BLANK, 0x02, 0x02 };
    send_long(f, &pet, 1, at(14, 0, (int)(ms / 1000) % 60), ms);
    send_long(f, &blank, 1, at(14, 0, (int)(ms / 1000 + 10) % 60), ms + 10000);
}

static void test_single_pet_tells_the_record_without_chip_by_its_direction(void)
{
    flap_t f = make(false, false);
    other_session = false;
    single_pet(&f, 1, REC_CAME_IN, 0);
    CHECK(!f.st.chip_key.known);            // one way only: either value could be the pet
    single_pet(&f, 3, REC_CAME_IN, 60000);
    CHECK(!f.st.chip_key.known);
    single_pet(&f, 5, REC_WENT_OUT, 120000);
    CHECK(f.st.chip_key.known == 1 && (f.st.calib.out_known & 1));
    // the passages already received read right, those of the pet and the blank ones
    CHECK(flap_passage_dir(&f, &f.passages[0]) == FLAP_DIR_IN);
    CHECK(flap_passage_dir(&f, &f.passages[4]) == FLAP_DIR_OUT);
    CHECK(flap_passage_slot(&f, &f.passages[5]) == FLAP_NOT_A_PET);
    check_number(&f, &f.passages[4], "985000000000003");

    // the pet is offered, named, then followed without being told any direction
    uint8_t chips[4][FLAP_CHIP_LEN];
    CHECK(flap_new_chips(&f, chips, 4) == 1);
    int slot = flap_add_pet(&f, chips[0], "Barry");
    CHECK(slot >= 1);
    spy.events = 0;
    single_pet(&f, 7, REC_CAME_IN, 180000);
    CHECK(spy.events == 1 && f.st.location[slot - 1] == FLAP_LOC_INSIDE);
    single_pet(&f, 9, REC_WENT_OUT, 240000);
    CHECK(spy.events == 2 && f.st.location[slot - 1] == FLAP_LOC_OUTSIDE);
    single_pet(&f, 11, REC_STAYED_IN, 300000);      // looked out: stays where it is
    CHECK(f.st.location[slot - 1] == FLAP_LOC_OUTSIDE || f.st.location[slot - 1] == FLAP_LOC_INSIDE);
    CHECK(flap_passage_dir(&f, &f.passages[10]) == FLAP_DIR_STAYED_IN);

    // two values whose direction bytes both change are not taken for a blank
    flap_t g = make(false, false);
    const record_t a1 = { 1, MAKER, 0x01, 0x01 }, a2 = { 2, MAKER, 0x00, 0x00 };
    const record_t b1 = { 3, FELIX, 0x00, 0x00 }, b2 = { 4, FELIX, 0x01, 0x01 };
    send_long(&g, &a1, 1, at(14, 0, 1), 0);
    send_long(&g, &b1, 1, at(14, 0, 2), 1000);
    send_long(&g, &a2, 1, at(14, 0, 3), 2000);
    send_long(&g, &b2, 1, at(14, 0, 4), 3000);
    CHECK(!g.st.calib.out_known);
}

// With one pet, the record without a chip also comes second in a report with the pet's:
// the same second value after the pet went out and after it came in has no chip, and a pet
// going in and out at once is then read from the second record too.
static void test_single_pet_second_record(void)
{
    flap_t f = make(false, false);
    other_session = false;
    single_pet(&f, 1, REC_CAME_IN, 0);
    single_pet(&f, 3, REC_WENT_OUT, 60000);
    CHECK(f.st.calib.out_known == 1);
    uint8_t chips[4][FLAP_CHIP_LEN];
    CHECK(flap_new_chips(&f, chips, 4) == 1);
    int slot = flap_add_pet(&f, chips[0], "Barry");
    const record_t in_blank[2] = { { 5, MAKER, 0x01, 0x01 }, { 6, BLANK, 0x02, 0x02 } };
    const record_t out_blank[2] = { { 7, MAKER, 0x00, 0x00 }, { 8, BLANK, 0x02, 0x02 } };
    send_long(&f, in_blank, 2, at(14, 3, 0), 180000);
    CHECK(!(f.st.chip_key.known & 2));          // one way only
    send_long(&f, out_blank, 2, at(14, 4, 0), 240000);
    CHECK((f.st.chip_key.known & 2) && (f.st.calib.out_known & 2));
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET && f.st.location[slot - 1] == FLAP_LOC_OUTSIDE);
    // in and straight back out: both records are the pet
    const record_t in_out[2] = { { 9, MAKER, 0x01, 0x01 }, { 10, MAKER, 0x00, 0x00 } };
    spy.events = 0;
    send_long(&f, in_out, 2, at(14, 5, 0), 300000);
    CHECK(spy.events == 2 && f.st.location[slot - 1] == FLAP_LOC_OUTSIDE);
    CHECK(flap_passage_slot(&f, newest(&f)) == slot && flap_passage_dir(&f, newest(&f)) == FLAP_DIR_OUT);
}

// The same with the command key, which reads the directions of the first records only.
static void test_single_pet_second_record_with_command_key(void)
{
    flap_t f = make(false, false);
    other_session = false;
    rec_key_t *k = &f.st.records.key;
    k->valid = 1;
    memcpy(k->hdr, HDR, 2);
    for (int i = 4; i < REC_KEY_LEN; i++) k->k[i] = key(i);
    typed = true;
    const record_t blank = { 1, BLANK, 0x02, 0x02 }, in = { 2, MAKER, 0x01, 0x01 };
    send_long(&f, &blank, 1, at(14, 0, 0), 0);
    send_long(&f, &in, 1, at(14, 1, 0), 60000);
    uint8_t chips[4][FLAP_CHIP_LEN];
    CHECK(flap_new_chips(&f, chips, 4) == 1);
    int slot = flap_add_pet(&f, chips[0], "Barry");
    const record_t out_blank[2] = { { 3, MAKER, 0x00, 0x00 }, { 4, BLANK, 0x02, 0x02 } };
    const record_t in_blank[2] = { { 5, MAKER, 0x01, 0x01 }, { 6, BLANK, 0x02, 0x02 } };
    send_long(&f, out_blank, 2, at(14, 2, 0), 120000);
    CHECK(!(f.st.chip_key.known & 2));
    send_long(&f, in_blank, 2, at(14, 3, 0), 180000);
    CHECK((f.st.chip_key.known & 2) && (f.st.calib.out_known & 2));
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    // the pet in the second record only, after one without a chip (captured 2026-12-23)
    const record_t blank_out[2] = { { 7, BLANK, 0x02, 0x02 }, { 8, MAKER, 0x00, 0x00 } };
    spy.events = 0;
    send_long(&f, blank_out, 2, at(14, 4, 0), 240000);
    CHECK(spy.events == 1 && f.st.location[slot - 1] == FLAP_LOC_OUTSIDE);
    typed = false;
}

// The battery of a flap using records, from its check-ins (captured: 08b100b60b19..., 6.20 V)
static void test_battery_from_checkin(void)
{
    flap_t f = make(false, false);
    const uint8_t checkin[] = { 0x08, 0xb1, 0x00, 0xb6, 0x0b, 0x19, 0x00, 0x2a, 0xcd, 0xff };
    spy.publishes = 0;
    flap_checkin(&f, checkin, sizeof checkin, at(11, 25, 0), 1000);
    CHECK(f.st.battery.valid && f.st.battery.adc == 0xb6 && spy.publishes == 1);
    CHECK(fabs(flap_battery_volts(&f) - 6.20) < 0.001 && !strcmp(f.st.battery.clock, "11:25"));
    flap_checkin(&f, checkin, sizeof checkin, at(11, 25, 5), 6000);     // same: not again
    uint8_t down[sizeof checkin];
    memcpy(down, checkin, sizeof down);
    down[3] = 0xb5;
    flap_checkin(&f, down, sizeof down, at(11, 25, 10), 11000);         // jitter: not again
    CHECK(spy.publishes == 1);
    flap_checkin(&f, down, sizeof down, at(11, 41, 0), 16 * 60000);    // 15 minutes on
    CHECK(spy.publishes == 2 && f.st.battery.adc == 0xb5);
    down[3] = 0xb2;
    flap_checkin(&f, down, sizeof down, at(11, 41, 5), 16 * 60000 + 5000);  // moved by 3
    CHECK(spy.publishes == 3);
    // the percentage follows the cells: 5 NiMH cells read 6.20 V at 65 %
    CHECK(flap_battery_pct(&f) == 100);         // alkaline scale (6.20 V on 4.4..6.0)
    f.cfg.battery_type = FLAP_BATT_NIMH5;
    f.st.battery.adc = 0xb6;
    CHECK(flap_battery_pct(&f) == 65);
    f.st.battery.adc = 0xa8;                    // 5.89 V
    CHECK(flap_battery_pct(&f) == 24);
    f.st.battery.adc = 0x8b;                    // 5.24 V: over-discharged
    CHECK(flap_battery_pct(&f) == 0);
    f.cfg.battery_type = FLAP_BATT_NIMH4;
    f.st.battery.adc = 0x8b;                    // 5.24 V on 4 cells: 1.31 V each
    CHECK(flap_battery_pct(&f) > 85 && flap_battery_pct(&f) < 100);
    f.cfg.battery_type = FLAP_BATT_ALKALINE;
    // a battery in mV from a report wins for 3 hours
    f.checkin.mv_ms = 17 * 60000;
    f.st.battery_mv = 6100;
    flap_checkin(&f, checkin, sizeof checkin, at(11, 45, 0), 20 * 60000);
    CHECK(spy.publishes == 3 && f.st.battery_mv == 6100);
}

// Captured from a flap with one cat (2026-12-13/14, session c93f): each passage is a report
// of the cat followed ten seconds later by one without a chip. Seen on camera: in, out, in.
static void test_single_cat_capture(void)
{
    static const char *const reports[] = {
        "0107c93fe0b45311deaf8234cf58cdc24cc7f18aaf9b5eae22ac8dcfbc397eccab1d93e8a3f8",
        "010bc93fe0b45311dea0823bcf58cdc24cc7f139b4535ead2195d4bae87b90cdab1d93e8a374",
        "0171c93fe0b45311dea182c2d058cdc24cc7f1e84a7d5eaf23ac8dcfbc397eccad1d93e8a378",
        "0176c93fe0b45311dea282c9d058cdc24cc7f183b2535ead2195d4bae87b90cdad1d93e8a321",
        "014ec93fe0b45311dea382d1bb5fcdc24cc7f100a7d55eae22ac8dcfbc397eccac1d93e8a3a9",
        "0152c93fe0b45311dea482dbbb5fcdc24cc7f1208b535ead2195d4bae87b90cdac1d93e8a3c2",
    };
    flap_t f = make(false, false);
    for (int i = 0; i < 6; i++) {
        uint8_t b[38];
        for (int j = 0; j < 38; j++) sscanf(reports[i] + 2 * j, "%2hhx", &b[j]);
        flap_handle_frame(&f, b, sizeof b, at(22, 36, i), 1000000 * (i + 1));
    }
    CHECK(f.st.chip_key.known == 1 && (f.st.calib.out_known & 1));
    CHECK(flap_passage_dir(&f, &f.passages[0]) == FLAP_DIR_IN);
    CHECK(flap_passage_dir(&f, &f.passages[2]) == FLAP_DIR_OUT);
    CHECK(flap_passage_dir(&f, &f.passages[4]) == FLAP_DIR_IN);
    CHECK(flap_passage_slot(&f, &f.passages[1]) == FLAP_NOT_A_PET);
    check_number(&f, &f.passages[0], "953010006911289");

    // later the same day: the cat came in, then went out, each with the record without a
    // chip second in the same report
    static const char *const pairs[] = {
        "01ccc93f87b45311deb68216be5ecdc24cc7f1b84b745eae22ac8dcfbc397eccb62093e8a31b5c93c5b7bf8919fd3ff828c4f6b51e32dd978c52aafa7e2263e5f8ac1463e3",
        "016fc93f87b45311de8882bcbd5ecdc24cc7f1ffe85f5eaf23ac8dcfbc397eccb92093e8a31b5c93fbb7068a19fd3ff828c46cb61e32dd978c52aafa7e2263eaf8ac1463a6",
    };
    for (int i = 0; i < 2; i++) {
        uint8_t b[69];
        for (int j = 0; j < 69; j++) sscanf(pairs[i] + 2 * j, "%2hhx", &b[j]);
        flap_handle_frame(&f, b, sizeof b, at(17, 32 + 14 * i, 0), 10000000 * (i + 1));
    }
    CHECK(f.st.chip_key.known == 3 && f.st.calib.out_known == 3);
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    CHECK(f.st.chip_key_sure == 3);

    // 2026-12-15, after a restart (what was seen is forgotten, the keys are kept) and with
    // the cat added: in (69 B, no chip as record 2), out, then the record without a chip.
    // The cat's value was then the more frequent one in record 1, and replaced the key.
    uint8_t number[FLAP_CHIP_LEN];
    CHECK(flap_passage_number(&f, &f.passages[0], number));
    flap_cfg_t cfg = f.cfg;
    flap_state_t saved = f.st;
    flap_t g;
    flap_init(&g, &cfg, &OPS, &saved);
    CHECK(flap_add_pet(&g, number, "Barry") >= 1);
    static const char *const later[] = {
        "0118c93f87b45311de9c8289405dcdc24cc7f10508e35eae22ac8dcfbc397eccc02293e8a31b5c93efb757771afd3ff828c403b51e32dd978c52aafa7e226393faac146308",
        "01b0c93fe0b45311de9e82e3a05ccdc24cc7f160ff3e5eaf23ac8dcfbc397eccc22393e8a33d",
        "01b3c93fe0b45311de9f82e7a05ccdc24cc7f1c0a0535ead2195d4bae87b90cdc22393e8a346",
    };
    for (int i = 0; i < 3; i++) {
        uint8_t b[69];
        size_t n = strlen(later[i]) / 2;
        for (size_t j = 0; j < n; j++) sscanf(later[i] + 2 * j, "%2hhx", &b[j]);
        flap_handle_frame(&g, b, n, at(14 + i, 27, 0), 100000000LL * (i + 1));
    }
    CHECK(!memcmp(g.st.chip_key.key[0], saved.chip_key.key[0], FLAP_CHIP_LEN));
    CHECK(flap_passage_slot(&g, newest(&g)) == FLAP_NOT_A_PET);
}

static void test_chip_key_moves_the_pets_seen_just_before(void)
{
    flap_t f = make_numbered();
    // direction already calibrated for this session
    f.st.calib.out_known = 1;
    memcpy(f.st.calib.hdr, HDR, 2);
    f.st.calib.out[0][0] = 0x60 ^ key(23);
    f.st.calib.out[0][1] = 0x40 ^ key(24);
    send_one(&f, 1, LUNA, 0x60, 0);
    CHECK(spy.events == 0);
    send_one(&f, 2, BLANK, 0x62, 2000);
    CHECK(spy.events == 1 && f.st.location[0] == FLAP_LOC_OUTSIDE);
    send_one(&f, 3, BLANK, 0x62, 4000);
    CHECK(spy.events == 1);                 // once only
}

static void test_chip_key_follows_the_session_and_survives_reboots(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, BLANK, 0x62, 1000);

    flap_state_t saved = f.st;
    flap_t g;
    flap_init(&g, &f.cfg, &OPS, &saved);
    send_one(&g, 3, MILO, 0x60, 10000);     // no blank needed after a restart
    CHECK(flap_passage_slot(&g, newest(&g)) == 2);

    // after a new pairing the key is found again, without any naming
    other_session = true;
    send_one(&g, 4, MILO, 0x60, 20000);
    CHECK(flap_passage_slot(&g, newest(&g)) == 0);
    send_one(&g, 5, BLANK, 0x62, 21000);
    CHECK(flap_passage_slot(&g, &g.passages[1]) == 2);
    other_session = false;

    flap_reset_calibration(&g);
    CHECK(!g.st.chip_key.known && flap_passage_slot(&g, newest(&g)) == 0);
}

static flap_t make_unnumbered(const char *country)
{
    flap_t f = make(false, false);
    other_session = false;
    f.cfg.home_country = flap_country_number(country);
    return f;
}

static void test_countries_and_chip_lists(void)
{
    CHECK(flap_country_number("FR") == 250 && flap_country_number("gb") == 826);
    CHECK(!flap_country_number("XX") && !flap_country_number("") && !flap_country_number("F"));
    flap_cfg_t cfg;
    char list[200];
    CHECK(flap_parse_chips("3:250.269500000002,1:0a1b2c3d4e", &cfg));
    flap_format_chips(&cfg, list, sizeof list);
    CHECK(!strcmp(list, "1:0a1b2c3d4e,3:250269500000002"));
    CHECK(!flap_parse_chips("1:250268500000001,2:250268500000001", &cfg));    // used twice
    uint8_t number[FLAP_CHIP_LEN];
    CHECK(flap_parse_chip("250 268 500000001", number) && !flap_parse_chip("1:250268500000001", number));
}

static void test_chips_discovered_without_configuration(void)
{
    flap_t f = make_unnumbered("FR");
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, BLANK, 0x62, 1000);
    CHECK(!f.st.chip_key.known);            // one pet and one blank cannot be told apart yet
    send_one(&f, 3, FELIX, 0x60, 2000);     // two numbers of the country: only one key explains them
    CHECK(f.st.chip_key.known == 1);
    check_number(&f, &f.passages[0], "250268500000001");
    check_number(&f, &f.passages[2], "250269500000002");
    CHECK(flap_passage_slot(&f, &f.passages[1]) == FLAP_NOT_A_PET);

    uint8_t fresh[4][FLAP_CHIP_LEN];
    CHECK(flap_new_chips(&f, fresh, 4) == 2 && flap_new_chips(&f, fresh, 1) == 1);
    CHECK(flap_new_chips(&f, fresh, 4) == 2);
    CHECK(flap_add_pet(&f, fresh[0], "luna") == 1);        // joins the pet of that name
    CHECK(f.cfg_dirty && f.cfg.numbered == 1);
    CHECK(flap_add_pet(&f, fresh[1], "Felix") == 3);       // takes a free slot
    CHECK(flap_new_chips(&f, fresh, 4) == 0);
    CHECK(flap_passage_slot(&f, &f.passages[0]) == 1 && flap_passage_slot(&f, &f.passages[2]) == 3);
    char list[200];
    flap_format_chips(&f.cfg, list, sizeof list);
    CHECK(!strcmp(list, "1:250268500000001,3:250269500000002"));

    // the same chip renames its pet; invalid values are refused
    uint8_t felix[FLAP_CHIP_LEN], none[FLAP_CHIP_LEN] = { 0 };
    CHECK(flap_parse_chip("250269500000002", felix));
    CHECK(flap_add_pet(&f, felix, "Felix II") == 3 && !strcmp(f.cfg.pets[2], "Felix II"));
    CHECK(!flap_add_pet(&f, felix, "a,b") && !flap_add_pet(&f, felix, "") && !flap_add_pet(&f, none, "x"));
}

static void test_discovery_with_one_pet_waits_for_the_blank_to_stand_out(void)
{
    flap_t f = make_unnumbered("FR");
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, BLANK, 0x62, 1000);
    send_one(&f, 3, LUNA, 0x60, 2000);
    send_one(&f, 4, BLANK, 0x62, 3000);
    send_one(&f, 5, BLANK, 0x62, 4000);
    CHECK(!f.st.chip_key.known);
    send_one(&f, 6, BLANK, 0x62, 5000);
    CHECK(f.st.chip_key.known == 1);
    check_number(&f, &f.passages[0], "250268500000001");
    uint8_t fresh[2][FLAP_CHIP_LEN];
    CHECK(flap_new_chips(&f, fresh, 2) == 1);
}

static void test_discovery_needs_numbers_that_look_like_microchips(void)
{
    flap_t f = make_unnumbered("DE");       // the French numbers mean nothing here
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, BLANK, 0x62, 1000);
    send_one(&f, 3, FELIX, 0x60, 2000);
    send_one(&f, 4, BLANK, 0x62, 3000);
    CHECK(!f.st.chip_key.known);

    flap_t g = make_unnumbered("");         // a manufacturer code is recognised anywhere
    send_one(&g, 1, MAKER, 0x60, 0);
    send_one(&g, 2, BLANK, 0x62, 1000);
    send_one(&g, 3, BLANK, 0x62, 2000);
    send_one(&g, 4, BLANK, 0x62, 3000);
    CHECK(g.st.chip_key.known == 1);
    check_number(&g, &g.passages[0], "985000000000003");
}

// ---- settings of a flap using records ----

#define UTC 1796042520LL    // 2026-11-30 12:42:00

static flap_time_t utc_at(int64_t utc)
{
    return (flap_time_t){ .valid = true, .hour = 12, .min = 42, .utc = utc };
}

// A report of the session starting with the record of a setting.
static size_t setting_report(uint8_t *b, const rec_key_t *k, const uint8_t *target, uint8_t value, uint8_t place)
{
    uint8_t plain[50] = { 0 };
    plain[4] = sizeof plain - 2;
    plain[6] = 18;
    plain[7] = 0x11;
    memcpy(plain + 15, target, REC_TARGET_LEN);
    plain[22] = value;
    plain[23] = place;
    b[0] = 0x01;
    b[1] = 7;
    memcpy(b + 2, k->hdr, 2);
    for (size_t i = 4; i < sizeof plain; i++) b[i] = plain[i] ^ (i < REC_KEY_LEN ? k->k[i] : 0x5a);
    b[5] = k->raw5;
    return sizeof plain;
}

// A flap whose current session is HDR, with its key when keyed.
static flap_t make_records(bool keyed)
{
    flap_t f = make(false, false);
    f.st.sessions[0].used = true;
    memcpy(f.st.sessions[0].hdr, HDR, 2);
    f.st.active = 0;
    CHECK(flap_parse_chips("1:250000000000001,2:0a1b2c3d4e", &f.cfg));
    if (keyed) {
        rec_key_t *k = &f.st.records.key;
        k->valid = 1;
        memcpy(k->hdr, HDR, 2);
        k->raw5 = 0x42;
        for (int i = 0; i < REC_KEY_LEN; i++) k->k[i] = key(i);
        k->number = 100;
    }
    flap_tick(&f, utc_at(UTC), 0);
    return f;
}

static void test_records_lock_is_sent_and_confirmed(void)
{
    flap_t f = make_records(true);
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 0);
    rec_setting_t s;
    CHECK(spy.records == 1 && spy.locks == 0 && rec_read_command(&f.st.records.key, spy.record, 25, &s));
    CHECK(!memcmp(s.target, REC_FLAP, REC_TARGET_LEN) && s.value == REC_KEEP_IN && s.end == REC_FLAP_END);
    CHECK(s.number == 101 && f.st.records.key.number == 101 && !strcmp(f.cmd_status, "sending Keep In"));
    flap_command_progress(&f, true);
    CHECK(!strcmp(f.cmd_status, "acked"));

    // a second request waits for the first one, which is still followed
    flap_request_lock(&f, FLAP_LOCK_UNLOCKED, 100);
    CHECK(spy.records == 1 && spy.failures == 1 && f.pending_target == FLAP_LOCK_KEEP_IN);

    uint8_t b[64];
    size_t n = setting_report(b, &f.st.records.key, REC_FLAP, REC_KEEP_IN, 0);
    flap_handle_frame(&f, b, n, utc_at(UTC + 5), 5000);
    CHECK(f.st.lock_mode == FLAP_LOCK_KEEP_IN && f.pending_target < 0 && !strcmp(f.cmd_status, "confirmed"));
    CHECK(spy.passages == 0);

    // the flap reporting something else, and no answer at all
    flap_request_lock(&f, FLAP_LOCK_KEEP_OUT, 10000);
    n = setting_report(b, &f.st.records.key, REC_FLAP, REC_UNLOCKED, 0);
    flap_handle_frame(&f, b, n, utc_at(UTC + 20), 20000);
    CHECK(f.st.lock_mode == FLAP_LOCK_UNLOCKED && spy.failures == 2 && strstr(f.cmd_status, "instead of Keep Out"));
    flap_request_lock(&f, FLAP_LOCK_KEEP_OUT, 30000);
    flap_tick(&f, utc_at(UTC + 70), 30000 + FLAP_CMD_TIMEOUT_MS);
    CHECK(f.pending_target < 0 && spy.failures == 3 && strstr(f.cmd_status, "timeout"));
}

static void test_records_lock_refusals(void)
{
    flap_t f = make_records(true);
    spy.record_busy = true;
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 0);
    CHECK(strstr(f.cmd_status, "waiting") && f.pending_target < 0 && f.st.records.key.number == 100);
    spy.record_busy = false;
    flap_tick(&f, (flap_time_t){ 0 }, 0);    // no clock
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 0);
    CHECK(spy.records == 0 && strstr(f.cmd_status, "clock"));
    flap_tick(&f, utc_at(UTC), 0);
    f.st.records.key.hdr[1] ^= 1;            // the flap has another session now
    CHECK(!flap_command_key_ready(&f));
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 0);
    CHECK(spy.records == 0 && spy.locks == 0 && strstr(f.cmd_status, "new session"));
}

static uint8_t sent_value(const flap_t *f)
{
    rec_setting_t s;
    CHECK(rec_read_command(&f->st.records.key, spy.record, 25, &s) && !memcmp(s.target, REC_FLAP, 7));
    return s.value;
}

// The flap confirms the setting it was sent.
static void confirm(flap_t *f, uint8_t value, int64_t utc, int64_t ms)
{
    uint8_t b[64];
    size_t n = setting_report(b, &f->st.records.key, REC_FLAP, value, 0);
    b[1] = (uint8_t)(ms / 1000);
    flap_handle_frame(f, b, n, utc_at(utc), ms);
}

static void test_records_locked_and_repeated_requests(void)
{
    flap_t f = make_records(true);
    flap_request_lock(&f, FLAP_LOCK_LOCKED, 0);
    CHECK(spy.records == 1 && sent_value(&f) == REC_LOCKED);
    flap_request_lock(&f, FLAP_LOCK_LOCKED, 100);    // asked again: nothing more, no failure
    CHECK(spy.records == 1 && spy.failures == 0);
    confirm(&f, REC_LOCKED, UTC + 5, 5000);
    CHECK(f.st.lock_mode == FLAP_LOCK_LOCKED && !strcmp(f.cmd_status, "confirmed"));
}

static flap_time_t clock_at(int hour, int min)
{
    flap_time_t t = utc_at(UTC);
    t.hour = (uint8_t)hour;
    t.min = (uint8_t)min;
    return t;
}

// make_records keeps the flap in from 18:30 to 06:00.
static void test_records_curfew_applied_by_the_hub(void)
{
    flap_t f = make_records(true);
    flap_tick(&f, clock_at(12, 0), 0);
    CHECK(spy.records == 0 && !flap_curfew_enabled(&f));
    flap_request_lock(&f, FLAP_LOCK_CURFEW, 0);      // as chosen in the lock modes
    CHECK(flap_curfew_enabled(&f) && flap_reported_lock(&f) == FLAP_LOCK_CURFEW && spy.failures == 0);
    flap_tick(&f, clock_at(12, 0), 100);             // outside the times: unlocked
    CHECK(spy.records == 1 && sent_value(&f) == REC_UNLOCKED);
    confirm(&f, REC_UNLOCKED, UTC + 5, 5000);
    flap_tick(&f, clock_at(12, 1), 60000);
    flap_tick(&f, clock_at(18, 29), 200000);
    CHECK(spy.records == 1 && flap_reported_lock(&f) == FLAP_LOCK_CURFEW);

    flap_tick(&f, clock_at(18, 30), 300000);
    CHECK(spy.records == 2 && sent_value(&f) == REC_KEEP_IN);
    // no answer: sent again a minute after the failure at the earliest
    flap_tick(&f, clock_at(18, 31), 300000 + FLAP_CMD_TIMEOUT_MS);
    CHECK(spy.failures == 1 && spy.records == 2);
    flap_tick(&f, clock_at(18, 31), 300000 + FLAP_CURFEW_RETRY_MS);
    CHECK(spy.records == 3 && sent_value(&f) == REC_KEEP_IN);
    confirm(&f, REC_KEEP_IN, UTC + 400, 365000);
    flap_tick(&f, clock_at(23, 0), 900000);
    flap_tick(&f, clock_at(5, 59), 1000000);
    CHECK(spy.records == 3 && f.st.lock_mode == FLAP_LOCK_KEEP_IN);
    flap_tick(&f, clock_at(6, 0), 1100000);
    CHECK(spy.records == 4 && sent_value(&f) == REC_UNLOCKED);
    confirm(&f, REC_UNLOCKED, UTC + 1105, 1105000);

    // kept after a restart, and applied again
    flap_t g;
    flap_init(&g, &f.cfg, &f.ops, &f.st);
    CHECK(flap_curfew_enabled(&g));
    flap_tick(&g, clock_at(20, 0), 0);
    CHECK(spy.records == 5);
}

static void test_curfew_times_changed_while_running(void)
{
    flap_t f = make_records(true);
    flap_request_curfew(&f, true, 0);
    flap_tick(&f, clock_at(12, 0), 100);
    confirm(&f, REC_UNLOCKED, UTC + 5, 5000);
    flap_tick(&f, clock_at(12, 0), 6000);
    CHECK(spy.records == 1);
    f.cfg_dirty = false;
    flap_set_curfew_times(&f, 11 * 60, 13 * 60);     // the present time is now inside
    uint16_t lo, hi;
    flap_curfew_window(&f, &lo, &hi);
    CHECK(f.cfg_dirty && lo == 11 * 60 && hi == 13 * 60);
    flap_tick(&f, clock_at(12, 0), 7000);
    CHECK(spy.records == 2 && sent_value(&f) == REC_KEEP_IN);
    flap_set_curfew_times(&f, 24 * 60, 0);           // refused
    CHECK(f.cfg.fallback_lock_min == 11 * 60);
    // times once reported by the flap do not replace those of the hub curfew
    f.st.curfew.valid = true;
    f.st.curfew.lock_min = 60;
    flap_curfew_window(&f, &lo, &hi);
    CHECK(lo == 11 * 60 && hi == 13 * 60);
    // nothing to write into it: its curfew is that of the hub
    flap_write_curfew(&f, 8000);
    CHECK(!spy.writes && !f.schedule.step && spy.failures == 0);
}

static void test_records_have_no_curfew_but_that_of_the_hub(void)
{
    flap_t f = make_records(true);
    CHECK(!flap_in_curfew(&f, clock_at(20, 0)));
    f.st.hub_curfew = 1;
    CHECK(flap_in_curfew(&f, clock_at(20, 0)) && !flap_in_curfew(&f, clock_at(12, 0)));
}

static void test_records_curfew_other_windows(void)
{
    flap_t f = make_records(true);
    f.st.hub_curfew = 1;
    CHECK(flap_set_curfew_extra(&f, "12:00-13:30,,23:00-01:00"));
    CHECK(f.cfg.extra[0].on && !f.cfg.extra[1].on && f.cfg.extra[2].on && f.cfg_dirty);
    CHECK(flap_in_curfew(&f, clock_at(12, 30)) && !flap_in_curfew(&f, clock_at(13, 30)));
    CHECK(flap_in_curfew(&f, clock_at(23, 30)) && flap_in_curfew(&f, clock_at(0, 30)));
    CHECK(!flap_in_curfew(&f, clock_at(8, 0)));
    char text[48];
    flap_format_curfew_extra(&f.cfg, text, sizeof text);
    CHECK(!strcmp(text, "12:00-13:30,,23:00-01:00"));
    // a text which is not windows changes nothing
    CHECK(!flap_set_curfew_extra(&f, "12:00-13:30,x") && !flap_set_curfew_extra(&f, "1,2,3,4"));
    CHECK(!flap_set_curfew_extra(&f, "12:00-13:30,,,"));
    flap_format_curfew_extra(&f.cfg, text, sizeof text);
    CHECK(!strcmp(text, "12:00-13:30,,23:00-01:00"));
    CHECK(flap_set_curfew_extra(&f, ",,") && !flap_in_curfew(&f, clock_at(12, 30)));
    // one window at a time, the first being the main times
    CHECK(flap_set_curfew_window(&f, 0, "20:15-06:45") && f.cfg.fallback_lock_min == 20 * 60 + 15 &&
          f.cfg.fallback_unlock_min == 6 * 60 + 45);
    CHECK(flap_set_curfew_window(&f, 2, "12:00-13:00") && f.cfg.extra[1].on);
    CHECK(!flap_set_curfew_window(&f, 1, "12:00") &&
          !flap_set_curfew_window(&f, 4, "12:00-13:00") && !flap_set_curfew_window(&f, 1, "25:00-13:00"));
    flap_format_curfew_window(&f.cfg, 0, text, sizeof text);
    CHECK(!strcmp(text, "20:15-06:45"));
    flap_format_curfew_window(&f.cfg, 2, text, sizeof text);
    CHECK(!strcmp(text, "12:00-13:00"));
    CHECK(flap_set_curfew_window(&f, 2, "") && !f.cfg.extra[1].on);
    flap_format_curfew_window(&f.cfg, 2, text, sizeof text);
    CHECK(!text[0]);
    // the first window may be empty: it is then never in, and shown as nothing
    CHECK(flap_set_curfew_window(&f, 0, "") && f.cfg.fallback_lock_min == f.cfg.fallback_unlock_min);
    flap_format_curfew_window(&f.cfg, 0, text, sizeof text);
    CHECK(!text[0] && !flap_in_curfew(&f, clock_at(20, 0)));
    // only a flap using records has no first window
    flap_t plain = make(true, false);
    CHECK(!flap_set_curfew_window(&plain, 0, "") && plain.cfg.fallback_lock_min != plain.cfg.fallback_unlock_min);
    // the flap keeps nothing of them when it has no record key
    f.st.records.key.valid = 0;
    f.cfg.extra[0].on = true;
    f.cfg.extra[0].lock_min = 12 * 60;
    f.cfg.extra[0].unlock_min = 13 * 60;
    CHECK(!flap_in_curfew(&f, clock_at(12, 30)));
}

static void test_records_curfew_ends(void)
{
    // a lock mode chosen by hand ends it
    flap_t f = make_records(true);
    flap_request_curfew(&f, true, 0);
    flap_tick(&f, clock_at(20, 0), 100);
    confirm(&f, REC_KEEP_IN, UTC + 5, 5000);
    flap_request_lock(&f, FLAP_LOCK_KEEP_OUT, 10000);
    CHECK(!flap_curfew_enabled(&f) && sent_value(&f) == REC_KEEP_OUT);
    confirm(&f, REC_KEEP_OUT, UTC + 15, 15000);
    flap_tick(&f, clock_at(21, 0), 100000);
    CHECK(spy.records == 2 && flap_reported_lock(&f) == FLAP_LOCK_KEEP_OUT);

    // turning it off unlocks the flap
    flap_request_curfew(&f, true, 200000);
    flap_tick(&f, clock_at(21, 0), 200100);
    confirm(&f, REC_KEEP_IN, UTC + 205, 205000);
    flap_request_curfew(&f, false, 210000);
    CHECK(!flap_curfew_enabled(&f) && spy.records == 4 && sent_value(&f) == REC_UNLOCKED);

    // without the key of the session it cannot be turned on
    flap_t g = make_records(true);
    g.st.records.key.hdr[1] ^= 1;
    flap_request_curfew(&g, true, 0);
    CHECK(!flap_curfew_enabled(&g) && strstr(g.cmd_status, "new session"));

    // other flaps keep their own curfew
    flap_t h = make(true, false);
    flap_request_curfew(&h, true, 0);
    CHECK(spy.locks == 1 && spy.last_lock == FLAP_LOCK_CURFEW && !h.st.hub_curfew);
    flap_request_curfew(&h, false, 100000);
    CHECK(spy.locks == 2 && spy.last_lock == FLAP_LOCK_UNLOCKED);
}

static void test_records_access_needs_the_place_of_the_chip(void)
{
    flap_t f = make_records(true);
    CHECK(flap_pet_access(&f, 2) == -1);
    flap_request_access(&f, 2, FLAP_ACCESS_INDOOR, 0);
    CHECK(spy.records == 0 && spy.failures == 1 && strstr(f.cmd_status, "where it keeps this chip"));
    flap_request_access(&f, 7, FLAP_ACCESS_INDOOR, 0);     // no such pet
    CHECK(spy.failures == 1);

    // the flap reports the access of the chip: its place is then known
    const uint8_t target[REC_TARGET_LEN] = { 0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x00, 0x03 };
    uint8_t b[64];
    size_t n = setting_report(b, &f.st.records.key, target, REC_OUTDOOR, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC), 0);
    CHECK(flap_pet_access(&f, 2) == 0 && flap_pet_access(&f, 1) == -1);

    flap_request_access(&f, 2, FLAP_ACCESS_INDOOR, 1000);
    flap_request_access(&f, 2, FLAP_ACCESS_INDOOR, 1100);    // asked again: nothing more
    CHECK(spy.failures == 1);
    rec_setting_t s;
    CHECK(spy.records == 1 && rec_read_command(&f.st.records.key, spy.record, 25, &s));
    CHECK(!memcmp(s.target, target, REC_TARGET_LEN) && s.value == REC_INDOOR && s.place == 6 && s.end == 0);
    CHECK(!strcmp(f.cmd_status, "sending Milo Indoor only") && flap_pet_access(&f, 2) == 0);
    flap_request_lock(&f, FLAP_LOCK_UNLOCKED, 1500);    // waits for it
    CHECK(spy.records == 1 && f.pending_pet == 2);
    n = setting_report(b, &f.st.records.key, target, REC_INDOOR, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC + 5), 6000);
    CHECK(flap_pet_access(&f, 2) == 1 && !f.pending_pet && !strcmp(f.cmd_status, "confirmed"));

    flap_request_access(&f, 2, FLAP_ACCESS_OUTDOOR, 20000);
    flap_tick(&f, utc_at(UTC + 60), 20000 + FLAP_CMD_TIMEOUT_MS);
    CHECK(!f.pending_pet && strstr(f.cmd_status, "timeout") && flap_pet_access(&f, 2) == 1);
}

// The plain bytes of the latest request or acknowledgement: type, number and data.
static void check_background(const flap_t *f, uint8_t type, unsigned number, uint8_t d0, uint8_t d1, uint8_t d2)
{
    const rec_key_t *k = &f->st.records.key;
    const uint8_t *b = spy.background;
    uint8_t p[REC_REQUEST_LEN], x = 0;
    CHECK(b[0] == 1 && (b[2] ^ 0x07) == k->hdr[0] && b[3] == k->hdr[1] && b[5] == k->raw5);
    for (int i = 4; i < REC_REQUEST_LEN; i++) {
        p[i] = b[i] ^ k->k[i];
        if (i != 5) x ^= p[i];
    }
    CHECK(x == 0xb9 && p[4] == 16 && p[6] == type && !p[7] && (unsigned)(p[8] | p[9] << 8) == number);
    CHECK(p[14] == d0 && p[15] == d1 && p[16] == d2);
}

// A report of the session: plain bytes enciphered, those beyond the key with anything.
static void feed_report(flap_t *f, uint8_t *plain, size_t n, int64_t ms)
{
    static uint8_t seq;
    const rec_key_t *k = &f->st.records.key;
    uint8_t b[127];
    plain[4] = (uint8_t)(n - 2);
    b[0] = 0x01;
    b[1] = ++seq;
    memcpy(b + 2, k->hdr, 2);
    for (size_t i = 4; i < n; i++) b[i] = plain[i] ^ (i < REC_KEY_LEN ? k->k[i] : 0x5a);
    b[5] = k->raw5;
    flap_handle_frame(f, b, n, utc_at(UTC + ms / 1000), ms);
}

// The first answer to the request: its acknowledgement and the record of place 0.
static void feed_answer(flap_t *f, unsigned request, unsigned record, int64_t ms)
{
    uint8_t p[38] = { 0 };
    p[6] = 11;
    p[9] = (uint8_t)request;
    p[10] = (uint8_t)(request >> 8);
    p[15] = 0x01;
    p[18] = 18;
    p[19] = 0x11;
    p[21] = (uint8_t)record;
    p[22] = (uint8_t)(record >> 8);
    feed_report(f, p, sizeof p, ms);
}

static void feed_place(flap_t *f, unsigned record, const uint8_t *target, uint8_t value, uint8_t place, int64_t ms)
{
    uint8_t p[REC_LIST_LEN] = { 0 };
    p[6] = 18;
    p[7] = 0x11;
    p[9] = (uint8_t)record;
    p[10] = (uint8_t)(record >> 8);
    memcpy(p + 15, target, REC_TARGET_LEN);
    p[22] = value;
    p[23] = place;
    feed_report(f, p, sizeof p, ms);
}

static const uint8_t MILO_TARGET[REC_TARGET_LEN] = { 0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x00, 0x03 };
static const uint8_t TAG[REC_TARGET_LEN] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x00, 0x03 };
// microchip 250000000000009
static const uint8_t MICROCHIP[REC_TARGET_LEN] = { 0x09, 0x00, 0x00, 0x00, 0x80, 0x3e, 0x01 };

// A pet added with the button of the flap is announced by a record of type 16.
static void test_pet_added_at_the_flap_makes_the_hub_read_its_memory(void)
{
    flap_t f = make_records(true);
    uint8_t p[59] = { 0 };
    p[6] = 18;
    p[7] = REC_LEARNT;
    feed_report(&f, p, sizeof p, 1000);
    CHECK(f.list.wanted && spy.passages == 0);
    flap_tick(&f, utc_at(UTC), 1000 + FLAP_LIST_WAIT_MS - 1);
    CHECK(spy.backgrounds == 0);
    flap_tick(&f, utc_at(UTC), 1000 + FLAP_LIST_WAIT_MS);
    CHECK(spy.backgrounds == 1 && !strcmp(f.list.status, "reading"));

    // reported again while the memory is read: nothing starts over
    feed_report(&f, p, sizeof p, 30000);
    CHECK(f.list.step == 1 && spy.backgrounds == 1);

    // another type of record at that length is no such pet
    flap_t g = make_records(true);
    p[7] = 0x11;
    feed_report(&g, p, sizeof p, 1000);
    CHECK(!g.list.wanted);
}

static void test_chips_read_after_the_flap_connects(void)
{
    flap_t f = make_records(true);
    f.st.lock_mode = FLAP_LOCK_KEEP_IN;
    flap_connected(&f, 1000);
    flap_tick(&f, utc_at(UTC), 1000 + FLAP_LIST_WAIT_MS - 1);
    CHECK(spy.backgrounds == 0);
    flap_tick(&f, utc_at(UTC), 1000 + FLAP_LIST_WAIT_MS);
    CHECK(spy.backgrounds == 1 && !strcmp(f.list.status, "reading") && f.st.records.key.number == 101);
    check_background(&f, 0x01, 101, 0x11, 0x00, 0xff);

    feed_answer(&f, 101, 0x0183, 30000);
    CHECK(spy.backgrounds == 2);
    check_background(&f, 0x00, 0x0183, 0x11, 0, 0);
    CHECK(f.record_clock.flap_utc == 0);
    feed_place(&f, 0x0184, MILO_TARGET, REC_OUTDOOR, 1, 40000);
    check_background(&f, 0x00, 0x0184, 0x11, 0, 0);
    CHECK(f.record_clock.flap_utc == 0);     // the place carried no time
    CHECK(flap_pet_access(&f, 2) == 0 && !f.cfg_dirty);

    // chips of no configured pet become new pets
    feed_place(&f, 0x0185, TAG, REC_INDOOR, 3, 50000);
    CHECK(f.cfg_dirty && flap_pet_known(&f, 3) && !f.cfg.pets[2][0] && flap_pet_access(&f, 3) == 1);
    CHECK(!memcmp(f.cfg.numbers[2], TAG, FLAP_CHIP_LEN));
    feed_place(&f, 0x0186, MICROCHIP, REC_OUTDOOR, 4, 60000);
    char text[FLAP_CHIP_TEXT], name[FLAP_NAME_LEN], list[200];
    flap_format_chip(f.cfg.numbers[3], text);
    flap_pet_name(&f, 4, name, sizeof name);
    CHECK(!strcmp(text, "250000000000009") && !strcmp(name, "Pet 4") && flap_pet_access(&f, 4) == 0);
    flap_format_chips(&f.cfg, list, sizeof list);
    flap_cfg_t again;
    CHECK(flap_parse_chips(list, &again) && again.numbered == f.cfg.numbered);

    // an empty place is not the lock of the flap
    feed_place(&f, 0x0187, REC_FLAP, REC_UNLOCKED, 7, 70000);
    CHECK(f.st.lock_mode == FLAP_LOCK_KEEP_IN);
    check_background(&f, 0x00, 0x0187, 0x11, 0, 0);
    CHECK(spy.passages == 0);

    flap_tick(&f, utc_at(UTC + 70), 70000 + FLAP_LIST_STEP_MS);
    CHECK(!f.list.step && !f.list.wanted && !strncmp(f.list.status, "3 chips read", 12));

    // the next reading adds nothing, and forgets what has left its place
    flap_read_chips(&f, 200000);
    unsigned request = f.st.records.key.number;
    feed_answer(&f, request, 0x0190, 210000);
    f.cfg_dirty = false;
    feed_place(&f, 0x0191, REC_FLAP, REC_UNLOCKED, 1, 220000);
    feed_place(&f, 0x0192, TAG, REC_INDOOR, 3, 230000);
    CHECK(!f.cfg_dirty && flap_pet_access(&f, 2) == -1 && flap_pet_known(&f, 2) && !flap_pet_known(&f, 5));
    CHECK(flap_pet_access(&f, 3) == 1);
    // the last place ends the reading once acknowledged
    feed_place(&f, 0x0193, REC_FLAP, REC_UNLOCKED, REC_PLACES, 240000);
    check_background(&f, 0x00, 0x0193, 0x11, 0, 0);
    flap_tick(&f, utc_at(UTC + 240), 240500);
    CHECK(!f.list.step && !strncmp(f.list.status, "1 chips read", 12));
}

// The chip of a forgotten pet stays out of the pets at the next reading, as after a restart.
static void test_chip_reading_leaves_ignored_chips_out(void)
{
    flap_t f = make_records(true);
    flap_read_chips(&f, 0);
    feed_answer(&f, 101, 0x0183, 10000);
    feed_place(&f, 0x0184, TAG, REC_INDOOR, 3, 20000);
    flap_tick(&f, utc_at(UTC + 20), 20000 + FLAP_LIST_STEP_MS);
    CHECK(flap_pet_known(&f, 3) && !strncmp(f.list.status, "1 chips read", 12));
    CHECK(flap_rename_pet(&f, 3, "") && f.cfg.ignored_count == 1);

    flap_t g;
    flap_init(&g, &f.cfg, &OPS, &f.st);
    CHECK(g.cfg.ignored_count == 1);
    flap_tick(&g, utc_at(UTC + 100), 100000);
    flap_read_chips(&g, 100000);
    CHECK(!strcmp(g.list.status, "reading"));
    feed_answer(&g, g.st.records.key.number, 0x0190, 110000);
    feed_place(&g, 0x0191, TAG, REC_INDOOR, 3, 120000);
    CHECK(!flap_pet_known(&g, 3) && g.cfg.numbered == 3 && g.cfg.ignored_count == 1);
    uint8_t fresh[4][FLAP_CHIP_LEN];
    CHECK(flap_new_chips(&g, fresh, 4) == 0);
    flap_tick(&g, utc_at(UTC + 120), 120000 + FLAP_LIST_STEP_MS);
    CHECK(!strncmp(g.list.status, "1 chips read", 12));

    // naming it adds it back, and its access is known
    CHECK(flap_add_pet(&g, g.cfg.ignored[0], "Tag") == 3 && g.cfg.ignored_count == 0);
    CHECK(!memcmp(g.cfg.numbers[2], TAG, FLAP_CHIP_LEN) && flap_pet_access(&g, 3) == 1);
}

// A passage made during the reading comes in the report of a place, after its record.
static void test_chip_reading_goes_on_when_a_passage_joins_a_report(void)
{
    flap_t f = make_records(true);
    flap_read_chips(&f, 0);
    feed_answer(&f, 101, 0x0183, 10000);
    uint8_t p[REC_LIST_LEN + 31] = { 0 };
    p[6] = 18;
    p[7] = 0x11;
    p[9] = 0x84;
    p[10] = 0x01;
    memcpy(p + 15, TAG, REC_TARGET_LEN);
    p[22] = REC_OUTDOOR;
    p[23] = 1;
    p[25] = 30;
    p[26] = REC_PASSAGE;
    feed_report(&f, p, sizeof p, 20000);
    check_background(&f, 0x00, 0x0184, 0x11, 0, 0);
    CHECK(flap_pet_known(&f, 3) && f.passage_id == 0);

    // the flap goes on with the next place
    feed_place(&f, 0x0187, MICROCHIP, REC_OUTDOOR, 2, 30000);
    check_background(&f, 0x00, 0x0187, 0x11, 0, 0);
    flap_tick(&f, utc_at(UTC + 80), 30000 + FLAP_LIST_STEP_MS);
    CHECK(!strncmp(f.list.status, "2 chips read", 12));
}

static void test_chip_reading_gives_way_to_commands(void)
{
    flap_t f = make_records(true);
    flap_read_chips(&f, 0);
    feed_answer(&f, 101, 0x0183, 10000);
    feed_place(&f, 0x0184, MILO_TARGET, REC_OUTDOOR, 1, 20000);
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 25000);
    CHECK(spy.records == 1 && !f.list.step && f.list.wanted && f.st.records.key.number == 102);
    int sent = spy.backgrounds;
    feed_place(&f, 0x0185, TAG, REC_OUTDOOR, 3, 26000);    // no longer acknowledged
    CHECK(spy.backgrounds == sent);
    confirm(&f, REC_KEEP_IN, UTC + 30, 30000);
    flap_tick(&f, utc_at(UTC + 80), 25000 + FLAP_LIST_STEP_MS);
    CHECK(f.list.step == 1 && f.st.records.key.number == 103);
}

static void test_chip_reading_without_answer_or_key(void)
{
    flap_t f = make_records(true);
    flap_connected(&f, 0);
    int64_t ms = FLAP_LIST_WAIT_MS;
    for (int attempt = 1; attempt <= FLAP_LIST_TRIES; attempt++) {
        flap_tick(&f, utc_at(UTC), ms);
        CHECK(spy.backgrounds == attempt);
        ms += FLAP_LIST_STEP_MS;
        flap_tick(&f, utc_at(UTC), ms);
        CHECK(!f.list.step && strstr(f.list.status, "no answer"));
        ms += FLAP_LIST_RETRY_MS;
    }
    flap_tick(&f, utc_at(UTC), ms);
    CHECK(spy.backgrounds == FLAP_LIST_TRIES);

    // busy radio or session without key: waits, and starts once it can
    flap_t g = make_records(true);
    spy.record_busy = true;
    flap_connected(&g, 0);
    flap_tick(&g, utc_at(UTC), FLAP_LIST_WAIT_MS);
    CHECK(spy.backgrounds == 0 && g.list.wanted && g.st.records.key.number == 100);
    spy.record_busy = false;
    g.st.records.key.hdr[1] ^= 1;
    flap_tick(&g, utc_at(UTC), FLAP_LIST_WAIT_MS + FLAP_LIST_STEP_MS);
    CHECK(spy.backgrounds == 0 && g.list.wanted);
    flap_read_chips(&g, 100000);
    CHECK(spy.backgrounds == 0 && strstr(g.list.status, "no command key"));
    g.st.records.key.hdr[1] ^= 1;
    flap_tick(&g, utc_at(UTC), 200000);
    CHECK(spy.backgrounds == 1);

    // other flaps are not asked
    flap_refuse_chips(&g, "listening");
    CHECK(spy.backgrounds == 1 && !strcmp(g.list.status, "failed: listening"));

    flap_t h = make_records(false);
    flap_connected(&h, 0);
    flap_tick(&h, utc_at(UTC), FLAP_LIST_WAIT_MS);
    CHECK(spy.backgrounds == 0 && !h.list.wanted);
}

// A report which only acknowledges the command of that number and type.
static void feed_ack_of(flap_t *f, unsigned number, uint8_t type, int64_t ms)
{
    uint8_t p[REC_BARE_ACK_LEN] = { 0 };
    p[6] = 11;
    p[9] = (uint8_t)number;
    p[10] = (uint8_t)(number >> 8);
    p[15] = type;
    feed_report(f, p, sizeof p, ms);
}

static void feed_bare_ack(flap_t *f, unsigned number, int64_t ms)
{
    feed_ack_of(f, number, 0x11, ms);
}

// The time command is the one of the official hub, and the flap acknowledges it.
static void test_set_time_is_sent_and_acknowledged(void)
{
    flap_t f = make_records(true);
    flap_set_time(&f, 0, 0);
    CHECK(spy.records == 1 && f.time_set.pending && f.st.records.key.number == 101);
    CHECK(!strcmp(f.time_set.status, "sent, waiting for the flap"));
    uint8_t plain[REC_TIME_LEN];
    for (int i = 4; i < REC_TIME_LEN; i++) plain[i] = spy.record[i] ^ key(i);
    CHECK(plain[6] == REC_TIME && plain[8] == 101 && plain[18] == 0x03 && !plain[14] && !plain[17]);

    // another command waits for it, and an acknowledgement of another type or number is not it
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 100);
    CHECK(spy.records == 1 && spy.failures == 1);
    feed_ack_of(&f, 101, 0x11, 1000);
    feed_ack_of(&f, 100, REC_TIME, 1000);
    CHECK(f.time_set.pending);
    feed_ack_of(&f, 101, REC_TIME, 5000);
    CHECK(!f.time_set.pending && !strcmp(f.time_set.status, "acknowledged at 12:42:00 UTC"));
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 6000);
    CHECK(spy.records == 2);
}

// The chip of a pet removed from the memory of the flap, as the official hub removes it.
static void test_chip_removed_from_the_flap(void)
{
    flap_t f = make_records(true);
    flap_request_removal(&f, 2, 0);
    CHECK(spy.records == 0 && spy.failures == 1 && strstr(f.cmd_status, "where it keeps this chip"));
    flap_request_removal(&f, 7, 0);     // no such pet
    CHECK(spy.failures == 1);

    const uint8_t target[REC_TARGET_LEN] = { 0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x00, 0x03 };
    uint8_t b[64];
    size_t n = setting_report(b, &f.st.records.key, target, REC_OUTDOOR, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC), 0);
    CHECK(flap_pet_access(&f, 2) == 0);

    flap_request_removal(&f, 2, 1000);
    flap_request_removal(&f, 2, 1100);      // asked again: nothing more
    rec_setting_t s;
    CHECK(spy.records == 1 && rec_read_command(&f.st.records.key, spy.record, 25, &s));
    CHECK(!memcmp(s.target, target, REC_TARGET_LEN) && s.value == REC_DELETED && s.place == 6 && !s.end);
    CHECK(!strcmp(f.cmd_status, "removing Milo from the flap") && f.pending_pet == 2);
    flap_request_access(&f, 2, FLAP_ACCESS_INDOOR, 1200);      // waits for it
    CHECK(spy.records == 1 && spy.failures == 2);

    // all the flap may answer is an acknowledgement; the pet stays configured here
    feed_bare_ack(&f, 101, 5000);
    CHECK(!f.pending_pet && flap_pet_access(&f, 2) == -1 && flap_pet_known(&f, 2) && spy.failures == 2);

    // the flap reporting the removal as a record is as good, and no access is made of its value
    n = setting_report(b, &f.st.records.key, target, REC_OUTDOOR, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC + 10), 10000);
    flap_request_removal(&f, 2, 11000);
    n = setting_report(b, &f.st.records.key, target, REC_DELETED, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC + 15), 15000);
    CHECK(!f.pending_pet && flap_pet_access(&f, 2) == -1 && !strcmp(f.cmd_status, "confirmed"));

    // no answer at all leaves the access as it was
    n = setting_report(b, &f.st.records.key, target, REC_INDOOR, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC + 20), 20000);
    flap_request_removal(&f, 2, 21000);
    flap_tick(&f, utc_at(UTC + 60), 21000 + FLAP_CMD_TIMEOUT_MS);
    CHECK(!f.pending_pet && strstr(f.cmd_status, "timeout") && flap_pet_access(&f, 2) == 1);
}

// Another hub removing a chip, heard in listening mode, is no access either.
static void test_removal_heard_from_another_hub(void)
{
    flap_t f = make_records(true);
    const uint8_t target[REC_TARGET_LEN] = { 0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x00, 0x03 };
    uint8_t b[64];
    size_t n = setting_report(b, &f.st.records.key, target, REC_INDOOR, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC), 0);
    CHECK(flap_pet_access(&f, 2) == 1);
    rec_setting_t gone = { .value = REC_DELETED, .place = 6, .number = 0x0cf1 };
    memcpy(gone.target, target, REC_TARGET_LEN);
    uint8_t command[REC_SETTING_LEN];
    rec_build(&f.st.records.key, &gone, UTC, command);
    flap_hear_command(&f, command, sizeof command, utc_at(UTC));
    CHECK(flap_pet_access(&f, 2) == -1);
}

// The time a flap writes in its reports is kept, with the time the hub heard it.
static void test_report_time_of_the_flap(void)
{
    flap_t f = make_records(true);
    const uint8_t target[REC_TARGET_LEN] = { 0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x00, 0x03 };
    uint8_t b[64];
    size_t n = setting_report(b, &f.st.records.key, target, REC_OUTDOOR, 6);
    // the flap writes its time at bytes 11 to 14 of the plain record
    uint8_t packed[4];
    rec_pack_time(UTC - 5, packed);
    for (int i = 0; i < 4; i++) b[11 + i] ^= packed[i] ^ 0;      // the plain bytes were zero
    CHECK(f.record_clock.flap_utc == 0);
    flap_handle_frame(&f, b, n, utc_at(UTC), 0);
    CHECK(f.record_clock.flap_utc == UTC - 5 && f.record_clock.heard_utc == UTC);
    // a report the key does not read changes nothing
    f.record_clock.flap_utc = 0;
    b[2] ^= 1;
    flap_handle_frame(&f, b, n, utc_at(UTC + 10), 10000);
    CHECK(f.record_clock.flap_utc == 0);
}

// The places of the memory of the flap carry its time as well.
static void test_time_of_the_flap_in_the_reading(void)
{
    flap_t f = make_records(true);
    flap_connected(&f, 1000);
    flap_tick(&f, utc_at(UTC), 1000 + FLAP_LIST_WAIT_MS);
    feed_answer(&f, 101, 0x0183, 30000);
    uint8_t p[REC_LIST_LEN] = { 0 };
    p[6] = 18;
    p[7] = 0x11;
    p[9] = 0x84;
    p[10] = 0x01;
    uint8_t packed[4];
    rec_pack_time(UTC - 7, packed);
    memcpy(p + 11, packed, 4);
    memcpy(p + 15, MILO_TARGET, REC_TARGET_LEN);
    p[22] = REC_OUTDOOR;
    p[23] = 1;
    feed_report(&f, p, sizeof p, 40000);
    CHECK(f.record_clock.flap_utc == UTC - 7 && f.record_clock.heard_utc == UTC + 40);    // heard 40 s on
}

// A time sent with an offset is that of the hub moved by it.
static void test_set_time_with_an_offset(void)
{
    flap_t f = make_records(true);
    f.utc = UTC;
    spy.records = 0;
    flap_set_time(&f, 0, -35);
    CHECK(spy.records == 1);
    // the time of the record is at bytes 10 to 13 of the plain command
    uint8_t packed[4], plain[4];
    rec_pack_time(UTC - 35 * 60, packed);
    for (int i = 0; i < 4; i++) plain[i] = spy.record[10 + i] ^ f.st.records.key.k[10 + i];
    CHECK(!memcmp(plain, packed, 4));
}

static void test_state_request(void)
{
    flap_t f = make_records(true);
    f.utc = UTC;
    spy.backgrounds = 0;
    flap_request_state(&f, 0x0b, 0);
    CHECK(spy.backgrounds == 1 && f.probe.pending && f.probe.number == 101 && f.st.records.key.number == 101);
    // the type asked for, 00 and ff are the three bytes of data after the 14 of the record
    uint8_t plain[3];
    for (int i = 0; i < 3; i++) plain[i] = spy.background[14 + i] ^ f.st.records.key.k[14 + i];
    CHECK(plain[0] == 0x0b && plain[1] == 0 && plain[2] == 0xff);
    // a second request waits for the first
    flap_request_state(&f, 0x0c, 0);
    CHECK(spy.backgrounds == 1);
    // it ends after a minute
    flap_tick(&f, utc_at(UTC + 70), 61000);
    CHECK(!f.probe.pending);
}

// Clearing the curfew a flap using records keeps itself: only to get an echo a capture can
// solve the deep key from (see test_record.c, rec_build_curfew_clear).
static void test_curfew_memory_cleared(void)
{
    flap_t f = make_records(true);
    f.utc = UTC;
    spy.records = spy.backgrounds = 0;
    flap_clear_curfew_memory(&f, 0);
    CHECK(spy.records == 1 && f.curfew_clear.pending && f.curfew_clear.number == 101 &&
          f.st.records.key.number == 101);
    // type REC_CURFEW, 00 and the 44 bytes of data are at offset 14 of the plain command
    uint8_t plain[REC_CURFEW_LEN];
    for (int i = 4; i < REC_CURFEW_LEN; i++) {
        plain[i] = spy.record[i] ^ (i < REC_KEY_LEN ? f.st.records.key.k[i] : 0);
    }
    CHECK(plain[6] == REC_CURFEW && !plain[7]);
    // a second one waits for the first
    flap_clear_curfew_memory(&f, 0);
    CHECK(spy.records == 1);

    // the flap's echo (its own record, not wrapped in an acknowledgement) is acked in turn
    uint8_t p[60] = { 0 };
    p[6] = 52;
    p[7] = REC_CURFEW;
    p[9] = 0x66;
    feed_report(&f, p, sizeof p, 5000);
    CHECK(!f.curfew_clear.pending && spy.records == 1 && spy.backgrounds == 1);
    CHECK(spy.background[0] == 0x01 && spy.background[2] == (HDR[0] ^ 0x07) && spy.background[3] == HDR[1]);
    uint8_t ack_plain[REC_ACK_LEN];
    for (int i = 4; i < REC_ACK_LEN; i++) ack_plain[i] = spy.background[i] ^ f.st.records.key.k[i];
    CHECK(!ack_plain[6] && ack_plain[8] == 0x66 && ack_plain[14] == REC_CURFEW);

    // it ends after a timeout if the flap never answers
    flap_clear_curfew_memory(&f, 6000);
    CHECK(f.curfew_clear.pending);
    flap_tick(&f, utc_at(UTC + 20), 6000 + FLAP_CMD_TIMEOUT_MS);
    CHECK(!f.curfew_clear.pending);
}

static void test_set_time_failures(void)
{
    flap_t f = make_records(true);
    spy.record_busy = true;
    flap_set_time(&f, 0, 0);
    CHECK(strstr(f.time_set.status, "waiting") && !f.time_set.pending && f.st.records.key.number == 100);
    spy.record_busy = false;
    flap_set_time(&f, 0, 0);
    flap_tick(&f, utc_at(UTC + 40), FLAP_CMD_TIMEOUT_MS);
    CHECK(!f.time_set.pending && strstr(f.time_set.status, "no answer"));
    flap_tick(&f, (flap_time_t){ 0 }, 0);
    flap_set_time(&f, 0, 0);
    CHECK(strstr(f.time_set.status, "clock") && spy.records == 1);
    flap_tick(&f, utc_at(UTC), 0);
    f.st.records.key.hdr[1] ^= 1;        // the flap has another session now
    flap_set_time(&f, 0, 0);
    CHECK(strstr(f.time_set.status, "session") && spy.records == 1);
    flap_refuse_time(&f, "the hub is in listening mode");
    CHECK(!strcmp(f.time_set.status, "failed: the hub is in listening mode"));
}

// The flap only acknowledges a setting which changes nothing.
static void test_records_unchanged_setting_is_confirmed(void)
{
    flap_t f = make_records(true);
    f.st.lock_mode = FLAP_LOCK_KEEP_IN;
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 0);
    feed_bare_ack(&f, 100, 1000);       // an older command
    CHECK(f.pending_target == FLAP_LOCK_KEEP_IN);
    feed_bare_ack(&f, 101, 5000);
    CHECK(f.pending_target < 0 && !strcmp(f.cmd_status, "confirmed") && spy.failures == 0);
    flap_tick(&f, utc_at(UTC + 60), 5000 + FLAP_CMD_TIMEOUT_MS);
    CHECK(spy.failures == 0 && spy.passages == 0);

    // an acknowledgement alone does not confirm a change
    flap_request_lock(&f, FLAP_LOCK_UNLOCKED, 100000);
    feed_bare_ack(&f, 102, 105000);
    CHECK(f.pending_target == FLAP_LOCK_UNLOCKED && f.st.lock_mode == FLAP_LOCK_KEEP_IN);
    flap_tick(&f, utc_at(UTC + 140), 100000 + FLAP_CMD_TIMEOUT_MS);
    CHECK(spy.failures == 1);

    // the access of a pet asked again, then the opposite right away
    uint8_t b[64];
    size_t n = setting_report(b, &f.st.records.key, MILO_TARGET, REC_INDOOR, 1);
    flap_handle_frame(&f, b, n, utc_at(UTC + 200), 200000);
    flap_request_access(&f, 2, FLAP_ACCESS_INDOOR, 201000);
    feed_bare_ack(&f, 103, 206000);
    CHECK(!f.pending_pet && !strcmp(f.cmd_status, "confirmed") && spy.failures == 1);
    flap_request_access(&f, 2, FLAP_ACCESS_OUTDOOR, 207000);
    CHECK(f.pending_pet == 2 && spy.records == 4 && spy.failures == 1);
    feed_bare_ack(&f, 104, 212000);
    CHECK(f.pending_pet == 2 && flap_pet_access(&f, 2) == 1);
}

static void test_chip_reading_without_a_free_pet(void)
{
    flap_t f = make_records(true);
    for (int slot = 3; slot <= FLAP_MAX_PETS; slot++) CHECK(flap_rename_pet(&f, slot, "Other"));
    f.cfg_dirty = false;
    flap_read_chips(&f, 0);
    feed_answer(&f, 101, 0x0183, 10000);
    feed_place(&f, 0x0184, TAG, REC_OUTDOOR, 3, 20000);
    CHECK(!f.cfg_dirty && f.cfg.numbered == 3);
    check_background(&f, 0x00, 0x0184, 0x11, 0, 0);    // the reading goes on
}

static void test_records_keep_out_and_locked_for_one_pet(void)
{
    flap_t f = make_records(true);
    const uint8_t target[REC_TARGET_LEN] = { 0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x00, 0x03 };
    uint8_t b[64];
    size_t n = setting_report(b, &f.st.records.key, target, REC_OUTDOOR, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC), 0);

    flap_request_access(&f, 2, FLAP_ACCESS_KEEP_OUT, 1000);
    rec_setting_t s;
    CHECK(rec_read_command(&f.st.records.key, spy.record, 25, &s) && s.value == REC_KEEP_OUT && !s.end);
    CHECK(!strcmp(f.cmd_status, "sending Milo Keep Out"));
    n = setting_report(b, &f.st.records.key, target, REC_KEEP_OUT, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC + 5), 5000);
    CHECK(flap_pet_access(&f, 2) == FLAP_ACCESS_KEEP_OUT && !f.pending_pet && !strcmp(f.cmd_status, "confirmed"));
    CHECK(f.st.lock_mode == FLAP_LOCK_UNKNOWN);     // of the pet, not of the flap

    flap_request_access(&f, 2, FLAP_ACCESS_LOCKED, 10000);
    CHECK(rec_read_command(&f.st.records.key, spy.record, 25, &s) && s.value == REC_LOCKED);
    // a flap which does not take the value is not believed to apply it
    n = setting_report(b, &f.st.records.key, target, REC_OUTDOOR, 6);
    flap_handle_frame(&f, b, n, utc_at(UTC + 15), 15000);
    CHECK(flap_pet_access(&f, 2) == FLAP_ACCESS_OUTDOOR && strstr(f.cmd_status, "another access"));

    flap_request_access(&f, 2, FLAP_ACCESS_COUNT, 20000);
    flap_request_access(&f, 2, -1, 20000);
    CHECK(spy.records == 2);
    CHECK(!strcmp(flap_access_name(FLAP_ACCESS_LOCKED), "Locked") && !strcmp(flap_access_name(-1), "unknown"));
    flap_refuse_access(&f, 2, FLAP_ACCESS_LOCKED, "listening");
    CHECK(!strcmp(f.cmd_status, "failed: listening"));
}

static void test_records_other_flaps_are_unchanged(void)
{
    flap_t f = make_records(false);
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 0);
    CHECK(spy.records == 0 && strstr(f.cmd_status, "waiting for key verification"));
    flap_request_access(&f, 2, FLAP_ACCESS_INDOOR, 0);
    CHECK(spy.records == 0 && strstr(f.cmd_status, "no command key"));
}

// A passage of a flap using records: `event` makes it unique, `chip` as in put_chip.
static void feed_passage(flap_t *f, int event, int chip, unsigned way, int64_t ms)
{
    uint8_t p[38] = { 0 };
    p[6] = 30;
    p[7] = REC_PASSAGE;
    p[9] = (uint8_t)event;
    p[23] = (uint8_t)(way >> 8);
    p[24] = (uint8_t)way;
    put_chip(p + 25, chip);
    feed_report(f, p, sizeof p, ms);
}

static void test_records_passages_move_pets_without_calibration(void)
{
    flap_t f = make_records(true);
    CHECK(flap_parse_chips(NUMBERS, &f.cfg));
    feed_passage(&f, 1, LUNA, REC_WENT_OUT, 1000);
    CHECK(newest(&f)->dir_read && flap_passage_dir(&f, newest(&f)) == FLAP_DIR_OUT && spy.events == 0);
    // the record without a chip gives the key of the chips: the passage just before counts
    feed_passage(&f, 2, BLANK, 0x0202, 2000);
    CHECK(spy.events == 1 && f.st.location[0] == FLAP_LOC_OUTSIDE);
    CHECK(flap_passage_dir(&f, newest(&f)) == -1);

    feed_passage(&f, 3, MILO, REC_WENT_OUT, 10000);
    CHECK(spy.events == 2 && f.st.location[1] == FLAP_LOC_OUTSIDE);
    feed_passage(&f, 4, BLANK, 0x0202, 11000);
    feed_passage(&f, 5, LUNA, REC_CAME_IN, 20000);
    CHECK(spy.events == 3 && f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_IN);

    // a pet looking through the flap stays where it was, and the last event tells it
    const int moves = spy.pet_publishes;
    feed_passage(&f, 6, MILO, 0x0200, 30000);
    CHECK(spy.events == 4 && spy.pet_publishes == moves && f.st.location[1] == FLAP_LOC_OUTSIDE);
    CHECK(newest(&f)->dir_read && flap_passage_dir(&f, newest(&f)) == FLAP_DIR_STAYED_IN);
    CHECK(f.st.last_event.slot == 2 && f.st.last_event.dir == FLAP_DIR_STAYED_IN);
    char text[80];
    flap_format_event(&f, &f.st.last_event, text, sizeof text);
    CHECK(strstr(text, "Milo did not go out"));

    // nothing to tell about a direction which is read
    CHECK(!flap_label_passage(&f, newest(&f)->id, FLAP_DIR_OUT) && !f.st.calib.out_known);

    // the key of another session reads nothing: the direction is calibrated as for others
    f.st.records.key.valid = 0;
    uint8_t p[38] = { [4] = 36, [6] = 30, [7] = REC_PASSAGE, [9] = 7 }, b[38];
    put_chip(p + 25, LUNA);
    b[0] = 0x01;
    memcpy(b + 2, HDR, 2);
    for (int i = 4; i < 38; i++) b[i] = p[i] ^ (i < REC_KEY_LEN ? key(i) : 0x5a);
    flap_handle_frame(&f, b, sizeof b, utc_at(UTC + 40), 40000);
    CHECK(!newest(&f)->dir_read && flap_passage_dir(&f, newest(&f)) == -1 && spy.events == 4);
    CHECK(flap_label_passage(&f, newest(&f)->id, FLAP_DIR_OUT));
}

// What the flap read stands, whatever the hub believes of the lock and of the curfew: the
// passage may be older than either.
static void test_records_read_direction_is_not_questioned(void)
{
    flap_t f = make_records(true);
    CHECK(flap_parse_chips(NUMBERS, &f.cfg));
    flap_set_curfew_times(&f, 12 * 60, 13 * 60);     // the passages come within these times
    f.st.lock_mode = FLAP_LOCK_KEEP_IN;
    f.st.hub_curfew = 1;
    feed_passage(&f, 1, BLANK, 0x0202, 1000);
    feed_passage(&f, 2, LUNA, REC_WENT_OUT, 2000);
    CHECK(f.st.last_event.dir == FLAP_DIR_OUT && f.st.location[0] == FLAP_LOC_OUTSIDE);
}

static void test_records_chip_key_is_that_of_the_record_without_chip(void)
{
    flap_t f = make_records(true);
    CHECK(flap_parse_chips(NUMBERS, &f.cfg));
    // the first record without a chip is enough, before any configured number appears
    feed_passage(&f, 1, BLANK, 0x0202, 1000);
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    CHECK(f.passage_id == 1 && spy.passages == 0);      // kept, but not published
    feed_passage(&f, 2, LUNA, REC_WENT_OUT, 2000);
    CHECK(spy.events == 1 && f.st.location[0] == FLAP_LOC_OUTSIDE && spy.passages == 1);

    // after a restart one pet looks through the flap again and again: it stays a pet
    flap_t g;
    flap_init(&g, &f.cfg, &OPS, &f.st);
    feed_passage(&g, 3, BLANK, 0x0002, 3000);
    feed_passage(&g, 4, MILO, 0x0201, 10000);
    feed_passage(&g, 5, MILO, 0x0201, 13000);
    feed_passage(&g, 6, MILO, 0x0201, 20000);
    CHECK(flap_passage_slot(&g, newest(&g)) == 2);
    feed_passage(&g, 7, MILO, REC_CAME_IN, 30000);
    CHECK(g.st.location[1] == FLAP_LOC_INSIDE);

    // a key taken from a pet, as by an earlier firmware, is put right by the next record
    // without a chip, which also moves the pet seen just before
    memcpy(g.st.chip_key.key[0], newest(&g)->chip, FLAP_CHIP_LEN);
    feed_passage(&g, 8, MILO, REC_WENT_OUT, 40000);
    CHECK(flap_passage_slot(&g, newest(&g)) == FLAP_NOT_A_PET && g.st.location[1] == FLAP_LOC_INSIDE);
    feed_passage(&g, 9, BLANK, 0x0102, 42000);
    CHECK(g.st.location[1] == FLAP_LOC_OUTSIDE && flap_passage_slot(&g, newest(&g)) == FLAP_NOT_A_PET);
}

static void test_records_second_passage_of_a_report_is_not_read(void)
{
    flap_t f = make_records(true);
    uint8_t b[69] = { 0x01 };
    const rec_key_t *k = &f.st.records.key;
    uint8_t p[69] = { [4] = 67, [6] = 30, [7] = REC_PASSAGE, [37] = 30, [38] = REC_PASSAGE };
    memcpy(b + 2, k->hdr, 2);
    for (int i = 4; i < 69; i++) b[i] = p[i] ^ (i < REC_KEY_LEN ? k->k[i] : 0x5a);
    flap_handle_frame(&f, b, sizeof b, utc_at(UTC), 0);
    CHECK(f.passage_id == 2 && f.passages[0].dir_read && !f.passages[1].dir_read);
    CHECK(flap_passage_dir(&f, &f.passages[1]) == -1);
}

// A report of two records: the command key reads the first one, and the chip of the second
// one is under a part of the keystream it does not have.
static void feed_two_passages(flap_t *f, int event, int chip, unsigned way, int second, int64_t ms)
{
    uint8_t p[69] = { 0 };
    p[6] = p[37] = 30;
    p[7] = p[38] = REC_PASSAGE;
    p[9] = (uint8_t)event;
    p[40] = (uint8_t)(event + 1);
    p[23] = (uint8_t)(way >> 8);
    p[24] = (uint8_t)way;
    put_chip(p + 25, chip);
    put_chip(p + 56, second);
    feed_report(f, p, sizeof p, ms);
}

static void test_records_second_record_without_chip_is_learnt_from_two_pets(void)
{
    flap_t f = make_records(true);
    CHECK(flap_parse_chips(NUMBERS, &f.cfg));
    // one pet, however often, does not tell a record without a chip from another pet
    feed_two_passages(&f, 1, LUNA, REC_WENT_OUT, BLANK, 1000);
    feed_two_passages(&f, 3, LUNA, REC_CAME_IN, BLANK, 10000);
    CHECK(flap_passage_slot(&f, newest(&f)) == 0);
    // nor does a second pet which only looks through
    feed_two_passages(&f, 5, MILO, 0x0200, BLANK, 20000);
    CHECK(flap_passage_slot(&f, newest(&f)) == 0);
    // once it goes through, the earlier lines are known to have no chip too
    feed_two_passages(&f, 7, MILO, REC_WENT_OUT, BLANK, 30000);
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    CHECK(flap_passage_slot(&f, &f.passages[1]) == FLAP_NOT_A_PET);
    // a pet in a second record is then recognised, and the key stays
    feed_two_passages(&f, 9, MILO, REC_CAME_IN, LUNA, 40000);
    CHECK(flap_passage_slot(&f, newest(&f)) == 1);
    feed_two_passages(&f, 11, LUNA, REC_CAME_IN, BLANK, 50000);
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);

    // second records which differ tell nothing
    flap_t g = make_records(true);
    CHECK(flap_parse_chips(NUMBERS, &g.cfg));
    feed_two_passages(&g, 1, LUNA, REC_WENT_OUT, MILO, 1000);
    feed_two_passages(&g, 3, MILO, REC_WENT_OUT, LUNA, 10000);
    CHECK(flap_passage_slot(&g, newest(&g)) == 0);
}

static void test_records_battery(void)
{
    flap_t f = make_records(true);
    uint8_t p[57] = { 0 };
    p[6] = 24;
    p[7] = 0x0c;
    p[15] = 0xee;       // 6126 mV
    p[16] = 0x17;
    p[31] = 24;
    p[32] = 0x10;
    feed_report(&f, p, sizeof p, 1000);
    CHECK(f.st.battery.valid && f.st.battery_mv == 6126 && f.passage_id == 0);
    CHECK(flap_battery_volts(&f) > 6.129 - 0.0001 && flap_battery_volts(&f) < 6.1301);
    CHECK(flap_battery_pct(&f) == 100 && !f.st.battery.clock[0]);
    const int publishes = spy.publishes;
    feed_report(&f, p, sizeof p, 2000);          // the flap repeats the report
    CHECK(spy.publishes == publishes);

    p[15] = 0x50;       // 5200 mV
    p[16] = 0x14;
    feed_report(&f, p, sizeof p, 90000);
    CHECK(flap_battery_volts(&f) > 5.19 && flap_battery_volts(&f) < 5.21 && flap_battery_pct(&f) == 50);

    // kept across restarts
    flap_t g;
    flap_init(&g, &f.cfg, &OPS, &f.st);
    CHECK(g.st.battery.valid && flap_battery_pct(&g) == 50);
}

// The sizes stored by earlier firmwares: a change of the layout must keep loading them.
static void test_states_of_earlier_firmwares_load(void)
{
    CHECK(flap_state_size_ok(508));     // before the chip key
    CHECK(flap_state_size_ok(528));     // before the records
    CHECK(flap_state_size_ok(632));     // before the hub curfew
    CHECK(flap_state_size_ok(636));     // before the keys learnt by session
    CHECK(flap_state_size_ok(892) && sizeof(flap_state_t) == 892);
    CHECK(!flap_state_size_ok(0) && !flap_state_size_ok(530) && !flap_state_size_ok(640));
}

// A session used only to test flap_solve_further, built the same way as test_record.c's own
// synthetic frames (duplicated here rather than shared, since both are test-only helpers).
static const uint8_t DEEP_HDR[2] = { 0x3a, 0xc5 };
static uint8_t deep_stream(int i) { return (uint8_t)(0x5b + i * 29); }

static void deep_seal(uint8_t *b, size_t n, const uint8_t *plain, bool from_hub)
{
    uint8_t x = 0xb9;
    for (size_t i = 4; i < n - 1; i++) {
        if (i != 5) x ^= plain[i];
    }
    b[0] = 0x01;
    b[1] = 0x44;
    b[2] = from_hub ? DEEP_HDR[0] ^ 0x07 : DEEP_HDR[0];
    b[3] = DEEP_HDR[1];
    for (size_t i = 4; i < n; i++) b[i] = (uint8_t)((i == n - 1 ? x : plain[i]) ^ deep_stream((int)i));
}

static void test_solve_further_from_a_capture(void)
{
    flap_t f = { 0 };
    int64_t at = UTC;
    unsigned number = 0x0cea;

    uint8_t ps[59] = { [4] = 57, [5] = 0x91, [6] = REC_CURFEW,
                        [8] = (uint8_t)number, [9] = (uint8_t)(number >> 8) };
    rec_pack_time(at, ps + 10);
    for (int i = 14; i < 58; i++) ps[i] = (uint8_t)(i * 13 + 1);
    uint8_t s[59];
    deep_seal(s, 59, ps, true);

    uint8_t pr[60] = { [4] = 58, [5] = 0x91, [6] = 52, [7] = REC_CURFEW,
                        [9] = (uint8_t)number, [10] = (uint8_t)(number >> 8) };
    rec_pack_time(at - 8, pr + 11);
    for (int i = 15; i < 59; i++) pr[i] = (uint8_t)((i - 1) * 13 + 1);
    uint8_t r[60];
    deep_seal(r, 60, pr, false);

    uint8_t pa[18] = { [4] = 16, [5] = 0x91, [8] = (uint8_t)number, [9] = (uint8_t)(number >> 8),
                        [14] = REC_CURFEW };
    rec_pack_time(at + 7, pa + 10);
    uint8_t a[18];
    deep_seal(a, 18, pa, true);

    capture_frame_t frames[3] = { 0 };
    strcpy(frames[0].tag, "txcmd");
    memcpy(frames[0].bytes, s, 59);
    frames[0].len = 59;
    frames[0].at = at + 3;
    strcpy(frames[1].tag, "data");
    memcpy(frames[1].bytes, r, 60);
    frames[1].len = 60;
    frames[1].at = at + 5;
    strcpy(frames[2].tag, "txcmd");    // the acknowledgement: a command too, sent the same way
    memcpy(frames[2].bytes, a, 18);
    frames[2].len = 18;
    frames[2].at = at + 7;

    CHECK(flap_solve_further(&f, frames, 3));
    CHECK(f.deep.key.valid && f.deep.type == REC_CURFEW);
    CHECK(strstr(f.deep.status, "byte 57"));

    // the hub's own ordinary traffic (acknowledging some other report, polling the flap's
    // state) comes and goes around the triplet of interest, as seen on a real capture: it is
    // skipped since nothing but the curfew command is this long, and nothing but its own report
    // is exactly one byte longer
    capture_frame_t noisy[7] = { 0 };
    strcpy(noisy[0].tag, "txcmd");    // an acknowledgement of some unrelated report
    noisy[0].len = 18;
    strcpy(noisy[1].tag, "data");     // some unrelated report, not answering noisy[0] either
    noisy[1].len = 30;
    memcpy(noisy[2].bytes, s, 59);
    strcpy(noisy[2].tag, "txcmd");
    noisy[2].len = 59;
    noisy[2].at = at + 3;
    strcpy(noisy[3].tag, "txcmd");    // a request to the flap, in flight before its report lands
    noisy[3].len = 20;
    memcpy(noisy[4].bytes, r, 60);
    strcpy(noisy[4].tag, "data");
    noisy[4].len = 60;
    noisy[4].at = at + 5;
    strcpy(noisy[5].tag, "data");     // the report of that other request, same length as above
    noisy[5].len = 19;
    memcpy(noisy[6].bytes, a, 18);
    strcpy(noisy[6].tag, "txcmd");
    noisy[6].len = 18;
    noisy[6].at = at + 7;
    flap_t f2 = { 0 };
    CHECK(flap_solve_further(&f2, noisy, 7));
    CHECK(f2.deep.key.valid && f2.deep.type == REC_CURFEW);
}

// A report may run on with another record besides the one answering the command, as real
// reports often do: only a long enough "data" frame is taken, not an exact length.
static void test_solve_further_accepts_a_longer_report(void)
{
    flap_t f = { 0 };
    int64_t at = UTC;
    unsigned number = 0x0cea;

    uint8_t ps[59] = { [4] = 57, [5] = 0x91, [6] = REC_CURFEW,
                        [8] = (uint8_t)number, [9] = (uint8_t)(number >> 8) };
    rec_pack_time(at, ps + 10);
    for (int i = 14; i < 58; i++) ps[i] = (uint8_t)(i * 13 + 1);
    uint8_t s[59];
    deep_seal(s, 59, ps, true);

    uint8_t pr[75] = { [4] = 73, [5] = 0x91, [6] = 52, [7] = REC_CURFEW,
                        [9] = (uint8_t)number, [10] = (uint8_t)(number >> 8) };
    rec_pack_time(at - 8, pr + 11);
    for (int i = 15; i < 59; i++) pr[i] = (uint8_t)((i - 1) * 13 + 1);
    for (int i = 59; i < 74; i++) pr[i] = (uint8_t)(i * 3);    // another record, content unused
    uint8_t r[75];
    deep_seal(r, 75, pr, false);

    uint8_t pa[18] = { [4] = 16, [5] = 0x91, [8] = (uint8_t)number, [9] = (uint8_t)(number >> 8),
                        [14] = REC_CURFEW };
    rec_pack_time(at + 7, pa + 10);
    uint8_t a[18];
    deep_seal(a, 18, pa, true);

    capture_frame_t frames[3] = { 0 };
    strcpy(frames[0].tag, "txcmd");
    memcpy(frames[0].bytes, s, 59);
    frames[0].len = 59;
    frames[0].at = at + 3;
    strcpy(frames[1].tag, "data");
    memcpy(frames[1].bytes, r, 75);
    frames[1].len = 75;
    frames[1].at = at + 5;
    strcpy(frames[2].tag, "txcmd");
    memcpy(frames[2].bytes, a, 18);
    frames[2].len = 18;
    frames[2].at = at + 7;

    CHECK(flap_solve_further(&f, frames, 3));
    CHECK(f.deep.key.valid && f.deep.type == REC_CURFEW);
}

static void test_solve_further_needs_the_whole_triplet(void)
{
    flap_t f = { 0 };
    capture_frame_t frames[2] = { 0 };
    strcpy(frames[0].tag, "txcmd");
    frames[0].len = 59;
    strcpy(frames[1].tag, "data");
    frames[1].len = 60;
    CHECK(!flap_solve_further(&f, frames, 2));
    CHECK(frames[0].len && !f.deep.key.valid && f.deep.status[0]);
}

static void test_garbage_frames_are_safe(void)
{
    flap_t f = make(true, true);
    uint32_t seed = 1;
    for (int i = 0; i < 200000; i++) {
        uint8_t b[127];
        seed = seed * 1103515245u + 12345u;
        int n = (int)((seed >> 16) % sizeof b);
        for (int j = 0; j < n; j++) { seed = seed * 1103515245u + 12345u; b[j] = (uint8_t)(seed >> 16); }
        if (n > 0) b[0] = 0x01;
        if (n > 4 && (i & 1)) { b[2] = HDR[0]; b[3] = HDR[1]; b[4] = (uint8_t)((n - 2) ^ key(4)); }
        flap_handle_frame(&f, b, n, at(i % 24, i % 60, 0), i);
    }
}

int main(void)
{
    test_learns_key_and_pushes_after_parity();
    test_skips_clock_near_top_of_hour_or_without_time();
    test_timezone_mismatch_never_pushes_key();
    test_relearns_corrupt_clock_key();
    test_resync_key();
    test_session_eviction_keeps_active();
    test_lock_report_and_dedup();
    test_battery();
    test_16b_battery_updates_lock();
    test_curfew_schedule_and_telemetry();
    test_state_request();
    test_curfew_memory_cleared();
    test_records_curfew_other_windows();
    test_command_status_failures();
    test_curfew_written_into_the_flap();
    test_curfew_write_failures();
    test_lock_refused_without_verified_key();
    test_in_out_looked_in();
    test_toggle_on_in();
    test_unknown_exit_inference();
    test_curfew_wrap_and_tried_to_go_out();
    test_set_pet_location();
    test_names_and_parsing();
    test_key_proof_needs_enough_hours();
    test_wrong_offset_is_never_proven();
    test_false_verification_is_revoked();
    test_clock_sync_sequence();
    test_clock_sync_on_dst_and_wrong_flap_clock();
    test_clock_sync_failures();
    test_rename_and_unnamed_pets();
    test_ignored_chips_are_stored();
    test_long_report_needs_a_chip_number_and_a_direction();
    test_long_report_labelled_when_coming_in();
    test_long_report_repeats_and_second_record();
    test_records_without_chip_move_nobody_and_reset();
    test_calibration_reads_a_pet_which_stays();
    test_calibration_told_by_a_pet_which_stays();
    test_calibration_belongs_to_a_session_and_survives_reboots();
    test_chip_numbers_parsing();
    test_chips_recognised_by_number();
    test_chip_key_needs_the_record_without_chip();
    test_chip_key_recovers_from_an_unusual_order();
    test_single_pet_tells_the_record_without_chip_by_its_direction();
    test_single_cat_capture();
    test_battery_from_checkin();
    test_single_pet_second_record();
    test_single_pet_second_record_with_command_key();
    test_chip_key_moves_the_pets_seen_just_before();
    test_chip_key_follows_the_session_and_survives_reboots();
    test_countries_and_chip_lists();
    test_chips_discovered_without_configuration();
    test_discovery_with_one_pet_waits_for_the_blank_to_stand_out();
    test_discovery_needs_numbers_that_look_like_microchips();
    test_records_lock_is_sent_and_confirmed();
    test_records_lock_refusals();
    test_records_locked_and_repeated_requests();
    test_records_curfew_applied_by_the_hub();
    test_curfew_times_changed_while_running();
    test_records_have_no_curfew_but_that_of_the_hub();
    test_records_curfew_ends();
    test_records_access_needs_the_place_of_the_chip();
    test_records_keep_out_and_locked_for_one_pet();
    test_records_other_flaps_are_unchanged();
    test_chips_read_after_the_flap_connects();
    test_chip_reading_gives_way_to_commands();
    test_chip_reading_without_answer_or_key();
    test_chip_reading_without_a_free_pet();
    test_chip_reading_leaves_ignored_chips_out();
    test_chip_reading_goes_on_when_a_passage_joins_a_report();
    test_records_unchanged_setting_is_confirmed();
    test_set_time_is_sent_and_acknowledged();
    test_set_time_failures();
    test_report_time_of_the_flap();
    test_set_time_with_an_offset();
    test_time_of_the_flap_in_the_reading();
    test_chip_removed_from_the_flap();
    test_removal_heard_from_another_hub();
    test_pet_added_at_the_flap_makes_the_hub_read_its_memory();
    test_records_passages_move_pets_without_calibration();
    test_records_read_direction_is_not_questioned();
    test_records_chip_key_is_that_of_the_record_without_chip();
    test_records_second_passage_of_a_report_is_not_read();
    test_records_second_record_without_chip_is_learnt_from_two_pets();
    test_records_battery();
    test_states_of_earlier_firmwares_load();
    test_solve_further_from_a_capture();
    test_solve_further_accepts_a_longer_report();
    test_solve_further_needs_the_whole_triplet();
    test_garbage_frames_are_safe();
    printf("All flap tests passed\n");
    return 0;
}
