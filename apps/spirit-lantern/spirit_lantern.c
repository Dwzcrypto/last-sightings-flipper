/* Spirit Lantern - a paranormal investigation light for Flipper Zero.
 *
 * Modes: Steady, Candle Flicker, Strobe and SOS (automatic Morse loop).
 *
 * Crash-safe architecture (per the Onikduls forensics): this app uses
 * the probe pattern only. Its single View registers draw / enter /
 * previous callbacks and nothing else. Keys arrive through the input
 * service pubsub (RECORD_INPUT_EVENTS) and are translated into view
 * dispatcher custom events; the animation loop is a FuriTimer posting
 * custom events. Lean allocation: GUI record + input-events record,
 * one small locking model, 4 KB stack, no storage.
 */

#include <furi.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>

#include <stdio.h>
#include <stdlib.h>

#define LANTERN_VIEW_ID 0

#define EV_TICK 100
#define EV_KEY_UP 101
#define EV_KEY_DOWN 102
#define EV_KEY_LEFT 103
#define EV_KEY_RIGHT 104
#define EV_KEY_OK 105

#define TICK_MS 20

typedef enum {
    MODE_STEADY = 0,
    MODE_CANDLE,
    MODE_STROBE,
    MODE_SOS,
    MODE_COUNT,
} LanternMode;

typedef enum {
    LS_TITLE = 0,
    LS_LIGHT,
} LanternState;

typedef struct {
    uint8_t state;
    uint8_t mode;
    uint8_t brightness; /* Steady: 20..100 */
    uint8_t candle_base; /* Candle: 40..100 */
    uint8_t candle_level; /* Candle: current flicker output */
    uint8_t strobe_hz; /* Strobe: 1..12 */
    uint16_t sos_unit_ms; /* SOS: 120..320 ms per Morse unit */
    bool paused; /* Strobe / SOS freeze */
    bool lamp_on; /* current output phase */
    uint32_t mode_ms; /* ms since mode start (frozen while paused) */
    uint16_t sos_elapsed_ms; /* ms inside the current SOS segment */
    uint8_t sos_index; /* current SOS segment */
    uint8_t flicker_ticks; /* ticks until the next flicker update */
    uint32_t rng;
    uint32_t tick;
} LanternModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriTimer* timer;
    bool timer_running;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
} LanternApp;

/* SOS as (on/off, units) segments: ... --- ... then a long gap. */
static const bool SOS_ON[18] = {
    true, false, true, false, true, false, /* . . . */
    true, false, true, false, true, false, /* - - - */
    true, false, true, false, true, false, /* . . . */
};
static const uint8_t SOS_UNITS[18] = {
    1, 1, 1, 1, 1, 3, /* dot dot dot, letter gap */
    3, 1, 3, 1, 3, 3, /* dash dash dash, letter gap */
    1, 1, 1, 1, 1, 7, /* dot dot dot, repeat gap */
};

static uint8_t rng_next(LanternModel* m) {
    m->rng = m->rng * 1664525u + 1013904223u;
    return (uint8_t)(m->rng >> 24);
}

static void mode_reset(LanternModel* m) {
    m->mode_ms = 0;
    m->paused = false;
    m->sos_index = 0;
    m->sos_elapsed_ms = 0;
    m->lamp_on = true;
    m->candle_level = m->candle_base;
    m->flicker_ticks = 0;
}

static void lantern_tick(LanternModel* m) {
    m->tick++;
    if(m->state != LS_LIGHT) return;

    switch(m->mode) {
    case MODE_STEADY:
        m->lamp_on = true;
        break;
    case MODE_CANDLE: {
        m->lamp_on = true;
        if(m->flicker_ticks > 0) {
            m->flicker_ticks--;
            break;
        }
        m->flicker_ticks = 4; /* new flicker value every ~100 ms */
        int target = (int)m->candle_base + (int)(rng_next(m) % 29) - 18;
        if((rng_next(m) % 16) == 0) target -= 22; /* occasional deep dip */
        if(target < 25) target = 25;
        if(target > 100) target = 100;
        /* Ease toward the target so the flame breathes, not blinks. */
        int cur = (int)m->candle_level;
        m->candle_level = (uint8_t)(cur + (target - cur) / 2);
        break;
    }
    case MODE_STROBE: {
        if(!m->paused) m->mode_ms += TICK_MS;
        uint32_t period = 1000u / m->strobe_hz;
        uint32_t phase = m->mode_ms % period;
        m->lamp_on = phase < (period / 2);
        break;
    }
    case MODE_SOS: {
        if(!m->paused) {
            m->sos_elapsed_ms = (uint16_t)(m->sos_elapsed_ms + TICK_MS);
            uint16_t seg_ms = (uint16_t)(SOS_UNITS[m->sos_index] * m->sos_unit_ms);
            while(m->sos_elapsed_ms >= seg_ms) {
                m->sos_elapsed_ms = (uint16_t)(m->sos_elapsed_ms - seg_ms);
                m->sos_index = (uint8_t)((m->sos_index + 1) % 18);
                seg_ms = (uint16_t)(SOS_UNITS[m->sos_index] * m->sos_unit_ms);
            }
        }
        m->lamp_on = SOS_ON[m->sos_index];
        break;
    }
    default:
        break;
    }
}

