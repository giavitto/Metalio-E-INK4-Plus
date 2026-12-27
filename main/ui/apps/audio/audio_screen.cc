#include "ui/apps/audio/audio_screen.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#include "business/app_store/app_api.h"
#include "business/app_store/app_audio_player.h"
#include "business/app_store/app_store.h"
#include "infra/tasks/task_create.h"
#include "ui/apps/audio/audio_library.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"

namespace {

constexpr const char* kAudioScreenTag = "AudioScreen";
constexpr const char* kScreenAudio = "audio";

enum class AudioView : uint8_t {
    Library = 0,
    NowPlaying = 1,
    Chapters = 2,
};

struct AudioUiState {
    lv_obj_t* scr = nullptr;
    lv_obj_t* body = nullptr;
    lv_timer_t* timer = nullptr;
    lv_obj_t* progress_bar = nullptr;
    lv_obj_t* lbl_elapsed = nullptr;
    lv_obj_t* lbl_remaining = nullptr;
    lv_obj_t* lbl_play_icon = nullptr;
    lv_obj_t* lbl_speed = nullptr;
    lv_obj_t* lbl_sleep = nullptr;

    AudioView view = AudioView::Library;
    AudioMediaKind kind = AudioMediaKind::Audiobook;
    std::vector<AudioItem> items;
    int cur_item = -1;
    int cur_track = 0;

