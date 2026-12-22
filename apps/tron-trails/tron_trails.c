/* Tron Trails - a light-trail cycle duel for Flipper Zero.
 *
 * Architecture (deliberately mirrors the Band Scanner Test probe, the
 * one app family proven to run on Donald's unit):
 *   - ONE View with draw / enter / previous callbacks ONLY.
 *   - NO view_set_input_callback anywhere (forensics: every app that
 *     registered one crashed on this hardware; the probe has none).
 *   - Steering input arrives through the input-events pubsub:
 *     furi_record_open(RECORD_INPUT_EVENTS) + furi_pubsub_subscribe.
 *     The pubsub callback only translates keys into dispatcher custom
 *     events; all game logic runs in the custom-event handler.
 *   - Game pacing: FuriTimer -> view_dispatcher_send_custom_event
 *     (the probe's pattern). Back is the view's previous callback
 *     returning VIEW_NONE, handled by the dispatcher itself.
 *
 * Field: 64x32 cells of 2 px on the 128x64 canvas. The outer ring of
 * cells is the wall. Trails live in two 256-byte bitmaps (one bit per
 * cell): the player's trail is drawn solid, the CPU's dithered, so
 * the two read apart in monochrome.
 */

#include <furi.h>
#include <furi_hal.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>

#include <input/input.h>

#include <stdlib.h>
#include <string.h>

/* ---- constants ------------------------------------------------------- */

#define TRON_VIEW_ID 0

#define EV_TICK 100
#define EV_TURN_LEFT 101
#define EV_TURN_RIGHT 102
#define EV_OK 103

#define GW 64 /* grid width, cells */
#define GH 32 /* grid height, cells */
#define TRAIL_BYTES ((GW * GH) / 8) /* 256 */

#define TICK_MS 40
#define COUNTDOWN_TICKS 12 /* 12 * 40 ms ~ 0.5 s per count */
#define STEP_TICKS 2 /* one grid step every 2 ticks = 80 ms */
#define WIN_TARGET 3

#define FLOOD_CAP 300

/* directions: 0=up 1=right 2=down 3=left */
static const int8_t DX[4] = {0, 1, 0, -1};
static const int8_t DY[4] = {-1, 0, 1, 0};

/* ---- types ------------------------------------------------------------ */

typedef enum {
    StateTitle,
    StateCountdown,
    StatePlaying,
    StateRoundOver,
    StateMatchOver,
} GameState;

typedef enum {
    RoundDraw,
    RoundPlayer,
    RoundCpu,
} RoundResult;

typedef struct {
    GameState state;
    uint8_t player_trail[TRAIL_BYTES];
    uint8_t ai_trail[TRAIL_BYTES];
    uint8_t px, py, pdir;
    int8_t pending_turn; /* -1 left, +1 right, 0 none */
    uint8_t ax, ay, adir;
    uint8_t countdown; /* 3..1 while StateCountdown */
    uint16_t tick; /* pacing counter within a state */
    uint8_t p_wins, a_wins;
    RoundResult last_round;
} TronModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriTimer* timer;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
    bool timer_running;
    /* AI flood-fill scratch, allocated once */
    uint8_t* visited; /* TRAIL_BYTES */
    uint16_t* queue; /* GW*GH entries */
} TronApp;

/* ---- trail bitmap helpers ---------------------------------------------- */

static inline uint16_t cell_index(int x, int y) {
    return (uint16_t)(y * GW + x);
}

static inline bool trail_get(const uint8_t* trail, int x, int y) {
    uint16_t i = cell_index(x, y);
    return (trail[i >> 3] >> (i & 7)) & 1;
}

static inline void trail_set(uint8_t* trail, int x, int y) {
    uint16_t i = cell_index(x, y);
    trail[i >> 3] |= (uint8_t)(1 << (i & 7));
}

/* A cell is deadly if it is wall or already painted by either trail. */
static bool cell_taken(TronModel* m, int x, int y) {
    if(x <= 0 || x >= GW - 1 || y <= 0 || y >= GH - 1) return true;
    return trail_get(m->player_trail, x, y) || trail_get(m->ai_trail, x, y);
}

/* ---- round setup -------------------------------------------------------- */

