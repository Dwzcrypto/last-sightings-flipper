/* Serpent Run - classic snake, Last Sightings flavor, for Flipper Zero.
 *
 * A serpent slithers a walled graveyard eating SOULS. Every soul makes
 * it longer and faster. The tombstone walls kill. So does its own tail.
 *
 * Crash-safe architecture (per the Onikduls forensics): this app uses
 * the probe pattern only. Its single View registers draw / enter /
 * previous callbacks and nothing else. Keys arrive through the input
 * service pubsub (RECORD_INPUT_EVENTS) and are translated into view
 * dispatcher custom events; the game loop is a FuriTimer posting
 * custom events. Lean allocation: GUI record + input-events record,
 * one small locking model, 4 KB stack, no storage (high score is RAM).
 */

#include <furi.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>

#include <stdio.h>
#include <stdlib.h>

#define SERPENT_VIEW_ID 0

#define EV_TICK 100
#define EV_KEY_UP 101
#define EV_KEY_DOWN 102
#define EV_KEY_LEFT 103
#define EV_KEY_RIGHT 104
#define EV_KEY_OK 105

#define TICK_MS 25

#define GRID_W 30
#define GRID_H 14
#define CELL 4
#define FIELD_OX 4 /* 4 + 30*4 = 124 */
#define FIELD_OY 8 /* 8 + 14*4 = 64 */
#define MAX_LEN ((GRID_W - 2) * (GRID_H - 2))

#define COUNTDOWN_TICKS 120 /* 3 seconds at 25 ms */

typedef enum {
    DIR_UP = 0,
    DIR_DOWN,
    DIR_LEFT,
    DIR_RIGHT,
} Dir;

static const int8_t DIR_DX[4] = {0, 0, -1, 1};
static const int8_t DIR_DY[4] = {-1, 1, 0, 0};

typedef enum {
    SS_TITLE = 0,
    SS_COUNTDOWN,
    SS_PLAY,
    SS_OVER,
} SerpentState;

typedef struct {
    uint8_t state;
    uint8_t snake_x[MAX_LEN];
    uint8_t snake_y[MAX_LEN];
    uint16_t len;
    uint8_t dir;
    uint8_t next_dir;
    uint8_t food_x;
    uint8_t food_y;
    uint16_t score;
    uint16_t hi;
    uint16_t souls;
    uint16_t countdown_ticks;
    uint8_t step_ticks;
    uint32_t tick;
    uint32_t rng;
} SerpentModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriTimer* timer;
    bool timer_running;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
} SerpentApp;

static uint8_t rng_next(SerpentModel* m) {
    m->rng = m->rng * 1664525u + 1013904223u;
    return (uint8_t)(m->rng >> 24);
}

static bool on_snake(const SerpentModel* m, uint8_t x, uint8_t y, uint16_t skip_tail) {
    for(uint16_t i = 0; i + skip_tail < m->len; i++) {
        if(m->snake_x[i] == x && m->snake_y[i] == y) return true;
    }
    return false;
}

static void spawn_food(SerpentModel* m) {
    for(uint16_t tries = 0; tries < 200; tries++) {
        uint8_t x = (uint8_t)(1 + (rng_next(m) % (GRID_W - 2)));
        uint8_t y = (uint8_t)(1 + (rng_next(m) % (GRID_H - 2)));
        if(!on_snake(m, x, y, 0)) {
            m->food_x = x;
            m->food_y = y;
            return;
        }
    }
    /* Nearly full board: first free interior cell wins. */
    for(uint8_t y = 1; y < GRID_H - 1; y++) {
        for(uint8_t x = 1; x < GRID_W - 1; x++) {
            if(!on_snake(m, x, y, 0)) {
                m->food_x = x;
                m->food_y = y;
                return;
            }
        }
    }
}

