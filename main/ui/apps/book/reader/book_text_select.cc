#include "ui/apps/book/reader/book_text_select.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <lvgl.h>
#include "business/reader/book_annotations.h"
#include "business/reader/monoleaf_stardict.h"
#include "infra/storage/sd_paths.h"
#include "infra/tasks/task_create.h"
#include "ui/apps/book/book_notes_ui.h"
#include "ui/apps/book/book_screen_priv.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/widgets/screen_common.h"

namespace {

constexpr const char* kSelectTag = "BookTextSelect";
constexpr int kHandleRadius = 9;
constexpr int kHandleHitRadius = 42;
constexpr int kMenuHeight = 64;
constexpr int kMenuMargin = 14;

struct LineSpan {
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    int ink_bottom = 0;
    int first_word = 0;
    int last_word = 0;
};

struct SelectState {
    lv_obj_t* marks_layer = nullptr;
    lv_obj_t* sel_overlay = nullptr;
    lv_obj_t* menu_pill = nullptr;
    std::vector<ReaderWordBox> words;
    int col_x = 0;
    int col_y = 0;
    int col_w = 0;
    int col_h = 0;

    bool active = false;
    bool suppress_click = false;
    bool initial_drag = false;
    int drag_mode = 0;  // 0 = none, 1 = start handle, 2 = end handle
    int anchor_idx = -1;
    int focus_idx = -1;
    lv_point_t handle_start{};
    lv_point_t handle_end{};

