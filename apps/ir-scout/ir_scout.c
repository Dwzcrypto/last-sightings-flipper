/**
 * IR Scout — IR signal scanner, library, and universal TV remote.
 *
 * Two tools in one:
 *   LEARN: point any remote at the Flipper, press a button. The
 *   signal is decoded (NEC, Samsung32, Sony SIRC, RC5, RC6 and the
 *   other protocols the stock decoder knows) and the protocol,
 *   address and command are shown on screen; signals the decoder
 *   doesn't know are kept as RAW with their timing count. Signals
 *   can be named and saved to /ext/infrared/ir_scout/ in the stock
 *   .ir FlipperFormat, listed, re-sent, and deleted.
 *   UNIVERSAL TV: a small built-in table of widely published TV
 *   remote codes (Power, Vol+, Vol-, Mute, Input) for Samsung, LG,
 *   Sony, Vizio and TCL/Roku sets, sent as decoded messages.
 *
 * Architecture follows IR Vault v1.1, the post-forensics pattern:
 * stock GUI modules (Submenu, TextInput, TextBox, DialogEx, Popup)
 * handle their own keys, and the one custom view (Learn) registers
 * draw / enter / exit / previous callbacks ONLY. There is NO
 * view_set_input_callback anywhere in this app - forensics
 * (flipper-forensics/FINDINGS.md) identified that call as the one
 * import shared by every app that crashed Donald's Flipper and
 * absent from the one build that runs. When a signal is captured,
 * a stock DialogEx screen (Save / Retry) takes over.
 *
 * The infrared_signal_* helper library is NOT exported to external
 * apps in firmware 1.5.1, so TX uses infrared_send /
 * infrared_send_raw_ext and files use raw FlipperFormat calls -
 * the same approach as IR Vault. Storage is opened per operation
 * and closed immediately after; view enter callbacks do the minimum.
 */
#include <furi.h>
#include <furi_hal.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <gui/modules/text_input.h>
#include <gui/modules/text_box.h>
#include <gui/modules/popup.h>
#include <gui/modules/dialog_ex.h>

#include <storage/storage.h>
#include <flipper_format/flipper_format.h>

#include <infrared.h>
#include <infrared_worker.h>
#include <infrared_transmit.h>

#include <string.h>

#define TAG "IrScout"

#define IR_SCOUT_DIR      EXT_PATH("infrared/ir_scout")
#define IR_SCOUT_MAX      100
#define IR_SCOUT_NAME_SZ  128
#define IR_SCOUT_INPUT_SZ 32

typedef enum {
    ScoutViewMenu = 0,
    ScoutViewLearn,
    ScoutViewCaptured,
    ScoutViewTextInput,
    ScoutViewSaved,
    ScoutViewItem,
    ScoutViewBrand,
    ScoutViewRemote,
    ScoutViewAbout,
    ScoutViewDialog,
    ScoutViewPopup,
} ScoutView;

typedef enum {
    ScoutMenuLearn = 0,
    ScoutMenuUniversal,
    ScoutMenuSaved,
    ScoutMenuAbout,
} ScoutMenuIndex;

typedef enum {
    ScoutItemSend = 0,
    ScoutItemDelete,
} ScoutItemIndex;

typedef enum {
    ScoutEventSignalCaptured = 0,
} ScoutEvent;

/* One IR signal, owned by the app (replaces the non-exported
 * InfraredSignal type). timings is heap-allocated for raw signals. */
typedef struct {
    bool valid;
    bool is_raw;
    InfraredMessage message; /* parsed signals */
    uint32_t* timings; /* raw signals */
    size_t timings_count;
    uint32_t frequency;
    float duty_cycle;
} ScoutSignal;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;

    Submenu* submenu;
    View* learn_view;
    DialogEx* captured_dialog;
    TextInput* text_input;
    Submenu* saved_submenu;
    Submenu* item_submenu;
    Submenu* brand_submenu;
    Submenu* remote_submenu;
    TextBox* text_box;
    DialogEx* dialog_ex;
    Popup* popup;

    /* Learn state (worker lives only while the learn view is shown) */
    InfraredWorker* worker;
    bool rx_active;
    volatile bool captured_flag;
    ScoutSignal captured;
    /* DialogEx keeps a pointer to its text, so the captured summary
     * lives in the app struct, not on a stack. */
    char captured_text[128];

    char name_buf[IR_SCOUT_INPUT_SZ];

    /* Saved-signals list (display names without the .ir extension) */
    char (*saved_names)[IR_SCOUT_NAME_SZ];
    size_t saved_count;
    size_t selected_index;

    /* Universal remote state */
    uint8_t brand_index;

    uint32_t popup_target;
} ScoutApp;

