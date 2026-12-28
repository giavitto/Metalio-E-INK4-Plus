#pragma once

#include <lvgl.h>

class RssScreen {
public:
    /** @brief Create the monochrome offline-cached RSS / Atom reader screen (Dock #4). */
    static lv_obj_t* Create();
};
