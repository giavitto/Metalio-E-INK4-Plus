#pragma once

#include <cstdint>
#include <string>

enum class TtsProvider : uint8_t {
    None = 0,
    ElevenLabs,
    Gemini,
};

struct TtsConfig {
    TtsProvider provider = TtsProvider::None;
    std::string api_key;
    std::string voice_id;
    std::string model;
};

/** @brief Load ElevenLabs / Gemini TTS configuration from SD metalio/e-ink/settings/tts.json. */
TtsConfig TtsConfig_Load();

/** @brief Return human-readable provider label ("ElevenLabs", "Gemini TTS", or "Unconfigured"). */
const char* TtsConfig_ProviderName(TtsProvider provider);
