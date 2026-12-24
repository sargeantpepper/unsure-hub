#include "web_ui.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "bridge.h"
#include "captive_dns.h"
#include "debug_log.h"
#include "flap.h"
#include "hub.h"
#include "hub_config.h"
#include "ota.h"

#define FORM_MAX 4096
#define AP_URL   "http://192.168.4.1/"    // default address of the ESP-IDF access point

static const char *TAG = "web";
static bool s_ap_mode;

// ---- pages (data/, embedded in the firmware at build time) ----

#define PAGE(symbol) extern const char symbol[] asm("_binary_" #symbol "_start")
PAGE(index_html);
PAGE(config_html);
PAGE(message_html);
PAGE(style_css);
PAGE(app_js);

// A {{NAME}} placeholder of a page and the text that replaces it.
typedef struct {
    const char *name;
    const char *value;
} var_t;

static void send_text(httpd_req_t *r, const char *s, size_t len)
{
    if (len) httpd_resp_send_chunk(r, s, (ssize_t)len);    // an empty chunk would end the response
}

// HTML-escaped text (element content or quoted attribute).
static void send_escaped(httpd_req_t *r, const char *s)
{
    while (*s) {
        size_t n = strcspn(s, "&<>\"'");
        send_text(r, s, n);
        s += n;
        if (!*s) break;
        const char *e = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '"' ? "&quot;" : "&#39;";
        send_text(r, e, strlen(e));
        s++;
    }
}

// Sends a page, replacing its placeholders. Values are always escaped.
static esp_err_t send_page(httpd_req_t *r, const char *page, const var_t *vars, size_t count)
{
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    const char *open;
    while ((open = strstr(page, "{{")) != NULL) {
        const char *close = strstr(open + 2, "}}");
        if (!close) break;
        send_text(r, page, (size_t)(open - page));
        size_t len = (size_t)(close - open - 2);
        for (size_t i = 0; i < count; i++) {
            if (strlen(vars[i].name) == len && !memcmp(vars[i].name, open + 2, len)) {
                send_escaped(r, vars[i].value);
                break;
            }
        }
        page = close + 2;
    }
    send_text(r, page, strlen(page));
    return httpd_resp_send_chunk(r, NULL, 0);
}

static esp_err_t send_asset(httpd_req_t *r, const char *type, const char *content)
{
    httpd_resp_set_type(r, type);
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");    // may change with a firmware update
    return httpd_resp_sendstr(r, content);
}

static esp_err_t style_get(httpd_req_t *r)
{
    return send_asset(r, "text/css; charset=utf-8", style_css);
}

static esp_err_t script_get(httpd_req_t *r)
{
    return send_asset(r, "application/javascript; charset=utf-8", app_js);
}

// A short message; with refresh > 0 the browser returns to "/" after that many seconds.
static esp_err_t message(httpd_req_t *r, const char *status, const char *title, const char *text, int refresh)
{
    char count[8];
    snprintf(count, sizeof count, "%d", refresh);
    const var_t vars[] = {
        { "TITLE", title },
        { "MESSAGE", text },
        { "COUNT", count },
        { "WAIT_HIDDEN", refresh ? "" : "hidden" },
        { "BACK_HIDDEN", refresh ? "hidden" : "" },
    };
    httpd_resp_set_status(r, status);
    return send_page(r, message_html, vars, sizeof vars / sizeof vars[0]);
}

// ---- security ----

// HTTP Basic "admin" / OTA password, as in ArduinoOTA based projects. Sends the 401 itself when refused.
static bool authorized(httpd_req_t *r)
{
    if (s_ap_mode || !g_cfg.ota_pass[0]) return true;
    char plain[80], expected[128] = "Basic ", got[160] = "";
    snprintf(plain, sizeof plain, "admin:%s", g_cfg.ota_pass);
    size_t n = 0;
    if (mbedtls_base64_encode((unsigned char *)expected + 6, sizeof expected - 6, &n,
                              (const unsigned char *)plain, strlen(plain)) == 0 &&
        httpd_req_get_hdr_value_str(r, "Authorization", got, sizeof got) == ESP_OK &&
        !strcmp(got, expected)) {
        return true;
    }
    httpd_resp_set_status(r, "401 Unauthorized");
    httpd_resp_set_hdr(r, "WWW-Authenticate", "Basic realm=\"Unsure Hub\"");
    httpd_resp_sendstr(r, "Authentication required (user: admin)");
    return false;
}

// Refuse POSTs sent by another web site.
static bool same_origin(httpd_req_t *r)
{
    char origin[96] = "", host[80] = "";
    esp_err_t e = httpd_req_get_hdr_value_str(r, "Origin", origin, sizeof origin);
    if (e == ESP_ERR_NOT_FOUND) return true;
    const char *p = e == ESP_OK ? strstr(origin, "://") : NULL;
    if (p && httpd_req_get_hdr_value_str(r, "Host", host, sizeof host) == ESP_OK && !strcmp(p + 3, host)) return true;
    httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "Cross-origin request refused");
    return false;
}

static void restart_soon(void)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

// ---- firmware update from the browser ----

