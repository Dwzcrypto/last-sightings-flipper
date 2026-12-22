/**
 * Tag Reader — NFC tag reader/writer for standard Type 2 tags.
 *
 * READ: hold a tag to the back of the Flipper. The app detects
 * NFC-A tags (NTAG21x, MIFARE Ultralight, generic ISO14443-A),
 * shows UID / ATQA / SAK and a type guess, reads the NDEF records
 * on Type 2 tags (text and URL records are displayed), and saves a
 * tag info .txt to /ext/nfc/tag_reader/.
 *
 * WRITE: pick a preset (the blog URL, a "The Last Sightings" text
 * record, or a short custom text) and hold a blank/formatted
 * NTAG/Ultralight tag to the back. The app first reads the tag to
 * learn its exact type, then writes the NDEF message with the
 * stock MF Ultralight poller write mode - the same machinery the
 * stock NFC app uses to write cards.
 *
 * What the 1.5.1 external-app API does NOT give us (same limits
 * as any third-party app on stock firmware): MIFARE Classic keys/
 * sectors, DESFire, FeliCa and other non-Type-2 protocols are
 * detected by the scanner but not read - the app says so on screen
 * instead of pretending. NDEF has no exported parser in the API,
 * so the (small, standard) TLV/record handling is implemented
 * locally below.
 *
 * Architecture follows the post-forensics house pattern: stock GUI
 * modules handle their own keys; the two custom views (Read,
 * Write) register draw / enter / exit / previous callbacks ONLY.
 * There is NO view_set_input_callback anywhere in this app.
 * NFC work runs through the exported NfcScanner / NfcPoller
 * async APIs; their callbacks (NFC thread) only copy results into
 * the app struct and post dispatcher custom events - all state
 * changes and file I/O happen in the custom-event handlers on the
 * GUI thread, like IR Vault / IR Scout.
 */
#include <furi.h>
#include <furi_hal.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <gui/modules/text_input.h>
#include <gui/modules/text_box.h>

#include <storage/storage.h>

#include <nfc/nfc.h>
#include <nfc/nfc_scanner.h>
#include <nfc/nfc_poller.h>
#include <nfc/protocols/nfc_protocol.h>
#include <nfc/protocols/iso14443_3a/iso14443_3a.h>
#include <nfc/protocols/iso14443_3a/iso14443_3a_poller.h>
#include <nfc/protocols/mf_ultralight/mf_ultralight.h>
#include <nfc/protocols/mf_ultralight/mf_ultralight_poller.h>

#include <string.h>
#include <stdio.h>

#define TAG "TagReader"

#define TAG_READER_DIR EXT_PATH("nfc/tag_reader")
#define CUSTOM_TEXT_SZ 48
#define NDEF_TEXT_SZ   128
#define NDEF_URI_SZ    128
#define SCRATCH_SZ     1024 /* user-memory scratch (NTAG216 = 888 B) */

typedef enum {
    ReaderViewMenu = 0,
    ReaderViewRead,
    ReaderViewWriteMenu,
    ReaderViewWriteText,
    ReaderViewWrite,
    ReaderViewAbout,
} ReaderView;

typedef enum {
    ReaderMenuRead = 0,
    ReaderMenuWrite,
    ReaderMenuAbout,
} ReaderMenuIndex;

typedef enum {
    PresetBlogUrl = 0,
    PresetTlsText,
    PresetCustomText,
} WritePreset;

typedef enum {
    EvDetected = 0,
    EvUlReadDone,
    Ev3aDone,
    EvWriteDone,
    EvError,
} ReaderEvent;

typedef enum {
    ReadIdle = 0, /* scanning */
    ReadFound,
    ReadUnsupported,
    ReadError,
} ReadState;

typedef enum {
    WriteIdle = 0, /* scanning for a tag */
    WriteReadingTag, /* phase 1: UL poller read */
    WriteWriting, /* phase 2: UL poller write */
    WriteDone,
    WriteError,
} WriteState;

typedef enum {
    PurposeNone = 0,
    PurposeRead,
    PurposeWritePrep,
    PurposeWrite,
} PollerPurpose;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;

    Submenu* submenu;
    View* read_view;
    Submenu* write_submenu;
    TextInput* text_input;
    View* write_view;
    TextBox* text_box;

    Nfc* nfc;
    NfcScanner* scanner;
    NfcPoller* poller;
    PollerPurpose purpose;

    /* Scanner results (copied in the scanner callback) */
    NfcProtocol detected[8];
    size_t detected_count;
    volatile bool detected_flag;

    /* Read results */
    ReadState read_state;
    bool have_iso;
    Iso14443_3aData iso_data;
    MfUltralightData* ul_data; /* heap, mf_ultralight_alloc */
    bool have_ul;
    char type_name[48];
    char ndef_text[NDEF_TEXT_SZ];
    char ndef_uri[NDEF_URI_SZ];
    bool ndef_found;
    char saved_name[64]; /* file the info was saved to, "" if none */

    /* Write flow */
    WriteState write_state;
    uint8_t preset;
    char custom_text[CUSTOM_TEXT_SZ];
    MfUltralightData* write_data; /* heap */
    char status_line[64];
    char error_line[64];

    /* View-session guards: set on view enter, cleared on exit, so a
     * queued NFC custom event can't start new NFC work after the
     * user has already backed out of the view. */
    bool read_active;
    bool write_active;

    uint8_t* scratch; /* SCRATCH_SZ heap buffer for NDEF work */
} TagReaderApp;

