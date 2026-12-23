// SureFlap Local Hub for ESP32-C5 (ESP-IDF v5.5+)
//
// Universal, NVS-configurable IEEE 802.15.4 / MiWi coordinator for SureFlap Microchip
// Pet Door / Cat Flap Connect on Channel 15 (PAN 0x3421).
//
// This file is the radio side. The protocol is decoded on board (flap.c) and published
// directly to MQTT / Home Assistant (bridge.c); settings are on the web interface
// (web_ui.c) and firmware updates use the ArduinoOTA protocol (ota.c).
//
// First boot (empty NVS):
//   Starts open Wi-Fi AP "SureFlap-hub" -> http://192.168.4.1/ to configure
//   Wi-Fi, MQTT and time zone (persisted in NVS across OTAs).

#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "esp_ieee802154.h"
#include "esp_coexist.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_task_wdt.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"

#include "bridge.h"
#include "debug_log.h"
#include "hub.h"
#include "hub_config.h"
#include <time.h>

#include "capture.h"
#include "listen.h"
#include "ota.h"
#include "status_led.h"
#include "web_ui.h"

#define HUB_PAN     0x3421
#define HUB_CHANNEL 15
// the flap misses a reply sent at once: it did not associate with 0 ms, it did with 3 ms
#define TX_DELAY_US 3000
// from the 0x09 which keeps the flap awake to the command, inside its ~200 ms window
#define COMMAND_DELAY_MS 15
// the flap checks in every 5 s: heard again after this long, it has connected anew
#define RECONNECT_US 120000000LL

static const char *TAG = "sureflap_hub";

typedef struct {
    uint8_t len;
    int8_t rssi;
    uint8_t d[127];
} rxf_t;

static QueueHandle_t q;
static volatile uint32_t dropped, total;
static volatile bool wifi_up = false;
static int fails;
static RTC_NOINIT_ATTR volatile uint8_t fail5, fail5_magic;    // boots without Wi-Fi
static RTC_NOINIT_ATTR volatile uint8_t crumb[4];
static uint8_t prev_crumb[4];
static RTC_NOINIT_ATTR volatile uint8_t disc_last, disc_cnt;
static uint8_t prev_disc[2];

static uint8_t hub_mac[8] = { 0x80, 0x1f, 0x12, 0xff, 0xfe, 0x00, 0x01, 0x02 };
static volatile bool r154_started;
// Listening mode: the flap talks to another hub. Nothing is sent, not even the radio
// acknowledgements (promiscuous mode), and the frames of both are logged like our own.
static volatile bool listening;
static listen_t heard;
static portMUX_TYPE heard_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t listen_filter[8];     // the hub the log follows, while has_filter
static volatile bool has_filter;
static capture_t capture;            // guarded by heard_mux, like the rest of listening mode
static uint8_t capture_session[2];   // session of the last report heard, while listening
static bool capture_session_valid;   // guarded by heard_mux

// Active listening (hub_arm_inject): a short window during which the flap's own check-in, which
// every hub shares, is answered like outside listening mode, if something was queued meanwhile.
#define INJECT_WINDOW_US (20 * 1000000LL)
static volatile int64_t inject_until_us;

void hub_arm_inject(void)
{
    inject_until_us = esp_timer_get_time() + INJECT_WINDOW_US;
}

static bool inject_active(void)
{
    int64_t until = inject_until_us;
    return until != 0 && esp_timer_get_time() < until;
}

static volatile bool dev_online;
static volatile int64_t last_beacon_us;

static volatile uint32_t tx_ok, tx_fail;
static volatile int64_t tx_start_us;
static volatile int32_t tx_us;    // from the last transmit request to its completion
static volatile int8_t last_rssi;
static uint8_t hub_seq, hub_txseq, dev_ctr;

// Per-session XOR keystream of the register frames.
// Set by the embedded bridge (flap.c) once verified.
static portMUX_TYPE cmd_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t sess_hdr[2] = { 0x00, 0x00 };
static uint8_t sess_k[12]  = { 0 };
static uint8_t sess_chk12  = 0x00;
static bool sess_valid = false;

