/* Cam Hunter v1.0 - a DEFENSIVE hidden-camera / RF-bug scanner.
 *
 * For checking your OWN spaces for transmitting wireless devices:
 * analog wireless cameras and bugs that send video/audio over
 * sub-GHz radio leave a persistent RF carrier, and this app finds
 * that carrier and helps you walk toward it.
 *
 * HONEST LIMITS (also on the in-app About screen): it only finds
 * devices that TRANSMIT on sub-GHz radio. WiFi cameras (2.4/5 GHz),
 * wired cameras, and cameras that only record to a card are
 * invisible to it - for those, check lenses with a light.
 *
 * RECEIVE ONLY. No TX function is called anywhere in this file.
 *
 * Architecture is the surviving Band Scanner Test probe's pattern,
 * inherited via Signal Scope (the sibling app):
 *   - Menu / track picking lives in stock Submenus (the modules
 *     handle keys internally).
 *   - The sweep / track / about views register draw / enter /
 *     previous callbacks ONLY. There is NO view_set_input_callback
 *     anywhere in this app - forensics (flipper-forensics/FINDINGS.md)
 *     identified that call as the one import shared by every app
 *     that crashed Donald's Flipper ("Onikduls") and absent from the
 *     surviving probe. Keys for the custom views arrive through the
 *     input service pubsub (RECORD_INPUT_EVENTS) and are re-posted
 *     as dispatcher custom events; Back is deliberately ignored
 *     there - the views' previous callbacks own it.
 *   - Radio bring-up is the probe's exact S1-S6 sequence:
 *       S1  subghz_devices_init()          (once, flag-guarded)
 *       S2  subghz_devices_get_by_name()   ("cc1101_int"/"cc1101_ext")
 *       S3  subghz_devices_begin() - only if the device has a begin
 *           callback; INT has none on 1.5.1 (NULL = always ready),
 *           EXT has one and a false return means "board not found".
 *       S4  subghz_devices_load_preset(Ook650Async)
 *       S5  subghz_devices_set_frequency()
 *       S6  subghz_devices_flush_rx() + subghz_devices_set_rx()
 *     Failures paint "FAIL S<n>" on screen instead of crashing.
 *   - A FuriTimer drives the sweep / RSSI polling through the
 *     dispatcher's custom-event path (the probe's pattern).
 *   - Teardown (sleep, end, deinit) is flag-guarded, stock order.
 */

#include <furi.h>
#include <furi_hal.h>
#include <furi/core/pubsub.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>

#include <input/input.h>

#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>

#include <stdlib.h>
#include <string.h>

/* The SDK does not ship the EXT interconnect header; the device name
 * is a plain registry string (firmware 1.5.1, cc1101_ext driver). */
#define SUBGHZ_DEVICE_CC1101_EXT_NAME "cc1101_ext"

#define MENU_VIEW_ID  0
#define SWEEP_VIEW_ID 1
#define TRACK_MENU_ID 2
#define TRACK_VIEW_ID 3
#define ABOUT_VIEW_ID 4

#define EVENT_TICK      200
#define EVENT_KEY_UP    201
#define EVENT_KEY_DOWN  202
#define EVENT_KEY_LEFT  203
#define EVENT_KEY_RIGHT 204
#define EVENT_KEY_OK    205

#define STEP_PAINT_MS 60
#define MAX_FREQS     128
#define HISTORY_LEN   96
#define MAX_SUSPECTS  8
#define RSSI_FLOOR_DBM (-110)
#define RSSI_CEIL_DBM  (-35)
#define SUSPECT_MIN_STREAK 2

/* ---- sweep model ------------------------------------------------------ */

typedef struct {
    bool built; /* frequency table built */
    uint8_t count;
    uint32_t freq[MAX_FREQS];
    int8_t peak[MAX_FREQS]; /* best RSSI ever seen, dBm */
    int8_t last[MAX_FREQS]; /* best RSSI in the last completed sweep */
    uint8_t streak[MAX_FREQS]; /* consecutive sweeps over threshold */
    uint8_t idx; /* current sweep position */
    int8_t cur_rssi; /* live reading at idx */
    uint32_t sweep_no; /* completed sweeps */
    int8_t threshold; /* dBm */
    /* radio state mirror for the draw callback */
    uint8_t step;
    bool failed;
    uint8_t fail_step;
    bool live;
    bool external;
} SweepModel;

/* ---- track model ------------------------------------------------------ */

typedef struct {
    uint32_t freq_hz;
    float rssi;
    float peak_rssi;
    float history[HISTORY_LEN];
    uint8_t history_pos;
    uint8_t step;
    bool failed;
    uint8_t fail_step;
    bool live;
    bool external;
} TrackModel;

/* ---- about model ------------------------------------------------------ */

typedef struct {
    uint8_t page; /* 0 or 1 */
} AboutModel;

