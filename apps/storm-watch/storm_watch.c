/* Storm Watch - a 433.92 MHz home weather-station listener.
 *
 * Built on the Band Scanner Test probe architecture - the Sub-GHz
 * build proven to run on Donald's Flipper ("Onikduls", official
 * firmware 1.5.1) - and on Signal Scope's structure:
 *
 *   - Antenna picking lives in a stock Submenu (the module handles
 *     keys internally). The listen view registers draw / enter /
 *     previous callbacks ONLY. There is NO view_set_input_callback
 *     anywhere in this app - forensics identified that call as the
 *     one import shared by every app that crashed Onikduls and
 *     absent from the surviving probe. Keys reach the listen view
 *     through the input service pubsub (RECORD_INPUT_EVENTS) and
 *     are re-posted as custom events, exactly like Cam Hunter.
 *   - Radio bring-up in the enter callback is the probe's S1-S6
 *     sequence (Ook650Async preset, 433.92 MHz), then the stock
 *     async-RX path: subghz_devices_start_async_rx() feeding a
 *     SubGhzWorker, whose pair callback (worker thread) feeds the
 *     decoders and the burst tracker.
 *   - RECEIVE ONLY: no TX function is called anywhere in this file.
 *
 * Why hand-written decoders? The API 88.2 protocol registry was
 * checked first (lib/subghz/protocols/protocol_items.c): it holds
 * 57 protocols - remotes, key fobs, TPMS-adjacent items - and NOT
 * ONE weather-station protocol. So Storm Watch carries its own
 * decoders, written from the published rtl_433 protocol specs:
 *
 *   - Fine Offset WH2 / WH2A / WH5 (and TFA 30.3225): PWM,
 *     48/55/47-bit frames, CRC-8 (poly 0x31) validated.
 *   - Nexus-TH (and clones: FreeTec, Solight TE82S, TFA 30.3209):
 *     PPM, 36-bit frames, constant-nibble + sanity validated
 *     (the protocol has no checksum - see README).
 *   - LaCrosse TX (TX3/TX6/TX7 family, TX5U rain): PWM, 44-bit
 *     frames, nibble checksum + parity + repeat-value validated.
 *
 * Anything that does not decode lands in the burst monitor: every
 * RF burst is logged with duration, pulse count and RSSI, so
 * sensors Storm Watch cannot decode are still visible talking.
 *
 * Deliberately NOT decoded (see README): Oregon Scientific
 * (Manchester stream alignment cannot be bench-verified without a
 * sensor in hand - an unverified decoder would be a fake decode)
 * and Fine Offset WH24/WH65 (FSK, a different radio preset family).
 */

#include <furi.h>
#include <furi_hal.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>

#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>
#include <lib/subghz/subghz_worker.h>

#include <furi/core/pubsub.h>
#include <input/input.h>

#include <stdlib.h>
#include <string.h>

/* The SDK does not ship the EXT interconnect header; the device name
 * is a plain registry string (firmware 1.5.1, cc1101_ext driver). */
#define SUBGHZ_DEVICE_CC1101_EXT_NAME "cc1101_ext"

#define LISTEN_VIEW_ID 0
#define MENU_VIEW_ID   1

#define EVENT_TICK      100
#define EVENT_KEY_UP    101
#define EVENT_KEY_DOWN  102
#define EVENT_KEY_LEFT  103
#define EVENT_KEY_RIGHT 104
#define EVENT_KEY_OK    105

#define STEP_PAINT_MS 60
#define STORM_FREQ_HZ 433920000

#define MAX_SENSORS 8
#define MAX_BURSTS  8
#define READING_RING 8

/* ---- readings ---------------------------------------------------------- */

typedef struct {
    const char* name; /* static string, decoder-owned */
    uint16_t id;
    uint8_t channel; /* 0 = no channel concept */
    bool has_temp;
    int16_t temp_x10;
    bool has_hum;
    int16_t humidity;
    bool has_extra; /* LaCrosse TX5U rain tip counter */
    int32_t extra;
    bool batt_low;
} Reading;

typedef struct {
    const char* name;
    uint16_t id;
    uint8_t channel;
    bool has_temp;
    int16_t temp_x10;
    bool has_hum;
    int16_t humidity;
    bool has_extra;
    int32_t extra;
    bool batt_low;
    uint32_t last_tick;
    uint32_t count;
} Sensor;

