#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <vector>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>
#include "audiobook_session.h"
#include "audiobook_prefs.h"
#include "audiobook_voices.h"
#include "tts_config.h"
#include "boards/common/audio/bluetooth/bluetooth_audio.h"
#include "boards/common/board/board.h"
#include "sysmgmt/audio/audio_runtime.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/tasks/task_executor.h"

namespace {

constexpr const char* TAG = "AudiobookSession";
constexpr int kOutputSampleRate = 16000;
constexpr int kHttpTimeoutMs = 25000;
constexpr size_t kPcmChunkSamples = 1024;
constexpr size_t kMaxGeminiResponseBytes = 2 * 1024 * 1024;  // 2 MB JSON cap in PSRAM (~35 s audio)

struct AudiobookTextSegment {
    size_t offset = 0;
    std::string text;
};

std::mutex s_mutex;
std::atomic<uint32_t> s_generation{0};
std::atomic<unsigned> s_jobs{0};
std::atomic<AudiobookSessionState> s_state{AudiobookSessionState::Idle};
const char* s_last_error = "";
uint8_t s_tts_owner_token = 0;
std::string s_cursor_page;
std::atomic<size_t> s_cursor_offset_live{0};
size_t s_cursor_offset = 0;
bool s_preserve_cursor = false;

void SetSessionState(AudiobookSessionState state, uint32_t generation) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (generation == s_generation.load()) {
        s_state.store(state);
    }
}

void SetSessionError(const char* reason, uint32_t generation, int code = 0) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (generation == s_generation.load()) {
        s_last_error = reason;
        s_state.store(AudiobookSessionState::Error);
        ESP_LOGE(TAG, "operation=listen result=failed reason=%s code=%d", reason, code);
    }
}

std::vector<AudiobookTextSegment> SplitSentences(const std::string& text) {
    std::vector<AudiobookTextSegment> result;
    size_t begin = 0;
    size_t chars = 0;
    for (size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        const size_t n = std::min<size_t>(c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4, text.size() - i);
        const std::string_view ch(text.data() + i, n);
        const bool end = ch == "。" || ch == "！" || ch == "？" || ch == "；" || ch == "!" || ch == "?" ||
                         ch == ";" || ch == "\n" || (ch == "." && i < text.size() && text[i] == ' ');
        i += n;
        ++chars;
        if (end || chars >= kAudiobookMaxTextChars || i == text.size()) {
            if (text.find_first_not_of(" \t\r\n", begin) < i) {
                result.push_back({begin, text.substr(begin, i - begin)});
            }
            begin = i;
            chars = 0;
        }
    }
    return result;
}

