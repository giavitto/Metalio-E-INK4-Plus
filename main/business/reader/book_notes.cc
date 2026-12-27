#include "business/reader/book_notes.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include "boards/common/audio/bluetooth/bluetooth_audio.h"
#include "boards/common/storage/sd_access.h"
#include "business/app_store/app_api.h"
#include "business/app_store/app_audio_player.h"
#include "business/app_store/app_audio_wav.h"
#include "business/app_store/app_store.h"
#include "infra/storage/sd_file_commit.h"
#include "infra/storage/sd_paths.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/audio/audio_runtime.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/power_lifecycle.h"
#include "sysmgmt/tasks/task_executor.h"

namespace {

constexpr const char* TAG = "BookNotes";
constexpr uint32_t kRecTaskStack = 8192;
constexpr uint32_t kMaxWavBytes = 16000u * 2u * 60u * 10u;  // 10 min safety cap (~19.2 MB)

uint8_t s_rec_owner_token = 0;
std::mutex s_rec_mutex;
std::atomic<bool> s_rec_busy{false};
std::atomic<bool> s_rec_stop{false};
std::atomic<uint32_t> s_rec_seq{0};
BookNoteRecSnapshot s_rec_snap{};

std::mutex s_play_mutex;
std::shared_ptr<AppAudioPlayer> s_player;

struct ActiveRecParams {
    std::string book_path;
    std::string slug;
    std::string note_id;
    std::string rel_wav;
    std::string abs_wav;
    std::string abs_tmp;
    int chapter = 0;
    int page = 0;
    int64_t ts = 0;
};

bool EnsureDir(const std::string& path) {
    if (mkdir(path.c_str(), 0755) == 0) {
        return true;
    }
    struct stat st{};
    return errno == EEXIST && stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Stable FAT32-safe directory slug using readable ASCII prefix + 64-bit FNV-1a hash of full path.
std::string MakeBookSlug(const std::string& book_path) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : book_path) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    const size_t slash = book_path.find_last_of('/');
    std::string base = slash == std::string::npos ? book_path : book_path.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        base.resize(dot);
    }
    std::string prefix;
    for (unsigned char c : base) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
            prefix.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            prefix.push_back('_');
        }
        if (prefix.size() >= 20) {
            break;
        }
    }
    if (prefix.empty()) {
        prefix = "book";
    }
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%s-%016llx", prefix.c_str(), static_cast<unsigned long long>(hash));
    return buf;
}

std::string NotesRootDir() {
    return std::string(SD_APP_ROOT) + "/notes";
}

std::string BookNotesDir(const std::string& slug) {
    return NotesRootDir() + "/" + slug;
}

std::string IndexPath(const std::string& slug) {
    return BookNotesDir(slug) + "/index.jsonl";
}

int64_t CurrentTimestamp() {
    const time_t now = time(nullptr);
    if (now > 1700000000) {
        return static_cast<int64_t>(now);
    }
    return static_cast<int64_t>(esp_timer_get_time() / 1000000);
}

std::string MakeNoteId(int chapter, int page, int64_t ts) {
    const uint32_t seq = s_rec_seq.fetch_add(1) + 1;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "c%dp%d-%lld-%u", chapter, page, static_cast<long long>(ts),
                  static_cast<unsigned>(seq));
    return buf;
}