/* ---- app --------------------------------------------------------------- */

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* sweep_view;
    View* track_view;
    View* about_view;
    Submenu* menu;
    Submenu* track_menu;
    FuriTimer* timer;
    bool timer_running;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
    /* radio (shared by sweep + track, one at a time) */
    const SubGhzDevice* device;
    bool inited;
    bool begun;
    bool external; /* antenna currently in use */
    /* navigation state */
    uint32_t current_view;
    uint32_t track_return; /* view Back leaves the track view to */
    uint32_t track_freq_hz;
    /* track-menu choices (rebuilt before the menu is shown) */
    uint32_t track_choices[16];
    uint8_t track_choice_count;
} CamApp;

/* ---- frequency table ----------------------------------------------------
 * Strictly inside the CC1101 ranges: 300-348, 387-464, 779-928 MHz.
 * Spot frequencies first (the classic analog camera/bug channels and
 * remote bands), then stepped sweeps across all three ranges. */

static void sweep_build_table(SweepModel* m) {
    uint8_t n = 0;
    const uint32_t spots[] = {
        315000000, /* classic wireless cam / remote band */
        418000000, /* older analog wireless cameras */
        433920000, /* ISM workhorse */
        868350000, /* EU SRD */
        915000000, /* US ISM center */
    };
    for(size_t i = 0; i < sizeof(spots) / sizeof(spots[0]) && n < MAX_FREQS; i++) {
        m->freq[n++] = spots[i];
    }
    for(uint32_t f = 300000000; f <= 348000000 && n < MAX_FREQS; f += 3000000) {
        bool dup = false;
        for(uint8_t i = 0; i < n; i++)
            if(m->freq[i] == f) dup = true;
        if(!dup) m->freq[n++] = f;
    }
    for(uint32_t f = 390000000; f <= 462000000 && n < MAX_FREQS; f += 4000000) {
        bool dup = false;
        for(uint8_t i = 0; i < n; i++)
            if(m->freq[i] == f) dup = true;
        if(!dup) m->freq[n++] = f;
    }
    for(uint32_t f = 780000000; f <= 927000000 && n < MAX_FREQS; f += 3000000) {
        bool dup = false;
        for(uint8_t i = 0; i < n; i++)
            if(m->freq[i] == f) dup = true;
        if(!dup) m->freq[n++] = f;
    }
    m->count = n;
    for(uint8_t i = 0; i < n; i++) {
        m->peak[i] = -120;
        m->last[i] = -120;
        m->streak[i] = 0;
    }
    m->built = true;
}

/* Indices of suspect frequencies (streak >= SUSPECT_MIN_STREAK),
 * strongest peak first. Returns how many were written (<= max). */
static uint8_t sweep_suspects(const SweepModel* m, uint8_t* out_idx, uint8_t max) {
    uint8_t found = 0;
    for(uint8_t i = 0; i < m->count; i++) {
        if(m->streak[i] >= SUSPECT_MIN_STREAK) {
            /* insertion into out_idx, sorted by peak desc */
            uint8_t pos = found;
            while(pos > 0 && m->peak[out_idx[pos - 1]] < m->peak[i]) pos--;
            if(found < max) {
                uint8_t top = (found + 1 < max) ? found : (max - 1);
                for(uint8_t j = top; j > pos; j--) out_idx[j] = out_idx[j - 1];
                out_idx[pos] = i;
                if(found < max) found++;
            } else if(pos < max) {
                for(uint8_t j = max - 1; j > pos; j--) out_idx[j] = out_idx[j - 1];
                out_idx[pos] = i;
            }
        }
    }
    return found;
}

/* ---- radio helpers ------------------------------------------------------ */

static void cam_radio_down(CamApp* app) {
    if(app->begun && app->device) {
        subghz_devices_sleep(app->device);
        subghz_devices_end(app->device);
        app->begun = false;
    }
    app->device = NULL;
}

/* The probe's S1-S6 bring-up for (antenna, freq). on_step(step, failed)
 * is painted by the caller through its view model before this runs;
 * here we return 0 on success or the failed step number, and report
 * each completed step through the progress callback so the view can
 * paint it exactly like the probe did. */