/* Forward declarations (session teardown is used by the starters) */
static void reader_stop_scanner(TagReaderApp* app);
static void reader_stop_poller(TagReaderApp* app);

static const char* reader_about_text =
    "TAG READER v1.0\n"
    "\n"
    "Read: hold an NFC tag to the\n"
    "back of the Flipper. Shows\n"
    "UID, ATQA, SAK, tag type and\n"
    "any NDEF text/URL records on\n"
    "NTAG / Ultralight (Type 2)\n"
    "tags. Info is saved to\n"
    "SD Card/nfc/tag_reader/.\n"
    "\n"
    "Write: put a preset NDEF\n"
    "record (blog URL or text) on\n"
    "a blank NTAG/Ultralight tag.\n"
    "\n"
    "MIFARE Classic, DESFire and\n"
    "other non-Type-2 tags are\n"
    "detected but can't be read\n"
    "by ANY external app on stock\n"
    "firmware - including this one.\n"
    "\n"
    "By The Last Sightings";

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static const char* reader_protocol_name(NfcProtocol protocol) {
    switch(protocol) {
    case NfcProtocolIso14443_3a:
        return "ISO14443-A";
    case NfcProtocolIso14443_3b:
        return "ISO14443-B";
    case NfcProtocolIso14443_4a:
        return "ISO14443-4A";
    case NfcProtocolIso14443_4b:
        return "ISO14443-4B";
    case NfcProtocolIso15693_3:
        return "ISO15693";
    case NfcProtocolFelica:
        return "FeliCa";
    case NfcProtocolMfUltralight:
        return "MIFARE Ultralight";
    case NfcProtocolMfClassic:
        return "MIFARE Classic";
    case NfcProtocolMfPlus:
        return "MIFARE Plus";
    case NfcProtocolMfDesfire:
        return "MIFARE DESFire";
    case NfcProtocolSlix:
        return "SLIX (ISO15693)";
    case NfcProtocolSt25tb:
        return "ST25TB";
    default:
        return "Unknown";
    }
}

static bool reader_list_has(TagReaderApp* app, NfcProtocol protocol) {
    for(size_t i = 0; i < app->detected_count; i++) {
        if(app->detected[i] == protocol) return true;
    }
    return false;
}

static void reader_format_uid(const Iso14443_3aData* data, char* out, size_t out_size) {
    size_t pos = 0;
    out[0] = '\0';
    for(size_t i = 0; i < data->uid_len && pos + 3 < out_size; i++) {
        pos += snprintf(out + pos, out_size - pos, "%02X", data->uid[i]);
    }
}

static const char* reader_sak_guess(uint8_t sak) {
    switch(sak) {
    case 0x00:
        return "Ultralight / NTAG";
    case 0x08:
        return "MIFARE Classic 1K";
    case 0x09:
        return "MIFARE Mini";
    case 0x18:
        return "MIFARE Classic 4K";
    case 0x20:
        return "ISO14443-4 CPU card";
    case 0x28:
        return "ISO14443-4 card";
    default:
        return "ISO14443-A tag";
    }
}

/* ------------------------------------------------------------------ */
/* NDEF: minimal Type 2 TLV + record handling (no exported parser)   */
/* ------------------------------------------------------------------ */

/* URI prefix codes (NFC Forum URI RTD), common subset. */
static const char* reader_uri_prefix(uint8_t code) {
    switch(code) {
    case 0x01:
        return "http://www.";
    case 0x02:
        return "https://www.";
    case 0x03:
        return "http://";
    case 0x04:
        return "https://";
    case 0x05:
        return "tel:";
    case 0x06:
        return "mailto:";
    default:
        return "";
    }
}

/* Parse an NDEF message; store the first Text and first URI record. */
static void reader_parse_ndef_message(
    TagReaderApp* app,
    const uint8_t* msg,
    size_t len) {
    size_t off = 0;
    while(off < len) {
        if(off + 2 > len) break;
        uint8_t header = msg[off++];
        bool sr = (header & 0x10) != 0;
        bool il = (header & 0x08) != 0;
        uint8_t tnf = header & 0x07;

        uint8_t type_len = msg[off++];
        size_t payload_len;
        if(sr) {
            if(off + 1 > len) break;
            payload_len = msg[off++];
        } else {
            if(off + 4 > len) break;
            payload_len = ((size_t)msg[off] << 24) | ((size_t)msg[off + 1] << 16) |
                          ((size_t)msg[off + 2] << 8) | msg[off + 3];
            off += 4;
        }
        uint8_t id_len = 0;
        if(il) {
            if(off + 1 > len) break;
            id_len = msg[off++];
        }
        if(off + type_len + id_len + payload_len > len) break;

        const uint8_t* type = msg + off;
        const uint8_t* payload = msg + off + type_len + id_len;

        if(tnf == 0x01 && type_len == 1 && type[0] == 'T' && payload_len >= 1) {
            /* Text record: status byte (bit7=UTF-16, low6=lang len) */
            uint8_t status = payload[0];
            size_t lang_len = status & 0x3F;
            if(!(status & 0x80) && payload_len > 1 + lang_len) {
                size_t text_len = payload_len - 1 - lang_len;
                if(text_len >= NDEF_TEXT_SZ) text_len = NDEF_TEXT_SZ - 1;
                memcpy(app->ndef_text, payload + 1 + lang_len, text_len);
                app->ndef_text[text_len] = '\0';
                app->ndef_found = true;
            }
        } else if(tnf == 0x01 && type_len == 1 && type[0] == 'U' && payload_len >= 1) {
            const char* prefix = reader_uri_prefix(payload[0]);
            size_t plen = strlen(prefix);
            size_t rest = payload_len - 1;
            if(plen + rest >= NDEF_URI_SZ) rest = NDEF_URI_SZ - 1 - plen;
            memcpy(app->ndef_uri, prefix, plen);
            memcpy(app->ndef_uri + plen, payload + 1, rest);
            app->ndef_uri[plen + rest] = '\0';
            app->ndef_found = true;
        }

        off += type_len + id_len + payload_len;
        if(header & 0x40) break; /* ME: last record */
    }
}

