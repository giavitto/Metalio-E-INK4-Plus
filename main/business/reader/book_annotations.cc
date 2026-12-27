#include "business/reader/book_annotations.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_file_commit.h"
#include "infra/storage/sd_paths.h"

namespace {

constexpr const char* TAG = "BookAnnotations";
std::atomic<uint32_t> s_seq{0};
std::mutex s_mutex;
std::string s_cached_path;
std::vector<BookAnnotationEntry> s_cached_entries;
bool s_cache_valid = false;

bool EnsureDir(const std::string& path) {
    if (mkdir(path.c_str(), 0755) == 0) {
        return true;
    }
    struct stat st{};
    return errno == EEXIST && stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Keep identical slug derivation to book_notes.cc so notes and annotations sit together.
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

std::string AnnotationsPath(const std::string& slug) {
    return BookNotesDir(slug) + "/annotations.jsonl";
}

int64_t CurrentTimestamp() {
    const time_t now = time(nullptr);
    if (now > 1700000000) {
        return static_cast<int64_t>(now);
    }
    return static_cast<int64_t>(esp_timer_get_time() / 1000000);
}

std::string MakeAnnotationId(int chapter, int page, int64_t ts) {
    const uint32_t seq = s_seq.fetch_add(1) + 1;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "a-c%dp%d-%lld-%u", chapter, page, static_cast<long long>(ts),
                  static_cast<unsigned>(seq));
    return buf;
}

bool ParseLine(const char* line, BookAnnotationEntry& out) {
    if (!line || !*line) {
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> obj(cJSON_Parse(line), cJSON_Delete);
    if (!obj || !cJSON_IsObject(obj.get())) {
        return false;
    }
    const auto* id = cJSON_GetObjectItemCaseSensitive(obj.get(), "id");
    const auto* kind = cJSON_GetObjectItemCaseSensitive(obj.get(), "kind");
    if (!cJSON_IsString(id) || !id->valuestring || !cJSON_IsString(kind) || !kind->valuestring) {
        return false;
    }
    out = {};
    out.id = id->valuestring;
    out.kind = std::strcmp(kind->valuestring, "strikeout") == 0 ? BookAnnotationKind::Strikeout
                                                                : BookAnnotationKind::Highlight;
    if (const auto* ch = cJSON_GetObjectItemCaseSensitive(obj.get(), "chapter"); cJSON_IsNumber(ch)) {
        out.chapter = ch->valueint;
    }
    if (const auto* pg = cJSON_GetObjectItemCaseSensitive(obj.get(), "page"); cJSON_IsNumber(pg)) {
        out.page = pg->valueint;
    }
    if (const auto* sch = cJSON_GetObjectItemCaseSensitive(obj.get(), "source_chapter"); cJSON_IsNumber(sch)) {
        out.source_chapter = static_cast<uint32_t>(std::max(0.0, sch->valuedouble));
    }
    if (const auto* sb = cJSON_GetObjectItemCaseSensitive(obj.get(), "source_block"); cJSON_IsNumber(sb)) {
        out.source_block = static_cast<uint32_t>(std::max(0.0, sb->valuedouble));
    }
    if (const auto* b0 = cJSON_GetObjectItemCaseSensitive(obj.get(), "source_begin"); cJSON_IsNumber(b0)) {
        out.source_begin = static_cast<uint32_t>(std::max(0.0, b0->valuedouble));
    }
    if (const auto* b1 = cJSON_GetObjectItemCaseSensitive(obj.get(), "source_end"); cJSON_IsNumber(b1)) {
        out.source_end = static_cast<uint32_t>(std::max(0.0, b1->valuedouble));
    }
    if (const auto* q = cJSON_GetObjectItemCaseSensitive(obj.get(), "quote"); cJSON_IsString(q) && q->valuestring) {
        out.quote = q->valuestring;
    }
    if (const auto* ts = cJSON_GetObjectItemCaseSensitive(obj.get(), "ts"); cJSON_IsNumber(ts)) {
        out.ts = static_cast<int64_t>(ts->valuedouble);
    }
    return true;
}

bool AppendLine(const std::string& slug, const BookAnnotationEntry& entry) {
    if (!EnsureDir(NotesRootDir()) || !EnsureDir(BookNotesDir(slug))) {
        ESP_LOGE(TAG, "operation=append stage=mkdir errno=%d", errno);
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> obj(cJSON_CreateObject(), cJSON_Delete);
    if (!obj) {
        return false;
    }
    cJSON_AddStringToObject(obj.get(), "id", entry.id.c_str());
    cJSON_AddStringToObject(obj.get(), "kind", entry.kind == BookAnnotationKind::Strikeout ? "strikeout" : "highlight");
    cJSON_AddNumberToObject(obj.get(), "chapter", entry.chapter);
    cJSON_AddNumberToObject(obj.get(), "page", entry.page);
    cJSON_AddNumberToObject(obj.get(), "source_chapter", static_cast<double>(entry.source_chapter));
    cJSON_AddNumberToObject(obj.get(), "source_block", static_cast<double>(entry.source_block));
    cJSON_AddNumberToObject(obj.get(), "source_begin", static_cast<double>(entry.source_begin));
    cJSON_AddNumberToObject(obj.get(), "source_end", static_cast<double>(entry.source_end));
    if (!entry.quote.empty()) {
        cJSON_AddStringToObject(obj.get(), "quote", entry.quote.c_str());
    }
    cJSON_AddNumberToObject(obj.get(), "ts", static_cast<double>(entry.ts));
    char* printed = cJSON_PrintUnformatted(obj.get());
    if (!printed) {
        return false;
    }
    const std::string path = AnnotationsPath(slug);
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

void EnsureCacheLoadedLocked(const std::string& book_path) {
    if (s_cache_valid && s_cached_path == book_path) {
        return;
    }
    s_cached_path = book_path;
    s_cached_entries.clear();
    s_cache_valid = true;
    if (book_path.empty()) {
        return;
    }
    SdAccessTransaction tx;
    if (!tx) {
        s_cache_valid = false;
        return;
    }
    const std::string path = AnnotationsPath(MakeBookSlug(book_path));
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        return;
    }
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        BookAnnotationEntry entry;
        if (ParseLine(line, entry)) {
            s_cached_entries.push_back(std::move(entry));
        }
    }
    fclose(f);
}

}  // namespace

bool BookAnnotations_Add(const std::string& book_path, BookAnnotationKind kind, int chapter, int page,
                         uint32_t source_chapter, uint32_t source_block, uint32_t source_begin, uint32_t source_end,
                         const std::string& quote, std::string* out_id) {
    if (book_path.empty()) {
        return false;
    }
    BookAnnotationEntry entry;
    entry.ts = CurrentTimestamp();
    entry.id = MakeAnnotationId(chapter, page, entry.ts);
    entry.kind = kind;
    entry.chapter = chapter;
    entry.page = page;
    entry.source_chapter = source_chapter;
    entry.source_block = source_block;
    entry.source_begin = source_begin;
    entry.source_end = source_end;
    entry.quote = quote.size() > 600 ? quote.substr(0, 600) : quote;
    {
        SdAccessTransaction tx;
        if (!tx) {
            return false;
        }
        if (!AppendLine(MakeBookSlug(book_path), entry)) {
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_cache_valid && s_cached_path == book_path) {
            s_cached_entries.push_back(entry);
        }
    }
    if (out_id) {
        *out_id = entry.id;
    }
    ESP_LOGI(TAG, "saved %s id=%s ch=%d pg=%d blk=%u [%u..%u]",
             kind == BookAnnotationKind::Strikeout ? "strikeout" : "highlight", entry.id.c_str(), chapter, page,
             static_cast<unsigned>(source_block), static_cast<unsigned>(source_begin),
             static_cast<unsigned>(source_end));
    return true;
}

const std::vector<BookAnnotationEntry>& BookAnnotations_List(const std::string& book_path) {
    std::lock_guard<std::mutex> lock(s_mutex);
    EnsureCacheLoadedLocked(book_path);
    return s_cached_entries;
}

bool BookAnnotations_Delete(const std::string& book_path, const std::string& id) {
    if (book_path.empty() || id.empty()) {
        return false;
    }
    SdAccessTransaction tx;
    if (!tx) {
        return false;
    }
    const std::string path = AnnotationsPath(MakeBookSlug(book_path));
    FILE* in = fopen(path.c_str(), "rb");
    if (!in) {
        return false;
    }
    std::vector<std::string> keep;
    bool found = false;
    char line[2048];
    while (fgets(line, sizeof(line), in)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) {
            continue;
        }
        BookAnnotationEntry entry;
        if (ParseLine(line, entry) && entry.id == id) {
            found = true;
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
    std::lock_guard<std::mutex> lock(s_mutex);
    s_cache_valid = false;
    return true;
}

void BookAnnotations_InvalidateCache() {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_cache_valid = false;
    s_cached_entries.clear();
    s_cached_path.clear();
}

uint8_t BookAnnotations_MatchWord(const std::string& book_path, int chapter, uint32_t source_chapter,
                                  uint32_t source_block, uint32_t byte_begin, uint32_t byte_end) {
    if (book_path.empty() || byte_end <= byte_begin) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    EnsureCacheLoadedLocked(book_path);
    uint8_t mask = 0;
    for (const auto& a : s_cached_entries) {
        bool match = false;
        if (source_block != UINT32_MAX && a.source_block != UINT32_MAX) {
            if (a.source_chapter == source_chapter && a.source_block == source_block &&
                byte_end > a.source_begin && byte_begin < a.source_end) {
                match = true;
            }
        } else if (a.chapter == chapter && byte_end > a.source_begin && byte_begin < a.source_end) {
            match = true;
        }
        if (match) {
            mask |= (a.kind == BookAnnotationKind::Strikeout) ? 0x02 : 0x01;
            if (mask == 0x03) {
                break;
            }
        }
    }
    return mask;
}
