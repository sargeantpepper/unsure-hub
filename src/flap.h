// SureFlap protocol decoding, session keystream auto-learning and pet state machine.
//
// Plain C without any ESP-IDF dependency, so it is also unit tested on the host
// (test/test_flap.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture.h"
#include "record.h"

#define FLAP_MAX_PETS        8
#define FLAP_MAX_SESSIONS    4
#define FLAP_NAME_LEN        32
#define FLAP_KEY_LEN         27
#define FLAP_DEDUP_SLOTS     32
#define FLAP_CMD_TIMEOUT_MS  30000
#define FLAP_CURFEW_RETRY_MS 60000     // after a lock change of the curfew which failed
#define FLAP_PENDING_FRAMES  8          // commands and reports kept for a key learnt later
// reading the memory of a flap using records
#define FLAP_LIST_WAIT_MS    20000     // after the flap connects
#define FLAP_LIST_STEP_MS    45000     // longest wait for the next record
#define FLAP_LIST_RETRY_MS   600000    // after a reading which got no answer
#define FLAP_LIST_TRIES      3
#define FLAP_STATE_VERSION   2
// long reports (38, 69... bytes): see "Long reports" in docs/PROTOCOL.md
#define FLAP_LONG_RECORDS    2      // records decoded in one report
#define FLAP_CHIP_LEN        6
#define FLAP_PASSAGES        16     // latest records, kept in memory
#define FLAP_CHIP_TEXT       16     // 15 digits and the terminator
#define FLAP_SEEN_CHIPS      8      // chip values compared to find a key, per record position
#define FLAP_NOT_A_PET       (FLAP_MAX_PETS + 1)    // slot of a record without a chip
#define FLAP_MAX_IGNORED     8      // chips of forgotten pets, kept from coming back
// flap clock synchronisation
#define FLAP_CLOCK_PERIOD_MS (24 * 3600000LL)   // routine resynchronisation (drift)
#define FLAP_CLOCK_WRONG_MS  3600000LL          // minimum delay when the flap hour is wrong
#define FLAP_CLOCK_RETRY_MS  600000LL           // after an unanswered write
#define FLAP_CLOCK_BUSY_MS   60000LL            // radio busy with another command
#define FLAP_REG_HOUR        34
#define FLAP_REG_MINUTE      35
#define FLAP_REG_CURFEW      519       // the curfew block; writing FLAP_CURFEW_STATE_ON starts it
#define FLAP_REG_LOCK_HOUR   520       // then its minute, the unlock hour and the unlock minute
#define FLAP_CURFEW_STATE_ON 2

enum {
    FLAP_LOCK_UNKNOWN = -1,
    FLAP_LOCK_UNLOCKED,
    FLAP_LOCK_KEEP_IN,
    FLAP_LOCK_KEEP_OUT,
    FLAP_LOCK_LOCKED,
    FLAP_LOCK_CURFEW,
    FLAP_LOCK_COUNT
};

typedef enum { FLAP_LOC_UNKNOWN, FLAP_LOC_INSIDE, FLAP_LOC_OUTSIDE } flap_location_t;
// What a flap using records lets a pet do. The values of the last two are those of the lock
// modes of the flap.
typedef enum {
    FLAP_ACCESS_OUTDOOR, FLAP_ACCESS_INDOOR, FLAP_ACCESS_KEEP_OUT, FLAP_ACCESS_LOCKED, FLAP_ACCESS_COUNT
} flap_pet_access_t;
// The last three are told by a flap using records: a pet it read and which did not go
// through, whichever side, then read inside or outside. Stored: new values go at the end.
typedef enum {
    FLAP_DIR_IN, FLAP_DIR_OUT, FLAP_DIR_TRIED_OUT, FLAP_DIR_LOOKED_IN, FLAP_DIR_NOT_THROUGH,
    FLAP_DIR_STAYED_IN, FLAP_DIR_STAYED_OUT
} flap_dir_t;
typedef enum { FLAP_CURFEW_UNKNOWN, FLAP_CURFEW_OPEN, FLAP_CURFEW_LOCKED } flap_curfew_t;