static void reset_run(SerpentModel* m) {
    m->len = 5;
    m->dir = DIR_RIGHT;
    m->next_dir = DIR_RIGHT;
    for(uint16_t i = 0; i < m->len; i++) {
        m->snake_x[i] = (uint8_t)(10 - i);
        m->snake_y[i] = 7;
    }
    m->score = 0;
    m->souls = 0;
    m->step_ticks = 0;
    spawn_food(m);
}

static void start_game(SerpentModel* m) {
    reset_run(m);
    m->countdown_ticks = 0;
    m->state = SS_COUNTDOWN;
}

static uint8_t step_period(const SerpentModel* m) {
    /* 150 ms per step at the start, 75 ms at full speed. */
    uint16_t faster = m->souls / 4;
    if(faster > 3) faster = 3;
    return (uint8_t)(6 - faster);
}

static void serpent_step(SerpentModel* m) {
    m->dir = m->next_dir;
    int nx = (int)m->snake_x[0] + DIR_DX[m->dir];
    int ny = (int)m->snake_y[0] + DIR_DY[m->dir];

    /* Tombstone walls kill. */
    if(nx <= 0 || ny <= 0 || nx >= GRID_W - 1 || ny >= GRID_H - 1) {
        m->state = SS_OVER;
        return;
    }

    bool eats = ((uint8_t)nx == m->food_x && (uint8_t)ny == m->food_y);

    /* Self-bite kills. The tail cell is safe when not eating, because
     * the tail is about to move out of it. */
    if(on_snake(m, (uint8_t)nx, (uint8_t)ny, eats ? 0 : 1)) {
        m->state = SS_OVER;
        return;
    }

    if(eats) {
        if(m->len >= MAX_LEN) {
            m->state = SS_OVER; /* the graveyard is full - a win, really */
            return;
        }
        /* Grow: shift everything down, new head lands, tail stays. */
        for(uint16_t i = m->len; i > 0; i--) {
            m->snake_x[i] = m->snake_x[i - 1];
            m->snake_y[i] = m->snake_y[i - 1];
        }
        m->len++;
        m->score = (uint16_t)(m->score + 10);
        if(m->score > m->hi) m->hi = m->score;
        m->souls++;
        m->snake_x[0] = (uint8_t)nx;
        m->snake_y[0] = (uint8_t)ny;
        spawn_food(m);
    } else {
        for(uint16_t i = m->len - 1; i > 0; i--) {
            m->snake_x[i] = m->snake_x[i - 1];
            m->snake_y[i] = m->snake_y[i - 1];
        }
        m->snake_x[0] = (uint8_t)nx;
        m->snake_y[0] = (uint8_t)ny;
    }
}

static void serpent_tick(SerpentModel* m) {
    m->tick++;
    switch(m->state) {
    case SS_COUNTDOWN:
        m->countdown_ticks++;
        if(m->countdown_ticks >= COUNTDOWN_TICKS) {
            m->state = SS_PLAY;
            m->step_ticks = 0;
        }
        break;
    case SS_PLAY:
        m->step_ticks++;
        if(m->step_ticks >= step_period(m)) {
            m->step_ticks = 0;
            serpent_step(m);
        }
        break;
    default:
        break;
    }
}

static void queue_dir(SerpentModel* m, uint8_t dir) {
    /* Judge the turn against the direction of travel, so a fast
     * double-turn can never reverse the serpent into itself. */
    if(dir == (uint8_t)(m->dir ^ 1)) return;
    if(dir == m->dir && m->next_dir == m->dir) return;
    m->next_dir = dir;
}

static void serpent_key(SerpentModel* m, uint32_t event) {
    switch(m->state) {
    case SS_TITLE:
        if(event == EV_KEY_OK) start_game(m);
        break;
    case SS_OVER:
        if(event == EV_KEY_OK) start_game(m);
        break;
    case SS_COUNTDOWN:
    case SS_PLAY:
        if(event == EV_KEY_UP) {
            queue_dir(m, DIR_UP);
        } else if(event == EV_KEY_DOWN) {
            queue_dir(m, DIR_DOWN);
        } else if(event == EV_KEY_LEFT) {
            queue_dir(m, DIR_LEFT);
        } else if(event == EV_KEY_RIGHT) {
            queue_dir(m, DIR_RIGHT);
        }
        break;
    default:
        break;
    }
}

