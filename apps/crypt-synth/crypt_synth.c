/* Crypt Synth - a dark little chiptune toy for the Flipper speaker.
 *
 * Two modes, picked from a stock Submenu:
 *   PLAY  - a 2-octave piano strip. Left/Right move the note,
 *           Up/Down shift the octave window, OK plays (hold OK and
 *           the note holds; release stops it).
 *   LOOPS - three built-in minor-key arpeggio loops in a Last
 *           Sightings mood (Graveyard Arp, Crypt Bass, Hollow
 *           Bells). OK starts/stops the loop.
 *
 * Sound comes from the exported speaker API (checked first in the
 * API 88.2 symbol table: furi_hal_speaker_acquire / start /
 * set_volume / stop / release are all exported). The speaker is
 * acquired when the synth view opens and released when it closes;
 * if another service owns it, the screen says "SPEAKER BUSY"
 * instead of fighting for it. Volume is capped at a sane level.
 *
 * Family rules apply: views register draw / enter / previous ONLY
 * (no view_set_input_callback - the Onikduls crash suspect), keys
 * arrive via the input pubsub as custom events (Press AND Release
 * are forwarded for OK, so notes can be held), and the loop player
 * runs on a FuriTimer through custom events.
 */

#include <furi.h>
#include <furi_hal.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>

#include <furi/core/pubsub.h>
#include <input/input.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SYNTH_VIEW_ID 0
#define MENU_VIEW_ID  1

#define EVENT_TICK        100
#define EVENT_KEY_UP      101
#define EVENT_KEY_DOWN    102
#define EVENT_KEY_LEFT    103
#define EVENT_KEY_RIGHT   104
#define EVENT_KEY_OK_DOWN 105
#define EVENT_KEY_OK_UP   106

#define MODE_PLAY 0
#define MODE_LOOP 1

#define VOLUME 0.6f

#define PLAY_MIN_MIDI 36 /* C2 */
#define PLAY_MAX_MIDI 83 /* B5 */

typedef struct {
    const char* name;
    uint16_t step_ms;
    const int8_t* notes; /* MIDI notes, 0 = rest */
    uint8_t len;
} Loop;

/* Graveyard Arp - A minor, A2 root */
static const int8_t loop_graveyard[] = {
    45, 48, 52, 57, 52, 48, 57, 52, 45, 48, 52, 57, 64, 57, 52, 48};
/* Crypt Bass - D minor pulse */
static const int8_t loop_bass[] = {38, 0, 38, 0, 41, 0, 38, 0, 36, 0, 36, 0, 43, 0, 41, 0};
/* Hollow Bells - E minor, sparse and high */
static const int8_t loop_bells[] = {76, 0, 0, 71, 0, 0, 74, 0, 67, 0, 0, 64, 0, 71, 0, 0};

static const Loop loops[] = {
    {"Graveyard Arp", 150, loop_graveyard, sizeof(loop_graveyard)},
    {"Crypt Bass", 170, loop_bass, sizeof(loop_bass)},
    {"Hollow Bells", 220, loop_bells, sizeof(loop_bells)},
};
#define LOOP_COUNT (sizeof(loops) / sizeof(loops[0]))

static const char* const note_names[12] = {
    "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

typedef struct {
    uint8_t mode;
    uint8_t loop_index;
    bool speaker_ok;
    /* PLAY state */
    uint8_t midi; /* current note */
    bool note_on;
    /* LOOP state */
    bool playing;
    uint8_t step;
} SynthModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    Submenu* submenu;
    FuriTimer* timer;
    bool timer_running;
    uint8_t menu_choice; /* 0 = play, 1..3 = loops */
    bool speaker_owned;
    FuriPubSub* input_pubsub;
    FuriPubSubSubscription* input_sub;
} SynthApp;

static float synth_freq(uint8_t midi) {
    return 440.0f * powf(2.0f, ((float)midi - 69.0f) / 12.0f);
}