static void scout_saved_item_callback(void* context, uint32_t index);
static void scout_remote_item_callback(void* context, uint32_t index);

static const char* scout_about_text =
    "IR SCOUT v1.0\n"
    "\n"
    "Learn: point any remote at\n"
    "the Flipper and press a\n"
    "button. Decoded signals show\n"
    "protocol, address, command.\n"
    "Unknown ones are kept RAW.\n"
    "\n"
    "Universal TV: published codes\n"
    "for Samsung, LG, Sony, Vizio\n"
    "and TCL/Roku TVs.\n"
    "\n"
    "Saved files live in\n"
    "SD Card/infrared/ir_scout/\n"
    "in stock .ir format - the\n"
    "stock Infrared app opens\n"
    "them too.\n"
    "\n"
    "By The Last Sightings";

/* ------------------------------------------------------------------ */
/* Universal TV code table                                             */
/*                                                                     */
/* Widely published remote codes, in the same address/command values */
/* the stock .ir files carry (Samsung/LG/Sony/Vizio match Donald's   */
/* own house-remote file). InfraredMessage.repeat is set false; the  */
/* send path applies each protocol's minimum repeat count, like the  */
/* stock app does.                                                   */
/* ------------------------------------------------------------------ */

typedef enum {
    FnPower = 0,
    FnVolUp,
    FnVolDown,
    FnMute,
    FnInput,
    FnCount,
} ScoutFunction;

static const char* const scout_function_names[FnCount] = {
    "Power",
    "Vol +",
    "Vol -",
    "Mute",
    "Input",
};

typedef struct {
    const char* brand;
    InfraredProtocol protocol;
    uint32_t address;
    uint32_t commands[FnCount]; /* indexed by ScoutFunction */
} ScoutBrand;

static const ScoutBrand scout_brands[] = {
    {"Samsung",
     InfraredProtocolSamsung32,
     0x0707,
     {0x02, 0x07, 0x0B, 0x0F, 0x01}},
    {"LG", InfraredProtocolNEC, 0x04, {0x08, 0x02, 0x03, 0x09, 0x0B}},
    {"Sony", InfraredProtocolSIRC, 0x01, {0x15, 0x12, 0x13, 0x14, 0x25}},
    {"Vizio", InfraredProtocolNEC, 0x04, {0x08, 0x02, 0x03, 0x09, 0x0B}},
    {"TCL / Roku TV", InfraredProtocolNEC, 0x04, {0x08, 0x02, 0x03, 0x09, 0x0B}},
};
#define SCOUT_BRAND_COUNT (sizeof(scout_brands) / sizeof(scout_brands[0]))

static void scout_signal_clear(ScoutSignal* signal) {
    free(signal->timings);
    memset(signal, 0, sizeof(ScoutSignal));
    signal->frequency = INFRARED_COMMON_CARRIER_FREQUENCY;
    signal->duty_cycle = INFRARED_COMMON_DUTY_CYCLE;
}

/* ------------------------------------------------------------------ */
/* Navigation helpers                                                  */
/* ------------------------------------------------------------------ */

static uint32_t scout_exit_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE;
}

static uint32_t scout_back_to_menu_callback(void* context) {
    UNUSED(context);
    return ScoutViewMenu;
}

static uint32_t scout_back_to_learn_callback(void* context) {
    UNUSED(context);
    return ScoutViewLearn;
}

static uint32_t scout_back_to_saved_callback(void* context) {
    UNUSED(context);
    return ScoutViewSaved;
}

static uint32_t scout_back_to_item_callback(void* context) {
    UNUSED(context);
    return ScoutViewItem;
}