static void tron_reset_round(TronModel* m) {
    memset(m->player_trail, 0, TRAIL_BYTES);
    memset(m->ai_trail, 0, TRAIL_BYTES);

    m->px = 16;
    m->py = 16;
    m->pdir = 1; /* right */
    m->pending_turn = 0;
    trail_set(m->player_trail, m->px, m->py);

    m->ax = GW - 17;
    m->ay = GH - 17;
    m->adir = 3; /* left */
    trail_set(m->ai_trail, m->ax, m->ay);

    m->countdown = 3;
    m->tick = 0;
    m->state = StateCountdown;
}

static void tron_reset_match(TronModel* m) {
    m->p_wins = 0;
    m->a_wins = 0;
    tron_reset_round(m);
}

/* ---- CPU survival AI ----------------------------------------------------- */

/* Count reachable free cells from (sx,sy), capped. (bx,by) is treated
 * as blocked (the player's next head cell). */
static uint16_t ai_flood(TronApp* app, TronModel* m, int sx, int sy, int bx, int by) {
    memset(app->visited, 0, TRAIL_BYTES);
    uint16_t head = 0, tail = 0, count = 0;

    uint16_t start = cell_index(sx, sy);
    app->visited[start >> 3] |= (uint8_t)(1 << (start & 7));
    app->queue[tail++] = start;

    while(head < tail && count < FLOOD_CAP) {
        uint16_t cur = app->queue[head++];
        count++;
        int cx = cur % GW;
        int cy = cur / GW;
        for(uint8_t d = 0; d < 4; d++) {
            int nx = cx + DX[d];
            int ny = cy + DY[d];
            if(nx <= 0 || nx >= GW - 1 || ny <= 0 || ny >= GH - 1) continue;
            if(nx == bx && ny == by) continue;
            if(cell_taken(m, nx, ny)) continue;
            uint16_t ni = cell_index(nx, ny);
            if((app->visited[ni >> 3] >> (ni & 7)) & 1) continue;
            app->visited[ni >> 3] |= (uint8_t)(1 << (ni & 7));
            app->queue[tail++] = ni;
        }
    }
    return count;
}

/* Pick the relative move (straight / left / right) with the most open
 * space ahead. Never reverses. Falls back to straight when doomed. */
static uint8_t ai_choose(TronApp* app, TronModel* m, int player_next_x, int player_next_y) {
    static const int8_t rel[3] = {0, 3, 1}; /* straight, left(-1), right(+1) */
    uint8_t best_dir = m->adir;
    uint16_t best_score = 0;
    bool any = false;

    for(uint8_t k = 0; k < 3; k++) {
        uint8_t dir = (uint8_t)((m->adir + rel[k]) & 3);
        int nx = m->ax + DX[dir];
        int ny = m->ay + DY[dir];
        if(cell_taken(m, nx, ny)) continue;
        if(nx == player_next_x && ny == player_next_y) continue;
        uint16_t score = ai_flood(app, m, nx, ny, player_next_x, player_next_y);
        if(!any || score > best_score) {
            any = true;
            best_score = score;
            best_dir = dir;
        }
    }
    return best_dir;
}

/* ---- game step ----------------------------------------------------------- */

static void tron_step(TronApp* app, TronModel* m) {
    /* Player steering: relative turn queued from the pubsub path. */
    if(m->pending_turn != 0) {
        m->pdir = (uint8_t)((m->pdir + m->pending_turn + 4) & 3);
        m->pending_turn = 0;
    }
    int pnx = m->px + DX[m->pdir];
    int pny = m->py + DY[m->pdir];

    /* CPU picks its move knowing where the player is about to be. */
    m->adir = ai_choose(app, m, pnx, pny);
    int anx = m->ax + DX[m->adir];
    int any_ = m->ay + DY[m->adir];

    bool p_crash = cell_taken(m, pnx, pny);
    bool a_crash = cell_taken(m, anx, any_);
    if(pnx == anx && pny == any_) { /* both dive for the same cell */
        p_crash = true;
        a_crash = true;
    }

    if(p_crash || a_crash) {
        if(p_crash && a_crash) {
            m->last_round = RoundDraw;
        } else if(p_crash) {
            m->last_round = RoundCpu;
            m->a_wins++;
        } else {
            m->last_round = RoundPlayer;
            m->p_wins++;
        }
        m->tick = 0;
        m->state = (m->p_wins >= WIN_TARGET || m->a_wins >= WIN_TARGET) ? StateMatchOver :
                                                                          StateRoundOver;
        return;
    }

    m->px = (uint8_t)pnx;
    m->py = (uint8_t)pny;
    trail_set(m->player_trail, m->px, m->py);
    m->ax = (uint8_t)anx;
    m->ay = (uint8_t)any_;
    trail_set(m->ai_trail, m->ax, m->ay);
}

