#include "ui/apps/claude/claude_screen.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#include "boards/common/bluetooth/ble_hid_keyboard.h"
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "business/reader/book_notes.h"
#include "infra/storage/sd_paths.h"
#include "infra/tasks/task_create.h"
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

constexpr const char* kClaudeTag = "ClaudeClient";
constexpr const char* kScreenClaude = "claude";

struct ChatMsg {
    bool is_user = false;
    std::string text;
};

struct AssistantConfig {
    std::string api_key;
    std::string model = "claude-sonnet-4-5-20250929";
    std::string bridge_url;  // Optional claude-on-kindle style local bridge endpoint
};

struct ClaudeState {
    lv_obj_t* scr = nullptr;
    lv_obj_t* list = nullptr;
    lv_obj_t* input = nullptr;
    lv_obj_t* kb = nullptr;
    lv_obj_t* subtitle = nullptr;
    std::vector<ChatMsg> msgs;
    std::atomic<bool> busy{false};
};

static ClaudeState s_cl{};

AssistantConfig LoadAssistantConfig() {
    AssistantConfig cfg{};
    SdAccessTransaction tx;
    if (!tx) return cfg;
    FILE* f = fopen((std::string(SD_APP_ROOT) + "/settings/assistant.json").c_str(), "rb");
    if (!f) return cfg;
    std::string body;
    char buf[512];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && body.size() < 4096) body.append(buf, n);
    fclose(f);
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get())) return cfg;
    if (const auto* k = cJSON_GetObjectItemCaseSensitive(root.get(), "api_key"); cJSON_IsString(k) && k->valuestring)
        cfg.api_key = k->valuestring;
    if (const auto* m = cJSON_GetObjectItemCaseSensitive(root.get(), "model"); cJSON_IsString(m) && m->valuestring && *m->valuestring)
        cfg.model = m->valuestring;
    if (const auto* b = cJSON_GetObjectItemCaseSensitive(root.get(), "bridge_url"); cJSON_IsString(b) && b->valuestring)
        cfg.bridge_url = b->valuestring;
    return cfg;
}

std::string CallClaude(const AssistantConfig& cfg, const std::vector<ChatMsg>& history) {
    if (cfg.bridge_url.empty() && cfg.api_key.empty()) {
        return "Add api_key or bridge_url in:\nmetalio/e-ink/settings/assistant.json";
    }
    if (!Board::GetInstance().EnsureNetworkReady()) {
        return "(Wi-Fi not connected)";
    }
    auto net = Board::GetInstance().GetNetwork();
    auto http = net ? net->CreateHttp(0) : nullptr;
    if (!http) return "(HTTP unavailable)";

    std::string url;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> req(cJSON_CreateObject(), cJSON_Delete);
    if (!cfg.bridge_url.empty()) {
        url = cfg.bridge_url;
        const std::string last = history.empty() ? "" : history.back().text;
        cJSON_AddStringToObject(req.get(), "prompt", last.c_str());
    } else {
        url = "https://api.anthropic.com/v1/messages";
        cJSON_AddStringToObject(req.get(), "model", cfg.model.c_str());
        cJSON_AddNumberToObject(req.get(), "max_tokens", 1024);
        auto* arr = cJSON_AddArrayToObject(req.get(), "messages");
        const size_t start = history.size() > 8 ? history.size() - 8 : 0;
        for (size_t i = start; i < history.size(); ++i) {
            auto* m = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "role", history[i].is_user ? "user" : "assistant");
            cJSON_AddStringToObject(m, "content", history[i].text.c_str());
            cJSON_AddItemToArray(arr, m);
        }
        http->SetHeader("x-api-key", cfg.api_key);
        http->SetHeader("anthropic-version", "2023-06-01");
    }

    std::unique_ptr<char, decltype(&cJSON_free)> json(cJSON_PrintUnformatted(req.get()), cJSON_free);
    if (!json) return "(Out of memory)";
    http->SetTimeout(45000);
    http->SetHeader("Content-Type", "application/json");
    http->SetContent(std::string(json.get()));
    if (!http->Open("POST", url)) return "(Connect failed)";
    const int code = http->GetStatusCode();
    std::string body;
    char buf[4096];
    int n = 0;
    while ((n = http->Read(buf, sizeof(buf))) > 0 && body.size() < 64 * 1024) body.append(buf, static_cast<size_t>(n));
    http->Close();
    if (code < 200 || code >= 300) {
        return "(HTTP " + std::to_string(code) + ")";
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> resp(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!resp) return body;
    if (const auto* rep = cJSON_GetObjectItemCaseSensitive(resp.get(), "reply"); cJSON_IsString(rep) && rep->valuestring) {
        return rep->valuestring;
    }
    const auto* content = cJSON_GetObjectItemCaseSensitive(resp.get(), "content");
    if (cJSON_IsArray(content)) {
        std::string out;
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, content) {
            if (const auto* txt = cJSON_GetObjectItemCaseSensitive(item, "text"); cJSON_IsString(txt) && txt->valuestring) {
                if (!out.empty()) out.push_back('\n');
                out.append(txt->valuestring);
            }
        }
        if (!out.empty()) return out;
    }
    return "(Empty reply)";
}

