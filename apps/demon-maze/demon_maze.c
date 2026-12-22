/* Demon Maze - a demonic Pac-Man-style maze game for Flipper Zero.
 *
 * You are a little demon let loose in a maze full of SOULS. Eat them
 * all. Four cultist exorcists hunt you - grab a POWER ORB and the
 * hunt flips: eat the exorcists instead.
 *
 * ARCHITECTURE (deliberate, see flipper-forensics/FINDINGS.md):
 * this app follows the one pattern proven to run on Donald's unit -
 * the step-probe pattern. It registers ONLY draw / enter / previous
 * callbacks on its single View. It NEVER calls
 * view_set_input_callback (that symbol is the one thread shared by
 * every build that died on his hardware).
 *
 * Input instead arrives through the input service pubsub
 * (RECORD_INPUT_EVENTS): the pubsub callback does nothing but map the
 * key to a custom event and hand it to the view dispatcher - exactly
 * the way the probe's timer callback hands over its tick event. All
 * game logic runs inside the dispatcher's custom-event callback.
 * The game loop itself is a FuriTimer -> custom event, again the
 * probe's pattern. Back is left to the viewer's previous callback.
 *
 * Lean: GUI record + input_events record only, one small view model,
 * no storage (high score lives in RAM for the session in v1).
 */

#include <furi.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- constants -------------------------------------------------------- */

#define GAME_VIEW_ID 0

#define EV_TICK 100
#define EV_KEY_UP 101
#define EV_KEY_DOWN 102
#define EV_KEY_LEFT 103
#define EV_KEY_RIGHT 104
#define EV_KEY_OK 105

#define TICK_MS 50
#define PLAYER_PERIOD 2 /* ticks per player step (100 ms) */

#define MAZE_W 15
#define MAZE_H 7
#define CELL 8
#define MAZE_OX 4 /* (128 - 15*8) / 2 */
#define MAZE_OY 8 /* below the HUD line */

#define CELL_EMPTY 0
#define CELL_WALL 1
#define CELL_SOUL 2
#define CELL_ORB 3

#define PLAYER_START_X 7
#define PLAYER_START_Y 5

#define GHOST_COUNT 4

typedef enum {
    DIR_UP = 0,
    DIR_DOWN,
    DIR_LEFT,
    DIR_RIGHT,
} Dir;

static const int8_t DIR_DX[4] = {0, 0, -1, 1};
static const int8_t DIR_DY[4] = {-1, 1, 0, 0};

typedef enum {
    ST_TITLE,
    ST_READY,
    ST_PLAY,
    ST_PAUSED,
    ST_DYING,
    ST_WIN,
    ST_OVER,
} GameState;

/* Maze template: '#' wall, '.' soul, 'o' power orb, ' ' empty path.
 * 15x7, fully connected (BFS-verified), 45 souls + 4 orbs. */
static const char* const MAZE_TEMPLATE[MAZE_H] = {
    "###############",
    "#o...#...#...o#",
    "#.##...#...##.#",
    "#....#...#....#",
    "#.##...#...##.#",
    "#o...#...#...o#",
    "###############",
};

static const uint8_t GHOST_HOME_X[GHOST_COUNT] = {6, 7, 8, 7};
static const uint8_t GHOST_HOME_Y[GHOST_COUNT] = {3, 3, 3, 1};
static const uint8_t GHOST_CORNER_X[GHOST_COUNT] = {1, 13, 1, 13};
static const uint8_t GHOST_CORNER_Y[GHOST_COUNT] = {1, 1, 5, 5};

/* ---- model ------------------------------------------------------------ */

typedef struct {
    uint8_t x;
    uint8_t y;
    uint8_t dir;
    uint8_t cnt; /* step counter */
    uint16_t delay; /* ticks until the ghost is active */
} Ghost;

typedef struct {
    uint8_t state;
    uint8_t cells[MAZE_H][MAZE_W];
    uint8_t dots_left;
    uint16_t score;
    uint16_t hi;
    uint8_t lives;
    uint8_t level;
    uint8_t px;
    uint8_t py;
    uint8_t pdir;
    uint8_t pnext;
    uint8_t pcnt;
    Ghost ghosts[GHOST_COUNT];
    uint16_t fright; /* fright ticks remaining */
    uint8_t chain; /* exorcists eaten during this fright */
    uint16_t phase; /* scatter/chase phase counter */
    uint16_t state_ticks;
    uint32_t tick; /* global animation tick */
    uint32_t rng;
} DemonModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriTimer* timer;
    bool timer_running;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
} DemonApp;

