#include "ui/apps/audio/audio_library.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <cJSON.h>
#include <esp_log.h>
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_file_commit.h"
#include "infra/storage/sd_paths.h"

namespace {

constexpr const char* TAG = "AudioLib";
constexpr int kMaxRedirects = 5;
constexpr size_t kMaxFeedBytes = 256 * 1024;
constexpr size_t kMaxEpisodeBytes = 80 * 1024 * 1024;

bool EnsureDir(const std::string& path) {
    if (mkdir(path.c_str(), 0755) == 0) {
        return true;
    }
    struct stat st{};
    return errno == EEXIST && stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool EndsWithIgnoreCase(const std::string& s, const char* suffix) {
    const size_t sl = std::strlen(suffix);
    if (s.size() < sl) {
        return false;
    }
    for (size_t i = 0; i < sl; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[s.size() - sl + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

std::string StripExtension(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    return (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
}

std::string SanitizeSlug(const std::string& raw) {
    std::string out;
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ' || c == '.') {
            out.push_back('_');
        }
        if (out.size() >= 36) {
            break;
        }
    }
    return out.empty() ? "show" : out;
}

std::string ProgressPath() {
    return std::string(SD_APP_ROOT) + "/podcasts/progress.json";
}

std::unique_ptr<cJSON, decltype(&cJSON_Delete)> LoadProgressJson() {
    SdAccessTransaction tx;
    if (!tx) {
        return {nullptr, cJSON_Delete};
    }
    FILE* f = fopen(ProgressPath().c_str(), "rb");
    if (!f) {
        return {cJSON_CreateObject(), cJSON_Delete};
    }
    std::string body;
    char buf[512];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && body.size() < 64 * 1024) {
        body.append(buf, n);
    }
    fclose(f);
    cJSON* root = cJSON_Parse(body.c_str());
    return {root && cJSON_IsObject(root) ? root : cJSON_CreateObject(), cJSON_Delete};
}

void SaveProgressJson(cJSON* root) {
    if (!root) {
        return;
    }
    SdAccessTransaction tx;
    if (!tx) {
        return;
    }
    EnsureDir(std::string(SD_APP_ROOT) + "/podcasts");
    char* printed = cJSON_PrintUnformatted(root);
    if (!printed) {
        return;
    }
    const std::string path = ProgressPath();
    const std::string tmp = path + ".part";
    FILE* f = fopen(tmp.c_str(), "wb");
    bool ok = false;
    if (f) {
        const size_t len = std::strlen(printed);
        ok = fwrite(printed, 1, len, f) == len && fflush(f) == 0 && fsync(fileno(f)) == 0;
        if (fclose(f) != 0) {
            ok = false;
        }
    }
    cJSON_free(printed);
    if (ok) {
        SdCommitFile(tmp, path, true);
    } else {
        unlink(tmp.c_str());
    }
}

std::string ExtractXmlTag(const std::string& xml, size_t start, size_t end, const char* tag) {
    const std::string open = std::string("<") + tag;
    const std::string close = std::string("</") + tag + ">";
    size_t p = xml.find(open, start);
    if (p == std::string::npos || p >= end) {
        return {};
    }
    size_t gt = xml.find('>', p + open.size());
    if (gt == std::string::npos || gt >= end) {
        return {};
    }
    size_t q = xml.find(close, gt + 1);
    if (q == std::string::npos || q > end) {
        return {};
    }
    std::string val = xml.substr(gt + 1, q - (gt + 1));
    // Strip CDATA wrapper if present.
    const std::string cdata_s = "<![CDATA[";
    const std::string cdata_e = "]]>";
    if (val.rfind(cdata_s, 0) == 0) {
        const size_t ce = val.rfind(cdata_e);
        if (ce != std::string::npos) {
            val = val.substr(cdata_s.size(), ce - cdata_s.size());
        }
    }
    return val;
}

std::string ExtractAttr(const std::string& xml, size_t start, size_t end, const char* tag, const char* attr) {
    const std::string open = std::string("<") + tag;
    size_t p = xml.find(open, start);
    if (p == std::string::npos || p >= end) {
        return {};
    }
    size_t gt = xml.find('>', p);
    if (gt == std::string::npos || gt > end) {
        return {};
    }
    const std::string key = std::string(attr) + "=\"";
    size_t ap = xml.find(key, p);
    if (ap == std::string::npos || ap >= gt) {
        return {};
    }
    ap += key.size();
    size_t eq = xml.find('"', ap);
    if (eq == std::string::npos || eq > gt) {
        return {};
    }
    return xml.substr(ap, eq - ap);
}

std::unique_ptr<Http> OpenWithRedirects(const std::string& initial_url, std::string& out_error, int timeout_ms) {
    if (!Board::GetInstance().EnsureNetworkReady()) {
        out_error = "Wi-Fi not ready";
        return nullptr;
    }
    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        out_error = "Network unavailable";
        return nullptr;
    }
    std::string url = initial_url;
    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        auto http = network->CreateHttp(0);
        if (!http) {
            out_error = "HTTP init failed";
            return nullptr;
        }
        http->SetTimeout(timeout_ms);
        http->SetHeader("User-Agent", "Metalio-EInk/1.0");
        if (!http->Open("GET", url)) {
            out_error = "Connect failed";
            return nullptr;
        }
        const int code = http->GetStatusCode();
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            const std::string loc = http->GetResponseHeader("Location");
            http->Close();
            if (loc.empty()) {
                out_error = "Bad redirect";
                return nullptr;
            }
            url = loc;
            continue;
        }
        if (code < 200 || code >= 300) {
            http->Close();
            out_error = "HTTP " + std::to_string(code);
            return nullptr;
        }
        return http;
    }
    out_error = "Too many redirects";
    return nullptr;
}