/* Walk the Type 2 TLV area (user memory bytes) and parse the NDEF
 * message TLV (type 0x03) if present. */
static void reader_parse_type2(TagReaderApp* app, const uint8_t* mem, size_t len) {
    size_t off = 0;
    while(off < len) {
        uint8_t t = mem[off++];
        if(t == 0x00) continue; /* NULL TLV */
        if(t == 0xFE) break; /* Terminator TLV */
        if(off >= len) break;
        size_t tlv_len = mem[off++];
        if(tlv_len == 0xFF) {
            if(off + 2 > len) break;
            tlv_len = ((size_t)mem[off] << 8) | mem[off + 1];
            off += 2;
        }
        if(off + tlv_len > len) tlv_len = len - off;
        if(t == 0x03 && tlv_len > 0) {
            reader_parse_ndef_message(app, mem + off, tlv_len);
        }
        off += tlv_len;
    }
}

/* User-area geometry of a Type 2 tag, from its read data. */
static void reader_user_area(
    const MfUltralightData* data,
    uint16_t* first_page,
    uint16_t* last_page) {
    uint16_t total = data->pages_total;
    uint16_t config_num = mf_ultralight_get_config_page_num(data->type);
    uint16_t last = total - 1;
    if(config_num >= 5 && config_num < total) last = config_num - 1;
    uint8_t write_end = mf_ultralight_get_write_end_page(data->type);
    if(write_end >= 4 && write_end < last) last = write_end;
    *first_page = 4;
    *last_page = last;
}

/* Build the NDEF message for the chosen preset into scratch.
 * Returns message length, or 0 on failure. */
static size_t reader_build_ndef(TagReaderApp* app) {
    uint8_t* out = app->scratch;
    size_t pos = 0;

    if(app->preset == PresetBlogUrl) {
        /* URI record: prefix 0x04 = "https://" */
        const char* rest = "thelastsightings.blogspot.com";
        size_t rest_len = strlen(rest);
        out[pos++] = 0xD1; /* MB|ME|SR, TNF=well-known */
        out[pos++] = 0x01; /* type length */
        out[pos++] = (uint8_t)(1 + rest_len); /* payload length */
        out[pos++] = 'U';
        out[pos++] = 0x04;
        memcpy(out + pos, rest, rest_len);
        pos += rest_len;
    } else {
        const char* text = (app->preset == PresetTlsText) ? "The Last Sightings" :
                                                            app->custom_text;
        size_t text_len = strlen(text);
        if(text_len == 0) return 0;
        out[pos++] = 0xD1;
        out[pos++] = 0x01;
        out[pos++] = (uint8_t)(1 + 2 + text_len); /* status + "en" + text */
        out[pos++] = 'T';
        out[pos++] = 0x02; /* UTF-8, language length 2 */
        out[pos++] = 'e';
        out[pos++] = 'n';
        memcpy(out + pos, text, text_len);
        pos += text_len;
    }
    return pos;
}

/* Wrap an NDEF message in a Type 2 TLV (+ terminator). The stream
 * lands right after the message in scratch; returns total length. */
static size_t reader_wrap_tlv(TagReaderApp* app, size_t msg_len) {
    uint8_t* s = app->scratch;
    size_t hdr = (msg_len < 0xFF) ? 2 : 4;
    /* Shift the message right to make room for the TLV header */
    memmove(s + hdr, s, msg_len);
    s[0] = 0x03;
    if(msg_len < 0xFF) {
        s[1] = (uint8_t)msg_len;
    } else {
        s[1] = 0xFF;
        s[2] = (uint8_t)(msg_len >> 8);
        s[3] = (uint8_t)(msg_len & 0xFF);
    }
    s[hdr + msg_len] = 0xFE;
    return hdr + msg_len + 1;
}

/* ------------------------------------------------------------------ */
/* Tag info file                                                       */
/* ------------------------------------------------------------------ */

