/* Tracker Sniff - an honest BLE tracker detector.
 *
 * THE HONEST PART FIRST: on official firmware 1.5.1 (API 88.2),
 * apps CANNOT scan Bluetooth advertisements. This was verified
 * against the SDK symbol table before a line of this app was
 * written: the exported BLE API is peripheral-only (GATT profiles,
 * the serial/HID services the phone app uses). There is no GAP
 * observer role, no scan start/stop, and no HCI access exported to
 * external apps - the system BT service owns the radio, and it does
 * not share what it hears. An app that claimed to list nearby
 * AirTags on this firmware would be faking it, so this one doesn't.
 *
 * What this app actually does:
 *   - STATUS page: the only live BLE data an app may read - the
 *     state of the Flipper's OWN Bluetooth link (stack up? link to
 *     the phone app up? live link RSSI via furi_hal_bt_get_rssi).
 *     Labeled for exactly what it is: your phone link, not a
 *     tracker scan.
 *   - WHY page: the API wall, explained in plain words.
 *   - GUIDE page: how tracker detection really works today (the
 *     trackers themselves betray themselves, and both phone OSes
 *     already listen for them), and what to do if you find one.
 *
 * Architecture follows the family rules: the single view registers
 * draw / enter / previous ONLY (no view_set_input_callback
 * anywhere - that call is the crash suspect from the Onikduls
 * forensics), keys arrive via the input pubsub, and a FuriTimer
 * drives refresh through custom events.
 */

#include <furi.h>
#include <furi_hal.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>

#include <furi/core/pubsub.h>
#include <input/input.h>

#include <stdlib.h>
#include <string.h>

#define SNIFF_VIEW_ID 0

#define EVENT_TICK      100
#define EVENT_KEY_UP    101
#define EVENT_KEY_DOWN  102
#define EVENT_KEY_LEFT  103
#define EVENT_KEY_RIGHT 104

#define PAGE_STATUS 0
#define PAGE_WHY    1
#define PAGE_GUIDE  2
#define PAGE_COUNT  3

#define GUIDE_LINES_VISIBLE 6

typedef struct {
    bool bt_active;
    bool bt_alive;
    float link_rssi;
    uint8_t page;
    uint8_t scroll;
} SniffModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriTimer* timer;
    bool timer_running;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
} SniffApp;

static const char* const why_lines[] = {
    "BLE ad scanning is not",
    "exposed to apps on",
    "official firmware 1.5.1.",
    "",
    "Checked in the SDK symbol",
    "table (API 88.2):",
    "- no GAP observer role",
    "- no scan start/stop calls",
    "- no HCI command access",
    "",
    "Apps only get BLE as a",
    "peripheral (profiles for",
    "the phone app). The system",
    "BT service owns the radio",
    "and does not share what",
    "it hears.",
    "",
    "So no app on this firmware",
    "- including this one - can",
    "list nearby AirTags or",
    "Tiles. Anyone's app that",
    "claims otherwise is",
    "making the list up.",
};
#define WHY_LINE_COUNT (sizeof(why_lines) / sizeof(why_lines[0]))

static const char* const guide_lines[] = {
    "HOW TRACKER DETECTION",
    "ACTUALLY WORKS",
    "",
    "An AirTag separated from",
    "its owner plays a sound",
    "after 8-24 hours. Move it",
    "around - motion wakes it.",
    "",
    "iPhone: alerts you itself.",
    "Android: Settings > Safety",
    "> Unknown tracker alerts",
    "(Android 14+), or Apple's",
    "free Tracker Detect app.",
    "",
    "IF YOU FIND ONE",
    "- Check bag linings, coat",
    "  pockets, car wheel",
    "  wells, under seats.",
    "- AirTag battery: push and",
    "  twist the steel back,",
    "  pop the CR2032 out - it",
    "  stops transmitting.",
    "- Foil wrap also silences",
    "  it in a pinch.",
    "- If you feel unsafe, hand",
    "  it to police - it has a",
    "  serial number inside.",
    "",
    "This app's STATUS page",
    "only monitors the",
    "Flipper's own phone link.",
};
#define GUIDE_LINE_COUNT (sizeof(guide_lines) / sizeof(guide_lines[0]))

/* ---- timer / events ------------------------------------------------------------- */

static void sniff_timer_callback(void* context) {
    SniffApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EVENT_TICK);
}

static bool sniff_custom_event_callback(void* context, uint32_t event) {
    SniffApp* app = context;

    if(event == EVENT_TICK) {
        bool active = furi_hal_bt_is_active();
        bool alive = furi_hal_bt_is_alive();
        float rssi = (active && alive) ? furi_hal_bt_get_rssi() : 0.0f;
        with_view_model(
            app->view,
            SniffModel* model,
            {
                model->bt_active = active;
                model->bt_alive = alive;
                model->link_rssi = rssi;
            },
            true);
        return true;
    }

    switch(event) {
    case EVENT_KEY_LEFT:
        with_view_model(
            app->view,
            SniffModel* model,
            {
                model->page = (model->page + PAGE_COUNT - 1) % PAGE_COUNT;
                model->scroll = 0;
            },
            true);
        return true;
    case EVENT_KEY_RIGHT:
        with_view_model(
            app->view,
            SniffModel* model,
            {
                model->page = (model->page + 1) % PAGE_COUNT;
                model->scroll = 0;
            },
            true);
        return true;
    case EVENT_KEY_UP:
        with_view_model(
            app->view, SniffModel* model, { if(model->scroll > 0) model->scroll--; }, true);
        return true;
    case EVENT_KEY_DOWN:
        with_view_model(
            app->view,
            SniffModel* model,
            {
                size_t total = (model->page == PAGE_WHY) ? WHY_LINE_COUNT :
                               (model->page == PAGE_GUIDE) ? GUIDE_LINE_COUNT :
                                                             0;
                if(total > (size_t)GUIDE_LINES_VISIBLE &&
                   (size_t)model->scroll + GUIDE_LINES_VISIBLE < total)
                    model->scroll++;
            },
            true);
        return true;
    default:
        return false;
    }
}

