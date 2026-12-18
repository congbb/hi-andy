// BonBox Bluetooth speaker bridge (classic ESP32, e.g. ESP32 DevKit V1 30 pin).
//
// The ESP32-S3 in BonBox only has Bluetooth LE, and speakers play music over A2DP (classic Bluetooth). This board
// sits next to it on the UART header: it receives the sound BonBox is playing (mono PCM) and sends it to a
// Bluetooth speaker as an A2DP source. BonBox also tells it to look for speakers, connect, disconnect, forget.
//
// Wiring (BonBox UART header -> DevKit): 5V -> VIN, GND -> GND, TX (IO43) -> RX2 (GPIO16), RX (IO44) -> TX2 (GPIO17).
// Blue LED (GPIO2): off = no speaker, blinking = looking / connecting, on = playing.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_a2dp_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "bt_link_proto.h"

#define TAG "bt-bridge"

#define LINK_UART UART_NUM_2
#define PIN_TX 17
#define PIN_RX 16
#define PIN_LED GPIO_NUM_2
#define DEVICE_NAME "BonBox"
#define A2DP_RATE 44100

// ---------------------------------------------------------------------------------------------------------------
// Audio ring: mono int16 at the rate BonBox sends (24 kHz on the Quandong board). One writer (UART task), one
// reader (A2DP data callback); both take the spinlock only to move indices and copy.
// ---------------------------------------------------------------------------------------------------------------
#define RING_SAMPLES 16384  // ~0.68 s at 24 kHz
static int16_t s_ring[RING_SAMPLES];
static uint32_t s_head, s_tail;  // free-running counters
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t s_rate = 24000;

// Reader state (A2DP task only).
static bool s_starved = true;
static int32_t s_prev, s_cur;
static uint32_t s_frac;  // Q16 position between s_prev and s_cur

static void ring_push(const uint8_t* le, int samples, uint32_t rate) {
    if (rate >= 8000 && rate <= 48000) s_rate = rate;
    portENTER_CRITICAL(&s_ring_mux);
    for (int i = 0; i < samples; i++) {
        if (s_head - s_tail >= RING_SAMPLES) s_tail++;  // full: drop the oldest
        s_ring[s_head % RING_SAMPLES] = (int16_t)(le[2 * i] | (le[2 * i + 1] << 8));
        s_head++;
    }
    portEXIT_CRITICAL(&s_ring_mux);
}

static void ring_clear(void) {
    portENTER_CRITICAL(&s_ring_mux);
    s_tail = s_head;
    portEXIT_CRITICAL(&s_ring_mux);
}

// Takes up to n samples. After running dry it waits for 150 ms of sound before playing again, so short gaps in
// the stream do not turn into crackle; it also trims the backlog to keep the delay under ~0.4 s.
static int ring_pop(int16_t* out, int n) {
    const uint32_t rate = s_rate;
    int got = 0;
    portENTER_CRITICAL(&s_ring_mux);
    uint32_t level = s_head - s_tail;
    if (s_starved && level >= rate * 3 / 20) s_starved = false;
    if (!s_starved && level > rate * 2 / 5) {
        s_tail = s_head - rate / 5;
        level = rate / 5;
    }
    if (!s_starved) {
        got = level < (uint32_t)n ? (int)level : n;
        for (int i = 0; i < got; i++) out[i] = s_ring[(s_tail + i) % RING_SAMPLES];
        s_tail += got;
        if (got < n) s_starved = true;
    }
    portEXIT_CRITICAL(&s_ring_mux);
    return got;
}

