#include "ui/apps/rss/rss_screen.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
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

namespace {

constexpr const char* kRssTag = "RssScreen";
constexpr const char* kScreenRss = "rss";
constexpr int kMaxRedirects = 5;
constexpr size_t kMaxFeedBytes = 192 * 1024;

struct RssArticle {
    std::string source;
    std::string title;
    std::string body;
    std::string date;
};

struct RssState {
    lv_obj_t* scr = nullptr;
    lv_obj_t* body = nullptr;
    std::vector<RssArticle> articles;
    int open_idx = -1;
    std::atomic<bool> syncing{false};
};

static RssState s_rss{};

std::string StripHtml(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    bool in_tag = false;
    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (c == '<') {
            in_tag = true;
            if (raw.compare(i, 4, "<br>") == 0 || raw.compare(i, 5, "<br/>") == 0 || raw.compare(i, 3, "<p>") == 0 ||
                raw.compare(i, 4, "</p>") == 0) {
                out.push_back('\n');
            }
            continue;
        }
        if (c == '>') {
            in_tag = false;
            continue;
        }
        if (in_tag) {
            continue;
        }
        if (c == '&') {
            const size_t semi = raw.find(';', i);
            if (semi != std::string::npos && semi - i <= 8) {
                const std::string ent = raw.substr(i + 1, semi - i - 1);
                if (ent == "amp") out.push_back('&');
                else if (ent == "lt") out.push_back('<');
                else if (ent == "gt") out.push_back('>');
                else if (ent == "quot") out.push_back('"');
                else if (ent == "#39" || ent == "apos") out.push_back('\'');
                else if (ent == "nbsp") out.push_back(' ');
                else if (ent == "mdash" || ent == "#8212") out.append("--");
                i = semi;
                continue;
            }
        }
        out.push_back(c);
    }
    return out;
}

std::string ExtractTag(const std::string& xml, size_t start, size_t end, const char* tag) {
    const std::string open = std::string("<") + tag;
    const std::string close = std::string("</") + tag + ">";
    size_t p = xml.find(open, start);
    if (p == std::string::npos || p >= end) {
        return {};
    }
    size_t gt = xml.find('>', p + open.size());
    if (gt == std::string::npos || gt >= end) {
        return {};
    }
    size_t q = xml.find(close, gt + 1);
    if (q == std::string::npos || q > end) {
        return {};
    }
    std::string val = xml.substr(gt + 1, q - (gt + 1));
    const std::string cdata_s = "<![CDATA[";
    if (val.rfind(cdata_s, 0) == 0) {
        const size_t ce = val.rfind("]]>");
        if (ce != std::string::npos) {
            val = val.substr(cdata_s.size(), ce - cdata_s.size());
        }
    }
    return val;
}

std::vector<std::string> ReadFeedUrls() {
    std::vector<std::string> urls;
    SdAccessTransaction tx;
    if (!tx) return urls;
    FILE* f = fopen((std::string(SD_APP_ROOT) + "/rss/feeds.txt").c_str(), "rb");
    if (!f) return urls;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        if (s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0) {
            urls.push_back(std::move(s));
        }
    }
    fclose(f);
    return urls;
}

std::string FetchUrl(const std::string& initial_url) {
    auto net = Board::GetInstance().GetNetwork();
    if (!net) return {};
    std::string url = initial_url;
    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        auto http = net->CreateHttp(0);
        if (!http) return {};
        http->SetTimeout(15000);
        http->SetHeader("User-Agent", "Metalio-RSS/1.0");
        if (!http->Open("GET", url)) return {};
        const int code = http->GetStatusCode();
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            const std::string loc = http->GetResponseHeader("Location");
            http->Close();
            if (loc.empty()) return {};
            url = loc;
            continue;
        }
        if (code < 200 || code >= 300) {
            http->Close();
            return {};
        }
        std::string body;
        char buf[4096];
        for (;;) {
            const int n = http->Read(buf, sizeof(buf));
            if (n <= 0 || body.size() + static_cast<size_t>(n) > kMaxFeedBytes) break;
            body.append(buf, static_cast<size_t>(n));
        }
        http->Close();
        return body;
    }
    return {};
}