static void tron_tick(TronApp* app, TronModel* m) {
    m->tick++;
    if(m->state == StateCountdown) {
        if(m->tick >= COUNTDOWN_TICKS) {
            m->tick = 0;
            if(m->countdown > 1) {
                m->countdown--;
            } else {
                m->state = StatePlaying;
            }
        }
    } else if(m->state == StatePlaying) {
        if(m->tick >= STEP_TICKS) {
            m->tick = 0;
            tron_step(app, m);
        }
    }
}

/* ---- input: pubsub -> custom events (NO view input callback) -------------- */

static void tron_input_callback(const void* message, void* context) {
    TronApp* app = context;
    const InputEvent* event = message;
    if(event->type != InputTypePress) return;

    switch(event->key) {
    case InputKeyLeft:
        view_dispatcher_send_custom_event(app->view_dispatcher, EV_TURN_LEFT);
        break;
    case InputKeyRight:
        view_dispatcher_send_custom_event(app->view_dispatcher, EV_TURN_RIGHT);
        break;
    case InputKeyOk:
        view_dispatcher_send_custom_event(app->view_dispatcher, EV_OK);
        break;
    default:
        /* Back is handled by the view's previous callback (dispatcher
         * navigation); Up/Down are unused. */
        break;
    }
}

static bool tron_custom_event_callback(void* context, uint32_t event) {
    TronApp* app = context;

    if(event == EV_TICK) {
        with_view_model(app->view, TronModel* model, { tron_tick(app, model); }, true);
        return true;
    }
    if(event == EV_TURN_LEFT || event == EV_TURN_RIGHT) {
        int8_t turn = (event == EV_TURN_LEFT) ? -1 : 1;
        with_view_model(
            app->view,
            TronModel* model,
            {
                if(model->state == StatePlaying) model->pending_turn = turn;
            },
            false);
        return true;
    }
    if(event == EV_OK) {
        with_view_model(
            app->view,
            TronModel* model,
            {
                if(model->state == StateTitle || model->state == StateMatchOver) {
                    tron_reset_match(model);
                } else if(model->state == StateRoundOver) {
                    tron_reset_round(model);
                }
            },
            true);
        return true;
    }
    return false;
}

static void tron_timer_callback(void* context) {
    TronApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EV_TICK);
}

/* ---- draw ------------------------------------------------------------------ */

static void draw_arena(Canvas* canvas, TronModel* m) {
    /* wall ring: two nested frames read as the 2 px border cells */
    canvas_draw_frame(canvas, 0, 0, 128, 64);
    canvas_draw_frame(canvas, 1, 1, 126, 62);

    for(int y = 1; y < GH - 1; y++) {
        for(int x = 1; x < GW - 1; x++) {
            if(trail_get(m->player_trail, x, y)) {
                canvas_draw_box(canvas, x * 2, y * 2, 2, 2);
            } else if(trail_get(m->ai_trail, x, y)) {
                /* dithered single pixel per cell: reads grey vs solid */
                if(((x + y) & 1) == 0) {
                    canvas_draw_dot(canvas, x * 2, y * 2);
                } else {
                    canvas_draw_dot(canvas, x * 2 + 1, y * 2 + 1);
                }
            }
        }
    }

    /* player head: solid block + nose pixel in travel direction */
    canvas_draw_box(canvas, m->px * 2, m->py * 2, 2, 2);
    canvas_draw_dot(canvas, m->px * 2 + DX[m->pdir] + 1, m->py * 2 + DY[m->pdir] + 1);

    /* CPU head: diagonal pair, distinct from both trails */
    canvas_draw_dot(canvas, m->ax * 2, m->ay * 2);
    canvas_draw_dot(canvas, m->ax * 2 + 1, m->ay * 2 + 1);
}