// The image (the application .bin) as the raw body of the request, from the configuration
// page: written to the other application partition, which boots next if it is a firmware of
// this project. The settings are kept.
static esp_err_t update_post(httpd_req_t *r)
{
    if (!authorized(r) || !same_origin(r)) return ESP_OK;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part || r->content_len == 0 || r->content_len > part->size) {
        httpd_resp_set_status(r, "400 Bad Request");
        return httpd_resp_sendstr(r, "Not a firmware image of a size that fits");
    }
    esp_ota_handle_t h = 0;
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) {
        httpd_resp_set_status(r, "500 Internal Server Error");
        return httpd_resp_sendstr(r, "Cannot start the update");
    }
    static char buf[2048];
    const char *error = NULL;
    size_t got = 0;
    int timeouts = 0;
    while (!error && got < r->content_len) {
        size_t want = r->content_len - got < sizeof buf ? r->content_len - got : sizeof buf;
        int n = httpd_req_recv(r, buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 5) continue;
        if (n <= 0) error = "Transfer interrupted";
        else if (esp_ota_write(h, buf, (size_t)n) != ESP_OK) error = "Not a firmware image";
        else got += (size_t)n;
    }
    esp_app_desc_t desc;
    if (error) {
        esp_ota_abort(h);
    } else if (esp_ota_end(h) != ESP_OK) {
        error = "Invalid firmware image";
    } else if (esp_ota_get_partition_description(part, &desc) != ESP_OK ||
               strcmp(desc.project_name, esp_app_get_description()->project_name) != 0) {
        error = "Firmware of another project";
    } else if (esp_ota_set_boot_partition(part) != ESP_OK) {
        error = "Cannot select the new firmware";
    }
    if (error) {
        ESP_LOGW(TAG, "browser update refused: %s", error);
        httpd_resp_set_status(r, "400 Bad Request");
        return httpd_resp_sendstr(r, error);
    }
    ESP_LOGI(TAG, "browser update: %u bytes, restarting", (unsigned)got);
    httpd_resp_sendstr(r, "Updated: the hub restarts with the new firmware");
    restart_soon();
    return ESP_OK;
}

// ---- status page ----

static void add_opt_string(cJSON *o, const char *key, const char *value)
{
    if (value && value[0]) cJSON_AddStringToObject(o, key, value);
    else cJSON_AddNullToObject(o, key);
}

static void add_hhmm(cJSON *o, const char *key, unsigned minutes)
{
    char text[6];
    snprintf(text, sizeof text, "%02u:%02u", minutes / 60u % 24u, minutes % 60u);
    cJSON_AddStringToObject(o, key, text);
}

// Records of the long reports, newest first, but those without a chip.
static void add_passages(cJSON *o, const flap_t *f)
{
    cJSON *array = cJSON_AddArrayToObject(o, "passages");
    for (uint32_t i = 0; i < FLAP_PASSAGES && i < f->passage_id; i++) {
        const flap_passage_t *p = &f->passages[(f->passage_id - 1 - i) % FLAP_PASSAGES];
        if (flap_passage_slot(f, p) == FLAP_NOT_A_PET) continue;
        cJSON_AddItemToArray(array, bridge_passage_json(f, p));
    }
}

static void add_hex(cJSON *o, const char *key, const uint8_t *bytes, size_t n)
{
    char text[2 * FLAP_CHIP_LEN + 1] = "";
    for (size_t i = 0; i < n && i < FLAP_CHIP_LEN; i++) snprintf(text + 2 * i, 3, "%02x", bytes[i]);
    cJSON_AddStringToObject(o, key, text);
}

// Like add_hex, but for a whole frame rather than a chip number.
static void add_frame_hex(cJSON *o, const char *key, const uint8_t *bytes, size_t n)
{
    char text[2 * CAPTURE_FRAME_MAX + 1] = "";
    for (size_t i = 0; i < n && i < CAPTURE_FRAME_MAX; i++) snprintf(text + 2 * i, 3, "%02x", bytes[i]);
    cJSON_AddStringToObject(o, key, text);
}

// Like add_frame_hex, but for a key not every byte of which is known yet: "??" for one that
// is not, bit i of known standing for byte i.
static void add_masked_hex(cJSON *o, const char *key, const uint8_t *bytes, size_t n, uint32_t known)
{
    char text[2 * CAPTURE_FRAME_MAX + 1] = "";
    for (size_t i = 0; i < n && i < CAPTURE_FRAME_MAX; i++) {
        if (known & (1u << i)) snprintf(text + 2 * i, 3, "%02x", bytes[i]);
        else memcpy(text + 2 * i, "??", 2);
    }
    cJSON_AddStringToObject(o, key, text);
}

// The directions told by the user, and the records whose chip numbers can be read.
static void add_calibration(cJSON *o, const flap_t *f)
{
    const flap_calib_t *c = &f->st.calib;
    cJSON *calibration = cJSON_AddObjectToObject(o, "calibration");
    add_hex(calibration, "session", c->hdr, sizeof c->hdr);
    cJSON *directions = cJSON_AddArrayToObject(calibration, "directions");
    for (int pos = 0; pos < FLAP_LONG_RECORDS; pos++) {
        if (!(c->out_known & (1u << pos))) continue;
        const uint8_t in[2] = { c->out[pos][0] ^ 1, c->out[pos][1] ^ 1 };
        cJSON *direction = cJSON_CreateObject();
        cJSON_AddNumberToObject(direction, "record", pos + 1);
        add_hex(direction, "out", c->out[pos], 2);
        add_hex(direction, "in", in, 2);
        cJSON_AddItemToArray(directions, direction);
    }
    // records whose chip numbers can be read, thanks to the configured numbers
    add_hex(calibration, "key_session", f->st.chip_key.hdr, sizeof f->st.chip_key.hdr);
    cJSON *readable = cJSON_AddArrayToObject(calibration, "readable");
    for (int pos = 0; pos < FLAP_LONG_RECORDS; pos++) {
        if (f->st.chip_key.known & (1u << pos)) cJSON_AddItemToArray(readable, cJSON_CreateNumber(pos + 1));
    }
}

// The frames frozen by a capture armed on the listening page: a command of a hub, the report
// answering it and its acknowledgement, kept whole however long the check-in cycle runs.
static void add_capture(cJSON *o, const flap_t *f)
{
    capture_frame_t frames[CAPTURE_FRAMES];
    bool armed;
    int n = hub_capture(frames, CAPTURE_FRAMES, &armed);
    cJSON *c = cJSON_AddObjectToObject(o, "capture");
    cJSON_AddBoolToObject(c, "armed", armed);
    cJSON *list = cJSON_AddArrayToObject(c, "frames");
    for (int i = 0; i < n; i++) {
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "tag", frames[i].tag);
        add_frame_hex(entry, "hex", frames[i].bytes, frames[i].len);
        cJSON_AddNumberToObject(entry, "len", (double)frames[i].len);
        cJSON_AddItemToArray(list, entry);
    }
    add_opt_string(c, "solved", f->deep.status[0] ? f->deep.status : NULL);
}