static void reader_save_info(TagReaderApp* app) {
    app->saved_name[0] = '\0';
    if(!app->have_iso) return;

    char uid[32];
    reader_format_uid(&app->iso_data, uid, sizeof(uid));

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(storage, TAG_READER_DIR);

    char path[96];
    snprintf(path, sizeof(path), "%s/tag_%s.txt", TAG_READER_DIR, uid);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        char line[192];
        int n = snprintf(
            line, sizeof(line), "Type: %s\nUID: %s\n", app->type_name, uid);
        storage_file_write(file, line, n);
        n = snprintf(
            line,
            sizeof(line),
            "ATQA: %02X %02X\nSAK: %02X\n",
            app->iso_data.atqa[0],
            app->iso_data.atqa[1],
            app->iso_data.sak);
        storage_file_write(file, line, n);
        if(app->have_ul) {
            n = snprintf(
                line,
                sizeof(line),
                "Pages: %u of %u read\n",
                app->ul_data->pages_read,
                app->ul_data->pages_total);
            storage_file_write(file, line, n);
        }
        if(app->ndef_text[0]) {
            n = snprintf(line, sizeof(line), "NDEF Text: %s\n", app->ndef_text);
            storage_file_write(file, line, n);
        }
        if(app->ndef_uri[0]) {
            n = snprintf(line, sizeof(line), "NDEF URL: %s\n", app->ndef_uri);
            storage_file_write(file, line, n);
        }
        storage_file_close(file);
        snprintf(app->saved_name, sizeof(app->saved_name), "tag_%s.txt", uid);
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

/* ------------------------------------------------------------------ */
/* NFC session management                                              */
/* ------------------------------------------------------------------ */

static void reader_scanner_callback(NfcScannerEvent event, void* context) {
    TagReaderApp* app = context;
    if(event.type == NfcScannerEventTypeDetected) {
        size_t n = event.data.protocol_num;
        if(n > 8) n = 8;
        for(size_t i = 0; i < n; i++) app->detected[i] = event.data.protocols[i];
        app->detected_count = n;
        app->detected_flag = true;
        view_dispatcher_send_custom_event(app->view_dispatcher, EvDetected);
    }
}

static void reader_start_scanner(TagReaderApp* app) {
    reader_stop_scanner(app);
    app->detected_count = 0;
    app->detected_flag = false;
    app->scanner = nfc_scanner_alloc(app->nfc);
    nfc_scanner_start(app->scanner, reader_scanner_callback, app);
}

static void reader_stop_scanner(TagReaderApp* app) {
    if(app->scanner) {
        nfc_scanner_stop(app->scanner);
        nfc_scanner_free(app->scanner);
        app->scanner = NULL;
    }
}

static void reader_stop_poller(TagReaderApp* app) {
    if(app->poller) {
        nfc_poller_stop(app->poller);
        nfc_poller_free(app->poller);
        app->poller = NULL;
    }
    app->purpose = PurposeNone;
}

static void reader_set_error(TagReaderApp* app, const char* text) {
    snprintf(app->error_line, sizeof(app->error_line), "%s", text);
}

/* ---- MF Ultralight poller callback (NFC thread) ---- */
static NfcCommand reader_ul_callback(NfcGenericEvent event, void* context) {
    TagReaderApp* app = context;
    if(event.protocol != NfcProtocolMfUltralight) {
        /* Parent-protocol (ISO14443-3a) events: an error here means
         * activation failed - surface it unless we already finished. */
        return NfcCommandContinue;
    }

    MfUltralightPollerEvent* ul_event = event.event_data;
    switch(ul_event->type) {
    case MfUltralightPollerEventTypeRequestMode:
        ul_event->data->poller_mode = (app->purpose == PurposeWrite) ?
                                          MfUltralightPollerModeWrite :
                                          MfUltralightPollerModeRead;
        return NfcCommandContinue;
    case MfUltralightPollerEventTypeAuthRequest:
        ul_event->data->auth_context.skip_auth = true;
        return NfcCommandContinue;
    case MfUltralightPollerEventTypeReadSuccess: {
        const MfUltralightData* data =
            (const MfUltralightData*)nfc_poller_get_data(app->poller);
        if(data && app->ul_data) {
            mf_ultralight_copy(app->ul_data, data);
            app->have_ul = true;
        }
        view_dispatcher_send_custom_event(app->view_dispatcher, EvUlReadDone);
        return NfcCommandStop;
    }
    case MfUltralightPollerEventTypeReadFailed:
        reader_set_error(app, "Couldn't read the tag.");
        view_dispatcher_send_custom_event(app->view_dispatcher, EvError);
        return NfcCommandStop;
    case MfUltralightPollerEventTypeRequestWriteData:
        ul_event->data->write_data = app->write_data;
        return NfcCommandContinue;
    case MfUltralightPollerEventTypeWriteSuccess:
        view_dispatcher_send_custom_event(app->view_dispatcher, EvWriteDone);
        return NfcCommandStop;
    case MfUltralightPollerEventTypeCardMismatch:
        reader_set_error(app, "Tag changed - type mismatch.");
        view_dispatcher_send_custom_event(app->view_dispatcher, EvError);
        return NfcCommandStop;
    case MfUltralightPollerEventTypeCardLocked:
        reader_set_error(app, "Tag is password-locked.");
        view_dispatcher_send_custom_event(app->view_dispatcher, EvError);
        return NfcCommandStop;
    case MfUltralightPollerEventTypeWriteFail:
        reader_set_error(app, "Write failed - hold tag still.");
        view_dispatcher_send_custom_event(app->view_dispatcher, EvError);
        return NfcCommandStop;
    default:
        return NfcCommandContinue;
    }
}

/* ---- ISO14443-3a poller callback (NFC thread) ---- */
static NfcCommand reader_3a_callback(NfcGenericEvent event, void* context) {
    TagReaderApp* app = context;
    if(event.protocol != NfcProtocolIso14443_3a) return NfcCommandContinue;

    Iso14443_3aPollerEvent* a_event = event.event_data;
    if(a_event->type == Iso14443_3aPollerEventTypeReady) {
        const Iso14443_3aData* data =
            (const Iso14443_3aData*)nfc_poller_get_data(app->poller);
        if(data) {
            app->iso_data = *data;
            app->have_iso = true;
        }
        view_dispatcher_send_custom_event(app->view_dispatcher, Ev3aDone);
        return NfcCommandStop;
    }
    reader_set_error(app, "Couldn't activate the tag.");
    view_dispatcher_send_custom_event(app->view_dispatcher, EvError);
    return NfcCommandStop;
}

static void reader_start_ul_poller(TagReaderApp* app, PollerPurpose purpose) {
    reader_stop_poller(app);
    app->purpose = purpose;
    app->poller = nfc_poller_alloc(app->nfc, NfcProtocolMfUltralight);
    nfc_poller_start(app->poller, reader_ul_callback, app);
}

static void reader_start_3a_poller(TagReaderApp* app) {
    reader_stop_poller(app);
    app->purpose = PurposeRead;
    app->poller = nfc_poller_alloc(app->nfc, NfcProtocolIso14443_3a);
    nfc_poller_start(app->poller, reader_3a_callback, app);
}

/* ------------------------------------------------------------------ */
/* Result assembly (GUI thread)                                        */
/* ------------------------------------------------------------------ */

static void reader_finish_ul_read(TagReaderApp* app) {
    if(!app->have_ul) return;
    const MfUltralightData* data = app->ul_data;

    app->iso_data = *data->iso14443_3a_data;
    app->have_iso = true;

    snprintf(
        app->type_name,
        sizeof(app->type_name),
        "%s",
        mf_ultralight_get_device_name(data, NfcDeviceNameTypeFull));

    /* NDEF: flatten the user pages into scratch and parse TLVs */
    uint16_t first, last;
    reader_user_area(data, &first, &last);
    size_t bytes = 0;
    for(uint16_t p = first; p <= last && bytes + 4 <= SCRATCH_SZ; p++) {
        memcpy(app->scratch + bytes, data->page[p].data, 4);
        bytes += 4;
    }
    app->ndef_text[0] = '\0';
    app->ndef_uri[0] = '\0';
    app->ndef_found = false;
    if(bytes > 0) reader_parse_type2(app, app->scratch, bytes);

    reader_save_info(app);
}

static void reader_finish_3a_read(TagReaderApp* app) {
    snprintf(app->type_name, sizeof(app->type_name), "%s", reader_sak_guess(app->iso_data.sak));
    app->ndef_text[0] = '\0';
    app->ndef_uri[0] = '\0';
    app->ndef_found = false;
    reader_save_info(app);
}

/* Prepare write_data: copy of the tag we just read, with the user
 * area replaced by our NDEF TLV stream (and a valid CC if the tag
 * didn't carry one). */
static bool reader_prepare_write(TagReaderApp* app) {
    if(!app->have_ul || !app->write_data) return false;
    mf_ultralight_copy(app->write_data, app->ul_data);
    MfUltralightData* w = app->write_data;

    size_t msg_len = reader_build_ndef(app);
    if(msg_len == 0) return false;
    size_t stream_len = reader_wrap_tlv(app, msg_len);

    uint16_t first, last;
    reader_user_area(w, &first, &last);
    size_t user_bytes = (size_t)(last - first + 1) * 4;
    if(stream_len > user_bytes) return false; /* doesn't fit this tag */

    /* Capability Container (page 3): write a valid one only if the
     * tag doesn't already carry the 0xE1 magic. */
    if(w->page[3].data[0] != 0xE1) {
        w->page[3].data[0] = 0xE1;
        w->page[3].data[1] = 0x10;
        w->page[3].data[2] = (uint8_t)(user_bytes / 8);
        w->page[3].data[3] = 0x00;
    }

    for(uint16_t p = first; p <= last; p++) {
        size_t off = (size_t)(p - first) * 4;
        for(size_t b = 0; b < 4; b++) {
            size_t idx = off + b;
            w->page[p].data[b] = (idx < stream_len) ? app->scratch[idx] : 0x00;
        }
    }
    w->pages_read = w->pages_total;
    return true;
}

/* ------------------------------------------------------------------ */
/* Custom events (GUI thread): the state machines                      */
/* ------------------------------------------------------------------ */

static bool reader_custom_event_callback(void* context, uint32_t event) {
    TagReaderApp* app = context;

    switch(event) {
    case EvDetected: {
        if(!app->detected_flag) return true;
        app->detected_flag = false;
        bool in_read = app->read_active && (app->read_state == ReadIdle);
        bool in_write = app->write_active && (app->write_state == WriteIdle);
        if(!in_read && !in_write) return true;

        reader_stop_scanner(app);

        if(reader_list_has(app, NfcProtocolMfUltralight)) {
            if(in_write) {
                app->write_state = WriteReadingTag;
                snprintf(app->status_line, sizeof(app->status_line), "Reading tag type...");
                reader_start_ul_poller(app, PurposeWritePrep);
            } else {
                reader_start_ul_poller(app, PurposeRead);
            }
        } else if(reader_list_has(app, NfcProtocolIso14443_3a) && in_read) {
            reader_start_3a_poller(app);
        } else {
            /* Detected something we can't read */
            char name[40];
            snprintf(
                name,
                sizeof(name),
                "%s",
                app->detected_count ? reader_protocol_name(app->detected[0]) : "Unknown");
            if(in_write) {
                app->write_state = WriteError;
                snprintf(app->error_line, sizeof(app->error_line), "Not a Type 2 tag (%s)", name);
            } else {
                snprintf(app->type_name, sizeof(app->type_name), "%s", name);
                app->read_state = ReadUnsupported;
            }
        }
        return true;
    }
    case EvUlReadDone:
        reader_stop_poller(app);
        if(app->write_active && app->write_state == WriteReadingTag) {
            if(reader_prepare_write(app)) {
                app->write_state = WriteWriting;
                snprintf(app->status_line, sizeof(app->status_line), "Writing - keep tag still...");
                reader_start_ul_poller(app, PurposeWrite);
            } else {
                app->write_state = WriteError;
                reader_set_error(app, "Record doesn't fit this tag.");
            }
        } else if(app->read_active) {
            reader_finish_ul_read(app);
            app->read_state = ReadFound;
        }
        return true;
    case Ev3aDone:
        reader_stop_poller(app);
        if(app->read_active) {
            reader_finish_3a_read(app);
            app->read_state = ReadFound;
        }
        return true;
    case EvWriteDone:
        reader_stop_poller(app);
        if(app->write_active) app->write_state = WriteDone;
        return true;
    case EvError:
        reader_stop_poller(app);
        if(app->write_active &&
           (app->write_state == WriteReadingTag || app->write_state == WriteWriting)) {
            app->write_state = WriteError;
        } else if(app->read_active && app->read_state == ReadIdle) {
            app->read_state = ReadError;
        }
        return true;
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* Read view (draw-only)                                               */
/* ------------------------------------------------------------------ */

static void reader_read_draw(Canvas* canvas, void* model) {
    /* The view model holds a pointer back to the app (set at alloc);
     * all displayed state is only mutated on the GUI thread. */
    TagReaderApp* app = *(TagReaderApp**)model;
    char buf[48];
    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "TAG READER");
    canvas_draw_line(canvas, 0, 13, 127, 13);
    canvas_set_font(canvas, FontSecondary);

    switch(app->read_state) {
    case ReadIdle:
        canvas_draw_str_aligned(canvas, 64, 28, AlignCenter, AlignCenter, "Hold an NFC tag");
        canvas_draw_str_aligned(canvas, 64, 40, AlignCenter, AlignCenter, "to the back");
        canvas_draw_str_aligned(canvas, 64, 52, AlignCenter, AlignCenter, "of the Flipper...");
        break;
    case ReadFound: {
        char uid[32];
        reader_format_uid(&app->iso_data, uid, sizeof(uid));
        snprintf(buf, sizeof(buf), "Type: %.40s", app->type_name);
        canvas_draw_str(canvas, 2, 23, buf);
        snprintf(buf, sizeof(buf), "UID: %s", uid);
        canvas_draw_str(canvas, 2, 33, buf);
        snprintf(
            buf,
            sizeof(buf),
            "ATQA: %02X%02X  SAK: %02X",
            app->iso_data.atqa[1],
            app->iso_data.atqa[0],
            app->iso_data.sak);
        canvas_draw_str(canvas, 2, 43, buf);
        if(app->ndef_uri[0]) {
            char line[NDEF_URI_SZ + 8];
            snprintf(line, sizeof(line), "URL: %.100s", app->ndef_uri);
            canvas_draw_str(canvas, 2, 53, line);
        } else if(app->ndef_text[0]) {
            char line[NDEF_TEXT_SZ + 8];
            snprintf(line, sizeof(line), "Text: %.98s", app->ndef_text);
            canvas_draw_str(canvas, 2, 53, line);
        } else if(app->have_ul) {
            canvas_draw_str(canvas, 2, 53, "No NDEF records found");
        } else {
            canvas_draw_str(canvas, 2, 53, "(not a Type 2 tag)");
        }
        if(app->saved_name[0]) {
            canvas_draw_str_aligned(canvas, 64, 62, AlignCenter, AlignCenter, "Info saved to SD");
        }
        break;
    }
    case ReadUnsupported:
        canvas_draw_str_aligned(canvas, 64, 26, AlignCenter, AlignCenter, "Detected:");
        canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignCenter, app->type_name);
        canvas_draw_str_aligned(
            canvas, 64, 52, AlignCenter, AlignCenter, "Can't read this type.");
        break;
    case ReadError:
        canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignCenter, "Read failed");
        canvas_draw_str_aligned(canvas, 64, 46, AlignCenter, AlignCenter, app->error_line);
        break;
    }
}