// A2DP asks for 44.1 kHz stereo 16 bit. Linear interpolation from the input rate is plenty for speech and music
// coming out of an Opus stream at 24 kHz.
static int32_t a2d_data_cb(uint8_t* data, int32_t len) {
    if (!data || len <= 0) return 0;
    int16_t* out = (int16_t*)data;
    const int frames = len / 4;
    const uint32_t step = (uint32_t)(((uint64_t)s_rate << 16) / A2DP_RATE);
    int16_t in[160];
    int in_len = 0, in_pos = 0;
    for (int i = 0; i < frames; i++) {
        while (s_frac >= 65536) {
            s_prev = s_cur;
            if (in_pos >= in_len) {
                in_len = ring_pop(in, sizeof(in) / sizeof(in[0]));
                in_pos = 0;
            }
            if (in_pos < in_len) {
                s_cur = in[in_pos++];
            } else {
                s_cur = s_cur * 7 / 8;  // ran dry: fade to silence instead of clicking
            }
            s_frac -= 65536;
        }
        const int32_t v = s_prev + (int32_t)(((int64_t)(s_cur - s_prev) * s_frac) >> 16);
        out[2 * i] = out[2 * i + 1] = (int16_t)v;
        s_frac += step;
    }
    // Samples pulled but not used go back in front of the ring so nothing is skipped.
    if (in_pos < in_len) {
        portENTER_CRITICAL(&s_ring_mux);
        s_tail -= (uint32_t)(in_len - in_pos);
        portEXIT_CRITICAL(&s_ring_mux);
    }
    return frames * 4;
}

// ---------------------------------------------------------------------------------------------------------------
// State shared between the Bluetooth callbacks, the UART task and the main loop.
// ---------------------------------------------------------------------------------------------------------------
typedef struct {
    esp_bd_addr_t bda;
    int8_t rssi;
    char name[64];
    bool named;
} found_t;

#define MAX_FOUND 12
static SemaphoreHandle_t s_mu;
static found_t s_found[MAX_FOUND];
static int s_found_n;
static int s_name_next;  // next found entry to ask the name of, after the inquiry

static volatile int s_conn = BTL_CONN_IDLE;
static volatile bool s_scanning;
static volatile bool s_user_off;  // "disconnect": no automatic reconnect until BonBox asks again
static bool s_has_peer;
static esp_bd_addr_t s_peer;
static char s_peer_name[64];
static esp_bd_addr_t s_target;  // speaker being connected
static char s_target_name[64];
static int64_t s_next_retry_us;
static int64_t s_connecting_since_us;
static int s_retry_s = 5;

// ---------------------------------------------------------------------------------------------------------------
// UART link
// ---------------------------------------------------------------------------------------------------------------
static void link_send(uint8_t type, const uint8_t* payload, uint16_t len) {
    static SemaphoreHandle_t tx_mu;
    static uint8_t frame[6 + 128];
    if (len > sizeof(frame) - 6) len = sizeof(frame) - 6;
    if (!tx_mu) tx_mu = xSemaphoreCreateMutex();
    xSemaphoreTake(tx_mu, portMAX_DELAY);
    uint8_t check = type ^ (len & 0xFF) ^ (len >> 8);
    frame[0] = BTL_SYNC0;
    frame[1] = BTL_SYNC1;
    frame[2] = type;
    frame[3] = len & 0xFF;
    frame[4] = len >> 8;
    for (int i = 0; i < len; i++) {
        frame[5 + i] = payload[i];
        check ^= payload[i];
    }
    frame[5 + len] = check;
    uart_write_bytes(LINK_UART, frame, 6 + len);
    xSemaphoreGive(tx_mu);
}

static void send_status(void) {
    uint8_t p[10 + 63];
    p[0] = BTL_VERSION;
    p[1] = (uint8_t)s_conn;
    p[2] = s_scanning;
    p[3] = s_has_peer;
    memcpy(p + 4, s_peer, 6);
    size_t n = strnlen(s_peer_name, 63);
    memcpy(p + 10, s_peer_name, n);
    link_send(BTL_STATUS, p, 10 + n);
}

static void send_found(const found_t* f) {
    uint8_t p[7 + 63];
    memcpy(p, f->bda, 6);
    p[6] = (uint8_t)f->rssi;
    size_t n = strnlen(f->name, 63);
    memcpy(p + 7, f->name, n);
    link_send(BTL_FOUND, p, 7 + n);
}

