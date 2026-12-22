/* Trail Runner - an endless side-scrolling graveyard runner.
 *
 * A little skeleton hound auto-runs a haunted trail. Gravestones and
 * fallen logs are jumped (UP), hanging branches and bats are ducked
 * (DOWN). Speed climbs with distance; score is distance plus near-miss
 * bonuses. One run ends on a collision; OK restarts, Back exits.
 *
 * Architecture follows the Band Scanner Test probe, the one build that
 * runs on Donald's unit (see flipper-forensics/FINDINGS.md): one View
 * with draw / enter / previous callbacks ONLY. No custom view input
 * hook is registered anywhere in this file - the forensics showed
 * every app that used one died on that hardware.
 *
 * Input instead arrives through the input service pubsub:
 * furi_record_open(RECORD_INPUT_EVENTS) + furi_pubsub_subscribe.
 * The pubsub callback runs in the publisher's context and does
 * exactly one thing: translate the key into a dispatcher custom
 * event. All game state changes happen in the custom-event callback
 * or the timer tick event, both in the GUI thread - the same pattern
 * the probe uses for its timer.
 *
 * Back is left to the view's previous callback (returns VIEW_NONE,
 * the probe's exit path) and is deliberately ignored by the pubsub
 * handler so it is never handled twice.
 *
 * Best score is RAM-only in v1 (kept in the view model, lost on
 * exit). No storage record is ever opened.
 */

#include <furi.h>
#include <furi_hal.h>
#include <furi/core/pubsub.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>

#include <input/input.h>

#include <stdlib.h>
#include <string.h>

/* ---- constants -------------------------------------------------------- */

#define TRAIL_VIEW_ID 0

#define EVENT_TICK 100
#define EVENT_KEY_JUMP 101
#define EVENT_KEY_DUCK_PRESS 102
#define EVENT_KEY_DUCK_RELEASE 103
#define EVENT_KEY_OK 104

#define TICK_MS 33

#define GROUND_Y 56
#define RUNNER_X 18
#define RUNNER_W 14

#define GRAVITY 0.32f
#define JUMP_VEL (-3.15f)

#define MAX_OBSTACLES 6
#define OB_GRAVESTONE 0
#define OB_LOG 1
#define OB_BRANCH 2
#define OB_BAT 3

#define STATE_START 0
#define STATE_PLAYING 1
#define STATE_DEAD 2

/* Runner geometry (feet on GROUND_Y when y_off == 0) */
#define STAND_H 13 /* standing height: top = GROUND_Y - 13 - y_off */
#define DUCK_H 8 /* ducking height:  top = GROUND_Y - 8  - y_off */

/* Air-obstacle danger band: standing head (top 43..) is inside it,
 * ducking head (top 48..) is below it. */
#define AIR_BOX_TOP 36
#define AIR_BOX_BOTTOM 46

/* ---- types ------------------------------------------------------------ */

typedef struct {
    uint8_t type;
    float x; /* left edge */
    bool scored; /* near-miss bonus already awarded */
} Obstacle;

typedef struct {
    uint8_t state;
    uint32_t frame; /* tick counter, drives leg animation */
    float y_off; /* jump height above ground, >= 0 */
    float vy;
    bool duck_held;
    uint32_t duck_min_frame; /* duck stays down at least until this frame */
    float speed; /* px per tick */
    float distance; /* px travelled */
    float spawn_in; /* px until next obstacle spawns */
    float bg_off; /* parallax scroll, px */
    int32_t bonus; /* near-miss points */
    int32_t best; /* RAM-only best score */
    Obstacle obstacles[MAX_OBSTACLES];
} TrailModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    FuriTimer* timer;
    bool timer_running;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_subscription;
} TrailApp;

/* ---- helpers ------------------------------------------------------------ */

static int32_t trail_score(const TrailModel* model) {
    return (int32_t)(model->distance / 10.0f) + model->bonus;
}

static void trail_reset_run(TrailModel* model) {
    model->y_off = 0.0f;
    model->vy = 0.0f;
    model->duck_held = false;
    model->duck_min_frame = 0;
    model->speed = 2.0f;
    model->distance = 0.0f;
    model->spawn_in = 130.0f; /* first obstacle comes late, easy start */
    model->bonus = 0;
    for(int i = 0; i < MAX_OBSTACLES; i++) {
        model->obstacles[i].x = -100.0f;
        model->obstacles[i].scored = true;
    }
}