void ScanMp3Dir(const std::string& abs_dir, const std::string& rel_dir, std::vector<AudioTrack>& out_tracks) {
    DIR* dir = opendir(abs_dir.c_str());
    if (!dir) {
        return;
    }
    struct dirent* ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        const std::string name = ent->d_name;
        if (name.empty() || name[0] == '.' || !EndsWithIgnoreCase(name, ".mp3")) {
            continue;
        }
        const std::string abs_file = abs_dir + "/" + name;
        struct stat st{};
        if (stat(abs_file.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        AudioTrack t;
        t.title = StripExtension(name);
        t.rel_path = rel_dir + "/" + name;
        t.size_bytes = static_cast<uint32_t>(st.st_size);
        t.downloaded = true;
        // Rough duration estimate for 64 kbps mono audiobook MP3 (~8 KB/s)
        t.duration_sec = t.size_bytes / 8000u;
        out_tracks.push_back(std::move(t));
    }
    closedir(dir);
    std::sort(out_tracks.begin(), out_tracks.end(),
              [](const AudioTrack& a, const AudioTrack& b) { return a.title < b.title; });
}

}  // namespace

std::vector<AudioItem> AudioLib_Scan(AudioMediaKind kind) {
    std::vector<AudioItem> items;
    SdAccessTransaction tx;
    if (!tx) {
        return items;
    }
    const std::string folder = (kind == AudioMediaKind::Audiobook) ? "audiobooks" : "podcasts";
    const std::string root_abs = std::string(SD_APP_ROOT) + "/" + folder;
    EnsureDir(root_abs);
    auto prog = LoadProgressJson();

    DIR* dir = opendir(root_abs.c_str());
    if (dir) {
        struct dirent* ent = nullptr;
        std::vector<AudioTrack> loose;
        while ((ent = readdir(dir)) != nullptr) {
            const std::string name = ent->d_name;
            if (name.empty() || name[0] == '.') {
                continue;
            }
            const std::string full = root_abs + "/" + name;
            struct stat st{};
            if (stat(full.c_str(), &st) != 0) {
                continue;
            }
            if (S_ISDIR(st.st_mode)) {
                AudioItem item;
                item.id = folder + "/" + name;
                item.title = name;
                item.author = (kind == AudioMediaKind::Audiobook) ? "Audiobook" : "Podcast";
                item.kind = kind;
                ScanMp3Dir(full, folder + "/" + name, item.tracks);
                if (const auto* entry = cJSON_GetObjectItemCaseSensitive(prog.get(), item.id.c_str())) {
                    if (const auto* last = cJSON_GetObjectItemCaseSensitive(entry, "last"); cJSON_IsNumber(last)) {
                        item.last_track = std::max(0, last->valueint);
                    }
                    if (const auto* done = cJSON_GetObjectItemCaseSensitive(entry, "done"); cJSON_IsArray(done)) {
                        for (auto& t : item.tracks) {
                            const cJSON* d = nullptr;
                            cJSON_ArrayForEach(d, done) {
                                if (cJSON_IsString(d) && d->valuestring && t.title == d->valuestring) {
                                    t.finished = true;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (!item.tracks.empty()) {
                    items.push_back(std::move(item));
                }
            } else if (S_ISREG(st.st_mode) && EndsWithIgnoreCase(name, ".mp3")) {
                AudioTrack t;
                t.title = StripExtension(name);
                t.rel_path = folder + "/" + name;
                t.size_bytes = static_cast<uint32_t>(st.st_size);
                t.downloaded = true;
                t.duration_sec = t.size_bytes / 8000u;
                loose.push_back(std::move(t));
            }
        }
        closedir(dir);
        if (!loose.empty()) {
            std::sort(loose.begin(), loose.end(),
                      [](const AudioTrack& a, const AudioTrack& b) { return a.title < b.title; });
            AudioItem misc;
            misc.id = folder + "/_root";
            misc.title = (kind == AudioMediaKind::Audiobook) ? "Audiobooks" : "Downloads";
            misc.author = "Local MP3";
            misc.kind = kind;
            misc.tracks = std::move(loose);
            items.push_back(std::move(misc));
        }
    }

    // For Podcasts, also append any subscribed RSS URLs not yet downloaded locally.
    if (kind == AudioMediaKind::Podcast) {
        const auto urls = AudioLib_ReadFeedUrls();
        for (size_t i = 0; i < urls.size(); ++i) {
            AudioItem feed;
            feed.id = "rss/" + std::to_string(i);
            const size_t slash = urls[i].find("://");
            std::string host = slash == std::string::npos ? urls[i] : urls[i].substr(slash + 3);
            const size_t path_pos = host.find('/');
            if (path_pos != std::string::npos) {
                host.resize(path_pos);
            }
            feed.title = host;
            feed.author = urls[i];
            feed.kind = AudioMediaKind::Podcast;
            items.push_back(std::move(feed));
        }
    }

    std::sort(items.begin(), items.end(), [](const AudioItem& a, const AudioItem& b) { return a.title < b.title; });
    return items;
}

void AudioLib_MarkFinished(const std::string& item_id, const std::string& track_title, bool finished) {
    auto root = LoadProgressJson();
    if (!root) {
        return;
    }
    cJSON* entry = cJSON_GetObjectItemCaseSensitive(root.get(), item_id.c_str());
    if (!entry) {
        entry = cJSON_AddObjectToObject(root.get(), item_id.c_str());
    }
    cJSON* done = cJSON_GetObjectItemCaseSensitive(entry, "done");
    if (!done || !cJSON_IsArray(done)) {
        done = cJSON_AddArrayToObject(entry, "done");
    }
    int found_idx = -1;
    for (int i = 0; i < cJSON_GetArraySize(done); ++i) {
        const auto* d = cJSON_GetArrayItem(done, i);
        if (cJSON_IsString(d) && d->valuestring && track_title == d->valuestring) {
            found_idx = i;
            break;
        }
    }
    if (finished && found_idx < 0) {
        cJSON_AddItemToArray(done, cJSON_CreateString(track_title.c_str()));
    } else if (!finished && found_idx >= 0) {
        cJSON_DeleteItemFromArray(done, found_idx);
    }
    SaveProgressJson(root.get());
}

void AudioLib_SaveLastTrack(const std::string& item_id, int track_index) {
    auto root = LoadProgressJson();
    if (!root) {
        return;
    }
    cJSON* entry = cJSON_GetObjectItemCaseSensitive(root.get(), item_id.c_str());
    if (!entry) {
        entry = cJSON_AddObjectToObject(root.get(), item_id.c_str());
    }
    cJSON_DeleteItemFromObjectCaseSensitive(entry, "last");
    cJSON_AddNumberToObject(entry, "last", track_index);
    SaveProgressJson(root.get());
}

std::vector<std::string> AudioLib_ReadFeedUrls() {
    std::vector<std::string> out;
    SdAccessTransaction tx;
    if (!tx) {
        return out;
    }
    const std::string path = std::string(SD_APP_ROOT) + "/podcasts/feeds.txt";
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        return out;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
            s.pop_back();
        }
        if (s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0) {
            out.push_back(std::move(s));
        }
    }
    fclose(f);
    return out;
}

bool AudioLib_FetchPodcastFeed(const std::string& feed_url, const std::string& show_slug, std::string& out_title,
                               std::vector<AudioTrack>& out_episodes, std::string& out_error) {
    out_episodes.clear();
    auto http = OpenWithRedirects(feed_url, out_error, 20000);
    if (!http) {
        return false;
    }
    std::string xml;
    char buf[4096];
    for (;;) {
        const int n = http->Read(buf, sizeof(buf));
        if (n == 0) {
            break;
        }
        if (n < 0 || xml.size() + static_cast<size_t>(n) > kMaxFeedBytes) {
            http->Close();
            if (n < 0) {
                out_error = "Feed read failed";
                return false;
            }
            break;  // Parse newest episodes already fetched.
        }
        xml.append(buf, static_cast<size_t>(n));
    }
    http->Close();

    const size_t first_item = xml.find("<item");
    out_title = ExtractXmlTag(xml, 0, first_item == std::string::npos ? xml.size() : first_item, "title");
    if (out_title.empty()) {
        out_title = show_slug;
    }

    size_t pos = first_item;
    int count = 0;
    while (pos != std::string::npos && count < 25) {
        const size_t end = xml.find("</item>", pos);
        if (end == std::string::npos) {
            break;
        }
        const std::string title = ExtractXmlTag(xml, pos, end, "title");
        const std::string enc_url = ExtractAttr(xml, pos, end, "enclosure", "url");
        if (!enc_url.empty()) {
            AudioTrack ep;
            ep.title = title.empty() ? ("Episode " + std::to_string(count + 1)) : title;
            ep.remote_url = enc_url;
            const std::string rel = "podcasts/" + SanitizeSlug(show_slug) + "/" + SanitizeSlug(ep.title) + ".mp3";
            const std::string abs = std::string(SD_APP_ROOT) + "/" + rel;
            struct stat st{};
            {
                SdAccessTransaction tx;
                if (tx && stat(abs.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                    ep.downloaded = true;
                    ep.rel_path = rel;
                    ep.size_bytes = static_cast<uint32_t>(st.st_size);
                }
            }
            out_episodes.push_back(std::move(ep));
            ++count;
        }
        pos = xml.find("<item", end + 7);
    }
    if (out_episodes.empty()) {
        out_error = "No episodes found";
        return false;
    }
    return true;
}

bool AudioLib_DownloadEpisode(const std::string& show_slug, const AudioTrack& ep, std::string& out_rel_path,
                              std::string& out_error) {
    if (ep.remote_url.empty()) {
        out_error = "Missing URL";
        return false;
    }
    auto http = OpenWithRedirects(ep.remote_url, out_error, 60000);
    if (!http) {
        return false;
    }
    const std::string dir_rel = "podcasts/" + SanitizeSlug(show_slug);
    const std::string file_rel = dir_rel + "/" + SanitizeSlug(ep.title) + ".mp3";
    const std::string dir_abs = std::string(SD_APP_ROOT) + "/" + dir_rel;
    const std::string file_abs = std::string(SD_APP_ROOT) + "/" + file_rel;
    const std::string tmp_abs = file_abs + ".part";

    SdAccessTransaction tx;
    if (!tx) {
        http->Close();
        out_error = "SD unavailable";
        return false;
    }
    EnsureDir(std::string(SD_APP_ROOT) + "/podcasts");
    EnsureDir(dir_abs);

    FILE* f = fopen(tmp_abs.c_str(), "wb");
    if (!f) {
        http->Close();
        out_error = "Open failed";
        return false;
    }
    char buf[4096];
    size_t total = 0;
    bool ok = true;
    for (;;) {
        const int n = http->Read(buf, sizeof(buf));
        if (n == 0) {
            break;
        }
        if (n < 0 || total + static_cast<size_t>(n) > kMaxEpisodeBytes ||
            fwrite(buf, 1, static_cast<size_t>(n), f) != static_cast<size_t>(n)) {
            ok = false;
            out_error = "Download failed";
            break;
        }
        total += static_cast<size_t>(n);
    }
    http->Close();
    ok = ok && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) {
        ok = false;
    }
    if (!ok || total == 0) {
        unlink(tmp_abs.c_str());
        if (out_error.empty()) {
            out_error = "Empty file";
        }
        return false;
    }
    if (SdCommitFile(tmp_abs, file_abs, true) != SdCommitResult::Ok) {
        unlink(tmp_abs.c_str());
        out_error = "Commit failed";
        return false;
    }
    out_rel_path = file_rel;
    ESP_LOGI(TAG, "downloaded podcast %s (%u bytes)", file_rel.c_str(), static_cast<unsigned>(total));
    return true;
}