// "12:34:..." with colons, in the order of the bytes on air.
static void format_address(char out[24], const uint8_t a[8])
{
    for (int i = 0; i < 8; i++) snprintf(out + 3 * i, i < 7 ? 4 : 3, i < 7 ? "%02x:" : "%02x", a[i]);
}

// The radio address of this hub, and what listening has heard: the flap and every hub.
static void add_listening(cJSON *o)
{
    char text[24];
    uint8_t a[8], standard[8];
    hub_get_address(a);
    hub_default_address(standard);
    format_address(text, a);
    cJSON_AddStringToObject(o, "hub_address", text);
    cJSON_AddBoolToObject(o, "hub_address_default", !memcmp(a, standard, 8));
    if (hub_get_listen_filter(a)) {
        format_address(text, a);
        cJSON_AddStringToObject(o, "listen_filter", text);
    } else {
        cJSON_AddNullToObject(o, "listen_filter");
    }
    listen_peer_t peers[LISTEN_PEERS];
    int n = hub_heard(peers, LISTEN_PEERS);
    cJSON *list = cJSON_AddArrayToObject(o, "heard");
    for (int i = 0; i < n; i++) {
        cJSON *p = cJSON_CreateObject();
        format_address(text, peers[i].addr);
        cJSON_AddStringToObject(p, "address", text);
        cJSON_AddStringToObject(p, "role", peers[i].role == LISTEN_ROLE_FLAP ? "flap" : peers[i].role == LISTEN_ROLE_HUB ? "hub" : "unknown");
        cJSON_AddNumberToObject(p, "frames", peers[i].frames);
        cJSON_AddNumberToObject(p, "last", (double)peers[i].last);
        cJSON_AddItemToArray(list, p);
    }
}

static cJSON *status_json(const bridge_status_t *s)
{
    const flap_t *f = &s->flap;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "firmware", esp_app_get_description()->version);
    cJSON_AddBoolToObject(o, "listening", hub_listening());
    add_listening(o);
    add_capture(o, f);
    // the heap is small: shown to keep an eye on it
    cJSON *heap = cJSON_AddObjectToObject(o, "heap");
    cJSON_AddNumberToObject(heap, "free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(heap, "lowest", esp_get_minimum_free_heap_size());
    add_opt_string(o, "time", s->time_valid ? s->time : NULL);
    cJSON_AddStringToObject(o, "mqtt", !g_cfg.mqtt_host[0] ? "not_configured"
                                       : s->mqtt_connected ? "connected" : "disconnected");
    if (f->st.active >= 0) {
        const flap_session_t *session = &f->st.sessions[f->st.active];
        char id[5];
        snprintf(id, sizeof id, "%02x%02x", session->hdr[0], session->hdr[1]);
        cJSON *so = cJSON_AddObjectToObject(o, "session");
        cJSON_AddStringToObject(so, "id", id);
        cJSON_AddBoolToObject(so, "verified", session->verified);
        add_masked_hex(so, "key", session->k, FLAP_KEY_LEN, session->known);
    } else {
        cJSON_AddNullToObject(o, "session");
    }
    const rec_key_t *key = &f->st.records.key;
    if (key->valid) {
        char id[5];
        snprintf(id, sizeof id, "%02x%02x", key->hdr[0], key->hdr[1]);
        cJSON *command_key = cJSON_AddObjectToObject(o, "command_key");
        cJSON_AddStringToObject(command_key, "session", id);
        cJSON_AddBoolToObject(command_key, "ready", flap_command_key_ready(f));
        // bytes 4 to REC_KEY_LEN-1 of the keystream itself, for diagnosis (0..3 and 5 unused)
        add_frame_hex(command_key, "key", key->k + 4, REC_KEY_LEN - 4);
    } else {
        cJSON_AddNullToObject(o, "command_key");
    }
    char search[80];
    flap_key_search(f, search, sizeof search);
    cJSON_AddStringToObject(o, "key_search", search);
    add_opt_string(o, "chip_reading", f->list.status);
    add_opt_string(o, "time_set", f->time_set.status);
    if (f->record_clock.flap_utc) {
        // the time of the latest report of the flap, and how far it is from the hub when heard
        char when[24];
        time_t at = (time_t)f->record_clock.flap_utc;
        struct tm tm;
        gmtime_r(&at, &tm);
        strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
        cJSON *rc = cJSON_AddObjectToObject(o, "record_clock");
        cJSON_AddStringToObject(rc, "utc", when);
        cJSON_AddNumberToObject(rc, "offset_s", (double)(f->record_clock.flap_utc - f->record_clock.heard_utc));
    } else {
        cJSON_AddNullToObject(o, "record_clock");
    }
    cJSON *clock = cJSON_AddObjectToObject(o, "flap_clock");
    add_opt_string(clock, "synced_at", f->clock.synced ? f->clock.synced_at : NULL);
    cJSON_AddBoolToObject(clock, "key_proven", flap_key_proven(f));
    cJSON_AddStringToObject(o, "lock_mode", flap_lock_name(flap_reported_lock(f)));
    cJSON_AddStringToObject(o, "flap_mode", flap_lock_name(f->st.lock_mode));
    cJSON_AddStringToObject(o, "command_status", f->cmd_status);
    cJSON *curfew = cJSON_AddObjectToObject(o, "curfew");
    cJSON_AddBoolToObject(curfew, "enabled", flap_curfew_enabled(f));
    add_hhmm(curfew, "lock_at", f->cfg.fallback_lock_min);
    add_hhmm(curfew, "unlock_at", f->cfg.fallback_unlock_min);
    cJSON *more = cJSON_AddArrayToObject(curfew, "more");    // the other windows, null when unused
    for (int i = 0; i < FLAP_CURFEW_EXTRA; i++) {
        if (!f->cfg.extra[i].on) {
            cJSON_AddItemToArray(more, cJSON_CreateNull());
            continue;
        }
        cJSON *w = cJSON_CreateObject();
        add_hhmm(w, "lock_at", f->cfg.extra[i].lock_min);
        add_hhmm(w, "unlock_at", f->cfg.extra[i].unlock_min);
        cJSON_AddItemToArray(more, w);
    }
    if (f->st.curfew.valid) {    // the times the flap keeps itself
        cJSON *own = cJSON_AddObjectToObject(curfew, "flap");
        add_hhmm(own, "lock_at", f->st.curfew.lock_min);
        add_hhmm(own, "unlock_at", f->st.curfew.unlock_min);
    } else {
        cJSON_AddNullToObject(curfew, "flap");
    }
    if (f->st.battery.valid) {
        cJSON *battery = cJSON_AddObjectToObject(o, "battery");
        cJSON_AddNumberToObject(battery, "volts", flap_battery_volts(f));
        cJSON_AddNumberToObject(battery, "pct", flap_battery_pct(f));
    } else {
        cJSON_AddNullToObject(o, "battery");
    }
    char event[80] = "";
    if (f->st.has_event) flap_format_event(f, &f->st.last_event, event, sizeof event);
    add_opt_string(o, "last_event", event);
    cJSON *pets = cJSON_AddArrayToObject(o, "pets");
    for (int i = 0; i < FLAP_MAX_PETS; i++) {
        if (!flap_pet_known(f, i + 1)) continue;
        char name[FLAP_NAME_LEN];
        flap_pet_name(f, i + 1, name, sizeof name);
        cJSON *pet = cJSON_CreateObject();
        cJSON_AddNumberToObject(pet, "slot", i + 1);
        cJSON_AddStringToObject(pet, "name", name);
        cJSON_AddStringToObject(pet, "location", flap_location_name(f->st.location[i]));
        char chip[FLAP_CHIP_TEXT] = "";
        if (f->cfg.numbered & (1u << i)) flap_format_chip(f->cfg.numbers[i], chip);
        add_opt_string(pet, "chip", chip);
        int access = flap_pet_access(f, i + 1);
        add_opt_string(pet, "access", access < 0 ? NULL : flap_access_name(access));
        cJSON_AddItemToArray(pets, pet);
    }
    // numbers read from the flap that no pet has yet
    cJSON *fresh = cJSON_AddArrayToObject(o, "new_chips");
    uint8_t numbers[FLAP_LONG_RECORDS * FLAP_SEEN_CHIPS][FLAP_CHIP_LEN];
    int count = flap_new_chips(f, numbers, FLAP_LONG_RECORDS * FLAP_SEEN_CHIPS);
    for (int i = 0; i < count; i++) {
        char chip[FLAP_CHIP_TEXT];
        flap_format_chip(numbers[i], chip);
        cJSON_AddItemToArray(fresh, cJSON_CreateString(chip));
    }
    // those of forgotten pets, which can be added again
    cJSON *ignored = cJSON_AddArrayToObject(o, "ignored_chips");
    for (int i = 0; i < f->cfg.ignored_count; i++) {
        char chip[FLAP_CHIP_TEXT];
        flap_format_chip(f->cfg.ignored[i], chip);
        cJSON_AddItemToArray(ignored, cJSON_CreateString(chip));
    }
    add_passages(o, f);
    add_calibration(o, f);
    return o;
}