static bool bda_zero(const uint8_t* bda) { return !(bda[0] | bda[1] | bda[2] | bda[3] | bda[4] | bda[5]); }

static void set_conn(int conn) {
    if (s_conn == conn) return;
    s_conn = conn;
    if (conn == BTL_CONN_CONNECTING) s_connecting_since_us = esp_timer_get_time();
    ESP_LOGI(TAG, "conn -> %d", conn);
    send_status();
}

// ---------------------------------------------------------------------------------------------------------------
// Remembered speaker (NVS)
// ---------------------------------------------------------------------------------------------------------------
static void peer_load(void) {
    nvs_handle_t h;
    if (nvs_open("bridge", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_peer);
    if (nvs_get_blob(h, "peer", s_peer, &len) == ESP_OK && len == sizeof(s_peer)) s_has_peer = true;
    len = sizeof(s_peer_name);
    if (nvs_get_str(h, "name", s_peer_name, &len) != ESP_OK) s_peer_name[0] = 0;
    nvs_close(h);
}

static void peer_save(const esp_bd_addr_t bda, const char* name) {
    memcpy(s_peer, bda, sizeof(s_peer));
    if (name && name[0]) snprintf(s_peer_name, sizeof(s_peer_name), "%s", name);
    s_has_peer = true;
    nvs_handle_t h;
    if (nvs_open("bridge", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "peer", s_peer, sizeof(s_peer));
    nvs_set_str(h, "name", s_peer_name);
    nvs_commit(h);
    nvs_close(h);
}

static void peer_forget(void) {
    if (s_has_peer) esp_bt_gap_remove_bond_device(s_peer);
    s_has_peer = false;
    memset(s_peer, 0, sizeof(s_peer));
    s_peer_name[0] = 0;
    nvs_handle_t h;
    if (nvs_open("bridge", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_all(h);
    nvs_commit(h);
    nvs_close(h);
}

// ---------------------------------------------------------------------------------------------------------------
// Bluetooth
// ---------------------------------------------------------------------------------------------------------------
static void start_connect(const esp_bd_addr_t bda, const char* name) {
    if (s_scanning) esp_bt_gap_cancel_discovery();
    memcpy(s_target, bda, sizeof(s_target));
    snprintf(s_target_name, sizeof(s_target_name), "%s", name ? name : "");
    if (s_conn != BTL_CONN_IDLE) {
        if (s_has_peer && memcmp(s_peer, bda, 6) == 0) return;  // already with this speaker
        esp_a2d_source_disconnect(s_peer);                       // the new one is dialled after the drop
        return;
    }
    set_conn(BTL_CONN_CONNECTING);
    if (esp_a2d_source_connect(s_target) != ESP_OK) set_conn(BTL_CONN_IDLE);
}

static bool name_from_eir(uint8_t* eir, char* out, size_t out_len) {
    if (!eir) return false;
    uint8_t len = 0;
    uint8_t* p = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
    if (!p) p = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
    if (!p || !len) return false;
    if (len >= out_len) len = out_len - 1;
    memcpy(out, p, len);
    out[len] = 0;
    return true;
}

static void on_found(esp_bt_gap_cb_param_t* param) {
    uint32_t cod = 0;
    int8_t rssi = -100;
    char name[64] = {0};
    bool named = false;
    for (int i = 0; i < param->disc_res.num_prop; i++) {
        esp_bt_gap_dev_prop_t* p = &param->disc_res.prop[i];
        switch (p->type) {
            case ESP_BT_GAP_DEV_PROP_COD:
                cod = *(uint32_t*)p->val;
                break;
            case ESP_BT_GAP_DEV_PROP_RSSI:
                rssi = *(int8_t*)p->val;
                break;
            case ESP_BT_GAP_DEV_PROP_BDNAME: {
                int n = p->len < (int)sizeof(name) - 1 ? p->len : (int)sizeof(name) - 1;
                memcpy(name, p->val, n);
                name[n] = 0;
                named = n > 0;
                break;
            }
            case ESP_BT_GAP_DEV_PROP_EIR:
                if (!named) named = name_from_eir((uint8_t*)p->val, name, sizeof(name));
                break;
            default:
                break;
        }
    }
    // Keep only things that play sound: speakers, headphones, soundbars, car kits.
    if (!esp_bt_gap_is_valid_cod(cod)) return;
    const bool av = esp_bt_gap_get_cod_major_dev(cod) == ESP_BT_COD_MAJOR_DEV_AV;
    const bool renders = esp_bt_gap_get_cod_srvc(cod) & (ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO);
    if (!av && !renders) return;

    xSemaphoreTake(s_mu, portMAX_DELAY);
    found_t* f = NULL;
    for (int i = 0; i < s_found_n; i++) {
        if (memcmp(s_found[i].bda, param->disc_res.bda, 6) == 0) f = &s_found[i];
    }
    bool changed = false;
    if (!f && s_found_n < MAX_FOUND) {
        f = &s_found[s_found_n++];
        memset(f, 0, sizeof(*f));
        memcpy(f->bda, param->disc_res.bda, 6);
        changed = true;
    }
    if (f) {
        f->rssi = rssi;
        if (named && !f->named) {
            snprintf(f->name, sizeof(f->name), "%s", name);
            f->named = true;
            changed = true;
        }
    }
    found_t copy;
    if (f) copy = *f;
    xSemaphoreGive(s_mu);
    if (f && changed) send_found(&copy);
}

// After the inquiry, ask the speakers that did not say their name, one at a time.
static void ask_next_name(void) {
    xSemaphoreTake(s_mu, portMAX_DELAY);
    int idx = -1;
    while (s_name_next < s_found_n) {
        if (!s_found[s_name_next].named) {
            idx = s_name_next++;
            break;
        }
        s_name_next++;
    }
    esp_bd_addr_t bda;
    if (idx >= 0) memcpy(bda, s_found[idx].bda, 6);
    xSemaphoreGive(s_mu);
    if (idx >= 0 && esp_bt_gap_read_remote_name(bda) == ESP_OK) return;
    s_scanning = false;
    link_send(BTL_SCAN_DONE, NULL, 0);
    send_status();
}

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param) {
    switch (event) {
        case ESP_BT_GAP_DISC_RES_EVT:
            on_found(param);
            break;
        case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
            if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED && s_scanning) {
                s_name_next = 0;
                ask_next_name();
            }
            break;
        case ESP_BT_GAP_READ_REMOTE_NAME_EVT: {
            if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
                xSemaphoreTake(s_mu, portMAX_DELAY);
                found_t copy;
                bool hit = false;
                for (int i = 0; i < s_found_n; i++) {
                    if (memcmp(s_found[i].bda, param->read_rmt_name.bda, 6) == 0) {
                        const char* rn = (const char*)param->read_rmt_name.rmt_name;
                        const size_t n = strnlen(rn, sizeof(s_found[i].name) - 1);
                        memcpy(s_found[i].name, rn, n);
                        s_found[i].name[n] = 0;
                        s_found[i].named = true;
                        copy = s_found[i];
                        hit = true;
                    }
                }
                xSemaphoreGive(s_mu);
                if (hit) send_found(&copy);
            }
            if (s_scanning) ask_next_name();
            break;
        }
        case ESP_BT_GAP_AUTH_CMPL_EVT:
            ESP_LOGI(TAG, "pairing %s", param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS ? "ok" : "failed");
            break;
        case ESP_BT_GAP_PIN_REQ_EVT: {
            // Old speakers without Secure Simple Pairing almost all use 0000.
            esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
            break;
        }
        case ESP_BT_GAP_CFM_REQ_EVT:
            esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
            break;
        default:
            break;
    }
}

static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param) {
    switch (event) {
        case ESP_A2D_CONNECTION_STATE_EVT: {
            const esp_a2d_connection_state_t st = param->conn_stat.state;
            if (st == ESP_A2D_CONNECTION_STATE_CONNECTED) {
                const char* name = memcmp(param->conn_stat.remote_bda, s_target, 6) == 0 ? s_target_name : "";
                peer_save(param->conn_stat.remote_bda, name);
                s_retry_s = 5;
                set_conn(BTL_CONN_CONNECTED);
                esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
            } else if (st == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
                set_conn(BTL_CONN_IDLE);
                ring_clear();
                // A different speaker was chosen while this one was connected: dial it now.
                if (!bda_zero(s_target) && memcmp(s_target, param->conn_stat.remote_bda, 6) != 0) {
                    set_conn(BTL_CONN_CONNECTING);
                    if (esp_a2d_source_connect(s_target) != ESP_OK) set_conn(BTL_CONN_IDLE);
                } else {
                    s_next_retry_us = esp_timer_get_time() + (int64_t)s_retry_s * 1000000;
                    if (s_retry_s < 60) s_retry_s *= 2;
                }
            }
            break;
        }
        case ESP_A2D_MEDIA_CTRL_ACK_EVT:
            if (param->media_ctrl_stat.status != ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
                ESP_LOGW(TAG, "media ctrl %d refused", param->media_ctrl_stat.cmd);
                break;
            }
            if (param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
                esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
            } else if (param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_START) {
                set_conn(BTL_CONN_PLAYING);
            }
            break;
        case ESP_A2D_AUDIO_STATE_EVT:
            if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
                set_conn(BTL_CONN_PLAYING);
            } else if (s_conn == BTL_CONN_PLAYING) {
                set_conn(BTL_CONN_CONNECTED);
            }
            break;
        default:
            break;
    }
}

