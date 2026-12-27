#include "ui/apps/book/book_notes_ui.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <lvgl.h>
#include <esp_log.h>
#include "boards/common/bluetooth/ble_hid_keyboard.h"
#include "business/reader/book_annotations.h"
#include "business/reader/book_notes.h"
#include "ui/apps/book/book_screen_priv.h"
#include "ui/apps/book/reader/book_text_select.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_keyboard.h"

namespace {

constexpr const char* TAG = "BookNotesUi";

struct DrawerState {
    lv_obj_t* overlay = nullptr;
    lv_obj_t* title = nullptr;
    lv_obj_t* voice_btn = nullptr;
    lv_obj_t* voice_lbl = nullptr;
    lv_obj_t* list = nullptr;
    lv_obj_t* input_box = nullptr;
    lv_obj_t* textarea = nullptr;
    lv_obj_t* keyboard = nullptr;
    lv_timer_t* poll_timer = nullptr;
    std::string book_path;
    int chapter = 0;
    int page = 0;
    bool prev_recording = false;
    bool prev_playing = false;
    std::string playing_id;
};

DrawerState s_ui{};
lv_timer_t* s_bg_rec_timer = nullptr;

bool CaptureCurrentLocation(std::string& path, int& chapter, int& page) {
    auto& st = Book_State();
    if (!st.reader.session || !st.reader.session->IsOpen()) {
        return false;
    }
    path = st.reader.session->Info().path;
    chapter = st.reader.session->CurrentTocIndex();
    page = st.reader.session->CurrentPage();
    return !path.empty();
}

void BgRecPoll(lv_timer_t* timer) {
    if (!BookNotes_IsRecording()) {
        const auto snap = BookNotes_GetRecSnapshot();
        if (snap.state == BookNoteRecState::Saved) {
            char msg[64];
            std::snprintf(msg, sizeof(msg), "Note saved (%us)", static_cast<unsigned>(snap.duration_ms / 1000));
            ScreenShowToast(msg);
            HapticPulseIfEnabled();
        } else if (snap.state == BookNoteRecState::Error && !snap.last_error.empty()) {
            ScreenShowToast(snap.last_error.c_str());
        }
        lv_timer_delete(timer);
        if (s_bg_rec_timer == timer) {
            s_bg_rec_timer = nullptr;
        }
    }
}

void RefreshList();

void FormatDuration(char* out, size_t out_sz, uint32_t ms) {
    const uint32_t sec = ms / 1000;
    std::snprintf(out, out_sz, "%u:%02u", static_cast<unsigned>(sec / 60), static_cast<unsigned>(sec % 60));
}

void StyleBtn(lv_obj_t* btn, bool primary, lv_coord_t radius = 12) {
    lv_obj_set_style_bg_color(btn, primary ? UiColorForeground() : UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btn, UiColorForeground(), 0);
    lv_obj_set_style_border_width(btn, primary ? 0 : 2, 0);
    lv_obj_set_style_radius(btn, radius, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    HapticAttachClick(btn);
}

void UpdateVoiceBtn() {
    if (!s_ui.voice_btn || !lv_obj_is_valid(s_ui.voice_btn) || !s_ui.voice_lbl) {
        return;
    }
    const auto snap = BookNotes_GetRecSnapshot();
    const bool rec = BookNotes_IsRecording();
    if (rec) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "Stop (%us)", static_cast<unsigned>(snap.duration_ms / 1000));
        lv_label_set_text(s_ui.voice_lbl, buf);
        lv_obj_set_style_bg_color(s_ui.voice_btn, UiColorForeground(), 0);
        lv_obj_set_style_text_color(s_ui.voice_lbl, UiColorBackground(), 0);
    } else {
        lv_label_set_text(s_ui.voice_lbl, "+ Voice Note");
        lv_obj_set_style_bg_color(s_ui.voice_btn, UiColorBackground(), 0);
        lv_obj_set_style_text_color(s_ui.voice_lbl, UiColorForeground(), 0);
    }
}

