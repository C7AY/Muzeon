#include "Sanitizer.hpp"
#include <algorithm>
#include <cctype>
#include <regex>
#include <unordered_set>

namespace muzeon {

namespace {

std::string trimCopy(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (static_cast<unsigned char>(s[start]) <= 32)) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (static_cast<unsigned char>(s[end - 1]) <= 32)) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string toLowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::string escapeRegex(const std::string& input) {
    static const std::string meta = R"(\.^$|()[]{}*+?)";
    std::string out;
    out.reserve(input.size() * 2);
    for (char c : input) {
        if (meta.find(c) != std::string::npos) {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out;
}

} // namespace

SanitizeResult Sanitizer::cleanFilename(
    const std::string& rawFilename,
    const std::vector<std::string>& customRules,
    bool stripBitrateTags,
    bool normalizeUnderscores
) {
    SanitizeResult res;
    res.original = trimCopy(rawFilename);
    if (res.original.empty()) {
        return res;
    }

    // Separate audio extension
    std::string stem = res.original;
    std::string ext;
    const size_t dotPos = res.original.find_last_of('.');
    if (dotPos != std::string::npos && dotPos > 0) {
        const std::string candidateExt = toLowerAscii(res.original.substr(dotPos));
        if (candidateExt == ".mp3" || candidateExt == ".flac" || candidateExt == ".wav" ||
            candidateExt == ".ogg" || candidateExt == ".m4a" || candidateExt == ".aac" ||
            candidateExt == ".opus") {
            stem = res.original.substr(0, dotPos);
            ext = candidateExt;
        }
    }

    std::string working = stem;
    std::unordered_set<std::string> seen;

    auto stripPattern = [&](const std::regex& re) {
        std::string out;
        out.reserve(working.size());
        std::sregex_iterator it(working.begin(), working.end(), re);
        std::sregex_iterator end;
        size_t lastPos = 0;

        for (; it != end; ++it) {
            const auto& m = *it;
            out.append(working, lastPos, static_cast<size_t>(m.position()) - lastPos);
            out.push_back(' ');
            const std::string matched = trimCopy(m.str());
            if (!matched.empty() && seen.insert(matched).second) {
                res.removedFragments.push_back(matched);
            }
            lastPos = static_cast<size_t>(m.position() + m.length());
        }
        out.append(working, lastPos, working.size() - lastPos);
        working = std::move(out);
    };

    // 1. Custom user domains/phrases
    for (const auto& rule : customRules) {
        const std::string cleanedRule = trimCopy(rule);
        if (cleanedRule.empty()) continue;
        const std::string pat =
            R"((?:[\[(]\s*)?(?:https?://)?(?:www\.)?)" + escapeRegex(cleanedRule) +
            R"((?:/[^\s\]\)]+)?(?:\s*[\])])?)";
        stripPattern(std::regex(pat, std::regex_constants::icase));
    }

    // 2. HTTP/HTTPS URLs, www, Telegram, VK links
    static const std::regex urlRegex(
        R"((?:[\[(]\s*)?(?:https?://|www\.)[^\s\]\)]+(?:\s*[\])])?)",
        std::regex_constants::icase
    );
    static const std::regex socialRegex(
        R"((?:[\[(]\s*)?(?:t\.me|telegram\.me|vk\.com|vk\.cc)/[^\s\]\)]+(?:\s*[\])])?)",
        std::regex_constants::icase
    );
    static const std::regex atRegex(
        R"((?:[\[(]\s*)?@[A-Za-z0-9_]{3,}(?:\s*[\])])?)"
    );
    stripPattern(urlRegex);
    stripPattern(socialRegex);
    stripPattern(atRegex);

    // 3. Known promo domains and generic bracketed domains
    static const std::regex bracketDomainRegex(
        R"([\[(]\s*(?:[A-Za-z0-9-]+\.)+(?:ru|com|net|org|fm|me|pro|cc|su|kz|ua|uz|tj|biz|info|io|club|top|online|site|audio|music)(?:/[^\s\]\)]*)?\s*[\])])",
        std::regex_constants::icase
    );
    static const std::regex bareDomainRegex(
        R"(\b(?:zaycev\.net|mp3party\.net|muzofond\.fm|sefon\.pro|hitmos\.me|hitmotop\.com|kissvk\.com|drivemusic\.me|muzonov\.net|zvukoff\.ru|muzmo\.ru|muzmo\.cc|mp3uk\.net|pesni\.cc|pesni\.fm|nmuz\.net|ruspublic\.ru|mp3\.pm|mp3\.tj|zvuch\.com|[A-Za-z0-9-]+\.(?:ru|com|net|org|fm|me|pro|cc|su|tj))\b)",
        std::regex_constants::icase
    );
    stripPattern(bracketDomainRegex);
    stripPattern(bareDomainRegex);

    // 4. Promo words
    static const std::regex promoWordsRegex(
        R"((?:[\[(]\s*)?(?:скачать\s+бесплатно|бесплатно|без\s+регистрации|слушать\s+онлайн|promo\s*track|free\s+download)(?:\s*[\])])?)",
        std::regex_constants::icase
    );
    stripPattern(promoWordsRegex);

    // 5. Optional bitrate tags
    if (stripBitrateTags) {
        static const std::regex bitrateRegex(
            R"((?:[\[(]\s*)?(?:128|192|256|320)\s*kbps(?:\s*[\])])?)",
            std::regex_constants::icase
        );
        stripPattern(bitrateRegex);
    }

    if (normalizeUnderscores) {
        std::replace(working.begin(), working.end(), '_', ' ');
    }

    // Remove empty brackets & collapse whitespace
    working = std::regex_replace(working, std::regex(R"(\[\s*[-–—]*\s*\])"), " ");
    working = std::regex_replace(working, std::regex(R"(\(\s*[-–—]*\s*\))"), " ");
    working = std::regex_replace(working, std::regex(R"(\s{2,})"), " ");
    working = std::regex_replace(working, std::regex(R"(\s*[-–—]{2,}\s*)"), " - ");
    working = trimCopy(working);

    while (!working.empty() && (working.front() == '-' || working.front() == '.')) {
        working.erase(working.begin());
        working = trimCopy(working);
    }
    while (!working.empty() && (working.back() == '-' || working.back() == '.')) {
        working.pop_back();
        working = trimCopy(working);
    }

    working = makeSafePathComponent(working);
    if (working.empty()) {
        working = "audio_track";
    }

    res.cleaned = working + ext;
    return res;
}

SanitizeResult Sanitizer::cleanText(
    const std::string& rawText,
    const std::vector<std::string>& customRules,
    bool stripBitrateTags
) {
    SanitizeResult res;
    res.original = trimCopy(rawText);
    if (res.original.empty()) {
        return res;
    }

    std::string working = res.original;
    std::unordered_set<std::string> seen;

    auto stripPattern = [&](const std::regex& re) {
        std::string out;
        out.reserve(working.size());
        std::sregex_iterator it(working.begin(), working.end(), re);
        std::sregex_iterator end;
        size_t lastPos = 0;

        for (; it != end; ++it) {
            const auto& m = *it;
            out.append(working, lastPos, static_cast<size_t>(m.position()) - lastPos);
            out.push_back(' ');
            const std::string matched = trimCopy(m.str());
            if (!matched.empty() && seen.insert(matched).second) {
                res.removedFragments.push_back(matched);
            }
            lastPos = static_cast<size_t>(m.position() + m.length());
        }
        out.append(working, lastPos, working.size() - lastPos);
        working = std::move(out);
    };

    for (const auto& rule : customRules) {
        const std::string cleanedRule = trimCopy(rule);
        if (cleanedRule.empty()) continue;
        const std::string pat =
            R"((?:[\[(]\s*)?(?:https?://)?(?:www\.)?)" + escapeRegex(cleanedRule) +
            R"((?:/[^\s\]\)]+)?(?:\s*[\])])?)";
        stripPattern(std::regex(pat, std::regex_constants::icase));
    }

    static const std::regex urlRegex(
        R"((?:[\[(]\s*)?(?:https?://|www\.)[^\s\]\)]+(?:\s*[\])])?)",
        std::regex_constants::icase
    );
    static const std::regex socialRegex(
        R"((?:[\[(]\s*)?(?:t\.me|telegram\.me|vk\.com|vk\.cc)/[^\s\]\)]+(?:\s*[\])])?)",
        std::regex_constants::icase
    );
    static const std::regex atRegex(
        R"((?:[\[(]\s*)?@[A-Za-z0-9_]{3,}(?:\s*[\])])?)"
    );
    static const std::regex bracketDomainRegex(
        R"([\[(]\s*(?:[A-Za-z0-9-]+\.)+(?:ru|com|net|org|fm|me|pro|cc|su|kz|ua|uz|tj|biz|info|io|club|top|online|site|audio|music)(?:/[^\s\]\)]*)?\s*[\])])",
        std::regex_constants::icase
    );
    static const std::regex bareDomainRegex(
        R"(\b(?:zaycev\.net|mp3party\.net|muzofond\.fm|sefon\.pro|hitmos\.me|hitmotop\.com|kissvk\.com|drivemusic\.me|muzonov\.net|zvukoff\.ru|muzmo\.ru|muzmo\.cc|mp3uk\.net|pesni\.cc|pesni\.fm|nmuz\.net|ruspublic\.ru|mp3\.pm|mp3\.tj|zvuch\.com|[A-Za-z0-9-]+\.(?:ru|com|net|org|fm|me|pro|cc|su|tj))\b)",
        std::regex_constants::icase
    );
    static const std::regex promoWordsRegex(
        R"((?:[\[(]\s*)?(?:скачать\s+бесплатно|бесплатно|без\s+регистрации|слушать\s+онлайн|promo\s*track|free\s+download)(?:\s*[\])])?)",
        std::regex_constants::icase
    );

    stripPattern(urlRegex);
    stripPattern(socialRegex);
    stripPattern(atRegex);
    stripPattern(bracketDomainRegex);
    stripPattern(bareDomainRegex);
    stripPattern(promoWordsRegex);

    if (stripBitrateTags) {
        static const std::regex bitrateRegex(
            R"((?:[\[(]\s*)?(?:128|192|256|320)\s*kbps(?:\s*[\])])?)",
            std::regex_constants::icase
        );
        stripPattern(bitrateRegex);
    }

    working = std::regex_replace(working, std::regex(R"(\[\s*[-–—|•·:]*\s*\])"), " ");
    working = std::regex_replace(working, std::regex(R"(\(\s*[-–—|•·:]*\s*\))"), " ");
    working = std::regex_replace(working, std::regex(R"(\s{2,})"), " ");
    working = trimCopy(working);

    while (!working.empty() && (working.front() == '-' || working.front() == '|' || working.front() == ':')) {
        working.erase(working.begin());
        working = trimCopy(working);
    }
    while (!working.empty() && (working.back() == '-' || working.back() == '|' || working.back() == ':')) {
        working.pop_back();
        working = trimCopy(working);
    }

    res.cleaned = working;
    return res;
}

std::string Sanitizer::makeSafePathComponent(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (c < 32 || c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            continue;
        }
        out.push_back(static_cast<char>(c));
    }
    return trimCopy(out);
}

} // namespace muzeon