typedef enum {
    FLAP_PUB_EVENT,     // a new movement, or a pet which did not go through: event + last_event
    FLAP_PUB_PET,       // one pet (slot)
    FLAP_PUB_LOCK,
    FLAP_PUB_BATTERY,
    FLAP_PUB_ALL,       // every retained state
    FLAP_PUB_PASSAGE,   // a new record of a long report: the newest of passages[]
} flap_pub_t;

// Curfew windows of the hub besides the first one.
#define FLAP_CURFEW_EXTRA 3

typedef struct {
    char pets[FLAP_MAX_PETS][FLAP_NAME_LEN];    // index = pet slot - 1, "" = not configured
    bool toggle_on_in;
    uint8_t battery_type;                       // FLAP_BATT_*, for flap_battery_pct
    uint16_t fallback_lock_min;                 // curfew times, minutes after midnight
    uint16_t fallback_unlock_min;               // (flap_set_curfew_times)
    struct {                                    // more windows, like the four of the official hub:
        uint16_t lock_min, unlock_min;          // the hub applies them with the first one, to a
        bool on;                                // flap using records (flap_set_curfew_extra)
    } extra[FLAP_CURFEW_EXTRA];
    uint8_t numbers[FLAP_MAX_PETS][FLAP_CHIP_LEN];    // chip number of each slot, see flap_parse_chips
    uint8_t numbered;                           // bit slot-1 set = the slot has a chip number
    uint16_t home_country;                      // see flap_country_number, 0 = unknown
    uint8_t ignored[FLAP_MAX_IGNORED][FLAP_CHIP_LEN];   // chips of forgotten pets, oldest first
    uint8_t ignored_count;
} flap_cfg_t;

// The cells in the flap (flap_cfg_t.battery_type), the same values as HUB_BATT_*.
enum { FLAP_BATT_ALKALINE, FLAP_BATT_NIMH4, FLAP_BATT_NIMH5 };

// Local wall-clock time. valid = false until the clock is synchronised.
typedef struct {
    bool valid;
    uint8_t hour, min, sec;
    bool dst;           // daylight saving time in effect
    int64_t utc;        // seconds since 1970
} flap_time_t;

typedef struct {
    uint8_t slot;           // 0 = unknown pet
    uint8_t dir;            // flap_dir_t
    bool inferred;
    char flap_time[6];      // "HH:MM" from the flap
    char time[9];           // local "HH:MM:SS", "" if the clock was not synchronised
} flap_event_t;

typedef struct {
    bool used;
    bool verified;          // clock key confirmed across an even and an odd hour
    bool has_chk12;
    uint8_t chk12;
    uint8_t hdr[2];
    uint8_t k[FLAP_KEY_LEN];
    uint32_t known;         // bit i set = k[i] known
    uint32_t hours;         // bit h set = k[11] observed matching at hour h
} flap_session_t;

// A record of a long report is encrypted: with the key of a session, a chip and a
// direction keep the same bytes at a given position in the report. The key of the chip
// bytes is found by the hub; a direction it cannot read is told by the user. All of it
// only holds for one session.
typedef struct {
    uint8_t hdr[2];         // session of the values
    uint8_t out_known;      // bit pos set = out[pos] is known
    uint8_t out[FLAP_LONG_RECORDS][2];    // direction bytes of a pet going out
    uint8_t unused[192];    // chips once named by hand: keeps the size of the stored state
} flap_calib_t;