void OnPollTimer(lv_timer_t*) {
    if (!s_ui.overlay || !lv_obj_is_valid(s_ui.overlay)) {
        return;
    }
    const bool rec = BookNotes_IsRecording();
    const bool playing = BookNotes_IsPlaying();
    if (rec || rec != s_ui.prev_recording) {
        UpdateVoiceBtn();
        if (!rec && s_ui.prev_recording) {
            const auto snap = BookNotes_GetRecSnapshot();
            if (snap.state == BookNoteRecState::Saved) {
                HapticPulseIfEnabled();
            } else if (snap.state == BookNoteRecState::Error && !snap.last_error.empty()) {
                ScreenShowToast(snap.last_error.c_str());
            }
            RefreshList();
        }
        s_ui.prev_recording = rec;
    }
    if (playing != s_ui.prev_playing) {
        if (!playing) {
            s_ui.playing_id.clear();
        }
        s_ui.prev_playing = playing;
        RefreshList();
    }
}

void OnCloseClick(lv_event_t*) {
    BookNotesUi_CloseDrawer();
}

void OnVoiceClick(lv_event_t*) {
    if (BookNotes_IsRecording()) {
        BookNotes_StopVoice();
        UpdateVoiceBtn();
        return;
    }
    HapticPulseIfEnabled();
    if (!BookNotes_StartVoice(s_ui.book_path, s_ui.chapter, s_ui.page)) {
        ScreenShowToast("Mic busy");
        return;
    }
    s_ui.prev_recording = true;
    UpdateVoiceBtn();
}

void CloseTextComposer() {
    BleHidKeyboard_SetListener(nullptr, nullptr);
    if (s_ui.keyboard && lv_obj_is_valid(s_ui.keyboard)) {
        lv_obj_delete(s_ui.keyboard);
    }
    s_ui.keyboard = nullptr;
    if (s_ui.input_box && lv_obj_is_valid(s_ui.input_box)) {
        lv_obj_delete(s_ui.input_box);
    }
    s_ui.input_box = nullptr;
    s_ui.textarea = nullptr;
}

void SaveComposedText() {
    if (!s_ui.textarea || !lv_obj_is_valid(s_ui.textarea)) {
        CloseTextComposer();
        return;
    }
    const char* raw = lv_textarea_get_text(s_ui.textarea);
    if (raw && raw[0] != '\0') {
        if (BookNotes_AddText(s_ui.book_path, s_ui.chapter, s_ui.page, raw)) {
            ScreenShowToast("Text note saved");
        } else {
            ScreenShowToast("Save failed");
        }
    }
    CloseTextComposer();
    RefreshList();
}

void OnKeyboardEvent(ScreenKeyboardEvent ev, const char*, void*) {
    if (ev == ScreenKeyboardEvent::kConfirm) {
        SaveComposedText();
    }
}

void SaveComposedText();

void OnBleKeyAsync(void* user_data) {
    const uintptr_t packed = reinterpret_cast<uintptr_t>(user_data);
    const auto type = static_cast<BleHidKeyType>((packed >> 8) & 0xFF);
    const char ch = static_cast<char>(packed & 0xFF);
    if (!s_ui.textarea || !lv_obj_is_valid(s_ui.textarea)) {
        return;
    }
    switch (type) {
        case BleHidKeyType::Char: {
            char s[2] = {ch, '\0'};
            lv_textarea_add_text(s_ui.textarea, s);
            break;
        }
        case BleHidKeyType::Backspace:
            lv_textarea_delete_char(s_ui.textarea);
            break;
        case BleHidKeyType::Enter:
            lv_textarea_add_char(s_ui.textarea, '\n');
            break;
        case BleHidKeyType::Escape:
            CloseTextComposer();
            break;
        case BleHidKeyType::Tab:
            lv_textarea_add_text(s_ui.textarea, "  ");
            break;
        case BleHidKeyType::ArrowLeft:
            lv_textarea_cursor_left(s_ui.textarea);
            break;
        case BleHidKeyType::ArrowRight:
            lv_textarea_cursor_right(s_ui.textarea);
            break;
        case BleHidKeyType::ArrowUp:
            lv_textarea_cursor_up(s_ui.textarea);
            break;
        case BleHidKeyType::ArrowDown:
            lv_textarea_cursor_down(s_ui.textarea);
            break;
        default:
            break;
    }
}