/* ---- small helpers ------------------------------------------------------ */

static uint8_t rng_next(DemonModel* m) {
    m->rng = m->rng * 1664525u + 1013904223u;
    return (uint8_t)(m->rng >> 24);
}

static uint8_t cell_at(const DemonModel* m, int x, int y) {
    if(x < 0 || y < 0 || x >= MAZE_W || y >= MAZE_H) return CELL_WALL;
    return m->cells[y][x];
}

static bool tile_free(const DemonModel* m, int x, int y) {
    return cell_at(m, x, y) != CELL_WALL;
}

static uint16_t fright_duration(uint8_t level) {
    if(level >= 6) return 50;
    return (uint16_t)(130 - 15 * level); /* L1: 115 ticks = 5.75 s */
}

static uint8_t ghost_period(const DemonModel* m) {
    if(m->fright > 0) return 4; /* frightened exorcists crawl */
    return (m->level < 3) ? 3 : 2;
}

static void score_add(DemonModel* m, uint16_t points) {
    m->score += points;
    if(m->score > m->hi) m->hi = m->score;
}

/* ---- game setup --------------------------------------------------------- */

static void reset_positions(DemonModel* m) {
    m->px = PLAYER_START_X;
    m->py = PLAYER_START_Y;
    m->pdir = DIR_LEFT;
    m->pnext = DIR_LEFT;
    m->pcnt = 0;
    for(uint8_t i = 0; i < GHOST_COUNT; i++) {
        Ghost* g = &m->ghosts[i];
        g->x = GHOST_HOME_X[i];
        g->y = GHOST_HOME_Y[i];
        g->dir = (i % 2 == 0) ? DIR_LEFT : DIR_RIGHT;
        g->cnt = 0;
        g->delay = (uint16_t)(i * 20); /* staggered release */
    }
    m->fright = 0;
    m->chain = 0;
    m->phase = 0;
}

static void setup_level(DemonModel* m) {
    m->dots_left = 0;
    for(uint8_t y = 0; y < MAZE_H; y++) {
        for(uint8_t x = 0; x < MAZE_W; x++) {
            char c = MAZE_TEMPLATE[y][x];
            uint8_t cell = CELL_EMPTY;
            if(c == '#') {
                cell = CELL_WALL;
            } else if(c == '.') {
                cell = CELL_SOUL;
                m->dots_left++;
            } else if(c == 'o') {
                cell = CELL_ORB;
                m->dots_left++;
            }
            m->cells[y][x] = cell;
        }
    }
    /* The demon spawns standing on this tile - its soul is pre-eaten. */
    if(m->cells[PLAYER_START_Y][PLAYER_START_X] == CELL_SOUL) {
        m->cells[PLAYER_START_Y][PLAYER_START_X] = CELL_EMPTY;
        m->dots_left--;
    }
    reset_positions(m);
    m->state = ST_READY;
    m->state_ticks = 0;
}

static void start_game(DemonModel* m) {
    m->score = 0;
    m->lives = 3;
    m->level = 1;
    setup_level(m);
}

/* ---- combat ------------------------------------------------------------- */

static void resolve_collision(DemonModel* m, Ghost* g) {
    if(m->state != ST_PLAY) return;
    if(m->fright > 0) {
        /* Eat the exorcist: 200 / 400 / 800 / 1600 chain. */
        score_add(m, (uint16_t)(200u << m->chain));
        if(m->chain < 3) m->chain++;
        g->x = GHOST_HOME_X[(uint8_t)(g - m->ghosts)];
        g->y = GHOST_HOME_Y[(uint8_t)(g - m->ghosts)];
        g->cnt = 0;
        g->delay = 30;
    } else {
        m->lives--;
        m->state = ST_DYING;
        m->state_ticks = 0;
    }
}

static void check_collisions(DemonModel* m) {
    for(uint8_t i = 0; i < GHOST_COUNT; i++) {
        Ghost* g = &m->ghosts[i];
        if(g->delay == 0 && g->x == m->px && g->y == m->py) {
            resolve_collision(m, g);
            if(m->state != ST_PLAY) return;
        }
    }
}

/* ---- movement ----------------------------------------------------------- */

