/* Tempo Keeper - a musician's metronome for Flipper Zero.
 *
 * BPM 40..208. Up/Down +-1, Left/Right +-10. The screen flashes on
 * every beat; every 4th beat (the downbeat) flashes the whole screen.
 * OK starts / stops.
 *
 * Crash-safe architecture (per the Onikduls forensics): probe pattern
 * only. The single View registers draw / enter / previous callbacks
 * and nothing else. Keys arrive through the input service pubsub
 * (RECORD_INPUT_EVENTS) as view dispatcher custom events; the beat
 * loop is a FuriTimer posting custom events. Lean allocation: GUI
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

#define TEMPO_VIEW_ID 0

#define EV_TICK 100
#define EV_KEY_UP 101
#define EV_KEY_DOWN 102
#define EV_KEY_LEFT 103
#define EV_KEY_RIGHT 104
#define EV_KEY_OK 105

#define TICK_MS 10
#define FLASH_TICKS 9 /* ~90 ms flash */

#define BPM_MIN 40
#define BPM_MAX 208
#define BPM_DEFAULT 120

typedef enum {
    TS_TITLE = 0,
    TS_MAIN,
} TempoState;

typedef struct {
    uint8_t state;
    uint16_t bpm;
    bool playing;
    uint16_t tick_in_beat; /* 10 ms ticks since the last beat */
    uint8_t flash_ticks; /* ticks left on the current flash */
    uint8_t beat_in_bar; /* 0..3, 0 = downbeat */
    bool flash_accent; /* current flash is the downbeat flash */
    uint32_t tick;
} TempoModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriTimer* timer;
    bool timer_running;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
} TempoApp;

static uint16_t beat_period_ticks(uint16_t bpm) {
    /* 60000 ms per minute / bpm / 10 ms per tick = 6000 / bpm. */
    return (uint16_t)(6000u / bpm);
}

static void tempo_tick(TempoModel* m) {
    m->tick++;
    if(m->state != TS_MAIN) return;
    if(m->flash_ticks > 0) m->flash_ticks--;
    if(!m->playing) return;

    m->tick_in_beat++;
    if(m->tick_in_beat >= beat_period_ticks(m->bpm)) {
        m->tick_in_beat = 0;
        m->flash_accent = (m->beat_in_bar == 0);
        m->flash_ticks = FLASH_TICKS;
        m->beat_in_bar = (uint8_t)((m->beat_in_bar + 1) % 4);
    }
}

static void tempo_key(TempoModel* m, uint32_t event) {
    if(m->state == TS_TITLE) {
        if(event == EV_KEY_OK) {
            m->state = TS_MAIN;
            m->playing = true;
            m->tick_in_beat = beat_period_ticks(m->bpm); /* beat at once */
            m->beat_in_bar = 0;
        }
        return;
    }
    switch(event) {
    case EV_KEY_UP:
        if(m->bpm < BPM_MAX) m->bpm++;
        break;
    case EV_KEY_DOWN:
        if(m->bpm > BPM_MIN) m->bpm--;
        break;
    case EV_KEY_RIGHT:
        m->bpm = (uint16_t)(m->bpm + 10);
        if(m->bpm > BPM_MAX) m->bpm = BPM_MAX;
        break;
    case EV_KEY_LEFT:
        if(m->bpm <= BPM_MIN + 10) {
            m->bpm = BPM_MIN;
        } else {
            m->bpm = (uint16_t)(m->bpm - 10);
        }
        break;
    case EV_KEY_OK:
        m->playing = !m->playing;
        if(m->playing) {
            m->tick_in_beat = beat_period_ticks(m->bpm);
            m->beat_in_bar = 0;
        } else {
            m->flash_ticks = 0;
        }
        break;
    default:
        break;
    }
    if(m->tick_in_beat > beat_period_ticks(m->bpm)) {
        m->tick_in_beat = beat_period_ticks(m->bpm);
    }
}

static void draw_title(Canvas* canvas) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 12, AlignCenter, AlignCenter, "TEMPO KEEPER");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 21, AlignCenter, AlignCenter, "v1.0");

    /* A little metronome: pyramid, swinging arm, weight. */
    canvas_draw_line(canvas, 64, 30, 50, 56);
    canvas_draw_line(canvas, 64, 30, 78, 56);
    canvas_draw_line(canvas, 50, 56, 78, 56);
    canvas_draw_line(canvas, 64, 33, 74, 52);
    canvas_draw_disc(canvas, 71, 47, 2);

    canvas_draw_str_aligned(canvas, 64, 62, AlignCenter, AlignBottom, "OK = START THE BEAT");
}