typedef void (*CamStepCb)(void* context, uint8_t step, bool failed);
static uint8_t cam_radio_up(
    CamApp* app,
    bool external,
    uint32_t freq_hz,
    CamStepCb step_cb,
    void* step_ctx) {
    const char* name = external ? SUBGHZ_DEVICE_CC1101_EXT_NAME : SUBGHZ_DEVICE_CC1101_INT_NAME;

    /* S1: device registry init (once per app run) */
    if(!app->inited) {
        subghz_devices_init();
        app->inited = true;
    }
    if(step_cb) step_cb(step_ctx, 1, false);

    /* S2: device lookup; put a different begun device to sleep first */
    const SubGhzDevice* wanted = subghz_devices_get_by_name(name);
    if(!wanted) {
        if(step_cb) step_cb(step_ctx, 2, true);
        return 2;
    }
    if(app->device && app->device != wanted) {
        cam_radio_down(app);
    }
    app->device = wanted;
    app->external = external;
    if(step_cb) step_cb(step_ctx, 2, false);

    /* S3: begin only when the device provides a begin callback */
    if(!app->begun) {
        if(app->device->interconnect->begin) {
            if(!subghz_devices_begin(app->device)) {
                if(step_cb) step_cb(step_ctx, 3, true);
                return 3;
            }
        }
        app->begun = true;
    }
    if(step_cb) step_cb(step_ctx, 3, false);

    /* S4: OOK 650 kHz async preset (the probe's preset) */
    subghz_devices_load_preset(app->device, FuriHalSubGhzPresetOok650Async, NULL);
    if(step_cb) step_cb(step_ctx, 4, false);

    /* S5: tune */
    uint32_t applied = subghz_devices_set_frequency(app->device, freq_hz);
    if(applied == 0) {
        if(step_cb) step_cb(step_ctx, 5, true);
        return 5;
    }
    if(step_cb) step_cb(step_ctx, 5, false);

    /* S6: flush + RX */
    subghz_devices_flush_rx(app->device);
    subghz_devices_set_rx(app->device);
    if(step_cb) step_cb(step_ctx, 6, false);
    return 0;
}

/* Lightweight retune while already in RX (sweep hops, track tuning). */
static void cam_retune(CamApp* app, uint32_t freq_hz) {
    subghz_devices_set_frequency(app->device, freq_hz);
    subghz_devices_flush_rx(app->device);
    subghz_devices_set_rx(app->device);
}

/* ---- step painting (probe behaviour: paint, then a short pause) -------- */

typedef struct {
    CamApp* app;
    View* view;
    bool is_sweep;
} StepCtx;

static void cam_step_paint(void* context, uint8_t step, bool failed) {
    StepCtx* ctx = context;
    if(ctx->is_sweep) {
        with_view_model(
            ctx->view,
            SweepModel* model,
            {
                model->step = step;
                if(failed) {
                    model->failed = true;
                    model->fail_step = step;
                }
            },
            true);
    } else {
        with_view_model(
            ctx->view,
            TrackModel* model,
            {
                model->step = step;
                if(failed) {
                    model->failed = true;
                    model->fail_step = step;
                }
            },
            true);
    }
    furi_delay_ms(STEP_PAINT_MS);
}

/* ---- timer -------------------------------------------------------------- */

static void cam_timer_callback(void* context) {
    CamApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EVENT_TICK);
}

static void cam_timer_start(CamApp* app) {
    if(!app->timer_running) {
        furi_timer_start(app->timer, furi_ms_to_ticks(30));
        app->timer_running = true;
    }
}

static void cam_timer_stop(CamApp* app) {
    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
}

/* ---- sweep logic ---------------------------------------------------------- */

static void sweep_begin(CamApp* app) {
    StepCtx ctx = {.app = app, .view = app->sweep_view, .is_sweep = true};
    uint32_t first_freq = 0;
    with_view_model(
        app->sweep_view,
        SweepModel* model,
        {
            if(!model->built) sweep_build_table(model);
            model->step = 0;
            model->failed = false;
            model->fail_step = 0;
            model->live = false;
            model->external = app->external;
            model->idx = 0;
            model->cur_rssi = -120;
            first_freq = model->freq[0];
        },
        true);

    uint8_t fail = cam_radio_up(app, app->external, first_freq, cam_step_paint, &ctx);
    if(fail != 0) return;

    with_view_model(app->sweep_view, SweepModel* model, { model->live = true; }, true);
    cam_timer_start(app);
}

/* One timer tick = one frequency hop. Runs in the dispatcher thread
 * via the custom-event path, like the probe's RSSI polling. */
static void sweep_tick(CamApp* app) {
    bool live = false;
    with_view_model(app->sweep_view, SweepModel* model, { live = model->live; }, false);
    if(!live || !app->begun || !app->device) return;

    /* Read the current frequency (radio was tuned to it last tick),
     * two reads, keep the stronger. */
    float r1 = subghz_devices_get_rssi(app->device);
    float r2 = subghz_devices_get_rssi(app->device);
    float rssi = (r1 > r2) ? r1 : r2;

    uint32_t next_freq = 0;
    bool wrap = false;
    with_view_model(
        app->sweep_view,
        SweepModel* model,
        {
            uint8_t i = model->idx;
            int8_t v = (int8_t)rssi;
            model->cur_rssi = v;
            if(v > model->last[i]) model->last[i] = v;
            if(v > model->peak[i]) model->peak[i] = v;

            i++;
            if(i >= model->count) {
                /* Sweep complete: score every frequency. A frequency
                 * whose best reading this sweep cleared the threshold
                 * grows its streak; anything else resets to zero.
                 * last[] becomes the per-sweep record, then resets. */
                i = 0;
                wrap = true;
                model->sweep_no++;
                for(uint8_t j = 0; j < model->count; j++) {
                    if(model->last[j] >= model->threshold) {
                        if(model->streak[j] < 255) model->streak[j]++;
                    } else {
                        model->streak[j] = 0;
                    }
                    model->last[j] = -120;
                }
            }
            model->idx = i;
            next_freq = model->freq[i];
        },
        true);

    UNUSED(wrap);
    cam_retune(app, next_freq);
    furi_delay_ms(10); /* let the new frequency settle before next read */
}