static void adjust_up(LanternModel* m) {
    switch(m->mode) {
    case MODE_STEADY:
        if(m->brightness < 100) m->brightness = (uint8_t)(m->brightness + 5);
        break;
    case MODE_CANDLE:
        if(m->candle_base < 100) m->candle_base = (uint8_t)(m->candle_base + 5);
        break;
    case MODE_STROBE:
        if(m->strobe_hz < 12) m->strobe_hz++;
        break;
    case MODE_SOS:
        /* Up = faster SOS (shorter Morse unit). */
        if(m->sos_unit_ms > 120) m->sos_unit_ms = (uint16_t)(m->sos_unit_ms - 20);
        break;
    default:
        break;
    }
}

static void adjust_down(LanternModel* m) {
    switch(m->mode) {
    case MODE_STEADY:
        if(m->brightness > 20) m->brightness = (uint8_t)(m->brightness - 5);
        break;
    case MODE_CANDLE:
        if(m->candle_base > 40) m->candle_base = (uint8_t)(m->candle_base - 5);
        break;
    case MODE_STROBE:
        if(m->strobe_hz > 1) m->strobe_hz--;
        break;
    case MODE_SOS:
        if(m->sos_unit_ms < 320) m->sos_unit_ms = (uint16_t)(m->sos_unit_ms + 20);
        break;
    default:
        break;
    }
}

static void lantern_key(LanternModel* m, uint32_t event) {
    if(m->state == LS_TITLE) {
        if(event == EV_KEY_OK) {
            m->state = LS_LIGHT;
            mode_reset(m);
        }
        return;
    }
    switch(event) {
    case EV_KEY_LEFT:
        m->mode = (uint8_t)((m->mode + MODE_COUNT - 1) % MODE_COUNT);
        mode_reset(m);
        break;
    case EV_KEY_RIGHT:
        m->mode = (uint8_t)((m->mode + 1) % MODE_COUNT);
        mode_reset(m);
        break;
    case EV_KEY_UP:
        adjust_up(m);
        break;
    case EV_KEY_DOWN:
        adjust_down(m);
        break;
    case EV_KEY_OK:
        if(m->mode == MODE_STROBE || m->mode == MODE_SOS) {
            m->paused = !m->paused;
        }
        break;
    default:
        break;
    }
}

static uint8_t effective_brightness(const LanternModel* m) {
    if(!m->lamp_on) return 0;
    switch(m->mode) {
    case MODE_STEADY:
    case MODE_STROBE:
        return m->brightness;
    case MODE_CANDLE:
        return m->candle_level;
    case MODE_SOS:
        return 100;
    default:
        return 100;
    }
}

static void draw_dither(Canvas* canvas, uint8_t brightness) {
    if(brightness >= 100) return;
    /* Sparse black speckle thins the white field to fake dimming on a
     * 1-bit screen: the dimmer the setting, the denser the speckle. */
    uint8_t deficit = (uint8_t)(100 - brightness);
    for(int y = 0; y < 64; y += 3) {
        for(int x = 0; x < 128; x += 3) {
            uint8_t hash = (uint8_t)((x * 37 + y * 61) % 100);
            if(hash < (deficit * 3) / 4) {
                canvas_draw_dot(canvas, x, y);
            }
        }
    }
}

static void draw_title(Canvas* canvas, const LanternModel* m) {
    UNUSED(m);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 10, AlignCenter, AlignCenter, "SPIRIT LANTERN");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 19, AlignCenter, AlignCenter, "v1.0");

    /* A little lantern: handle, cap, glass, flame. */
    canvas_draw_circle(canvas, 64, 27, 3);
    canvas_draw_frame(canvas, 54, 31, 20, 4);
    canvas_draw_frame(canvas, 56, 35, 16, 18);
    canvas_draw_line(canvas, 64, 40, 61, 47);
    canvas_draw_line(canvas, 64, 40, 67, 47);
    canvas_draw_disc(canvas, 64, 48, 2);
    canvas_draw_frame(canvas, 54, 53, 20, 3);

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 62, AlignCenter, AlignBottom, "OK=LIGHT  <> MODE  ^v ADJUST");
}