// Outbound command queue (delivered on the flap's next 0x08 check-in after 0x09 stay-awake)
static uint8_t cmd_buf[64];
static int cmd_len = 0;
static int cmd_retries = 0;
static bool cmd_waiting_ack = false;
// a command of record.h: sent as the reply to the check-in itself, as an official hub does
static bool cmd_direct = false;
// reading the flap: gives way to any other command, and its progress is not reported
static bool cmd_background = false;

static void log_scan(void)
{
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n > 20) n = 20;
    static wifi_ap_record_t r[20];
    esp_wifi_scan_get_ap_records(&n, r);
    ESP_LOGW(TAG, "scan: %d APs", n);
    for (int i = 0; i < n; i++) {
        ESP_LOGW(TAG, "  ap '%s' ch=%d rssi=%d auth=%d", r[i].ssid, r[i].primary, r[i].rssi, r[i].authmode);
    }
}

void IRAM_ATTR esp_ieee802154_receive_done(uint8_t *frame, esp_ieee802154_frame_info_t *info)
{
    rxf_t f;
    f.len = frame[0] > 127 ? 127 : frame[0];
    f.rssi = info->rssi;
    memcpy(f.d, frame + 1, f.len);
    esp_ieee802154_receive_handle_done(frame);
    BaseType_t hp = pdFALSE;
    if (xQueueSendFromISR(q, &f, &hp) != pdTRUE) dropped++;
    total++;
    if (hp) portYIELD_FROM_ISR();
}

void IRAM_ATTR esp_ieee802154_transmit_done(const uint8_t *frame, const uint8_t *ack, esp_ieee802154_frame_info_t *ack_info)
{
    tx_ok++;
    tx_us = (int32_t)(esp_timer_get_time() - tx_start_us);
    if (ack) esp_ieee802154_receive_handle_done((uint8_t *)ack);
}

void IRAM_ATTR esp_ieee802154_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error)
{
    tx_fail++;
}

static void start_154(void)
{
    if (r154_started) return;
    r154_started = true;
    // Wi-Fi and 802.15.4 share the only radio: without arbitration, Wi-Fi misses most packets
    ESP_ERROR_CHECK(esp_coex_wifi_i154_enable());
    ESP_ERROR_CHECK(esp_ieee802154_enable());
    // set before the first reception: a listening hub must not even acknowledge a frame
    ESP_ERROR_CHECK(esp_ieee802154_set_promiscuous(listening));
    ESP_ERROR_CHECK(esp_ieee802154_set_panid(HUB_PAN));
    ESP_ERROR_CHECK(esp_ieee802154_set_extended_address(hub_mac));
    ESP_ERROR_CHECK(esp_ieee802154_set_coordinator(true));
    ESP_ERROR_CHECK(esp_ieee802154_set_short_address(0xfffe));
    ESP_ERROR_CHECK(esp_ieee802154_set_rx_when_idle(true));
    esp_ieee802154_set_channel(HUB_CHANNEL);
    esp_ieee802154_receive();
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
    ESP_LOGW(TAG, "802.15.4 started on ch %u PAN 0x%04x", HUB_CHANNEL, HUB_PAN);
    char t[48];
    snprintf(t, sizeof t, "802.15.4 on ch %u PAN 0x%04x", HUB_CHANNEL, HUB_PAN);
    hub_log_str("started ", t);
    if (listening) hub_log_str("listen ", "on: nothing is sent");
}

bool hub_listening(void)
{
    return listening;
}

int hub_heard(listen_peer_t *out, int max)
{
    taskENTER_CRITICAL(&heard_mux);
    int n = heard.count < max ? heard.count : max;
    memcpy(out, heard.peer, (size_t)n * sizeof *out);
    taskEXIT_CRITICAL(&heard_mux);
    return n;
}

void hub_capture_arm(void)
{
    taskENTER_CRITICAL(&heard_mux);
    capture_arm(&capture);
    taskEXIT_CRITICAL(&heard_mux);
}