typedef struct {
    uint32_t id;            // 0 = none
    uint8_t hdr[2];
    uint8_t pos;
    uint8_t stamp[6];       // counter and time of the flap, encrypted: identify the record
    uint8_t code[2];        // direction bytes
    uint8_t chip[FLAP_CHIP_LEN];
    char time[9];           // reception, local "HH:MM:SS"
    bool applied;           // already moved its pet
    bool dir_read;          // the command key read its direction: no calibration is used
    int8_t dir;             // then as flap_passage_dir, -1 for a record without a chip
} flap_passage_t;

// The key of the chip bytes, per record position.
typedef struct {
    uint32_t known;         // bit pos set = key[pos] is known
    uint8_t hdr[2];         // session of the key
    uint8_t key[FLAP_LONG_RECORDS][FLAP_CHIP_LEN];
} flap_chip_key_t;

typedef struct {
    uint8_t chip[FLAP_CHIP_LEN];    // as received
    uint16_t count;                 // 0 = free entry
    uint32_t last;                  // id of the latest passage with this value
    uint8_t code[2];                // direction bytes as first received with this value
    bool code_varies;               // other direction bytes came with it since
} flap_seen_t;

// Where the flap keeps a chip and its access, learnt from its settings and its memory
// (record.h).
typedef struct {
    uint8_t target[REC_TARGET_LEN];     // the chip number and its type
    uint8_t place;
    uint8_t access;                     // value of its setting (record.h), 0 = free entry
} flap_access_t;

#define FLAP_LEARNT_KEYS 8

// Everything that survives a reboot.
typedef struct {
    uint32_t version;
    flap_session_t sessions[FLAP_MAX_SESSIONS];
    uint8_t next_session;
    int8_t active;          // index in sessions, -1 = none
    int8_t lock_mode;       // FLAP_LOCK_*
    struct {
        bool valid;
        uint8_t adc;
        char clock[6];
        char time[9];
    } battery;
    struct {
        bool valid;
        uint8_t state_code;
        uint16_t lock_min, unlock_min;
    } curfew;
    uint8_t flap_curfew;    // flap_curfew_t
    bool has_event;
    flap_event_t last_event;
    uint8_t location[FLAP_MAX_PETS];    // flap_location_t
    char since[FLAP_MAX_PETS][9];
    flap_calib_t calib;
    flap_chip_key_t chip_key;   // states saved before it existed end here
    struct {
        rec_key_t key;                          // to send settings to a flap using records
        flap_access_t chips[FLAP_MAX_PETS];
    } records;                  // states saved before it existed end here
    uint8_t hub_curfew;         // the hub applies the curfew times to a flap using records
                                // states saved before it existed end here
    uint8_t chip_key_sure;      // bit pos set = chip_key.key[pos] was told by the direction bytes
                                // (blank_by_direction): the frequencies do not replace it;
                                // within the former padding: no change of the stored size
    uint16_t battery_mv;        // battery of a flap using records, 0 = battery.adc holds it;
                                // within the former padding: no change of the stored size
    // command keys the keysearch learnt, by session: a flap goes back to a session it used
    // before (after a battery change), whose key is the same; checked before it is used again
    rec_key_t learnt[FLAP_LEARNT_KEYS]; // states saved before it existed end here
} flap_state_t;

typedef struct {
    void *ctx;
    void (*publish)(void *ctx, flap_pub_t what, int slot);
    // Queue a lock command on the radio; false if the radio has no session key.
    bool (*send_lock)(void *ctx, int mode);
    void (*set_key)(void *ctx, const uint8_t hdr[2], const uint8_t k4_11[8], uint8_t chk12);
    void (*command_failed)(void *ctx, const char *target, const char *reason);
    // Queue a one byte register write; false if there is no key or a command is waiting.
    bool (*write_register)(void *ctx, uint16_t reg, uint8_t value);
    // The key given by set_key turned out to be wrong.
    void (*revoke_key)(void *ctx);
    // Queue a command made with record.h for the next check-in; false if one is waiting.
    // A background command gives way to the next one and its progress is not reported.
    bool (*send_record)(void *ctx, const uint8_t *frame, size_t n, bool background);
    // The same in the background, sent at one check-in only.
    bool (*send_probe)(void *ctx, const uint8_t *frame, size_t n);
    void (*log)(void *ctx, const char *msg);
} flap_ops_t;

