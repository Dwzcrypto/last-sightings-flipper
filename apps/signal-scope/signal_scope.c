/* Signal Scope - a receive-only Sub-GHz RSSI analyzer.
 *
 * Built directly on the Band Scanner Test probe - the one Sub-GHz
 * build proven to run on Donald's Flipper ("Onikduls", official
 * firmware 1.5.1) - and on Band Scanner Lite v1.1's structure:
 *
 *   - Band + antenna picking lives in a stock Submenu (the module
 *     handles keys internally). Eight items: 315 / 433.92 / 868 /
 *     915 MHz, each on the internal CC1101 (INT) and on the external
 *     CC1101 board on GPIO (EXT, Donald's Kasiin module).
 *   - The scope view is the probe's view: it registers draw / enter /
 *     previous callbacks ONLY. There is NO view_set_input_callback
 *     anywhere in this app - forensics (flipper-forensics/FINDINGS.md)
 *     identified that call as the one import shared by every app
 *     that crashed Onikduls and absent from the surviving probe.
 *   - The radio bring-up in the enter callback is the probe's exact
 *     S1-S6 sequence, including its step-paint pauses:
 *       S1  subghz_devices_init()          (once, flag-guarded)
 *       S2  subghz_devices_get_by_name()   ("cc1101_int"/"cc1101_ext")
 *       S3  subghz_devices_begin() - only if the device has a begin
 *           callback; the internal CC1101 has none on 1.5.1 and a
 *           NULL begin means "always ready" (stock semantics). The
 *           external board HAS a begin callback (it powers the board
 *           up), so for EXT a false return means "board not found".
 *       S4  subghz_devices_load_preset(Ook650Async)
 *       S5  subghz_devices_set_frequency()
 *       S6  subghz_devices_flush_rx() + subghz_devices_set_rx()
 *   - A FuriTimer polls subghz_devices_get_rssi() through the
 *     dispatcher's custom-event path (the probe's pattern) and the
 *     draw callback renders the live value plus a bar-graph history.
 *   - RECEIVE ONLY: no TX function is called anywhere in this file.
 *   - Back from the scope stops the timer and returns to the menu
 *     (Lite v1.1's pattern); radio teardown (sleep, end, deinit)
 *     happens in app free, flag-guarded, in the stock order.
 *
 * Buffers are small fixed locals or live in the heap-allocated view
 * model. App stack is the probe's 4 KB.
 */

#include <furi.h>
#include <furi_hal.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>

#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>

#include <stdlib.h>
#include <string.h>

/* The SDK does not ship the EXT interconnect header; the device name
 * is a plain registry string (firmware 1.5.1, cc1101_ext driver). */
#define SUBGHZ_DEVICE_CC1101_EXT_NAME "cc1101_ext"

#define SCOPE_VIEW_ID 0
#define MENU_VIEW_ID  1
#define SCOPE_EVENT_RSSI 100
#define STEP_PAINT_MS 60
#define HISTORY_LEN 96
#define RSSI_FLOOR_DBM (-110)
#define RSSI_CEIL_DBM  (-35)

typedef struct {
    const char* label; /* submenu + header text */
    const char* device_name;
    bool external;
    uint32_t freq_hz;
} ScopeBand;

static const ScopeBand scope_bands[] = {
    {"315 MHz INT", SUBGHZ_DEVICE_CC1101_INT_NAME, false, 315000000},
    {"433.92 MHz INT", SUBGHZ_DEVICE_CC1101_INT_NAME, false, 433920000},
    {"868 MHz INT", SUBGHZ_DEVICE_CC1101_INT_NAME, false, 868350000},
    {"915 MHz INT", SUBGHZ_DEVICE_CC1101_INT_NAME, false, 915000000},
    {"315 MHz EXT", SUBGHZ_DEVICE_CC1101_EXT_NAME, true, 315000000},
    {"433.92 MHz EXT", SUBGHZ_DEVICE_CC1101_EXT_NAME, true, 433920000},
    {"868 MHz EXT", SUBGHZ_DEVICE_CC1101_EXT_NAME, true, 868350000},
    {"915 MHz EXT", SUBGHZ_DEVICE_CC1101_EXT_NAME, true, 915000000},
};
#define SCOPE_BAND_COUNT (sizeof(scope_bands) / sizeof(scope_bands[0]))
#define SCOPE_DEFAULT_BAND 1 /* 433.92 INT - the probe's own band */