void hub_capture_clear(void)
{
    taskENTER_CRITICAL(&heard_mux);
    capture_clear(&capture);
    taskEXIT_CRITICAL(&heard_mux);
}

int hub_capture(capture_frame_t *out, int max, bool *armed)
{
    taskENTER_CRITICAL(&heard_mux);
    int n = capture.count < max ? capture.count : max;
    memcpy(out, capture.frames, (size_t)n * sizeof *out);
    *armed = capture.armed;
    taskEXIT_CRITICAL(&heard_mux);
    return n;
}

bool hub_get_listen_filter(uint8_t out[8])
{
    taskENTER_CRITICAL(&heard_mux);
    bool on = has_filter;
    if (on) memcpy(out, listen_filter, 8);
    taskEXIT_CRITICAL(&heard_mux);
    return on;
}

void hub_set_listen_filter(const uint8_t addr[8])
{
    taskENTER_CRITICAL(&heard_mux);
    has_filter = addr != NULL;
    if (addr) memcpy(listen_filter, addr, 8);
    taskEXIT_CRITICAL(&heard_mux);
    if (addr) {
        char t[24];
        snprintf(t, sizeof t, "%02x%02x%02x%02x%02x%02x%02x%02x", addr[0], addr[1], addr[2], addr[3], addr[4], addr[5], addr[6], addr[7]);
        hub_log_str("listen ", t);
    }
}

void hub_get_address(uint8_t out[8])
{
    memcpy(out, hub_mac, 8);
}

void hub_default_address(uint8_t out[8])
{
    cfg_default_address(out);
}

void hub_set_address(const uint8_t addr[8])
{
    memcpy(hub_mac, addr, 8);
    memcpy(g_cfg.hub_mac, addr, 8);
    if (r154_started) esp_ieee802154_set_extended_address(hub_mac);
    cfg_save();
    char t[24];
    snprintf(t, sizeof t, "%02x%02x%02x%02x%02x%02x%02x%02x", addr[0], addr[1], addr[2], addr[3], addr[4], addr[5], addr[6], addr[7]);
    hub_log_str("address ", t);
}

void hub_set_listening(bool on)
{
    if (on == listening) return;
    if (on) {
        taskENTER_CRITICAL(&heard_mux);
        memset(&heard, 0, sizeof heard);
        has_filter = false;
        // armed from the start: a lost session (listen_frame) rearms it again on its own
        capture_arm(&capture);
        capture_session_valid = false;
        taskEXIT_CRITICAL(&heard_mux);
    }
    listening = on;         // first: nothing may be sent from now on
    taskENTER_CRITICAL(&cmd_mux);
    cmd_retries = 0;
    cmd_waiting_ack = false;
    taskEXIT_CRITICAL(&cmd_mux);
    dev_online = false;     // the flap may have joined the other hub meanwhile
    last_beacon_us = 0;     // its next check-in counts as a new connection
    if (r154_started) {     // otherwise start_154 applies it
        esp_ieee802154_set_promiscuous(on);
        esp_ieee802154_receive();
    }
    g_cfg.listen = on;      // kept across restarts
    cfg_save();
    hub_log_str("listen ", on ? "on: nothing is sent" : "off: answering the flap");
}

void hub_get_radio(hub_radio_t *out)
{
    *out = (hub_radio_t){
        .started = r154_started,
        .channel = HUB_CHANNEL,
        .last_rssi = last_rssi,
        .frames = total,
        .dropped = dropped,
        .tx_done = tx_ok,
        .tx_failed = tx_fail,
        .last_tx_us = tx_us,
    };
}