typedef struct {
    flap_cfg_t cfg;
    flap_ops_t ops;
    flap_state_t st;
    bool dirty;             // st changed since the caller last cleared this flag
    struct { uint32_t hash; int64_t ms; bool used; } dedup[FLAP_DEDUP_SLOTS];
    char last24_time[6];
    int last24_dir;         // -1 = unknown
    int pending_unknown_exits;
    char cmd_status[112];
    int pending_target;     // FLAP_LOCK_*, -1 = no command in flight
    int64_t pending_deadline_ms;
    struct {
        uint8_t step;           // 0 = idle, 1 = minute written, 2 = hour written
        bool acked;             // the flap acknowledged the current step
        bool synced;            // done at least once since boot
        bool dst;               // daylight saving state at the last synchronisation
        bool flap_wrong;        // a frame showed that the flap hour is wrong
        int64_t synced_ms, next_ms, deadline_ms;
        char synced_at[9];      // local "HH:MM:SS" of the last synchronisation
    } clock;
    flap_passage_t passages[FLAP_PASSAGES];     // ring buffer, newest id = passage_id
    uint32_t passage_id;
    uint8_t seen_hdr[2];    // session of the values below
    flap_seen_t seen[FLAP_LONG_RECORDS][FLAP_SEEN_CHIPS];
    // the chips as received in the latest report of a pet going through with a second record
    struct { uint8_t hdr[2], first[FLAP_CHIP_LEN], second[FLAP_CHIP_LEN], code[2]; int32_t way; } pair;
    bool cfg_dirty;         // names, chip numbers or curfew times of cfg changed: to be saved
    rec_learn_t learn;      // the change heard through another hub, to learn its key
    struct {                    // a key reaching further than a setting's, from a capture
        rec_deep_key_t key;     // (capture.h); never saved, no better than any session key is
        uint8_t type;           // the command type decoded, if key.valid
        char status[80];        // for the user, "" before the first attempt
    } deep;
    struct {                    // commands and reports of an unfamiliar kind, kept whether or
        // not the command key reaches them yet, so that one learnt from a later command (the
        // session of a curfew often rotates before the hub happens to send a plain setting) can
        // still decode them, read back here instead of lost to the log of the check-in cycle
        capture_frame_t frame[FLAP_PENDING_FRAMES];
        bool logged[FLAP_PENDING_FRAMES];
        unsigned next;
    } pending;
    int64_t utc;            // time of the latest tick, 0 until the clock is synchronised
    int pending_pet;        // slot of the access command in flight, 0 = none
    uint8_t pending_access; // its value (record.h)
    int64_t pet_deadline_ms;
    int curfew_sent, curfew_applied;    // lock mode of the hub curfew, -1 = none yet
    int64_t curfew_retry_ms;
    struct {                    // writing the curfew into a flap which keeps its own
        uint8_t step;           // 0 = idle, else the number of the write in flight
        bool acked;             // that write
        bool enable;            // then turn the curfew on
        uint16_t lock_min, unlock_min;      // the times being written
        int64_t deadline_ms;
    } schedule;
    struct {                    // reading the memory of the flap
        bool wanted;            // to be started at next_ms
        uint8_t step;           // 0 = idle, 1 = requested, 2 = receiving its records
        uint8_t tries;
        bool ack_due;           // record `ack` is still to be acknowledged
        bool last;              // the last place was read
        uint16_t request, ack;  // numbers of the request and of the record
        uint32_t chips;         // bit place-1 = a chip was read there
        int64_t next_ms, deadline_ms;
        int64_t shown_ms;       // not before: the next answer not understood to log
        char status[64];        // for the user, "" before the first reading
    } list;
    struct {                    // setting the time of a flap using records
        bool pending;           // the command `number` is in flight
        uint16_t number;
        int64_t deadline_ms;
        char status[48];        // for the user, "" before the first one
    } time_set;
    struct {                    // asking a flap using records for a state, to see what it answers
        bool pending;           // the request `number` was sent: its answers are logged
        uint8_t type;
        uint16_t number, acked; // the request, the last record of the flap acknowledged
        int64_t deadline_ms;
    } probe;
    struct {                    // acknowledging every record the flap reports, as the Sure hub does
        uint16_t number;        // the last one acknowledged
        uint8_t type;
        int64_t at_ms;
    } rec_ack;
    struct {                    // clearing the curfew a flap using records keeps itself: only to
        // get an echo long enough for a capture to solve the deep key (rec_solve_further);
        // nothing of its own is kept, see the log
        bool pending;           // the command `number` is in flight
        uint16_t number;
        int64_t deadline_ms;
    } curfew_clear;
    struct {                    // the time a flap using records writes in its reports
        int64_t flap_utc;       // 0 until one was read
        int64_t heard_utc;      // the time of the hub when it heard that report
    } record_clock;
    struct {                    // command key worked out from the reports (keysearch)
        uint8_t hdr[2];
        uint8_t k[32];
        uint32_t known;         // bit i = k[i] known
        uint32_t maybe;         // bit i = k[i] taken from an assumption a later step checks
        uint8_t raw5;
        uint32_t tkey[13];      // candidates for key bytes 11..14 (the time of the records)
        uint8_t tkeys;
        uint8_t state, wait, idle, tries_h, clock_tries;
        uint16_t tries, ack_number, places;
        uint8_t tfold;          // XOR of the errors of key bytes 11..13 in a command (its checksum)
        uint8_t k10_sent;       // key byte 10 the search requests were sent with
        bool ack_due;
        uint8_t strikes;        // reports in a row the key did not decode
        bool taken;             // the flap acknowledged the last request: its answer comes
        uint8_t retaken;        // search requests taken but not answered
        bool verify;            // the key is one learnt before: a report must check against it
        // the clock of the flap, from the check-ins: its minute, and when it last changed
        int16_t ci_min;         // -1 = no check-in yet
        int64_t ci_utc, edge_utc;
        int16_t edge_min;       // the minute that began at edge_utc, -1 = none seen
        int64_t first_ms, clock_utc;
        char shown[112];        // the line last logged
    } ks;
    struct {                    // battery read from the check-ins (flap_checkin)
        int64_t mv_ms;          // when a report last gave the battery in mV, 0 = never
        int64_t published_ms;   // when the check-ins last published it
        uint8_t published_adc;
    } checkin;
} flap_t;