static void synth_note_on(SynthApp* app, uint8_t midi) {
    if(!app->speaker_owned) return;
    furi_hal_speaker_start(synth_freq(midi), VOLUME);
}

static void synth_note_off(SynthApp* app) {
    if(!app->speaker_owned) return;
    furi_hal_speaker_stop();
}

/* ---- timer / loop player --------------------------------------------------------- */

static void synth_timer_callback(void* context) {
    SynthApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, EVENT_TICK);
}

static void synth_loop_step(SynthApp* app, SynthModel* model) {
    const Loop* loop = &loops[model->loop_index];
    int8_t note = loop->notes[model->step];
    if(note > 0) {
        synth_note_on(app, (uint8_t)note);
    } else {
        synth_note_off(app);
    }
    model->step = (model->step + 1) % loop->len;
}

static bool synth_custom_event_callback(void* context, uint32_t event) {
    SynthApp* app = context;

    if(event == EVENT_TICK) {
        with_view_model(
            app->view,
            SynthModel* model,
            {
                if(model->mode == MODE_LOOP && model->playing) {
                    synth_loop_step(app, model);
                }
            },
            true);
        return true;
    }

    switch(event) {
    case EVENT_KEY_LEFT:
        with_view_model(
            app->view,
            SynthModel* model,
            {
                if(model->mode == MODE_PLAY && model->midi > PLAY_MIN_MIDI) {
                    model->midi--;
                    if(model->note_on) synth_note_on(app, model->midi);
                }
            },
            true);
        return true;
    case EVENT_KEY_RIGHT:
        with_view_model(
            app->view,
            SynthModel* model,
            {
                if(model->mode == MODE_PLAY && model->midi < PLAY_MAX_MIDI) {
                    model->midi++;
                    if(model->note_on) synth_note_on(app, model->midi);
                }
            },
            true);
        return true;
    case EVENT_KEY_UP:
        with_view_model(
            app->view,
            SynthModel* model,
            {
                if(model->mode == MODE_PLAY && model->midi + 12 <= PLAY_MAX_MIDI) {
                    model->midi += 12;
                    if(model->note_on) synth_note_on(app, model->midi);
                }
            },
            true);
        return true;
    case EVENT_KEY_DOWN:
        with_view_model(
            app->view,
            SynthModel* model,
            {
                if(model->mode == MODE_PLAY && model->midi >= PLAY_MIN_MIDI + 12) {
                    model->midi -= 12;
                    if(model->note_on) synth_note_on(app, model->midi);
                }
            },
            true);
        return true;
    case EVENT_KEY_OK_DOWN:
        with_view_model(
            app->view,
            SynthModel* model,
            {
                if(model->mode == MODE_PLAY) {
                    model->note_on = true;
                    synth_note_on(app, model->midi);
                } else {
                    model->playing = !model->playing;
                    if(model->playing) {
                        model->step = 0;
                        synth_loop_step(app, model);
                        furi_timer_start(app->timer, furi_ms_to_ticks(loops[model->loop_index].step_ms));
                        app->timer_running = true;
                    } else {
                        if(app->timer_running) {
                            furi_timer_stop(app->timer);
                            app->timer_running = false;
                        }
                        synth_note_off(app);
                    }
                }
            },
            true);
        return true;
    case EVENT_KEY_OK_UP:
        with_view_model(
            app->view,
            SynthModel* model,
            {
                if(model->mode == MODE_PLAY && model->note_on) {
                    model->note_on = false;
                    synth_note_off(app);
                }
            },
            true);
        return true;
    default:
        return false;
    }
}

/* ---- input via pubsub (NEVER view_set_input_callback) ------------------------------- */

static void synth_input_callback(const void* message, void* context) {
    SynthApp* app = context;
    const InputEvent* event = message;

    uint32_t custom = 0;
    if(event->key == InputKeyOk) {
        if(event->type == InputTypePress) custom = EVENT_KEY_OK_DOWN;
        if(event->type == InputTypeRelease) custom = EVENT_KEY_OK_UP;
    } else if(event->type == InputTypePress || event->type == InputTypeRepeat) {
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
            break;
        }
    }
    if(custom != 0) {
        view_dispatcher_send_custom_event(app->view_dispatcher, custom);
    }
}