static float trail_obstacle_width(const Obstacle* ob) {
    switch(ob->type) {
    case OB_GRAVESTONE:
        return 8.0f;
    case OB_LOG:
        return 14.0f;
    case OB_BRANCH:
        return 10.0f;
    default: /* bat */
        return 11.0f;
    }
}

static void trail_spawn(TrailModel* model) {
    for(int i = 0; i < MAX_OBSTACLES; i++) {
        Obstacle* ob = &model->obstacles[i];
        if(ob->x < -40.0f) {
            ob->type = (uint8_t)(rand() % 4);
            ob->x = 130.0f;
            ob->scored = false;
            return;
        }
    }
}

/* ---- game step (GUI thread, via custom events) -------------------------- */

static void trail_tick(TrailApp* app) {
    with_view_model(
        app->view,
        TrailModel* model,
        {
            model->frame++;

            if(model->state == STATE_PLAYING) {
            /* speed climbs with distance, capped */
            model->speed = 2.0f + model->distance * 0.00035f;
            if(model->speed > 4.6f) model->speed = 4.6f;

            model->distance += model->speed;
            model->bg_off += model->speed;

            /* jump physics */
            if(model->y_off > 0.0f || model->vy < 0.0f) {
                model->vy += GRAVITY;
                model->y_off -= model->vy;
                if(model->y_off <= 0.0f) {
                    model->y_off = 0.0f;
                    model->vy = 0.0f;
                }
            }

            /* spawning */
            model->spawn_in -= model->speed;
            if(model->spawn_in <= 0.0f) {
                trail_spawn(model);
                float gap = 50.0f + model->speed * 12.0f + (float)(rand() % 34);
                model->spawn_in = gap;
            }

            /* runner hitbox */
            bool ducking = model->duck_held || (model->frame < model->duck_min_frame);
            if(model->y_off > 0.0f) ducking = false;
            int32_t r_top = GROUND_Y - (ducking ? DUCK_H : STAND_H) - (int32_t)model->y_off;
            int32_t r_bottom = GROUND_Y - (int32_t)model->y_off;
            int32_t r_left = RUNNER_X + 1;
            int32_t r_right = RUNNER_X + RUNNER_W - 1;

            bool dead = false;

            for(int i = 0; i < MAX_OBSTACLES; i++) {
                Obstacle* ob = &model->obstacles[i];
                if(ob->x < -40.0f) continue;
                ob->x -= model->speed;
                float ob_w = trail_obstacle_width(ob);
                int32_t o_left = (int32_t)ob->x;
                int32_t o_right = (int32_t)(ob->x + ob_w);

                int32_t o_top;
                int32_t o_bottom;
                if(ob->type == OB_GRAVESTONE) {
                    o_top = GROUND_Y - 10;
                    o_bottom = GROUND_Y;
                } else if(ob->type == OB_LOG) {
                    o_top = GROUND_Y - 5;
                    o_bottom = GROUND_Y;
                } else {
                    o_top = AIR_BOX_TOP;
                    o_bottom = AIR_BOX_BOTTOM;
                }

                /* collision: AABB overlap */
                if(r_left < o_right && r_right > o_left && r_top < o_bottom &&
                   r_bottom > o_top) {
                    dead = true;
                }

                /* near-miss bonus: obstacle fully past the runner */
                if(!ob->scored && (ob->x + ob_w) < (float)RUNNER_X) {
                    ob->scored = true;
                    if(ob->type == OB_GRAVESTONE || ob->type == OB_LOG) {
                        if(model->y_off > 2.0f) model->bonus += 5; /* clean leap */
                    } else {
                        if(ducking) model->bonus += 5; /* clean duck */
                    }
                }
            }

            if(dead) {
                model->state = STATE_DEAD;
                int32_t score = trail_score(model);
                if(score > model->best) model->best = score;
            }
            } /* state == PLAYING */
        },
        true);
}

static void trail_jump(TrailApp* app) {
    with_view_model(
        app->view,
        TrailModel* model,
        {
            if(model->state == STATE_PLAYING && model->y_off == 0.0f) {
                model->vy = JUMP_VEL;
                model->y_off = 0.1f;
                model->duck_held = false;
                model->duck_min_frame = 0;
            }
        },
        true);
}

