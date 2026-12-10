#pragma once
#include "Types.hpp"
#include <functional>
#include <string>
#include <vector>

namespace muzeon {

using TrackBatchCallback = std::function<void(std::vector<TrackMetadata>&&, const std::string&, bool)>;
using CancelCheckFn = std::function<bool()>;

class ParserEngine {
public:
    static void searchTracksStreaming(
        const std::string& query,
        SearchMode mode,
        const std::string& formatFilter,
        const std::vector<std::string>& customRules,
        const CancelCheckFn& isCancelled,
        const TrackBatchCallback& onBatch,
        bool english = false
    );

    static std::vector<TrackMetadata> searchTracks(
        const std::string& query,
        SearchMode mode,
        const std::string& formatFilter,
        const std::vector<std::string>& customRules,
        std::string& outStatusInfo,
        bool english = false
    );

    static std::vector<AlbumMetadata> searchAlbums(
        const std::string& query,
        SearchMode mode,
        const std::vector<std::string>& customRules,
        std::string& outStatusInfo,
        bool english = false
    );

    static std::vector<LyricsCandidate> identifyByLyrics(
        const std::string& lyricsSnippet,
        std::string& outError,
        bool english = false
    );

    static std::vector<TrackMetadata> parseMuzritmHtml(
        const std::string& html,
        const std::vector<std::string>& customRules
    );

    static std::vector<TrackMetadata> parseZaycevPageTracks(
        const std::string& pageUrl,
        const std::string& html,
        const std::string& cookie,
        const std::vector<std::string>& customRules
    );

    static std::vector<TrackMetadata> resolveSoundCloudPageTracks(
        const std::string& pageUrl,
        const std::vector<std::string>& customRules,
        std::string& outPageTitle,
        std::string& outError
    );

    static std::string refreshSoundCloudStreamUrl(
        const std::string& trackPageUrl,
        bool allowPreview = false
    );

    static std::vector<TrackMetadata> fetchWaveChart(
        const std::string& region,
        const std::vector<std::string>& customRules,
        std::string& outStatusInfo,
        bool english = false
    );

    static bool resolveFullVersionForTrack(
        TrackMetadata& track,
        const std::vector<std::string>& customRules,
        const CancelCheckFn& isCancelled = nullptr
    );

    static TrackLyricsResult fetchTrackLyrics(
        const std::string& artist,
        const std::string& title,
        int durationSec = 0,
        const CancelCheckFn& isCancelled = nullptr
    );

    static bool translateLyricsLines(
        const std::vector<std::string>& sourceLines,
        const std::string& targetLang,
        std::vector<std::string>& outTranslated,
        const CancelCheckFn& isCancelled = nullptr
    );
};

} // namespace muzeon