bool AppendJsonlLine(const std::string& slug, const BookNoteEntry& entry) {
    if (!EnsureDir(NotesRootDir()) || !EnsureDir(BookNotesDir(slug))) {
        ESP_LOGE(TAG, "operation=append stage=mkdir errno=%d", errno);
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> obj(cJSON_CreateObject(), cJSON_Delete);
    if (!obj) {
        return false;
    }
    cJSON_AddStringToObject(obj.get(), "id", entry.id.c_str());
    cJSON_AddStringToObject(obj.get(), "type", entry.type == BookNoteType::Voice ? "voice" : "text");
    cJSON_AddNumberToObject(obj.get(), "chapter", entry.chapter);
    cJSON_AddNumberToObject(obj.get(), "page", entry.page);
    cJSON_AddNumberToObject(obj.get(), "ts", static_cast<double>(entry.ts));
    if (entry.type == BookNoteType::Voice) {
        cJSON_AddNumberToObject(obj.get(), "duration_ms", entry.duration_ms);
        cJSON_AddStringToObject(obj.get(), "file", entry.file.c_str());
    }
    if (!entry.text.empty()) {
        cJSON_AddStringToObject(obj.get(), "text", entry.text.c_str());
    }
    char* printed = cJSON_PrintUnformatted(obj.get());
    if (!printed) {
        return false;
    }
    const std::string path = IndexPath(slug);
    FILE* f = fopen(path.c_str(), "ab");
    bool ok = false;
    if (f) {
        const size_t len = std::strlen(printed);
        ok = fwrite(printed, 1, len, f) == len && fputc('\n', f) == '\n' && fflush(f) == 0 && fsync(fileno(f)) == 0;
        if (fclose(f) != 0) {
            ok = false;
        }
    }
    cJSON_free(printed);
    if (!ok) {
        ESP_LOGE(TAG, "operation=append stage=write errno=%d", errno);
    }
    return ok;
}

bool ParseJsonlLine(const char* line, BookNoteEntry& out) {
    if (!line || !*line) {
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> obj(cJSON_Parse(line), cJSON_Delete);
    if (!obj || !cJSON_IsObject(obj.get())) {
        return false;
    }
    const auto* id = cJSON_GetObjectItemCaseSensitive(obj.get(), "id");
    const auto* type = cJSON_GetObjectItemCaseSensitive(obj.get(), "type");
    if (!cJSON_IsString(id) || !id->valuestring || !cJSON_IsString(type) || !type->valuestring) {
        return false;
    }
    out = {};
    out.id = id->valuestring;
    out.type = std::strcmp(type->valuestring, "voice") == 0 ? BookNoteType::Voice : BookNoteType::Text;
    if (const auto* ch = cJSON_GetObjectItemCaseSensitive(obj.get(), "chapter"); cJSON_IsNumber(ch)) {
        out.chapter = ch->valueint;
    }
    if (const auto* pg = cJSON_GetObjectItemCaseSensitive(obj.get(), "page"); cJSON_IsNumber(pg)) {
        out.page = pg->valueint;
    }
    if (const auto* ts = cJSON_GetObjectItemCaseSensitive(obj.get(), "ts"); cJSON_IsNumber(ts)) {
        out.ts = static_cast<int64_t>(ts->valuedouble);
    }
    if (const auto* dur = cJSON_GetObjectItemCaseSensitive(obj.get(), "duration_ms"); cJSON_IsNumber(dur)) {
        out.duration_ms = static_cast<uint32_t>(std::max(0, dur->valueint));
    }
    if (const auto* file = cJSON_GetObjectItemCaseSensitive(obj.get(), "file"); cJSON_IsString(file) && file->valuestring) {
        out.file = file->valuestring;
    }
    if (const auto* txt = cJSON_GetObjectItemCaseSensitive(obj.get(), "text"); cJSON_IsString(txt) && txt->valuestring) {
        out.text = txt->valuestring;
    }
    return true;
}

void SetRecState(BookNoteRecState state, uint32_t duration_ms = 0, const std::string& error = {},
                 const std::string& saved_id = {}) {
    std::lock_guard<std::mutex> lock(s_rec_mutex);
    s_rec_snap.state = state;
    s_rec_snap.duration_ms = duration_ms;
    if (!error.empty() || state == BookNoteRecState::Starting || state == BookNoteRecState::Saved) {
        s_rec_snap.last_error = error;
    }
    if (!saved_id.empty()) {
        s_rec_snap.last_saved_id = saved_id;
    }
}

bool AcquireAudioOwner() {
    if (!BluetoothAudio_WaitModeReady(kBluetoothAudioInitWaitMs, [] {
            return !s_rec_stop.load() && !PowerLifecycleIsStandby() && !PowerLifecycleIsStandbyResuming();
        })) {
        return false;
    }
    std::atomic<int> res{0};
    const bool queued = TaskExecutor::Schedule(
        [&res] {
            try {
                res.store(AudioRuntime::GetInstance().AcquireLocalRecording(&s_rec_owner_token) ? 1 : -1);
            } catch (...) {
                AudioRuntime::GetInstance().ReleaseLocalPlayback(&s_rec_owner_token);
                res.store(-1);
            }
        },
        TaskDomain::Audio);
    if (!queued) {
        return false;
    }
    while (!res.load()) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return res.load() == 1;
}

void VoiceRecTask(void* arg) {
    std::unique_ptr<ActiveRecParams> p(static_cast<ActiveRecParams*>(arg));
    bool ok = false;
    uint32_t pcm_bytes = 0;

    do {
        SdAccessTransaction tx;
        if (!tx) {
            SetRecState(BookNoteRecState::Error, 0, "SD unavailable");
            break;
        }
        if (!EnsureDir(NotesRootDir()) || !EnsureDir(BookNotesDir(p->slug))) {
            SetRecState(BookNoteRecState::Error, 0, "Cannot create notes folder");
            break;
        }
        if (!AcquireAudioOwner()) {
            SetRecState(BookNoteRecState::Error, 0, "Mic busy");
            break;
        }
        struct ReleaseGuard {
            std::string tmp;
            ~ReleaseGuard() {
                if (!tmp.empty()) {
                    unlink(tmp.c_str());
                }
                AudioRuntime::GetInstance().ReleaseLocalPlayback(&s_rec_owner_token);
            }
        } guard{p->abs_tmp};

        PowerNeedHold awake(PowerNeed::StandbyInhibit);
        FILE* f = fopen(p->abs_tmp.c_str(), "wb");
        if (!f) {
            SetRecState(BookNoteRecState::Error, 0, "Open WAV failed");
            break;
        }
        uint8_t header[44];
        AppWavHeader(header, 0);
        bool io_ok = fwrite(header, 1, sizeof(header), f) == sizeof(header);
        SetRecState(BookNoteRecState::Recording, 0);

        std::vector<int16_t> pcm;
        while (io_ok && !s_rec_stop.load() && !PowerLifecycleIsStandby() && !SdAccessIsQuiescing()) {
            if (!AudioRuntime::GetInstance().ReadLocalRecording(&s_rec_owner_token, pcm)) {
                break;
            }
            if (pcm.empty()) {
                continue;
            }
            const uint32_t chunk_bytes = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
            if (pcm_bytes > kMaxWavBytes - chunk_bytes) {
                break;
            }
            if (fwrite(pcm.data(), sizeof(int16_t), pcm.size(), f) != pcm.size()) {
                io_ok = false;
                break;
            }
            pcm_bytes += chunk_bytes;
            SetRecState(BookNoteRecState::Recording, pcm_bytes / 32);
        }

        SetRecState(BookNoteRecState::Saving, pcm_bytes / 32);
        if (io_ok && pcm_bytes > 0) {
            AppWavHeader(header, pcm_bytes);
            io_ok = fseek(f, 0, SEEK_SET) == 0 && fwrite(header, 1, sizeof(header), f) == sizeof(header) &&
                    fflush(f) == 0 && fsync(fileno(f)) == 0;
        }
        if (fclose(f) != 0) {
            io_ok = false;
        }

        if (!io_ok || pcm_bytes == 0) {
            SetRecState(BookNoteRecState::Error, 0, pcm_bytes == 0 ? "Empty recording" : "WAV save failed");
            break;
        }
        if (SdCommitFile(p->abs_tmp, p->abs_wav, true) != SdCommitResult::Ok) {
            SetRecState(BookNoteRecState::Error, 0, "Commit failed");
            break;
        }
        guard.tmp.clear();

        BookNoteEntry entry;
        entry.id = p->note_id;
        entry.type = BookNoteType::Voice;
        entry.chapter = p->chapter;
        entry.page = p->page;
        entry.ts = p->ts;
        entry.duration_ms = pcm_bytes / 32;
        entry.file = p->rel_wav;
        if (!AppendJsonlLine(p->slug, entry)) {
            SetRecState(BookNoteRecState::Error, entry.duration_ms, "Index write failed");
            break;
        }
        SetRecState(BookNoteRecState::Saved, entry.duration_ms, "", entry.id);
        ESP_LOGI(TAG, "saved voice note id=%s ms=%u ch=%d pg=%d", entry.id.c_str(),
                 static_cast<unsigned>(entry.duration_ms), entry.chapter, entry.page);
        ok = true;
    } while (false);

    if (!ok) {
        ESP_LOGW(TAG, "voice note recording ended without save");
    }
    s_rec_busy.store(false);
    vTaskDeleteWithCaps(nullptr);
}

std::shared_ptr<AppAudioPlayer> EnsurePlayer() {
    std::lock_guard<std::mutex> lock(s_play_mutex);
    if (!s_player) {
        AppStoreItem dummy{};
        dummy.app_id = "book-notes";
        dummy.installed_name = "book-notes";
        s_player = AppAudioCreate(dummy);
    }
    return s_player;
}

}  // namespace

bool BookNotes_StartVoice(const std::string& book_path, int chapter, int page) {
    if (book_path.empty()) {
        return false;
    }
    BookNotes_StopPlay();
    bool expected = false;
    if (!s_rec_busy.compare_exchange_strong(expected, true)) {
        return false;
    }
    s_rec_stop.store(false);

    auto params = std::unique_ptr<ActiveRecParams>(new (std::nothrow) ActiveRecParams);
    if (!params) {
        s_rec_busy.store(false);
        return false;
    }
    params->book_path = book_path;
    params->slug = MakeBookSlug(book_path);
    params->chapter = chapter;
    params->page = page;
    params->ts = CurrentTimestamp();
    params->note_id = MakeNoteId(chapter, page, params->ts);
    params->rel_wav = "notes/" + params->slug + "/" + params->note_id + ".wav";
    params->abs_wav = std::string(SD_APP_ROOT) + "/" + params->rel_wav;
    params->abs_tmp = params->abs_wav + ".part";

    {
        std::lock_guard<std::mutex> lock(s_rec_mutex);
        s_rec_snap = {};
        s_rec_snap.state = BookNoteRecState::Starting;
        s_rec_snap.chapter = chapter;
        s_rec_snap.page = page;
    }

    if (FirmwareCreateTask(VoiceRecTask, "book_note_rec", kRecTaskStack, params.get(), 4, nullptr, tskNO_AFFINITY,
                           MALLOC_CAP_SPIRAM) != pdPASS) {
        s_rec_busy.store(false);
        SetRecState(BookNoteRecState::Error, 0, "Task create failed");
        return false;
    }
    params.release();
    return true;
}

void BookNotes_StopVoice() {
    s_rec_stop.store(true);
}

bool BookNotes_IsRecording() {
    return s_rec_busy.load();
}

BookNoteRecSnapshot BookNotes_GetRecSnapshot() {
    std::lock_guard<std::mutex> lock(s_rec_mutex);
    return s_rec_snap;
}

bool BookNotes_AddText(const std::string& book_path, int chapter, int page, const std::string& text,
                       std::string* out_id) {
    if (book_path.empty() || text.empty()) {
        return false;
    }
    SdAccessTransaction tx;
    if (!tx) {
        return false;
    }
    const std::string slug = MakeBookSlug(book_path);
    const int64_t ts = CurrentTimestamp();
    BookNoteEntry entry;
    entry.id = MakeNoteId(chapter, page, ts);
    entry.type = BookNoteType::Text;
    entry.chapter = chapter;
    entry.page = page;
    entry.ts = ts;
    entry.text = text;
    if (!AppendJsonlLine(slug, entry)) {
        return false;
    }
    if (out_id) {
        *out_id = entry.id;
    }
    ESP_LOGI(TAG, "saved text note id=%s ch=%d pg=%d len=%u", entry.id.c_str(), chapter, page,
             static_cast<unsigned>(text.size()));
    return true;
}

std::vector<BookNoteEntry> BookNotes_List(const std::string& book_path) {
    std::vector<BookNoteEntry> out;
    if (book_path.empty()) {
        return out;
    }
    SdAccessTransaction tx;
    if (!tx) {
        return out;
    }
    const std::string path = IndexPath(MakeBookSlug(book_path));
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        return out;
    }
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        BookNoteEntry entry;
        if (ParseJsonlLine(line, entry)) {
            out.push_back(std::move(entry));
        }
    }
    fclose(f);
    return out;
}