/* ---- input via pubsub (NEVER view_set_input_callback) ----------------------------- */

static void sniff_input_callback(const void* message, void* context) {
    SniffApp* app = context;
    const InputEvent* event = message;
    if(event->type != InputTypePress && event->type != InputTypeRepeat) return;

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
    default:
        break; /* OK unused; Back: the previous callback owns it */
    }
    if(custom != 0) {
        view_dispatcher_send_custom_event(app->view_dispatcher, custom);
    }
}

/* ---- draw --------------------------------------------------------------------------- */

static void sniff_draw_text_page(
    Canvas* canvas,
    const char* const* lines,
    size_t count,
    uint8_t scroll,
    const char* footer) {
    canvas_set_font(canvas, FontSecondary);
    for(int row = 0; row < GUIDE_LINES_VISIBLE; row++) {
        size_t i = (size_t)scroll + row;
        if(i >= count) break;
        canvas_draw_str(canvas, 3, 25 + row * 8, lines[i]);
    }
    canvas_draw_str(canvas, 3, 63, footer);
}

static void sniff_draw_callback(Canvas* canvas, void* _model) {
    SniffModel* model = _model;
    char buf[40];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "TRACKER SNIFF");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 92, 10, "v1.0");
    canvas_draw_line(canvas, 0, 13, 127, 13);

    if(model->page == PAGE_STATUS) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str(canvas, 2, 24, "BLE AD SCANNING:");
        canvas_draw_str(canvas, 2, 34, "NOT AVAILABLE");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str(canvas, 2, 43, "on official firmware  (L/R = pages)");

        canvas_draw_line(canvas, 0, 47, 127, 47);
        snprintf(buf, sizeof(buf), "Flipper BLE stack: %s", model->bt_active ? "UP" : "DOWN");
        canvas_draw_str(canvas, 2, 55, buf);
        if(model->bt_active && model->bt_alive) {
            snprintf(buf, sizeof(buf), "Phone link: UP  RSSI %d dBm", (int)model->link_rssi);
        } else {
            snprintf(buf, sizeof(buf), "Phone link: DOWN (not a tracker scan)");
        }
        canvas_draw_str(canvas, 2, 63, buf);
    } else if(model->page == PAGE_WHY) {
        sniff_draw_text_page(canvas, why_lines, WHY_LINE_COUNT, model->scroll, "U/D scroll   L/R page");
    } else {
        sniff_draw_text_page(canvas, guide_lines, GUIDE_LINE_COUNT, model->scroll, "U/D scroll   L/R page");
    }

}

/* ---- lifecycle ------------------------------------------------------------------------- */

static void sniff_enter_callback(void* context) {
    SniffApp* app = context;
    furi_timer_start(app->timer, furi_ms_to_ticks(500));
    app->timer_running = true;
    /* Prime the model immediately */
    sniff_custom_event_callback(app, EVENT_TICK);
}

static uint32_t sniff_previous_callback(void* context) {
    SniffApp* app = context;
    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
    return VIEW_NONE;
}

static SniffApp* sniff_app_alloc(void) {
    SniffApp* app = malloc(sizeof(SniffApp));
    memset(app, 0, sizeof(SniffApp));

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, sniff_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    /* Draw / enter / previous ONLY - no view_set_input_callback. */
    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(SniffModel));
    view_set_draw_callback(app->view, sniff_draw_callback);
    view_set_enter_callback(app->view, sniff_enter_callback);
    view_set_previous_callback(app->view, sniff_previous_callback);

    app->timer = furi_timer_alloc(sniff_timer_callback, FuriTimerTypePeriodic, app);

    view_dispatcher_add_view(app->view_dispatcher, SNIFF_VIEW_ID, app->view);

    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, sniff_input_callback, app);

    return app;
}

static void sniff_app_free(SniffApp* app) {
    if(app->input_sub) {
        furi_pubsub_unsubscribe(app->input_pubsub, app->input_sub);
        app->input_sub = NULL;
    }
    if(app->input_pubsub) {
        furi_record_close(RECORD_INPUT_EVENTS);
        app->input_pubsub = NULL;
    }

    view_dispatcher_remove_view(app->view_dispatcher, SNIFF_VIEW_ID);
    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
    furi_timer_free(app->timer);
    view_free(app->view);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    free(app);
}

int32_t tracker_sniff_app(void* p) {
    UNUSED(p);
    SniffApp* app = sniff_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, SNIFF_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    sniff_app_free(app);
    return 0;
}