static uint32_t scout_back_to_brand_callback(void* context) {
    UNUSED(context);
    return ScoutViewBrand;
}

static uint32_t scout_popup_back_callback(void* context) {
    ScoutApp* app = context;
    return app->popup_target;
}

static void
    scout_show_popup(ScoutApp* app, const char* header, const char* text, uint32_t target) {
    popup_set_header(app->popup, header, 64, 24, AlignCenter, AlignBottom);
    popup_set_text(app->popup, text, 64, 30, AlignCenter, AlignTop);
    popup_set_timeout(app->popup, 1500);
    popup_enable_timeout(app->popup);
    app->popup_target = target;
    view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewPopup);
}

static void scout_popup_timeout_callback(void* context) {
    ScoutApp* app = context;
    view_dispatcher_switch_to_view(app->view_dispatcher, app->popup_target);
}

/* ------------------------------------------------------------------ */
/* Learn view (draw-only custom view; keys belong to stock modules)    */
/* ------------------------------------------------------------------ */

static void scout_rx_stop(ScoutApp* app) {
    if(app->worker && app->rx_active) {
        infrared_worker_rx_stop(app->worker);
        app->rx_active = false;
    }
}

static void scout_rx_callback(void* context, InfraredWorkerSignal* signal) {
    ScoutApp* app = context;
    if(app->captured_flag) return;

    scout_signal_clear(&app->captured);

    if(infrared_worker_signal_is_decoded(signal)) {
        const InfraredMessage* message = infrared_worker_get_decoded_signal(signal);
        app->captured.message = *message;
        app->captured.is_raw = false;
        app->captured.valid = true;
    } else {
        const uint32_t* timings = NULL;
        size_t timings_count = 0;
        infrared_worker_get_raw_signal(signal, &timings, &timings_count);
        if(timings && timings_count > 0) {
            if(timings_count > MAX_TIMINGS_AMOUNT) timings_count = MAX_TIMINGS_AMOUNT;
            app->captured.timings = malloc(timings_count * sizeof(uint32_t));
            if(app->captured.timings) {
                memcpy(app->captured.timings, timings, timings_count * sizeof(uint32_t));
                app->captured.timings_count = timings_count;
                app->captured.is_raw = true;
                app->captured.valid = true;
            }
        }
    }

    if(app->captured.valid) {
        app->captured_flag = true;
        view_dispatcher_send_custom_event(app->view_dispatcher, ScoutEventSignalCaptured);
    }
}

static void scout_learn_draw(Canvas* canvas, void* model) {
    UNUSED(model);
    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 4, AlignCenter, AlignTop, "Learn Signal");

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 26, AlignCenter, AlignTop, "Point remote at Flipper");
    canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignTop, "& press a button...");
    canvas_draw_str_aligned(canvas, 64, 54, AlignCenter, AlignTop, "Back: Menu");
}

static void scout_learn_enter(void* context) {
    ScoutApp* app = context;
    app->captured_flag = false;
    scout_signal_clear(&app->captured);

    app->worker = infrared_worker_alloc();
    infrared_worker_rx_set_received_signal_callback(app->worker, scout_rx_callback, app);
    infrared_worker_rx_enable_signal_decoding(app->worker, true);
    infrared_worker_rx_enable_blink_on_receiving(app->worker, true);
    infrared_worker_rx_start(app->worker);
    app->rx_active = true;
}

static void scout_learn_exit(void* context) {
    ScoutApp* app = context;
    scout_rx_stop(app);
    if(app->worker) {
        infrared_worker_free(app->worker);
        app->worker = NULL;
    }
}

/* Handles the "signal captured" custom event (dispatcher level).
 * Stops RX and switches to the stock DialogEx captured screen,
 * which handles its own keys: "Save" names the signal, "Retry"
 * (or Back, via the dialog's previous callback) discards it and
 * listens again. The captured signal lives in the app struct, so
 * it survives the Learn view's exit (which stops/frees the worker). */