/* ---- track logic ---------------------------------------------------------- */

static void track_begin(CamApp* app) {
    StepCtx ctx = {.app = app, .view = app->track_view, .is_sweep = false};
    with_view_model(
        app->track_view,
        TrackModel* model,
        {
            model->step = 0;
            model->failed = false;
            model->fail_step = 0;
            model->live = false;
            model->freq_hz = app->track_freq_hz;
            model->external = app->external;
            model->rssi = -120.0f;
            model->peak_rssi = -120.0f;
            model->history_pos = 0;
            for(size_t i = 0; i < HISTORY_LEN; i++) model->history[i] = -120.0f;
        },
        true);

    uint8_t fail = cam_radio_up(app, app->external, app->track_freq_hz, cam_step_paint, &ctx);
    if(fail != 0) return;

    with_view_model(app->track_view, TrackModel* model, { model->live = true; }, true);
    cam_timer_start(app);
}

static void track_tick(CamApp* app) {
    bool live = false;
    with_view_model(app->track_view, TrackModel* model, { live = model->live; }, false);
    if(!live || !app->begun || !app->device) return;

    float rssi = subghz_devices_get_rssi(app->device);
    with_view_model(
        app->track_view,
        TrackModel* model,
        {
            model->rssi = rssi;
            if(rssi > model->peak_rssi) model->peak_rssi = rssi;
            model->history[model->history_pos] = rssi;
            model->history_pos = (model->history_pos + 1) % HISTORY_LEN;
        },
        true);
}

static void track_retune_to(CamApp* app, uint32_t freq_hz) {
    /* Keep inside the CC1101 ranges */
    if(freq_hz < 300000000) freq_hz = 300000000;
    if(freq_hz > 928000000) freq_hz = 928000000;
    app->track_freq_hz = freq_hz;
    with_view_model(
        app->track_view,
        TrackModel* model,
        {
            model->freq_hz = freq_hz;
            model->peak_rssi = -120.0f;
            model->history_pos = 0;
            for(size_t i = 0; i < HISTORY_LEN; i++) model->history[i] = -120.0f;
        },
        true);
    if(app->begun && app->device) cam_retune(app, freq_hz);
}

/* Toggle INT/EXT while in a view: drop the radio, re-run bring-up. */
static void cam_toggle_antenna(CamApp* app, bool in_sweep) {
    cam_timer_stop(app);
    cam_radio_down(app);
    app->external = !app->external;
    if(in_sweep) {
        sweep_begin(app);
    } else {
        track_begin(app);
    }
}

/* ---- input via pubsub (NEVER view_set_input_callback) -------------------- */

static void cam_input_callback(const void* message, void* context) {
    CamApp* app = context;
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
        break; /* Back included: the previous callbacks own it */
    }
    if(custom != 0) {
        view_dispatcher_send_custom_event(app->view_dispatcher, custom);
    }
}

/* ---- custom events --------------------------------------------------------- */

static bool cam_custom_event_callback(void* context, uint32_t event) {
    CamApp* app = context;

    if(event == EVENT_TICK) {
        if(app->current_view == SWEEP_VIEW_ID) {
            sweep_tick(app);
        } else if(app->current_view == TRACK_VIEW_ID) {
            track_tick(app);
        }
        return true;
    }

    /* Keys only matter in the custom views; the stock Submenus handle
     * their own keys (and the pubsub events for them are ignored). */
    if(app->current_view == SWEEP_VIEW_ID) {
        switch(event) {
        case EVENT_KEY_UP:
            with_view_model(
                app->sweep_view,
                SweepModel* model,
                {
                    if(model->threshold < -40) model->threshold += 2;
                },
                true);
            return true;
        case EVENT_KEY_DOWN:
            with_view_model(
                app->sweep_view,
                SweepModel* model,
                {
                    if(model->threshold > -90) model->threshold -= 2;
                },
                true);
            return true;
        case EVENT_KEY_LEFT:
        case EVENT_KEY_RIGHT:
            cam_toggle_antenna(app, true);
            return true;
        case EVENT_KEY_OK: {
            /* Jump to TRACK on the strongest suspect, if any */
            uint8_t idxs[MAX_SUSPECTS];
            uint8_t n = 0;
            uint32_t freq = 0;
            with_view_model(
                app->sweep_view,
                SweepModel* model,
                {
                    n = sweep_suspects(model, idxs, MAX_SUSPECTS);
                    if(n > 0) freq = model->freq[idxs[0]];
                },
                false);
            if(n > 0) {
                cam_timer_stop(app);
                app->track_freq_hz = freq;
                app->track_return = SWEEP_VIEW_ID;
                app->current_view = TRACK_VIEW_ID;
                view_dispatcher_switch_to_view(app->view_dispatcher, TRACK_VIEW_ID);
            }
            return true;
        }
        default:
            return false;
        }
    }

    if(app->current_view == TRACK_VIEW_ID) {
        switch(event) {
        case EVENT_KEY_UP:
            track_retune_to(app, app->track_freq_hz + 100000);
            return true;
        case EVENT_KEY_DOWN:
            track_retune_to(app, app->track_freq_hz - 100000);
            return true;
        case EVENT_KEY_LEFT:
            track_retune_to(app, app->track_freq_hz - 1000000);
            return true;
        case EVENT_KEY_RIGHT:
            track_retune_to(app, app->track_freq_hz + 1000000);
            return true;
        case EVENT_KEY_OK:
            cam_toggle_antenna(app, false);
            return true;
        default:
            return false;
        }
    }

    if(app->current_view == ABOUT_VIEW_ID) {
        if(event == EVENT_KEY_OK || event == EVENT_KEY_DOWN || event == EVENT_KEY_UP ||
           event == EVENT_KEY_LEFT || event == EVENT_KEY_RIGHT) {
            with_view_model(
                app->about_view, AboutModel* model, { model->page = (model->page + 1) % 2; },
                true);
            return true;
        }
        return false;
    }

    return false;
}