static void player_step(DemonModel* m) {
    /* Turn first if the queued direction is open (classic feel). */
    int nx = (int)m->px + DIR_DX[m->pnext];
    int ny = (int)m->py + DIR_DY[m->pnext];
    if(tile_free(m, nx, ny)) m->pdir = m->pnext;

    nx = (int)m->px + DIR_DX[m->pdir];
    ny = (int)m->py + DIR_DY[m->pdir];
    if(!tile_free(m, nx, ny)) return;
    m->px = (uint8_t)nx;
    m->py = (uint8_t)ny;

    uint8_t cell = m->cells[m->py][m->px];
    if(cell == CELL_SOUL) {
        m->cells[m->py][m->px] = CELL_EMPTY;
        m->dots_left--;
        score_add(m, 10);
    } else if(cell == CELL_ORB) {
        m->cells[m->py][m->px] = CELL_EMPTY;
        m->dots_left--;
        score_add(m, 50);
        m->fright = fright_duration(m->level);
        m->chain = 0;
    }

    if(m->dots_left == 0) {
        m->state = ST_WIN;
        m->state_ticks = 0;
        return;
    }
    check_collisions(m);
}

static void ghost_target(const DemonModel* m, uint8_t idx, uint8_t* tx, uint8_t* ty) {
    const Ghost* g = &m->ghosts[idx];
    bool scatter = (m->phase % 400) < 100; /* 5 s scatter per 20 s cycle */
    if(scatter) {
        *tx = GHOST_CORNER_X[idx];
        *ty = GHOST_CORNER_Y[idx];
        return;
    }
    switch(idx) {
    case 0: /* the Chaser - straight at the demon */
        *tx = m->px;
        *ty = m->py;
        break;
    case 1: /* the Ambusher - aims two tiles ahead of the demon */
        {
            int ax = (int)m->px + 2 * DIR_DX[m->pdir];
            int ay = (int)m->py + 2 * DIR_DY[m->pdir];
            if(ax < 1) ax = 1;
            if(ay < 1) ay = 1;
            if(ax > MAZE_W - 2) ax = MAZE_W - 2;
            if(ay > MAZE_H - 2) ay = MAZE_H - 2;
            *tx = (uint8_t)ax;
            *ty = (uint8_t)ay;
        }
        break;
    case 2: /* the Stalker - hunts from afar, lurks when close */
        {
            int dist = abs((int)g->x - (int)m->px) + abs((int)g->y - (int)m->py);
            if(dist > 6) {
                *tx = m->px;
                *ty = m->py;
            } else {
                *tx = GHOST_CORNER_X[idx];
                *ty = GHOST_CORNER_Y[idx];
            }
        }
        break;
    default: /* the Trickster - alternates hunt and haunt */
        if(((m->tick / 150) % 2) == 0) {
            *tx = m->px;
            *ty = m->py;
        } else {
            *tx = GHOST_CORNER_X[idx];
            *ty = GHOST_CORNER_Y[idx];
        }
        break;
    }
}

static void ghost_step(DemonModel* m, Ghost* g, uint8_t idx) {
    /* Candidate directions: not into a wall, no reversing unless the
     * only way out is back the way we came. */
    uint8_t cand[4];
    uint8_t ncand = 0;
    for(uint8_t d = 0; d < 4; d++) {
        if(d == (uint8_t)(g->dir ^ 1)) continue; /* reverse */
        if(tile_free(m, (int)g->x + DIR_DX[d], (int)g->y + DIR_DY[d])) {
            cand[ncand++] = d;
        }
    }
    if(ncand == 0) {
        uint8_t rev = (uint8_t)(g->dir ^ 1);
        if(tile_free(m, (int)g->x + DIR_DX[rev], (int)g->y + DIR_DY[rev])) {
            cand[ncand++] = rev;
        } else {
            return;
        }
    }

    uint8_t chosen;
    if(m->fright > 0) {
        chosen = cand[rng_next(m) % ncand];
    } else {
        uint8_t tx, ty;
        ghost_target(m, idx, &tx, &ty);
        int best = 1000;
        chosen = cand[0];
        for(uint8_t i = 0; i < ncand; i++) {
            int nx = (int)g->x + DIR_DX[cand[i]];
            int ny = (int)g->y + DIR_DY[cand[i]];
            int dist = abs(nx - (int)tx) + abs(ny - (int)ty);
            if(dist < best) {
                best = dist;
                chosen = cand[i];
            }
        }
    }

    g->dir = chosen;
    g->x = (uint8_t)((int)g->x + DIR_DX[chosen]);
    g->y = (uint8_t)((int)g->y + DIR_DY[chosen]);
    check_collisions(m);
}

/* ---- tick / keys ---------------------------------------------------------- */

