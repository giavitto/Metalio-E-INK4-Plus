#include <algorithm>
#include <cstdint>
#include <cstring>
#include <lvgl.h>
#include <esp_log.h>
#include "ui/home/home_grid.h"
#include "ui/home/home_screen_ui.h"
#include "ui/home/tabler_icons.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/widgets/screen_text.h"

namespace {

constexpr lv_coord_t kGridPadX = 16;
constexpr lv_coord_t kGridPadTop = 18;
constexpr lv_coord_t kDockHeight = 136;
constexpr lv_coord_t kDividerH = 1;
constexpr lv_coord_t kIndicatorH = 26;
constexpr lv_coord_t kIconBoxGrid = 88;
constexpr lv_coord_t kIconBoxDock = 84;
constexpr lv_coord_t kIconGlyphSize = 60;
constexpr lv_coord_t kIconRadius = 18;
constexpr lv_coord_t kIconBorderW = 2;

struct DockSlot {
    const lv_image_dsc_t* icon;
    const char* label;
    UiAppId builtin_id;
    const char* placeholder_msg;
};

constexpr DockSlot kDockSlots[kHomeGridCols] = {
    {&kTablerBook, "Reader", UiAppId::Book, nullptr},
    {&kTablerHeadphones, "Audio", UiAppId::Audio, nullptr},
    {&kTablerAssistant, "Assistant", UiAppId::Claude, nullptr},
    {&kTablerRss, "RSS", UiAppId::Rss, nullptr},
};

const lv_image_dsc_t* TablerForBuiltin(UiAppId id) {
    switch (id) {
        case UiAppId::Book:
            return &kTablerBook;
        case UiAppId::Files:
            return &kTablerFiles;
        case UiAppId::Cloud:
            return &kTablerTransfer;
        case UiAppId::Settings:
            return &kTablerSettings;
        case UiAppId::Store:
            return &kTablerApps;
        case UiAppId::Slate:
            return &kTablerNote;
        case UiAppId::Wallpaper:
            return &kTablerPhoto;
        default:
            return nullptr;
    }
}

const char* DisplayLabel(const AppEntry& entry) {
    switch (entry.builtin_id) {
        case UiAppId::Book:
            return "Reader";
        case UiAppId::Cloud:
            return "Transfer";
        case UiAppId::Store:
            return "Apps";
        case UiAppId::Files:
            return "Files";
        case UiAppId::Settings:
            return "Settings";
        case UiAppId::Slate:
            return "MicroSlate";
        case UiAppId::Wallpaper:
            return "Wallpaper";
        default:
            return Home_AppLabel(entry);
    }
}

lv_obj_t* MakeIconBox(lv_obj_t* parent, lv_coord_t box_edge, bool bold_border) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, box_edge, box_edge);
    lv_obj_set_style_bg_color(box, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, kIconRadius, 0);
    lv_obj_set_style_border_color(box, UiColorForeground(), 0);
    lv_obj_set_style_border_width(box, bold_border ? kIconBorderW + 1 : kIconBorderW, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE);
    return box;
}

void AttachTablerGlyph(lv_obj_t* box, const lv_image_dsc_t* dsc, int edge) {
    lv_obj_t* img = lv_image_create(box);
    lv_image_set_src(img, dsc);
    lv_obj_set_size(img, edge, edge);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_set_style_image_recolor(img, UiColorForeground(), 0);
    lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
    lv_obj_center(img);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
}

void OnDockClicked(lv_event_t* e) {
    const auto* slot = static_cast<const DockSlot*>(lv_event_get_user_data(e));
    if (slot == nullptr) {
        return;
    }
    if (slot->builtin_id != UiAppId::None) {
        UiOpenApp(slot->builtin_id);
        return;
    }
    if (slot->placeholder_msg != nullptr) {
        ScreenShowToast(slot->placeholder_msg);
    }
}