// Sends and frees a JSON object.
static esp_err_t send_json(httpd_req_t *r, cJSON *json)
{
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!text) return httpd_resp_send_500(r);
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t result = httpd_resp_sendstr(r, text);
    cJSON_free(text);
    return result;
}

static esp_err_t status_get(httpd_req_t *r)
{
    bridge_status_t *s = malloc(sizeof *s);
    if (!s) return httpd_resp_send_500(r);
    bridge_get_status(s);
    cJSON *json = status_json(s);
    free(s);
    return send_json(r, json);
}

// ---- debug log of the status page ----

static esp_err_t log_get(httpd_req_t *r)
{
    debug_line_t *lines = malloc(DEBUG_LOG_LINES * sizeof *lines);
    if (!lines) return httpd_resp_send_500(r);
    uint32_t first;
    int count = debug_log_copy(lines, &first);
    hub_radio_t radio;
    hub_get_radio(&radio);

    cJSON *o = cJSON_CreateObject();
    // the page keeps the lines it has received: these tell them apart
    static uint32_t boot;
    while (!boot) boot = esp_random();
    cJSON_AddNumberToObject(o, "boot", boot);
    cJSON_AddNumberToObject(o, "first", first);
    cJSON *ro = cJSON_AddObjectToObject(o, "radio");
    cJSON_AddBoolToObject(ro, "started", radio.started);
    cJSON_AddNumberToObject(ro, "channel", radio.channel);
    cJSON_AddNumberToObject(ro, "frames", radio.frames);
    cJSON_AddNumberToObject(ro, "dropped", radio.dropped);
    cJSON_AddNumberToObject(ro, "last_rssi", radio.last_rssi);
    cJSON_AddNumberToObject(ro, "tx_done", radio.tx_done);
    cJSON_AddNumberToObject(ro, "tx_failed", radio.tx_failed);
    cJSON_AddNumberToObject(ro, "last_tx_us", radio.last_tx_us);

    cJSON *array = cJSON_AddArrayToObject(o, "lines");
    for (int i = 0; i < count; i++) {
        struct tm tm;
        localtime_r(&lines[i].time, &tm);
        char at[9] = "";    // empty until SNTP has set the clock
        if (tm.tm_year + 1900 >= 2024) strftime(at, sizeof at, "%H:%M:%S", &tm);
        cJSON *line = cJSON_CreateObject();
        add_opt_string(line, "time", at);
        cJSON_AddNumberToObject(line, "count", lines[i].count);
        cJSON_AddStringToObject(line, "text", lines[i].text);
        cJSON_AddItemToArray(array, line);
    }
    free(lines);
    return send_json(r, o);
}

