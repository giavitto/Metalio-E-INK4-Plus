#pragma once

#include <lvgl.h>

class SlateScreen {
public:
    /** @brief Create MicroSlate — a distraction-free Markdown writer supporting BLE HID keyboards. */
    static lv_obj_t* Create();
};
