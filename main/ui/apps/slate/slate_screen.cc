#include "ui/apps/slate/slate_screen.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>
#include "boards/common/bluetooth/ble_hid_keyboard.h"
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_file_commit.h"
#include "infra/storage/sd_paths.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_keyboard.h"

namespace {

constexpr const char* kSlateTag = "MicroSlate";
constexpr const char* kScreenSlate = "microslate";

struct SlateState {
    lv_obj_t* scr = nullptr;
    lv_obj_t* ta = nullptr;
    lv_obj_t* lbl_status = nullptr;
    lv_obj_t* kb = nullptr;
    std::string active_file;
    int word_count = 0;
};

static SlateState s_slate{};

bool EnsureDir(const std::string& path) {
    if (mkdir(path.c_str(), 0755) == 0) {
        return true;
    }
    struct stat st{};
    return errno == EEXIST && stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

int CountWords(const char* text) {
    if (!text) return 0;
    int n = 0;
    bool in_word = false;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
        const bool ws = (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n');
        if (!ws && !in_word) {
            ++n;
            in_word = true;
        } else if (ws) {
            in_word = false;
        }
    }
    return n;
}

void UpdateStatus() {
    if (!s_slate.lbl_status || !lv_obj_is_valid(s_slate.lbl_status) || !s_slate.ta) {
        return;
    }
    s_slate.word_count = CountWords(lv_textarea_get_text(s_slate.ta));
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%d words · BLE kbd ready", s_slate.word_count);
    lv_label_set_text(s_slate.lbl_status, buf);
}

void SaveSlate() {
    if (!s_slate.ta || !lv_obj_is_valid(s_slate.ta)) {
        return;
    }
    const char* text = lv_textarea_get_text(s_slate.ta);
    if (!text || !text[0]) {
        ScreenShowToast("Nothing to save");
        return;
    }
    SdAccessTransaction tx;
    if (!tx) {
        ScreenShowToast("SD unavailable");
        return;
    }
    const std::string dir = std::string(SD_APP_ROOT) + "/slate";
    if (!EnsureDir(dir)) {
        ScreenShowToast("Cannot create slate/");
        return;
    }
    if (s_slate.active_file.empty()) {
        const time_t now = time(nullptr);
        char fname[64];
        if (now > 1700000000) {
            struct tm tm_info{};
            localtime_r(&now, &tm_info);
            std::snprintf(fname, sizeof(fname), "%04d%02d%02d-%02d%02d%02d.md",
                          tm_info.tm_year + 1900, tm_info.tm_mon + 1, tm_info.tm_mday,
                          tm_info.tm_hour, tm_info.tm_min, tm_info.tm_sec);
        } else {
            std::snprintf(fname, sizeof(fname), "note-%lld.md",
                          static_cast<long long>(esp_timer_get_time() / 1000000));
        }
        s_slate.active_file = dir + "/" + fname;
    }
    const std::string tmp = s_slate.active_file + ".part";
    FILE* f = fopen(tmp.c_str(), "wb");
    bool ok = false;
    if (f) {
        const size_t len = std::strlen(text);
        ok = fwrite(text, 1, len, f) == len && fflush(f) == 0 && fsync(fileno(f)) == 0;
        if (fclose(f) != 0) ok = false;
    }
    if (!ok || SdCommitFile(tmp, s_slate.active_file, true) != SdCommitResult::Ok) {
        unlink(tmp.c_str());
        ScreenShowToast("Save failed");
        return;
    }
    ESP_LOGI(kSlateTag, "saved %s (%d words)", s_slate.active_file.c_str(), s_slate.word_count);
    ScreenShowToast("Saved to slate/*.md");
}

void OnBleKeyAsync(void* user_data) {
    if (!s_slate.ta || !lv_obj_is_valid(s_slate.ta)) {
        return;
    }
    const uintptr_t packed = reinterpret_cast<uintptr_t>(user_data);
    const auto type = static_cast<BleHidKeyType>((packed >> 8) & 0xFF);
    const char ch = static_cast<char>(packed & 0xFF);
    switch (type) {
        case BleHidKeyType::Char: {
            char s[2] = {ch, '\0'};
            lv_textarea_add_text(s_slate.ta, s);
            break;
        }
        case BleHidKeyType::Backspace: lv_textarea_delete_char(s_slate.ta); break;
        case BleHidKeyType::Enter: lv_textarea_add_char(s_slate.ta, '\n'); break;
        case BleHidKeyType::Tab: lv_textarea_add_text(s_slate.ta, "  "); break;
        case BleHidKeyType::ArrowLeft: lv_textarea_cursor_left(s_slate.ta); break;
        case BleHidKeyType::ArrowRight: lv_textarea_cursor_right(s_slate.ta); break;
        case BleHidKeyType::ArrowUp: lv_textarea_cursor_up(s_slate.ta); break;
        case BleHidKeyType::ArrowDown: lv_textarea_cursor_down(s_slate.ta); break;
        default: break;
    }
    UpdateStatus();
}

void OnBleKey(const BleHidKeyEvent& ev, void*) {
    if ((ev.mods & 0x01u) && (ev.ch == 's' || ev.ch == 'S')) {
        ScreenLvAsync([](void*) { SaveSlate(); }, nullptr);
        return;
    }
    const uintptr_t packed = (static_cast<uintptr_t>(ev.type) << 8) | static_cast<unsigned char>(ev.ch);
    ScreenLvAsync(OnBleKeyAsync, reinterpret_cast<void*>(packed));
}

void OnSaveClick(lv_event_t*) { SaveSlate(); }

void OnNewClick(lv_event_t*) {
    s_slate.active_file.clear();
    if (s_slate.ta && lv_obj_is_valid(s_slate.ta)) {
        lv_textarea_set_text(s_slate.ta, "");
    }
    UpdateStatus();
}

void OnKbToggleClick(lv_event_t*) {
    if (!s_slate.scr || !s_slate.ta) return;
    if (s_slate.kb && lv_obj_is_valid(s_slate.kb)) {
        lv_obj_delete(s_slate.kb);
        s_slate.kb = nullptr;
        lv_obj_set_height(s_slate.ta, LV_VER_RES - 156);
        return;
    }
    const lv_coord_t kb_h = ScreenKeyboardPreferredHeight();
    lv_obj_set_height(s_slate.ta, LV_VER_RES - 156 - kb_h);
    s_slate.kb = ScreenKeyboardCreate(
        s_slate.scr, s_slate.ta,
        [](ScreenKeyboardEvent ev, const char*, void*) {
            if (ev == ScreenKeyboardEvent::kConfirm) SaveSlate();
            UpdateStatus();
        },
        nullptr, false);
    if (s_slate.kb) {
        ScreenKeyboardBindInput(s_slate.kb, s_slate.ta, []() {
            if (s_slate.kb && lv_obj_is_valid(s_slate.kb)) {
                lv_obj_delete(s_slate.kb);
            }
            s_slate.kb = nullptr;
            if (s_slate.ta && lv_obj_is_valid(s_slate.ta)) {
                lv_obj_set_height(s_slate.ta, LV_VER_RES - 156);
            }
        });
        ScreenKeyboardShow(s_slate.kb);
    }
}

bool OnSlateVkKey(const char* key_name) {
    if (key_name && (std::strcmp(key_name, "vk_home") == 0 || std::strcmp(key_name, "vk_prev") == 0)) {
        ScreenRequestHome();
        return true;
    }
    return false;
}

void OnSlateDelete(lv_event_t*) {
    BleHidKeyboard_SetListener(nullptr, nullptr);
    s_slate.scr = nullptr;
    s_slate.ta = nullptr;
    s_slate.lbl_status = nullptr;
    s_slate.kb = nullptr;
}

}  // namespace

lv_obj_t* SlateScreen::Create() {
    lv_obj_t* scr = lv_obj_create(nullptr);
    lv_obj_remove_style_all(scr);
    lv_obj_set_size(scr, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // Header bar
    lv_obj_t* hdr = lv_obj_create(scr);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_HOR_RES, 88);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* title = lv_label_create(hdr);
    lv_label_set_text(title, "MicroSlate");
    lv_obj_set_style_text_font(title, UiFont(UiFontRole::LargeEmphasis), 0);
    lv_obj_set_style_text_color(title, UiColorBackground(), 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 28, 0);

    auto make_hbtn = [&](lv_coord_t right_off, const char* txt, lv_event_cb_t cb) {
        lv_obj_t* b = lv_button_create(hdr);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, 96, 50);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, right_off, 0);
        lv_obj_set_style_bg_color(b, UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 12, 0);
        HapticAttachClick(b);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, UiFont(UiFontRole::Caption), 0);
        lv_obj_set_style_text_color(l, UiColorForeground(), 0);
        lv_obj_center(l);
    };
    make_hbtn(-20, "Save", OnSaveClick);
    make_hbtn(-128, "New", OnNewClick);
    make_hbtn(-236, "Keys", OnKbToggleClick);

    lv_obj_t* ta = lv_textarea_create(scr);
    lv_obj_set_pos(ta, 24, 102);
    lv_obj_set_size(ta, LV_HOR_RES - 48, LV_VER_RES - 156);
    lv_textarea_set_placeholder_text(ta, "# Start writing...\n\nType on a paired BLE keyboard (Ctrl+S saves to slate/*.md) or tap Keys.");
    lv_textarea_set_max_length(ta, 8192);
    lv_obj_set_style_text_font(ta, UiFont(), 0);
    lv_obj_set_style_text_color(ta, UiColorForeground(), 0);
    lv_obj_set_style_bg_color(ta, UiColorBackground(), 0);
    lv_obj_set_style_border_width(ta, 0, 0);
    ScreenKeyboardPrepareInput(ta);

    lv_obj_t* st = lv_label_create(scr);
    lv_obj_set_pos(st, 28, LV_VER_RES - 42);
    lv_obj_set_style_text_font(st, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(st, UiColorForeground(), 0);

    s_slate.scr = scr;
    s_slate.ta = ta;
    s_slate.lbl_status = st;
    s_slate.kb = nullptr;
    UpdateStatus();

    BleHidKeyboard_SetListener(OnBleKey, nullptr);
    lv_obj_add_event_cb(scr, OnSlateDelete, LV_EVENT_DELETE, nullptr);
    VkKey_AttachScreen(scr, kScreenSlate, VkKeyScreenDesc{SlateScreen::Create, OnSlateVkKey});
    ScreenSetIsHome(false);
    EpdRequestContentChange();
    return scr;
}