// Whether a stored state of this many bytes can be loaded, that of an earlier firmware
// included: its missing end is then zero.
bool flap_state_size_ok(size_t size);
// saved may be NULL (or of another version): start from an empty state.
void flap_init(flap_t *f, const flap_cfg_t *cfg, const flap_ops_t *ops, const flap_state_t *saved);
// Push the active session key to the radio, if it is complete and verified.
void flap_sync_key(flap_t *f);
// One application frame (payload starting with 0x01) received from the flap.
void flap_handle_frame(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, int64_t now_ms);
// The flap acknowledged a background command (over the radio: its answer follows).
void flap_background_acked(flap_t *f);
// What the search for the command key is doing, for the status page.
void flap_key_search(const flap_t *f, char *out, size_t size);
// A check-in of the flap (0x08 ...): its battery ADC (byte 3) and clock (bytes 4, 5) are not
// encrypted. They give the battery when no report has given it in mV for 3 hours, as a flap
// using records only reports it with a key; published when it moves or every 15 minutes.
void flap_checkin(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, int64_t now_ms);
void flap_command_progress(flap_t *f, bool acked);
void flap_request_lock(flap_t *f, int mode, int64_t now_ms);
// Reports a lock request that cannot be sent at all.
void flap_refuse_lock(flap_t *f, int mode, const char *reason);
// A command another hub sends to the flap, heard in listening mode: it teaches the key of
// its session and where the flap keeps the chips.
void flap_hear_command(flap_t *f, const uint8_t *b, size_t n, flap_time_t t);
// Tries to solve the key of a command reaching further than a setting (a curfew, say), from a
// capture armed on the listening page (capture.h): the longest command among frames (an
// ordinary one is always shorter), the report starting with the same record one byte further,
// and the acknowledgement of that report — itself a command, of the fixed length every
// acknowledgement has, found after the report. True if solved; f->deep reports it either way.
bool flap_solve_further(flap_t *f, const capture_frame_t *frames, int n);
// Whether settings can be sent: the key of the current session of the flap is known.
bool flap_command_key_ready(const flap_t *f);
// The flap has connected to the hub, or come back after a silence: the memory of a flap
// using records is read shortly after.
void flap_connected(flap_t *f, int64_t now_ms);
// Reads that memory at once: where the flap keeps each chip and its access. A chip of no
// configured pet, unless ignored, is added as a new pet (cfg), in a free slot.
void flap_read_chips(flap_t *f, int64_t now_ms);
// Sends the command the official hub sends to set the time of a flap using records, which
// the flap acknowledges. Its result is time_set.status. The flap takes the time from it, in
// either direction: sent 35 minutes behind, its reports then carried a time 35 minutes behind,
// and the right time brought them back. offset_min moves the time sent from that of the hub:
// 0 for the right time.
void flap_set_time(flap_t *f, int64_t now_ms, int offset_min);
// Asks the flap for the state of that type and logs, for a minute, what it sends back as far as
// the key reads it, acknowledging its record. Nothing is stored or changed.
void flap_request_state(flap_t *f, uint8_t type, int64_t now_ms);
// Sends a curfew-shaped command to the flap and acknowledges its echo, only to get past byte 24
// of the command key with rec_solve_further (see hub_capture, rec_build_curfew_clear): what the
// flap ends up storing is not under control, and it may refuse the command instead. Overwrites
// the current curfew of the flap either way. Logged, nothing kept here.
void flap_clear_curfew_memory(flap_t *f, int64_t now_ms);
// Reports such a command that cannot be sent at all.
void flap_refuse_curfew_clear(flap_t *f, const char *reason);
// Reports such a command that cannot be sent at all.
void flap_refuse_time(flap_t *f, const char *reason);
// Reports such a reading that cannot be started at all.
void flap_refuse_chips(flap_t *f, const char *reason);
// Turns the curfew on or off. A flap using records is not told about it: the hub keeps it
// in at the curfew times and unlocks it otherwise, until another lock mode is chosen or the
// curfew is turned off, which unlocks the flap.
void flap_request_curfew(flap_t *f, bool on, int64_t now_ms);
bool flap_curfew_enabled(const flap_t *f);
// The lock mode to show: Curfew while the hub applies the curfew, else that of the flap.
int flap_reported_lock(const flap_t *f);
// Sets what a pet may do (FLAP_ACCESS_*).
void flap_request_access(flap_t *f, int slot, int access, int64_t now_ms);
// Removes the chip of a pet from the memory of the flap, as the official hub does when a pet
// is deleted there; the pet stays configured here. The value it writes is deduced, see
// REC_DELETED in record.h.
void flap_request_removal(flap_t *f, int slot, int64_t now_ms);
// Reports such a removal that cannot be sent at all.
void flap_refuse_removal(flap_t *f, int slot, const char *reason);
// Reports such a request that cannot be sent at all.
void flap_refuse_access(flap_t *f, int slot, int access, const char *reason);
// The access of a pet (FLAP_ACCESS_*), -1 if it cannot be set: the flap has not told where
// it keeps its chip.
int flap_pet_access(const flap_t *f, int slot);
// "Unlocked", "Indoor only", "Keep Out", "Locked", or "unknown".
const char *flap_access_name(int access);
int flap_access_from_name(const char *name);        // -1 if not an access name
// Sets the location of a known pet by hand, e.g. after it used another door. False if the pet
// is unknown or the location is neither FLAP_LOC_INSIDE nor FLAP_LOC_OUTSIDE.
bool flap_set_pet_location(flap_t *f, int slot, int location, flap_time_t t);
// Call regularly and after every event: command timeout and flap clock synchronisation.
void flap_tick(flap_t *f, flap_time_t t, int64_t now_ms);