typedef struct {
    uint8_t step; /* last completed step, 0 = none yet */
    bool failed;
    uint8_t fail_step;
    bool live; /* S6 done, RSSI polling */
    float rssi;
    float peak_rssi;
    uint8_t band_index;
    float history[HISTORY_LEN];
    uint8_t history_pos; /* next write slot (ring buffer) */
} ScopeModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    Submenu* submenu;
    FuriTimer* timer;
    const SubGhzDevice* device;
    bool inited; /* subghz_devices_init() returned */
    bool begun; /* device begun (or begin == NULL, stock semantics) */
    bool timer_running;
    uint8_t band_index; /* chosen in the submenu */
} ScopeApp;

/* ---- model helpers ---------------------------------------------------- */

static void scope_set_step(ScopeApp* app, uint8_t step) {
    with_view_model(app->view, ScopeModel* model, { model->step = step; }, true);
    /* Give the GUI thread a beat to actually paint the new step code
     * before the next (possibly fatal) call runs. (Probe behaviour.) */
    furi_delay_ms(STEP_PAINT_MS);
}

static void scope_set_fail(ScopeApp* app, uint8_t step) {
    with_view_model(
        app->view,
        ScopeModel* model,
        {
            model->failed = true;
            model->fail_step = step;
        },
        true);
    furi_delay_ms(STEP_PAINT_MS);
}

/* ---- radio teardown (stock order, flag-guarded) ------------------------ */

static void scope_radio_down(ScopeApp* app) {
    if(app->begun && app->device) {
        subghz_devices_sleep(app->device);
        subghz_devices_end(app->device);
        app->begun = false;
    }
    app->device = NULL;
}

/* ---- step sequence (runs in the view enter callback) ------------------- */

static void scope_enter_callback(void* context) {
    ScopeApp* app = context;
    const ScopeBand* band = &scope_bands[app->band_index];

    with_view_model(
        app->view,
        ScopeModel* model,
        {
            model->step = 0;
            model->failed = false;
            model->fail_step = 0;
            model->live = false;
            model->rssi = -120.0f;
            model->peak_rssi = -120.0f;
            model->band_index = app->band_index;
            model->history_pos = 0;
            for(size_t i = 0; i < HISTORY_LEN; i++) model->history[i] = -120.0f;
        },
        true);

    /* S1: device registry init (once per app run) */
    if(!app->inited) {
        subghz_devices_init();
        app->inited = true;
    }
    scope_set_step(app, 1);

    /* S2: look up the device for the chosen antenna. If a different
     * device is currently begun, put it to sleep first. */
    const SubGhzDevice* wanted = subghz_devices_get_by_name(band->device_name);
    if(!wanted) {
        scope_set_fail(app, 2);
        return;
    }
    if(app->device && app->device != wanted) {
        scope_radio_down(app);
    }
    app->device = wanted;
    scope_set_step(app, 2);

    /* S3: begin, only when the device provides a begin callback.
     * INT: begin is NULL on 1.5.1 -> "always ready", skip the call.
     * EXT: begin exists and powers the board; false = not connected. */
    if(!app->begun) {
        if(app->device->interconnect->begin) {
            if(!subghz_devices_begin(app->device)) {
                scope_set_fail(app, 3);
                return;
            }
        }
        app->begun = true;
    }
    scope_set_step(app, 3);

    /* S4: load the OOK 650 kHz async preset (the probe's preset) */
    subghz_devices_load_preset(app->device, FuriHalSubGhzPresetOok650Async, NULL);
    scope_set_step(app, 4);

    /* S5: tune; the call returns the applied frequency */
    uint32_t applied = subghz_devices_set_frequency(app->device, band->freq_hz);
    if(applied == 0) {
        scope_set_fail(app, 5);
        return;
    }
    scope_set_step(app, 5);

    /* S6: flush and enter RX */
    subghz_devices_flush_rx(app->device);
    subghz_devices_set_rx(app->device);
    scope_set_step(app, 6);

    with_view_model(app->view, ScopeModel* model, { model->live = true; }, true);

    furi_timer_start(app->timer, furi_ms_to_ticks(100));
    app->timer_running = true;
}