    // Inverted L8 snapshot of the active page region for CalmPilot-style selection.
    uint8_t* inv_buf = nullptr;
    size_t inv_buf_bytes = 0;
    int inv_w = 0;
    int inv_h = 0;
};

SelectState s_sel{};

int SelFirst() {
    return std::min(s_sel.anchor_idx, s_sel.focus_idx);
}

int SelLast() {
    return std::max(s_sel.anchor_idx, s_sel.focus_idx);
}

bool CaptureBookPos(std::string& path, int& chapter, int& page) {
    auto& st = Book_State();
    if (!st.reader.session || !st.reader.session->IsOpen()) {
        return false;
    }
    path = st.reader.session->Info().path;
    chapter = st.reader.session->CurrentTocIndex();
    page = st.reader.session->CurrentPage();
    return !path.empty();
}

int FindWordAt(int sx, int sy, bool nearest = false) {
    if (s_sel.words.empty()) {
        return -1;
    }
    const int rx = sx - s_sel.col_x;
    const int ry = sy - s_sel.col_y;
    for (size_t i = 0; i < s_sel.words.size(); ++i) {
        const auto& w = s_sel.words[i];
        if (rx >= w.x - 6 && rx <= w.x + w.w + 6 && ry >= w.y - 6 && ry <= w.y + w.h + 8) {
            return static_cast<int>(i);
        }
    }
    if (!nearest) {
        return -1;
    }
    int best = -1;
    int best_score = INT32_MAX;
    for (size_t i = 0; i < s_sel.words.size(); ++i) {
        const auto& w = s_sel.words[i];
        const int cy = w.y + w.h / 2;
        const int dy = std::abs(ry - cy);
        const int cx = w.x + w.w / 2;
        const int dx = (rx < w.x) ? (w.x - rx) : (rx > w.x + w.w ? rx - (w.x + w.w) : 0);
        // Strongly prefer the same line first.
        const int score = dy * 8 + dx;
        if (score < best_score) {
            best_score = score;
            best = static_cast<int>(i);
        }
    }
    return best;
}

std::vector<LineSpan> BuildSpans(int first, int last) {
    std::vector<LineSpan> spans;
    if (first < 0 || last < first || last >= static_cast<int>(s_sel.words.size())) {
        return spans;
    }
    for (int i = first; i <= last; ++i) {
        const auto& w = s_sel.words[i];
        if (!spans.empty() && std::abs(w.y - spans.back().y0) <= std::max(8, w.h / 2)) {
            auto& sp = spans.back();
            sp.x1 = std::max(sp.x1, static_cast<int>(w.x + w.w));
            sp.y1 = std::max(sp.y1, static_cast<int>(w.y + w.h));
            sp.ink_bottom = std::max(sp.ink_bottom, static_cast<int>(w.ink_bottom));
            sp.last_word = i;
        } else {
            LineSpan sp;
            sp.x0 = w.x;
            sp.y0 = w.y;
            sp.x1 = w.x + w.w;
            sp.y1 = w.y + w.h;
            sp.ink_bottom = w.ink_bottom;
            sp.first_word = i;
            sp.last_word = i;
            spans.push_back(sp);
        }
    }
    return spans;
}

std::string CollectQuote(int first, int last) {
    std::string out;
    if (first < 0 || last < first || last >= static_cast<int>(s_sel.words.size())) {
        return out;
    }
    for (int i = first; i <= last; ++i) {
        if (!out.empty()) {
            const auto& prev = s_sel.words[i - 1];
            const auto& cur = s_sel.words[i];
            const bool cjk_pair = !prev.text.empty() && !cur.text.empty() &&
                                  static_cast<unsigned char>(prev.text[0]) >= 0xE0 &&
                                  static_cast<unsigned char>(cur.text[0]) >= 0xE0;
            if (!cjk_pair) {
                out.push_back(' ');
            }
        }
        out.append(s_sel.words[i].text);
        if (out.size() >= 580) {
            break;
        }
    }
    return out;
}

void DrawMarksLayer(lv_event_t* e) {
    if (s_sel.words.empty()) {
        return;
    }
    std::string path;
    int chapter = 0;
    int page = 0;
    if (!CaptureBookPos(path, chapter, page)) {
        return;
    }
    const auto& all = BookAnnotations_List(path);
    if (all.empty()) {
        return;
    }
    lv_layer_t* layer = lv_event_get_layer(e);
    if (!layer) {
        return;
    }
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = UiColorForeground();
    dsc.bg_opa = LV_OPA_COVER;

    // Group adjacent matched words on the same line for crisp continuous underlines/strikeouts.
    auto draw_kind = [&](uint8_t bit, bool strike) {
        bool open = false;
        int rx0 = 0, rx1 = 0, ry_line = 0, ry_ink = 0, rh = 0;
        auto flush = [&]() {
            if (!open) {
                return;
            }
            const int y = strike ? (ry_line + rh * 50 / 100) : (ry_ink + 3);
            const int thick = strike ? 2 : 3;
            lv_area_t area = {s_sel.col_x + rx0, s_sel.col_y + y, s_sel.col_x + rx1, s_sel.col_y + y + thick - 1};
            lv_draw_rect(layer, &dsc, &area);
            open = false;
        };
        for (const auto& w : s_sel.words) {
            const uint8_t mask =
                BookAnnotations_MatchWord(path, chapter, w.source_chapter, w.source_block, w.byte_begin, w.byte_end);
            if (!(mask & bit)) {
                flush();
                continue;
            }
            if (open && std::abs(w.y - ry_line) <= std::max(8, w.h / 2)) {
                rx1 = std::max(rx1, static_cast<int>(w.x + w.w));
                ry_ink = std::max(ry_ink, static_cast<int>(w.ink_bottom));
            } else {
                flush();
                open = true;
                rx0 = w.x;
                rx1 = w.x + w.w;
                ry_line = w.y;
                ry_ink = w.ink_bottom;
                rh = w.h;
            }
        }
        flush();
    };

    draw_kind(0x01, false);
    draw_kind(0x02, true);
}

void EnsureMarksLayer() {
    auto& st = Book_State();
    if (!st.reader.read_scr || !lv_obj_is_valid(st.reader.read_scr)) {
        return;
    }
    if (s_sel.marks_layer && lv_obj_is_valid(s_sel.marks_layer) &&
        lv_obj_get_parent(s_sel.marks_layer) == st.reader.read_scr) {
        return;
    }
    s_sel.marks_layer = lv_obj_create(st.reader.read_scr);
    lv_obj_remove_style_all(s_sel.marks_layer);
    lv_obj_set_size(s_sel.marks_layer, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(s_sel.marks_layer, 0, 0);
    lv_obj_set_style_bg_opa(s_sel.marks_layer, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(s_sel.marks_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_sel.marks_layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_sel.marks_layer, DrawMarksLayer, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_add_event_cb(
        s_sel.marks_layer,
        [](lv_event_t* ev) {
            if (lv_event_get_target(ev) == s_sel.marks_layer) {
                s_sel.marks_layer = nullptr;
            }
        },
        LV_EVENT_DELETE, nullptr);
    // Keep below settings sheet and status bar.
    if (st.settings.settings_sheet && lv_obj_is_valid(st.settings.settings_sheet)) {
        lv_obj_move_to_index(s_sel.marks_layer, lv_obj_get_index(st.settings.settings_sheet));
    }
}

void FreeInvertedBuf() {
    if (s_sel.inv_buf) {
        heap_caps_free(s_sel.inv_buf);
        s_sel.inv_buf = nullptr;
        s_sel.inv_buf_bytes = 0;
        s_sel.inv_w = 0;
        s_sel.inv_h = 0;
    }
}

void DrawSelectionOverlay(lv_event_t* e) {
    if (!s_sel.active || s_sel.words.empty()) {
        return;
    }
    lv_layer_t* layer = lv_event_get_layer(e);
    if (!layer) {
        return;
    }
    const auto spans = BuildSpans(SelFirst(), SelLast());
    if (spans.empty()) {
        return;
    }

    auto& st = Book_State();
    const RasterImage* page_raster = nullptr;
    if (st.reader.text_raster_image && lv_obj_is_valid(st.reader.text_raster_image)) {
        page_raster = static_cast<const RasterImage*>(lv_obj_get_user_data(st.reader.text_raster_image));
    }

    lv_draw_rect_dsc_t black_dsc;
    lv_draw_rect_dsc_init(&black_dsc);
    black_dsc.bg_color = UiColorForeground();
    black_dsc.bg_opa = LV_OPA_COVER;

    // Draw inverted black highlight bands using pixel-inverted copies of the active L8 raster!
    if (page_raster && !page_raster->empty() && page_raster->width > 0 && page_raster->height > 0) {
        // Build one bounding inverted buffer spanning [min_y .. max_y] inside s_sel.inv_buf so LVGL holds one valid pointer!
        int min_y = spans.front().y0 - 2;
        int max_y = spans.back().y1 + 2;
        min_y = std::max(0, min_y);
        max_y = std::min<int>(page_raster->height - 1, max_y);
        const int bw = page_raster->width;
        const int bh = max_y - min_y + 1;
        if (bw > 0 && bh > 0) {
            const size_t total = static_cast<size_t>(bw) * bh;
            if (total > s_sel.inv_buf_bytes) {
                FreeInvertedBuf();
                s_sel.inv_buf = static_cast<uint8_t*>(heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (s_sel.inv_buf) {
                    s_sel.inv_buf_bytes = total;
                }
            }
            if (s_sel.inv_buf && s_sel.inv_buf_bytes >= total) {
                // Start with original pixels, then invert only inside each selected span.
                for (int y = 0; y < bh; ++y) {
                    const uint8_t* src = page_raster->pixels.data() + static_cast<size_t>(min_y + y) * bw;
                    std::memcpy(s_sel.inv_buf + static_cast<size_t>(y) * bw, src, static_cast<size_t>(bw));
                }
                for (const auto& sp : spans) {
                    const int x0 = std::max(0, sp.x0 - 3);
                    const int x1 = std::min(bw - 1, sp.x1 + 3);
                    const int y0 = std::max(min_y, sp.y0 - 2);
                    const int y1 = std::min(max_y, sp.y1 + 2);
                    for (int y = y0; y <= y1; ++y) {
                        uint8_t* row = s_sel.inv_buf + static_cast<size_t>(y - min_y) * bw;
                        for (int x = x0; x <= x1; ++x) {
                            row[x] = static_cast<uint8_t>(255u - row[x]);
                        }
                    }
                }
                static lv_image_dsc_t inv_dsc;
                inv_dsc = {};
                inv_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
                inv_dsc.header.cf = LV_COLOR_FORMAT_L8;
                inv_dsc.header.w = static_cast<uint32_t>(bw);
                inv_dsc.header.h = static_cast<uint32_t>(bh);
                inv_dsc.header.stride = static_cast<uint32_t>(bw);
                inv_dsc.data_size = static_cast<uint32_t>(total);
                inv_dsc.data = s_sel.inv_buf;

                lv_draw_image_dsc_t img_dsc;
                lv_draw_image_dsc_init(&img_dsc);
                img_dsc.src = &inv_dsc;
                lv_area_t img_area = {s_sel.col_x, s_sel.col_y + min_y, s_sel.col_x + bw - 1,
                                      s_sel.col_y + max_y};
                lv_draw_image(layer, &img_dsc, &img_area);
            }
        }
    } else {
        // Fallback if using LVGL label mode: solid black underline under selected spans.
        for (const auto& sp : spans) {
            lv_area_t area = {s_sel.col_x + sp.x0, s_sel.col_y + sp.ink_bottom + 2, s_sel.col_x + sp.x1,
                              s_sel.col_y + sp.ink_bottom + 6};
            lv_draw_rect(layer, &black_dsc, &area);
        }
    }

    // Draw CalmPilot-style circular drag handles (start = top-left, end = bottom-right).
    const auto& first = spans.front();
    const auto& last = spans.back();
    const int sx = s_sel.col_x + first.x0 - 2;
    const int sy_top = s_sel.col_y + first.y0 - 2;
    const int ex = s_sel.col_x + last.x1 + 2;
    const int ey_bot = s_sel.col_y + last.y1 + 2;

    s_sel.handle_start = {static_cast<lv_coord_t>(sx), static_cast<lv_coord_t>(sy_top - kHandleRadius - 6)};
    s_sel.handle_end = {static_cast<lv_coord_t>(ex), static_cast<lv_coord_t>(ey_bot + kHandleRadius + 6)};

    // Stems
    lv_area_t stem_s = {sx - 1, s_sel.handle_start.y, sx + 1, s_sel.col_y + first.y1};
    lv_draw_rect(layer, &black_dsc, &stem_s);
    lv_area_t stem_e = {ex - 1, s_sel.col_y + last.y0, ex + 1, s_sel.handle_end.y};
    lv_draw_rect(layer, &black_dsc, &stem_e);

    // Filled black circles
    lv_draw_rect_dsc_t dot_dsc;
    lv_draw_rect_dsc_init(&dot_dsc);
    dot_dsc.bg_color = UiColorForeground();
    dot_dsc.bg_opa = LV_OPA_COVER;
    dot_dsc.radius = LV_RADIUS_CIRCLE;
    lv_area_t dot_s = {s_sel.handle_start.x - kHandleRadius, s_sel.handle_start.y - kHandleRadius,
                       s_sel.handle_start.x + kHandleRadius, s_sel.handle_start.y + kHandleRadius};
    lv_draw_rect(layer, &dot_dsc, &dot_s);
    lv_area_t dot_e = {s_sel.handle_end.x - kHandleRadius, s_sel.handle_end.y - kHandleRadius,
                       s_sel.handle_end.x + kHandleRadius, s_sel.handle_end.y + kHandleRadius};
    lv_draw_rect(layer, &dot_dsc, &dot_e);
}

void PositionMenuPill() {
    if (!s_sel.menu_pill || !lv_obj_is_valid(s_sel.menu_pill) || !s_sel.active) {
        return;
    }
    const auto spans = BuildSpans(SelFirst(), SelLast());
    if (spans.empty()) {
        return;
    }
    const int top_y = s_sel.col_y + spans.front().y0 - kHandleRadius * 2 - 10;
    const int bot_y = s_sel.col_y + spans.back().y1 + kHandleRadius * 2 + 12;
    int menu_y = top_y - kMenuHeight - kMenuMargin;
    if (menu_y < 16) {
        menu_y = std::min<int>(static_cast<int>(LV_VER_RES) - kMenuHeight - 24, bot_y + kMenuMargin);
    }
    lv_obj_set_pos(s_sel.menu_pill, 24, menu_y);
}

void SaveSelection(BookAnnotationKind kind) {
    if (!s_sel.active) {
        return;
    }
    std::string path;
    int chapter = 0;
    int page = 0;
    if (!CaptureBookPos(path, chapter, page)) {
        BookTextSelect_Dismiss();
        return;
    }
    const int first = SelFirst();
    const int last = SelLast();
    const std::string quote = CollectQuote(first, last);

    // Split by (source_chapter, source_block) so cross-paragraph selections match accurately on reload.
    bool any_ok = false;
    int i = first;
    while (i <= last) {
        const auto& w0 = s_sel.words[i];
        uint32_t b_end = w0.byte_end;
        int j = i;
        while (j + 1 <= last && s_sel.words[j + 1].source_chapter == w0.source_chapter &&
               s_sel.words[j + 1].source_block == w0.source_block) {
            ++j;
            b_end = std::max(b_end, s_sel.words[j].byte_end);
        }
        const std::string seg_quote = CollectQuote(i, j);
        if (BookAnnotations_Add(path, kind, chapter, page, w0.source_chapter, w0.source_block, w0.byte_begin, b_end,
                                seg_quote)) {
            any_ok = true;
        }
        i = j + 1;
    }
    (void)quote;
    if (any_ok) {
        HapticPulseIfEnabled();
        ScreenShowToast(kind == BookAnnotationKind::Strikeout ? "Strikeout saved" : "Highlight saved");
    } else {
        ScreenShowToast("Save failed");
    }
    BookTextSelect_Dismiss();
    BookTextSelect_RefreshMarks();
}

void OnMenuHighlight(lv_event_t* e) {
    lv_event_stop_bubbling(e);
    SaveSelection(BookAnnotationKind::Highlight);
}

void OnMenuStrikeout(lv_event_t* e) {
    lv_event_stop_bubbling(e);
    SaveSelection(BookAnnotationKind::Strikeout);
}

void ShowDictCard(const std::string& word, const std::string& body) {
    auto& st = Book_State();
    if (!st.reader.read_scr || !lv_obj_is_valid(st.reader.read_scr)) {
        return;
    }
    lv_obj_t* ov = lv_obj_create(st.reader.read_scr);
    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(ov, 0, 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ov, [](lv_event_t* ev) {
        if (lv_event_get_target(ev) == lv_event_get_current_target(ev)) {
            lv_obj_delete(static_cast<lv_obj_t*>(lv_event_get_current_target(ev)));
            EpdRequestContentChange();
        }
    }, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* card = lv_obj_create(ov);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, LV_HOR_RES - 64, 460);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, UiColorForeground(), 0);
    lv_obj_set_style_border_width(card, 3, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_pad_all(card, 24, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 12, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* hdr = lv_label_create(card);
    lv_label_set_text(hdr, word.c_str());
    lv_obj_set_style_text_font(hdr, UiFont(UiFontRole::LargeEmphasis), 0);
    lv_obj_set_style_text_color(hdr, UiColorForeground(), 0);

    lv_obj_t* sc = lv_obj_create(card);
    lv_obj_remove_style_all(sc);
    lv_obj_set_size(sc, LV_HOR_RES - 118, 290);
    lv_obj_add_flag(sc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(sc, LV_DIR_VER);
    lv_obj_t* txt = lv_label_create(sc);
    lv_label_set_text(txt, body.c_str());
    lv_obj_set_width(txt, LV_HOR_RES - 126);
    lv_label_set_long_mode(txt, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(txt, UiFont(), 0);
    lv_obj_set_style_text_color(txt, UiColorForeground(), 0);

    lv_obj_t* close_b = lv_button_create(card);
    lv_obj_remove_style_all(close_b);
    lv_obj_set_size(close_b, 132, 52);
    lv_obj_set_style_bg_color(close_b, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(close_b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(close_b, 12, 0);
    HapticAttachClick(close_b);
    lv_obj_add_event_cb(close_b, [](lv_event_t* ev) {
        auto* root = static_cast<lv_obj_t*>(lv_event_get_user_data(ev));
        if (root && lv_obj_is_valid(root)) {
            lv_obj_delete(root);
            EpdRequestContentChange();
        }
    }, LV_EVENT_CLICKED, ov);
    lv_obj_t* cl = lv_label_create(close_b);
    lv_label_set_text(cl, "Close");
    lv_obj_set_style_text_font(cl, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(cl, UiColorBackground(), 0);
    lv_obj_center(cl);
    EpdRequestContentChange();
}

void OnMenuDefine(lv_event_t* e) {
    lv_event_stop_bubbling(e);
    if (!s_sel.active) {
        return;
    }
    const std::string raw = s_sel.words[SelFirst()].text;
    BookTextSelect_Dismiss();
    std::string* arg = new std::string(raw);
    FirmwareCreateTask(
        [](void* p) {
            std::unique_ptr<std::string> q(static_cast<std::string*>(p));
            StarDictFiles files = StarDict::Find(std::string(SD_APP_ROOT) + "/dictionaries");
            if (files.base.empty()) {
                files = StarDict::Find("/sdcard/Dictionaries");
            }
            struct Res {
                std::string word;
                std::string body;
                bool ok = false;
            };
            auto* r = new Res{};
            r->word = *q;
            if (files.base.empty()) {
                r->body = "No StarDict found.\nCopy uncompressed .ifo/.idx/.dict to:\nmetalio/e-ink/dictionaries/";
            } else {
                StarDict dict;
                dict.Use(std::move(files));
                DictionaryEntry ent;
                const auto rc = dict.Lookup(*q, ent);
                if (rc == DictionaryResult::kFound) {
                    r->word = ent.word;
                    r->body = ent.text;
                    r->ok = true;
                } else {
                    r->body = rc == DictionaryResult::kNoEntry ? "No entry found." : "Dictionary read error.";
                }
            }
            ScreenLvAsync(
                [](void* rp) {
                    std::unique_ptr<Res> res(static_cast<Res*>(rp));
                    ShowDictCard(res->word, res->body);
                },
                r);
            vTaskDeleteWithCaps(nullptr);
        },
        "dict_lk", 12288, arg, 2, nullptr, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

void OnMenuAddNote(lv_event_t* e) {
    lv_event_stop_bubbling(e);
    const std::string quote = s_sel.active ? CollectQuote(SelFirst(), SelLast()) : std::string();
    BookTextSelect_Dismiss();
    BookNotesUi_OpenDrawerWithQuote(quote);
}

void OnMenuCancel(lv_event_t* e) {
    lv_event_stop_bubbling(e);
    BookTextSelect_Dismiss();
}

void OnOverlayPressed(lv_event_t* e) {
    lv_indev_t* indev = lv_indev_active();
    if (!indev) {
        return;
    }
    lv_point_t pt{};
    lv_indev_get_point(indev, &pt);
    const auto dist = [](int x0, int y0, int x1, int y1) {
        const int dx = x0 - x1;
        const int dy = y0 - y1;
        return dx * dx + dy * dy;
    };
    const int ds = dist(pt.x, pt.y, s_sel.handle_start.x, s_sel.handle_start.y);
    const int de = dist(pt.x, pt.y, s_sel.handle_end.x, s_sel.handle_end.y);
    const int r2 = kHandleHitRadius * kHandleHitRadius;
    if (ds <= r2 && ds <= de) {
        s_sel.drag_mode = 1;
        if (s_sel.anchor_idx > s_sel.focus_idx) {
            std::swap(s_sel.anchor_idx, s_sel.focus_idx);
        }
        // Keep end fixed while moving start.
        std::swap(s_sel.anchor_idx, s_sel.focus_idx);
        lv_event_stop_bubbling(e);
    } else if (de <= r2) {
        s_sel.drag_mode = 2;
        if (s_sel.anchor_idx > s_sel.focus_idx) {
            std::swap(s_sel.anchor_idx, s_sel.focus_idx);
        }
        lv_event_stop_bubbling(e);
    } else {
        s_sel.drag_mode = 0;
    }
}

void OnOverlayPressing(lv_event_t*) {
    if (s_sel.drag_mode == 0) {
        return;
    }
    lv_indev_t* indev = lv_indev_active();
    if (!indev) {
        return;
    }
    lv_point_t pt{};
    lv_indev_get_point(indev, &pt);
    const int idx = FindWordAt(pt.x, pt.y, true);
    if (idx >= 0 && idx != s_sel.focus_idx) {
        s_sel.focus_idx = idx;
        if (s_sel.sel_overlay && lv_obj_is_valid(s_sel.sel_overlay)) {
            lv_obj_invalidate(s_sel.sel_overlay);
        }
    }
}

void OnOverlayReleased(lv_event_t*) {
    if (s_sel.drag_mode != 0) {
        s_sel.drag_mode = 0;
        PositionMenuPill();
        EpdRequestContentChange();
    }
}

void OnOverlayClicked(lv_event_t* e) {
    if (lv_event_get_target(e) != s_sel.sel_overlay) {
        return;
    }
    // Tap outside the menu pill dismisses selection.
    BookTextSelect_Dismiss();
}

void BuildSelectionOverlay() {
    auto& st = Book_State();
    if (!st.reader.read_scr || !lv_obj_is_valid(st.reader.read_scr)) {
        return;
    }
    if (s_sel.sel_overlay && lv_obj_is_valid(s_sel.sel_overlay)) {
        lv_obj_invalidate(s_sel.sel_overlay);
        PositionMenuPill();
        return;
    }

    lv_obj_t* ov = lv_obj_create(st.reader.read_scr);
    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(ov, 0, 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(ov, DrawSelectionOverlay, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_add_event_cb(ov, OnOverlayPressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(ov, OnOverlayPressing, LV_EVENT_PRESSING, nullptr);
    lv_obj_add_event_cb(ov, OnOverlayReleased, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(ov, OnOverlayClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(
        ov,
        [](lv_event_t* ev) {
            if (lv_event_get_target(ev) == s_sel.sel_overlay) {
                s_sel.sel_overlay = nullptr;
                s_sel.menu_pill = nullptr;
                s_sel.active = false;
                FreeInvertedBuf();
            }
        },
        LV_EVENT_DELETE, nullptr);
    s_sel.sel_overlay = ov;

    // CalmPilot-style floating rounded pill menu: [Highlight | Strikeout | Add Note | Cancel]
    const lv_coord_t pill_w = LV_HOR_RES - 48;
    lv_obj_t* pill = lv_obj_create(ov);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, pill_w, kMenuHeight);
    lv_obj_set_style_bg_color(pill, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(pill, UiColorForeground(), 0);
    lv_obj_set_style_border_width(pill, 2, 0);
    lv_obj_set_style_radius(pill, 16, 0);
    lv_obj_set_style_clip_corner(pill, true, 0);
    lv_obj_set_flex_flow(pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(pill, 0, 0);
    lv_obj_set_style_pad_column(pill, 0, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
    s_sel.menu_pill = pill;

    const char* labels[5] = {"Highlight", "Strikeout", "Define", "Note", "Cancel"};
    lv_event_cb_t cbs[5] = {OnMenuHighlight, OnMenuStrikeout, OnMenuDefine, OnMenuAddNote, OnMenuCancel};
    const lv_font_t* font = UiFont(UiFontRole::Caption);
    const lv_coord_t seg_w = (pill_w - 4) / 5;
    for (int i = 0; i < 5; ++i) {
        const bool primary = (i == 0);
        lv_obj_t* btn = lv_button_create(pill);
        lv_obj_remove_style_all(btn);
        lv_obj_set_size(btn, seg_w, kMenuHeight - 4);
        lv_obj_set_style_bg_color(btn, primary ? UiColorForeground() : UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(btn, UiColorForeground(), 0);
        lv_obj_set_style_border_side(btn, static_cast<lv_border_side_t>(i < 4 ? LV_BORDER_SIDE_RIGHT : LV_BORDER_SIDE_NONE), 0);
        lv_obj_set_style_border_width(btn, i < 4 ? 2 : 0, 0);
        lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
        HapticAttachClick(btn);
        lv_obj_add_event_cb(btn, cbs[i], LV_EVENT_CLICKED, nullptr);

        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text(lbl, labels[i]);
        lv_obj_set_style_text_font(lbl, font, 0);
        lv_obj_set_style_text_color(lbl, primary ? UiColorBackground() : UiColorForeground(), 0);
        lv_obj_center(lbl);
    }

    PositionMenuPill();
    EpdRequestContentChange();
}

}  // namespace

void BookTextSelect_SetPage(const std::vector<ReaderWordBox>& boxes, int col_x, int col_y, int col_w, int col_h) {
    BookTextSelect_Dismiss();
    s_sel.words = boxes;
    s_sel.col_x = col_x;
    s_sel.col_y = col_y;
    s_sel.col_w = col_w;
    s_sel.col_h = col_h;
    EnsureMarksLayer();
    BookTextSelect_RefreshMarks();
}

void BookTextSelect_ClearPage() {
    BookTextSelect_Dismiss();
    s_sel.words.clear();
    BookTextSelect_RefreshMarks();
}

void BookTextSelect_RefreshMarks() {
    if (s_sel.marks_layer && lv_obj_is_valid(s_sel.marks_layer)) {
        lv_obj_invalidate(s_sel.marks_layer);
    }
}

bool BookTextSelect_Dismiss() {
    s_sel.initial_drag = false;
    s_sel.drag_mode = 0;
    s_sel.anchor_idx = -1;
    s_sel.focus_idx = -1;
    const bool was_active = s_sel.active || (s_sel.sel_overlay && lv_obj_is_valid(s_sel.sel_overlay));
    s_sel.active = false;
    if (s_sel.sel_overlay && lv_obj_is_valid(s_sel.sel_overlay)) {
        lv_obj_delete(s_sel.sel_overlay);
        EpdRequestContentChange();
    }
    s_sel.sel_overlay = nullptr;
    s_sel.menu_pill = nullptr;
    FreeInvertedBuf();
    return was_active;
}

bool BookTextSelect_IsActive() {
    return s_sel.active;
}

bool BookTextSelect_OnLongPress(lv_event_t*) {
    auto& st = Book_State();
    if (st.reader.read_chrome != BookUiState::ReadChrome::kReading || s_sel.words.empty()) {
        return false;
    }
    if (BookNotesUi_IsOpen()) {
        return false;
    }
    lv_indev_t* indev = lv_indev_active();
    if (!indev) {
        return false;
    }
    lv_point_t pt{};
    lv_indev_get_point(indev, &pt);
    const int idx = FindWordAt(pt.x, pt.y, false);
    if (idx < 0) {
        return false;
    }
    HapticPulseIfEnabled();
    s_sel.active = true;
    s_sel.suppress_click = true;
    s_sel.initial_drag = true;
    s_sel.anchor_idx = idx;
    s_sel.focus_idx = idx;
    BuildSelectionOverlay();
    ESP_LOGI(kSelectTag, "selected word idx=%d text=%s", idx, s_sel.words[idx].text.c_str());
    return true;
}

void BookTextSelect_OnPressing(lv_event_t*) {
    if (!s_sel.active || !s_sel.initial_drag) {
        return;
    }
    lv_indev_t* indev = lv_indev_active();
    if (!indev) {
        return;
    }
    lv_point_t pt{};
    lv_indev_get_point(indev, &pt);
    const int idx = FindWordAt(pt.x, pt.y, true);
    if (idx >= 0 && idx != s_sel.focus_idx) {
        s_sel.focus_idx = idx;
        if (s_sel.sel_overlay && lv_obj_is_valid(s_sel.sel_overlay)) {
            lv_obj_invalidate(s_sel.sel_overlay);
        }
    }
}

void BookTextSelect_OnRelease(lv_event_t*) {
    if (s_sel.initial_drag) {
        s_sel.initial_drag = false;
        PositionMenuPill();
        EpdRequestContentChange();
    }
}

bool BookTextSelect_ConsumeClick() {
    if (s_sel.suppress_click) {
        s_sel.suppress_click = false;
        return true;
    }
    if (s_sel.active) {
        BookTextSelect_Dismiss();
        return true;
    }
    return false;
}

void BookTextSelect_Teardown() {
    BookTextSelect_Dismiss();
    if (s_sel.marks_layer && lv_obj_is_valid(s_sel.marks_layer)) {
        lv_obj_delete(s_sel.marks_layer);
    }
    s_sel.marks_layer = nullptr;
    s_sel.words.clear();
}