static void scout_handle_captured(ScoutApp* app) {
    scout_rx_stop(app);
    if(app->captured.is_raw) {
        snprintf(
            app->captured_text,
            sizeof(app->captured_text),
            "RAW signal\n%zu timings",
            app->captured.timings_count);
    } else {
        snprintf(
            app->captured_text,
            sizeof(app->captured_text),
            "Protocol: %s\nAddr: 0x%08lX\nCmd:  0x%08lX",
            infrared_get_protocol_name(app->captured.message.protocol),
            (unsigned long)app->captured.message.address,
            (unsigned long)app->captured.message.command);
    }
    dialog_ex_set_header(app->captured_dialog, "Signal Captured", 64, 6, AlignCenter, AlignTop);
    dialog_ex_set_text(app->captured_dialog, app->captured_text, 64, 22, AlignCenter, AlignTop);
    dialog_ex_set_left_button_text(app->captured_dialog, "Retry");
    dialog_ex_set_center_button_text(app->captured_dialog, "Save");
    dialog_ex_set_right_button_text(app->captured_dialog, NULL);
    view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewCaptured);
}

static void scout_captured_dialog_callback(DialogExResult result, void* context) {
    ScoutApp* app = context;
    if(result == DialogExResultCenter) {
        view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewTextInput);
    } else if(result == DialogExResultLeft) {
        /* Discard and listen again: re-entering Learn clears the
         * capture and restarts RX. */
        view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewLearn);
    }
}

/* ------------------------------------------------------------------ */
/* Saving (stock-compatible FlipperFormat IR file)                     */
/* ------------------------------------------------------------------ */