static void demon_tick(DemonModel* m) {
    m->tick++;
    switch(m->state) {
    case ST_READY:
        m->state_ticks++;
        if(m->state_ticks >= 16) m->state = ST_PLAY;
        break;
    case ST_WIN:
        m->state_ticks++;
        if(m->state_ticks >= 20) {
            m->level++;
            setup_level(m);
        }
        break;
    case ST_DYING:
        m->state_ticks++;
        if(m->state_ticks >= 24) {
            if(m->lives == 0) {
                m->state = ST_OVER;
            } else {
                reset_positions(m);
                m->state = ST_READY;
                m->state_ticks = 0;
            }
        }
        break;
    case ST_PLAY: {
        if(m->fright > 0) m->fright--;
        m->phase++;

        m->pcnt++;
        if(m->pcnt >= PLAYER_PERIOD) {
            m->pcnt = 0;
            player_step(m);
            if(m->state != ST_PLAY) break;
        }

        uint8_t period = ghost_period(m);
        for(uint8_t i = 0; i < GHOST_COUNT; i++) {
            Ghost* g = &m->ghosts[i];
            if(g->delay > 0) {
                g->delay--;
                continue;
            }
            g->cnt++;
            if(g->cnt >= period) {
                g->cnt = 0;
                ghost_step(m, g, i);
                if(m->state != ST_PLAY) break;
            }
        }
        break;
    }
    default:
        break;
    }
}

static void demon_key(DemonModel* m, uint32_t event) {
    switch(m->state) {
    case ST_TITLE:
        if(event == EV_KEY_OK) start_game(m);
        break;
    case ST_OVER:
        if(event == EV_KEY_OK) start_game(m);
        break;
    case ST_PLAY:
        if(event == EV_KEY_OK) {
            m->state = ST_PAUSED;
        } else if(event == EV_KEY_UP) {
            m->pnext = DIR_UP;
        } else if(event == EV_KEY_DOWN) {
            m->pnext = DIR_DOWN;
        } else if(event == EV_KEY_LEFT) {
            m->pnext = DIR_LEFT;
        } else if(event == EV_KEY_RIGHT) {
            m->pnext = DIR_RIGHT;
        }
        break;
    case ST_PAUSED:
        if(event == EV_KEY_OK) m->state = ST_PLAY;
        break;
    case ST_READY:
        if(event == EV_KEY_UP) {
            m->pnext = DIR_UP;
        } else if(event == EV_KEY_DOWN) {
            m->pnext = DIR_DOWN;
        } else if(event == EV_KEY_LEFT) {
            m->pnext = DIR_LEFT;
        } else if(event == EV_KEY_RIGHT) {
            m->pnext = DIR_RIGHT;
        }
        break;
    default:
        break;
    }
}

/* ---- drawing -------------------------------------------------------------- */

static void draw_demon(Canvas* canvas, int cx, int cy, uint8_t dir, uint8_t phase) {
    /* Horns */
    canvas_draw_line(canvas, cx - 2, cy - 3, cx - 4, cy - 5);
    canvas_draw_line(canvas, cx + 2, cy - 3, cx + 4, cy - 5);
    /* Head */
    canvas_draw_disc(canvas, cx, cy, 3);
    /* Eyes (white, shifted toward travel direction) */
    int ex = (dir == DIR_LEFT) ? -1 : (dir == DIR_RIGHT) ? 1 : 0;
    int ey = (dir == DIR_UP) ? -1 : (dir == DIR_DOWN) ? 1 : 0;
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_dot(canvas, cx - 1 + ex, cy - 1 + ey);
    canvas_draw_dot(canvas, cx + 1 + ex, cy - 1 + ey);
    /* Chomping mouth */
    if(phase == 0) {
        canvas_draw_box(canvas, cx - 1, cy + 2, 3, 1);
    } else {
        canvas_draw_dot(canvas, cx, cy + 2);
    }
    canvas_set_color(canvas, ColorBlack);
}