/* ---- drawing --------------------------------------------------------------- */

static void draw_banner(Canvas* canvas, const char* line1, const char* line2) {
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_box(canvas, 14, 18, 100, 30);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_frame(canvas, 14, 18, 100, 30);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 30, AlignCenter, AlignCenter, line1);
    if(line2) {
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, 41, AlignCenter, AlignCenter, line2);
    }
}

static void serpent_draw_callback(Canvas* canvas, void* _model) {
    SerpentModel* m = _model;
    char buf[40];

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    /* HUD */
    canvas_set_font(canvas, FontSecondary);
    snprintf(buf, sizeof(buf), "SC %04u", m->score);
    canvas_draw_str(canvas, 1, 7, buf);
    snprintf(buf, sizeof(buf), "HI %04u", m->hi);
    canvas_draw_str(canvas, 48, 7, buf);
    snprintf(buf, sizeof(buf), "LEN %u", m->len);
    canvas_draw_str(canvas, 92, 7, buf);

    /* Tombstone border: every wall cell is a little grave marker. */
    for(uint8_t x = 0; x < GRID_W; x++) {
        for(uint8_t y = 0; y < GRID_H; y += (GRID_H - 1)) {
            int ox = FIELD_OX + (int)x * CELL;
            int oy = FIELD_OY + (int)y * CELL;
            canvas_draw_box(canvas, ox, oy, CELL, CELL);
            canvas_set_color(canvas, ColorWhite);
            canvas_draw_dot(canvas, ox + 1, oy + 1);
            canvas_draw_dot(canvas, ox + 2, oy + 2);
            canvas_set_color(canvas, ColorBlack);
        }
    }
    for(uint8_t y = 1; y < GRID_H - 1; y++) {
        for(uint8_t x = 0; x < GRID_W; x += (GRID_W - 1)) {
            int ox = FIELD_OX + (int)x * CELL;
            int oy = FIELD_OY + (int)y * CELL;
            canvas_draw_box(canvas, ox, oy, CELL, CELL);
            canvas_set_color(canvas, ColorWhite);
            canvas_draw_dot(canvas, ox + 1, oy + 1);
            canvas_draw_dot(canvas, ox + 2, oy + 2);
            canvas_set_color(canvas, ColorBlack);
        }
    }

    /* The soul: a little spark with a halo dot, gently pulsing. */
    {
        int fx = FIELD_OX + (int)m->food_x * CELL;
        int fy = FIELD_OY + (int)m->food_y * CELL;
        canvas_draw_box(canvas, fx + 1, fy + 1, 2, 2);
        if(((m->tick / 8) % 2) == 0) {
            canvas_draw_dot(canvas, fx + 1, fy);
            canvas_draw_dot(canvas, fx + 2, fy + 3);
        }
    }

    /* The serpent. */
    for(uint16_t i = m->len; i > 0; i--) {
        uint16_t idx = i - 1;
        int ox = FIELD_OX + (int)m->snake_x[idx] * CELL;
        int oy = FIELD_OY + (int)m->snake_y[idx] * CELL;
        if(idx == 0) {
            canvas_draw_box(canvas, ox, oy, CELL, CELL);
            canvas_set_color(canvas, ColorWhite);
            switch(m->dir) {
            case DIR_RIGHT:
                canvas_draw_dot(canvas, ox + 2, oy + 1);
                canvas_draw_dot(canvas, ox + 2, oy + 2);
                break;
            case DIR_LEFT:
                canvas_draw_dot(canvas, ox + 1, oy + 1);
                canvas_draw_dot(canvas, ox + 1, oy + 2);
                break;
            case DIR_UP:
                canvas_draw_dot(canvas, ox + 1, oy + 1);
                canvas_draw_dot(canvas, ox + 2, oy + 1);
                break;
            default:
                canvas_draw_dot(canvas, ox + 1, oy + 2);
                canvas_draw_dot(canvas, ox + 2, oy + 2);
                break;
            }
            canvas_set_color(canvas, ColorBlack);
        } else if(idx % 2 == 0) {
            canvas_draw_box(canvas, ox, oy, CELL, CELL);
        } else {
            canvas_draw_box(canvas, ox + 1, oy + 1, 2, 2);
        }
    }

    /* State overlays */
    switch(m->state) {
    case SS_TITLE:
        draw_banner(canvas, "SERPENT RUN", "OK = START");
        break;
    case SS_COUNTDOWN: {
        uint16_t left = (uint16_t)(COUNTDOWN_TICKS - m->countdown_ticks);
        char num[8];
        snprintf(num, sizeof(num), "%u", (unsigned)((left + 39) / 40));
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_box(canvas, 52, 22, 24, 24);
        canvas_set_color(canvas, ColorBlack);
        canvas_draw_frame(canvas, 52, 22, 24, 24);
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 35, AlignCenter, AlignCenter, num);
        break;
    }
    case SS_OVER: {
        char line2[40];
        snprintf(line2, sizeof(line2), "SC %04u - OK = RETRY", m->score);
        draw_banner(canvas, "GAME OVER", line2);
        break;
    }
    default:
        break;
    }
}