static void scout_sanitize_name(const char* in, char* out, size_t out_size) {
    size_t j = 0;
    for(size_t i = 0; in[i] != '\0' && j < out_size - 1; i++) {
        char c = in[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == ' ' || c == '-' || c == '_';
        out[j++] = ok ? c : '_';
    }
    while(j > 0 && out[j - 1] == ' ') j--;
    out[j] = '\0';
    if(j == 0) snprintf(out, out_size, "Signal");
}

static bool scout_save_signal(ScoutApp* app, const char* clean_name) {
    if(!app->captured.valid) return false;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(storage, IR_SCOUT_DIR);

    FuriString* path = furi_string_alloc_printf("%s/%s.ir", IR_SCOUT_DIR, clean_name);
    FlipperFormat* ff = flipper_format_file_alloc(storage);

    bool ok = flipper_format_file_open_new(ff, furi_string_get_cstr(path));
    if(ok) ok = flipper_format_write_header_cstr(ff, "IR signals file", 1);
    if(ok) ok = flipper_format_write_string_cstr(ff, "name", clean_name);

    if(ok && !app->captured.is_raw) {
        const InfraredMessage* message = &app->captured.message;
        uint8_t addr_len = infrared_get_protocol_address_length(message->protocol);
        uint8_t cmd_len = infrared_get_protocol_command_length(message->protocol);
        if(addr_len == 0 || addr_len > 4) addr_len = 4;
        if(cmd_len == 0 || cmd_len > 4) cmd_len = 4;
        uint8_t addr[4] = {0};
        uint8_t cmd[4] = {0};
        memcpy(addr, &message->address, addr_len);
        memcpy(cmd, &message->command, cmd_len);

        ok = flipper_format_write_string_cstr(ff, "type", "parsed");
        if(ok)
            ok = flipper_format_write_string_cstr(
                ff, "protocol", infrared_get_protocol_name(message->protocol));
        if(ok) ok = flipper_format_write_hex(ff, "address", addr, addr_len);
        if(ok) ok = flipper_format_write_hex(ff, "command", cmd, cmd_len);
    } else if(ok) {
        ok = flipper_format_write_string_cstr(ff, "type", "raw");
        if(ok) ok = flipper_format_write_uint32(ff, "frequency", &app->captured.frequency, 1);
        if(ok) ok = flipper_format_write_float(ff, "duty_cycle", &app->captured.duty_cycle, 1);
        if(ok)
            ok = flipper_format_write_uint32(
                ff, "data", app->captured.timings, app->captured.timings_count);
    }

    flipper_format_file_close(ff);
    flipper_format_free(ff);
    furi_string_free(path);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static void scout_name_callback(void* context) {
    ScoutApp* app = context;
    char clean[IR_SCOUT_INPUT_SZ];
    scout_sanitize_name(app->name_buf, clean, sizeof(clean));

    if(scout_save_signal(app, clean)) {
        scout_show_popup(app, "Saved!", clean, ScoutViewMenu);
    } else {
        scout_show_popup(app, "Save failed", "Name in use or SD error", ScoutViewMenu);
    }
}

/* ------------------------------------------------------------------ */
/* Loading + transmitting saved signals                                */
/* ------------------------------------------------------------------ */

static bool scout_load_signal(FlipperFormat* ff, ScoutSignal* out) {
    scout_signal_clear(out);

    FuriString* type = furi_string_alloc();
    bool ok = flipper_format_read_string(ff, "type", type);

    if(ok && strcmp(furi_string_get_cstr(type), "parsed") == 0) {
        FuriString* protocol = furi_string_alloc();
        ok = flipper_format_read_string(ff, "protocol", protocol);
        if(ok) {
            out->message.protocol = infrared_get_protocol_by_name(furi_string_get_cstr(protocol));
            ok = infrared_is_protocol_valid(out->message.protocol);
        }
        furi_string_free(protocol);

        const char* keys[2] = {"address", "command"};
        uint32_t* fields[2] = {&out->message.address, &out->message.command};
        for(size_t i = 0; ok && i < 2; i++) {
            uint32_t count = 0;
            uint8_t bytes[4] = {0};
            ok = flipper_format_get_value_count(ff, keys[i], &count);
            if(ok && (count == 0 || count > 4)) ok = false;
            if(ok) ok = flipper_format_read_hex(ff, keys[i], bytes, count);
            if(ok) {
                uint32_t value = 0;
                for(size_t b = 0; b < count; b++) value |= ((uint32_t)bytes[b]) << (8 * b);
                *fields[i] = value;
            }
        }
        out->message.repeat = false;
        out->is_raw = false;
        out->valid = ok;
    } else if(ok && strcmp(furi_string_get_cstr(type), "raw") == 0) {
        uint32_t count = 0;
        ok = flipper_format_read_uint32(ff, "frequency", &out->frequency, 1);
        if(ok) ok = flipper_format_read_float(ff, "duty_cycle", &out->duty_cycle, 1);
        if(ok) ok = flipper_format_get_value_count(ff, "data", &count);
        if(ok && (count == 0 || count > MAX_TIMINGS_AMOUNT)) ok = false;
        if(ok) {
            out->timings = malloc(count * sizeof(uint32_t));
            if(out->timings) {
                ok = flipper_format_read_uint32(ff, "data", out->timings, count);
                out->timings_count = count;
            } else {
                ok = false;
            }
        }
        out->is_raw = true;
        out->valid = ok;
    } else {
        ok = false;
    }

    furi_string_free(type);
    if(!ok) scout_signal_clear(out);
    return ok;
}

static void scout_send_message(const InfraredMessage* message) {
    size_t repeats = infrared_get_protocol_min_repeat_count(message->protocol);
    infrared_send(message, repeats > 0 ? (int)repeats : 1);
}

static bool scout_transmit_selected(ScoutApp* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    FuriString* path = furi_string_alloc_printf(
        "%s/%s.ir", IR_SCOUT_DIR, app->saved_names[app->selected_index]);
    FlipperFormat* ff = flipper_format_file_alloc(storage);

    ScoutSignal signal;
    memset(&signal, 0, sizeof(signal));

    bool ok = flipper_format_file_open_existing(ff, furi_string_get_cstr(path));
    if(ok) ok = scout_load_signal(ff, &signal);
    flipper_format_file_close(ff);
    flipper_format_free(ff);

    if(ok && signal.valid) {
        if(signal.is_raw) {
            infrared_send_raw_ext(
                signal.timings,
                (uint32_t)signal.timings_count,
                true,
                signal.frequency,
                signal.duty_cycle);
        } else {
            scout_send_message(&signal.message);
        }
    } else {
        ok = false;
    }

    scout_signal_clear(&signal);
    furi_string_free(path);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static void scout_delete_selected(ScoutApp* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    FuriString* path = furi_string_alloc_printf(
        "%s/%s.ir", IR_SCOUT_DIR, app->saved_names[app->selected_index]);
    storage_common_remove(storage, furi_string_get_cstr(path));
    furi_string_free(path);
    furi_record_close(RECORD_STORAGE);
}

/* ------------------------------------------------------------------ */
/* Saved signals list                                                  */
/* ------------------------------------------------------------------ */

static void scout_saved_enter(void* context) {
    ScoutApp* app = context;
    submenu_reset(app->saved_submenu);
    app->saved_count = 0;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* dir = storage_file_alloc(storage);
    if(storage_dir_open(dir, IR_SCOUT_DIR)) {
        FileInfo info;
        char name[256];
        while(storage_dir_read(dir, &info, name, sizeof(name))) {
            if(info.flags & FSF_DIRECTORY) continue;
            size_t len = strlen(name);
            if(len <= 3 || strcmp(name + len - 3, ".ir") != 0) continue;
            if(app->saved_count >= IR_SCOUT_MAX) break;

            char* entry = app->saved_names[app->saved_count];
            size_t copy = len - 3;
            if(copy >= IR_SCOUT_NAME_SZ) copy = IR_SCOUT_NAME_SZ - 1;
            memcpy(entry, name, copy);
            entry[copy] = '\0';

            submenu_add_item(
                app->saved_submenu, entry, app->saved_count, scout_saved_item_callback, app);
            app->saved_count++;
        }
    }
    storage_dir_close(dir);
    storage_file_free(dir);
    furi_record_close(RECORD_STORAGE);

    if(app->saved_count == 0) {
        submenu_add_item(
            app->saved_submenu, "(no saved signals)", 0, scout_saved_item_callback, app);
    }
    submenu_set_selected_item(app->saved_submenu, 0);
}

static void scout_saved_item_callback(void* context, uint32_t index) {
    ScoutApp* app = context;
    if(app->saved_count == 0 || index >= app->saved_count) return;
    app->selected_index = index;
    submenu_set_header(app->item_submenu, app->saved_names[index]);
    submenu_set_selected_item(app->item_submenu, 0);
    view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewItem);
}

/* ------------------------------------------------------------------ */
/* Universal TV remote                                                 */
/* ------------------------------------------------------------------ */

static void scout_brand_callback(void* context, uint32_t index) {
    ScoutApp* app = context;
    app->brand_index = (uint8_t)index;
    submenu_set_header(app->remote_submenu, scout_brands[index].brand);
    submenu_set_selected_item(app->remote_submenu, 0);
    view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewRemote);
}

static void scout_remote_item_callback(void* context, uint32_t index) {
    ScoutApp* app = context;
    const ScoutBrand* brand = &scout_brands[app->brand_index];

    InfraredMessage message;
    message.protocol = brand->protocol;
    message.address = brand->address;
    message.command = brand->commands[index];
    message.repeat = false;
    scout_send_message(&message);

    scout_show_popup(app, brand->brand, scout_function_names[index], ScoutViewRemote);
}

/* ------------------------------------------------------------------ */
/* Menu / item actions / dialog                                        */
/* ------------------------------------------------------------------ */

static void scout_menu_callback(void* context, uint32_t index) {
    ScoutApp* app = context;
    switch(index) {
    case ScoutMenuLearn:
        view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewLearn);
        break;
    case ScoutMenuUniversal:
        view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewBrand);
        break;
    case ScoutMenuSaved:
        view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewSaved);
        break;
    case ScoutMenuAbout:
        view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewAbout);
        break;
    }
}