static void draw_exorcist(Canvas* canvas, int cx, int cy, const Ghost* g, const DemonModel* m) {
    bool frightened = (m->fright > 0);
    bool flash = frightened && (m->fright < 40) && ((m->tick / 4) % 2 == 0);
    int ex = (g->dir == DIR_LEFT) ? -1 : (g->dir == DIR_RIGHT) ? 1 : 0;
    int ey = (g->dir == DIR_UP) ? -1 : (g->dir == DIR_DOWN) ? 1 : 0;

    if(g->delay > 0) {
        /* Still gathering courage: hollow outline. */
        canvas_draw_circle(canvas, cx, cy - 2, 2);
        canvas_draw_frame(canvas, cx - 3, cy - 1, 7, 5);
        return;
    }

    if(frightened && !flash) {
        /* Pale and terrified: hollow robe, dot eyes, wavy mouth. */
        canvas_draw_circle(canvas, cx, cy - 2, 2);
        canvas_draw_frame(canvas, cx - 3, cy - 1, 7, 5);
        canvas_draw_dot(canvas, cx - 1, cy - 2);
        canvas_draw_dot(canvas, cx + 1, cy - 2);
        canvas_draw_dot(canvas, cx - 2, cy + 2);
        canvas_draw_dot(canvas, cx, cy + 1);
        canvas_draw_dot(canvas, cx + 2, cy + 2);
        return;
    }

    /* Hooded hunter, filled. */
    canvas_draw_disc(canvas, cx, cy - 2, 2);
    canvas_draw_box(canvas, cx - 3, cy - 1, 7, 5);
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_dot(canvas, cx - 1 + ex, cy - 2 + ey);
    canvas_draw_dot(canvas, cx + 1 + ex, cy - 2 + ey);
    canvas_set_color(canvas, ColorBlack);
}

static void draw_banner(Canvas* canvas, const char* line1, const char* line2) {
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_box(canvas, 14, 20, 100, 30);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_frame(canvas, 14, 20, 100, 30);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignCenter, line1);
    if(line2) {
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, 43, AlignCenter, AlignCenter, line2);
    }
}

static void draw_strip(Canvas* canvas, const char* text) {
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_box(canvas, 24, 28, 80, 14);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_frame(canvas, 24, 28, 80, 14);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 36, AlignCenter, AlignCenter, text);
}

static void demon_draw_callback(Canvas* canvas, void* _model) {
    DemonModel* m = _model;
    char buf[32];

    canvas_clear(canvas);

    /* HUD */
    canvas_set_font(canvas, FontSecondary);
    snprintf(buf, sizeof(buf), "SC %05u", m->score);
    canvas_draw_str(canvas, 1, 7, buf);
    snprintf(buf, sizeof(buf), "HI %05u", m->hi);
    canvas_draw_str(canvas, 46, 7, buf);
    snprintf(buf, sizeof(buf), "L%u", m->level);
    canvas_draw_str(canvas, 90, 7, buf);
    for(uint8_t i = 0; i < m->lives && i < 3; i++) {
        int cx = 106 + (int)i * 8;
        canvas_draw_disc(canvas, cx, 3, 2);
        canvas_draw_line(canvas, cx - 2, 1, cx - 3, 0);
        canvas_draw_line(canvas, cx + 2, 1, cx + 3, 0);
    }

    /* Maze */
    for(uint8_t y = 0; y < MAZE_H; y++) {
        for(uint8_t x = 0; x < MAZE_W; x++) {
            int ox = MAZE_OX + (int)x * CELL;
            int oy = MAZE_OY + (int)y * CELL;
            uint8_t cell = m->cells[y][x];
            if(cell == CELL_WALL) {
                canvas_draw_box(canvas, ox, oy, CELL, CELL);
            } else if(cell == CELL_SOUL) {
                canvas_draw_box(canvas, ox + 3, oy + 3, 2, 2);
                canvas_draw_dot(canvas, ox + 3, oy + 1);
            } else if(cell == CELL_ORB) {
                uint8_t r = ((m->tick / 4) % 2 == 0) ? 3 : 2;
                canvas_draw_disc(canvas, ox + 4, oy + 4, r);
            }
        }
    }

    /* Exorcists */
    for(uint8_t i = 0; i < GHOST_COUNT; i++) {
        const Ghost* g = &m->ghosts[i];
        draw_exorcist(
            canvas, MAZE_OX + (int)g->x * CELL + 4, MAZE_OY + (int)g->y * CELL + 4, g, m);
    }

    /* The demon (shrinking death throes while DYING) */
    if(m->state == ST_DYING) {
        int cx = MAZE_OX + (int)m->px * CELL + 4;
        int cy = MAZE_OY + (int)m->py * CELL + 4;
        uint8_t r = 3;
        if(m->state_ticks >= 16) {
            r = 1;
        } else if(m->state_ticks >= 8) {
            r = 2;
        }
        canvas_draw_line(canvas, cx - 2, cy - 3, cx - 4, cy - 5);
        canvas_draw_line(canvas, cx + 2, cy - 3, cx + 4, cy - 5);
        canvas_draw_disc(canvas, cx, cy, r);
        if(r == 3) {
            canvas_set_color(canvas, ColorWhite);
            canvas_draw_dot(canvas, cx - 1, cy - 1);
            canvas_draw_dot(canvas, cx + 1, cy - 1);
            canvas_draw_dot(canvas, cx - 1, cy + 1);
            canvas_draw_dot(canvas, cx + 1, cy + 1);
            canvas_set_color(canvas, ColorBlack);
        }
    } else {
        draw_demon(
            canvas,
            MAZE_OX + (int)m->px * CELL + 4,
            MAZE_OY + (int)m->py * CELL + 4,
            m->pdir,
            (uint8_t)((m->tick / 4) % 2));
    }

    /* State overlays */
    switch(m->state) {
    case ST_TITLE:
        draw_banner(canvas, "DEMON MAZE", "OK = START");
        break;
    case ST_READY:
        draw_strip(canvas, "READY!");
        break;
    case ST_PAUSED:
        draw_strip(canvas, "PAUSED");
        break;
    case ST_WIN:
        draw_strip(canvas, "SOULS HARVESTED!");
        break;
    case ST_OVER: {
        char line2[32];
        snprintf(line2, sizeof(line2), "SC %05u - OK = RETRY", m->score);
        draw_banner(canvas, "GAME OVER", line2);
        break;
    }
    default:
        break;
    }
}

