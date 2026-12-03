#pragma once
#include "Types.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace muzeon {

class TagWriter {
public:
    static bool embedMetadataAndCover(
        const std::wstring& audioFilePath,
        const TrackMetadata& meta,
        const std::vector<uint8_t>& coverBytes
    );

    static bool downloadAlbumToFolderAndZip(
        const AlbumMetadata& album,
        const std::wstring& outputFolder,
        bool createZipArchive,
        std::string& outStatus,
        bool english = false
    );

    static AudioFileTagInfo readTags(
        const std::wstring& audioFilePath,
        const std::string& extLower,
        const std::vector<std::string>& customRules = {}
    );

    static bool writeCleanedTags(
        const std::wstring& audioFilePath,
        const AudioFileTagInfo& info
    );

    static bool copyMetadataAndCover(
        const std::wstring& srcAudioPath,
        const std::wstring& dstAudioPath
    );
};

} // namespace muzeon