/* ---- draw: shared fail screen ------------------------------------------------ */

static void cam_draw_fail(Canvas* canvas, uint8_t fail_step, bool external) {
    char buf[32];
    canvas_set_font(canvas, FontPrimary);
    snprintf(buf, sizeof(buf), "FAIL S%u", fail_step);
    canvas_draw_str_aligned(canvas, 64, 30, AlignCenter, AlignCenter, buf);
    canvas_set_font(canvas, FontSecondary);
    if(fail_step == 3 && external) {
        canvas_draw_str_aligned(canvas, 64, 44, AlignCenter, AlignCenter, "EXT board not found");
    } else if(fail_step == 2 && external) {
        canvas_draw_str_aligned(canvas, 64, 44, AlignCenter, AlignCenter, "EXT driver not loaded");
    } else {
        canvas_draw_str_aligned(canvas, 64, 44, AlignCenter, AlignCenter, "radio error");
    }
    canvas_draw_str_aligned(canvas, 64, 58, AlignCenter, AlignCenter, "Back = menu");
}

static void cam_draw_starting(Canvas* canvas, uint8_t step) {
    char buf[32];
    canvas_set_font(canvas, FontPrimary);
    if(step == 0) {
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, "STARTING");
    } else {
        snprintf(buf, sizeof(buf), "STEP S%u OK", step);
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, buf);
    }
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 50, AlignCenter, AlignCenter, "running...");
}

/* ---- draw: sweep -------------------------------------------------------------- */

static void sweep_draw_callback(Canvas* canvas, void* _model) {
    SweepModel* model = _model;
    char buf[48];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "CAM HUNTER");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignCenter, "SWEEP");
    canvas_draw_line(canvas, 0, 13, 127, 13);

    if(model->failed) {
        cam_draw_fail(canvas, model->fail_step, model->external);
        return;
    }
    if(!model->live) {
        cam_draw_starting(canvas, model->step);
        return;
    }

    /* Status line: antenna, threshold, sweep counter */
    snprintf(
        buf,
        sizeof(buf),
        "%s  THR %d  SWEEP %lu",
        model->external ? "EXT" : "INT",
        model->threshold,
        (unsigned long)model->sweep_no + 1);
    canvas_draw_str(canvas, 2, 22, buf);

    /* Current frequency + progress bar */
    uint32_t f = model->freq[model->idx];
    snprintf(
        buf, sizeof(buf), "%lu.%02lu MHz  %d dBm", f / 1000000, (f % 1000000) / 10000,
        model->cur_rssi);
    canvas_draw_str(canvas, 2, 31, buf);
    canvas_draw_frame(canvas, 74, 25, 52, 5);
    if(model->count > 0) {
        int w = (int)((model->idx * 50UL) / model->count);
        if(w > 0) canvas_draw_box(canvas, 75, 26, w, 3);
    }

    canvas_draw_line(canvas, 0, 35, 127, 35);

    /* Suspects, strongest first */
    uint8_t idxs[MAX_SUSPECTS];
    uint8_t n = sweep_suspects(model, idxs, MAX_SUSPECTS);
    if(n == 0) {
        canvas_draw_str(canvas, 2, 46, "No suspects yet.");
        canvas_draw_str(canvas, 2, 55, "A suspect = strong signal on");
        canvas_draw_str(canvas, 2, 63, "2+ sweeps in a row.");
        return;
    }
    canvas_draw_str(canvas, 2, 43, "SUSPECTS (OK = track top):");
    uint8_t lines = (n < 3) ? n : 3;
    for(uint8_t i = 0; i < lines; i++) {
        uint8_t j = idxs[i];
        uint32_t sf = model->freq[j];
        snprintf(
            buf,
            sizeof(buf),
            "%lu.%02lu MHz  %d dBm  x%u",
            sf / 1000000,
            (sf % 1000000) / 10000,
            model->peak[j],
            model->streak[j]);
        canvas_draw_str(canvas, 2, 52 + i * 8, buf);
    }
    if(n > 3) {
        snprintf(buf, sizeof(buf), "+%u more in Track menu", n - 3);
        canvas_draw_str(canvas, 84, 52, buf);
    }
}