/* ---- input via pubsub (NEVER view_set_input_callback) ---------------------- */

static void demon_input_callback(const void* message, void* context) {
    DemonApp* app = context;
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
    /* Back is deliberately ignored here: the view's previous callback
     * (handled by the dispatcher itself) owns it. */
    if(mapped != 0) {
        view_dispatcher_send_custom_event(app->view_dispatcher, mapped);
    }
}

/* ---- dispatcher glue ------------------------------------------------------- */

static void demon_timer_callback(void* context) {
    DemonApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EV_TICK);
}

static bool demon_custom_event_callback(void* context, uint32_t event) {
    DemonApp* app = context;
    if(event == EV_TICK) {
        with_view_model(app->view, DemonModel* model, { demon_tick(model); }, true);
        return true;
    }
    if(event >= EV_KEY_UP && event <= EV_KEY_OK) {
        with_view_model(app->view, DemonModel* model, { demon_key(model, event); }, true);
        return true;
    }
    return false;
}

static void demon_enter_callback(void* context) {
    DemonApp* app = context;
    with_view_model(
        app->view,
        DemonModel* model,
        {
            model->state = ST_TITLE;
            model->level = 1;
            model->lives = 3;
            model->score = 0;
            setup_level(model);
            model->state = ST_TITLE;
        },
        true);
    furi_timer_start(app->timer, furi_ms_to_ticks(TICK_MS));
    app->timer_running = true;
}

static uint32_t demon_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back leaves the app from anywhere */
}

/* ---- lifecycle -------------------------------------------------------------- */

static DemonApp* demon_app_alloc(void) {
    DemonApp* app = malloc(sizeof(DemonApp));
    app->timer_running = false;
    app->input_pubsub = NULL;
    app->input_sub = NULL;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, demon_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(DemonModel));
    view_set_draw_callback(app->view, demon_draw_callback);
    view_set_enter_callback(app->view, demon_enter_callback);
    view_set_previous_callback(app->view, demon_previous_callback);
    /* NOTE: no view_set_input_callback - see the header comment. */

    with_view_model(
        app->view,
        DemonModel* model,
        {
            model->state = ST_TITLE;
            model->score = 0;
            model->hi = 0;
            model->lives = 3;
            model->level = 1;
            model->tick = 0;
            model->rng = furi_get_tick() ^ 0x2E4D415Au; /* "MAZE" */
            setup_level(model);
            model->state = ST_TITLE;
        },
        false);

    app->timer = furi_timer_alloc(demon_timer_callback, FuriTimerTypePeriodic, app);

    view_dispatcher_add_view(app->view_dispatcher, GAME_VIEW_ID, app->view);

    /* Input: subscribe to the input service's pubsub. The record is a
     * FuriPubSub publishing InputEvent messages. */
    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, demon_input_callback, app);

    return app;
}

static void demon_app_free(DemonApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, GAME_VIEW_ID);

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

int32_t demon_maze_app(void* p) {
    UNUSED(p);
    DemonApp* app = demon_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, GAME_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    demon_app_free(app);
    return 0;
}