// The pet slot of the chip number of a passage, FLAP_NOT_A_PET without a chip, or 0 if it
// is unknown.
int flap_passage_slot(const flap_t *f, const flap_passage_t *p);
// The chip number of a passage, all zero without a chip. False until the key is found.
bool flap_passage_number(const flap_t *f, const flap_passage_t *p, uint8_t number[FLAP_CHIP_LEN]);
// What a passage tells: FLAP_DIR_IN, FLAP_DIR_OUT, or for a pet which did not go through
// FLAP_DIR_STAYED_IN, FLAP_DIR_STAYED_OUT, or FLAP_DIR_NOT_THROUGH for another value. -1 for
// a record without a chip, or if it cannot be read: the command key reads the first record
// of a report, the others need to be calibrated.
int flap_passage_dir(const flap_t *f, const flap_passage_t *p);
// Tells what a pet did on a recent passage, FLAP_DIR_OUT, FLAP_DIR_IN, FLAP_DIR_STAYED_IN or
// FLAP_DIR_STAYED_OUT, which calibrates the direction of its position: the following
// passages are read, whatever they tell. Only for a passage whose chip is that of a pet and
// whose direction cannot be read. False otherwise, or if the passage is no longer kept.
bool flap_label_passage(flap_t *f, uint32_t id, flap_dir_t dir);
// Forgets every direction and chip key.
void flap_reset_calibration(flap_t *f);
// "1:250268500000001,2:0a1b2c3d4e" -> cfg->numbers: 15 digits for a microchip (country
// and number), 10 hexadecimal digits for another tag; spaces, dots and dashes are
// ignored. False on a malformed entry, a bad slot or a number used twice.
bool flap_parse_chips(const char *spec, flap_cfg_t *cfg);
// One chip number in either form.
bool flap_parse_chip(const char *text, uint8_t number[FLAP_CHIP_LEN]);
// cfg->numbers -> "1:250268500000001,2:0a1b2c3d4e", the inverse of flap_parse_chips.
void flap_format_chips(const flap_cfg_t *cfg, char *out, size_t len);
// "250268500000001,0a1b2c3d4e" -> cfg->ignored, the chips of forgotten pets. False on a
// malformed entry, which is left out, or beyond FLAP_MAX_IGNORED.
bool flap_parse_ignored(const char *spec, flap_cfg_t *cfg);
// cfg->ignored -> "250268500000001,0a1b2c3d4e", the inverse of flap_parse_ignored.
void flap_format_ignored(const flap_cfg_t *cfg, char *out, size_t len);
// The numeric ISO 3166 code starting the microchip numbers of a country ("FR" -> 250),
// 0 if unknown.
uint16_t flap_country_number(const char *alpha2);
// The chip numbers read from the flap that no pet has yet, and are not ignored: at most max,
// returns the count.
int flap_new_chips(const flap_t *f, uint8_t out[][FLAP_CHIP_LEN], int max);
// Adds the pet of a chip number: to the slot already holding it, else to the pet of that
// name without a number, else to a free slot. An ignored chip is no longer ignored. Returns
// the slot, 0 if refused.
int flap_add_pet(flap_t *f, const uint8_t number[FLAP_CHIP_LEN], const char *name);
// A chip number as written on its papers, in one of the two forms above.
void flap_format_chip(const uint8_t number[FLAP_CHIP_LEN], char out[FLAP_CHIP_TEXT]);