/* ---- input via pubsub -------------------------------------------------------- */

static void serpent_input_callback(const void* message, void* context) {
    SerpentApp* app = context;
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

/* ---- dispatcher glue --------------------------------------------------------- */

static void serpent_timer_callback(void* context) {
    SerpentApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EV_TICK);
}

static bool serpent_custom_event_callback(void* context, uint32_t event) {
    SerpentApp* app = context;
    if(event == EV_TICK) {
        with_view_model(app->view, SerpentModel* model, { serpent_tick(model); }, true);
        return true;
    }
    if(event >= EV_KEY_UP && event <= EV_KEY_OK) {
        with_view_model(app->view, SerpentModel* model, { serpent_key(model, event); }, true);
        return true;
    }
    return false;
}

static void serpent_enter_callback(void* context) {
    SerpentApp* app = context;
    with_view_model(
        app->view,
        SerpentModel* model,
        {
            reset_run(model);
            model->state = SS_TITLE;
        },
        true);
    furi_timer_start(app->timer, furi_ms_to_ticks(TICK_MS));
    app->timer_running = true;
}

static uint32_t serpent_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back leaves the app from anywhere */
}

/* ---- lifecycle ----------------------------------------------------------------- */

static SerpentApp* serpent_app_alloc(void) {
    SerpentApp* app = malloc(sizeof(SerpentApp));
    app->timer_running = false;
    app->input_pubsub = NULL;
    app->input_sub = NULL;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, serpent_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(SerpentModel));
    view_set_draw_callback(app->view, serpent_draw_callback);
    view_set_enter_callback(app->view, serpent_enter_callback);
    view_set_previous_callback(app->view, serpent_previous_callback);

    with_view_model(
        app->view,
        SerpentModel* model,
        {
            model->state = SS_TITLE;
            model->score = 0;
            model->hi = 0;
            model->souls = 0;
            model->tick = 0;
            model->rng = furi_get_tick() ^ 0x53455250u; /* "SERP" */
            reset_run(model);
            model->state = SS_TITLE;
        },
        false);

    app->timer = furi_timer_alloc(serpent_timer_callback, FuriTimerTypePeriodic, app);

    view_dispatcher_add_view(app->view_dispatcher, SERPENT_VIEW_ID, app->view);

    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, serpent_input_callback, app);

    return app;
}

static void serpent_app_free(SerpentApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, SERPENT_VIEW_ID);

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

int32_t serpent_run_app(void* p) {
    UNUSED(p);
    SerpentApp* app = serpent_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, SERPENT_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    serpent_app_free(app);
    return 0;
}
