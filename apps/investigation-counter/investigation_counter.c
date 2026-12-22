/* Investigation Counter - a tally tool for ghost hunts.
 *
 * Four categories: KNOCKS, VOICES, SHADOWS, COLD SPOTS.
 * Left/Right switches category, Up +1, Down -1 (floor 0), OK resets
 * ONLY the current category. Counts live in RAM for the session;
 * a totals line rides along the bottom. Back exits.
 *
 * Crash-safe architecture (per the Onikduls forensics): probe pattern
 * only. The single View registers draw / enter / previous callbacks
 * and nothing else. Keys arrive through the input service pubsub
 * (RECORD_INPUT_EVENTS) as view dispatcher custom events. No loop is
 * needed - the screen is purely event-driven. Lean allocation: GUI
 * record + input-events record, one small locking model, 4 KB stack,
 * no storage.
 */

#include <furi.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>

#include <stdio.h>
#include <stdlib.h>

#define COUNTER_VIEW_ID 0

#define EV_KEY_UP 101
#define EV_KEY_DOWN 102
#define EV_KEY_LEFT 103
#define EV_KEY_RIGHT 104
#define EV_KEY_OK 105

#define CAT_COUNT 4

static const char* const CATEGORIES[CAT_COUNT] = {
    "KNOCKS",
    "VOICES",
    "SHADOWS",
    "COLD SPOTS",
};

static const char* const CAT_SHORT[CAT_COUNT] = {
    "KNK",
    "VOI",
    "SHD",
    "CLD",
};

typedef struct {
    uint16_t counts[CAT_COUNT];
    uint8_t current; /* selected category */
} CounterModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
} CounterApp;

static void counter_key(CounterModel* m, uint32_t event) {
    switch(event) {
    case EV_KEY_LEFT:
        m->current = (uint8_t)((m->current + CAT_COUNT - 1) % CAT_COUNT);
        break;
    case EV_KEY_RIGHT:
        m->current = (uint8_t)((m->current + 1) % CAT_COUNT);
        break;
    case EV_KEY_UP:
        if(m->counts[m->current] < 999) m->counts[m->current]++;
        break;
    case EV_KEY_DOWN:
        if(m->counts[m->current] > 0) m->counts[m->current]--;
        break;
    case EV_KEY_OK:
        m->counts[m->current] = 0; /* reset ONLY the current category */
        break;
    default:
        break;
    }
}

static void counter_draw_callback(Canvas* canvas, void* _model) {
    CounterModel* m = _model;
    char buf[48];
    uint16_t total = 0;
    for(uint8_t i = 0; i < CAT_COUNT; i++) total = (uint16_t)(total + m->counts[i]);

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    /* Header: name + version. */
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 1, 9, "INVESTIGATION");
    canvas_draw_str_aligned(canvas, 127, 9, AlignRight, AlignBottom, "v1.0");
    canvas_draw_line(canvas, 0, 12, 127, 12);

    /* Current category, with arrows showing Left/Right moves it. */
    canvas_set_font(canvas, FontPrimary);
    snprintf(buf, sizeof(buf), "< %s >", CATEGORIES[m->current]);
    canvas_draw_str_aligned(canvas, 64, 22, AlignCenter, AlignCenter, buf);

    /* The big count. */
    snprintf(buf, sizeof(buf), "%u", m->counts[m->current]);
    canvas_set_font(canvas, FontBigNumbers);
    canvas_draw_str_aligned(canvas, 64, 40, AlignCenter, AlignCenter, buf);

    /* Totals line: every category + the grand total. */
    canvas_set_font(canvas, FontSecondary);
    snprintf(
        buf,
        sizeof(buf),
        "%s %u  %s %u  %s %u  %s %u",
        CAT_SHORT[0],
        m->counts[0],
        CAT_SHORT[1],
        m->counts[1],
        CAT_SHORT[2],
        m->counts[2],
        CAT_SHORT[3],
        m->counts[3]);
    canvas_draw_str_aligned(canvas, 64, 53, AlignCenter, AlignCenter, buf);
    snprintf(buf, sizeof(buf), "TOTAL: %u", total);
    canvas_draw_str_aligned(canvas, 2, 63, AlignLeft, AlignBottom, buf);
    canvas_draw_str_aligned(canvas, 126, 63, AlignRight, AlignBottom, "OK=RESET ^+ v-");
}

/* ---- input via pubsub ---------------------------------------------------- */

static void counter_input_callback(const void* message, void* context) {
    CounterApp* app = context;
    const InputEvent* event = message;
    uint32_t mapped = 0;

    if(event->type == InputTypePress || event->type == InputTypeRepeat) {
        switch(event->key) {
        case InputKeyUp:
            mapped = EV_KEY_UP;
            break;
        case InputKeyDown:
            mapped = EV_KEY_DOWN;
            break;
        case InputKeyLeft:
            mapped = EV_KEY_LEFT;
            break;
        case InputKeyRight:
            mapped = EV_KEY_RIGHT;
            break;
        case InputKeyOk:
            if(event->type == InputTypePress) mapped = EV_KEY_OK;
            break;
        default:
            break;
        }
    }
    /* Back is left to the view's previous callback, via the dispatcher. */
    if(mapped != 0) {
        view_dispatcher_send_custom_event(app->view_dispatcher, mapped);
    }
}

/* ---- dispatcher glue ----------------------------------------------------- */

static bool counter_custom_event_callback(void* context, uint32_t event) {
    CounterApp* app = context;
    if(event >= EV_KEY_UP && event <= EV_KEY_OK) {
        with_view_model(app->view, CounterModel* model, { counter_key(model, event); }, true);
        return true;
    }
    return false;
}

static void counter_enter_callback(void* context) {
    UNUSED(context);
    /* Counts live for the whole session; entering changes nothing. */
}

static uint32_t counter_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back leaves the app from anywhere */
}

/* ---- lifecycle ------------------------------------------------------------- */

static CounterApp* counter_app_alloc(void) {
    CounterApp* app = malloc(sizeof(CounterApp));
    app->input_pubsub = NULL;
    app->input_sub = NULL;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(
        app->view_dispatcher, counter_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(CounterModel));
    view_set_draw_callback(app->view, counter_draw_callback);
    view_set_enter_callback(app->view, counter_enter_callback);
    view_set_previous_callback(app->view, counter_previous_callback);

    with_view_model(
        app->view,
        CounterModel* model,
        {
            for(uint8_t i = 0; i < CAT_COUNT; i++) model->counts[i] = 0;
            model->current = 0;
        },
        false);

    view_dispatcher_add_view(app->view_dispatcher, COUNTER_VIEW_ID, app->view);

    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, counter_input_callback, app);

    return app;
}

static void counter_app_free(CounterApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, COUNTER_VIEW_ID);

    if(app->input_sub) {
        furi_pubsub_unsubscribe(app->input_pubsub, app->input_sub);
        app->input_sub = NULL;
    }
    if(app->input_pubsub) {
        furi_record_close(RECORD_INPUT_EVENTS);
        app->input_pubsub = NULL;
    }

    view_free(app->view);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    free(app);
}

int32_t investigation_counter_app(void* p) {
    UNUSED(p);
    CounterApp* app = counter_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, COUNTER_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    counter_app_free(app);
    return 0;
}