// Empties the log; the page then empties the lines it kept.
static esp_err_t log_clear_post(httpd_req_t *r)
{
    if (!authorized(r) || !same_origin(r)) return ESP_OK;
    debug_log_clear();
    httpd_resp_set_status(r, "204 No Content");
    return httpd_resp_send(r, NULL, 0);
}

static esp_err_t config_get(httpd_req_t *r);

static esp_err_t root_get(httpd_req_t *r)
{
    return s_ap_mode ? config_get(r) : send_page(r, index_html, NULL, 0);
}

// ---- configuration page ----

// Passwords are never sent back to the browser.
static const char *secret_hint(bool is_set)
{
    return is_set ? "unchanged if left blank" : "";
}

static esp_err_t config_get(httpd_req_t *r)
{
    if (!authorized(r)) return ESP_OK;
    const hub_cfg_t *c = &g_cfg;
    char port[8];
    snprintf(port, sizeof port, "%u", c->mqtt_port);
    const var_t vars[] = {
        { "W5S", c->wifi5_ssid },
        { "W5P_HINT", secret_hint(c->wifi5_pass[0]) },
        { "CC", c->country },
        { "MQH", c->mqtt_host },
        { "MQP", port },
        { "MQU", c->mqtt_user },
        { "MQW_HINT", secret_hint(c->mqtt_pass[0]) },
        { "MQPRE", c->mqtt_prefix },
        { "MQDIS", c->disc_prefix },
        { "TOGGLE_CHECKED", c->toggle_on_in ? "checked" : "" },
        { "BATT0", c->battery_type == HUB_BATT_ALKALINE ? "selected" : "" },
        { "BATT1", c->battery_type == HUB_BATT_NIMH4 ? "selected" : "" },
        { "BATT2", c->battery_type == HUB_BATT_NIMH5 ? "selected" : "" },
        { "TZ", c->tz },
        { "NTP", c->ntp },
        { "OTA_HINT", secret_hint(c->ota_pass[0]) },
        { "BACK_HIDDEN", s_ap_mode ? "hidden" : "" },
    };
    return send_page(r, config_html, vars, sizeof vars / sizeof vars[0]);
}

static void url_decode(const char *src, size_t len, char *dst, size_t max_len)
{
    size_t i = 0, j = 0;
    while (j < len && i + 1 < max_len) {
        if (src[j] == '+') {
            dst[i++] = ' ';
            j++;
        } else if (src[j] == '%' && j + 2 < len && isxdigit((unsigned char)src[j + 1]) &&
                   isxdigit((unsigned char)src[j + 2])) {
            char hex[3] = { src[j + 1], src[j + 2], 0 };
            dst[i++] = (char)strtol(hex, NULL, 16);
            j += 3;
        } else {
            dst[i++] = src[j++];
        }
    }
    dst[i] = '\0';
}

// Returns false if the field is absent. Too long values are reported through *too_long.
static bool form_get(const char *body, const char *key, char *dst, size_t max_len, bool *too_long)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (!strncmp(p, key, klen) && p[klen] == '=') {
            const char *v = p + klen + 1;
            char tmp[300];
            url_decode(v, strcspn(v, "&"), tmp, sizeof tmp);
            if (strlcpy(dst, tmp, max_len) >= max_len) *too_long = true;
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static bool topic_prefix_ok(const char *s)
{
    return !strpbrk(s, "+#") && s[0] != '/' && (!s[0] || s[strlen(s) - 1] != '/');
}

// 16 hex digits, optionally separated, in the order of the bytes on air.
static bool parse_eui64(const char *s, uint8_t out[8])
{
    uint8_t value[8] = { 0 };
    int digits = 0;
    for (; *s; s++) {
        if (*s == ':' || *s == '-' || *s == ' ') continue;
        if (!isxdigit((unsigned char)*s) || digits == 16) return false;
        int d = isdigit((unsigned char)*s) ? *s - '0' : tolower((unsigned char)*s) - 'a' + 10;
        value[digits / 2] = (uint8_t)(value[digits / 2] << 4 | d);
        digits++;
    }
    if (digits != 16) return false;
    memcpy(out, value, sizeof value);
    return true;
}

static void trim_spaces(char *s)
{
    size_t start = strspn(s, " "), n = strlen(s);
    while (n > start && s[n - 1] == ' ') n--;
    memmove(s, s + start, n - start);
    s[n - start] = '\0';
}

// Builds the new configuration in n. Returns NULL, or the reason why it is refused.
static const char *parse_config(const char *body, hub_cfg_t *n)
{
    bool too_long = false;
#define GET(key, field) form_get(body, key, n->field, sizeof n->field, &too_long)
    // blank password field = keep the stored one
#define GET_SECRET(key, field) do { char v[sizeof n->field] = ""; \
        if (form_get(body, key, v, sizeof v, &too_long) && v[0]) strlcpy(n->field, v, sizeof n->field); } while (0)

    GET("w5s", wifi5_ssid);
    if (strcmp(n->wifi5_ssid, g_cfg.wifi5_ssid)) n->wifi5_pass[0] = '\0';
    GET_SECRET("w5p", wifi5_pass);

    GET("cc", country);
    GET("mqh", mqtt_host);
    char port[8] = "";
    form_get(body, "mqp", port, sizeof port, &too_long);
    GET("mqu", mqtt_user);
    GET_SECRET("mqw", mqtt_pass);
    if (!n->mqtt_user[0]) n->mqtt_pass[0] = '\0';
    GET("mqpre", mqtt_prefix);
    GET("mqdis", disc_prefix);
    char toggle[4];
    n->toggle_on_in = form_get(body, "toggle", toggle, sizeof toggle, &too_long);
    char batt[4] = "";
    if (form_get(body, "batt", batt, sizeof batt, &too_long)) {
        long b = strtol(batt, NULL, 10);
        n->battery_type = b >= 0 && b < HUB_BATT_TYPES ? (uint8_t)b : HUB_BATT_ALKALINE;
    }
    GET("tz", tz);
    GET("ntp", ntp);
    GET_SECRET("ota", ota_pass);
#undef GET
#undef GET_SECRET
    if (too_long) return "A value is too long.";
    long p = strtol(port, NULL, 10);
    if (p < 1 || p > 65535) return "The MQTT port must be between 1 and 65535.";
    n->mqtt_port = (uint16_t)p;
    cfg_sanitize(n);
    if (!n->wifi5_ssid[0]) return "The Wi-Fi SSID is required.";
    if (!n->mqtt_host[0]) return "The MQTT server is required.";
    if (!topic_prefix_ok(n->mqtt_prefix) || !topic_prefix_ok(n->disc_prefix))
        return "A topic prefix cannot contain + or #, nor start or end with /.";
    if (strlen(n->ota_pass) < 8 && (s_ap_mode || n->ota_pass[0]))
        return "The OTA password needs at least 8 characters.";
    return NULL;
}

