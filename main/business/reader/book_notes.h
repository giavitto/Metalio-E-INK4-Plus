#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class BookNoteType : uint8_t {
    Voice = 0,
    Text = 1,
};

struct BookNoteEntry {
    std::string id;
    BookNoteType type = BookNoteType::Voice;
    int chapter = 0;
    int page = 0;
    int64_t ts = 0;          // Unix seconds (0 if clock not set)
    uint32_t duration_ms = 0;
    std::string file;        // Relative to SD_APP_ROOT, e.g. "notes/<slug>/ch00-p0012-1798.wav"
    std::string text;        // UTF-8 body for text notes (or transcript when synced)
};

enum class BookNoteRecState : uint8_t {
    Idle = 0,
    Starting,
    Recording,
    Saving,
    Saved,
    Error,
};

struct BookNoteRecSnapshot {
    BookNoteRecState state = BookNoteRecState::Idle;
    uint32_t duration_ms = 0;
    int chapter = 0;
    int page = 0;
    std::string last_error;
    std::string last_saved_id;
};

/** @brief Start recording a 16kHz mono 16-bit PCM WAV voice note for the given book/chapter/page. */
bool BookNotes_StartVoice(const std::string& book_path, int chapter, int page);

/** @brief Request stopping the active voice note (finalizes WAV and appends index.jsonl in background). */
void BookNotes_StopVoice();

/** @brief True while starting, actively recording, or finalizing a voice note. */
bool BookNotes_IsRecording();

/** @brief Poll latest voice recorder state snapshot. */
BookNoteRecSnapshot BookNotes_GetRecSnapshot();

/** @brief Append a text note (UTF-8) to the book's sidecar index.jsonl. */
bool BookNotes_AddText(const std::string& book_path, int chapter, int page, const std::string& text,
                       std::string* out_id = nullptr);

/** @brief Load all notes for a book from SD (newest last). */
std::vector<BookNoteEntry> BookNotes_List(const std::string& book_path);

/** @brief Count notes matching the exact chapter & page (or 0 if unavailable). */
size_t BookNotes_CountForPage(const std::string& book_path, int chapter, int page);

/** @brief Delete a note entry (and its WAV file if voice) from SD. */
bool BookNotes_Delete(const std::string& book_path, const std::string& note_id);

/** @brief Play a saved voice note WAV (relative to SD_APP_ROOT) via BH1098G speaker / BT headset. */
bool BookNotes_PlayVoice(const std::string& relative_wav_path);

/** @brief Stop active voice-note playback if any. */
void BookNotes_StopPlay();

/** @brief True while a voice note is currently playing back. */
bool BookNotes_IsPlaying();