typedef struct {
    uint32_t dur_ms;
    uint16_t pulses;
    float rssi;
    uint32_t tick; /* when the burst closed */
} Burst;

/* ---- decoder state ------------------------------------------------------- */

typedef struct {
    /* Fine Offset: PWM bits between long silences */
    uint8_t fo_bits[64];
    uint8_t fo_count;
    /* Nexus: PPM bits between sync gaps */
    uint8_t nx_bits[40];
    uint8_t nx_count;
    /* LaCrosse: PWM bits between packet gaps */
    uint8_t lc_bits[48];
    uint8_t lc_count;
    /* Burst tracker */
    bool burst_open;
    uint32_t burst_dur_us;
    uint16_t burst_pulses;
} Decoders;

/* ---- view model ------------------------------------------------------------ */

typedef struct {
    uint8_t step;
    bool failed;
    uint8_t fail_step;
    bool live;
    bool external;
    float rssi;
    Sensor sensors[MAX_SENSORS];
    uint8_t sensor_count;
    Burst bursts[MAX_BURSTS];
    uint8_t burst_count; /* bursts[0] = most recent */
    bool show_bursts;
    uint8_t scroll;
    uint32_t packets; /* decoded packet count */
} StormModel;

/* ---- app ------------------------------------------------------------------- */

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    Submenu* submenu;
    FuriTimer* timer;
    const SubGhzDevice* device;
    bool inited;
    bool begun;
    bool timer_running;
    bool rx_running;
    bool external; /* chosen antenna */
    SubGhzWorker* worker;
    Decoders dec;
    /* Reading ring: produced by the worker thread, drained by the
     * dispatcher thread on EVENT_TICK. */
    Reading ring[READING_RING];
    volatile uint8_t ring_head;
    volatile uint8_t ring_tail;
    /* Burst ring, same producer/consumer split. */
    Burst bring[MAX_BURSTS];
    volatile uint8_t bring_head;
    volatile uint8_t bring_tail;
    float last_rssi;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
} StormApp;

/* ---- small helpers ----------------------------------------------------------- */