static esp_err_t config_post(httpd_req_t *r)
{
    if (!authorized(r) || !same_origin(r)) return ESP_OK;
    if (r->content_len == 0 || r->content_len > FORM_MAX)
        return message(r, "400 Bad Request", "Invalid settings", "Unexpected form size.", 0);
    char *body = malloc(r->content_len + 1);
    hub_cfg_t *n = malloc(sizeof *n);
    if (!body || !n) {
        free(body);
        free(n);
        return httpd_resp_send_500(r);
    }
    size_t got = 0;
    int timeouts = 0;
    while (got < r->content_len) {
        int k = httpd_req_recv(r, body + got, r->content_len - got);
        if (k == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (k <= 0) {
            free(body);
            free(n);
            return ESP_FAIL;
        }
        got += (size_t)k;
    }
    body[got] = '\0';
    *n = g_cfg;
    const char *error = parse_config(body, n);
    free(body);
    if (error) {
        free(n);
        return message(r, "400 Bad Request", "Invalid settings", error, 0);
    }
    g_cfg = *n;
    free(n);
    cfg_save();
    message(r, "200 OK", "Saved", "The hub is restarting with the new settings.", 12);
    restart_soon();
    return ESP_OK;
}

// ---- restart (station mode only) ----

static esp_err_t restart_post(httpd_req_t *r)
{
    if (!authorized(r) || !same_origin(r)) return ESP_OK;
    message(r, "200 OK", "Restarting", "The hub is restarting.", 12);
    restart_soon();
    return ESP_OK;
}

// ---- calibration of the passages (station mode only) ----

// Reads a short form into body. False if its size is unexpected or it cannot be read.
static bool read_form(httpd_req_t *r, char *body, size_t size)
{
    if (r->content_len == 0 || r->content_len >= size) return false;
    size_t got = 0;
    while (got < r->content_len) {
        int k = httpd_req_recv(r, body + got, r->content_len - got);
        if (k <= 0) return false;
        got += (size_t)k;
    }
    body[got] = '\0';
    return true;
}

static esp_err_t back_to_status(httpd_req_t *r)
{
    httpd_resp_set_status(r, "303 See Other");
    httpd_resp_set_hdr(r, "Location", "/");
    return httpd_resp_send(r, NULL, 0);
}

// Form fields: name, with slot to rename that pet (an empty name forgets it), or with chip
// (a number read from the flap) to add its pet.
static esp_err_t pet_post(httpd_req_t *r)
{
    if (!authorized(r) || !same_origin(r)) return ESP_OK;
    char body[192], slot_text[4] = "", chip[24] = "", name[FLAP_NAME_LEN] = "";
    bool too_long = false;
    if (!read_form(r, body, sizeof body)) return message(r, "400 Bad Request", "Invalid request", "Unexpected form.", 0);
    bool rename = form_get(body, "slot", slot_text, sizeof slot_text, &too_long);
    form_get(body, "chip", chip, sizeof chip, &too_long);
    bool named = form_get(body, "name", name, sizeof name, &too_long);
    trim_spaces(name);
    long slot = strtol(slot_text, NULL, 10);
    uint8_t number[FLAP_CHIP_LEN];
    bool ok = named && !too_long && !strchr(name, ',') &&
              (rename ? slot >= 1 && slot <= FLAP_MAX_PETS : name[0] && flap_parse_chip(chip, number));
    if (!ok)
        return message(r, "400 Bad Request", "Invalid pet", "A name without comma, 31 bytes at most, is required.", 0);
    if (rename) bridge_rename_pet((int)slot, name);
    else bridge_add_pet(number, name);
    return back_to_status(r);
}

// Form fields: action = "reset", or id with action = "out", "in", "not-out" (read inside, it
// did not go out) or "not-in" (read outside, it did not come in).
static esp_err_t passage_post(httpd_req_t *r)
{
    if (!authorized(r) || !same_origin(r)) return ESP_OK;
    char body[128];
    if (!read_form(r, body, sizeof body)) return message(r, "400 Bad Request", "Invalid request", "Unexpected form.", 0);
    char id_text[12] = "", action[8] = "";
    bool too_long = false;
    form_get(body, "id", id_text, sizeof id_text, &too_long);
    form_get(body, "action", action, sizeof action, &too_long);
    uint32_t id = strtoul(id_text, NULL, 10);
    static const struct { const char *action; flap_dir_t dir; } told[] = {
        { "out", FLAP_DIR_OUT }, { "in", FLAP_DIR_IN },
        { "not-out", FLAP_DIR_STAYED_IN }, { "not-in", FLAP_DIR_STAYED_OUT },
    };
    int dir = -1;
    for (size_t i = 0; i < sizeof told / sizeof told[0]; i++) {
        if (!strcmp(action, told[i].action)) dir = told[i].dir;
    }
    if (!too_long && !strcmp(action, "reset")) {
        bridge_reset_calibration();
    } else if (!too_long && id && dir >= 0) {
        bridge_label_passage(id, (flap_dir_t)dir);
    } else {
        return message(r, "400 Bad Request", "Invalid request", "Choose a direction.", 0);
    }
    return back_to_status(r);
}

// ---- pet positions (station mode only) ----

// Form field: inside or outside, the button pressed; its value is the pet slot.
static esp_err_t location_post(httpd_req_t *r)
{
    if (!authorized(r) || !same_origin(r)) return ESP_OK;
    char body[32], slot_text[4] = "";
    bool too_long = false;
    if (!read_form(r, body, sizeof body)) return message(r, "400 Bad Request", "Invalid request", "Unexpected form.", 0);
    int location = FLAP_LOC_INSIDE;
    if (!form_get(body, "inside", slot_text, sizeof slot_text, &too_long)) {
        location = FLAP_LOC_OUTSIDE;
        form_get(body, "outside", slot_text, sizeof slot_text, &too_long);
    }
    long slot = strtol(slot_text, NULL, 10);
    if (too_long || slot < 1 || slot > FLAP_MAX_PETS)
        return message(r, "400 Bad Request", "Invalid request", "Choose a pet and a position.", 0);
    bridge_set_pet_location((int)slot, location);
    return back_to_status(r);
}

// ---- commands to the flap (station mode only) ----

// Form fields: lock = a lock mode; chips = "read"; curfew_memory = "clear", to overwrite the
// curfew a flap using records keeps itself (for the Solve button of the listening page); time =
// "set"; remove = a slot, to remove the chip of its pet from the flap; pet = a slot, with
// access = an access name chosen in its list; or the curfew form: its times lock_at and
// unlock_at, with curfew = "on" or "off" when that button was pressed.
// The other curfew windows of the form, w1l, w1u, w2l, w2u, w3l and w3u (both empty = not used),
// as the text of flap_set_curfew_extra. False if the form has none, or they are not times.
static bool windows_of_form(const char *body, char *spec, size_t size, bool *too_long, bool *valid)
{
    char first[8];
    spec[0] = '\0';
    *valid = true;
    if (!form_get(body, "w1l", first, sizeof first, too_long)) return false;
    for (int i = 1; i <= FLAP_CURFEW_EXTRA; i++) {
        char key[4] = { 'w', (char)('0' + i), 'l', 0 }, lo[8] = "", hi[8] = "";
        form_get(body, key, lo, sizeof lo, too_long);
        key[2] = 'u';
        form_get(body, key, hi, sizeof hi, too_long);
        if (i > 1) strlcat(spec, ",", size);
        if (lo[0] || hi[0]) {
            strlcat(spec, lo, size);
            strlcat(spec, "-", size);
            strlcat(spec, hi, size);
        }
    }
    flap_cfg_t probe;
    *valid = !*too_long && flap_parse_curfew_extra(spec, &probe);
    return true;
}

static esp_err_t command_post(httpd_req_t *r)
{
    if (!authorized(r) || !same_origin(r)) return ESP_OK;
    char body[160], value[16] = "", unlock_at[8] = "";
    bool too_long = false, ok = false;
    if (!read_form(r, body, sizeof body)) return message(r, "400 Bad Request", "Invalid request", "Unexpected form.", 0);
    if (form_get(body, "lock", value, sizeof value, &too_long)) {
        int mode = flap_lock_from_name(value);
        if ((ok = mode >= 0)) bridge_set_lock(mode);
    } else if (form_get(body, "chips", value, sizeof value, &too_long)) {
        if ((ok = !strcmp(value, "read"))) bridge_read_chips();
    } else if (form_get(body, "curfew_memory", value, sizeof value, &too_long)) {
        if ((ok = !strcmp(value, "clear"))) bridge_clear_curfew_memory();
    } else if (form_get(body, "time", value, sizeof value, &too_long)) {
        char offset_text[8] = "";
        form_get(body, "offset", offset_text, sizeof offset_text, &too_long);
        long offset = strtol(offset_text, NULL, 10);
        if ((ok = !too_long && !strcmp(value, "set") && offset >= -720 && offset <= 720)) bridge_set_time((int)offset);
    } else if (form_get(body, "state", value, sizeof value, &too_long)) {
        // a test, with no button: the type to ask the flap for, two hexadecimal digits
        char *end;
        long type = strtol(value, &end, 16);
        if ((ok = !too_long && *end == 0 && value[0] && type > 0 && type <= 0xff)) bridge_request_state((int)type);
    } else if (form_get(body, "remove", value, sizeof value, &too_long)) {
        long slot = strtol(value, NULL, 10);
        if ((ok = !too_long && slot >= 1 && slot <= FLAP_MAX_PETS)) bridge_remove_chip((int)slot);
    } else if (form_get(body, "lock_at", value, sizeof value, &too_long)) {
        uint16_t lo, hi;
        form_get(body, "unlock_at", unlock_at, sizeof unlock_at, &too_long);
        // no first window: both empty, for a flap using records (the hub refuses it for another)
        if (!value[0] && !unlock_at[0]) lo = hi = 0;
        else if (!flap_parse_hhmm(value, &lo) || !flap_parse_hhmm(unlock_at, &hi))
            return message(r, "400 Bad Request", "Invalid request", "Curfew times must be HH:MM.", 0);
        // the other windows come with the times, from the same table
        char spec[40];
        bool windows_valid;
        bool windows = windows_of_form(body, spec, sizeof spec, &too_long, &windows_valid);
        if (!windows_valid)
            return message(r, "400 Bad Request", "Invalid request", "Curfew windows must be HH:MM to HH:MM.", 0);
        bool pressed = form_get(body, "curfew", value, sizeof value, &too_long);
        bool on = pressed && !strcmp(value, "on");
        if ((ok = !pressed || on || !strcmp(value, "off"))) {
            // saving the times, or turning the curfew on, also writes them into the flap
            if (windows) bridge_set_curfew_extra(spec);
            bridge_set_curfew_times(lo, hi, !pressed || on);
            if (pressed) bridge_set_curfew(on);
        }
    } else if (form_get(body, "curfew", value, sizeof value, &too_long)) {
        // the button alone, the table of times being hidden: the times kept are used
        bool on = !strcmp(value, "on");
        if ((ok = on || !strcmp(value, "off"))) bridge_set_curfew(on);
    } else {
        char choice[12] = "";
        if (form_get(body, "pet", value, sizeof value, &too_long) &&
            form_get(body, "access", choice, sizeof choice, &too_long)) {
            long slot = strtol(value, NULL, 10);
            int access = flap_access_from_name(choice);
            ok = !too_long && access >= 0 && slot >= 1 && slot <= FLAP_MAX_PETS;
            if (ok) bridge_set_pet_access((int)slot, access);
        }
    }
    if (!ok || too_long) return message(r, "400 Bad Request", "Invalid request", "Unknown command.", 0);
    return back_to_status(r);
}

// ---- listening mode (station mode only) ----

// Form fields: action = "on" or "off" (listening); filter = an address, or "all" to show every hub in
// the log; use = an address to take as that of this hub, or "default" for the one of the chip.
static esp_err_t listen_post(httpd_req_t *r)
{
    if (!authorized(r) || !same_origin(r)) return ESP_OK;
    char body[96], action[8] = "", value[24] = "";
    bool too_long = false;
    if (!read_form(r, body, sizeof body)) return message(r, "400 Bad Request", "Invalid request", "Unexpected form.", 0);
    uint8_t a[8];
    if (form_get(body, "filter", value, sizeof value, &too_long)) {
        if (!strcmp(value, "all")) hub_set_listen_filter(NULL);
        else if (!too_long && parse_eui64(value, a)) hub_set_listen_filter(a);
        else return message(r, "400 Bad Request", "Invalid request", "Choose a hub of the list.", 0);
    } else if (form_get(body, "use", value, sizeof value, &too_long)) {
        if (!strcmp(value, "default")) hub_default_address(a);
        else if (too_long || !parse_eui64(value, a)) return message(r, "400 Bad Request", "Invalid request", "The address must be 16 hex digits.", 0);
        hub_set_address(a);
    } else if (form_get(body, "capture", value, sizeof value, &too_long)) {
        if (!strcmp(value, "arm")) hub_capture_arm();
        else if (!strcmp(value, "clear")) hub_capture_clear();
        else if (!strcmp(value, "solve")) bridge_solve_further();
        else return message(r, "400 Bad Request", "Invalid request", "Choose arm, clear or solve.", 0);
    } else {
        form_get(body, "action", action, sizeof action, &too_long);
        if (strcmp(action, "on") && strcmp(action, "off"))
            return message(r, "400 Bad Request", "Invalid request", "Choose on or off.", 0);
        hub_set_listening(!strcmp(action, "on"));
    }
    return back_to_status(r);
}

// ---- captive portal (access point mode only) ----

// Phones check for Internet access by fetching known URLs, which the captive DNS leads here:
// redirecting them makes the phone open the configuration page.
static esp_err_t portal_redirect(httpd_req_t *r, httpd_err_code_t error)
{
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", AP_URL);
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, "Redirecting to the setup page");    // iOS ignores an empty response
}

