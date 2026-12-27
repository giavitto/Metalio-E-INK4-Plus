#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class BookAnnotationKind : uint8_t {
    Highlight = 0,
    Strikeout = 1,
};

struct BookAnnotationEntry {
    std::string id;
    BookAnnotationKind kind = BookAnnotationKind::Highlight;
    int chapter = 0;
    int page = 0;
    uint32_t source_chapter = 0;
    uint32_t source_block = UINT32_MAX;
    uint32_t source_begin = 0;
    uint32_t source_end = 0;
    std::string quote;
    int64_t ts = 0;
};

/** @brief Append a highlight or strikeout annotation to metalio/e-ink/notes/<slug>/annotations.jsonl. */
bool BookAnnotations_Add(const std::string& book_path, BookAnnotationKind kind, int chapter, int page,
                         uint32_t source_chapter, uint32_t source_block, uint32_t source_begin, uint32_t source_end,
                         const std::string& quote, std::string* out_id = nullptr);

/** @brief List all saved annotations for a book (cached in RAM per active book path). */
const std::vector<BookAnnotationEntry>& BookAnnotations_List(const std::string& book_path);

/** @brief Delete an annotation entry by id. */
bool BookAnnotations_Delete(const std::string& book_path, const std::string& id);

/** @brief Invalidate the in-memory cache so the next call re-reads SD. */
void BookAnnotations_InvalidateCache();

/** @brief Return bitmask of annotation kinds covering a word (bit 0 = highlight, bit 1 = strikeout). */
uint8_t BookAnnotations_MatchWord(const std::string& book_path, int chapter, uint32_t source_chapter,
                                  uint32_t source_block, uint32_t byte_begin, uint32_t byte_end);