void OnBleKey(const BleHidKeyEvent& ev, void*) {
    if ((ev.mods & 0x01u) && ev.type == BleHidKeyType::Enter) {
        ScreenLvAsync([](void*) { SaveComposedText(); }, nullptr);
        return;
    }
    const uintptr_t packed = (static_cast<uintptr_t>(ev.type) << 8) | static_cast<unsigned char>(ev.ch);
    ScreenLvAsync(OnBleKeyAsync, reinterpret_cast<void*>(packed));
}

void OpenTextComposerWithPrefill(const std::string& prefill) {
    if (!s_ui.overlay || !lv_obj_is_valid(s_ui.overlay) || s_ui.input_box) {
        return;
    }
    const lv_coord_t kb_h = ScreenKeyboardPreferredHeight();
    const lv_coord_t w = LV_HOR_RES - 48;
    lv_obj_t* box = lv_obj_create(s_ui.overlay);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, w, 170);
    lv_obj_align(box, LV_ALIGN_BOTTOM_MID, 0, -(kb_h + 16));
    lv_obj_set_style_bg_color(box, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, UiColorForeground(), 0);
    lv_obj_set_style_border_width(box, 2, 0);
    lv_obj_set_style_radius(box, 14, 0);
    lv_obj_set_style_pad_all(box, 12, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* ta = lv_textarea_create(box);
    lv_obj_set_size(ta, w - 28, 142);
    lv_textarea_set_placeholder_text(ta, "Type note for this page...");
    lv_textarea_set_max_length(ta, 500);
    if (!prefill.empty()) {
        lv_textarea_set_text(ta, prefill.c_str());
    }
    lv_obj_set_style_text_font(ta, UiFont(), 0);
    lv_obj_set_style_text_color(ta, UiColorForeground(), 0);
    lv_obj_set_style_bg_color(ta, UiColorBackground(), 0);
    lv_obj_set_style_border_width(ta, 0, 0);
    ScreenKeyboardPrepareInput(ta);

    s_ui.input_box = box;
    s_ui.textarea = ta;
    BleHidKeyboard_SetListener(OnBleKey, nullptr);
    s_ui.keyboard = ScreenKeyboardCreate(s_ui.overlay, ta, OnKeyboardEvent, nullptr, false);
    if (s_ui.keyboard) {
        ScreenKeyboardBindInput(s_ui.keyboard, ta, CloseTextComposer);
        ScreenKeyboardShow(s_ui.keyboard);
    }
}

void OnTextNoteClick(lv_event_t*) {
    OpenTextComposerWithPrefill({});
}

struct RowCtx {
    std::string id;
    std::string file;
};

void FreeRowCtx(lv_event_t* e) {
    delete static_cast<RowCtx*>(lv_event_get_user_data(e));
}

void OnPlayNote(lv_event_t* e) {
    auto* ctx = static_cast<RowCtx*>(lv_event_get_user_data(e));
    if (!ctx) {
        return;
    }
    if (s_ui.playing_id == ctx->id && BookNotes_IsPlaying()) {
        BookNotes_StopPlay();
        s_ui.playing_id.clear();
        s_ui.prev_playing = false;
        RefreshList();
        return;
    }
    if (BookNotes_PlayVoice(ctx->file)) {
        s_ui.playing_id = ctx->id;
        s_ui.prev_playing = true;
        RefreshList();
    } else {
        ScreenShowToast("Cannot play note");
    }
}