static void start_server(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 16;    // the handlers beyond that number are not registered
    // leave sockets (CONFIG_LWIP_MAX_SOCKETS) for the captive DNS and OTA
    if (s_ap_mode) cfg.max_open_sockets = 4;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "cannot start the HTTP server");
        return;
    }
    const httpd_uri_t common[] = {
        { .uri = "/",       .method = HTTP_GET,  .handler = root_get },
        { .uri = "/config", .method = HTTP_GET,  .handler = config_get },
        { .uri = "/config", .method = HTTP_POST, .handler = config_post },
        { .uri = "/style.css", .method = HTTP_GET, .handler = style_get },
        { .uri = "/app.js", .method = HTTP_GET, .handler = script_get },
    };
    const httpd_uri_t station[] = {
        { .uri = "/api/status", .method = HTTP_GET,  .handler = status_get },
        { .uri = "/api/log",    .method = HTTP_GET,  .handler = log_get },
        { .uri = "/restart",    .method = HTTP_POST, .handler = restart_post },
        { .uri = "/passage",    .method = HTTP_POST, .handler = passage_post },
        { .uri = "/pets",       .method = HTTP_POST, .handler = pet_post },
        { .uri = "/location",   .method = HTTP_POST, .handler = location_post },
        { .uri = "/listen",     .method = HTTP_POST, .handler = listen_post },
        { .uri = "/log/clear",  .method = HTTP_POST, .handler = log_clear_post },
        { .uri = "/command",    .method = HTTP_POST, .handler = command_post },
        { .uri = "/update",     .method = HTTP_POST, .handler = update_post },
    };
    for (size_t i = 0; i < sizeof common / sizeof common[0]; i++) httpd_register_uri_handler(server, &common[i]);
    if (s_ap_mode) {
        httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, portal_redirect);
    } else {
        for (size_t i = 0; i < sizeof station / sizeof station[0]; i++) httpd_register_uri_handler(server, &station[i]);
    }
}

void web_start(void)
{
    start_server();
}

void web_setup_portal(int timeout_sec)
{
    ESP_LOGW(TAG, "Starting SoftAP '" HUB_AP_SSID "' on " AP_URL " (timeout=%ds)", timeout_sec);
    s_ap_mode = true;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *netif = esp_netif_create_default_wifi_ap();
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    wifi_config_t ap = { 0 };
    strcpy((char *)ap.ap.ssid, HUB_AP_SSID);
    ap.ap.ssid_len = strlen(HUB_AP_SSID);
    ap.ap.channel = 6;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    start_server();
    // the DHCP server already announces the hub as the DNS server (CONFIG_LWIP_DHCPS_ADD_DNS)
    esp_netif_ip_info_t ip;
    ESP_ERROR_CHECK(esp_netif_get_ip_info(netif, &ip));
    captive_dns_start(ip.ip.addr);
    ota_start();

    int64_t deadline = timeout_sec > 0 ? esp_timer_get_time() + (int64_t)timeout_sec * 1000000LL : 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (deadline > 0 && esp_timer_get_time() >= deadline) {
            ESP_LOGW(TAG, "Setup portal fallback timeout reached — rebooting to retry Wi-Fi");
            esp_restart();
        }
    }
}