static void trail_duck(TrailApp* app, bool pressed) {
    with_view_model(
        app->view,
        TrailModel* model,
        {
            if(model->state != STATE_PLAYING) {
                /* not playing: ignore */
            } else if(pressed) {
                model->duck_held = true;
                model->duck_min_frame = model->frame + 11; /* ~350 ms minimum */
                /* fast-fall: ducking in mid-air drops the runner quickly */
                if(model->y_off > 0.0f && model->vy < 1.2f) model->vy = 1.2f;
            } else {
                model->duck_held = false;
            }
        },
        true);
}

static void trail_ok(TrailApp* app) {
    with_view_model(
        app->view,
        TrailModel* model,
        {
            if(model->state == STATE_START || model->state == STATE_DEAD) {
                trail_reset_run(model);
                model->state = STATE_PLAYING;
            }
        },
        true);
}

/* ---- input: pubsub -> custom events (the probe pattern) ----------------- */

static void trail_input_callback(const void* message, void* context) {
    TrailApp* app = context;
    const InputEvent* event = message;

    uint32_t custom = 0;
    if(event->type == InputTypePress) {
        switch(event->key) {
        case InputKeyUp:
            custom = EVENT_KEY_JUMP;
            break;
        case InputKeyDown:
            custom = EVENT_KEY_DUCK_PRESS;
            break;
        case InputKeyOk:
            custom = EVENT_KEY_OK;
            break;
        default:
            break; /* Back included: the previous callback owns it */
        }
    } else if(event->type == InputTypeRelease && event->key == InputKeyDown) {
        custom = EVENT_KEY_DUCK_RELEASE;
    }

    if(custom != 0) {
        view_dispatcher_send_custom_event(app->view_dispatcher, custom);
    }
}

static void trail_timer_callback(void* context) {
    TrailApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EVENT_TICK);
}

static bool trail_custom_event_callback(void* context, uint32_t event) {
    TrailApp* app = context;
    switch(event) {
    case EVENT_TICK:
        trail_tick(app);
        return true;
    case EVENT_KEY_JUMP:
        trail_jump(app);
        return true;
    case EVENT_KEY_DUCK_PRESS:
        trail_duck(app, true);
        return true;
    case EVENT_KEY_DUCK_RELEASE:
        trail_duck(app, false);
        return true;
    case EVENT_KEY_OK:
        trail_ok(app);
        return true;
    default:
        return false;
    }
}

/* ---- drawing -------------------------------------------------------------- */

static void trail_draw_runner(Canvas* canvas, int32_t x, int32_t feet_y, bool ducking, uint32_t frame, bool airborne) {
    if(ducking) {
        int32_t top = feet_y - DUCK_H;
        /* low stretched body */
        canvas_draw_box(canvas, x + 1, top + 2, 12, 3);
        /* ribs */
        canvas_draw_line(canvas, x + 4, top + 2, x + 4, top + 5);
        canvas_draw_line(canvas, x + 7, top + 2, x + 7, top + 5);
        canvas_draw_line(canvas, x + 10, top + 2, x + 10, top + 5);
        /* low head at the front, horn swept back */
        canvas_draw_box(canvas, x + 12, top + 3, 5, 4);
        canvas_draw_line(canvas, x + 13, top + 3, x + 11, top);
        /* folded legs */
        canvas_draw_line(canvas, x + 3, top + 5, x + 5, feet_y);
        canvas_draw_line(canvas, x + 11, top + 5, x + 13, feet_y);
        /* tail dragging */
        canvas_draw_line(canvas, x + 1, top + 2, x - 3, top + 4);
        return;
    }

    int32_t top = feet_y - STAND_H;
    /* body */
    canvas_draw_box(canvas, x + 2, top + 3, 10, 4);
    /* ribs */
    canvas_draw_line(canvas, x + 5, top + 3, x + 5, top + 7);
    canvas_draw_line(canvas, x + 8, top + 3, x + 8, top + 7);
    canvas_draw_line(canvas, x + 11, top + 3, x + 11, top + 7);
    /* head with two demon horns and a hollow eye */
    canvas_draw_box(canvas, x + 11, top, 5, 5);
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_dot(canvas, x + 14, top + 2);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_line(canvas, x + 12, top, x + 11, top - 2);
    canvas_draw_line(canvas, x + 15, top, x + 16, top - 2);
    /* tail */
    canvas_draw_line(canvas, x + 2, top + 3, x - 2, top + ((frame / 4) % 2));

    /* legs: two-frame stride, tucked when airborne */
    if(airborne) {
        canvas_draw_line(canvas, x + 4, top + 7, x + 2, top + 11);
        canvas_draw_line(canvas, x + 6, top + 7, x + 5, top + 12);
        canvas_draw_line(canvas, x + 10, top + 7, x + 9, top + 12);
        canvas_draw_line(canvas, x + 12, top + 7, x + 13, top + 11);
    } else if((frame / 3) % 2 == 0) {
        canvas_draw_line(canvas, x + 4, top + 7, x + 2, top + 13);
        canvas_draw_line(canvas, x + 6, top + 7, x + 8, top + 13);
        canvas_draw_line(canvas, x + 10, top + 7, x + 12, top + 13);
        canvas_draw_line(canvas, x + 12, top + 7, x + 11, top + 13);
    } else {
        canvas_draw_line(canvas, x + 4, top + 7, x + 6, top + 13);
        canvas_draw_line(canvas, x + 6, top + 7, x + 4, top + 13);
        canvas_draw_line(canvas, x + 10, top + 7, x + 9, top + 13);
        canvas_draw_line(canvas, x + 12, top + 7, x + 14, top + 13);
    }
}