static void wifi_ev(void *a, esp_event_base_t b, int32_t id, void *d)
{
    if (b == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_set_band_mode(WIFI_BAND_MODE_5G_ONLY);
        esp_wifi_connect();
    } else if (b == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = d;
        wifi_up = false;
        disc_last = e->reason;
        if (disc_cnt < 255) disc_cnt++;
        ESP_LOGW(TAG, "wifi down reason=%d fails=%d", e->reason, fails);
        ++fails;
        if (fails % 3 == 1) esp_wifi_scan_start(NULL, false);
        else esp_wifi_connect();
    } else if (b == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        log_scan();
        esp_wifi_connect();
    } else if (b == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        wifi_up = true;
        ip_event_got_ip_t *e = d;
        ESP_LOGW(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
    }
}

static void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(sta, HUB_HOSTNAME);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    if (esp_wifi_set_country_code(g_cfg.country, true) != ESP_OK) {
        ESP_LOGW(TAG, "Invalid Wi-Fi country '%s', falling back to GB", g_cfg.country);
        esp_wifi_set_country_code("GB", true);
    }
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_ev, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_ev, NULL));
    wifi_config_t wc = { 0 };
    strncpy((char *)wc.sta.ssid, g_cfg.wifi5_ssid, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, g_cfg.wifi5_pass, sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = wc.sta.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    // modem sleep leaves the radio shared with 802.15.4 to it
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static void hub_log(const char *ev, const uint8_t *p, int n)
{
    char hex[DEBUG_LOG_TEXT] = "";
    for (int i = 0, k = 0; i < n && k < (int)sizeof hex - 2; i++) k += snprintf(hex + k, sizeof hex - k, "%02x", p[i]);
    debug_log_add(ev, hex);
}

// Feeds a capture armed on the listening page (capture.h) from this hub's own commands too, not
// only from one heard while listening: a command of ours reaching further than the command key
// (a curfew, say) needs the same three frames captured whole to solve its deep key.
static void capture_note(const char *tag, const uint8_t *b, size_t n)
{
    taskENTER_CRITICAL(&heard_mux);
    capture_add(&capture, tag, b, n, (int64_t)time(NULL));
    taskEXIT_CRITICAL(&heard_mux);
}

void hub_log_str(const char *ev, const char *t)
{
    debug_log_add(ev, t);
}

// A frame from another session means the flap re-paired: the current key is obsolete.
static void check_session(const uint8_t *p, int n)
{
    if (n < 12 || p[0] != 0x01) return;
    taskENTER_CRITICAL(&cmd_mux);
    if (sess_valid && (p[2] != sess_hdr[0] || p[3] != sess_hdr[1])) sess_valid = false;
    taskEXIT_CRITICAL(&cmd_mux);
}

void hub_set_key(const uint8_t hdr[2], const uint8_t k4_11[8], uint8_t chk12)
{
    taskENTER_CRITICAL(&cmd_mux);
    sess_hdr[0] = hdr[0];
    sess_hdr[1] = hdr[1];
    memcpy(sess_k + 4, k4_11, 8);
    sess_chk12 = chk12;
    sess_valid = true;
    taskEXIT_CRITICAL(&cmd_mux);
}

void hub_clear_key(void)
{
    taskENTER_CRITICAL(&cmd_mux);
    sess_valid = false;
    cmd_retries = 0;
    cmd_waiting_ack = false;
    taskEXIT_CRITICAL(&cmd_mux);
}

static bool queue_writereg1(uint16_t reg, uint8_t val)
{
    uint8_t pkt[12];
    taskENTER_CRITICAL(&cmd_mux);
    if (!sess_valid || listening) {
        taskEXIT_CRITICAL(&cmd_mux);
        return false;
    }
    pkt[0]  = 0x01;
    pkt[1]  = 0x00;                       // stamped with hub_txseq++ at TX time
    pkt[2]  = sess_hdr[0];
    pkt[3]  = sess_hdr[1];
    pkt[4]  = 10 ^ sess_k[4];             // len - 2 = 10
    pkt[5]  = 0x02 ^ sess_k[5];           // opcode: write register
    pkt[6]  = (uint8_t)(reg >> 8) ^ sess_k[6];
    pkt[7]  = (uint8_t)(reg & 0xff) ^ sess_k[7];
    pkt[8]  = 0x00 ^ sess_k[8];
    pkt[9]  = 0x01 ^ sess_k[9];           // rlen = 1
    pkt[10] = val ^ sess_k[10];
    uint8_t x = sess_chk12;
    for (int i = 4; i <= 10; i++) x ^= pkt[i];
    pkt[11] = x;                          // preserves XOR(pkt[4..11]) == sess_chk12
    memcpy(cmd_buf, pkt, 12);
    cmd_len = 12;
    cmd_retries = 3;
    cmd_waiting_ack = false;
    cmd_direct = false;
    cmd_background = false;
    taskEXIT_CRITICAL(&cmd_mux);
    hub_log("cmd-queued ", pkt, 12);
    return true;
}

bool hub_queue_lock(uint8_t mode)
{
    return queue_writereg1(36, mode);
}

bool hub_queue_write(uint16_t reg, uint8_t value)
{
    taskENTER_CRITICAL(&cmd_mux);
    bool busy = cmd_retries > 0;
    taskEXIT_CRITICAL(&cmd_mux);
    return !busy && queue_writereg1(reg, value);
}

// Queues a frame sent as it is, at up to `sends` check-ins until the flap acknowledges it.
static bool queue_frame(const uint8_t *frame, size_t n, bool background, int sends)
{
    if (n > sizeof cmd_buf) return false;
    taskENTER_CRITICAL(&cmd_mux);
    bool free = (!listening || inject_active()) && (cmd_retries == 0 || cmd_background);
    if (free) {
        memcpy(cmd_buf, frame, n);
        cmd_len = (int)n;
        cmd_retries = sends;
        cmd_waiting_ack = false;
        cmd_direct = true;
        cmd_background = background;
    }
    taskEXIT_CRITICAL(&cmd_mux);
    if (free) hub_log("cmd-queued ", frame, (int)n);
    return free;
}

bool hub_queue_record(const uint8_t *frame, size_t n, bool background)
{
    return queue_frame(frame, n, background, 3);
}

bool hub_queue_probe(const uint8_t *frame, size_t n)
{
    return queue_frame(frame, n, true, 1);
}

static void hub_tx(uint8_t type, bool ack, const uint8_t *dst, const uint8_t *pl, int n)
{
    if (listening && !inject_active()) return;
    static uint8_t txb[4][128];
    static unsigned txi;
    uint8_t *f = txb[txi++ & 3];
    int i = 1;
    uint16_t fcf = type | (1 << 14) | (1 << 15);
    if (dst) fcf |= (1 << 6) | (ack ? 1 << 5 : 0) | (3 << 10);
    f[i++] = fcf & 0xff;
    f[i++] = fcf >> 8;
    f[i++] = hub_seq++;
    f[i++] = HUB_PAN & 0xff;
    f[i++] = HUB_PAN >> 8;
    if (dst) { memcpy(f + i, dst, 8); i += 8; }
    memcpy(f + i, hub_mac, 8);
    i += 8;
    memcpy(f + i, pl, n);
    i += n;
    f[0] = i - 1 + 2; // PHR includes 2-byte hardware FCS
    esp_rom_delay_us(TX_DELAY_US);    // the flap is not listening yet just after its own frame
    crumb[0] = 20;
    tx_start_us = esp_timer_get_time();
    esp_ieee802154_transmit(f, false);
    crumb[0] = 21;
}

// Answer to a periodic check-in: 0x09 stay awake, 0x0a go back to sleep.
static void reply_checkin(const uint8_t *dst, uint8_t type)
{
    uint8_t out[3] = { type, hub_txseq++, dev_ctr };
    hub_tx(1, false, dst, out, 3);
}

static void hub_handle(const rxf_t *r)
{
    last_rssi = r->rssi;
    const uint8_t *d = r->d;
    int len = r->len - 2; // strip FCS
    if (len < 4) return;
    uint16_t fcf = d[0] | (d[1] << 8);
    int dam = (fcf >> 10) & 3, sam = (fcf >> 14) & 3, panc = (fcf >> 6) & 1;
    int o = 3;
    if (dam) o += 2 + (dam == 2 ? 2 : 8);
    if (!sam) return;
    if (!panc) o += 2;
    if (sam != 3 || o + 8 > len) return;
    const uint8_t *src = d + o;
    o += 8;
    const uint8_t *p = d + o;
    int n = len - o;
    if (n < 1) return;

    uint8_t out[8];
    if (p[0] == 0x07) { // Beacon Request -> Coordinator Beacon
        dev_online = false;
        uint8_t b[7] = { 0xff, 0x4f, 0x00, 0x00, 0x7e, 0x02, 0x00 };
        if (n > 1 && p[1] == 0x0f) b[5] = 0x01;
        else if (n > 1 && p[1] == 0x2f) b[5] = 0x02;
        hub_tx(0, false, NULL, b, 7);
        hub_log("beaconreq ", p, n);
    } else if (p[0] == 0x01 && !dev_online && (fcf & 7) == 3) { // Association Request
        // association response: short address given to the flap, then status
        uint8_t a[4] = { 0x02, 0x01, 0x00, 0x00 };
        hub_tx(3, true, src, a, 4);
        hub_log("assoc ", p, n);
    } else if (p[0] == 0x13 && n > 1) { // Session Start -> Online
        dev_online = true;
        dev_ctr = p[1];
        out[0] = 0x14;
        out[1] = hub_txseq++;
        out[2] = p[1];
        out[3] = 0;
        hub_tx(1, true, src, out, 4);
        hub_log("start ", p, n);
    } else if (p[0] == 0x08 && n > 2) { // 5.56 s Periodic Online Beacon
        int64_t previous = last_beacon_us;
        last_beacon_us = esp_timer_get_time();
        if (!previous || last_beacon_us - previous > RECONNECT_US) bridge_on_connect();
        bridge_on_checkin(p, n);
        dev_online = true;
        uint8_t txpkt[64];
        int txlen = 0;
        bool direct = false, background = false;
        taskENTER_CRITICAL(&cmd_mux);
        if (cmd_retries > 0 && cmd_len > 0) {
            txlen = cmd_len;
            memcpy(txpkt, cmd_buf, txlen);
            direct = cmd_direct;
            background = cmd_background;
            cmd_retries--;
            cmd_waiting_ack = true;
        }
        taskEXIT_CRITICAL(&cmd_mux);

        if (txlen > 0 && direct) {
            // the flap's acknowledgement is then answered with 0x0a, as after any command
            txpkt[1] = hub_txseq++;
            hub_tx(1, true, src, txpkt, txlen);
            hub_log("online ", p, n);
            hub_log("txcmd ", txpkt, txlen);
            capture_note("txcmd ", txpkt, (size_t)txlen);
            if (!background) bridge_on_tx(false);
        } else if (txlen > 0) {
            // Tell flap to stay awake (0x09), wait inside its ~200 ms RX window, then transmit
            reply_checkin(src, 0x09);
            hub_log("online ", p, n);
            vTaskDelay(pdMS_TO_TICKS(COMMAND_DELAY_MS));
            txpkt[1] = hub_txseq++;
            hub_tx(1, true, src, txpkt, txlen);
            hub_log("txcmd ", txpkt, txlen);
            capture_note("txcmd ", txpkt, (size_t)txlen);
            bridge_on_tx(false);
        } else {
            reply_checkin(src, (p[2] & 1) ? 0x09 : 0x0a);
            hub_log("online ", p, n);
        }
    } else if (p[0] == 0x01 && dev_online && n > 2) { // Flap Data Frame
        dev_ctr = p[1];
        out[0] = 0x02;
        out[1] = hub_txseq++;
        out[2] = p[1];
        // the official hub sends 0xff here, but copying its replies made the flap repeat
        // the same report forever
        out[3] = 0;
        hub_tx(1, false, src, out, 4);
        hub_log("data ", p, n);
        capture_note("data ", p, (size_t)n);
        check_session(p, n);
        bridge_on_frame(p, n);
    } else if (p[0] == 0x02 && n > 2) { // Flap MiWi ACK
        dev_online = true;
        bool was_waiting = false, background = false;
        taskENTER_CRITICAL(&cmd_mux);
        if (cmd_waiting_ack) {
            was_waiting = true;
            background = cmd_background;
            cmd_waiting_ack = false;
            cmd_retries = 0;
        }
        taskEXIT_CRITICAL(&cmd_mux);
        out[0] = was_waiting ? 0x0a : ((p[2] & 1) ? 0x09 : 0x0a);
        out[1] = hub_txseq++;
        out[2] = dev_ctr;
        out[3] = 0;
        hub_tx(1, false, src, out, 4);
        hub_log(was_waiting ? "txcmd-ack " : "ack ", p, n);
        if (was_waiting && !background) bridge_on_tx(true);
        else if (was_waiting) bridge_on_background_ack();
    } else if (p[0] == 0x0a && n > 1) {
        dev_ctr = p[1];
        hub_log("resync ", p, n);
    } else {
        hub_log("unknown ", p, n);
    }
}

// A frame heard in listening mode: logged like those of this hub, and the reports of the
// flap are decoded as usual.
static void listen_frame(const rxf_t *r)
{
    int len = r->len - 2;    // strip FCS
    if (len < 3) return;
    taskENTER_CRITICAL(&heard_mux);
    listen_frame_t f = listen_parse(&heard, r->d, (size_t)len, HUB_PAN, (int64_t)time(NULL));
    bool shown = !has_filter || listen_involves(&f, listen_filter);
    taskEXIT_CRITICAL(&heard_mux);
    if (f.from == LISTEN_IGNORED) return;
    last_rssi = r->rssi;
    // the table of the status page offers its addresses: this tells when a new hub is heard
    if (f.new_hub && shown) hub_log("listen-hub ", f.src, 8);
    if (shown) hub_log(f.tag, f.payload, (int)f.len);
    taskENTER_CRITICAL(&heard_mux);
    // the flap's own reports carry the session unmodified: losing it (a new one, or the first
    // seen since listening started) means whatever the capture already holds is of a session
    // now gone, so it is armed again right away instead of waiting for the next manual arm
    if (f.report && f.len >= 4 &&
        (!capture_session_valid || f.payload[2] != capture_session[0] || f.payload[3] != capture_session[1])) {
        capture_session_valid = true;
        capture_session[0] = f.payload[2];
        capture_session[1] = f.payload[3];
        capture_arm(&capture);
    }
    capture_add(&capture, f.tag, f.payload, f.len, (int64_t)time(NULL));
    taskEXIT_CRITICAL(&heard_mux);
    // its commands teach how to send them: see record.h
    if (!strcmp(f.tag, "txcmd ")) {
        bridge_on_hub_frame(f.payload, (int)f.len);
        // a command just heard may be the acknowledgement completing a capture: try at once
        // rather than waiting for a manual Solve
        bridge_solve_further();
    }
    if (f.report) {
        check_session(f.payload, (int)f.len);
        bridge_on_frame(f.payload, (int)f.len);
    }
    // hub_arm_inject: the flap's own check-in is shared by every hub, so answering this one
    // with whatever is queued does not take it over -- unlike leaving listening mode, which
    // answers every one of them until a command is queued, racing the other hub meanwhile
    if (inject_active() && f.from == LISTEN_FLAP && f.payload[0] == 0x08 && f.len > 2) {
        uint8_t txpkt[64];
        int txlen = 0;
        bool background = false;
        taskENTER_CRITICAL(&cmd_mux);
        if (cmd_retries > 0 && cmd_len > 0) {
            txlen = cmd_len;
            memcpy(txpkt, cmd_buf, txlen);
            background = cmd_background;
            cmd_retries = 0;       // one answer per arming: no automatic retry while listening
            cmd_waiting_ack = false;
        }
        taskEXIT_CRITICAL(&cmd_mux);
        if (txlen > 0) {
            txpkt[1] = hub_txseq++;
            hub_tx(1, true, f.src, txpkt, txlen);
            hub_log("txcmd ", txpkt, txlen);
            capture_note("txcmd ", txpkt, (size_t)txlen);
            if (!background) bridge_on_tx(false);
            inject_until_us = 0;    // sent: done, back to purely listening
        }
    }
}

static volatile uint32_t hb;    // rounds of the frame task, watched by wd_task

static void frame_task(void *a)
{
    rxf_t f;
    for (;;) {
        crumb[0] = 1;
        hb++;
        if (xQueueReceive(q, &f, pdMS_TO_TICKS(10000)) != pdTRUE) continue;
        crumb[0] = 2;
        if (listening) listen_frame(&f);
        else hub_handle(&f);
        crumb[0] = 3;
    }
}

// The flap checks in about every 5 s: it is lost after several silent periods.
static led_state_t link_state(void)
{
    if (!wifi_up) return LED_NO_WIFI;
    if (listening) return LED_LISTENING;
    int64_t last = last_beacon_us;
    if (!last || esp_timer_get_time() - last >= 20000000) return LED_SEARCHING;
    // connected: the colour then follows the pets, purple as long as one is outside
    int inside, outside;
    bridge_pet_locations(&inside, &outside);
    return outside ? LED_PETS_OUT : inside ? LED_PETS_IN : LED_FLAP;
}

static void wd_task(void *a)
{
    int down = 0, told = 0;
    esp_task_wdt_add(NULL);
    for (;;) {
        esp_task_wdt_reset();
        crumb[2] = 1;
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (wifi_up && !told) {
            told = 1;
            uint8_t r = (uint8_t)esp_reset_reason();
            hub_log("boot-reset-reason ", &r, 1);
            hub_log("boot-crumbs ", prev_crumb, 4);
            hub_log("prev-wifi-disc ", prev_disc, 2);
            hub_log_str("ver ", esp_app_get_description()->version);
        }
        static uint32_t last_hb;
        static int stuck;
        if (hb != last_hb) { last_hb = hb; stuck = 0; }
        else if ((stuck += 5) >= 90) { crumb[3] = 2; esp_restart(); }

        down = wifi_up ? 0 : down + 5;
        static int up;
        up = wifi_up ? up + 5 : 0;
        if (up >= 10) start_154();
        if (up == 20) { esp_ota_mark_app_valid_cancel_rollback(); fail5 = 0; }
        if (down >= 90) {
            crumb[3] = 1;
            if (fail5 < 250) fail5++;
            esp_restart();
        }
    }
}

void app_main(void)
{
    if (fail5_magic != 0xA5 || esp_reset_reason() != ESP_RST_SW) {
        fail5 = 0;
        fail5_magic = 0xA5;
    }
    memcpy(prev_disc, (const void *)&disc_last, 1);
    prev_disc[1] = disc_cnt;
    disc_last = 0;
    disc_cnt = 0;
    memcpy(prev_crumb, (const void *)crumb, 4);
    memset((void *)crumb, 0, 4);
    if (esp_reset_reason() != ESP_RST_SW) memset(prev_crumb, 0, 4);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    cfg_load();
    memcpy(hub_mac, g_cfg.hub_mac, 8);
    listening = g_cfg.listen;
    if (!cfg_is_ready()) {
        web_setup_portal(0);
    }
    // Recovery guard: after 3 boots without Wi-Fi, open the setup portal for 5 min, so mistyped
    // Wi-Fi credentials can be fixed without USB, while still auto-retrying after outages.
    if (fail5 >= 3) {
        fail5 = 0;
        web_setup_portal(300);
    }

    q = xQueueCreate(64, sizeof(rxf_t));
    wifi_start();
    bridge_start();
    web_start();
    ota_start();
    xTaskCreate(frame_task, "frame", 8192, NULL, 6, NULL);
    xTaskCreate(wd_task, "wd", 5120, NULL, 3, NULL);
    status_led_start(link_state);
}
