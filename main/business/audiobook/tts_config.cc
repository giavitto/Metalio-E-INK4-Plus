#include "business/audiobook/tts_config.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <cJSON.h>
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"

namespace {

std::string ReadConfigFile(const std::string& path) {
    SdAccessTransaction tx;
    if (!tx) {
        return {};
    }
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        return {};
    }
    std::string body;
    char buf[512];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (body.size() + n > 8192) {
            break;
        }
        body.append(buf, n);
    }
    fclose(f);
    return body;
}

}  // namespace

TtsConfig TtsConfig_Load() {
    TtsConfig cfg{};
    const std::string path = std::string(SD_APP_ROOT) + "/settings/tts.json";
    const std::string body = ReadConfigFile(path);
    if (body.empty()) {
        return cfg;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get())) {
        return cfg;
    }
    const auto* prov = cJSON_GetObjectItemCaseSensitive(root.get(), "provider");
    const auto* key = cJSON_GetObjectItemCaseSensitive(root.get(), "api_key");
    const auto* voice = cJSON_GetObjectItemCaseSensitive(root.get(), "voice_id");
    const auto* model = cJSON_GetObjectItemCaseSensitive(root.get(), "model");

    if (cJSON_IsString(key) && key->valuestring) {
        cfg.api_key = key->valuestring;
    }
    if (cJSON_IsString(voice) && voice->valuestring) {
        cfg.voice_id = voice->valuestring;
    }
    if (cJSON_IsString(model) && model->valuestring) {
        cfg.model = model->valuestring;
    }
    if (cJSON_IsString(prov) && prov->valuestring) {
        if (std::strcmp(prov->valuestring, "elevenlabs") == 0) {
            cfg.provider = TtsProvider::ElevenLabs;
            if (cfg.voice_id.empty()) {
                cfg.voice_id = "21m00Tcm4TlvDq8ikWAM";  // Rachel
            }
            if (cfg.model.empty()) {
                cfg.model = "eleven_turbo_v2_5";
            }
        } else if (std::strcmp(prov->valuestring, "gemini") == 0) {
            cfg.provider = TtsProvider::Gemini;
            if (cfg.voice_id.empty()) {
                cfg.voice_id = "Kore";
            }
            if (cfg.model.empty()) {
                cfg.model = "gemini-2.5-flash-preview-tts";
            }
        }
    }
    return cfg;
}

const char* TtsConfig_ProviderName(TtsProvider provider) {
    switch (provider) {
        case TtsProvider::ElevenLabs:
            return "ElevenLabs";
        case TtsProvider::Gemini:
            return "Gemini TTS";
        default:
            return "Unconfigured";
    }
}
