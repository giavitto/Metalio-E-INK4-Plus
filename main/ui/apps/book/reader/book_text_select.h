#pragma once

#include <cstdint>
#include <vector>
#include <lvgl.h>
#include "business/reader/reader_types.h"

/** @brief Update the active page's word hitboxes and redraw saved highlights/strikeouts. */
void BookTextSelect_SetPage(const std::vector<ReaderWordBox>& boxes, int col_x, int col_y, int col_w, int col_h);

/** @brief Clear current word hitboxes and dismiss any active selection overlay. */
void BookTextSelect_ClearPage();

/** @brief Redraw saved highlight/strikeout marks on the active page (e.g. after deleting in Notes). */
void BookTextSelect_RefreshMarks();

/** @brief Dismiss the active selection overlay if open. Returns true if one was dismissed. */
bool BookTextSelect_Dismiss();

/** @brief True while the text selection overlay is active. */
bool BookTextSelect_IsActive();

/** @brief Called on LV_EVENT_LONG_PRESSED on the reader body to start word selection. */
bool BookTextSelect_OnLongPress(lv_event_t* e);

/** @brief Called while dragging immediately after a long-press to extend selection. */
void BookTextSelect_OnPressing(lv_event_t* e);

/** @brief Called on release after a long-press. */
void BookTextSelect_OnRelease(lv_event_t* e);

/** @brief Consume the spurious CLICKED event fired right after a long-press selection. */
bool BookTextSelect_ConsumeClick();

/** @brief Destroy overlays when the Reader screen is deleted/rebuilt. */
void BookTextSelect_Teardown();
