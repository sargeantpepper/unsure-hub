// Embedded bridge: decodes the flap frames and talks MQTT / Home Assistant directly.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "flap.h"

typedef struct {
    flap_t flap;            // snapshot of the protocol state
    bool mqtt_connected;
    bool time_valid;
    char time[20];          // local "YYYY-MM-DD HH:MM:SS"
} bridge_status_t;

// Call once, after esp_netif_init().
void bridge_start(void);

// Non-blocking, safe from any task (ignored before bridge_start).
void bridge_on_frame(const uint8_t *p, int n);
// A command another hub sends to the flap, heard in listening mode (flap_hear_command).
void bridge_on_hub_frame(const uint8_t *p, int n);
// A check-in of the flap (0x08 ...), for the battery it carries.
void bridge_on_checkin(const uint8_t *p, int n);
void bridge_on_tx(bool acked);
void bridge_on_background_ack(void);     // the flap took a background command
// Calibration of the passages of long reports, see flap_label_passage.
void bridge_label_passage(uint32_t passage, flap_dir_t dir);
void bridge_reset_calibration(void);
// Adds the pet of a chip number read from the flap, see flap_add_pet.
void bridge_add_pet(const uint8_t number[FLAP_CHIP_LEN], const char *name);
// Renames a pet; an empty name forgets it (flap_rename_pet).
void bridge_rename_pet(int slot, const char *name);
// The curfew times, in minutes of the day (flap_set_curfew_times); write: also into a flap
// keeping its own curfew (flap_write_curfew).
void bridge_set_curfew_times(uint16_t lock_min, uint16_t unlock_min, bool write);
// Sets the location of a pet by hand: FLAP_LOC_INSIDE or FLAP_LOC_OUTSIDE, see flap_set_pet_location.
void bridge_set_pet_location(int slot, int location);
// Commands to the flap: a FLAP_LOCK_* mode, the curfew, and what a pet may do. Their
// failure is reported like that of an MQTT command.
void bridge_set_lock(int mode);
void bridge_set_curfew(bool on);
// The other windows of the curfew of the hub, see flap_set_curfew_extra.
void bridge_set_curfew_extra(const char *spec);
// One curfew window, 0 = the first one, see flap_set_curfew_window.
void bridge_set_curfew_window(int n, const char *text);
// Sets the access of a pet (FLAP_ACCESS_*).
void bridge_set_pet_access(int slot, int access);
// The flap has connected, or come back after a silence (flap_connected).
void bridge_on_connect(void);
// Removes the chip of a pet from the memory of the flap (flap_request_removal).
void bridge_remove_chip(int slot);
// Sets the time of a flap using records (flap_set_time).
void bridge_set_time(int offset_min);
// Asks the flap for the state of a type (flap_request_state), for a test.
void bridge_request_state(int type);
// Clears the curfew a flap using records keeps itself (flap_clear_curfew_memory): only to get
// an echo a capture can solve the deep key from. Overwrites the current curfew of the flap.
void bridge_clear_curfew_memory(void);
// Reads the chips of the memory of the flap now (flap_read_chips).
void bridge_read_chips(void);
// Tries to solve the key of a command reaching further than a setting, from the frames frozen
// by a capture armed on the listening page (flap_solve_further).
void bridge_solve_further(void);

void bridge_get_status(bridge_status_t *out);
// How many configured pets are inside and outside (pets whose location is unknown count in
// neither), for the status LED.
void bridge_pet_locations(int *inside, int *outside);
// A passage as published over MQTT and listed by the web page, which both leave out the
// records without a chip. The caller frees it.
cJSON *bridge_passage_json(const flap_t *f, const flap_passage_t *p);