void CreateGridCell(lv_obj_t* parent, const AppEntry& entry, lv_coord_t cell_w, lv_coord_t cell_h) {
    lv_obj_t* cell = lv_obj_create(parent);
    lv_obj_remove_style_all(cell);
    lv_obj_set_size(cell, cell_w, cell_h);
    lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(cell, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cell, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(cell, 8, 0);
    lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(cell);
    lv_obj_set_user_data(cell, const_cast<AppEntry*>(&entry));
    lv_obj_add_event_cb(cell, Home_OnAppClicked, LV_EVENT_CLICKED, const_cast<AppEntry*>(&entry));

    const lv_image_dsc_t* tabler = TablerForBuiltin(entry.builtin_id);
    if (tabler != nullptr) {
        lv_obj_t* box = MakeIconBox(cell, kIconBoxGrid, false);
        AttachTablerGlyph(box, tabler, kIconGlyphSize);
    } else {
        // Sideloaded ELF apps display their embedded 128x128 XZIC icon inside a matching frame.
        lv_obj_t* box = MakeIconBox(cell, kIconBoxGrid, false);
        lv_obj_t* img = lv_image_create(box);
        Home_SetAppIcon(img, entry, kIconBoxGrid - 16);
        lv_obj_center(img);
    }

    const lv_font_t* label_font = UiFont(UiFontRole::Caption);
    if (label_font == nullptr) {
        label_font = UiFont();
    }
    lv_obj_t* label = lv_label_create(cell);
    lv_label_set_text(label, DisplayLabel(entry));
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(label, cell_w - 10);
    lv_obj_set_style_text_font(label, label_font, 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
}

void CreateDockCell(lv_obj_t* dock, const DockSlot& slot, lv_coord_t cell_w, lv_coord_t cell_h) {
    lv_obj_t* cell = lv_obj_create(dock);
    lv_obj_remove_style_all(cell);
    lv_obj_set_size(cell, cell_w, cell_h);
    lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(cell, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cell, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(cell, 6, 0);
    lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(cell);
    lv_obj_add_event_cb(cell, OnDockClicked, LV_EVENT_CLICKED, const_cast<DockSlot*>(&slot));

    const bool is_reader = (slot.builtin_id == UiAppId::Book);
    lv_obj_t* box = MakeIconBox(cell, kIconBoxDock, is_reader);
    AttachTablerGlyph(box, slot.icon, kIconGlyphSize - 2);

    const lv_font_t* label_font = UiFont(UiFontRole::Caption);
    if (label_font == nullptr) {
        label_font = UiFont();
    }
    lv_obj_t* label = lv_label_create(cell);
    lv_label_set_text(label, slot.label);
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(label, cell_w - 8);
    lv_obj_set_style_text_font(label, label_font, 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
}

}  // namespace

void HomeGrid_Build(lv_obj_t* scr, int status_height) {
    const lv_coord_t content_w = LV_HOR_RES - 2 * kGridPadX;
    const lv_coord_t dock_y = LV_VER_RES - kDockHeight;
    const lv_coord_t indicator_y = dock_y - kDividerH - kIndicatorH;
    const lv_coord_t grid_h = std::max<lv_coord_t>(1, indicator_y - status_height - kGridPadTop);

    // 6x4 scrollable-free grid container.
    Home_apps = lv_obj_create(scr);
    lv_obj_remove_style_all(Home_apps);
    lv_obj_set_pos(Home_apps, kGridPadX, status_height + kGridPadTop);
    lv_obj_set_size(Home_apps, content_w, grid_h);
    lv_obj_set_style_bg_color(Home_apps, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(Home_apps, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(Home_apps, 0, 0);
    lv_obj_set_flex_flow(Home_apps, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(Home_apps, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(Home_apps, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(Home_apps, LV_OBJ_FLAG_CLICKABLE);

    // Optional page dots right above the dock hairline.
    Home_page_lbl = lv_obj_create(scr);
    lv_obj_remove_style_all(Home_page_lbl);
    lv_obj_set_pos(Home_page_lbl, 0, indicator_y);
    lv_obj_set_size(Home_page_lbl, LV_HOR_RES, kIndicatorH);
    lv_obj_set_style_bg_opa(Home_page_lbl, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(Home_page_lbl, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(Home_page_lbl, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(Home_page_lbl, UiSx(12), 0);
    lv_obj_clear_flag(Home_page_lbl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(Home_page_lbl, LV_OBJ_FLAG_CLICKABLE);

    // Crisp 1 px hairline divider above the dock.
    lv_obj_t* divider = lv_obj_create(scr);
    lv_obj_remove_style_all(divider);
    lv_obj_set_pos(divider, kGridPadX + 12, dock_y - kDividerH);
    lv_obj_set_size(divider, content_w - 24, kDividerH);
    lv_obj_set_style_bg_color(divider, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(divider, LV_OPA_COVER, 0);
    lv_obj_clear_flag(divider, LV_OBJ_FLAG_CLICKABLE);

    // 4-icon pinned dock (row 7).
    lv_obj_t* dock = lv_obj_create(scr);
    lv_obj_remove_style_all(dock);
    lv_obj_set_pos(dock, kGridPadX, dock_y);
    lv_obj_set_size(dock, content_w, kDockHeight);
    lv_obj_set_style_bg_color(dock, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(dock, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(dock, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dock, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(dock, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(dock, LV_OBJ_FLAG_CLICKABLE);

    const lv_coord_t cell_w = content_w / kHomeGridCols;
    for (int i = 0; i < kHomeGridCols; ++i) {
        CreateDockCell(dock, kDockSlots[i], cell_w, kDockHeight);
    }

    lv_obj_update_layout(Home_apps);
    HomeGrid_FillPage();
}

void HomeGrid_FillPage() {
    if (Home_apps == nullptr) {
        return;
    }
    const int pages = Home_PageCount();
    if (pages < 1) {
        return;
    }
    if (Home_page < 0) {
        Home_page = 0;
    }
    if (Home_page >= pages) {
        Home_page = pages - 1;
    }

    lv_obj_clean(Home_apps);
    const lv_coord_t cell_w = lv_obj_get_width(Home_apps) / kHomeGridCols;
    const lv_coord_t cell_h = lv_obj_get_height(Home_apps) / kHomeGridRows;

    const int start = Home_page * kHomeGridPerPage;
    const int end = std::min<int>(start + kHomeGridPerPage, kTotalApps);
    for (int i = start; i < end; ++i) {
        CreateGridCell(Home_apps, kApps[i], cell_w, cell_h);
    }

    Home_UpdatePageIndicator();
    ESP_LOGI(TAG, "grid page %d/%d apps %d..%d of %d", Home_page + 1, pages, start, end - 1, kTotalApps);
}