/* ---- draw: track ----------------------------------------------------------- */

static void track_draw_callback(Canvas* canvas, void* _model) {
    TrackModel* model = _model;
    char buf[48];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "TRACK");
    canvas_set_font(canvas, FontSecondary);
    snprintf(
        buf,
        sizeof(buf),
        "%lu.%02lu MHz  %s",
        model->freq_hz / 1000000,
        (model->freq_hz % 1000000) / 10000,
        model->external ? "EXT" : "INT");
    canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignCenter, buf);
    canvas_draw_line(canvas, 0, 13, 127, 13);

    if(model->failed) {
        cam_draw_fail(canvas, model->fail_step, model->external);
        return;
    }
    if(!model->live) {
        cam_draw_starting(canvas, model->step);
        return;
    }

    /* Big RSSI */
    canvas_set_font(canvas, FontBigNumbers);
    snprintf(buf, sizeof(buf), "%d", (int)model->rssi);
    canvas_draw_str_aligned(canvas, 50, 36, AlignCenter, AlignCenter, buf);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 80, 36, "dBm");
    snprintf(buf, sizeof(buf), "peak %d", (int)model->peak_rssi);
    canvas_draw_str_aligned(canvas, 126, 22, AlignRight, AlignCenter, buf);

    /* Proximity bar: -110 (empty) .. -35 (full) */
    float clamped = model->rssi;
    if(clamped < RSSI_FLOOR_DBM) clamped = RSSI_FLOOR_DBM;
    if(clamped > RSSI_CEIL_DBM) clamped = RSSI_CEIL_DBM;
    int w = (int)((clamped - RSSI_FLOOR_DBM) * 120.0f / (RSSI_CEIL_DBM - RSSI_FLOOR_DBM));
    canvas_draw_frame(canvas, 3, 44, 122, 8);
    if(w > 0) canvas_draw_box(canvas, 4, 45, w, 6);
    /* Peak marker */
    float pc = model->peak_rssi;
    if(pc < RSSI_FLOOR_DBM) pc = RSSI_FLOOR_DBM;
    if(pc > RSSI_CEIL_DBM) pc = RSSI_CEIL_DBM;
    int px = 4 + (int)((pc - RSSI_FLOOR_DBM) * 120.0f / (RSSI_CEIL_DBM - RSSI_FLOOR_DBM));
    if(px > 124) px = 124;
    canvas_draw_line(canvas, px, 42, px, 43);

    canvas_draw_str(canvas, 2, 62, "Hotter = closer. OK: antenna");
}

/* ---- draw: about / honest limits --------------------------------------------- */

static void about_draw_callback(Canvas* canvas, void* _model) {
    AboutModel* model = _model;
    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "ABOUT / LIMITS");
    canvas_set_font(canvas, FontSecondary);
    char buf[16];
    snprintf(buf, sizeof(buf), "%u/2", model->page + 1);
    canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignCenter, buf);
    canvas_draw_line(canvas, 0, 13, 127, 13);

    if(model->page == 0) {
        canvas_draw_str(canvas, 2, 24, "CAM HUNTER v1.0");
        canvas_draw_str(canvas, 2, 34, "Finds cameras/bugs that");
        canvas_draw_str(canvas, 2, 42, "TRANSMIT on sub-GHz radio");
        canvas_draw_str(canvas, 2, 50, "by their RF energy.");
        canvas_draw_str(canvas, 2, 62, "Any key: what it can't see");
    } else {
        canvas_draw_str(canvas, 2, 24, "Cannot see WiFi cameras");
        canvas_draw_str(canvas, 2, 32, "(2.4/5 GHz), wired cameras,");
        canvas_draw_str(canvas, 2, 40, "or cameras that only");
        canvas_draw_str(canvas, 2, 48, "record to a card.");
        canvas_draw_str(canvas, 2, 58, "For those, check lenses");
        canvas_draw_str(canvas, 2, 64, "with a light.");
    }
}

/* ---- enter / previous callbacks -------------------------------------------- */

static void sweep_enter_callback(void* context) {
    CamApp* app = context;
    app->current_view = SWEEP_VIEW_ID;
    sweep_begin(app);
}

static uint32_t sweep_previous_callback(void* context) {
    CamApp* app = context;
    cam_timer_stop(app);
    app->current_view = MENU_VIEW_ID;
    return MENU_VIEW_ID;
}