/* ---- draw ------------------------------------------------------------------------------ */

static bool synth_is_black_key(uint8_t midi) {
    uint8_t n = midi % 12;
    return n == 1 || n == 3 || n == 6 || n == 8 || n == 10;
}

static void synth_draw_callback(Canvas* canvas, void* _model) {
    SynthModel* model = _model;
    char buf[40];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "CRYPT SYNTH");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 92, 10, "v1.0");
    canvas_draw_line(canvas, 0, 13, 127, 13);

    if(!model->speaker_ok) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, "SPEAKER BUSY");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(
            canvas, 64, 46, AlignCenter, AlignCenter, "another app owns the speaker");
        canvas_draw_str_aligned(canvas, 64, 58, AlignCenter, AlignCenter, "Back = menu");
        return;
    }

    if(model->mode == MODE_PLAY) {
        /* Note name + frequency, big */
        canvas_set_font(canvas, FontPrimary);
        snprintf(
            buf,
            sizeof(buf),
            "%s%d",
            note_names[model->midi % 12],
            (int)(model->midi / 12) - 1);
        canvas_draw_str_aligned(canvas, 40, 26, AlignCenter, AlignCenter, buf);
        canvas_set_font(canvas, FontSecondary);
        snprintf(buf, sizeof(buf), "%d Hz", (int)(synth_freq(model->midi) + 0.5f));
        canvas_draw_str(canvas, 62, 26, buf);
        if(model->note_on) {
            canvas_draw_str(canvas, 100, 26, "ON");
        }

        /* 2-octave strip: 24 semitone cells from the window base.
         * Window base = the C at or below the current note's octave
         * pair start; keep the cursor inside by anchoring the window
         * to midi rounded down to a multiple of 24 from C2. */
        int base = PLAY_MIN_MIDI + ((model->midi - PLAY_MIN_MIDI) / 24) * 24;
        if(base + 23 > PLAY_MAX_MIDI) base = PLAY_MAX_MIDI - 23;
        for(int i = 0; i < 24; i++) {
            int x = 4 + i * 5;
            uint8_t m = (uint8_t)(base + i);
            if(m == model->midi) {
                canvas_draw_box(canvas, x, 36, 5, 14);
            } else if(synth_is_black_key(m)) {
                canvas_draw_box(canvas, x + 1, 36, 3, 8);
            } else {
                canvas_draw_frame(canvas, x, 36, 5, 14);
            }
        }
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str(canvas, 2, 60, "L/R note  U/D octave  hold OK = play");
    } else {
        const Loop* loop = &loops[model->loop_index];
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 26, AlignCenter, AlignCenter, loop->name);
        canvas_set_font(canvas, FontSecondary);
        snprintf(buf, sizeof(buf), "%d steps  %d ms", loop->len, loop->step_ms);
        canvas_draw_str_aligned(canvas, 64, 36, AlignCenter, AlignCenter, buf);

        /* Step LEDs */
        for(int i = 0; i < loop->len; i++) {
            int x = 16 + i * 6;
            if(model->playing && i == (model->step + loop->len - 1) % loop->len) {
                canvas_draw_box(canvas, x, 44, 4, 4);
            } else {
                canvas_draw_frame(canvas, x, 44, 4, 4);
            }
        }
        canvas_draw_str_aligned(
            canvas,
            64,
            60,
            AlignCenter,
            AlignCenter,
            model->playing ? "playing...  OK = stop" : "OK = play loop");
    }
}

/* ---- lifecycle ---------------------------------------------------------------------------- */

