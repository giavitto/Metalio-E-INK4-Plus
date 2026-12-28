#pragma once

#include <string>

struct KoReaderSyncResult {
    bool ok = false;
    float percentage = 0.0f;  // 0.0 .. 1.0
    std::string document;
    std::string error;
};

/** @brief Push current reading progress (0..1) to KOReader sync server configured in settings/koreader.json. */
KoReaderSyncResult KoReaderSync_Push(const std::string& doc_hash, const std::string& progress_xpath, float percentage);

/** @brief Pull latest reading progress (0..1) from KOReader sync server configured in settings/koreader.json. */
KoReaderSyncResult KoReaderSync_Pull(const std::string& doc_hash);