static void track_enter_callback(void* context) {
    CamApp* app = context;
    app->current_view = TRACK_VIEW_ID;
    track_begin(app);
}

static uint32_t track_previous_callback(void* context) {
    CamApp* app = context;
    cam_timer_stop(app);
    app->current_view = app->track_return;
    return app->track_return;
}

static void about_enter_callback(void* context) {
    CamApp* app = context;
    app->current_view = ABOUT_VIEW_ID;
}

static uint32_t about_previous_callback(void* context) {
    CamApp* app = context;
    app->current_view = MENU_VIEW_ID;
    return MENU_VIEW_ID;
}

static uint32_t menu_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back from a menu exits / goes up */
}

/* ---- menus --------------------------------------------------------------------- */

static char track_labels[16][32];

static void track_item_callback(void* context, uint32_t index) {
    CamApp* app = context;
    if(index >= app->track_choice_count) return;
    app->track_freq_hz = app->track_choices[index];
    app->track_return = MENU_VIEW_ID;
    app->current_view = TRACK_VIEW_ID;
    view_dispatcher_switch_to_view(app->view_dispatcher, TRACK_VIEW_ID);
}

static void track_menu_build(CamApp* app) {
    submenu_reset(app->track_menu);
    app->track_choice_count = 0;

    /* Suspects first, strongest first */
    uint8_t idxs[MAX_SUSPECTS];
    uint8_t n = 0;
    uint32_t freqs[MAX_SUSPECTS];
    int8_t peaks[MAX_SUSPECTS];
    uint8_t streaks[MAX_SUSPECTS];
    with_view_model(
        app->sweep_view,
        SweepModel* model,
        {
            n = sweep_suspects(model, idxs, MAX_SUSPECTS);
            for(uint8_t i = 0; i < n; i++) {
                freqs[i] = model->freq[idxs[i]];
                peaks[i] = model->peak[idxs[i]];
                streaks[i] = model->streak[idxs[i]];
            }
        },
        false);
    for(uint8_t i = 0; i < n && app->track_choice_count < 16; i++) {
        uint8_t c = app->track_choice_count;
        snprintf(
            track_labels[c],
            sizeof(track_labels[c]),
            "%lu.%02lu MHz  %d x%u",
            freqs[i] / 1000000,
            (freqs[i] % 1000000) / 10000,
            peaks[i],
            streaks[i]);
        app->track_choices[c] = freqs[i];
        app->track_choice_count++;
    }

    /* Manual presets */
    const uint32_t presets[] = {315000000, 433920000, 868350000, 915000000};
    for(size_t i = 0; i < sizeof(presets) / sizeof(presets[0]) && app->track_choice_count < 16;
        i++) {
        uint8_t c = app->track_choice_count;
        snprintf(
            track_labels[c],
            sizeof(track_labels[c]),
            "%lu.%02lu MHz",
            presets[i] / 1000000,
            (presets[i] % 1000000) / 10000);
        app->track_choices[c] = presets[i];
        app->track_choice_count++;
    }

    for(uint8_t i = 0; i < app->track_choice_count; i++) {
        submenu_add_item(app->track_menu, track_labels[i], i, track_item_callback, app);
    }
}

static void menu_item_callback(void* context, uint32_t index) {
    CamApp* app = context;
    switch(index) {
    case 0: /* Sweep INT */
        app->external = false;
        app->current_view = SWEEP_VIEW_ID;
        view_dispatcher_switch_to_view(app->view_dispatcher, SWEEP_VIEW_ID);
        break;
    case 1: /* Sweep EXT */
        app->external = true;
        app->current_view = SWEEP_VIEW_ID;
        view_dispatcher_switch_to_view(app->view_dispatcher, SWEEP_VIEW_ID);
        break;
    case 2: /* Track a signal */
        track_menu_build(app);
        app->current_view = TRACK_MENU_ID;
        view_dispatcher_switch_to_view(app->view_dispatcher, TRACK_MENU_ID);
        break;
    case 3: /* Reset sweep data */
        with_view_model(
            app->sweep_view,
            SweepModel* model,
            {
                for(uint8_t i = 0; i < model->count; i++) {
                    model->peak[i] = -120;
                    model->last[i] = -120;
                    model->streak[i] = 0;
                }
                model->sweep_no = 0;
            },
            true);
        break;
    case 4: /* About / limits */
        app->current_view = ABOUT_VIEW_ID;
        view_dispatcher_switch_to_view(app->view_dispatcher, ABOUT_VIEW_ID);
        break;
    default:
        break;
    }
}

/* ---- alloc / free ------------------------------------------------------------ */