size_t BookNotes_CountForPage(const std::string& book_path, int chapter, int page) {
    const auto all = BookNotes_List(book_path);
    size_t count = 0;
    for (const auto& entry : all) {
        if (entry.chapter == chapter && entry.page == page) {
            ++count;
        }
    }
    return count;
}

bool BookNotes_Delete(const std::string& book_path, const std::string& note_id) {
    if (book_path.empty() || note_id.empty()) {
        return false;
    }
    SdAccessTransaction tx;
    if (!tx) {
        return false;
    }
    const std::string slug = MakeBookSlug(book_path);
    const std::string path = IndexPath(slug);
    FILE* in = fopen(path.c_str(), "rb");
    if (!in) {
        return false;
    }
    std::vector<std::string> keep;
    std::string wav_to_remove;
    bool found = false;
    char line[1024];
    while (fgets(line, sizeof(line), in)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) {
            continue;
        }
        BookNoteEntry entry;
        if (ParseJsonlLine(line, entry) && entry.id == note_id) {
            found = true;
            if (entry.type == BookNoteType::Voice && !entry.file.empty()) {
                wav_to_remove = std::string(SD_APP_ROOT) + "/" + entry.file;
            }
            continue;
        }
        keep.emplace_back(line);
    }
    fclose(in);
    if (!found) {
        return false;
    }
    const std::string tmp = path + ".part";
    FILE* out = fopen(tmp.c_str(), "wb");
    if (!out) {
        return false;
    }
    bool ok = true;
    for (const auto& l : keep) {
        if (fwrite(l.data(), 1, l.size(), out) != l.size() || fputc('\n', out) != '\n') {
            ok = false;
            break;
        }
    }
    ok = ok && fflush(out) == 0 && fsync(fileno(out)) == 0;
    if (fclose(out) != 0) {
        ok = false;
    }
    if (!ok || SdCommitFile(tmp, path, true) != SdCommitResult::Ok) {
        unlink(tmp.c_str());
        return false;
    }
    if (!wav_to_remove.empty()) {
        unlink(wav_to_remove.c_str());
    }
    return true;
}