static void trail_draw_obstacle(Canvas* canvas, const Obstacle* ob, uint32_t frame) {
    int32_t x = (int32_t)ob->x;
    switch(ob->type) {
    case OB_GRAVESTONE:
        canvas_draw_frame(canvas, x, GROUND_Y - 10, 8, 10);
        /* little cross */
        canvas_draw_line(canvas, x + 3, GROUND_Y - 8, x + 3, GROUND_Y - 2);
        canvas_draw_line(canvas, x + 1, GROUND_Y - 6, x + 5, GROUND_Y - 6);
        break;
    case OB_LOG:
        canvas_draw_frame(canvas, x, GROUND_Y - 5, 14, 5);
        canvas_draw_circle(canvas, x + 2, GROUND_Y - 3, 1);
        canvas_draw_circle(canvas, x + 11, GROUND_Y - 3, 1);
        canvas_draw_line(canvas, x + 4, GROUND_Y - 4, x + 9, GROUND_Y - 4);
        break;
    case OB_BRANCH: {
        /* hangs from the top of the screen into the danger band */
        int32_t tip = AIR_BOX_BOTTOM + 2;
        canvas_draw_line(canvas, x + 5, 0, x + 4, tip);
        canvas_draw_line(canvas, x + 4, 14, x, 20);
        canvas_draw_line(canvas, x + 4, 22, x + 9, 28);
        canvas_draw_line(canvas, x + 4, 32, x + 1, 38);
        canvas_draw_dot(canvas, x + 8, tip);
        canvas_draw_dot(canvas, x + 2, tip - 4);
        break;
    }
    default: { /* bat, gentle bob */
        int32_t bob = (int32_t)((frame / 6) % 3) - 1;
        int32_t cy = 41 + bob;
        canvas_draw_disc(canvas, x + 5, cy, 2);
        /* wings: flap by frame */
        if((frame / 4) % 2 == 0) {
            canvas_draw_line(canvas, x + 3, cy, x, cy - 3);
            canvas_draw_line(canvas, x + 7, cy, x + 10, cy - 3);
        } else {
            canvas_draw_line(canvas, x + 3, cy, x, cy + 2);
            canvas_draw_line(canvas, x + 7, cy, x + 10, cy + 2);
        }
        break;
    }
    }
}

static void trail_draw_scene(Canvas* canvas, TrailModel* model) {
    /* moon */
    canvas_draw_circle(canvas, 108, 10, 6);
    canvas_draw_dot(canvas, 106, 8);
    canvas_draw_dot(canvas, 110, 12);

    /* parallax tombstones (half speed) */
    int32_t bg = (int32_t)(model->bg_off * 0.5f);
    for(int i = 0; i < 4; i++) {
        int32_t sx = 130 - ((bg + i * 41) % 150);
        canvas_draw_frame(canvas, sx, GROUND_Y - 6, 5, 6);
        canvas_draw_line(canvas, sx + 2, GROUND_Y - 5, sx + 2, GROUND_Y - 2);
    }

    /* ground + scrolling dashes */
    canvas_draw_line(canvas, 0, GROUND_Y, 127, GROUND_Y);
    int32_t dash = (int32_t)model->bg_off % 9;
    for(int32_t gx = -dash; gx < 128; gx += 9) {
        canvas_draw_line(canvas, gx, GROUND_Y + 4, gx + 4, GROUND_Y + 4);
    }

    /* obstacles */
    for(int i = 0; i < MAX_OBSTACLES; i++) {
        if(model->obstacles[i].x > -40.0f) {
            trail_draw_obstacle(canvas, &model->obstacles[i], model->frame);
        }
    }

    /* runner */
    bool ducking = (model->duck_held || (model->frame < model->duck_min_frame)) &&
                   model->y_off == 0.0f;
    int32_t feet_y = GROUND_Y - (int32_t)model->y_off;
    trail_draw_runner(canvas, RUNNER_X, feet_y, ducking, model->frame, model->y_off > 0.0f);
}

