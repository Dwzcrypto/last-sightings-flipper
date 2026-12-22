/* The Oracle - a paranormal Magic 8-Ball for Flipper Zero.
 *
 * Think of a question, press OK, the fog swirls for about a second,
 * and one of 16 ghostly answers appears. OK asks again, Back exits.
 *
 * Crash-safe architecture (per the Onikduls forensics): probe pattern
 * only. The single View registers draw / enter / previous callbacks
 * and nothing else. Keys arrive through the input service pubsub
 * (RECORD_INPUT_EVENTS) as view dispatcher custom events; the swirl
 * animation is a FuriTimer posting custom events. Lean allocation:
 * GUI record + input-events record, one small locking model, 4 KB
 * stack, no storage.
 */

#include <furi.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>

#include <stdio.h>
#include <stdlib.h>

#define ORACLE_VIEW_ID 0

#define EV_TICK 100
#define EV_KEY_OK 105

#define TICK_MS 50
#define SWIRL_TICKS 20 /* 20 x 50 ms = ~1 second of fog */

typedef enum {
    OS_TITLE = 0,
    OS_SWIRL,
    OS_ANSWER,
} OracleState;

typedef struct {
    uint8_t state;
    uint8_t swirl_ticks;
    uint8_t answer; /* index into ANSWERS */
    uint32_t rng;
    uint32_t tick;
} OracleModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriTimer* timer;
    bool timer_running;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
} OracleApp;

typedef struct {
    const char* line1;
    const char* line2;
} OracleAnswer;

static const OracleAnswer ANSWERS[16] = {
    {"THE SPIRITS SAY", "YES"},
    {"THE VEIL IS THIN", "- YES"},
    {"NO.", "NOT THIS TIME"},
    {"ASK AGAIN", "AT MIDNIGHT"},
    {"SOMETHING STANDS", "BEHIND YOU"},
    {"THE ANSWER IS", "BURIED. YES."},
    {"THE COLD SPOT", "SAYS NO"},
    {"YES - BUT AT", "A PRICE"},
    {"THE KNOCKING", "MEANS YES"},
    {"DO NOT ASK", "THE DARK THAT"},
    {"UNCLEAR...", "THE FOG THICKENS"},
    {"SHE WHISPERS", "YES"},
    {"THREE KNOCKS:", "NO"},
    {"THE MIRROR", "SAYS MAYBE"},
    {"IT IS ALREADY", "HAPPENING. YES."},
    {"WHEN THE LIGHT", "FLICKERS - NO"},
};

static uint32_t rng_next(OracleModel* m) {
    m->rng = m->rng * 1664525u + 1013904223u;
    return m->rng >> 16;
}

static void oracle_ask(OracleModel* m) {
    m->answer = (uint8_t)(rng_next(m) % 16);
    m->swirl_ticks = 0;
    m->state = OS_SWIRL;
}

static void oracle_tick(OracleModel* m) {
    m->tick++;
    if(m->state == OS_SWIRL) {
        m->swirl_ticks++;
        if(m->swirl_ticks >= SWIRL_TICKS) {
            m->state = OS_ANSWER;
        }
    }
}

static void oracle_key(OracleModel* m, uint32_t event) {
    if(event != EV_KEY_OK) return;
    if(m->state == OS_TITLE || m->state == OS_ANSWER) {
        oracle_ask(m);
    }
    /* OK during the swirl is ignored - the spirits are thinking. */
}

static void draw_ball(Canvas* canvas) {
    /* The oracle's orb on its little stand. */
    canvas_draw_circle(canvas, 64, 26, 15);
    canvas_draw_line(canvas, 52, 44, 76, 44);
    canvas_draw_line(canvas, 56, 44, 54, 49);
    canvas_draw_line(canvas, 72, 44, 74, 49);
    canvas_draw_line(canvas, 54, 49, 74, 49);
}

static void draw_title(Canvas* canvas) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 8, AlignCenter, AlignCenter, "THE ORACLE");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 16, AlignCenter, AlignCenter, "v1.0");
    draw_ball(canvas);
    canvas_draw_str_aligned(canvas, 64, 56, AlignCenter, AlignCenter, "ASK. THEN PRESS OK.");
    canvas_draw_str_aligned(canvas, 64, 63, AlignCenter, AlignBottom, "IT KNOWS THINGS");
}