/* ---- timer / RSSI ------------------------------------------------------- */

static void scope_timer_callback(void* context) {
    ScopeApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, SCOPE_EVENT_RSSI);
}

static bool scope_custom_event_callback(void* context, uint32_t event) {
    ScopeApp* app = context;
    if(event == SCOPE_EVENT_RSSI) {
        if(app->begun && app->device) {
            float rssi = subghz_devices_get_rssi(app->device);
            with_view_model(
                app->view,
                ScopeModel* model,
                {
                    model->rssi = rssi;
                    if(rssi > model->peak_rssi) model->peak_rssi = rssi;
                    model->history[model->history_pos] = rssi;
                    model->history_pos = (model->history_pos + 1) % HISTORY_LEN;
                },
                true);
        }
        return true;
    }
    return false;
}

/* ---- draw ---------------------------------------------------------------- */

static void scope_draw_callback(Canvas* canvas, void* _model) {
    ScopeModel* model = _model;
    char buf[40];
    const ScopeBand* band = &scope_bands[model->band_index];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "SIGNAL SCOPE");
    canvas_draw_line(canvas, 0, 13, 127, 13);

    if(model->failed) {
        canvas_set_font(canvas, FontPrimary);
        snprintf(buf, sizeof(buf), "FAIL S%u", model->fail_step);
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, buf);
        canvas_set_font(canvas, FontSecondary);
        if(model->fail_step == 3 && band->external) {
            canvas_draw_str_aligned(
                canvas, 64, 48, AlignCenter, AlignCenter, "EXT board not found");
        } else if(model->fail_step == 2 && band->external) {
            canvas_draw_str_aligned(
                canvas, 64, 48, AlignCenter, AlignCenter, "EXT driver not loaded");
        } else {
            canvas_draw_str_aligned(canvas, 64, 48, AlignCenter, AlignCenter, "radio error");
        }
        canvas_draw_str_aligned(canvas, 64, 60, AlignCenter, AlignCenter, "Back = bands");
        return;
    }

    if(model->live) {
        /* Header line: band + antenna */
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, 21, AlignCenter, AlignCenter, band->label);

        /* Big current RSSI */
        canvas_set_font(canvas, FontBigNumbers);
        snprintf(buf, sizeof(buf), "%d", (int)model->rssi);
        canvas_draw_str_aligned(canvas, 52, 40, AlignCenter, AlignCenter, buf);
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str(canvas, 82, 40, "dBm");

        /* Peak hold */
        snprintf(buf, sizeof(buf), "peak %d", (int)model->peak_rssi);
        canvas_draw_str(canvas, 96, 21, buf);

        /* Bar graph: oldest -> newest, left -> right. Graph area is
         * x 8..104, baseline y 61, max height 16 px. */
        const int graph_base = 61;
        const int graph_h = 16;
        canvas_draw_line(canvas, 8, graph_base, 104, graph_base);
        for(size_t i = 0; i < HISTORY_LEN; i++) {
            float v = model->history[(model->history_pos + i) % HISTORY_LEN];
            if(v <= -119.0f) continue; /* unwritten slot */
            float clamped = v;
            if(clamped < RSSI_FLOOR_DBM) clamped = RSSI_FLOOR_DBM;
            if(clamped > RSSI_CEIL_DBM) clamped = RSSI_CEIL_DBM;
            int h = (int)((clamped - RSSI_FLOOR_DBM) * graph_h / (RSSI_CEIL_DBM - RSSI_FLOOR_DBM));
            if(h < 1) h = 1;
            canvas_draw_line(canvas, 8 + (int)i, graph_base - h, 8 + (int)i, graph_base - 1);
        }
        canvas_draw_str(canvas, 108, graph_base, "-35");
        canvas_draw_str(canvas, 106, graph_base - graph_h + 3, "-110");
        return;
    }

    /* Mid-sequence: show the last completed step */
    canvas_set_font(canvas, FontPrimary);
    if(model->step == 0) {
        canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignCenter, "STARTING");
    } else {
        snprintf(buf, sizeof(buf), "STEP S%u OK", model->step);
        canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignCenter, buf);
    }
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 54, AlignCenter, AlignCenter, "running...");
}

