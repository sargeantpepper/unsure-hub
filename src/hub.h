// Services of the radio side (main.c) used by the embedded bridge.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture.h"
#include "listen.h"

// Install the session keystream used to encrypt commands.
void hub_set_key(const uint8_t hdr[2], const uint8_t k4_11[8], uint8_t chk12);
// Queue "write reg 36" for the next flap check-in. False if no session key is set, or in
// listening mode.
bool hub_queue_lock(uint8_t mode);
// Queue a one byte register write. False if no key is set, a command is still waiting, or
// in listening mode.
bool hub_queue_write(uint16_t reg, uint8_t value);
// Forget the session key.
void hub_clear_key(void);
// Queue a command made with record.h, sent as the reply to the next check-in. False if a
// command is still waiting, or in listening mode. A background command gives way to the
// next one, and its progress is not reported to the bridge.
bool hub_queue_record(const uint8_t *frame, size_t n, bool background);
// The same for a background frame sent once only: the check-in after it stays free for the flap.
bool hub_queue_probe(const uint8_t *frame, size_t n);
// Text log line, kept for the status page.
void hub_log_str(const char *ev, const char *t);

typedef struct {
    bool started;
    uint8_t channel;
    int8_t last_rssi;                // meaningful once a frame was received
    uint32_t frames, dropped;        // received
    uint32_t tx_done, tx_failed;     // sent
    int32_t last_tx_us;              // time taken by the last transmission
} hub_radio_t;

// State and counters of the 802.15.4 radio.
void hub_get_radio(hub_radio_t *out);

// Listening mode, kept across restarts: the hub sends nothing, and logs the exchanges of
// the flap with another hub.
void hub_set_listening(bool on);
bool hub_listening(void);

// Active listening: answers the flap's own next check-in with whatever hub_queue_record (not
// hub_queue_lock or hub_queue_write) then queues, as outside listening mode, without leaving
// listening mode and racing the other hub for every following check-in. Expires on its own a
// few seconds after being armed if nothing was queued meanwhile.
void hub_arm_inject(void);

// What the listening mode has heard: the radio addresses of the flap and of the hubs, newest
// state. Returns how many entries were copied into out (at most max).
int hub_heard(listen_peer_t *out, int max);
// The hub whose frames the log shows while listening, and the flap's frames to it: false when
// it shows them all. Set with NULL to show them all again. Forgotten when listening starts.
bool hub_get_listen_filter(uint8_t out[8]);
void hub_set_listen_filter(const uint8_t addr[8]);
// The radio address of this hub, whose commands a flap answers: that of another hub takes its
// flap over without pairing. Kept across restarts.
void hub_get_address(uint8_t out[8]);
void hub_set_address(const uint8_t addr[8]);
// The one built from the MAC of the chip, which hub_set_address replaces.
void hub_default_address(uint8_t out[8]);

// Freezes a command of a hub, the report answering it and its acknowledgement, while listening:
// so a setting reaching further than the usual command key (a curfew, say) is not lost in the
// noise of the check-in cycle before it can be read back on the status page.
void hub_capture_arm(void);
void hub_capture_clear(void);
// Copies the frames captured so far into out (at most max), and tells through *armed whether
// the capture is still waiting for more. Returns how many were copied.
int hub_capture(capture_frame_t *out, int max, bool *armed);
