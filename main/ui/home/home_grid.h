#pragma once

#include <lvgl.h>

constexpr int kHomeGridCols = 4;
constexpr int kHomeGridRows = 6;
constexpr int kHomeGridPerPage = kHomeGridCols * kHomeGridRows;  // 24 apps + 4 dock = 7x4 (SE 3 layout)

/** @brief Build the 6x4 icon grid + hairline divider + 4-icon pinned bottom dock. */
void HomeGrid_Build(lv_obj_t* scr, int status_height);

/** @brief Populate the current 6x4 page of built-in and SD-installed ELF apps. */
void HomeGrid_FillPage();