bool AcquireTtsPlayback(const std::function<bool()>& wanted) {
    if (!BluetoothAudio_WaitModeReady(kBluetoothAudioInitWaitMs, wanted)) {
        return false;
    }
    std::atomic<int> res{0};
    const bool queued = TaskExecutor::Schedule(
        [&res] {
            try {
                res.store(AudioRuntime::GetInstance().AcquireLocalPlayback(&s_tts_owner_token, true) ? 1 : -1);
            } catch (...) {
                AudioRuntime::GetInstance().ReleaseLocalPlayback(&s_tts_owner_token);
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

std::string ResolveVoiceId(const TtsConfig& cfg) {
    const std::string pref = AudiobookPrefsVoiceSnapshot();
    if (!pref.empty() && pref != kAudiobookDefaultPer && pref.size() >= 4) {
        // Ignore legacy numeric/Chinese voice IDs when using ElevenLabs/Gemini.
        const bool legacy = (pref.rfind("BV", 0) == 0) ||
                            std::all_of(pref.begin(), pref.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
        if (!legacy) {
            return pref;
        }
    }
    return cfg.voice_id;
}

bool StreamElevenLabsSegment(const TtsConfig& cfg, const std::string& text, const std::function<bool()>& wanted,
                             uint32_t generation) {
    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(0) : nullptr;
    if (!http) {
        SetSessionError("http create failed", generation);
        return false;
    }

    const std::string voice_id = ResolveVoiceId(cfg);
    const std::string url =
        "https://api.elevenlabs.io/v1/text-to-speech/" + voice_id + "/stream?output_format=pcm_16000";

    // Map Reader speed (0..15, default 5) loosely to ElevenLabs [0.75 .. 1.2].
    const int spd = AudiobookPrefsSpeed();
    const double el_speed = std::clamp(0.85 + static_cast<double>(spd - 3) * 0.05, 0.75, 1.2);

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> body(cJSON_CreateObject(), cJSON_Delete);
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> vs(cJSON_CreateObject(), cJSON_Delete);
    if (!body || !vs) {
        SetSessionError("request allocation failed", generation);
        return false;
    }
    cJSON_AddStringToObject(body.get(), "text", text.c_str());
    cJSON_AddStringToObject(body.get(), "model_id", cfg.model.c_str());
    cJSON_AddNumberToObject(vs.get(), "stability", 0.5);
    cJSON_AddNumberToObject(vs.get(), "similarity_boost", 0.75);
    cJSON_AddNumberToObject(vs.get(), "speed", el_speed);
    cJSON_AddItemToObject(body.get(), "voice_settings", vs.release());
    std::unique_ptr<char, decltype(&cJSON_free)> req_json(cJSON_PrintUnformatted(body.get()), cJSON_free);
    if (!req_json) {
        SetSessionError("request allocation failed", generation);
        return false;
    }

    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("xi-api-key", cfg.api_key);
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept", "application/octet-stream");
    http->SetContent(std::string(req_json.get()));
    if (!http->Open("POST", url)) {
        SetSessionError("tts connect failed", generation, http->GetLastError());
        return false;
    }
    const int status = http->GetStatusCode();
    if (status < 200 || status >= 300) {
        http->Close();
        SetSessionError("tts rejected", generation, status);
        return false;
    }

    uint8_t raw[kPcmChunkSamples * 2];
    bool has_carry = false;
    uint8_t carry = 0;
    std::vector<int16_t> pcm;
    pcm.reserve(kPcmChunkSamples + 1);
    bool got_audio = false;

    while (wanted()) {
        const int n = http->Read(reinterpret_cast<char*>(raw), sizeof(raw));
        if (n == 0) {
            break;
        }
        if (n < 0) {
            http->Close();
            SetSessionError("transport error", generation, http->GetLastError());
            return false;
        }
        pcm.clear();
        size_t i = 0;
        if (has_carry && n > 0) {
            const uint16_t s = static_cast<uint16_t>(carry) | (static_cast<uint16_t>(raw[0]) << 8);
            pcm.push_back(static_cast<int16_t>(s));
            has_carry = false;
            i = 1;
        }
        for (; i + 1 < static_cast<size_t>(n); i += 2) {
            const uint16_t s = static_cast<uint16_t>(raw[i]) | (static_cast<uint16_t>(raw[i + 1]) << 8);
            pcm.push_back(static_cast<int16_t>(s));
        }
        if (i < static_cast<size_t>(n)) {
            carry = raw[i];
            has_carry = true;
        }
        if (!pcm.empty()) {
            got_audio = true;
            if (!AudioRuntime::GetInstance().WriteLocalPlayback(&s_tts_owner_token, pcm)) {
                http->Close();
                if (wanted()) {
                    SetSessionError("audio playback failed", generation);
                }
                return false;
            }
        }
    }
    http->Close();
    if (!wanted()) {
        return false;
    }
    if (!got_audio) {
        SetSessionError("empty synthesis audio", generation);
        return false;
    }
    return true;
}

bool PlayGeminiSegment(const TtsConfig& cfg, const std::string& text, const std::function<bool()>& wanted,
                       uint32_t generation) {
    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(0) : nullptr;
    if (!http) {
        SetSessionError("http create failed", generation);
        return false;
    }

    const std::string voice_id = ResolveVoiceId(cfg);
    const std::string url = "https://generativelanguage.googleapis.com/v1beta/models/" + cfg.model +
                            ":generateContent?key=" + cfg.api_key;

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    auto* contents = cJSON_AddArrayToObject(root.get(), "contents");
    auto* item = cJSON_CreateObject();
    auto* parts = cJSON_AddArrayToObject(item, "parts");
    auto* part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "text", text.c_str());
    cJSON_AddItemToArray(parts, part);
    cJSON_AddItemToArray(contents, item);

    auto* gen = cJSON_AddObjectToObject(root.get(), "generationConfig");
    auto* mods = cJSON_AddArrayToObject(gen, "responseModalities");
    cJSON_AddItemToArray(mods, cJSON_CreateString("AUDIO"));
    auto* sc = cJSON_AddObjectToObject(gen, "speechConfig");
    auto* vc = cJSON_AddObjectToObject(sc, "voiceConfig");
    auto* pvc = cJSON_AddObjectToObject(vc, "prebuiltVoiceConfig");
    cJSON_AddStringToObject(pvc, "voiceName", voice_id.c_str());

    std::unique_ptr<char, decltype(&cJSON_free)> req_json(cJSON_PrintUnformatted(root.get()), cJSON_free);
    if (!req_json) {
        SetSessionError("request allocation failed", generation);
        return false;
    }

    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("Content-Type", "application/json");
    http->SetContent(std::string(req_json.get()));
    if (!http->Open("POST", url)) {
        SetSessionError("tts connect failed", generation, http->GetLastError());
        return false;
    }
    const int status = http->GetStatusCode();
    if (status < 200 || status >= 300) {
        http->Close();
        SetSessionError("tts rejected", generation, status);
        return false;
    }

    std::string body;
    char buf[4096];
    while (wanted()) {
        const int n = http->Read(buf, sizeof(buf));
        if (n == 0) {
            break;
        }
        if (n < 0 || body.size() + static_cast<size_t>(n) > kMaxGeminiResponseBytes) {
            http->Close();
            SetSessionError(n < 0 ? "transport error" : "audio too large", generation);
            return false;
        }
        body.append(buf, static_cast<size_t>(n));
    }
    http->Close();
    if (!wanted()) {
        return false;
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> resp(cJSON_ParseWithLength(body.data(), body.size()), cJSON_Delete);
    const cJSON* candidates = cJSON_GetObjectItemCaseSensitive(resp.get(), "candidates");
    const cJSON* c0 = cJSON_IsArray(candidates) ? cJSON_GetArrayItem(candidates, 0) : nullptr;
    const cJSON* content = cJSON_GetObjectItemCaseSensitive(c0, "content");
    const cJSON* rparts = cJSON_GetObjectItemCaseSensitive(content, "parts");
    const cJSON* p0 = cJSON_IsArray(rparts) ? cJSON_GetArrayItem(rparts, 0) : nullptr;
    const cJSON* inline_data = cJSON_GetObjectItemCaseSensitive(p0, "inlineData");
    const cJSON* b64 = cJSON_GetObjectItemCaseSensitive(inline_data, "data");
    if (!cJSON_IsString(b64) || !b64->valuestring || b64->valuestring[0] == '\0') {
        SetSessionError("empty synthesis audio", generation);
        return false;
    }

    const size_t b64_len = std::strlen(b64->valuestring);
    const size_t max_dec = (b64_len * 3) / 4 + 4;
    uint8_t* decoded = static_cast<uint8_t*>(heap_caps_malloc(max_dec, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!decoded) {
        SetSessionError("audio buffer allocation failed", generation);
        return false;
    }
    size_t out_len = 0;
    const int rc = mbedtls_base64_decode(decoded, max_dec, &out_len,
                                         reinterpret_cast<const unsigned char*>(b64->valuestring), b64_len);
    if (rc != 0 || out_len < 2) {
        heap_caps_free(decoded);
        SetSessionError("invalid audio packet", generation, rc);
        return false;
    }

    // Gemini TTS returns 24 kHz mono s16le PCM; resample cleanly to 16 kHz (3:2) while writing chunks.
    const size_t src_samples = out_len / 2;
    const int16_t* src = reinterpret_cast<const int16_t*>(decoded);
    const size_t dst_samples = (src_samples * kOutputSampleRate) / 24000;
    std::vector<int16_t> chunk;
    chunk.reserve(kPcmChunkSamples);
    bool ok = true;
    for (size_t di = 0; di < dst_samples && wanted(); ++di) {
        const double pos = static_cast<double>(di) * 1.5;
        const size_t i0 = static_cast<size_t>(pos);
        const size_t i1 = std::min(i0 + 1, src_samples - 1);
        const double frac = pos - static_cast<double>(i0);
        const double s = static_cast<double>(src[i0]) * (1.0 - frac) + static_cast<double>(src[i1]) * frac;
        chunk.push_back(static_cast<int16_t>(std::clamp(s, -32768.0, 32767.0)));
        if (chunk.size() >= kPcmChunkSamples || di + 1 == dst_samples) {
            if (!AudioRuntime::GetInstance().WriteLocalPlayback(&s_tts_owner_token, chunk)) {
                ok = false;
                break;
            }
            chunk.clear();
        }
    }
    heap_caps_free(decoded);
    if (!ok && wanted()) {
        SetSessionError("audio playback failed", generation);
    }
    return ok && wanted();
}

void RunSession(uint32_t generation, const std::function<std::string()>& get_page_text,
                const std::function<bool()>& request_next_page, const std::function<bool()>& wait_page_ready,
                const std::function<bool()>& wanted) {
    PowerNeedHold hold(PowerNeed::AudioSession);
    const TtsConfig cfg = TtsConfig_Load();
    if (cfg.provider == TtsProvider::None || cfg.api_key.empty()) {
        SetSessionError("missing tts.json api_key", generation);
        return;
    }
    if (!Board::GetInstance().EnsureNetworkReady()) {
        SetSessionError("network not ready", generation);
        return;
    }
    if (!wanted()) {
        return;
    }
    if (!AcquireTtsPlayback(wanted)) {
        if (wanted()) {
            SetSessionError("audio unavailable", generation);
        }
        return;
    }
    struct ReleaseAudio {
        ~ReleaseAudio() { AudioRuntime::GetInstance().ReleaseLocalPlayback(&s_tts_owner_token); }
    } release_audio;

    PowerNeedHold playback_power(PowerNeed::LocalPlayback);
    ESP_LOGI(TAG, "operation=listen result=started provider=%s", TtsConfig_ProviderName(cfg.provider));
    while (wanted()) {
        SetSessionState(AudiobookSessionState::Playing, generation);
        const std::string page_text = get_page_text();
        const auto segments = SplitSentences(page_text);
        size_t resume_offset = 0;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (s_preserve_cursor && s_cursor_page == page_text) {
                resume_offset = s_cursor_offset;
            }
            s_cursor_page = page_text;
            s_preserve_cursor = false;
        }
        s_cursor_offset_live.store(resume_offset);
        for (const auto& segment : segments) {
            if (!wanted()) {
                return;
            }
            if (segment.offset < resume_offset) {
                continue;
            }
            s_cursor_offset_live.store(segment.offset);
            const bool seg_ok = (cfg.provider == TtsProvider::ElevenLabs)
                                    ? StreamElevenLabsSegment(cfg, segment.text, wanted, generation)
                                    : PlayGeminiSegment(cfg, segment.text, wanted, generation);
            if (!seg_ok) {
                return;
            }
        }
        if (!wanted()) {
            return;
        }
        SetSessionState(AudiobookSessionState::TurningPage, generation);
        if (!request_next_page() || !wait_page_ready()) {
            return;
        }
    }
}

}  // namespace

std::string AudiobookCollectPageText(const Page* page) {
    if (!page) {
        return {};
    }
    std::string text;
    for (const auto& item : page->items) {
        if (item.kind == ContentKind::kText) {
            text.append(item.text);
        }
    }
    const auto begin = text.find_first_not_of(" \t\r\n");
    return begin == std::string::npos ? std::string() : text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

bool AudiobookSessionIsActive() {
    const auto state = s_state.load();
    return state != AudiobookSessionState::Idle && state != AudiobookSessionState::Error;
}

AudiobookSessionState AudiobookSessionGetState() {
    return s_state.load();
}

const char* AudiobookSessionLastError() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_last_error;
}

bool AudiobookSessionWantsResume() {
    return s_state.load() == AudiobookSessionState::TurningPage;
}

bool AudiobookSessionSettled() {
    return s_jobs.load() == 0;
}

void AudiobookSessionPreservePosition() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_preserve_cursor) {
        s_cursor_offset = s_cursor_offset_live.load();
    }
    s_preserve_cursor = true;
}

void AudiobookSessionForgetPosition() {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_preserve_cursor = false;
    s_cursor_offset = 0;
    s_cursor_offset_live.store(0);
    s_cursor_page.clear();
}

void AudiobookSessionStop() {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_generation.fetch_add(1);
    s_state.store(AudiobookSessionState::Idle);
}

bool AudiobookSessionStart(std::function<std::string()> get_page_text, std::function<bool()> request_next_page,
                           std::function<bool()> wait_page_ready, std::function<bool()> still_wanted) try {
    if (!AudiobookSessionSettled() || !AudiobookPrefsEnabled()) {
        return false;
    }
    const uint32_t generation = s_generation.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_last_error = "";
    }
    s_state.store(AudiobookSessionState::Connecting);
    auto wanted = [generation, still_wanted]() { return generation == s_generation.load() && still_wanted(); };
    s_jobs.fetch_add(1);
    struct PendingSession {
        bool submitted = false;
        ~PendingSession() {
            if (!submitted) {
                s_jobs.fetch_sub(1);
            }
        }
    } pending;
    if (!TaskExecutor::Schedule(
            [generation, get_page_text = std::move(get_page_text), request_next_page = std::move(request_next_page),
             wait_page_ready = std::move(wait_page_ready), wanted]() {
                try {
                    if (wanted()) {
                        RunSession(generation, get_page_text, request_next_page, wait_page_ready, wanted);
                    }
                } catch (...) {
                    SetSessionError("session exception", generation);
                }
                {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    if (generation == s_generation.load() && s_state.load() != AudiobookSessionState::Error) {
                        s_state.store(AudiobookSessionState::Idle);
                    }
                }
                ESP_LOGI(TAG, "operation=listen result=finished");
                s_jobs.fetch_sub(1);
            },
            TaskDomain::NetworkIo)) {
        SetSessionError("schedule failed", generation);
        return false;
    }
    pending.submitted = true;
    return true;
} catch (const std::bad_alloc&) {
    SetSessionError("session allocation failed", s_generation.load());
    return false;
}