static void draw_main(Canvas* canvas, const TempoModel* m) {
    char buf[16];
    bool accent_flash = m->playing && (m->flash_ticks > 0) && m->flash_accent;
    bool beat_flash = m->playing && (m->flash_ticks > 0) && !m->flash_accent;

    if(accent_flash) {
        canvas_draw_box(canvas, 0, 0, 128, 64);
        canvas_set_color(canvas, ColorWhite);
    }

    /* Beat lamp: a plain flash dot for normal beats. */
    if(beat_flash) {
        canvas_draw_disc(canvas, 64, 9, 5);
    } else if(accent_flash) {
        canvas_draw_disc(canvas, 64, 9, 5);
    } else {
        canvas_draw_circle(canvas, 64, 9, 5);
    }

    /* Big BPM readout. */
    snprintf(buf, sizeof(buf), "%u", m->bpm);
    canvas_set_font(canvas, FontBigNumbers);
    canvas_draw_str_aligned(canvas, 64, 36, AlignCenter, AlignCenter, buf);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 47, AlignCenter, AlignCenter, "BPM");

    /* Four beat dots; the current beat is filled. */
    for(uint8_t i = 0; i < 4; i++) {
        int x = 46 + i * 12;
        if(m->playing && (i == (uint8_t)((m->beat_in_bar + 3) % 4))) {
            canvas_draw_disc(canvas, x, 54, 3);
        } else {
            canvas_draw_circle(canvas, x, 54, 3);
        }
    }

    canvas_draw_str_aligned(
        canvas, 64, 63, AlignCenter, AlignBottom, m->playing ? "OK=STOP ^v +-1 <> +-10" : "OK=START ^v +-1 <> +-10");
    canvas_set_color(canvas, ColorBlack);
}

static void tempo_draw_callback(Canvas* canvas, void* _model) {
    TempoModel* m = _model;
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    if(m->state == TS_TITLE) {
        draw_title(canvas);
    } else {
        draw_main(canvas, m);
    }
}

/* ---- input via pubsub ---------------------------------------------------- */

static void tempo_input_callback(const void* message, void* context) {
    TempoApp* app = context;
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

static void tempo_timer_callback(void* context) {
    TempoApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EV_TICK);
}

static bool tempo_custom_event_callback(void* context, uint32_t event) {
    TempoApp* app = context;
    if(event == EV_TICK) {
        with_view_model(app->view, TempoModel* model, { tempo_tick(model); }, true);
        return true;
    }
    if(event >= EV_KEY_UP && event <= EV_KEY_OK) {
        with_view_model(app->view, TempoModel* model, { tempo_key(model, event); }, true);
        return true;
    }
    return false;
}

static void tempo_enter_callback(void* context) {
    TempoApp* app = context;
    with_view_model(
        app->view,
        TempoModel* model,
        {
            model->state = TS_TITLE;
            model->playing = false;
            model->flash_ticks = 0;
        },
        true);
    furi_timer_start(app->timer, furi_ms_to_ticks(TICK_MS));
    app->timer_running = true;
}

static uint32_t tempo_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back leaves the app from anywhere */
}

/* ---- lifecycle ------------------------------------------------------------- */

static TempoApp* tempo_app_alloc(void) {
    TempoApp* app = malloc(sizeof(TempoApp));
    app->timer_running = false;
    app->input_pubsub = NULL;
    app->input_sub = NULL;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, tempo_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(TempoModel));
    view_set_draw_callback(app->view, tempo_draw_callback);
    view_set_enter_callback(app->view, tempo_enter_callback);
    view_set_previous_callback(app->view, tempo_previous_callback);

    with_view_model(
        app->view,
        TempoModel* model,
        {
            model->state = TS_TITLE;
            model->bpm = BPM_DEFAULT;
            model->playing = false;
            model->tick_in_beat = 0;
            model->flash_ticks = 0;
            model->beat_in_bar = 0;
            model->flash_accent = false;
            model->tick = 0;
        },
        false);

    app->timer = furi_timer_alloc(tempo_timer_callback, FuriTimerTypePeriodic, app);

    view_dispatcher_add_view(app->view_dispatcher, TEMPO_VIEW_ID, app->view);

    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, tempo_input_callback, app);

    return app;
}

static void tempo_app_free(TempoApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, TEMPO_VIEW_ID);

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

int32_t tempo_keeper_app(void* p) {
    UNUSED(p);
    TempoApp* app = tempo_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, TEMPO_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    tempo_app_free(app);
    return 0;
}