static void bt_start(void) {
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    bd_cfg.ssp_en = true;
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bd_cfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    esp_bt_gap_set_device_name(DEVICE_NAME);
    esp_bt_gap_register_callback(gap_cb);
    esp_a2d_register_callback(a2d_cb);
    esp_a2d_source_register_data_callback(a2d_data_cb);
    ESP_ERROR_CHECK(esp_a2d_source_init());

    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;  // no screen or keys on this side: "just works" pairing
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap));
    esp_bt_pin_code_t pin = {0};
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 0, pin);
    // Speakers are found by us, not the other way round.
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
}

static void start_scan(int seconds) {
    if (seconds < 1) seconds = 1;
    if (seconds > 30) seconds = 30;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    s_found_n = 0;
    xSemaphoreGive(s_mu);
    if (s_scanning) esp_bt_gap_cancel_discovery();
    s_scanning = true;
    send_status();
    // Inquiry length is counted in 1.28 s units.
    if (esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, (seconds * 100 + 127) / 128, 0) != ESP_OK) {
        s_scanning = false;
        link_send(BTL_SCAN_DONE, NULL, 0);
        send_status();
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Commands from BonBox
// ---------------------------------------------------------------------------------------------------------------
static void on_frame(uint8_t type, const uint8_t* p, uint16_t len) {
    switch (type) {
        case BTL_PCM:
            if (len >= 2 && s_conn != BTL_CONN_IDLE) ring_push(p + 2, (len - 2) / 2, p[0] | (p[1] << 8));
            break;
        case BTL_SCAN:
            start_scan(len >= 1 ? p[0] : 8);
            break;
        case BTL_CONNECT:
            if (len >= 6) {
                char name[64];
                const uint16_t n = len - 6 < sizeof(name) - 1 ? len - 6 : sizeof(name) - 1;
                memcpy(name, p + 6, n);
                name[n] = 0;
                s_user_off = false;
                s_retry_s = 5;
                start_connect(p, name);
            }
            break;
        case BTL_DISCONNECT:
        case BTL_FORGET:
            s_user_off = true;
            memset(s_target, 0, sizeof(s_target));
            if (s_conn != BTL_CONN_IDLE && s_has_peer) esp_a2d_source_disconnect(s_peer);
            if (type == BTL_FORGET) peer_forget();
            send_status();
            break;
        case BTL_HELLO:
            send_status();
            break;
        default:
            break;
    }
}

static void uart_task(void* arg) {
    static uint8_t payload[BTL_MAX_PAYLOAD];
    uint8_t buf[512];
    int stage = 0;
    uint8_t type = 0, check = 0;
    uint16_t len = 0, pos = 0;
    for (;;) {
        const int n = uart_read_bytes(LINK_UART, buf, sizeof(buf), pdMS_TO_TICKS(20));
        for (int i = 0; i < n; i++) {
            const uint8_t b = buf[i];
            switch (stage) {
                case 0:
                    if (b == BTL_SYNC0) stage = 1;
                    break;
                case 1:
                    stage = b == BTL_SYNC1 ? 2 : (b == BTL_SYNC0 ? 1 : 0);
                    break;
                case 2:
                    type = b;
                    check = b;
                    stage = 3;
                    break;
                case 3:
                    len = b;
                    check ^= b;
                    stage = 4;
                    break;
                case 4:
                    len |= b << 8;
                    check ^= b;
                    pos = 0;
                    stage = len > BTL_MAX_PAYLOAD ? 0 : (len ? 5 : 6);
                    break;
                case 5:
                    payload[pos++] = b;
                    check ^= b;
                    if (pos == len) stage = 6;
                    break;
                case 6:
                    if (b == check) on_frame(type, payload, len);
                    stage = 0;
                    break;
            }
        }
    }
}

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    s_mu = xSemaphoreCreateMutex();

    gpio_reset_pin(PIN_LED);
    gpio_set_direction(PIN_LED, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_LED, 0);

    const uart_config_t ucfg = {
        .baud_rate = BTL_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(LINK_UART, 16384, 2048, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(LINK_UART, &ucfg));
    ESP_ERROR_CHECK(uart_set_pin(LINK_UART, PIN_TX, PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    peer_load();
    bt_start();
    xTaskCreatePinnedToCore(uart_task, "link", 4096, NULL, 10, NULL, 1);
    ESP_LOGI(TAG, "ready, remembered speaker: %s", s_has_peer ? s_peer_name : "none");
    send_status();
    s_next_retry_us = esp_timer_get_time() + 2000000;  // give the speaker a moment after power-up

    int tick = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(250));
        tick++;
        // Reconnect to the remembered speaker (it may have been switched off, or out of range).
        if (s_has_peer && !s_user_off && !s_scanning && s_conn == BTL_CONN_IDLE &&
            esp_timer_get_time() > s_next_retry_us) {
            s_next_retry_us = esp_timer_get_time() + 60000000;  // the disconnect event sets the real retry time
            start_connect(s_peer, s_peer_name);
        }
        // A speaker that never answers: give up the attempt, the retry timer tries again later.
        if (s_conn == BTL_CONN_CONNECTING && esp_timer_get_time() - s_connecting_since_us > 20000000) {
            set_conn(BTL_CONN_IDLE);
            s_next_retry_us = esp_timer_get_time() + (int64_t)s_retry_s * 1000000;
            if (s_retry_s < 60) s_retry_s *= 2;
        }
        const bool busy = s_scanning || s_conn == BTL_CONN_CONNECTING || s_conn == BTL_CONN_CONNECTED;
        gpio_set_level(PIN_LED, s_conn == BTL_CONN_PLAYING ? 1 : (busy ? (tick & 1) : 0));
        if (tick % 8 == 0) send_status();  // heartbeat: BonBox knows the bridge is plugged in
    }
}
