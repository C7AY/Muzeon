#pragma once
#include <atomic>
#include <string>

namespace muzeon {

enum class ConvertTargetFormat {
    MP3 = 0,
    M4A = 1,
    WAV = 2,
    WMA = 3
};

struct ConvertOptions {
    ConvertTargetFormat format = ConvertTargetFormat::MP3;
    int bitrateKbps = 320;
    bool preserveTagsAndCover = true;
};

class AudioConverter {
public:
    static std::string formatName(ConvertTargetFormat fmt);
    static std::string formatExtension(ConvertTargetFormat fmt);

    static bool convertFile(
        const std::wstring& srcPath,
        const std::wstring& dstPath,
        const ConvertOptions& options,
        const std::atomic<bool>& cancelFlag,
        std::string& outError
    );
};

} // namespace muzeon