static void draw_swirl(Canvas* canvas, OracleModel* m) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 8, AlignCenter, AlignCenter, "THE ORACLE");
    draw_ball(canvas);

    /* Fog: speckles churn inside the orb, faster as the answer nears. */
    for(uint8_t i = 0; i < 42; i++) {
        uint32_t r = rng_next(m);
        int dx = (int)(r % 25) - 12;
        int dy = (int)((r >> 8) % 25) - 12;
        if((dx * dx + dy * dy) < 169) {
            canvas_draw_dot(canvas, 64 + dx, 26 + dy);
        }
    }
    /* A ring that closes in as the swirl finishes. */
    uint8_t r = (uint8_t)(14 - (m->swirl_ticks * 10) / SWIRL_TICKS);
    if(r > 3) canvas_draw_circle(canvas, 64, 26, r);

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 58, AlignCenter, AlignCenter, "THE SPIRITS STIR...");
}

static void draw_answer(Canvas* canvas, const OracleModel* m) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 8, AlignCenter, AlignCenter, "THE ORACLE");
    draw_ball(canvas);
    /* A small 8 in the orb, like the classic toy. */
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 29, AlignCenter, AlignCenter, "8");

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 53, AlignCenter, AlignCenter, ANSWERS[m->answer].line1);
    canvas_draw_str_aligned(canvas, 64, 62, AlignCenter, AlignBottom, ANSWERS[m->answer].line2);
}

static void oracle_draw_callback(Canvas* canvas, void* _model) {
    OracleModel* m = _model;
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    switch(m->state) {
    case OS_TITLE:
        draw_title(canvas);
        break;
    case OS_SWIRL:
        draw_swirl(canvas, m);
        break;
    case OS_ANSWER:
        draw_answer(canvas, m);
        break;
    default:
        break;
    }
}

/* ---- input via pubsub ---------------------------------------------------- */

static void oracle_input_callback(const void* message, void* context) {
    OracleApp* app = context;
    const InputEvent* event = message;
    uint32_t mapped = 0;

    if(event->type == InputTypePress && event->key == InputKeyOk) {
        mapped = EV_KEY_OK;
    }
    /* Back is left to the view's previous callback, via the dispatcher. */
    if(mapped != 0) {
        view_dispatcher_send_custom_event(app->view_dispatcher, mapped);
    }
}

/* ---- dispatcher glue ----------------------------------------------------- */

static void oracle_timer_callback(void* context) {
    OracleApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EV_TICK);
}

static bool oracle_custom_event_callback(void* context, uint32_t event) {
    OracleApp* app = context;
    if(event == EV_TICK) {
        with_view_model(app->view, OracleModel* model, { oracle_tick(model); }, true);
        return true;
    }
    if(event == EV_KEY_OK) {
        with_view_model(app->view, OracleModel* model, { oracle_key(model, event); }, true);
        return true;
    }
    return false;
}

static void oracle_enter_callback(void* context) {
    OracleApp* app = context;
    with_view_model(
        app->view,
        OracleModel* model,
        {
            model->state = OS_TITLE;
            model->swirl_ticks = 0;
        },
        true);
    furi_timer_start(app->timer, furi_ms_to_ticks(TICK_MS));
    app->timer_running = true;
}

static uint32_t oracle_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back leaves the app from anywhere */
}

/* ---- lifecycle ------------------------------------------------------------- */

static OracleApp* oracle_app_alloc(void) {
    OracleApp* app = malloc(sizeof(OracleApp));
    app->timer_running = false;
    app->input_pubsub = NULL;
    app->input_sub = NULL;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, oracle_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(OracleModel));
    view_set_draw_callback(app->view, oracle_draw_callback);
    view_set_enter_callback(app->view, oracle_enter_callback);
    view_set_previous_callback(app->view, oracle_previous_callback);

    with_view_model(
        app->view,
        OracleModel* model,
        {
            model->state = OS_TITLE;
            model->swirl_ticks = 0;
            model->answer = 0;
            model->tick = 0;
            model->rng = furi_get_tick() ^ 0x4F524143u; /* "ORAC" */
        },
        false);

    app->timer = furi_timer_alloc(oracle_timer_callback, FuriTimerTypePeriodic, app);

    view_dispatcher_add_view(app->view_dispatcher, ORACLE_VIEW_ID, app->view);

    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, oracle_input_callback, app);

    return app;
}

static void oracle_app_free(OracleApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, ORACLE_VIEW_ID);

    if(app->input_sub) {
        furi_pubsub_unsubscribe(app->input_pubsub, app->input_sub);
        app->input_sub = NULL;
    }
    if(app->input_pubsub) {
        furi_record_close(RECORD_INPUT_EVENTS);
        app->input_pubsub = NULL;
    }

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

int32_t the_oracle_app(void* p) {
    UNUSED(p);
    OracleApp* app = oracle_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, ORACLE_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    oracle_app_free(app);
    return 0;
}
