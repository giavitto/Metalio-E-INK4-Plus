#pragma once

#include <lvgl.h>

class AudioScreen {
public:
    /** @brief Create the monochrome 3-screen Audiobooks + Podcasts iPod click-wheel UI. */
    static lv_obj_t* Create();
};