static void reader_read_enter(void* context) {
    TagReaderApp* app = context;
    app->read_active = true;
    app->read_state = ReadIdle;
    app->have_iso = false;
    app->have_ul = false;
    app->saved_name[0] = '\0';
    app->error_line[0] = '\0';
    reader_start_scanner(app);
}

static void reader_read_exit(void* context) {
    TagReaderApp* app = context;
    app->read_active = false;
    reader_stop_scanner(app);
    reader_stop_poller(app);
}

/* ------------------------------------------------------------------ */
/* Write view (draw-only)                                              */
/* ------------------------------------------------------------------ */

static void reader_write_draw(Canvas* canvas, void* model) {
    TagReaderApp* app = *(TagReaderApp**)model;
    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "WRITE TAG");
    canvas_draw_line(canvas, 0, 13, 127, 13);
    canvas_set_font(canvas, FontSecondary);

    switch(app->write_state) {
    case WriteIdle:
        canvas_draw_str_aligned(canvas, 64, 28, AlignCenter, AlignCenter, "Hold a blank NTAG /");
        canvas_draw_str_aligned(canvas, 64, 40, AlignCenter, AlignCenter, "Ultralight tag to");
        canvas_draw_str_aligned(canvas, 64, 52, AlignCenter, AlignCenter, "the back...");
        break;
    case WriteReadingTag:
    case WriteWriting:
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, app->status_line);
        canvas_draw_str_aligned(canvas, 64, 50, AlignCenter, AlignCenter, "Don't move the tag");
        break;
    case WriteDone:
        canvas_draw_str_aligned(canvas, 64, 30, AlignCenter, AlignCenter, "DONE!");
        canvas_draw_str_aligned(canvas, 64, 44, AlignCenter, AlignCenter, "NDEF record written.");
        canvas_draw_str_aligned(canvas, 64, 56, AlignCenter, AlignCenter, "Back: menu");
        break;
    case WriteError:
        canvas_draw_str_aligned(canvas, 64, 28, AlignCenter, AlignCenter, "WRITE FAILED");
        canvas_draw_str_aligned(canvas, 64, 44, AlignCenter, AlignCenter, app->error_line);
        canvas_draw_str_aligned(canvas, 64, 58, AlignCenter, AlignCenter, "Back: menu");
        break;
    }
}