static void draw_light(Canvas* canvas, const LanternModel* m) {
    char buf[40];
    uint8_t bright = effective_brightness(m);

    if(!m->lamp_on) {
        canvas_set_color(canvas, ColorBlack);
        canvas_draw_box(canvas, 0, 0, 128, 64);
        canvas_set_color(canvas, ColorWhite);
    } else {
        draw_dither(canvas, bright);
    }

    /* Status strip along the bottom, always legible. */
    if(!m->lamp_on) {
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_box(canvas, 0, 54, 128, 10);
        canvas_set_color(canvas, ColorBlack);
    }
    canvas_set_font(canvas, FontSecondary);
    switch(m->mode) {
    case MODE_STEADY:
        snprintf(buf, sizeof(buf), "STEADY %u%%", m->brightness);
        break;
    case MODE_CANDLE:
        snprintf(buf, sizeof(buf), "CANDLE %u%% ~%u%%", m->candle_base, m->candle_level);
        break;
    case MODE_STROBE:
        snprintf(buf, sizeof(buf), "STROBE %uHz %u%%", m->strobe_hz, m->brightness);
        break;
    case MODE_SOS:
        snprintf(buf, sizeof(buf), "SOS %ums/unit", m->sos_unit_ms);
        break;
    default:
        buf[0] = '\0';
        break;
    }
    canvas_draw_str(canvas, 2, 62, buf);
    if(m->paused) {
        canvas_draw_str_aligned(canvas, 126, 62, AlignRight, AlignBottom, "PAUSED");
    } else if(m->mode == MODE_STROBE || m->mode == MODE_SOS) {
        canvas_draw_str_aligned(canvas, 126, 62, AlignRight, AlignBottom, "OK=PAUSE");
    }
    canvas_set_color(canvas, ColorBlack);
}

static void lantern_draw_callback(Canvas* canvas, void* _model) {
    LanternModel* m = _model;
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    if(m->state == LS_TITLE) {
        draw_title(canvas, m);
    } else {
        draw_light(canvas, m);
    }
}

/* ---- input via pubsub ---------------------------------------------------- */

static void lantern_input_callback(const void* message, void* context) {
    LanternApp* app = context;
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

static void lantern_timer_callback(void* context) {
    LanternApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EV_TICK);
}

static bool lantern_custom_event_callback(void* context, uint32_t event) {
    LanternApp* app = context;
    if(event == EV_TICK) {
        with_view_model(app->view, LanternModel* model, { lantern_tick(model); }, true);
        return true;
    }
    if(event >= EV_KEY_UP && event <= EV_KEY_OK) {
        with_view_model(app->view, LanternModel* model, { lantern_key(model, event); }, true);
        return true;
    }
    return false;
}

static void lantern_enter_callback(void* context) {
    LanternApp* app = context;
    with_view_model(
        app->view,
        LanternModel* model,
        {
            model->state = LS_TITLE;
            model->mode = MODE_STEADY;
            model->paused = false;
            model->lamp_on = true;
        },
        true);
    furi_timer_start(app->timer, furi_ms_to_ticks(TICK_MS));
    app->timer_running = true;
}

static uint32_t lantern_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back leaves the app from anywhere */
}

/* ---- lifecycle ------------------------------------------------------------- */

static LanternApp* lantern_app_alloc(void) {
    LanternApp* app = malloc(sizeof(LanternApp));
    app->timer_running = false;
    app->input_pubsub = NULL;
    app->input_sub = NULL;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, lantern_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(LanternModel));
    view_set_draw_callback(app->view, lantern_draw_callback);
    view_set_enter_callback(app->view, lantern_enter_callback);
    view_set_previous_callback(app->view, lantern_previous_callback);

    with_view_model(
        app->view,
        LanternModel* model,
        {
            model->state = LS_TITLE;
            model->mode = MODE_STEADY;
            model->brightness = 100;
            model->candle_base = 85;
            model->candle_level = 85;
            model->strobe_hz = 4;
            model->sos_unit_ms = 200;
            model->paused = false;
            model->lamp_on = true;
            model->mode_ms = 0;
            model->sos_elapsed_ms = 0;
            model->sos_index = 0;
            model->flicker_ticks = 0;
            model->tick = 0;
            model->rng = furi_get_tick() ^ 0x4C414E54u; /* "LANT" */
        },
        false);

    app->timer = furi_timer_alloc(lantern_timer_callback, FuriTimerTypePeriodic, app);

    view_dispatcher_add_view(app->view_dispatcher, LANTERN_VIEW_ID, app->view);

    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, lantern_input_callback, app);

    return app;
}

static void lantern_app_free(LanternApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, LANTERN_VIEW_ID);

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

int32_t spirit_lantern_app(void* p) {
    UNUSED(p);
    LanternApp* app = lantern_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, LANTERN_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    lantern_app_free(app);
    return 0;
}