void RenderMessages() {
    if (!s_cl.list || !lv_obj_is_valid(s_cl.list)) return;
    lv_obj_clean(s_cl.list);
    if (s_cl.msgs.empty()) {
        lv_obj_t* empty = lv_label_create(s_cl.list);
        lv_label_set_text(empty, "Ask Claude anything.\nType with a BLE keyboard or tap Keys.\n\nConfig: settings/assistant.json");
        lv_obj_set_width(empty, LV_HOR_RES - 80);
        lv_obj_set_style_text_font(empty, UiFont(), 0);
        lv_obj_set_style_text_color(empty, UiColorForeground(), 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(empty, 120, 0);
        EpdRequestContentChange();
        return;
    }
    const lv_coord_t max_w = LV_HOR_RES - 108;
    for (const auto& m : s_cl.msgs) {
        lv_obj_t* row = lv_obj_create(s_cl.list);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, LV_HOR_RES - 48);
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, m.is_user ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* bubble = lv_obj_create(row);
        lv_obj_remove_style_all(bubble);
        lv_obj_set_width(bubble, max_w);
        lv_obj_set_height(bubble, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(bubble, m.is_user ? UiColorForeground() : UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(bubble, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(bubble, UiColorForeground(), 0);
        lv_obj_set_style_border_width(bubble, m.is_user ? 0 : 2, 0);
        lv_obj_set_style_radius(bubble, 16, 0);
        lv_obj_set_style_pad_all(bubble, 18, 0);
        lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* lbl = lv_label_create(bubble);
        lv_label_set_text(lbl, m.text.c_str());
        lv_obj_set_width(lbl, max_w - 40);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(lbl, UiFont(), 0);
        lv_obj_set_style_text_color(lbl, m.is_user ? UiColorBackground() : UiColorForeground(), 0);
    }
    lv_obj_scroll_to_y(s_cl.list, LV_COORD_MAX, LV_ANIM_OFF);
    EpdRequestContentChange();
}

void SendPrompt() {
    if (!s_cl.input || !lv_obj_is_valid(s_cl.input) || s_cl.busy.load()) return;
    const char* raw = lv_textarea_get_text(s_cl.input);
    if (!raw || !raw[0]) return;
    s_cl.msgs.push_back({true, raw});
    lv_textarea_set_text(s_cl.input, "");
    if (s_cl.subtitle && lv_obj_is_valid(s_cl.subtitle)) lv_label_set_text(s_cl.subtitle, "Thinking…");
    s_cl.busy.store(true);
    RenderMessages();

    auto* snapshot = new std::vector<ChatMsg>(s_cl.msgs);
    FirmwareCreateTask(
        [](void* p) {
            std::unique_ptr<std::vector<ChatMsg>> hist(static_cast<std::vector<ChatMsg>*>(p));
            const auto cfg = LoadAssistantConfig();
            auto* reply = new std::string(CallClaude(cfg, *hist));
            ScreenLvAsync(
                [](void* rp) {
                    std::unique_ptr<std::string> r(static_cast<std::string*>(rp));
                    s_cl.busy.store(false);
                    if (s_cl.subtitle && lv_obj_is_valid(s_cl.subtitle)) {
                        lv_label_set_text(s_cl.subtitle, "Ready");
                    }
                    s_cl.msgs.push_back({false, *r});
                    ESP_LOGI(kClaudeTag, "reply len=%u", static_cast<unsigned>(r->size()));
                    RenderMessages();
                },
                reply);
            vTaskDeleteWithCaps(nullptr);
        },
        "claude_req", 14336, snapshot, 3, nullptr, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

void OnBleKeyAsync(void* user_data) {
    if (!s_cl.input || !lv_obj_is_valid(s_cl.input)) return;
    const uintptr_t packed = reinterpret_cast<uintptr_t>(user_data);
    const auto type = static_cast<BleHidKeyType>((packed >> 8) & 0xFF);
    const char ch = static_cast<char>(packed & 0xFF);
    switch (type) {
        case BleHidKeyType::Char: {
            char s[2] = {ch, '\0'};
            lv_textarea_add_text(s_cl.input, s);
            break;
        }
        case BleHidKeyType::Backspace: lv_textarea_delete_char(s_cl.input); break;
        case BleHidKeyType::Enter: SendPrompt(); break;
        default: break;
    }
}

void OnBleKey(const BleHidKeyEvent& ev, void*) {
    const uintptr_t packed = (static_cast<uintptr_t>(ev.type) << 8) | static_cast<unsigned char>(ev.ch);
    ScreenLvAsync(OnBleKeyAsync, reinterpret_cast<void*>(packed));
}

void OnNewChat(lv_event_t*) { s_cl.msgs.clear(); RenderMessages(); }
void OnSendClick(lv_event_t*) { SendPrompt(); }

void OnMicClick(lv_event_t*) {
    if (BookNotes_IsRecording()) {
        BookNotes_StopVoice();
        ScreenShowToast("Voice clip saved in notes/");
        return;
    }
    if (BookNotes_StartVoice("assistant-voice", 0, 0)) {
        ScreenShowToast("Recording… tap Mic to stop");
    } else {
        ScreenShowToast("Mic busy");
    }
}

void OnKeysClick(lv_event_t*) {
    if (!s_cl.scr || !s_cl.input) return;
    if (s_cl.kb && lv_obj_is_valid(s_cl.kb)) {
        lv_obj_delete(s_cl.kb);
        s_cl.kb = nullptr;
        return;
    }
    s_cl.kb = ScreenKeyboardCreate(
        s_cl.scr, s_cl.input,
        [](ScreenKeyboardEvent ev, const char*, void*) {
            if (ev == ScreenKeyboardEvent::kConfirm) SendPrompt();
        },
        nullptr, false);
    if (s_cl.kb) {
        ScreenKeyboardBindInput(s_cl.kb, s_cl.input, []() {
            if (s_cl.kb && lv_obj_is_valid(s_cl.kb)) lv_obj_delete(s_cl.kb);
            s_cl.kb = nullptr;
        });
        ScreenKeyboardShow(s_cl.kb);
    }
}

bool OnClaudeVkKey(const char* key_name) {
    if (key_name && (std::strcmp(key_name, "vk_home") == 0 || std::strcmp(key_name, "vk_prev") == 0)) {
        ScreenRequestHome();
        return true;
    }
    return false;
}

void OnClaudeDelete(lv_event_t*) {
    BleHidKeyboard_SetListener(nullptr, nullptr);
    s_cl.scr = nullptr;
    s_cl.list = nullptr;
    s_cl.input = nullptr;
    s_cl.kb = nullptr;
    s_cl.subtitle = nullptr;
}

}  // namespace

lv_obj_t* ClaudeScreen::Create() {
    lv_obj_t* scr = lv_obj_create(nullptr);
    lv_obj_remove_style_all(scr);
    lv_obj_set_size(scr, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* hdr = lv_obj_create(scr);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_HOR_RES, 108);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* t = lv_label_create(hdr);
    lv_label_set_text(t, "Claude");
    lv_obj_set_style_text_font(t, UiFont(UiFontRole::LargeEmphasis), 0);
    lv_obj_set_style_text_color(t, UiColorBackground(), 0);
    lv_obj_set_pos(t, 28, 18);

    s_cl.subtitle = lv_label_create(hdr);
    lv_label_set_text(s_cl.subtitle, "Ready");
    lv_obj_set_style_text_font(s_cl.subtitle, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(s_cl.subtitle, UiColorBackground(), 0);
    lv_obj_set_pos(s_cl.subtitle, 28, 66);

    auto make_hbtn = [&](lv_coord_t roff, const char* txt, lv_event_cb_t cb) {
        lv_obj_t* b = lv_button_create(hdr);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, 98, 50);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, roff, 0);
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
    make_hbtn(-20, "New", OnNewChat);
    make_hbtn(-130, "Keys", OnKeysClick);

    s_cl.list = lv_obj_create(scr);
    lv_obj_remove_style_all(s_cl.list);
    lv_obj_set_pos(s_cl.list, 24, 120);
    lv_obj_set_size(s_cl.list, LV_HOR_RES - 48, LV_VER_RES - 236);
    lv_obj_set_flex_flow(s_cl.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_cl.list, 16, 0);
    lv_obj_add_flag(s_cl.list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_cl.list, LV_DIR_VER);

    // Bottom composer bar: [Mic] [Text input] [Send]
    const lv_coord_t by = LV_VER_RES - 98;
    lv_obj_t* mic = lv_button_create(scr);
    lv_obj_remove_style_all(mic);
    lv_obj_set_size(mic, 76, 72);
    lv_obj_set_pos(mic, 24, by);
    lv_obj_set_style_bg_color(mic, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(mic, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(mic, UiColorForeground(), 0);
    lv_obj_set_style_border_width(mic, 2, 0);
    lv_obj_set_style_radius(mic, 14, 0);
    HapticAttachClick(mic);
    lv_obj_add_event_cb(mic, OnMicClick, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* ml = lv_label_create(mic);
    lv_label_set_text(ml, "Mic");
    lv_obj_set_style_text_font(ml, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(ml, UiColorForeground(), 0);
    lv_obj_center(ml);

    s_cl.input = lv_textarea_create(scr);
    lv_obj_set_pos(s_cl.input, 112, by);
    lv_obj_set_size(s_cl.input, LV_HOR_RES - 244, 72);
    lv_textarea_set_placeholder_text(s_cl.input, "Message Claude…");
    lv_textarea_set_one_line(s_cl.input, true);
    lv_obj_set_style_text_font(s_cl.input, UiFont(), 0);
    lv_obj_set_style_text_color(s_cl.input, UiColorForeground(), 0);
    lv_obj_set_style_bg_color(s_cl.input, UiColorBackground(), 0);
    lv_obj_set_style_border_color(s_cl.input, UiColorForeground(), 0);
    lv_obj_set_style_border_width(s_cl.input, 2, 0);
    lv_obj_set_style_radius(s_cl.input, 14, 0);
    ScreenKeyboardPrepareInput(s_cl.input);

    lv_obj_t* send = lv_button_create(scr);
    lv_obj_remove_style_all(send);
    lv_obj_set_size(send, 100, 72);
    lv_obj_set_pos(send, LV_HOR_RES - 124, by);
    lv_obj_set_style_bg_color(send, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(send, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(send, 14, 0);
    HapticAttachClick(send);
    lv_obj_add_event_cb(send, OnSendClick, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* sl = lv_label_create(send);
    lv_label_set_text(sl, "Send");
    lv_obj_set_style_text_font(sl, UiFont(UiFontRole::Emphasis), 0);
    lv_obj_set_style_text_color(sl, UiColorBackground(), 0);
    lv_obj_center(sl);

    s_cl.scr = scr;
    s_cl.kb = nullptr;
    BleHidKeyboard_SetListener(OnBleKey, nullptr);
    lv_obj_add_event_cb(scr, OnClaudeDelete, LV_EVENT_DELETE, nullptr);
    VkKey_AttachScreen(scr, kScreenClaude, VkKeyScreenDesc{ClaudeScreen::Create, OnClaudeVkKey});
    ScreenSetIsHome(false);
    RenderMessages();
    return scr;
}