    std::shared_ptr<AppAudioPlayer> player;
    bool playing = false;
    bool paused = false;
    int speed_idx = 0;     // 1.0x, 1.2x, 1.5x, 1.8x, 2.0x
    int sleep_idx = 0;     // Off, 15m, 30m, 60m
    int64_t sleep_until_us = 0;
    std::atomic<bool> net_busy{false};
};

static AudioUiState s_st{};
static const char* kSpeedLabels[] = {"1.0x", "1.2x", "1.5x", "1.8x", "2.0x"};
static const int kSleepMins[] = {0, 15, 30, 60};
static const char* kSleepLabels[] = {"Off", "15m", "30m", "60m"};

void RenderView();

void EnsurePlayer() {
    if (!s_st.player) {
        AppStoreItem dummy{};
        dummy.app_id = "audio-player";
        dummy.installed_name = "audio-player";
        s_st.player = AppAudioCreate(dummy);
    }
    AppAudioSetForeground(s_st.player, true);
}

void FormatTimeShort(char* buf, size_t sz, uint64_t sec) {
    if (sec >= 3600) {
        std::snprintf(buf, sz, "%uh %um", static_cast<unsigned>(sec / 3600),
                      static_cast<unsigned>((sec % 3600) / 60));
    } else if (sec >= 60) {
        std::snprintf(buf, sz, "%u min", static_cast<unsigned>(sec / 60));
    } else {
        std::snprintf(buf, sz, "%u s", static_cast<unsigned>(sec));
    }
}

void StartTrack(int item_idx, int track_idx) {
    if (item_idx < 0 || item_idx >= static_cast<int>(s_st.items.size())) {
        return;
    }
    auto& item = s_st.items[item_idx];
    if (track_idx < 0 || track_idx >= static_cast<int>(item.tracks.size())) {
        return;
    }
    auto& tr = item.tracks[track_idx];
    if (!tr.downloaded || tr.rel_path.empty()) {
        ScreenShowToast("Downloading episode…");
        return;
    }
    EnsurePlayer();
    s_st.cur_item = item_idx;
    s_st.cur_track = track_idx;
    item.last_track = track_idx;
    AudioLib_SaveLastTrack(item.id, track_idx);

    xz_app_audio_config_t cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.source = XZ_APP_AUDIO_SD;
    cfg.format = XZ_APP_AUDIO_MP3;
    cfg.path = tr.rel_path.c_str();
    cfg.flags = XZ_APP_AUDIO_SKIP_IDLE_CHECK;
    if (AppAudioPlay(s_st.player, &cfg) == XZ_APP_OK) {
        s_st.playing = true;
        s_st.paused = false;
    } else {
        ScreenShowToast("Audio busy");
    }
    s_st.view = AudioView::NowPlaying;
    RenderView();
}

void StopPlayback() {
    if (s_st.player) {
        AppAudioStop(s_st.player);
    }
    s_st.playing = false;
    s_st.paused = false;
}

void UpdateProgressUi() {
    if (s_st.view != AudioView::NowPlaying || !s_st.player) {
        return;
    }
    xz_app_audio_status_t st{};
    st.struct_size = sizeof(st);
    if (AppAudioGetStatus(s_st.player, &st) != XZ_APP_OK) {
        return;
    }
    const bool is_active = (st.state == XZ_APP_AUDIO_PLAYING || st.state == XZ_APP_AUDIO_LOADING);
    const bool is_paused = (st.state == XZ_APP_AUDIO_PAUSED);
    s_st.playing = is_active;
    s_st.paused = is_paused;

    if (s_st.lbl_play_icon && lv_obj_is_valid(s_st.lbl_play_icon)) {
        lv_label_set_text(s_st.lbl_play_icon, is_active ? "||" : ">");
    }
    const uint64_t pos_s = st.position_ms / 1000;
    const uint64_t dur_s = st.duration_ms / 1000;
    if (s_st.progress_bar && lv_obj_is_valid(s_st.progress_bar)) {
        const int pct = dur_s > 0 ? static_cast<int>(std::min<uint64_t>(100, pos_s * 100 / dur_s)) : 0;
        lv_bar_set_value(s_st.progress_bar, pct, LV_ANIM_OFF);
    }
    char buf[32];
    if (s_st.lbl_elapsed && lv_obj_is_valid(s_st.lbl_elapsed)) {
        FormatTimeShort(buf, sizeof(buf), pos_s);
        lv_label_set_text(s_st.lbl_elapsed, buf);
    }
    if (s_st.lbl_remaining && lv_obj_is_valid(s_st.lbl_remaining)) {
        if (dur_s > pos_s) {
            char t[24];
            FormatTimeShort(t, sizeof(t), dur_s - pos_s);
            std::snprintf(buf, sizeof(buf), "%s left", t);
        } else {
            std::snprintf(buf, sizeof(buf), dur_s > 0 ? "Done" : "--");
        }
        lv_label_set_text(s_st.lbl_remaining, buf);
    }

    // Sleep timer check
    if (s_st.sleep_until_us > 0 && esp_timer_get_time() >= s_st.sleep_until_us) {
        s_st.sleep_until_us = 0;
        s_st.sleep_idx = 0;
        StopPlayback();
        ScreenShowToast("Sleep timer paused audio");
    }

    // Auto-advance on track end
    if (st.state == XZ_APP_AUDIO_ENDED && s_st.cur_item >= 0 &&
        s_st.cur_item < static_cast<int>(s_st.items.size())) {
        auto& item = s_st.items[s_st.cur_item];
        if (s_st.cur_track >= 0 && s_st.cur_track < static_cast<int>(item.tracks.size())) {
            item.tracks[s_st.cur_track].finished = true;
            AudioLib_MarkFinished(item.id, item.tracks[s_st.cur_track].title, true);
        }
        if (s_st.cur_track + 1 < static_cast<int>(item.tracks.size()) &&
            item.tracks[s_st.cur_track + 1].downloaded) {
            StartTrack(s_st.cur_item, s_st.cur_track + 1);
        } else {
            s_st.playing = false;
            RenderView();
        }
    }
}

void OnTimer(lv_timer_t*) {
    if (!s_st.scr || !lv_obj_is_valid(s_st.scr) || lv_screen_active() != s_st.scr) {
        return;
    }
    UpdateProgressUi();
}

lv_obj_t* BuildHeader(lv_obj_t* parent, const char* title, const char* subtitle) {
    lv_obj_t* hdr = lv_obj_create(parent);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_HOR_RES, 134);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* t = lv_label_create(hdr);
    lv_label_set_text(t, title);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_width(t, LV_HOR_RES - 220);
    lv_obj_set_style_text_font(t, UiFont(UiFontRole::LargeEmphasis), 0);
    lv_obj_set_style_text_color(t, UiColorBackground(), 0);
    lv_obj_set_pos(t, 28, 30);