bool BookNotes_PlayVoice(const std::string& relative_wav_path) {
    if (relative_wav_path.empty() || BookNotes_IsRecording()) {
        return false;
    }
    auto player = EnsurePlayer();
    if (!player) {
        return false;
    }
    AppAudioSetForeground(player, true);
    xz_app_audio_config_t cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.source = XZ_APP_AUDIO_SD;
    cfg.format = XZ_APP_AUDIO_WAV_PCM;
    cfg.path = relative_wav_path.c_str();
    cfg.flags = XZ_APP_AUDIO_SKIP_IDLE_CHECK;
    return AppAudioPlay(player, &cfg) == XZ_APP_OK;
}

void BookNotes_StopPlay() {
    std::lock_guard<std::mutex> lock(s_play_mutex);
    if (s_player) {
        AppAudioStop(s_player);
    }
}

bool BookNotes_IsPlaying() {
    std::lock_guard<std::mutex> lock(s_play_mutex);
    if (!s_player) {
        return false;
    }
    xz_app_audio_status_t st{};
    st.struct_size = sizeof(st);
    if (AppAudioGetStatus(s_player, &st) != XZ_APP_OK) {
        return false;
    }
    return st.state == XZ_APP_AUDIO_PLAYING || st.state == XZ_APP_AUDIO_LOADING;
}