static uint8_t sw_crc8(const uint8_t* data, size_t len, uint8_t init) {
    uint8_t crc = init;
    for(size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for(int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

/* Pack MSB-first bits into bytes. */
static void sw_pack_bits(const uint8_t* bits, uint8_t offset, uint8_t count, uint8_t* out) {
    memset(out, 0, (count + 7) / 8);
    for(uint8_t i = 0; i < count; i++) {
        if(bits[offset + i]) out[i / 8] |= (uint8_t)(0x80 >> (i % 8));
    }
}

static void sw_push_reading(StormApp* app, const Reading* r) {
    uint8_t next = (app->ring_head + 1) % READING_RING;
    if(next == app->ring_tail) return; /* full: drop, GUI is behind */
    app->ring[app->ring_head] = *r;
    app->ring_head = next;
}

static void sw_push_burst(StormApp* app, uint32_t dur_us, uint16_t pulses) {
    uint8_t next = (app->bring_head + 1) % MAX_BURSTS;
    if(next == app->bring_tail) return;
    Burst* b = &app->bring[app->bring_head];
    b->dur_ms = dur_us / 1000;
    b->pulses = pulses;
    b->rssi = app->last_rssi;
    b->tick = furi_get_tick();
    app->bring_head = next;
}

/* ---- Fine Offset WH2 family --------------------------------------------------
 * PWM, fixed gap ~1036 us. Short pulse 544 us = 0, long pulse
 * 1524 us = 1. Frames (incl. preamble): WH2 48 bits (preamble
 * 0xFF), WH2A 55 bits (preamble 0xFE, extra sum byte), WH5 47 bits
 * (preamble 0xFE, offset temperature). Payload after the preamble:
 * [type|id] [id|temp] [temp] [humidity] [crc8] - nibble layout per
 * rtl_433 fineoffset.c. CRC-8 poly 0x31 init 0 over 4 payload bytes.
 */

static void sw_fo_try(StormApp* app, const uint8_t* bits, uint8_t total, uint8_t frame_len) {
    if(total < frame_len) return;
    uint8_t pre_bits;
    bool is55 = false;
    if(frame_len == 48) {
        for(int i = 0; i < 8; i++)
            if(!bits[i]) return;
        pre_bits = 8;
    } else {
        for(int i = 0; i < 7; i++)
            if(!bits[i]) return;
        if(bits[7]) return; /* 0xFE preamble */
        pre_bits = 7;
        is55 = (frame_len == 55);
    }
    uint8_t payload_bits = frame_len - pre_bits; /* 40 or 48 */
    uint8_t b[6] = {0};
    sw_pack_bits(bits, pre_bits, payload_bits, b);

    if(sw_crc8(b, 4, 0x00) != b[4]) return;
    if((b[0] >> 4) != 0x4) return; /* type nibble */
    if(is55 && (uint8_t)(b[0] + b[1] + b[2] + b[3] + b[4]) != b[5]) return;

    Reading r;
    memset(&r, 0, sizeof(r));
    r.id = (uint16_t)(((b[0] & 0x0F) << 4) | ((b[1] & 0xF0) >> 4));
    int temp12 = ((b[1] & 0x0F) << 8) | b[2];
    r.has_temp = true;
    r.has_hum = true;
    r.humidity = b[3];

    if(frame_len == 48) { /* WH2: signed-magnitude temperature */
        r.name = "WH2";
        if(temp12 & 0x800) temp12 = -(temp12 & 0x7FF);
        r.temp_x10 = (int16_t)temp12;
    } else if(frame_len == 47) { /* WH5: unsigned, -40.0 offset */
        r.name = "WH5";
        r.temp_x10 = (int16_t)(temp12 - 400);
        if(r.temp_x10 < -400 || r.temp_x10 > 600) return;
    } else { /* WH2A or TFA 30.3225 (humidity byte pinned at 0xFF) */
        if(b[3] == 0xFF) {
            r.name = "TFA3225";
            r.batt_low = (temp12 & 0x800) != 0;
            r.temp_x10 = (int16_t)((temp12 & 0x7FF) - 400);
            r.has_hum = false;
        } else {
            r.name = "WH2A";
            if(temp12 & 0x800) temp12 = -(temp12 & 0x7FF);
            r.temp_x10 = (int16_t)temp12;
        }
    }
    sw_push_reading(app, &r);
}

static void sw_fo_feed(StormApp* app, bool level, uint32_t dur) {
    Decoders* d = &app->dec;
    if(level) {
        if(dur < 250 || dur > 2600) {
            d->fo_count = 0;
            return;
        }
        if(d->fo_count < 64) {
            d->fo_bits[d->fo_count++] = (dur >= 950) ? 1 : 0;
        }
    } else {
        if(dur > 6000) { /* silence: packet boundary */
            if(d->fo_count >= 40) {
                sw_fo_try(app, d->fo_bits, d->fo_count, 48);
                sw_fo_try(app, d->fo_bits, d->fo_count, 55);
                sw_fo_try(app, d->fo_bits, d->fo_count, 47);
            }
            d->fo_count = 0;
        }
    }
}

/* ---- Nexus-TH ------------------------------------------------------------------
 * PPM: ~500 us pulse, gap 1000 us = 0, gap 2000 us = 1, sync gap
 * ~4000 us. 36 bits: [id] [flags|temp] [temp] [const F|hum] [hum].
 * No checksum exists in this protocol; validation is the constant
 * 0xF nibble, channel range, and humidity sanity (per rtl_433
 * nexus.c, minus its Rubicson-CRC cross-check).
 */

static void sw_nx_try(StormApp* app, const uint8_t* bits, uint8_t count) {
    if(count < 36) return;
    uint8_t b[5] = {0};
    sw_pack_bits(bits, 0, 36, b);
    if((b[3] & 0xF0) != 0xF0) return; /* constant nibble */
    if((b[1] & 0x30) == 0x30) return; /* channel must be 1-3 */
    if((b[0] == 0 && b[2] == 0 && b[3] == 0) || (b[0] == 0xFF && b[2] == 0xFF && b[3] == 0xFF))
        return;

    Reading r;
    memset(&r, 0, sizeof(r));
    r.name = "NEXUS";
    r.id = b[0];
    r.channel = (uint8_t)(((b[1] & 0x30) >> 4) + 1);
    r.batt_low = (b[1] & 0x80) == 0;
    int temp12 = ((b[1] & 0x0F) << 8) | b[2];
    if(temp12 & 0x800) temp12 -= 4096;
    r.has_temp = true;
    r.temp_x10 = (int16_t)temp12;
    int hum = ((b[3] & 0x0F) << 4) | (b[4] >> 4);
    if(hum == 0) {
        r.has_hum = false; /* temperature-only variant */
    } else if(hum > 100) {
        return;
    } else {
        r.has_hum = true;
        r.humidity = (int16_t)hum;
    }
    sw_push_reading(app, &r);
}

static void sw_nx_feed(StormApp* app, bool level, uint32_t dur) {
    Decoders* d = &app->dec;
    if(level) {
        if(dur < 200 || dur > 1200) d->nx_count = 0; /* not a Nexus pulse */
    } else {
        if(dur >= 3200) { /* sync gap */
            sw_nx_try(app, d->nx_bits, d->nx_count);
            d->nx_count = 0;
        } else if(dur >= 650 && dur < 1450) {
            if(d->nx_count < 40) d->nx_bits[d->nx_count++] = 0;
        } else if(dur >= 1450 && dur < 2900) {
            if(d->nx_count < 40) d->nx_bits[d->nx_count++] = 1;
        } else {
            d->nx_count = 0;
        }
    }
}

/* ---- LaCrosse TX -----------------------------------------------------------------
 * PWM: pulse 550 us + gap 1000 us = 1, pulse 1400 us + gap = 0.
 * 44 bits, first byte 0x0A, 11 nibbles: [0][A][type][addr][addr|par]
 * [v1][v2][v3][iv1][iv2][check]. Checksum = sum of nibbles 0..9
 * (mod 16); parity = even parity over value nibbles 5..7 plus the
 * parity bit in nibble 4; iv1/iv2 repeat v1/v2 (per rtl_433
 * lacrosse.c).
 */

static void sw_lc_try(StormApp* app, const uint8_t* bits, uint8_t count) {
    if(count < 44) return;
    uint8_t b[6] = {0};
    sw_pack_bits(bits, 0, 44, b);
    if(b[0] != 0x0A) return;

    uint8_t n[11];
    for(int i = 0; i < 11; i++) {
        n[i] = (i % 2 == 0) ? (uint8_t)(b[i / 2] >> 4) : (uint8_t)(b[i / 2] & 0x0F);
    }
    uint8_t sum = 0;
    for(int i = 0; i < 10; i++) sum = (uint8_t)((sum + n[i]) & 0x0F);
    if(sum != n[10]) return;

    int parity = n[4] & 0x01;
    for(int i = 5; i < 8; i++) {
        uint8_t v = n[i];
        while(v) {
            parity += v & 1;
            v >>= 1;
        }
    }
    if(parity % 2 != 0) return;
    if(n[5] != n[8] || n[6] != n[9]) return; /* repeated-value check */

    Reading r;
    memset(&r, 0, sizeof(r));
    r.name = "LACROS";
    r.id = (uint16_t)((n[3] << 3) | (n[4] >> 1));
    int value_x10 = n[5] * 100 + n[6] * 10 + n[7];
    switch(n[2]) {
    case 0x00: /* temperature, 50.0 offset */
        r.has_temp = true;
        r.temp_x10 = (int16_t)(value_x10 - 500);
        break;
    case 0x0E: /* humidity, integer percent */
        r.has_hum = true;
        r.humidity = (int16_t)(n[5] * 10 + n[6]);
        break;
    case 0x0A: /* TX5U rain gauge: 12-bit binary tip counter */
        r.has_extra = true;
        r.extra = (n[5] << 8) | (n[6] << 4) | n[7];
        break;
    default:
        return;
    }
    sw_push_reading(app, &r);
}

static void sw_lc_feed(StormApp* app, bool level, uint32_t dur) {
    Decoders* d = &app->dec;
    if(level) {
        if(dur >= 300 && dur < 850) {
            if(d->lc_count < 48) d->lc_bits[d->lc_count++] = 1;
        } else if(dur >= 1000 && dur < 1900) {
            if(d->lc_count < 48) d->lc_bits[d->lc_count++] = 0;
        } else {
            d->lc_count = 0;
        }
    } else {
        if(dur > 3000) { /* packet gap (real gap is ~29 ms) */
            sw_lc_try(app, d->lc_bits, d->lc_count);
            d->lc_count = 0;
        }
    }
}

/* ---- worker pair callback: decoders + burst tracker ---------------------------- */

static void sw_pair_callback(void* context, bool level, uint32_t duration) {
    StormApp* app = context;
    Decoders* d = &app->dec;

    /* Burst tracker: a burst is activity separated from the next by
     * >= 40 ms of silence. The closing edge is the long low segment
     * itself, so bursts are only closed here, never by the GUI. */
    if(!level && duration >= 40000) {
        if(d->burst_open) {
            sw_push_burst(app, d->burst_dur_us, d->burst_pulses);
            d->burst_open = false;
            d->burst_dur_us = 0;
            d->burst_pulses = 0;
        }
    } else {
        if(!d->burst_open) {
            d->burst_open = true;
            d->burst_dur_us = 0;
            d->burst_pulses = 0;
        }
        d->burst_dur_us += duration;
        if(level) d->burst_pulses++;
    }

    sw_fo_feed(app, level, duration);
    sw_nx_feed(app, level, duration);
    sw_lc_feed(app, level, duration);
}

/* ---- radio teardown / bring-up (the probe's sequence) ------------------------- */

static void sw_radio_down(StormApp* app) {
    if(app->begun && app->device) {
        subghz_devices_sleep(app->device);
        subghz_devices_end(app->device);
        app->begun = false;
    }
    app->device = NULL;
}

static void sw_rx_stop(StormApp* app) {
    if(app->rx_running) {
        subghz_worker_stop(app->worker);
        subghz_devices_stop_async_rx(app->device);
        app->rx_running = false;
    }
}

static void sw_set_step(StormApp* app, uint8_t step) {
    with_view_model(app->view, StormModel* model, { model->step = step; }, true);
    furi_delay_ms(STEP_PAINT_MS);
}

static void sw_set_fail(StormApp* app, uint8_t step) {
    with_view_model(
        app->view,
        StormModel* model,
        {
            model->failed = true;
            model->fail_step = step;
        },
        true);
    furi_delay_ms(STEP_PAINT_MS);
}

static void sw_enter_callback(void* context) {
    StormApp* app = context;
    const char* device_name =
        app->external ? SUBGHZ_DEVICE_CC1101_EXT_NAME : SUBGHZ_DEVICE_CC1101_INT_NAME;

    /* Fresh decoder + ring state for every listening session */
    memset(&app->dec, 0, sizeof(app->dec));
    app->ring_head = app->ring_tail = 0;
    app->bring_head = app->bring_tail = 0;

    with_view_model(
        app->view,
        StormModel* model,
        {
            model->step = 0;
            model->failed = false;
            model->fail_step = 0;
            model->live = false;
            model->external = app->external;
            model->rssi = -120.0f;
            model->sensor_count = 0;
            model->burst_count = 0;
            model->show_bursts = false;
            model->scroll = 0;
            model->packets = 0;
        },
        true);

    /* S1: device registry init (once per app run) */
    if(!app->inited) {
        subghz_devices_init();
        app->inited = true;
    }
    sw_set_step(app, 1);

    /* S2: look up the device for the chosen antenna */
    const SubGhzDevice* wanted = subghz_devices_get_by_name(device_name);
    if(!wanted) {
        sw_set_fail(app, 2);
        return;
    }
    if(app->device && app->device != wanted) {
        sw_radio_down(app);
    }
    app->device = wanted;
    sw_set_step(app, 2);

    /* S3: begin only when the device provides a begin callback.
     * INT: NULL on 1.5.1 = always ready. EXT: false = not connected. */
    if(!app->begun) {
        if(app->device->interconnect->begin) {
            if(!subghz_devices_begin(app->device)) {
                sw_set_fail(app, 3);
                return;
            }
        }
        app->begun = true;
    }
    sw_set_step(app, 3);

    /* S4: OOK 650 kHz async preset (the probe's preset) */
    subghz_devices_load_preset(app->device, FuriHalSubGhzPresetOok650Async, NULL);
    sw_set_step(app, 4);

    /* S5: tune to 433.92 MHz */
    if(subghz_devices_set_frequency(app->device, STORM_FREQ_HZ) == 0) {
        sw_set_fail(app, 5);
        return;
    }
    sw_set_step(app, 5);

    /* S6: flush, then the stock async-RX + worker path */
    subghz_devices_flush_rx(app->device);
    subghz_devices_start_async_rx(app->device, (void*)subghz_worker_rx_callback, app->worker);
    subghz_worker_start(app->worker);
    app->rx_running = true;
    sw_set_step(app, 6);

    with_view_model(app->view, StormModel* model, { model->live = true; }, true);

    furi_timer_start(app->timer, furi_ms_to_ticks(100));
    app->timer_running = true;
}

/* ---- timer / drain -------------------------------------------------------------- */

static void sw_timer_callback(void* context) {
    StormApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EVENT_TICK);
}

static void sw_drain(StormApp* app, StormModel* model) {
    while(app->ring_tail != app->ring_head) {
        Reading r = app->ring[app->ring_tail];
        app->ring_tail = (app->ring_tail + 1) % READING_RING;
        model->packets++;

        /* Find or create the sensor slot, most-recent first */
        int idx = -1;
        for(int i = 0; i < model->sensor_count; i++) {
            Sensor* s = &model->sensors[i];
            if(s->name == r.name && s->id == r.id && s->channel == r.channel) {
                idx = i;
                break;
            }
        }
        if(idx < 0) {
            if(model->sensor_count < MAX_SENSORS) {
                idx = model->sensor_count++;
                memset(&model->sensors[idx], 0, sizeof(Sensor));
                model->sensors[idx].humidity = -1;
                model->sensors[idx].name = r.name;
                model->sensors[idx].id = r.id;
                model->sensors[idx].channel = r.channel;
            } else {
                idx = MAX_SENSORS - 1; /* recycle the stalest slot */
                memset(&model->sensors[idx], 0, sizeof(Sensor));
                model->sensors[idx].humidity = -1;
                model->sensors[idx].name = r.name;
                model->sensors[idx].id = r.id;
                model->sensors[idx].channel = r.channel;
            }
        }
        Sensor s = model->sensors[idx];
        if(r.has_temp) {
            s.has_temp = true;
            s.temp_x10 = r.temp_x10;
        }
        if(r.has_hum) {
            s.has_hum = true;
            s.humidity = r.humidity;
        }
        if(r.has_extra) {
            s.has_extra = true;
            s.extra = r.extra;
        }
        s.batt_low = r.batt_low;
        s.last_tick = furi_get_tick();
        s.count++;
        /* Move to front */
        if(idx > 0) {
            memmove(&model->sensors[1], &model->sensors[0], idx * sizeof(Sensor));
        }
        model->sensors[0] = s;
    }

    while(app->bring_tail != app->bring_head) {
        Burst b = app->bring[app->bring_tail];
        app->bring_tail = (app->bring_tail + 1) % MAX_BURSTS;
        if(model->burst_count < MAX_BURSTS) model->burst_count++;
        memmove(&model->bursts[1], &model->bursts[0], (MAX_BURSTS - 1) * sizeof(Burst));
        model->bursts[0] = b;
    }
}

static bool sw_custom_event_callback(void* context, uint32_t event) {
    StormApp* app = context;

    if(event == EVENT_TICK) {
        if(app->begun && app->device) {
            app->last_rssi = subghz_devices_get_rssi(app->device);
        }
        with_view_model(
            app->view,
            StormModel* model,
            {
                model->rssi = app->last_rssi;
                if(model->live) sw_drain(app, model);
            },
            true);
        return true;
    }

    bool live = false;
    with_view_model(app->view, StormModel* model, { live = model->live; }, false);
    if(!live) return false;

    switch(event) {
    case EVENT_KEY_UP:
        with_view_model(
            app->view, StormModel* model, { if(model->scroll > 0) model->scroll--; }, true);
        return true;
    case EVENT_KEY_DOWN:
        with_view_model(
            app->view,
            StormModel* model,
            {
                uint8_t n = model->show_bursts ? model->burst_count : model->sensor_count;
                if(model->scroll + 4 < n) model->scroll++;
            },
            true);
        return true;
    case EVENT_KEY_OK:
        with_view_model(
            app->view,
            StormModel* model,
            {
                model->show_bursts = !model->show_bursts;
                model->scroll = 0;
            },
            true);
        return true;
    case EVENT_KEY_LEFT:
    case EVENT_KEY_RIGHT:
        /* Toggle antenna: stop RX, drop the radio, re-run bring-up */
        if(app->timer_running) {
            furi_timer_stop(app->timer);
            app->timer_running = false;
        }
        sw_rx_stop(app);
        sw_radio_down(app);
        app->external = !app->external;
        sw_enter_callback(app);
        return true;
    default:
        return false;
    }
}

/* ---- input via pubsub (NEVER view_set_input_callback) --------------------------- */

static void sw_input_callback(const void* message, void* context) {
    StormApp* app = context;
    const InputEvent* event = message;
    if(event->type != InputTypePress) return;

    uint32_t custom = 0;
    switch(event->key) {
    case InputKeyUp:
        custom = EVENT_KEY_UP;
        break;
    case InputKeyDown:
        custom = EVENT_KEY_DOWN;
        break;
    case InputKeyLeft:
        custom = EVENT_KEY_LEFT;
        break;
    case InputKeyRight:
        custom = EVENT_KEY_RIGHT;
        break;
    case InputKeyOk:
        custom = EVENT_KEY_OK;
        break;
    default:
        break; /* Back: the previous callbacks own it */
    }
    if(custom != 0) {
        view_dispatcher_send_custom_event(app->view_dispatcher, custom);
    }
}

/* ---- draw ------------------------------------------------------------------------ */

static void sw_fmt_temp(char* buf, size_t len, int16_t temp_x10) {
    int t = temp_x10;
    if(t < 0) {
        snprintf(buf, len, "-%d.%dC", (-t) / 10, (-t) % 10);
    } else {
        snprintf(buf, len, "%d.%dC", t / 10, t % 10);
    }
}

static void sw_draw_callback(Canvas* canvas, void* _model) {
    StormModel* model = _model;
    char buf[48];
    char tbuf[16];
    uint32_t now = furi_get_tick();

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "STORM WATCH");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 86, 10, "v1.0");
    canvas_draw_line(canvas, 0, 13, 127, 13);

    if(model->failed) {
        canvas_set_font(canvas, FontPrimary);
        snprintf(buf, sizeof(buf), "FAIL S%u", model->fail_step);
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, buf);
        canvas_set_font(canvas, FontSecondary);
        if(model->fail_step == 3 && model->external) {
            canvas_draw_str_aligned(canvas, 64, 48, AlignCenter, AlignCenter, "EXT board not found");
        } else if(model->fail_step == 2 && model->external) {
            canvas_draw_str_aligned(canvas, 64, 48, AlignCenter, AlignCenter, "EXT driver not loaded");
        } else {
            canvas_draw_str_aligned(canvas, 64, 48, AlignCenter, AlignCenter, "radio error");
        }
        canvas_draw_str_aligned(canvas, 64, 60, AlignCenter, AlignCenter, "Back = antenna menu");
        return;
    }

    if(!model->live) {
        canvas_set_font(canvas, FontPrimary);
        if(model->step == 0) {
            canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignCenter, "STARTING");
        } else {
            snprintf(buf, sizeof(buf), "STEP S%u OK", model->step);
            canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignCenter, buf);
        }
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, 54, AlignCenter, AlignCenter, "running...");
        return;
    }

    /* Status line */
    canvas_set_font(canvas, FontSecondary);
    snprintf(
        buf,
        sizeof(buf),
        "433.92 %s  RSSI %d  pkt %lu",
        model->external ? "EXT" : "INT",
        (int)model->rssi,
        (unsigned long)model->packets);
    canvas_draw_str(canvas, 2, 21, buf);

    if(!model->show_bursts) {
        if(model->sensor_count == 0) {
            canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignCenter, "listening...");
            canvas_draw_str_aligned(
                canvas, 64, 48, AlignCenter, AlignCenter, "no sensors decoded yet");
            canvas_draw_str_aligned(
                canvas, 64, 57, AlignCenter, AlignCenter, "OK = burst monitor");
        } else {
            for(int row = 0; row < 4; row++) {
                int i = model->scroll + row;
                if(i >= model->sensor_count) break;
                const Sensor* s = &model->sensors[i];
                uint32_t age = (now - s->last_tick) / 1000;
                char line[48];
                size_t pos = 0;
                pos += snprintf(line + pos, sizeof(line) - pos, "%s #%02X", s->name, s->id);
                if(s->channel) {
                    pos += snprintf(line + pos, sizeof(line) - pos, " C%u", s->channel);
                }
                if(s->has_temp) {
                    sw_fmt_temp(tbuf, sizeof(tbuf), s->temp_x10);
                    pos += snprintf(line + pos, sizeof(line) - pos, " %s", tbuf);
                }
                if(s->has_hum) {
                    pos += snprintf(line + pos, sizeof(line) - pos, " %d%%", s->humidity);
                }
                if(s->has_extra) {
                    pos += snprintf(line + pos, sizeof(line) - pos, " rain %ld", (long)s->extra);
                }
                if(s->batt_low) {
                    pos += snprintf(line + pos, sizeof(line) - pos, " bLO");
                }
                pos += snprintf(line + pos, sizeof(line) - pos, " %lus", (unsigned long)age);
                canvas_draw_str(canvas, 2, 31 + row * 9, line);
            }
            canvas_draw_str(canvas, 2, 63, "OK bursts  L/R antenna  U/D scroll");
        }
    } else {
        canvas_draw_str(canvas, 2, 30, "BURSTS (undecoded RF activity)");
        if(model->burst_count == 0) {
            canvas_draw_str_aligned(canvas, 64, 44, AlignCenter, AlignCenter, "no bursts yet");
        } else {
            for(int row = 0; row < 3; row++) {
                int i = model->scroll + row;
                if(i >= model->burst_count) break;
                const Burst* b = &model->bursts[i];
                uint32_t age = (now - b->tick) / 1000;
                snprintf(
                    buf,
                    sizeof(buf),
                    "%lums %up  %ddBm  %lus ago",
                    (unsigned long)b->dur_ms,
                    b->pulses,
                    (int)b->rssi,
                    (unsigned long)age);
                canvas_draw_str(canvas, 2, 40 + row * 9, buf);
            }
        }
        canvas_draw_str(canvas, 2, 63, "OK sensors  L/R antenna  U/D scroll");
    }
}