static void synth_enter_callback(void* context) {
    SynthApp* app = context;

    if(!furi_hal_speaker_is_mine()) {
        app->speaker_owned = furi_hal_speaker_acquire(1000);
    } else {
        app->speaker_owned = true;
    }
    if(app->speaker_owned) {
        furi_hal_speaker_set_volume(VOLUME);
    }

    with_view_model(
        app->view,
        SynthModel* model,
        {
            model->speaker_ok = app->speaker_owned;
            model->mode = (app->menu_choice == 0) ? MODE_PLAY : MODE_LOOP;
            model->loop_index = (app->menu_choice == 0) ? 0 : (uint8_t)(app->menu_choice - 1);
            model->playing = false;
            model->step = 0;
            model->note_on = false;
            model->midi = 57; /* A3 */
        },
        true);
}

static uint32_t synth_previous_callback(void* context) {
    SynthApp* app = context;
    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
    if(app->speaker_owned) {
        furi_hal_speaker_stop();
        furi_hal_speaker_release();
        app->speaker_owned = false;
    }
    return MENU_VIEW_ID;
}

static uint32_t menu_previous_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE;
}

static void synth_menu_callback(void* context, uint32_t index) {
    SynthApp* app = context;
    app->menu_choice = (uint8_t)index;
    view_dispatcher_switch_to_view(app->view_dispatcher, SYNTH_VIEW_ID);
}

static SynthApp* synth_app_alloc(void) {
    SynthApp* app = malloc(sizeof(SynthApp));
    memset(app, 0, sizeof(SynthApp));

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, synth_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    /* Draw / enter / previous ONLY - no view_set_input_callback. */
    app->view = view_alloc();
    view_set_context(app->view, app);
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(SynthModel));
    view_set_draw_callback(app->view, synth_draw_callback);
    view_set_enter_callback(app->view, synth_enter_callback);
    view_set_previous_callback(app->view, synth_previous_callback);

    app->timer = furi_timer_alloc(synth_timer_callback, FuriTimerTypePeriodic, app);

    app->submenu = submenu_alloc();
    submenu_set_header(app->submenu, "Crypt Synth");
    submenu_add_item(app->submenu, "Play keyboard", 0, synth_menu_callback, app);
    submenu_add_item(app->submenu, "Loop: Graveyard Arp", 1, synth_menu_callback, app);
    submenu_add_item(app->submenu, "Loop: Crypt Bass", 2, synth_menu_callback, app);
    submenu_add_item(app->submenu, "Loop: Hollow Bells", 3, synth_menu_callback, app);
    submenu_set_selected_item(app->submenu, 0);
    view_set_previous_callback(submenu_get_view(app->submenu), menu_previous_callback);

    view_dispatcher_add_view(app->view_dispatcher, SYNTH_VIEW_ID, app->view);
    view_dispatcher_add_view(app->view_dispatcher, MENU_VIEW_ID, submenu_get_view(app->submenu));

    app->input_pubsub = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input_pubsub, synth_input_callback, app);

    return app;
}

static void synth_app_free(SynthApp* app) {
    if(app->input_sub) {
        furi_pubsub_unsubscribe(app->input_pubsub, app->input_sub);
        app->input_sub = NULL;
    }
    if(app->input_pubsub) {
        furi_record_close(RECORD_INPUT_EVENTS);
        app->input_pubsub = NULL;
    }

    view_dispatcher_remove_view(app->view_dispatcher, SYNTH_VIEW_ID);
    view_dispatcher_remove_view(app->view_dispatcher, MENU_VIEW_ID);

    if(app->timer_running) {
        furi_timer_stop(app->timer);
        app->timer_running = false;
    }
    if(app->speaker_owned) {
        furi_hal_speaker_stop();
        furi_hal_speaker_release();
        app->speaker_owned = false;
    }

    furi_timer_free(app->timer);
    view_free(app->view);
    submenu_free(app->submenu);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    free(app);
}

int32_t crypt_synth_app(void* p) {
    UNUSED(p);
    SynthApp* app = synth_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, MENU_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);
    synth_app_free(app);
    return 0;
}