static void reader_write_enter(void* context) {
    TagReaderApp* app = context;
    app->write_active = true;
    app->write_state = WriteIdle;
    app->have_ul = false;
    app->error_line[0] = '\0';
    reader_start_scanner(app);
}

static void reader_write_exit(void* context) {
    TagReaderApp* app = context;
    app->write_active = false;
    reader_stop_scanner(app);
    reader_stop_poller(app);
}

/* ------------------------------------------------------------------ */
/* Navigation / menus                                                  */
/* ------------------------------------------------------------------ */

static uint32_t reader_exit_callback(void* context) {
    UNUSED(context);
    return VIEW_NONE;
}

static uint32_t reader_back_to_menu_callback(void* context) {
    UNUSED(context);
    return ReaderViewMenu;
}

static uint32_t reader_back_to_write_menu_callback(void* context) {
    UNUSED(context);
    return ReaderViewWriteMenu;
}

static void reader_menu_callback(void* context, uint32_t index) {
    TagReaderApp* app = context;
    switch(index) {
    case ReaderMenuRead:
        view_dispatcher_switch_to_view(app->view_dispatcher, ReaderViewRead);
        break;
    case ReaderMenuWrite:
        view_dispatcher_switch_to_view(app->view_dispatcher, ReaderViewWriteMenu);
        break;
    case ReaderMenuAbout:
        view_dispatcher_switch_to_view(app->view_dispatcher, ReaderViewAbout);
        break;
    }
}

