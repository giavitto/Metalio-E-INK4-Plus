#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class AudioMediaKind : uint8_t {
    Audiobook = 0,
    Podcast = 1,
};

struct AudioTrack {
    std::string title;
    std::string rel_path;    // Relative to SD_APP_ROOT (for AppAudioPlay)
    std::string remote_url;  // For undownloaded podcast episodes
    uint32_t duration_sec = 0;
    uint32_t size_bytes = 0;
    bool downloaded = false;
    bool finished = false;
};

struct AudioItem {
    std::string id;          // Folder name or feed slug
    std::string title;
    std::string author;      // Author or podcast feed URL
    AudioMediaKind kind = AudioMediaKind::Audiobook;
    int last_track = 0;
    std::vector<AudioTrack> tracks;
};

/** @brief Scan SD metalio/e-ink/audiobooks/ and metalio/e-ink/podcasts/ for local items & feeds. */
std::vector<AudioItem> AudioLib_Scan(AudioMediaKind kind);

/** @brief Load & persist the last-played track index and finished flags. */
void AudioLib_MarkFinished(const std::string& item_id, const std::string& track_title, bool finished);
void AudioLib_SaveLastTrack(const std::string& item_id, int track_index);

/** @brief Fetch RSS podcast feed XML and return episode tracks (follows 301/302/307/308 redirects). */
bool AudioLib_FetchPodcastFeed(const std::string& feed_url, const std::string& show_slug, std::string& out_title,
                               std::vector<AudioTrack>& out_episodes, std::string& out_error);

/** @brief Download a podcast episode MP3 to SD (follows redirects). Returns relative SD path on success. */
bool AudioLib_DownloadEpisode(const std::string& show_slug, const AudioTrack& ep, std::string& out_rel_path,
                              std::string& out_error);

/** @brief Read subscribed RSS feed URLs from SD metalio/e-ink/podcasts/feeds.txt (one URL per line). */
std::vector<std::string> AudioLib_ReadFeedUrls();