/* ---- navigation / lifecycle -------------------------------------------------------- */

static uint32_t sw_previous_callback(void* context) {
    StormApp* app = context;
    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
    sw_rx_stop(app);
    return MENU_VIEW_ID;
}

static uint32_t menu_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE;
}

static void sw_menu_callback(void* context, uint32_t index) {
    StormApp* app = context;
    app->external = (index == 1);
    view_dispatcher_switch_to_view(app->view_dispatcher, LISTEN_VIEW_ID);
}

static StormApp* sw_app_alloc(void) {
    StormApp* app = malloc(sizeof(StormApp));
    memset(app, 0, sizeof(StormApp));
    app->last_rssi = -120.0f;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, sw_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    /* Listen view: draw / enter / previous ONLY - deliberately no
     * view_set_input_callback anywhere in this app. */
    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(StormModel));
    view_set_draw_callback(app->view, sw_draw_callback);
    view_set_enter_callback(app->view, sw_enter_callback);
    view_set_previous_callback(app->view, sw_previous_callback);

    app->timer = furi_timer_alloc(sw_timer_callback, FuriTimerTypePeriodic, app);

    /* Worker: pair callback feeds decoders from the worker thread */
    app->worker = subghz_worker_alloc();
    subghz_worker_set_context(app->worker, app);
    subghz_worker_set_pair_callback(app->worker, sw_pair_callback);

    /* Antenna menu: stock Submenu, keys handled by the module */
    app->submenu = submenu_alloc();
    submenu_set_header(app->submenu, "Storm Watch - antenna");
    submenu_add_item(app->submenu, "433.92 MHz INT", 0, sw_menu_callback, app);
    submenu_add_item(app->submenu, "433.92 MHz EXT", 1, sw_menu_callback, app);
    submenu_set_selected_item(app->submenu, 0);
    view_set_previous_callback(submenu_get_view(app->submenu), menu_previous_callback);

    view_dispatcher_add_view(app->view_dispatcher, LISTEN_VIEW_ID, app->view);
    view_dispatcher_add_view(app->view_dispatcher, MENU_VIEW_ID, submenu_get_view(app->submenu));

    /* Keys for the listen view arrive via the input pubsub */
    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, sw_input_callback, app);

    return app;
}

static void sw_app_free(StormApp* app) {
    if(app->input_sub) {
        furi_pubsub_unsubscribe(app->input_pubsub, app->input_sub);
        app->input_sub = NULL;
    }
    if(app->input_pubsub) {
        furi_record_close(RECORD_INPUT_EVENTS);
        app->input_pubsub = NULL;
    }

    view_dispatcher_remove_view(app->view_dispatcher, LISTEN_VIEW_ID);
    view_dispatcher_remove_view(app->view_dispatcher, MENU_VIEW_ID);

    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
    sw_rx_stop(app);
    subghz_worker_free(app->worker);

    /* Stock teardown order: sleep, then end, then registry deinit */
    sw_radio_down(app);
    if(app->inited) {
        subghz_devices_deinit();
        app->inited = false;
    }

    furi_timer_free(app->timer);
    view_free(app->view);
    submenu_free(app->submenu);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    free(app);
}

int32_t storm_watch_app(void* p) {
    UNUSED(p);
    StormApp* app = sw_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, MENU_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    sw_app_free(app);
    return 0;
}