static void reader_preset_callback(void* context, uint32_t index) {
    TagReaderApp* app = context;
    app->preset = (uint8_t)index;
    if(index == PresetCustomText) {
        view_dispatcher_switch_to_view(app->view_dispatcher, ReaderViewWriteText);
    } else {
        view_dispatcher_switch_to_view(app->view_dispatcher, ReaderViewWrite);
    }
}

static void reader_text_done_callback(void* context) {
    TagReaderApp* app = context;
    view_dispatcher_switch_to_view(app->view_dispatcher, ReaderViewWrite);
}

/* ------------------------------------------------------------------ */
/* Alloc / free / entry                                                */
/* ------------------------------------------------------------------ */

static TagReaderApp* reader_app_alloc(void) {
    TagReaderApp* app = malloc(sizeof(TagReaderApp));
    memset(app, 0, sizeof(TagReaderApp));
    app->ul_data = mf_ultralight_alloc();
    app->write_data = mf_ultralight_alloc();
    app->scratch = malloc(SCRATCH_SZ);
    app->preset = PresetBlogUrl;
    snprintf(app->custom_text, sizeof(app->custom_text), "The Last Sightings");

    app->nfc = nfc_alloc();
    app->gui = furi_record_open(RECORD_GUI);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, reader_custom_event_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    /* Main menu */
    app->submenu = submenu_alloc();
    submenu_add_item(app->submenu, "Read Tag", ReaderMenuRead, reader_menu_callback, app);
    submenu_add_item(app->submenu, "Write Tag", ReaderMenuWrite, reader_menu_callback, app);
    submenu_add_item(app->submenu, "About", ReaderMenuAbout, reader_menu_callback, app);
    view_set_previous_callback(submenu_get_view(app->submenu), reader_exit_callback);
    view_dispatcher_add_view(app->view_dispatcher, ReaderViewMenu, submenu_get_view(app->submenu));

    /* Read view (draw-only custom view; model holds the app pointer) */
    app->read_view = view_alloc();
    view_set_context(app->read_view, app);
    view_allocate_model(app->read_view, ViewModelTypeLocking, sizeof(TagReaderApp*));
    with_view_model(
        app->read_view, TagReaderApp** model, { *model = app; }, false);
    view_set_draw_callback(app->read_view, reader_read_draw);
    view_set_enter_callback(app->read_view, reader_read_enter);
    view_set_exit_callback(app->read_view, reader_read_exit);
    view_set_previous_callback(app->read_view, reader_back_to_menu_callback);
    view_dispatcher_add_view(app->view_dispatcher, ReaderViewRead, app->read_view);

    /* Write preset picker */
    app->write_submenu = submenu_alloc();
    submenu_set_header(app->write_submenu, "Write what?");
    submenu_add_item(
        app->write_submenu, "Blog URL", PresetBlogUrl, reader_preset_callback, app);
    submenu_add_item(
        app->write_submenu,
        "Text: The Last Sightings",
        PresetTlsText,
        reader_preset_callback,
        app);
    submenu_add_item(
        app->write_submenu, "Custom text...", PresetCustomText, reader_preset_callback, app);
    view_set_previous_callback(
        submenu_get_view(app->write_submenu), reader_back_to_menu_callback);
    view_dispatcher_add_view(
        app->view_dispatcher, ReaderViewWriteMenu, submenu_get_view(app->write_submenu));

    /* Custom text input */
    app->text_input = text_input_alloc();
    text_input_set_header_text(app->text_input, "Short text for the tag");
    text_input_set_minimum_length(app->text_input, 1);
    text_input_set_result_callback(
        app->text_input,
        reader_text_done_callback,
        app,
        app->custom_text,
        sizeof(app->custom_text),
        true);
    view_set_previous_callback(
        text_input_get_view(app->text_input), reader_back_to_write_menu_callback);
    view_dispatcher_add_view(
        app->view_dispatcher, ReaderViewWriteText, text_input_get_view(app->text_input));

    /* Write view (draw-only custom view; model holds the app pointer) */
    app->write_view = view_alloc();
    view_set_context(app->write_view, app);
    view_allocate_model(app->write_view, ViewModelTypeLocking, sizeof(TagReaderApp*));
    with_view_model(
        app->write_view, TagReaderApp** model, { *model = app; }, false);
    view_set_draw_callback(app->write_view, reader_write_draw);
    view_set_enter_callback(app->write_view, reader_write_enter);
    view_set_exit_callback(app->write_view, reader_write_exit);
    view_set_previous_callback(app->write_view, reader_back_to_menu_callback);
    view_dispatcher_add_view(app->view_dispatcher, ReaderViewWrite, app->write_view);

    /* About */
    app->text_box = text_box_alloc();
    text_box_set_text(app->text_box, reader_about_text);
    text_box_set_font(app->text_box, TextBoxFontText);
    view_set_previous_callback(text_box_get_view(app->text_box), reader_back_to_menu_callback);
    view_dispatcher_add_view(app->view_dispatcher, ReaderViewAbout, text_box_get_view(app->text_box));

    return app;
}