    lv_obj_t* sub = lv_label_create(hdr);
    lv_label_set_text(sub, subtitle);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(sub, LV_HOR_RES - 56);
    lv_obj_set_style_text_font(sub, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(sub, UiColorBackground(), 0);
    lv_obj_set_pos(sub, 28, 86);
    return hdr;
}

void OnToggleKind(lv_event_t*) {
    s_st.kind = (s_st.kind == AudioMediaKind::Audiobook) ? AudioMediaKind::Podcast : AudioMediaKind::Audiobook;
    s_st.items = AudioLib_Scan(s_st.kind);
    RenderView();
}

void OnOpenItem(lv_event_t* e) {
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (idx < 0 || idx >= static_cast<int>(s_st.items.size())) {
        return;
    }
    auto& item = s_st.items[idx];
    // If RSS podcast feed with no fetched episodes yet, fetch asynchronously.
    if (item.kind == AudioMediaKind::Podcast && item.tracks.empty() &&
        item.author.rfind("http", 0) == 0) {
        if (s_st.net_busy.exchange(true)) {
            ScreenShowToast("Fetching feed…");
            return;
        }
        ScreenShowToast("Fetching podcast RSS…");
        struct FeedJob {
            int idx;
            std::string url;
            std::string slug;
        };
        auto* job = new FeedJob{idx, item.author, item.title};
        FirmwareCreateTask(
            [](void* arg) {
                std::unique_ptr<FeedJob> j(static_cast<FeedJob*>(arg));
                std::string title, err;
                std::vector<AudioTrack> eps;
                const bool ok = AudioLib_FetchPodcastFeed(j->url, j->slug, title, eps, err);
                struct Done {
                    int idx;
                    bool ok;
                    std::string title;
                    std::string err;
                    std::vector<AudioTrack> eps;
                };
                auto* d = new Done{j->idx, ok, std::move(title), std::move(err), std::move(eps)};
                ScreenLvAsync(
                    [](void* p) {
                        std::unique_ptr<Done> res(static_cast<Done*>(p));
                        s_st.net_busy.store(false);
                        if (!res->ok) {
                            ScreenShowToast(res->err.c_str());
                            return;
                        }
                        if (res->idx >= 0 && res->idx < static_cast<int>(s_st.items.size())) {
                            s_st.items[res->idx].title = res->title;
                            s_st.items[res->idx].tracks = std::move(res->eps);
                            s_st.cur_item = res->idx;
                            s_st.view = AudioView::Chapters;
                            RenderView();
                        }
                    },
                    d);
                vTaskDeleteWithCaps(nullptr);
            },
            "pod_rss", 12288, job, 3, nullptr, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
        return;
    }
    s_st.cur_item = idx;
    if (item.tracks.size() == 1 && item.tracks[0].downloaded) {
        StartTrack(idx, 0);
    } else {
        s_st.view = AudioView::Chapters;
        RenderView();
    }
}

void OnChapterClicked(lv_event_t* e) {
    const int tr_idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (s_st.cur_item < 0 || s_st.cur_item >= static_cast<int>(s_st.items.size())) {
        return;
    }
    auto& item = s_st.items[s_st.cur_item];
    if (tr_idx < 0 || tr_idx >= static_cast<int>(item.tracks.size())) {
        return;
    }
    auto& tr = item.tracks[tr_idx];
    if (tr.downloaded) {
        StartTrack(s_st.cur_item, tr_idx);
        return;
    }
    if (s_st.net_busy.exchange(true)) {
        ScreenShowToast("Download in progress…");
        return;
    }
    ScreenShowToast("Downloading episode…");
    struct DlJob {
        int item_idx;
        int tr_idx;
        std::string slug;
        AudioTrack ep;
    };
    auto* job = new DlJob{s_st.cur_item, tr_idx, item.title, tr};
    FirmwareCreateTask(
        [](void* arg) {
            std::unique_ptr<DlJob> j(static_cast<DlJob*>(arg));
            std::string rel, err;
            const bool ok = AudioLib_DownloadEpisode(j->slug, j->ep, rel, err);
            struct Done {
                int item_idx;
                int tr_idx;
                bool ok;
                std::string rel;
                std::string err;
            };
            auto* d = new Done{j->item_idx, j->tr_idx, ok, std::move(rel), std::move(err)};
            ScreenLvAsync(
                [](void* p) {
                    std::unique_ptr<Done> res(static_cast<Done*>(p));
                    s_st.net_busy.store(false);
                    if (!res->ok) {
                        ScreenShowToast(res->err.c_str());
                        return;
                    }
                    if (res->item_idx >= 0 && res->item_idx < static_cast<int>(s_st.items.size())) {
                        auto& it = s_st.items[res->item_idx];
                        if (res->tr_idx >= 0 && res->tr_idx < static_cast<int>(it.tracks.size())) {
                            it.tracks[res->tr_idx].downloaded = true;
                            it.tracks[res->tr_idx].rel_path = res->rel;
                            ScreenShowToast("Downloaded!");
                            StartTrack(res->item_idx, res->tr_idx);
                        }
                    }
                },
                d);
            vTaskDeleteWithCaps(nullptr);
        },
        "pod_dl", 12288, job, 3, nullptr, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

void OnWheelMenu(lv_event_t*) {
    s_st.view = AudioView::Library;
    s_st.items = AudioLib_Scan(s_st.kind);
    RenderView();
}

void OnWheelChapters(lv_event_t*) {
    s_st.view = AudioView::Chapters;
    RenderView();
}

void OnWheelPrev(lv_event_t*) {
    if (s_st.cur_item >= 0 && s_st.cur_track > 0) {
        StartTrack(s_st.cur_item, s_st.cur_track - 1);
    } else if (s_st.cur_item >= 0) {
        StartTrack(s_st.cur_item, 0);
    }
}

void OnWheelNext(lv_event_t*) {
    if (s_st.cur_item >= 0 && s_st.cur_item < static_cast<int>(s_st.items.size()) &&
        s_st.cur_track + 1 < static_cast<int>(s_st.items[s_st.cur_item].tracks.size())) {
        StartTrack(s_st.cur_item, s_st.cur_track + 1);
    }
}

void OnWheelPlayPause(lv_event_t*) {
    if (!s_st.player) {
        if (s_st.cur_item >= 0) {
            StartTrack(s_st.cur_item, s_st.cur_track);
        }
        return;
    }
    if (s_st.playing) {
        AppAudioPause(s_st.player, true);
        s_st.playing = false;
        s_st.paused = true;
    } else if (s_st.paused) {
        AppAudioPause(s_st.player, false);
        s_st.playing = true;
        s_st.paused = false;
    } else if (s_st.cur_item >= 0) {
        StartTrack(s_st.cur_item, s_st.cur_track);
    }
    if (s_st.lbl_play_icon && lv_obj_is_valid(s_st.lbl_play_icon)) {
        lv_label_set_text(s_st.lbl_play_icon, s_st.playing ? "||" : ">");
    }
}

void OnCycleSpeed(lv_event_t*) {
    s_st.speed_idx = (s_st.speed_idx + 1) % 5;
    if (s_st.lbl_speed && lv_obj_is_valid(s_st.lbl_speed)) {
        lv_label_set_text(s_st.lbl_speed, kSpeedLabels[s_st.speed_idx]);
    }
}

void OnCycleSleep(lv_event_t*) {
    s_st.sleep_idx = (s_st.sleep_idx + 1) % 4;
    const int mins = kSleepMins[s_st.sleep_idx];
    s_st.sleep_until_us = mins > 0 ? esp_timer_get_time() + static_cast<int64_t>(mins) * 60LL * 1000000LL : 0;
    if (s_st.lbl_sleep && lv_obj_is_valid(s_st.lbl_sleep)) {
        lv_label_set_text(s_st.lbl_sleep, kSleepLabels[s_st.sleep_idx]);
    }
}

void RenderLibrary() {
    char sub[48];
    const bool is_pod = (s_st.kind == AudioMediaKind::Podcast);
    std::snprintf(sub, sizeof(sub), "%u %s", static_cast<unsigned>(s_st.items.size()),
                  is_pod ? (s_st.items.size() == 1 ? "show" : "shows")
                         : (s_st.items.size() == 1 ? "book" : "books"));
    lv_obj_t* hdr = BuildHeader(s_st.body, is_pod ? "Podcasts" : "Audiobooks", sub);

    // Header toggle pill: Books <-> Podcasts
    lv_obj_t* sw = lv_button_create(hdr);
    lv_obj_set_size(sw, 152, 52);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -24, -10);
    lv_obj_set_style_bg_color(sw, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(sw, 14, 0);
    HapticAttachClick(sw);
    lv_obj_add_event_cb(sw, OnToggleKind, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* sw_lbl = lv_label_create(sw);
    lv_label_set_text(sw_lbl, is_pod ? "Books" : "Podcasts");
    lv_obj_set_style_text_font(sw_lbl, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(sw_lbl, UiColorForeground(), 0);
    lv_obj_center(sw_lbl);

    lv_obj_t* list = lv_obj_create(s_st.body);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 0, 140);
    lv_obj_set_size(list, LV_HOR_RES, LV_VER_RES - 148);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    if (s_st.items.empty()) {
        lv_obj_t* msg = lv_label_create(list);
        lv_label_set_text(msg, is_pod
                                   ? "No podcasts yet.\nAdd RSS URLs (one per line) to:\nmetalio/e-ink/podcasts/feeds.txt"
                                   : "No audiobooks yet.\nDrop MP3 folders into:\nmetalio/e-ink/audiobooks/");
        lv_obj_set_width(msg, LV_HOR_RES - 64);
        lv_obj_set_style_text_font(msg, UiFont(), 0);
        lv_obj_set_style_text_color(msg, UiColorForeground(), 0);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(msg, 120, 0);
        return;
    }

    for (size_t i = 0; i < s_st.items.size(); ++i) {
        const auto& item = s_st.items[i];
        lv_obj_t* row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_HOR_RES, 114);
        lv_obj_set_style_bg_color(row, UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(row, UiColorForeground(), 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        HapticAttachClick(row);
        lv_obj_add_event_cb(row, OnOpenItem, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(i)));

        // Minimal bordered square artwork box
        lv_obj_t* art = lv_obj_create(row);
        lv_obj_remove_style_all(art);
        lv_obj_set_size(art, 74, 74);
        lv_obj_set_pos(art, 28, 20);
        lv_obj_set_style_bg_color(art, UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(art, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(art, UiColorForeground(), 0);
        lv_obj_set_style_border_width(art, 2, 0);
        lv_obj_set_style_radius(art, 10, 0);
        lv_obj_clear_flag(art, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t* ini = lv_label_create(art);
        char initial[2] = {item.title.empty() ? 'A' : item.title[0], '\0'};
        lv_label_set_text(ini, initial);
        lv_obj_set_style_text_font(ini, UiFont(UiFontRole::LargeEmphasis), 0);
        lv_obj_set_style_text_color(ini, UiColorForeground(), 0);
        lv_obj_center(ini);

        lv_obj_t* title = lv_label_create(row);
        lv_label_set_text(title, item.title.c_str());
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_set_width(title, LV_HOR_RES - 148);
        lv_obj_set_pos(title, 122, 26);
        lv_obj_set_style_text_font(title, UiFont(UiFontRole::Emphasis), 0);
        lv_obj_set_style_text_color(title, UiColorForeground(), 0);
        lv_obj_clear_flag(title, LV_OBJ_FLAG_CLICKABLE);

        uint64_t total_sec = 0;
        for (const auto& t : item.tracks) {
            total_sec += t.duration_sec;
        }
        char meta[80];
        if (item.tracks.empty()) {
            std::snprintf(meta, sizeof(meta), "RSS feed · tap to fetch episodes");
        } else {
            char dur[24];
            FormatTimeShort(dur, sizeof(dur), total_sec);
            std::snprintf(meta, sizeof(meta), "%u %s · %s", static_cast<unsigned>(item.tracks.size()),
                          is_pod ? "eps" : "ch", dur);
        }
        lv_obj_t* sub_lbl = lv_label_create(row);
        lv_label_set_text(sub_lbl, meta);
        lv_obj_set_pos(sub_lbl, 122, 66);
        lv_obj_set_style_text_font(sub_lbl, UiFont(UiFontRole::Caption), 0);
        lv_obj_set_style_text_color(sub_lbl, UiColorForeground(), 0);
        lv_obj_clear_flag(sub_lbl, LV_OBJ_FLAG_CLICKABLE);
    }
}

void RenderNowPlaying() {
    if (s_st.cur_item < 0 || s_st.cur_item >= static_cast<int>(s_st.items.size())) {
        s_st.view = AudioView::Library;
        RenderLibrary();
        return;
    }
    const auto& item = s_st.items[s_st.cur_item];
    const AudioTrack* tr =
        (s_st.cur_track >= 0 && s_st.cur_track < static_cast<int>(item.tracks.size())) ? &item.tracks[s_st.cur_track]
                                                                                         : nullptr;
    char hdr_t[48], hdr_s[96];
    std::snprintf(hdr_t, sizeof(hdr_t), "%s %d", item.kind == AudioMediaKind::Podcast ? "Episode" : "Chapter",
                  s_st.cur_track + 1);
    std::snprintf(hdr_s, sizeof(hdr_s), "Of %u · %s", static_cast<unsigned>(item.tracks.size()), item.title.c_str());
    BuildHeader(s_st.body, hdr_t, hdr_s);

    // Artwork square + track details
    lv_obj_t* art = lv_obj_create(s_st.body);
    lv_obj_remove_style_all(art);
    lv_obj_set_size(art, 148, 148);
    lv_obj_set_pos(art, 32, 168);
    lv_obj_set_style_bg_color(art, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(art, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(art, 12, 0);
    lv_obj_clear_flag(art, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* glyph = lv_label_create(art);
    lv_label_set_text(glyph, item.kind == AudioMediaKind::Podcast ? "POD" : "BK");
    lv_obj_set_style_text_font(glyph, UiFont(UiFontRole::LargeEmphasis), 0);
    lv_obj_set_style_text_color(glyph, UiColorBackground(), 0);
    lv_obj_center(glyph);

    lv_obj_t* title = lv_label_create(s_st.body);
    lv_label_set_text(title, tr ? tr->title.c_str() : item.title.c_str());
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(title, LV_HOR_RES - 236);
    lv_obj_set_pos(title, 206, 178);
    lv_obj_set_style_text_font(title, UiFont(UiFontRole::TitleEmphasis), 0);
    lv_obj_set_style_text_color(title, UiColorForeground(), 0);

    lv_obj_t* author = lv_label_create(s_st.body);
    lv_label_set_text(author, item.author.c_str());
    lv_label_set_long_mode(author, LV_LABEL_LONG_DOT);
    lv_obj_set_width(author, LV_HOR_RES - 236);
    lv_obj_set_pos(author, 206, 252);
    lv_obj_set_style_text_font(author, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(author, UiColorForeground(), 0);

    // Progress bar + elapsed/remaining labels
    s_st.progress_bar = lv_bar_create(s_st.body);
    lv_obj_set_size(s_st.progress_bar, LV_HOR_RES - 64, 14);
    lv_obj_set_pos(s_st.progress_bar, 32, 356);
    lv_obj_set_style_bg_color(s_st.progress_bar, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(s_st.progress_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_st.progress_bar, UiColorForeground(), 0);
    lv_obj_set_style_border_width(s_st.progress_bar, 2, 0);
    lv_obj_set_style_radius(s_st.progress_bar, 7, 0);
    lv_obj_set_style_bg_color(s_st.progress_bar, UiColorForeground(), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_st.progress_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_st.progress_bar, 7, LV_PART_INDICATOR);
    lv_bar_set_range(s_st.progress_bar, 0, 100);
    lv_bar_set_value(s_st.progress_bar, 0, LV_ANIM_OFF);

    s_st.lbl_elapsed = lv_label_create(s_st.body);
    lv_label_set_text(s_st.lbl_elapsed, "0 s");
    lv_obj_set_pos(s_st.lbl_elapsed, 32, 382);
    lv_obj_set_style_text_font(s_st.lbl_elapsed, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(s_st.lbl_elapsed, UiColorForeground(), 0);

    s_st.lbl_remaining = lv_label_create(s_st.body);
    lv_label_set_text(s_st.lbl_remaining, "--");
    lv_obj_set_width(s_st.lbl_remaining, 220);
    lv_obj_set_style_text_align(s_st.lbl_remaining, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_st.lbl_remaining, LV_HOR_RES - 252, 382);
    lv_obj_set_style_text_font(s_st.lbl_remaining, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(s_st.lbl_remaining, UiColorForeground(), 0);

    // Speed & Sleep pills
    const lv_coord_t pill_w = (LV_HOR_RES - 80) / 2;
    auto make_pill = [&](lv_coord_t x, const char* k, const char* v, lv_event_cb_t cb, lv_obj_t** out_val) {
        lv_obj_t* p = lv_button_create(s_st.body);
        lv_obj_remove_style_all(p);
        lv_obj_set_size(p, pill_w, 60);
        lv_obj_set_pos(p, x, 434);
        lv_obj_set_style_bg_color(p, UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(p, UiColorForeground(), 0);
        lv_obj_set_style_border_width(p, 2, 0);
        lv_obj_set_style_radius(p, 14, 0);
        HapticAttachClick(p);
        lv_obj_add_event_cb(p, cb, LV_EVENT_CLICKED, nullptr);

        lv_obj_t* lk = lv_label_create(p);
        lv_label_set_text(lk, k);
        lv_obj_set_style_text_font(lk, UiFont(UiFontRole::Caption), 0);
        lv_obj_set_style_text_color(lk, UiColorForeground(), 0);
        lv_obj_align(lk, LV_ALIGN_LEFT_MID, 22, 0);

        lv_obj_t* lv = lv_label_create(p);
        lv_label_set_text(lv, v);
        lv_obj_set_style_text_font(lv, UiFont(UiFontRole::Emphasis), 0);
        lv_obj_set_style_text_color(lv, UiColorForeground(), 0);
        lv_obj_align(lv, LV_ALIGN_RIGHT_MID, -22, 0);
        *out_val = lv;
    };
    make_pill(32, "Speed", kSpeedLabels[s_st.speed_idx], OnCycleSpeed, &s_st.lbl_speed);
    make_pill(48 + pill_w, "Sleep", kSleepLabels[s_st.sleep_idx], OnCycleSleep, &s_st.lbl_sleep);

    // Iconic iPod Click-Wheel (CalmPilot mockup)
    const lv_coord_t wheel_sz = 420;
    const lv_coord_t wx = (LV_HOR_RES - wheel_sz) / 2;
    const lv_coord_t wy = 564;
    lv_obj_t* wheel = lv_obj_create(s_st.body);
    lv_obj_remove_style_all(wheel);
    lv_obj_set_size(wheel, wheel_sz, wheel_sz);
    lv_obj_set_pos(wheel, wx, wy);
    lv_obj_set_style_bg_color(wheel, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(wheel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(wheel, UiColorForeground(), 0);
    lv_obj_set_style_border_width(wheel, 3, 0);
    lv_obj_set_style_radius(wheel, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(wheel, LV_OBJ_FLAG_SCROLLABLE);

    auto wheel_btn = [&](lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, const char* txt,
                         lv_event_cb_t cb, lv_obj_t** out_lbl = nullptr) {
        lv_obj_t* b = lv_button_create(wheel);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, w, h);
        lv_obj_set_pos(b, x, y);
        lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
        HapticAttachClick(b);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, UiFont(UiFontRole::Emphasis), 0);
        lv_obj_set_style_text_color(l, UiColorForeground(), 0);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(l);
        if (out_lbl) *out_lbl = l;
    };
    wheel_btn(130, 18, 160, 86, "MENU", OnWheelMenu);
    wheel_btn(16, 150, 108, 120, "<<\nPrev", OnWheelPrev);
    wheel_btn(296, 150, 108, 120, ">>\nNext", OnWheelNext);
    wheel_btn(130, 316, 160, 86, s_st.playing ? "||" : ">", OnWheelPlayPause, &s_st.lbl_play_icon);

    // Inner circular Chapters / Episodes button
    lv_obj_t* center = lv_button_create(wheel);
    lv_obj_remove_style_all(center);
    lv_obj_set_size(center, 152, 152);
    lv_obj_center(center);
    lv_obj_set_style_bg_color(center, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(center, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(center, UiColorForeground(), 0);
    lv_obj_set_style_border_width(center, 3, 0);
    lv_obj_set_style_radius(center, LV_RADIUS_CIRCLE, 0);
    HapticAttachClick(center);
    lv_obj_add_event_cb(center, OnWheelChapters, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* cl = lv_label_create(center);
    lv_label_set_text(cl, item.kind == AudioMediaKind::Podcast ? "Episodes" : "Chapters");
    lv_obj_set_style_text_font(cl, UiFont(UiFontRole::Body), 0);
    lv_obj_set_style_text_color(cl, UiColorForeground(), 0);
    lv_obj_center(cl);

    UpdateProgressUi();
}

void RenderChapters() {
    if (s_st.cur_item < 0 || s_st.cur_item >= static_cast<int>(s_st.items.size())) {
        s_st.view = AudioView::Library;
        RenderLibrary();
        return;
    }
    const auto& item = s_st.items[s_st.cur_item];
    BuildHeader(s_st.body, item.kind == AudioMediaKind::Podcast ? "Episodes" : "Chapters", item.title.c_str());

    lv_obj_t* list = lv_obj_create(s_st.body);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 0, 140);
    lv_obj_set_size(list, LV_HOR_RES, LV_VER_RES - 220);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    for (size_t i = 0; i < item.tracks.size(); ++i) {
        const auto& tr = item.tracks[i];
        const bool active = (static_cast<int>(i) == s_st.cur_track);
        lv_obj_t* row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_HOR_RES, 86);
        lv_obj_set_style_bg_color(row, active ? UiColorForeground() : UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(row, UiColorForeground(), 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        HapticAttachClick(row);
        lv_obj_add_event_cb(row, OnChapterClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<intptr_t>(i)));

        char label_buf[128];
        std::snprintf(label_buf, sizeof(label_buf), "%u  %s", static_cast<unsigned>(i + 1), tr.title.c_str());
        lv_obj_t* l = lv_label_create(row);
        lv_label_set_text(l, label_buf);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        lv_obj_set_width(l, LV_HOR_RES - 160);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 28, 0);
        lv_obj_set_style_text_font(l, UiFont(active ? UiFontRole::Emphasis : UiFontRole::Body), 0);
        lv_obj_set_style_text_color(l, active ? UiColorBackground() : UiColorForeground(), 0);
        lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);

        char right[32];
        if (!tr.downloaded) {
            std::snprintf(right, sizeof(right), "DL");
        } else if (tr.finished) {
            std::snprintf(right, sizeof(right), "✓");
        } else if (tr.duration_sec > 0) {
            FormatTimeShort(right, sizeof(right), tr.duration_sec);
        } else {
            right[0] = '\0';
        }
        lv_obj_t* r = lv_label_create(row);
        lv_label_set_text(r, right);
        lv_obj_align(r, LV_ALIGN_RIGHT_MID, -28, 0);
        lv_obj_set_style_text_font(r, UiFont(UiFontRole::Caption), 0);
        lv_obj_set_style_text_color(r, active ? UiColorBackground() : UiColorForeground(), 0);
        lv_obj_clear_flag(r, LV_OBJ_FLAG_CLICKABLE);
    }

    // Bottom bar: count left + Library button right
    char cnt[40];
    std::snprintf(cnt, sizeof(cnt), "1-%u of %u", static_cast<unsigned>(item.tracks.size()),
                  static_cast<unsigned>(item.tracks.size()));
    lv_obj_t* cl = lv_label_create(s_st.body);
    lv_label_set_text(cl, cnt);
    lv_obj_set_pos(cl, 28, LV_VER_RES - 60);
    lv_obj_set_style_text_font(cl, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_style_text_color(cl, UiColorForeground(), 0);

    lv_obj_t* back = lv_button_create(s_st.body);
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, 120, 48);
    lv_obj_set_pos(back, LV_HOR_RES - 148, LV_VER_RES - 68);
    HapticAttachClick(back);
    lv_obj_add_event_cb(back, OnWheelMenu, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* bl = lv_label_create(back);
    lv_label_set_text(bl, "Library");
    lv_obj_set_style_text_font(bl, UiFont(UiFontRole::Emphasis), 0);
    lv_obj_set_style_text_color(bl, UiColorForeground(), 0);
    lv_obj_align(bl, LV_ALIGN_RIGHT_MID, 0, 0);
}

void RenderView() {
    if (!s_st.body || !lv_obj_is_valid(s_st.body)) {
        return;
    }
    s_st.progress_bar = nullptr;
    s_st.lbl_elapsed = nullptr;
    s_st.lbl_remaining = nullptr;
    s_st.lbl_play_icon = nullptr;
    s_st.lbl_speed = nullptr;
    s_st.lbl_sleep = nullptr;
    lv_obj_clean(s_st.body);
    switch (s_st.view) {
        case AudioView::Library: RenderLibrary(); break;
        case AudioView::NowPlaying: RenderNowPlaying(); break;
        case AudioView::Chapters: RenderChapters(); break;
    }
    EpdRequestContentChange();
}

bool OnAudioVkKey(const char* key_name) {
    if (!key_name) {
        return false;
    }
    if (std::strcmp(key_name, "vk_home") == 0 || std::strcmp(key_name, "vk_prev") == 0) {
        if (s_st.view == AudioView::Chapters) {
            s_st.view = s_st.playing || s_st.paused ? AudioView::NowPlaying : AudioView::Library;
            RenderView();
            return true;
        }
        if (s_st.view == AudioView::NowPlaying) {
            s_st.view = AudioView::Library;
            RenderView();
            return true;
        }
        ScreenRequestHome();
        return true;
    }
    return false;
}

void OnScreenDeleted(lv_event_t*) {
    if (s_st.timer) {
        lv_timer_delete(s_st.timer);
        s_st.timer = nullptr;
    }
    if (s_st.player) {
        AppAudioSetForeground(s_st.player, false);
    }
    s_st.scr = nullptr;
    s_st.body = nullptr;
}

}  // namespace

lv_obj_t* AudioScreen::Create() {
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

    s_st.scr = scr;
    s_st.body = body;
    s_st.items = AudioLib_Scan(s_st.kind);
    s_st.view = (s_st.playing || s_st.paused) ? AudioView::NowPlaying : AudioView::Library;
    if (s_st.view == AudioView::NowPlaying && s_st.cur_item >= static_cast<int>(s_st.items.size())) {
        s_st.view = AudioView::Library;
    }

    lv_obj_add_event_cb(scr, OnScreenDeleted, LV_EVENT_DELETE, nullptr);
    s_st.timer = lv_timer_create(OnTimer, 1000, nullptr);
    VkKey_AttachScreen(scr, kScreenAudio, VkKeyScreenDesc{AudioScreen::Create, OnAudioVkKey});
    ScreenSetIsHome(false);
    RenderView();
    return scr;
}