static CamApp* cam_app_alloc(void) {
    CamApp* app = malloc(sizeof(CamApp));
    memset(app, 0, sizeof(CamApp));
    app->current_view = MENU_VIEW_ID;
    app->track_return = MENU_VIEW_ID;
    app->track_freq_hz = 433920000;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, cam_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    /* Sweep view: draw / enter / previous ONLY (probe pattern) */
    app->sweep_view = view_alloc();
    view_set_context(app->sweep_view, app);
    view_allocate_model(app->sweep_view, ViewModelTypeLocking, sizeof(SweepModel));
    view_set_draw_callback(app->sweep_view, sweep_draw_callback);
    view_set_enter_callback(app->sweep_view, sweep_enter_callback);
    view_set_previous_callback(app->sweep_view, sweep_previous_callback);
    with_view_model(
        app->sweep_view,
        SweepModel* model,
        {
            memset(model, 0, sizeof(SweepModel));
            model->threshold = -70;
            model->cur_rssi = -120;
        },
        false);

    /* Track view: draw / enter / previous ONLY */
    app->track_view = view_alloc();
    view_set_context(app->track_view, app);
    view_allocate_model(app->track_view, ViewModelTypeLocking, sizeof(TrackModel));
    view_set_draw_callback(app->track_view, track_draw_callback);
    view_set_enter_callback(app->track_view, track_enter_callback);
    view_set_previous_callback(app->track_view, track_previous_callback);

    /* About view: draw / enter / previous ONLY */
    app->about_view = view_alloc();
    view_set_context(app->about_view, app);
    view_allocate_model(app->about_view, ViewModelTypeLocking, sizeof(AboutModel));
    view_set_draw_callback(app->about_view, about_draw_callback);
    view_set_enter_callback(app->about_view, about_enter_callback);
    view_set_previous_callback(app->about_view, about_previous_callback);
    with_view_model(
        app->about_view, AboutModel* model, { model->page = 0; }, false);

    app->timer = furi_timer_alloc(cam_timer_callback, FuriTimerTypePeriodic, app);

    /* Main menu: stock Submenu */
    app->menu = submenu_alloc();
    submenu_set_header(app->menu, "Cam Hunter v1.0");
    submenu_add_item(app->menu, "Sweep - INT antenna", 0, menu_item_callback, app);
    submenu_add_item(app->menu, "Sweep - EXT antenna", 1, menu_item_callback, app);
    submenu_add_item(app->menu, "Track a signal", 2, menu_item_callback, app);
    submenu_add_item(app->menu, "Reset sweep data", 3, menu_item_callback, app);
    submenu_add_item(app->menu, "About / limits", 4, menu_item_callback, app);
    view_set_previous_callback(submenu_get_view(app->menu), menu_previous_callback);

    /* Track menu: stock Submenu, items rebuilt on entry */
    app->track_menu = submenu_alloc();
    submenu_set_header(app->track_menu, "Track which signal?");
    view_set_previous_callback(submenu_get_view(app->track_menu), menu_previous_callback);

    view_dispatcher_add_view(app->view_dispatcher, MENU_VIEW_ID, submenu_get_view(app->menu));
    view_dispatcher_add_view(app->view_dispatcher, SWEEP_VIEW_ID, app->sweep_view);
    view_dispatcher_add_view(
        app->view_dispatcher, TRACK_MENU_ID, submenu_get_view(app->track_menu));
    view_dispatcher_add_view(app->view_dispatcher, TRACK_VIEW_ID, app->track_view);
    view_dispatcher_add_view(app->view_dispatcher, ABOUT_VIEW_ID, app->about_view);

    /* Input: subscribe to the input service pubsub. The record is a
     * FuriPubSub publishing InputEvent messages. No view input hook
     * is ever installed. */
    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, cam_input_callback, app);

    return app;
}

static void cam_app_free(CamApp* app) {
    /* Unsubscribe first: no pubsub callback may post into a dead
     * dispatcher. */
    if(app->input_sub) {
        furi_pubsub_unsubscribe(app->input_pubsub, app->input_sub);
        app->input_sub = NULL;
    }
    if(app->input_pubsub) {
        furi_record_close(RECORD_INPUT_EVENTS);
        app->input_pubsub = NULL;
    }

    view_dispatcher_remove_view(app->view_dispatcher, MENU_VIEW_ID);
    view_dispatcher_remove_view(app->view_dispatcher, SWEEP_VIEW_ID);
    view_dispatcher_remove_view(app->view_dispatcher, TRACK_MENU_ID);
    view_dispatcher_remove_view(app->view_dispatcher, TRACK_VIEW_ID);
    view_dispatcher_remove_view(app->view_dispatcher, ABOUT_VIEW_ID);

    cam_timer_stop(app);
    /* Stock teardown order: sleep, then end, then registry deinit. */
    cam_radio_down(app);
    if(app->inited) {
        subghz_devices_deinit();
        app->inited = false;
    }

    furi_timer_free(app->timer);
    view_free(app->sweep_view);
    view_free(app->track_view);
    view_free(app->about_view);
    submenu_free(app->menu);
    submenu_free(app->track_menu);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    free(app);
}

int32_t cam_hunter_app(void* p) {
    UNUSED(p);
    CamApp* app = cam_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, MENU_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    cam_app_free(app);
    return 0;
}