void ParseFeed(const std::string& xml, std::vector<RssArticle>& out) {
    const bool is_atom = (xml.find("<entry") != std::string::npos && xml.find("<item") == std::string::npos);
    const char* item_tag = is_atom ? "<entry" : "<item";
    const char* item_end = is_atom ? "</entry>" : "</item>";
    const size_t first = xml.find(item_tag);
    std::string source = StripHtml(ExtractTag(xml, 0, first == std::string::npos ? xml.size() : first, "title"));
    if (source.empty()) source = "Feed";

    size_t pos = first;
    int count = 0;
    while (pos != std::string::npos && count < 10) {
        const size_t end = xml.find(item_end, pos);
        if (end == std::string::npos) break;
        RssArticle a;
        a.source = source;
        a.title = StripHtml(ExtractTag(xml, pos, end, "title"));
        std::string desc = ExtractTag(xml, pos, end, "content:encoded");
        if (desc.empty()) desc = ExtractTag(xml, pos, end, is_atom ? "content" : "description");
        if (desc.empty() && is_atom) desc = ExtractTag(xml, pos, end, "summary");
        a.body = StripHtml(desc);
        if (a.body.size() > 3500) a.body.resize(3500);
        a.date = ExtractTag(xml, pos, end, is_atom ? "updated" : "pubDate");
        if (a.date.size() > 20) a.date.resize(20);
        if (!a.title.empty()) {
            out.push_back(std::move(a));
            ++count;
        }
        pos = xml.find(item_tag, end + 6);
    }
}

void Render();