bool flap_key_verified(const flap_t *f);
// True once no whole hour offset of the flap clock could explain the observations. Only
// then is the clock written automatically.
bool flap_key_proven(const flap_t *f);
// Whether the curfew keeps the pets in at that time: as the flap last told, else from the
// curfew times. A flap using records only has one while the hub applies it.
bool flap_in_curfew(const flap_t *f, flap_time_t t);
void flap_curfew_window(const flap_t *f, uint16_t *lock_min, uint16_t *unlock_min);
// Sets the curfew times of cfg, in minutes of the day: those of the hub curfew, and of the
// curfew sensor for a flap which has not told its own.
void flap_set_curfew_times(flap_t *f, uint16_t lock_min, uint16_t unlock_min);
// The other windows of the curfew of the hub, "HH:MM-HH:MM,HH:MM-HH:MM,HH:MM-HH:MM": an empty
// entry is a window not used. The hub keeps the flap in whenever the time is in the first window
// or in one of these. False, and nothing changed, if the text is not that.
bool flap_set_curfew_extra(flap_t *f, const char *spec);
// The same text for the windows of cfg, and the reverse for a text which is kept.
void flap_format_curfew_extra(const flap_cfg_t *cfg, char *out, size_t size);
bool flap_parse_curfew_extra(const char *spec, flap_cfg_t *cfg);
// One window by number, 0 = the first one (the times of flap_set_curfew_times), 1 to 3 = the
// others, as "HH:MM-HH:MM" or "" when not used (the first one only for a flap using records).
// False, and nothing changed, if the text is not that.
void flap_format_curfew_window(const flap_cfg_t *cfg, int n, char *out, size_t size);
bool flap_set_curfew_window(flap_t *f, int n, const char *text);
// Writes those times into a flap keeping its own curfew, one register per check-in; nothing
// for a flap using records. A curfew requested meanwhile is turned on afterwards, another
// lock mode stops the writing. A failure is reported like that of a command.
void flap_write_curfew(flap_t *f, int64_t now_ms);
const char *flap_lock_name(int mode);               // "Unknown" for an invalid mode
int flap_lock_from_name(const char *name);          // -1 if not a mode name
const char *flap_dir_name(int dir);
const char *flap_location_name(int location);
int flap_location_from_name(const char *name);      // "inside" or "outside", -1 for any other name
// A pet exists when its slot (1..8) has a name, a chip number or a reported location.
bool flap_pet_known(const flap_t *f, int slot);
// The configured name, "Pet <slot>" without one, "unknown" for slot 0.
void flap_pet_name(const flap_t *f, int slot, char *out, size_t len);
// Names a pet. An empty name forgets the pet, with its chip number and location, and ignores
// that chip: reading the flap no longer adds it as a pet. The default name "Pet <slot>" only
// removes its name. False if the slot or the name is invalid (31
// bytes at most, no comma nor control character).
bool flap_rename_pet(flap_t *f, int slot, const char *name);
// pets[] -> "1:Luna,2:Milo", the inverse of flap_parse_pets.
void flap_format_pets(const flap_cfg_t *cfg, char *out, size_t len);
void flap_format_event(const flap_t *f, const flap_event_t *ev, char *out, size_t len);
// The latest battery of the flap, to 2 decimals and in percent, once st.battery.valid.
double flap_battery_volts(const flap_t *f);
int flap_battery_pct(const flap_t *f);
// "1:Luna,2:Milo" -> pets[]. Returns false on a malformed entry or a bad slot.
bool flap_parse_pets(const char *spec, char pets[FLAP_MAX_PETS][FLAP_NAME_LEN]);
bool flap_parse_hhmm(const char *s, uint16_t *minutes);