/* ---- navigation / lifecycle ---------------------------------------------- */

static uint32_t scope_previous_callback(void* context) {
    ScopeApp* app = context;
    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
    return MENU_VIEW_ID; /* Back returns to the band menu */
}

static uint32_t menu_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back from the menu exits */
}

static void scope_band_callback(void* context, uint32_t index) {
    ScopeApp* app = context;
    app->band_index = (uint8_t)index;
    view_dispatcher_switch_to_view(app->view_dispatcher, SCOPE_VIEW_ID);
}

static ScopeApp* scope_app_alloc(void) {
    ScopeApp* app = malloc(sizeof(ScopeApp));
    app->device = NULL;
    app->inited = false;
    app->begun = false;
    app->timer_running = false;
    app->band_index = SCOPE_DEFAULT_BAND;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, scope_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    /* Scope view: the probe's view. Draw / enter / previous ONLY -
     * deliberately no view_set_input_callback anywhere. */
    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(ScopeModel));
    view_set_draw_callback(app->view, scope_draw_callback);
    view_set_enter_callback(app->view, scope_enter_callback);
    view_set_previous_callback(app->view, scope_previous_callback);

    with_view_model(
        app->view,
        ScopeModel* model,
        {
            model->step = 0;
            model->failed = false;
            model->fail_step = 0;
            model->live = false;
            model->rssi = -120.0f;
            model->peak_rssi = -120.0f;
            model->band_index = SCOPE_DEFAULT_BAND;
            model->history_pos = 0;
            for(size_t i = 0; i < HISTORY_LEN; i++) model->history[i] = -120.0f;
        },
        false);

    app->timer = furi_timer_alloc(scope_timer_callback, FuriTimerTypePeriodic, app);

    /* Band menu: stock Submenu, keys handled by the module itself */
    app->submenu = submenu_alloc();
    submenu_set_header(app->submenu, "Band + antenna (RX only)");
    for(size_t i = 0; i < SCOPE_BAND_COUNT; i++) {
        submenu_add_item(app->submenu, scope_bands[i].label, i, scope_band_callback, app);
    }
    submenu_set_selected_item(app->submenu, SCOPE_DEFAULT_BAND);
    view_set_previous_callback(submenu_get_view(app->submenu), menu_previous_callback);

    view_dispatcher_add_view(app->view_dispatcher, SCOPE_VIEW_ID, app->view);
    view_dispatcher_add_view(app->view_dispatcher, MENU_VIEW_ID, submenu_get_view(app->submenu));
    return app;
}

static void scope_app_free(ScopeApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, SCOPE_VIEW_ID);
    view_dispatcher_remove_view(app->view_dispatcher, MENU_VIEW_ID);

    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
    /* Stock teardown order: sleep, then end, then registry deinit. */
    scope_radio_down(app);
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

int32_t signal_scope_app(void* p) {
    UNUSED(p);
    ScopeApp* app = scope_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, MENU_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    scope_app_free(app);
    return 0;
}