static void scout_item_callback(void* context, uint32_t index) {
    ScoutApp* app = context;
    if(index == ScoutItemSend) {
        const char* name = app->saved_names[app->selected_index];
        if(scout_transmit_selected(app)) {
            scout_show_popup(app, "Sent!", name, ScoutViewSaved);
        } else {
            scout_show_popup(app, "Send failed", name, ScoutViewSaved);
        }
    } else if(index == ScoutItemDelete) {
        dialog_ex_set_header(app->dialog_ex, "Delete signal?", 64, 8, AlignCenter, AlignTop);
        dialog_ex_set_text(
            app->dialog_ex, app->saved_names[app->selected_index], 64, 24, AlignCenter, AlignTop);
        dialog_ex_set_left_button_text(app->dialog_ex, "Cancel");
        dialog_ex_set_right_button_text(app->dialog_ex, "Delete");
        view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewDialog);
    }
}

static void scout_dialog_callback(DialogExResult result, void* context) {
    ScoutApp* app = context;
    if(result == DialogExResultRight) {
        scout_delete_selected(app);
        view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewSaved);
    } else {
        view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewItem);
    }
}

/* ------------------------------------------------------------------ */
/* Dispatcher custom events                                            */
/* ------------------------------------------------------------------ */

static bool scout_custom_event_callback(void* context, uint32_t event) {
    ScoutApp* app = context;
    if(event == ScoutEventSignalCaptured) {
        scout_handle_captured(app);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Alloc / free / entry                                                */
/* ------------------------------------------------------------------ */

static ScoutApp* scout_app_alloc(void) {
    ScoutApp* app = malloc(sizeof(ScoutApp));
    memset(app, 0, sizeof(ScoutApp));

    scout_signal_clear(&app->captured);
    app->saved_names = malloc(sizeof(char[IR_SCOUT_NAME_SZ]) * IR_SCOUT_MAX);
    app->popup_target = ScoutViewMenu;

    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, scout_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    /* Main menu */
    app->submenu = submenu_alloc();
    submenu_add_item(app->submenu, "Learn Signal", ScoutMenuLearn, scout_menu_callback, app);
    submenu_add_item(app->submenu, "Universal TV", ScoutMenuUniversal, scout_menu_callback, app);
    submenu_add_item(app->submenu, "Saved Signals", ScoutMenuSaved, scout_menu_callback, app);
    submenu_add_item(app->submenu, "About", ScoutMenuAbout, scout_menu_callback, app);
    view_set_previous_callback(submenu_get_view(app->submenu), scout_exit_callback);
    view_dispatcher_add_view(app->view_dispatcher, ScoutViewMenu, submenu_get_view(app->submenu));

    /* Learn view (plain View, draw-only - no input callback) */
    app->learn_view = view_alloc();
    view_set_context(app->learn_view, app);
    view_set_draw_callback(app->learn_view, scout_learn_draw);
    view_set_enter_callback(app->learn_view, scout_learn_enter);
    view_set_exit_callback(app->learn_view, scout_learn_exit);
    view_set_previous_callback(app->learn_view, scout_back_to_menu_callback);
    view_dispatcher_add_view(app->view_dispatcher, ScoutViewLearn, app->learn_view);

    /* Captured-signal screen: stock DialogEx (keys handled by the
     * module itself). Back from here returns to Learn (retry). */
    app->captured_dialog = dialog_ex_alloc();
    dialog_ex_set_context(app->captured_dialog, app);
    dialog_ex_set_result_callback(app->captured_dialog, scout_captured_dialog_callback);
    view_set_previous_callback(
        dialog_ex_get_view(app->captured_dialog), scout_back_to_learn_callback);
    view_dispatcher_add_view(
        app->view_dispatcher, ScoutViewCaptured, dialog_ex_get_view(app->captured_dialog));

    /* Name input */
    app->text_input = text_input_alloc();
    text_input_set_header_text(app->text_input, "Name this signal");
    text_input_set_minimum_length(app->text_input, 1);
    text_input_set_result_callback(
        app->text_input, scout_name_callback, app, app->name_buf, sizeof(app->name_buf), true);
    view_set_previous_callback(text_input_get_view(app->text_input), scout_back_to_learn_callback);
    view_dispatcher_add_view(
        app->view_dispatcher, ScoutViewTextInput, text_input_get_view(app->text_input));

    /* Saved signals list (items rebuilt on every enter) */
    app->saved_submenu = submenu_alloc();
    view_set_enter_callback(submenu_get_view(app->saved_submenu), scout_saved_enter);
    view_set_previous_callback(submenu_get_view(app->saved_submenu), scout_back_to_menu_callback);
    view_dispatcher_add_view(
        app->view_dispatcher, ScoutViewSaved, submenu_get_view(app->saved_submenu));

    /* Per-signal actions */
    app->item_submenu = submenu_alloc();
    submenu_add_item(app->item_submenu, "Send Signal", ScoutItemSend, scout_item_callback, app);
    submenu_add_item(app->item_submenu, "Delete", ScoutItemDelete, scout_item_callback, app);
    view_set_previous_callback(submenu_get_view(app->item_submenu), scout_back_to_saved_callback);
    view_dispatcher_add_view(app->view_dispatcher, ScoutViewItem, submenu_get_view(app->item_submenu));

    /* Universal TV: brand picker */
    app->brand_submenu = submenu_alloc();
    submenu_set_header(app->brand_submenu, "TV brand");
    for(size_t i = 0; i < SCOUT_BRAND_COUNT; i++) {
        submenu_add_item(
            app->brand_submenu, scout_brands[i].brand, i, scout_brand_callback, app);
    }
    view_set_previous_callback(submenu_get_view(app->brand_submenu), scout_back_to_menu_callback);
    view_dispatcher_add_view(
        app->view_dispatcher, ScoutViewBrand, submenu_get_view(app->brand_submenu));

    /* Universal TV: remote screen (selecting a key sends it) */
    app->remote_submenu = submenu_alloc();
    for(size_t i = 0; i < FnCount; i++) {
        submenu_add_item(
            app->remote_submenu, scout_function_names[i], i, scout_remote_item_callback, app);
    }
    view_set_previous_callback(
        submenu_get_view(app->remote_submenu), scout_back_to_brand_callback);
    view_dispatcher_add_view(
        app->view_dispatcher, ScoutViewRemote, submenu_get_view(app->remote_submenu));

    /* About */
    app->text_box = text_box_alloc();
    text_box_set_text(app->text_box, scout_about_text);
    text_box_set_font(app->text_box, TextBoxFontText);
    view_set_previous_callback(text_box_get_view(app->text_box), scout_back_to_menu_callback);
    view_dispatcher_add_view(app->view_dispatcher, ScoutViewAbout, text_box_get_view(app->text_box));

    /* Delete confirmation */
    app->dialog_ex = dialog_ex_alloc();
    dialog_ex_set_context(app->dialog_ex, app);
    dialog_ex_set_result_callback(app->dialog_ex, scout_dialog_callback);
    view_set_previous_callback(dialog_ex_get_view(app->dialog_ex), scout_back_to_item_callback);
    view_dispatcher_add_view(app->view_dispatcher, ScoutViewDialog, dialog_ex_get_view(app->dialog_ex));

    /* Transient feedback popup */
    app->popup = popup_alloc();
    popup_set_context(app->popup, app);
    popup_set_callback(app->popup, scout_popup_timeout_callback);
    view_set_previous_callback(popup_get_view(app->popup), scout_popup_back_callback);
    view_dispatcher_add_view(app->view_dispatcher, ScoutViewPopup, popup_get_view(app->popup));

    return app;
}

static void scout_app_free(ScoutApp* app) {
    /* Safety: if the worker somehow survived, stop and free it */
    scout_rx_stop(app);
    if(app->worker) {
        infrared_worker_free(app->worker);
        app->worker = NULL;
    }
    scout_signal_clear(&app->captured);

    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewMenu);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewLearn);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewCaptured);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewTextInput);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewSaved);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewItem);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewBrand);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewRemote);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewAbout);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewDialog);
    view_dispatcher_remove_view(app->view_dispatcher, ScoutViewPopup);

    submenu_free(app->submenu);
    view_free(app->learn_view);
    dialog_ex_free(app->captured_dialog);
    text_input_free(app->text_input);
    submenu_free(app->saved_submenu);
    submenu_free(app->item_submenu);
    submenu_free(app->brand_submenu);
    submenu_free(app->remote_submenu);
    text_box_free(app->text_box);
    dialog_ex_free(app->dialog_ex);
    popup_free(app->popup);

    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);

    free(app->saved_names);
    free(app);
}

int32_t ir_scout_app(void* p) {
    UNUSED(p);
    ScoutApp* app = scout_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, ScoutViewMenu);
    view_dispatcher_run(app->view_dispatcher);
    scout_app_free(app);
    return 0;
}