static void draw_panel(Canvas* canvas, int x, int y, int w, int h) {
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_box(canvas, x, y, w, h);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_frame(canvas, x, y, w, h);
}

static void draw_score(Canvas* canvas, TronModel* m, int cx, int y) {
    char buf[32];
    snprintf(buf, sizeof(buf), "YOU %u - %u CPU", m->p_wins, m->a_wins);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, cx, y, AlignCenter, AlignTop, buf);
}

static void tron_draw_callback(Canvas* canvas, void* _model) {
    TronModel* m = _model;
    char buf[40];

    canvas_clear(canvas);

    if(m->state == StateTitle) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 8, AlignCenter, AlignTop, "TRON TRAILS");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, 24, AlignCenter, AlignTop, "Outlive the CPU cycle.");
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignTop, "First to 3 rounds wins.");
        canvas_draw_str_aligned(canvas, 64, 46, AlignCenter, AlignTop, "LEFT / RIGHT : turn");
        canvas_draw_str_aligned(canvas, 64, 56, AlignCenter, AlignTop, "OK : start    BACK : exit");
        return;
    }

    draw_arena(canvas, m);

    if(m->state == StateCountdown) {
        canvas_set_font(canvas, FontBigNumbers);
        snprintf(buf, sizeof(buf), "%u", m->countdown);
        canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignCenter, buf);
        return;
    }

    if(m->state == StateRoundOver || m->state == StateMatchOver) {
        draw_panel(canvas, 14, 12, 100, 40);
        canvas_set_font(canvas, FontPrimary);
        const char* line;
        if(m->state == StateMatchOver) {
            line = (m->p_wins >= WIN_TARGET) ? "YOU WIN THE MATCH!" : "CPU WINS MATCH";
        } else if(m->last_round == RoundPlayer) {
            line = "YOU TAKE THE ROUND";
        } else if(m->last_round == RoundCpu) {
            line = "CPU TAKES THE ROUND";
        } else {
            line = "ROUND IS A DRAW";
        }
        canvas_draw_str_aligned(canvas, 64, 18, AlignCenter, AlignTop, line);
        draw_score(canvas, m, 64, 30);
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(
            canvas,
            64,
            42,
            AlignCenter,
            AlignTop,
            (m->state == StateMatchOver) ? "OK : new match" : "OK : next round");
    }
}

/* ---- lifecycle -------------------------------------------------------------- */

static void tron_enter_callback(void* context) {
    TronApp* app = context;
    furi_timer_start(app->timer, furi_ms_to_ticks(TICK_MS));
    app->timer_running = true;
}

static uint32_t tron_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back leaves the app, from any state */
}

static TronApp* tron_app_alloc(void) {
    TronApp* app = malloc(sizeof(TronApp));
    app->timer_running = false;
    app->visited = malloc(TRAIL_BYTES);
    app->queue = malloc(sizeof(uint16_t) * GW * GH);

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, tron_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(TronModel));
    view_set_draw_callback(app->view, tron_draw_callback);
    view_set_enter_callback(app->view, tron_enter_callback);
    view_set_previous_callback(app->view, tron_previous_callback);

    with_view_model(
        app->view,
        TronModel* model,
        {
            model->state = StateTitle;
            model->p_wins = 0;
            model->a_wins = 0;
            model->last_round = RoundDraw;
            tron_reset_round(model); /* paints the arena behind countdown */
            model->state = StateTitle; /* ...but open on the title screen */
        },
        false);

    app->timer = furi_timer_alloc(tron_timer_callback, FuriTimerTypePeriodic, app);

    /* Steering input via the input-events pubsub (no input callback). */
    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, tron_input_callback, app);

    view_dispatcher_add_view(app->view_dispatcher, TRON_VIEW_ID, app->view);
    return app;
}

static void tron_app_free(TronApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, TRON_VIEW_ID);

    /* Stop input first so no callback can touch freed state. */
    furi_pubsub_unsubscribe(app->input_pubsub, app->input_sub);
    furi_record_close(RECORD_INPUT_EVENTS);

    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
    furi_timer_free(app->timer);

    view_free(app->view);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);

    free(app->visited);
    free(app->queue);
    free(app);
}

int32_t tron_trails_app(void* p) {
    UNUSED(p);
    TronApp* app = tron_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, TRON_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    tron_app_free(app);
    return 0;
}