static void trail_draw_callback(Canvas* canvas, void* _model) {
    TrailModel* model = _model;
    char buf[32];

    canvas_clear(canvas);

    if(model->state == STATE_START) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 12, AlignCenter, AlignCenter, "TRAIL RUNNER");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, 23, AlignCenter, AlignCenter, "the haunted trail run");
        /* demo runner mid-screen */
        trail_draw_runner(canvas, 54, 44, false, model->frame, false);
        canvas_draw_line(canvas, 30, 44, 98, 44);
        canvas_draw_str_aligned(canvas, 64, 52, AlignCenter, AlignCenter, "UP jump   DOWN duck");
        canvas_draw_str_aligned(canvas, 64, 61, AlignCenter, AlignCenter, "OK start");
        return;
    }

    trail_draw_scene(canvas, model);

    /* HUD */
    canvas_set_font(canvas, FontSecondary);
    snprintf(buf, sizeof(buf), "BEST %ld", (long)model->best);
    canvas_draw_str(canvas, 2, 8, buf);
    snprintf(buf, sizeof(buf), "%ld", (long)trail_score(model));
    canvas_draw_str_aligned(canvas, 126, 8, AlignRight, AlignCenter, buf);

    if(model->state == STATE_DEAD) {
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_box(canvas, 19, 14, 90, 34);
        canvas_set_color(canvas, ColorBlack);
        canvas_draw_frame(canvas, 19, 14, 90, 34);
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 23, AlignCenter, AlignCenter, "THE TRAIL CLAIMS YOU");
        canvas_set_font(canvas, FontSecondary);
        snprintf(buf, sizeof(buf), "Score %ld   Best %ld", (long)trail_score(model), (long)model->best);
        canvas_draw_str_aligned(canvas, 64, 33, AlignCenter, AlignCenter, buf);
        canvas_draw_str_aligned(canvas, 64, 43, AlignCenter, AlignCenter, "OK run again  Back exit");
    }
}

/* ---- navigation / lifecycle ---------------------------------------------- */

static void trail_enter_callback(void* context) {
    TrailApp* app = context;
    with_view_model(
        app->view,
        TrailModel* model,
        {
            model->state = STATE_START;
            trail_reset_run(model);
        },
        true);
    furi_timer_start(app->timer, furi_ms_to_ticks(TICK_MS));
    app->timer_running = true;
}

static uint32_t trail_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE; /* Back leaves the app */
}

static TrailApp* trail_app_alloc(void) {
    TrailApp* app = malloc(sizeof(TrailApp));
    app->timer_running = false;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, trail_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(TrailModel));
    view_set_draw_callback(app->view, trail_draw_callback);
    view_set_enter_callback(app->view, trail_enter_callback);
    view_set_previous_callback(app->view, trail_previous_callback);

    with_view_model(
        app->view,
        TrailModel* model,
        {
            model->state = STATE_START;
            model->frame = 0;
            model->best = 0;
            trail_reset_run(model);
        },
        false);

    app->timer = furi_timer_alloc(trail_timer_callback, FuriTimerTypePeriodic, app);

    /* input via the input-events pubsub - never a view input hook */
    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_subscription =
        furi_pubsub_subscribe(app->input_pubsub, trail_input_callback, app);

    view_dispatcher_add_view(app->view_dispatcher, TRAIL_VIEW_ID, app->view);
    return app;
}

static void trail_app_free(TrailApp* app) {
    /* unsubscribe first: no pubsub callback may post into the
     * dispatcher while it is being torn down */
    if(app->input_subscription) {
        furi_pubsub_unsubscribe(app->input_pubsub, app->input_subscription);
        app->input_subscription = NULL;
    }
    furi_record_close(RECORD_INPUT_EVENTS);

    view_dispatcher_remove_view(app->view_dispatcher, TRAIL_VIEW_ID);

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

int32_t trail_runner_app(void* p) {
    UNUSED(p);
    srand(furi_get_tick());
    TrailApp* app = trail_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, TRAIL_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    trail_app_free(app);
    return 0;
}