void StartSync() {
    if (s_rss.syncing.exchange(true)) {
        ScreenShowToast("Refreshing feeds…");
        return;
    }
    ScreenShowToast("Fetching RSS feeds…");
    FirmwareCreateTask(
        [](void*) {
            struct Done {
                std::vector<RssArticle> articles;
                std::string err;
            };
            auto* d = new Done{};
            const auto urls = ReadFeedUrls();
            if (urls.empty()) {
                d->err = "Add URLs to rss/feeds.txt";
            } else if (!Board::GetInstance().EnsureNetworkReady()) {
                d->err = "Wi-Fi not ready";
            } else {
                for (const auto& u : urls) {
                    const std::string xml = FetchUrl(u);
                    if (!xml.empty()) ParseFeed(xml, d->articles);
                }
                if (d->articles.empty()) d->err = "No articles fetched";
            }
            ScreenLvAsync(
                [](void* p) {
                    std::unique_ptr<Done> res(static_cast<Done*>(p));
                    s_rss.syncing.store(false);
                    if (!res->err.empty()) {
                        ScreenShowToast(res->err.c_str());
                    } else {
                        s_rss.articles = std::move(res->articles);
                        s_rss.open_idx = -1;
                        ESP_LOGI(kRssTag, "loaded %u articles", static_cast<unsigned>(s_rss.articles.size()));
                        Render();
                    }
                },
                d);
            vTaskDeleteWithCaps(nullptr);
        },
        "rss_sync", 14336, nullptr, 3, nullptr, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

void OnRefreshClick(lv_event_t*) { StartSync(); }
void OnBackToList(lv_event_t*) { s_rss.open_idx = -1; Render(); }
void OnOpenArticle(lv_event_t* e) {
    s_rss.open_idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    Render();
}

void Render() {
    if (!s_rss.body || !lv_obj_is_valid(s_rss.body)) return;
    lv_obj_clean(s_rss.body);

    // Header
    lv_obj_t* hdr = lv_obj_create(s_rss.body);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_HOR_RES, 108);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* t = lv_label_create(hdr);
    lv_label_set_text(t, s_rss.open_idx >= 0 ? "Article" : "RSS Feeds");
    lv_obj_set_style_text_font(t, UiFont(UiFontRole::LargeEmphasis), 0);
    lv_obj_set_style_text_color(t, UiColorBackground(), 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 28, 0);

    lv_obj_t* btn = lv_button_create(hdr);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, 136, 52);
    lv_obj_align(btn, LV_ALIGN_RIGHT_MID, -24, 0);
    lv_obj_set_style_bg_color(btn, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    HapticAttachClick(btn);
    lv_obj_add_event_cb(btn, s_rss.open_idx >= 0 ? OnBackToList : OnRefreshClick, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* bl = lv_label_create(btn);
    lv_label_set_text(bl, s_rss.open_idx >= 0 ? "Back" : "Refresh");
    lv_obj_set_style_text_font(bl, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(bl, UiColorForeground(), 0);
    lv_obj_center(bl);

    lv_obj_t* sc = lv_obj_create(s_rss.body);
    lv_obj_remove_style_all(sc);
    lv_obj_set_pos(sc, 0, 114);
    lv_obj_set_size(sc, LV_HOR_RES, LV_VER_RES - 120);
    lv_obj_set_flex_flow(sc, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(sc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(sc, LV_DIR_VER);

    if (s_rss.open_idx >= 0 && s_rss.open_idx < static_cast<int>(s_rss.articles.size())) {
        const auto& a = s_rss.articles[s_rss.open_idx];
        lv_obj_set_style_pad_all(sc, 28, 0);
        lv_obj_set_style_pad_row(sc, 16, 0);
        lv_obj_t* src = lv_label_create(sc);
        lv_label_set_text(src, a.source.c_str());
        lv_obj_set_style_text_font(src, UiFont(UiFontRole::Caption), 0);
        lv_obj_set_style_text_color(src, UiColorForeground(), 0);

        lv_obj_t* hl = lv_label_create(sc);
        lv_label_set_text(hl, a.title.c_str());
        lv_obj_set_width(hl, LV_HOR_RES - 64);
        lv_label_set_long_mode(hl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(hl, UiFont(UiFontRole::TitleEmphasis), 0);
        lv_obj_set_style_text_color(hl, UiColorForeground(), 0);

        lv_obj_t* bd = lv_label_create(sc);
        lv_label_set_text(bd, a.body.empty() ? "(No full text in feed)" : a.body.c_str());
        lv_obj_set_width(bd, LV_HOR_RES - 64);
        lv_label_set_long_mode(bd, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(bd, UiFont(), 0);
        lv_obj_set_style_text_color(bd, UiColorForeground(), 0);
        EpdRequestContentChange();
        return;
    }

    if (s_rss.articles.empty()) {
        lv_obj_t* empty = lv_label_create(sc);
        lv_label_set_text(empty, "No articles loaded.\nAdd RSS/Atom URLs to:\nmetalio/e-ink/rss/feeds.txt\nthen tap Refresh.");
        lv_obj_set_width(empty, LV_HOR_RES - 64);
        lv_obj_set_style_text_font(empty, UiFont(), 0);
        lv_obj_set_style_text_color(empty, UiColorForeground(), 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(empty, 120, 0);
        EpdRequestContentChange();
        return;
    }

    for (size_t i = 0; i < s_rss.articles.size(); ++i) {
        const auto& a = s_rss.articles[i];
        lv_obj_t* row = lv_obj_create(sc);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, LV_HOR_RES);
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(row, 22, 0);
        lv_obj_set_style_border_color(row, UiColorForeground(), 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(row, 6, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        HapticAttachClick(row);
        lv_obj_add_event_cb(row, OnOpenArticle, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(i)));

        lv_obj_t* meta = lv_label_create(row);
        lv_label_set_text(meta, a.source.c_str());
        lv_obj_set_style_text_font(meta, UiFont(UiFontRole::Caption), 0);
        lv_obj_set_style_text_color(meta, UiColorForeground(), 0);
        lv_obj_clear_flag(meta, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* hl = lv_label_create(row);
        lv_label_set_text(hl, a.title.c_str());
        lv_obj_set_width(hl, LV_HOR_RES - 52);
        lv_label_set_long_mode(hl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(hl, UiFont(UiFontRole::Emphasis), 0);
        lv_obj_set_style_text_color(hl, UiColorForeground(), 0);
        lv_obj_clear_flag(hl, LV_OBJ_FLAG_CLICKABLE);
    }
    EpdRequestContentChange();
}

bool OnRssVkKey(const char* key_name) {
    if (key_name && (std::strcmp(key_name, "vk_home") == 0 || std::strcmp(key_name, "vk_prev") == 0)) {
        if (s_rss.open_idx >= 0) {
            s_rss.open_idx = -1;
            Render();
            return true;
        }
        ScreenRequestHome();
        return true;
    }
    return false;
}

void OnRssDelete(lv_event_t*) {
    s_rss.scr = nullptr;
    s_rss.body = nullptr;
}

}  // namespace

lv_obj_t* RssScreen::Create() {
    lv_obj_t* scr = lv_obj_create(nullptr);
    lv_obj_remove_style_all(scr);
    lv_obj_set_size(scr, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* body = lv_obj_create(scr);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(body, 0, 0);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);

    s_rss.scr = scr;
    s_rss.body = body;
    s_rss.open_idx = -1;
    lv_obj_add_event_cb(scr, OnRssDelete, LV_EVENT_DELETE, nullptr);
    VkKey_AttachScreen(scr, kScreenRss, VkKeyScreenDesc{RssScreen::Create, OnRssVkKey});
    ScreenSetIsHome(false);
    Render();
    return scr;
}