static void reader_app_free(TagReaderApp* app) {
    reader_stop_scanner(app);
    reader_stop_poller(app);

    view_dispatcher_remove_view(app->view_dispatcher, ReaderViewMenu);
    view_dispatcher_remove_view(app->view_dispatcher, ReaderViewRead);
    view_dispatcher_remove_view(app->view_dispatcher, ReaderViewWriteMenu);
    view_dispatcher_remove_view(app->view_dispatcher, ReaderViewWriteText);
    view_dispatcher_remove_view(app->view_dispatcher, ReaderViewWrite);
    view_dispatcher_remove_view(app->view_dispatcher, ReaderViewAbout);

    submenu_free(app->submenu);
    view_free(app->read_view);
    submenu_free(app->write_submenu);
    text_input_free(app->text_input);
    view_free(app->write_view);
    text_box_free(app->text_box);

    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);

    nfc_free(app->nfc);
    mf_ultralight_free(app->ul_data);
    mf_ultralight_free(app->write_data);
    free(app->scratch);
    free(app);
}

int32_t tag_reader_app(void* p) {
    UNUSED(p);
    TagReaderApp* app = reader_app_alloc();
    view_dispatcher_switch_to_view(app->view_dispatcher, ReaderViewMenu);
    view_dispatcher_run(app->view_dispatcher);
    reader_app_free(app);
    return 0;
}
