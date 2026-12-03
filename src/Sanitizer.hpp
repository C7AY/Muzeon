#pragma once
#include "Types.hpp"
#include <string>
#include <vector>

namespace muzeon {

class Sanitizer {
public:
    static SanitizeResult cleanFilename(
        const std::string& rawFilename,
        const std::vector<std::string>& customRules = {},
        bool stripBitrateTags = true,
        bool normalizeUnderscores = true
    );

    static SanitizeResult cleanText(
        const std::string& rawText,
        const std::vector<std::string>& customRules = {},
        bool stripBitrateTags = true
    );

    static std::string makeSafePathComponent(const std::string& name);
};

} // namespace muzeon
