#pragma once
#include <string>
#include <vector>

namespace muzeon {

enum class SearchMode {
    FullTrack = 0,
    Preview = 1
};

enum class EntityMode {
    Tracks = 0,
    Albums = 1
};

struct SanitizeResult {
    std::string original;
    std::string cleaned;
    std::vector<std::string> removedFragments;
};

struct AudioFileTagInfo {
    bool valid = false;
    std::string rawTitle;
    std::string rawArtist;
    std::string rawAlbum;
    std::string rawComment;
    std::string cleanTitle;
    std::string cleanArtist;
    std::string cleanAlbum;
    std::string cleanComment;
    std::vector<std::string> removedTagAds;
    bool tagsHadAds = false;
    bool hasUsableMetadata = false;
    std::string metadataSuggestedFilename;
};

struct TrackMetadata {
    std::string id;
    std::string source;
    std::string sourceLabel;
    std::string sourceUrl;
    std::string title;
    std::string artist;
    std::string album;
    std::string year;
    std::string genre;
    int durationSec = 0;
    std::string format;     // "MP3", "FLAC", "WAV", "OGG", "M4A"
    std::string bitrate;
    bool isFullTrack = true;
    std::string artworkUrl;
    std::string rawFilename;
    std::string cleanFilename;
    std::vector<std::string> removedAds;
    std::string streamUrl;
    std::string httpCookie;
    bool isDownloaded = false;
    bool selected = true;
    int chartRank = 0;        // 1..200 for Wave chart entries
    int waveResolveState = 0; // 0=pending, 1=resolving, 2=resolved, -1=not found
};

struct AlbumMetadata {
    std::string id;
    std::string sourceLabel;
    std::string sourceUrl;
    std::string title;
    std::string artist;
    std::string year;
    std::string genre;
    int trackCount = 0;
    std::string formatsSummary;
    std::string artworkUrl;
    std::vector<TrackMetadata> tracks;
    bool expanded = false;
};

struct LyricsCandidate {
    std::string title;
    std::string artist;
    std::string album;
    std::string year;
    int durationSec = 0;
    std::string confidence;
    std::string note;
    std::string searchQuery;
};

struct LyricLine {
    double timeSec = -1.0; // >= 0 for synced LRC timestamps, < 0 for plain text
    std::string text;
    std::string translatedText;
};

struct TrackLyricsResult {
    bool found = false;
    bool hasTimestamps = false;
    std::string sourceLabel;
    std::string url;
    std::vector<LyricLine> lines;
};

} // namespace muzeon