void OnDeleteNote(lv_event_t* e) {
    auto* ctx = static_cast<RowCtx*>(lv_event_get_user_data(e));
    if (!ctx) {
        return;
    }
    if (s_ui.playing_id == ctx->id) {
        BookNotes_StopPlay();
        s_ui.playing_id.clear();
    }
    if (BookNotes_Delete(s_ui.book_path, ctx->id)) {
        RefreshList();
    } else {
        ScreenShowToast("Delete failed");
    }
}

void OnDeleteAnnotation(lv_event_t* e) {
    auto* ctx = static_cast<RowCtx*>(lv_event_get_user_data(e));
    if (!ctx) {
        return;
    }
    if (BookAnnotations_Delete(s_ui.book_path, ctx->id)) {
        BookTextSelect_RefreshMarks();
        RefreshList();
    } else {
        ScreenShowToast("Delete failed");
    }
}

void RefreshList() {
    if (!s_ui.list || !lv_obj_is_valid(s_ui.list)) {
        return;
    }
    lv_obj_clean(s_ui.list);
    auto notes = BookNotes_List(s_ui.book_path);
    auto anns = BookAnnotations_List(s_ui.book_path);
    // Current page notes first, then newest first.
    std::stable_sort(notes.begin(), notes.end(), [](const BookNoteEntry& a, const BookNoteEntry& b) {
        const bool a_here = (a.chapter == s_ui.chapter && a.page == s_ui.page);
        const bool b_here = (b.chapter == s_ui.chapter && b.page == s_ui.page);
        if (a_here != b_here) {
            return a_here;
        }
        return a.ts > b.ts;
    });
    std::stable_sort(anns.begin(), anns.end(), [](const BookAnnotationEntry& a, const BookAnnotationEntry& b) {
        const bool a_here = (a.chapter == s_ui.chapter && a.page == s_ui.page);
        const bool b_here = (b.chapter == s_ui.chapter && b.page == s_ui.page);
        if (a_here != b_here) {
            return a_here;
        }
        return a.ts > b.ts;
    });

    const lv_font_t* body_font = UiFont();
    const lv_font_t* cap_font = UiFont(UiFontRole::Caption);
    if (!cap_font) {
        cap_font = body_font;
    }

    if (notes.empty() && anns.empty()) {
        lv_obj_t* empty = lv_label_create(s_ui.list);
        lv_label_set_text(empty, "No notes yet.\nLong-press a word to highlight/note, or hold side AI key for voice.");
        lv_obj_set_width(empty, LV_HOR_RES - 80);
        lv_obj_set_style_text_font(empty, body_font, 0);
        lv_obj_set_style_text_color(empty, UiColorForeground(), 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(empty, 48, 0);
        return;
    }

    const lv_coord_t row_w = LV_HOR_RES - 64;
    for (const auto& n : notes) {
        const bool is_here = (n.chapter == s_ui.chapter && n.page == s_ui.page);
        lv_obj_t* row = lv_obj_create(s_ui.list);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, row_w);
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(row, UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(row, UiColorForeground(), 0);
        lv_obj_set_style_border_side(
            row, static_cast<lv_border_side_t>(is_here ? (LV_BORDER_SIDE_LEFT | LV_BORDER_SIDE_BOTTOM) : LV_BORDER_SIDE_BOTTOM),
            0);
        lv_obj_set_style_border_width(row, is_here ? 5 : 1, 0);
        lv_obj_set_style_pad_all(row, 14, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(row, 8, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        char meta[64];
        if (n.type == BookNoteType::Voice) {
            char dur[16];
            FormatDuration(dur, sizeof(dur), n.duration_ms);
            std::snprintf(meta, sizeof(meta), "%sCh %d · Pg %d  [Voice %s]", is_here ? "★ " : "", n.chapter + 1,
                          n.page + 1, dur);
        } else {
            std::snprintf(meta, sizeof(meta), "%sCh %d · Pg %d  [Text]", is_here ? "★ " : "", n.chapter + 1,
                          n.page + 1);
        }
        lv_obj_t* meta_lbl = lv_label_create(row);
        lv_label_set_text(meta_lbl, meta);
        lv_obj_set_style_text_font(meta_lbl, cap_font, 0);
        lv_obj_set_style_text_color(meta_lbl, UiColorForeground(), 0);

        if (n.type == BookNoteType::Text && !n.text.empty()) {
            lv_obj_t* txt_lbl = lv_label_create(row);
            lv_label_set_text(txt_lbl, n.text.c_str());
            lv_obj_set_width(txt_lbl, row_w - 36);
            lv_label_set_long_mode(txt_lbl, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_font(txt_lbl, body_font, 0);
            lv_obj_set_style_text_color(txt_lbl, UiColorForeground(), 0);
        }

        lv_obj_t* actions = lv_obj_create(row);
        lv_obj_remove_style_all(actions);
        lv_obj_set_size(actions, row_w - 36, 48);
        lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(actions, 12, 0);
        lv_obj_clear_flag(actions, LV_OBJ_FLAG_SCROLLABLE);

        if (n.type == BookNoteType::Voice) {
            auto* pctx = new RowCtx{n.id, n.file};
            const bool active = (s_ui.playing_id == n.id && BookNotes_IsPlaying());
            lv_obj_t* pbtn = lv_button_create(actions);
            lv_obj_set_size(pbtn, 120, 44);
            StyleBtn(pbtn, active, 10);
            lv_obj_t* plbl = lv_label_create(pbtn);
            lv_label_set_text(plbl, active ? "Stop" : "Play");
            lv_obj_set_style_text_font(plbl, cap_font, 0);
            lv_obj_set_style_text_color(plbl, active ? UiColorBackground() : UiColorForeground(), 0);
            lv_obj_center(plbl);
            lv_obj_add_event_cb(pbtn, OnPlayNote, LV_EVENT_CLICKED, pctx);
            lv_obj_add_event_cb(pbtn, FreeRowCtx, LV_EVENT_DELETE, pctx);
        }

        auto* dctx = new RowCtx{n.id, n.file};
        lv_obj_t* dbtn = lv_button_create(actions);
        lv_obj_set_size(dbtn, 96, 44);
        StyleBtn(dbtn, false, 10);
        lv_obj_t* dlbl = lv_label_create(dbtn);
        lv_label_set_text(dlbl, "Del");
        lv_obj_set_style_text_font(dlbl, cap_font, 0);
        lv_obj_set_style_text_color(dlbl, UiColorForeground(), 0);
        lv_obj_center(dlbl);
        lv_obj_add_event_cb(dbtn, OnDeleteNote, LV_EVENT_CLICKED, dctx);
        lv_obj_add_event_cb(dbtn, FreeRowCtx, LV_EVENT_DELETE, dctx);
    }

    for (const auto& a : anns) {
        const bool is_here = (a.chapter == s_ui.chapter && a.page == s_ui.page);
        lv_obj_t* row = lv_obj_create(s_ui.list);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, row_w);
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(row, UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(row, UiColorForeground(), 0);
        lv_obj_set_style_border_side(
            row, static_cast<lv_border_side_t>(is_here ? (LV_BORDER_SIDE_LEFT | LV_BORDER_SIDE_BOTTOM) : LV_BORDER_SIDE_BOTTOM),
            0);
        lv_obj_set_style_border_width(row, is_here ? 5 : 1, 0);
        lv_obj_set_style_pad_all(row, 14, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(row, 8, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        char meta[64];
        std::snprintf(meta, sizeof(meta), "%sCh %d · Pg %d  [%s]", is_here ? "★ " : "", a.chapter + 1, a.page + 1,
                      a.kind == BookAnnotationKind::Strikeout ? "Strikeout" : "Highlight");
        lv_obj_t* meta_lbl = lv_label_create(row);
        lv_label_set_text(meta_lbl, meta);
        lv_obj_set_style_text_font(meta_lbl, cap_font, 0);
        lv_obj_set_style_text_color(meta_lbl, UiColorForeground(), 0);

        if (!a.quote.empty()) {
            lv_obj_t* q_lbl = lv_label_create(row);
            lv_label_set_text(q_lbl, a.quote.c_str());
            lv_obj_set_width(q_lbl, row_w - 36);
            lv_label_set_long_mode(q_lbl, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_font(q_lbl, body_font, 0);
            lv_obj_set_style_text_color(q_lbl, UiColorForeground(), 0);
        }

        auto* dctx = new RowCtx{a.id, {}};
        lv_obj_t* dbtn = lv_button_create(row);
        lv_obj_set_size(dbtn, 96, 44);
        StyleBtn(dbtn, false, 10);
        lv_obj_t* dlbl = lv_label_create(dbtn);
        lv_label_set_text(dlbl, "Del");
        lv_obj_set_style_text_font(dlbl, cap_font, 0);
        lv_obj_set_style_text_color(dlbl, UiColorForeground(), 0);
        lv_obj_center(dlbl);
        lv_obj_add_event_cb(dbtn, OnDeleteAnnotation, LV_EVENT_CLICKED, dctx);
        lv_obj_add_event_cb(dbtn, FreeRowCtx, LV_EVENT_DELETE, dctx);
    }
}

void OnOverlayDeleted(lv_event_t*) {
    BleHidKeyboard_SetListener(nullptr, nullptr);
    if (s_ui.poll_timer) {
        lv_timer_delete(s_ui.poll_timer);
        s_ui.poll_timer = nullptr;
    }
    BookNotes_StopPlay();
    if (BookNotes_IsRecording()) {
        BookNotes_StopVoice();
    }
    s_ui = {};
}

}  // namespace

void BookNotesUi_ToggleVoice() {
    if (BookNotes_IsRecording()) {
        BookNotes_StopVoice();
        ScreenShowToast("Saving voice note…");
        return;
    }
    std::string path;
    int chapter = 0;
    int page = 0;
    if (!CaptureCurrentLocation(path, chapter, page)) {
        ScreenShowToast("Open a book first");
        return;
    }
    HapticPulseIfEnabled();
    if (!BookNotes_StartVoice(path, chapter, page)) {
        ScreenShowToast("Mic busy");
        return;
    }
    ScreenShowToast("Recording note… (hold AI to stop)");
    if (!s_bg_rec_timer) {
        s_bg_rec_timer = lv_timer_create(BgRecPoll, 400, nullptr);
    }
}

void BookNotesUi_OpenDrawer() {
    if (s_ui.overlay && lv_obj_is_valid(s_ui.overlay)) {
        return;
    }
    auto& st = Book_State();
    if (!st.reader.read_scr || !lv_obj_is_valid(st.reader.read_scr)) {
        return;
    }
    std::string path;
    int chapter = 0;
    int page = 0;
    if (!CaptureCurrentLocation(path, chapter, page)) {
        ScreenShowToast("Open a book first");
        return;
    }
    s_ui = {};
    s_ui.book_path = path;
    s_ui.chapter = chapter;
    s_ui.page = page;
    s_ui.prev_recording = BookNotes_IsRecording();
    s_ui.prev_playing = BookNotes_IsPlaying();

    lv_obj_t* ov = lv_obj_create(st.reader.read_scr);
    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(ov, 0, 0);
    lv_obj_set_style_bg_color(ov, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, 0);
    lv_obj_clear_flag(ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(ov, OnOverlayDeleted, LV_EVENT_DELETE, nullptr);
    s_ui.overlay = ov;

    // Solid black header bar.
    lv_obj_t* hdr = lv_obj_create(ov);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_HOR_RES, 96);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    char title_buf[64];
    std::snprintf(title_buf, sizeof(title_buf), "Notes · Ch %d · Pg %d", chapter + 1, page + 1);
    s_ui.title = lv_label_create(hdr);
    lv_label_set_text(s_ui.title, title_buf);
    lv_obj_set_style_text_font(s_ui.title, UiFont(UiFontRole::LargeEmphasis), 0);
    lv_obj_set_style_text_color(s_ui.title, UiColorBackground(), 0);
    lv_obj_align(s_ui.title, LV_ALIGN_LEFT_MID, 28, 0);

    lv_obj_t* close_btn = lv_button_create(hdr);
    lv_obj_set_size(close_btn, 112, 54);
    lv_obj_align(close_btn, LV_ALIGN_RIGHT_MID, -20, 0);
    lv_obj_set_style_bg_color(close_btn, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(close_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(close_btn, 12, 0);
    HapticAttachClick(close_btn);
    lv_obj_t* close_lbl = lv_label_create(close_btn);
    lv_label_set_text(close_lbl, "Close");
    lv_obj_set_style_text_font(close_lbl, UiFont(), 0);
    lv_obj_set_style_text_color(close_lbl, UiColorForeground(), 0);
    lv_obj_center(close_lbl);
    lv_obj_add_event_cb(close_btn, OnCloseClick, LV_EVENT_CLICKED, nullptr);

    // Action row: + Voice Note | + Text Note
    const lv_coord_t btn_w = (LV_HOR_RES - 48 - 16) / 2;
    s_ui.voice_btn = lv_button_create(ov);
    lv_obj_set_pos(s_ui.voice_btn, 24, 116);
    lv_obj_set_size(s_ui.voice_btn, btn_w, 68);
    StyleBtn(s_ui.voice_btn, false, 14);
    s_ui.voice_lbl = lv_label_create(s_ui.voice_btn);
    lv_obj_set_style_text_font(s_ui.voice_lbl, UiFont(), 0);
    lv_obj_center(s_ui.voice_lbl);
    lv_obj_add_event_cb(s_ui.voice_btn, OnVoiceClick, LV_EVENT_CLICKED, nullptr);
    UpdateVoiceBtn();

    lv_obj_t* txt_btn = lv_button_create(ov);
    lv_obj_set_pos(txt_btn, 24 + btn_w + 16, 116);
    lv_obj_set_size(txt_btn, btn_w, 68);
    StyleBtn(txt_btn, true, 14);
    lv_obj_t* txt_lbl = lv_label_create(txt_btn);
    lv_label_set_text(txt_lbl, "+ Text Note");
    lv_obj_set_style_text_font(txt_lbl, UiFont(), 0);
    lv_obj_set_style_text_color(txt_lbl, UiColorBackground(), 0);
    lv_obj_center(txt_lbl);
    lv_obj_add_event_cb(txt_btn, OnTextNoteClick, LV_EVENT_CLICKED, nullptr);

    // Scrollable notes list.
    s_ui.list = lv_obj_create(ov);
    lv_obj_remove_style_all(s_ui.list);
    lv_obj_set_pos(s_ui.list, 24, 204);
    lv_obj_set_size(s_ui.list, LV_HOR_RES - 48, LV_VER_RES - 224);
    lv_obj_set_flex_flow(s_ui.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ui.list, 6, 0);
    lv_obj_add_flag(s_ui.list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_ui.list, LV_DIR_VER);

    RefreshList();
    s_ui.poll_timer = lv_timer_create(OnPollTimer, 400, nullptr);
    EpdRequestContentChange();
}

void BookNotesUi_OpenDrawerWithQuote(const std::string& quote) {
    BookNotesUi_OpenDrawer();
    if (!s_ui.overlay || !lv_obj_is_valid(s_ui.overlay)) {
        return;
    }
    std::string prefill;
    if (!quote.empty()) {
        std::string trimmed = quote.size() > 260 ? quote.substr(0, 260) + "…" : quote;
        prefill = "> " + trimmed + "\n";
    }
    OpenTextComposerWithPrefill(prefill);
}

void BookNotesUi_CloseDrawer() {
    if (s_ui.overlay && lv_obj_is_valid(s_ui.overlay)) {
        lv_obj_delete(s_ui.overlay);
        EpdRequestContentChange();
    }
}

bool BookNotesUi_IsOpen() {
    return s_ui.overlay != nullptr && lv_obj_is_valid(s_ui.overlay);
}
