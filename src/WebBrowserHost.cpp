#include "WebBrowserHost.hpp"
#include "HttpClient.hpp"
#include "ParserEngine.hpp"
#include "Sanitizer.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <future>
#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>
#include <unordered_set>

#ifdef MUZEON_HAS_WEBVIEW2
#include <WebView2.h>
#include <wrl.h>
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
#endif

namespace muzeon {

namespace {

std::string trimCopy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && static_cast<unsigned char>(s[a]) <= 32) ++a;
    size_t b = s.size();
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 32) --b;
    return s.substr(a, b - a);
}

std::string toLowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::string toUpperAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return s;
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string urlDecodeUtf8(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            const int hi = hexVal(input[i + 1]);
            const int lo = hexVal(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

std::string decodeHtmlEntities(std::string s) {
    auto replaceAll = [&](const std::string& from, const std::string& to) {
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, from.size(), to);
            pos += to.size();
        }
    };
    replaceAll("&amp;", "&");
    replaceAll("&quot;", "\"");
    replaceAll("&#34;", "\"");
    replaceAll("&#39;", "'");
    replaceAll("&#x27;", "'");
    replaceAll("&apos;", "'");
    replaceAll("&lt;", "<");
    replaceAll("&gt;", ">");
    replaceAll("&nbsp;", " ");
    replaceAll("&#037;", "%");
    replaceAll("&#8212;", "—");
    replaceAll("&mdash;", "—");
    replaceAll("&ndash;", "-");
    return trimCopy(s);
}

std::string stripHtmlTags(const std::string& s) {
    static const std::regex tagRe(R"(<[^>]+>)");
    const std::string decoded = decodeHtmlEntities(s);
    return trimCopy(decodeHtmlEntities(std::regex_replace(decoded, tagRe, " ")));
}

size_t findAsciiNoCase(const std::string& haystack, const std::string& needleLower, size_t startPos) {
    if (needleLower.empty() || startPos >= haystack.size() || needleLower.size() > haystack.size() - startPos) {
        return std::string::npos;
    }
    const size_t limit = haystack.size() - needleLower.size();
    for (size_t i = startPos; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0; j < needleLower.size(); ++j) {
            const char hc = static_cast<char>(std::tolower(static_cast<unsigned char>(haystack[i + j])));
            if (hc != needleLower[j]) {
                match = false;
                break;
            }
        }
        if (match) return i;
    }
    return std::string::npos;
}

std::vector<std::string> extractScriptBlocksByMarker(const std::string& html, const std::string& tagMarkerLower) {
    std::vector<std::string> blocks;
    size_t pos = 0;
    while (pos < html.size()) {
        const size_t scriptOpen = findAsciiNoCase(html, "<script", pos);
        if (scriptOpen == std::string::npos) break;

        size_t tagEnd = scriptOpen + 7;
        char inQuote = '\0';
        while (tagEnd < html.size()) {
            const char ch = html[tagEnd];
            if (inQuote != '\0') {
                if (ch == inQuote) inQuote = '\0';
            } else {
                if (ch == '"' || ch == '\'') inQuote = ch;
                else if (ch == '>') break;
            }
            ++tagEnd;
        }
        if (tagEnd >= html.size()) break;

        const std::string openTag = html.substr(scriptOpen, tagEnd - scriptOpen + 1);
        const size_t contentStart = tagEnd + 1;
        const size_t scriptClose = findAsciiNoCase(html, "</script", contentStart);
        if (scriptClose == std::string::npos) break;

        if (findAsciiNoCase(openTag, tagMarkerLower, 0) != std::string::npos) {
            blocks.push_back(trimCopy(html.substr(contentStart, scriptClose - contentStart)));
        }
        pos = scriptClose + 8;
    }
    return blocks;
}

std::string resolveUrl(const std::string& raw, const std::string& origin, const std::string& pageUrl) {
    const std::string trimmed = decodeHtmlEntities(trimCopy(raw));
    if (trimmed.empty()) return "";
    if (trimmed.rfind("http://", 0) == 0 || trimmed.rfind("https://", 0) == 0) {
        return trimmed;
    }
    if (trimmed.rfind("//", 0) == 0) {
        return "https:" + trimmed;
    }
    if (!origin.empty() && trimmed[0] == '/') {
        return origin + trimmed;
    }
    if (trimmed.find("://") == std::string::npos) {
        const size_t q = pageUrl.find('?');
        const std::string baseNoQ = (q == std::string::npos) ? pageUrl : pageUrl.substr(0, q);
        const size_t slash = baseNoQ.find_last_of('/');
        if (slash != std::string::npos && slash > baseNoQ.find("://") + 2) {
            return baseNoQ.substr(0, slash + 1) + trimmed;
        }
        if (!origin.empty()) {
            return origin + "/" + trimmed;
        }
    }
    return trimmed;
}

int parseDurationSec(const std::string& raw) {
    const std::string s = trimCopy(raw);
    if (s.empty()) return 0;
    if ((s[0] == 'P' || s[0] == 'p') && (s.find('T') != std::string::npos || s.find('t') != std::string::npos)) {
        static const std::regex isoRe(R"(PT(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?)", std::regex_constants::icase);
        std::smatch m;
        if (std::regex_search(s, m, isoRe)) {
            int sec = 0;
            try {
                if (m[1].matched) sec += std::stoi(m[1].str()) * 3600;
                if (m[2].matched) sec += std::stoi(m[2].str()) * 60;
                if (m[3].matched) sec += std::stoi(m[3].str());
                return sec;
            } catch (...) {
            }
        }
    }
    const size_t colon = s.find(':');
    if (colon != std::string::npos) {
        std::vector<int> parts;
        std::stringstream ss(s);
        std::string item;
        while (std::getline(ss, item, ':')) {
            try {
                parts.push_back(std::stoi(item));
            } catch (...) {
                return 0;
            }
        }
        if (parts.size() == 2) return std::max(0, parts[0] * 60 + parts[1]);
        if (parts.size() == 3) return std::max(0, parts[0] * 3600 + parts[1] * 60 + parts[2]);
        return 0;
    }
    try {
        return std::max(0, static_cast<int>(std::llround(std::stod(s))));
    } catch (...) {
        return 0;
    }
}

std::string jsonStr(const nlohmann::json& obj, const char* key, const std::string& fallback = "") {
    if (!obj.is_object() || !obj.contains(key)) return fallback;
    const auto& v = obj[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number_unsigned()) return std::to_string(v.get<unsigned long long>());
    if (v.is_array() && !v.empty() && v[0].is_string()) return v[0].get<std::string>();
    return fallback;
}

int jsonInt(const nlohmann::json& obj, const char* key, int fallback = 0) {
    if (!obj.is_object() || !obj.contains(key)) return fallback;
    const auto& v = obj[key];
    if (v.is_number()) return static_cast<int>(std::llround(v.get<double>()));
    if (v.is_string()) return parseDurationSec(v.get<std::string>());
    return fallback;
}

bool isValidUtf8Strict(const uint8_t* data, size_t len) {
    size_t i = 0;
    while (i < len) {
        const uint8_t c = data[i];
        if (c < 0x80) {
            ++i;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= len || (data[i + 1] & 0xC0) != 0x80) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= len || (data[i + 1] & 0xC0) != 0x80 || (data[i + 2] & 0xC0) != 0x80) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= len || (data[i + 1] & 0xC0) != 0x80 || (data[i + 2] & 0xC0) != 0x80 || (data[i + 3] & 0xC0) != 0x80) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

std::string decodeCp1251OrLatin1(const uint8_t* data, size_t len) {
    if (len == 0) return "";
    bool hasHigh = false;
    bool looksCyrillic1251 = false;
    for (size_t i = 0; i < len; ++i) {
        if (data[i] >= 0x80) {
            hasHigh = true;
            if (data[i] >= 0xC0 || data[i] == 0xA8 || data[i] == 0xB8) {
                looksCyrillic1251 = true;
            }
        }
    }
    if (!hasHigh) {
        return std::string(reinterpret_cast<const char*>(data), len);
    }
    if (isValidUtf8Strict(data, len)) {
        return std::string(reinterpret_cast<const char*>(data), len);
    }
    const UINT cp = looksCyrillic1251 ? 1251u : 1252u;
    const int wLen = MultiByteToWideChar(cp, 0, reinterpret_cast<const char*>(data), static_cast<int>(len), nullptr, 0);
    if (wLen <= 0) return std::string(reinterpret_cast<const char*>(data), len);
    std::wstring wide(static_cast<size_t>(wLen), L'\0');
    MultiByteToWideChar(cp, 0, reinterpret_cast<const char*>(data), static_cast<int>(len), wide.data(), wLen);
    return HttpClient::wideToUtf8(wide);
}

std::string decodeId3TextPayload(const uint8_t* payload, size_t len) {
    if (!payload || len == 0) return "";
    const uint8_t enc = payload[0];
    const uint8_t* raw = payload + 1;
    size_t rawLen = len - 1;

    if (enc == 0) {
        while (rawLen > 0 && raw[rawLen - 1] == 0) --rawLen;
        return trimCopy(decodeCp1251OrLatin1(raw, rawLen));
    }
    if (enc == 3) {
        while (rawLen > 0 && raw[rawLen - 1] == 0) --rawLen;
        return trimCopy(std::string(reinterpret_cast<const char*>(raw), rawLen));
    }
    if (enc == 1 || enc == 2) {
        while (rawLen >= 2 && raw[rawLen - 1] == 0 && raw[rawLen - 2] == 0) {
            rawLen -= 2;
        }
        if (rawLen < 2) return "";
        bool bigEndian = (enc == 2);
        size_t offset = 0;
        if (enc == 1 && rawLen >= 2) {
            if (raw[0] == 0xFF && raw[1] == 0xFE) {
                bigEndian = false;
                offset = 2;
            } else if (raw[0] == 0xFE && raw[1] == 0xFF) {
                bigEndian = true;
                offset = 2;
            }
        }
        std::wstring ws;
        ws.reserve((rawLen - offset) / 2);
        for (size_t i = offset; i + 1 < rawLen; i += 2) {
            const wchar_t ch = bigEndian
                ? static_cast<wchar_t>((static_cast<uint16_t>(raw[i]) << 8) | raw[i + 1])
                : static_cast<wchar_t>(static_cast<uint16_t>(raw[i]) | (static_cast<uint16_t>(raw[i + 1]) << 8));
            if (ch == 0) break;
            ws.push_back(ch);
        }
        return trimCopy(HttpClient::wideToUtf8(ws));
    }
    return "";
}

struct Id3HeaderTags {
    std::string title;
    std::string artist;
    std::string album;
    std::string year;
    bool foundAny = false;
};

Id3HeaderTags parseId3v2Head(const std::vector<uint8_t>& bytes) {
    Id3HeaderTags out;
    if (bytes.size() < 10) return out;
    if (bytes[0] != 'I' || bytes[1] != 'D' || bytes[2] != '3') return out;

    const uint8_t majorVer = bytes[3];
    if (majorVer < 2 || majorVer > 4) return out;
    const uint8_t flags = bytes[5];
    const uint32_t tagSize =
        ((static_cast<uint32_t>(bytes[6] & 0x7F)) << 21) |
        ((static_cast<uint32_t>(bytes[7] & 0x7F)) << 14) |
        ((static_cast<uint32_t>(bytes[8] & 0x7F)) << 7) |
        (static_cast<uint32_t>(bytes[9] & 0x7F));

    size_t pos = 10;
    const size_t limit = std::min(bytes.size(), static_cast<size_t>(10) + static_cast<size_t>(tagSize));

    if ((flags & 0x40) != 0 && majorVer >= 3 && pos + 4 <= limit) {
        uint32_t extSize = 0;
        if (majorVer == 4) {
            extSize =
                ((static_cast<uint32_t>(bytes[pos] & 0x7F)) << 21) |
                ((static_cast<uint32_t>(bytes[pos + 1] & 0x7F)) << 14) |
                ((static_cast<uint32_t>(bytes[pos + 2] & 0x7F)) << 7) |
                (static_cast<uint32_t>(bytes[pos + 3] & 0x7F));
            pos += extSize;
        } else {
            extSize =
                (static_cast<uint32_t>(bytes[pos]) << 24) |
                (static_cast<uint32_t>(bytes[pos + 1]) << 16) |
                (static_cast<uint32_t>(bytes[pos + 2]) << 8) |
                static_cast<uint32_t>(bytes[pos + 3]);
            pos += 4 + extSize;
        }
    }

    if (majorVer == 2) {
        while (pos + 6 <= limit) {
            if (bytes[pos] == 0) break;
            const std::string fid(reinterpret_cast<const char*>(&bytes[pos]), 3);
            const uint32_t fSize =
                (static_cast<uint32_t>(bytes[pos + 3]) << 16) |
                (static_cast<uint32_t>(bytes[pos + 4]) << 8) |
                static_cast<uint32_t>(bytes[pos + 5]);
            pos += 6;
            if (fSize == 0 || pos + fSize > limit) break;
            const std::string val = decodeId3TextPayload(&bytes[pos], fSize);
            if (fid == "TT2" && out.title.empty()) { out.title = val; out.foundAny = !val.empty(); }
            else if (fid == "TP1" && out.artist.empty()) { out.artist = val; out.foundAny = out.foundAny || !val.empty(); }
            else if (fid == "TAL" && out.album.empty()) { out.album = val; }
            else if (fid == "TYE" && out.year.empty()) { out.year = val; }
            pos += fSize;
        }
        return out;
    }

    while (pos + 10 <= limit) {
        if (bytes[pos] == 0) break;
        const std::string fid(reinterpret_cast<const char*>(&bytes[pos]), 4);
        uint32_t fSize = 0;
        if (majorVer == 4) {
            fSize =
                ((static_cast<uint32_t>(bytes[pos + 4] & 0x7F)) << 21) |
                ((static_cast<uint32_t>(bytes[pos + 5] & 0x7F)) << 14) |
                ((static_cast<uint32_t>(bytes[pos + 6] & 0x7F)) << 7) |
                (static_cast<uint32_t>(bytes[pos + 7] & 0x7F));
        } else {
            fSize =
                (static_cast<uint32_t>(bytes[pos + 4]) << 24) |
                (static_cast<uint32_t>(bytes[pos + 5]) << 16) |
                (static_cast<uint32_t>(bytes[pos + 6]) << 8) |
                static_cast<uint32_t>(bytes[pos + 7]);
        }
        pos += 10;
        if (fSize == 0 || pos + fSize > limit) break;

        if (fid == "TIT2" && out.title.empty()) {
            out.title = decodeId3TextPayload(&bytes[pos], fSize);
            if (!out.title.empty()) out.foundAny = true;
        } else if (fid == "TPE1" && out.artist.empty()) {
            out.artist = decodeId3TextPayload(&bytes[pos], fSize);
            if (!out.artist.empty()) out.foundAny = true;
        } else if (fid == "TALB" && out.album.empty()) {
            out.album = decodeId3TextPayload(&bytes[pos], fSize);
        } else if ((fid == "TYER" || fid == "TDRC") && out.year.empty()) {
            const std::string yr = decodeId3TextPayload(&bytes[pos], fSize);
            out.year = yr.size() >= 4 ? yr.substr(0, 4) : yr;
        }
        pos += fSize;
    }
    return out;
}

bool needsMetadataEnrichment(const TrackMetadata& t, const std::string& pageTitle) {
    if (t.artist.empty() || t.artist == "Web Audio" || t.artist == "Web Source" || t.artist == pageTitle) {
        return true;
    }
    const std::string lowerTitle = toLowerAscii(t.title);
    if (lowerTitle.find(".mp3") != std::string::npos ||
        lowerTitle.find(".flac") != std::string::npos ||
        lowerTitle.find(".ogg") != std::string::npos ||
        lowerTitle.find("audio_track") != std::string::npos) {
        return true;
    }
    return false;
}

std::string extractFirstCapture(const std::string& text, const std::regex& re) {
    std::smatch m;
    if (std::regex_search(text, m, re) && m.size() > 1) {
        return stripHtmlTags(m[1].str());
    }
    return "";
}

void splitArtistTitleIfPresent(const std::string& combined, std::string& outArtist, std::string& outTitle) {
    const size_t emDash = combined.find(" — ");
    const size_t enDash = combined.find(" – ");
    const size_t hyphen = combined.find(" - ");
    size_t splitPos = std::string::npos;
    size_t sepLen = 0;
    if (emDash != std::string::npos) { splitPos = emDash; sepLen = std::string(" — ").size(); }
    else if (enDash != std::string::npos) { splitPos = enDash; sepLen = std::string(" – ").size(); }
    else if (hyphen != std::string::npos) { splitPos = hyphen; sepLen = 3; }

    if (splitPos != std::string::npos && splitPos > 0) {
        outArtist = trimCopy(combined.substr(0, splitPos));
        outTitle = trimCopy(combined.substr(splitPos + sepLen));
    }
}

void finalizeTrackMetadata(
    TrackMetadata& t,
    const std::string& fullUrl,
    const std::string& rawFilename,
    const std::vector<std::string>& customRules,
    const std::string& fallbackArtist,
    const std::string& fallbackCover
) {
    t.id = "html-" + std::to_string(std::hash<std::string>{}(fullUrl));
    t.source = "web";
    if (t.sourceLabel.empty()) t.sourceLabel = "Парсер по ссылке";
    t.streamUrl = fullUrl;
    t.rawFilename = rawFilename;
    t.isFullTrack = true;

    t.artist = Sanitizer::cleanText(t.artist, customRules).cleaned;
    t.title = Sanitizer::cleanText(t.title, customRules).cleaned;
    t.album = Sanitizer::cleanText(t.album, customRules).cleaned;

    if (t.artist.empty()) {
        std::string parsedArtist, parsedTitle;
        if (!t.title.empty()) {
            splitArtistTitleIfPresent(t.title, parsedArtist, parsedTitle);
            if (!parsedArtist.empty() && !parsedTitle.empty()) {
                t.artist = parsedArtist;
                t.title = parsedTitle;
            }
        }
    }

    if (t.artist.empty()) {
        t.artist = fallbackArtist.empty() ? "Web Audio" : fallbackArtist;
    }

    const size_t qPos = fullUrl.find('?');
    const std::string noQuery = (qPos == std::string::npos) ? fullUrl : fullUrl.substr(0, qPos);
    const size_t dot = noQuery.find_last_of('.');
    std::string extLower = ".mp3";
    if (dot != std::string::npos && noQuery.size() - dot <= 6) {
        extLower = toLowerAscii(noQuery.substr(dot));
        t.format = toUpperAscii(noQuery.substr(dot + 1));
    } else {
        t.format = "MP3";
    }

    std::string candidateBase;
    if (!t.title.empty() && !t.artist.empty() && t.artist != "Web Audio" && t.artist != fallbackArtist) {
        candidateBase = t.artist + " - " + t.title + extLower;
    } else if (!t.title.empty() && toLowerAscii(t.title).find(extLower) == std::string::npos) {
        candidateBase = t.title + extLower;
    } else {
        candidateBase = rawFilename;
    }

    const auto san = Sanitizer::cleanFilename(candidateBase, customRules);
    t.cleanFilename = san.cleaned;
    t.removedAds = san.removedFragments;

    if (t.title.empty()) {
        const size_t cleanDot = t.cleanFilename.find_last_of('.');
        t.title = (cleanDot == std::string::npos) ? t.cleanFilename : t.cleanFilename.substr(0, cleanDot);
    }
    if (t.artworkUrl.empty()) {
        t.artworkUrl = fallbackCover;
    }
    if (t.year.empty()) {
        t.year = "—";
    }
}

} // namespace

struct WebBrowserHost::Impl {
    HWND parent = nullptr;
    RECT bounds{};
    bool visible = false;
    AudioDetectedCallback callback;
    std::string currentUrl;
#ifdef MUZEON_HAS_WEBVIEW2
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> webview;
#endif
};

WebBrowserHost::~WebBrowserHost() {
    delete impl_;
}

bool WebBrowserHost::hasNativeWebView() const {
#ifdef MUZEON_HAS_WEBVIEW2
    return impl_ && impl_->webview != nullptr;
#else
    return false;
#endif
}

void WebBrowserHost::initialize(HWND parentHwnd, const RECT& bounds, AudioDetectedCallback onAudioFound) {
    if (!impl_) impl_ = new Impl();
    impl_->parent = parentHwnd;
    impl_->bounds = bounds;
    impl_->callback = std::move(onAudioFound);

#ifdef MUZEON_HAS_WEBVIEW2
    CreateCoreWebView2EnvironmentWithOptions(
        nullptr,
        nullptr,
        nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(result) || !env) return result;
                env->CreateCoreWebView2Controller(
                    impl_->parent,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [this](HRESULT ctrlRes, ICoreWebView2Controller* controller) -> HRESULT {
                            if (FAILED(ctrlRes) || !controller) return ctrlRes;
                            impl_->controller = controller;
                            impl_->controller->get_CoreWebView2(&impl_->webview);
                            impl_->controller->put_Bounds(impl_->bounds);
                            impl_->controller->put_IsVisible(impl_->visible ? TRUE : FALSE);

                            EventRegistrationToken token{};
                            impl_->webview->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                            impl_->webview->add_WebResourceResponseReceived(
                                Callback<ICoreWebView2WebResourceResponseReceivedEventHandler>(
                                    [this](ICoreWebView2*, ICoreWebView2WebResourceResponseReceivedEventArgs* args) -> HRESULT {
                                        ComPtr<ICoreWebView2WebResourceRequest> req;
                                        if (SUCCEEDED(args->get_Request(&req)) && req) {
                                            LPWSTR rawUri = nullptr;
                                            if (SUCCEEDED(req->get_Uri(&rawUri)) && rawUri) {
                                                std::string uri = HttpClient::wideToUtf8(rawUri);
                                                CoTaskMemFree(rawUri);
                                                if (uri.find(".mp3") != std::string::npos ||
                                                    uri.find(".flac") != std::string::npos ||
                                                    uri.find(".wav") != std::string::npos ||
                                                    uri.find(".ogg") != std::string::npos) {
                                                    if (impl_->callback) impl_->callback(uri, uri);
                                                }
                                            }
                                        }
                                        return S_OK;
                                    }
                                ).Get(),
                                &token
                            );

                            impl_->webview->Navigate(L"https://archive.org/details/audio");
                            return S_OK;
                        }
                    ).Get()
                );
                return S_OK;
            }
        ).Get()
    );
#endif
}

void WebBrowserHost::setBounds(const RECT& bounds) {
    if (!impl_) return;
    impl_->bounds = bounds;
#ifdef MUZEON_HAS_WEBVIEW2
    if (impl_->controller) {
        impl_->controller->put_Bounds(bounds);
    }
#endif
}

void WebBrowserHost::setVisible(bool visible) {
    if (!impl_) return;
    impl_->visible = visible;
#ifdef MUZEON_HAS_WEBVIEW2
    if (impl_->controller) {
        impl_->controller->put_IsVisible(visible ? TRUE : FALSE);
    }
#endif
}

void WebBrowserHost::navigate(const std::string& url) {
    if (!impl_) return;
    impl_->currentUrl = url;
#ifdef MUZEON_HAS_WEBVIEW2
    if (impl_->webview) {
        impl_->webview->Navigate(HttpClient::utf8ToWide(url).c_str());
    }
#endif
}

void WebBrowserHost::goBack() {
#ifdef MUZEON_HAS_WEBVIEW2
    if (impl_ && impl_->webview) impl_->webview->GoBack();
#endif
}

void WebBrowserHost::goForward() {
#ifdef MUZEON_HAS_WEBVIEW2
    if (impl_ && impl_->webview) impl_->webview->GoForward();
#endif
}

void WebBrowserHost::reload() {
#ifdef MUZEON_HAS_WEBVIEW2
    if (impl_ && impl_->webview) impl_->webview->Reload();
#endif
}

void WebBrowserHost::scanPageForAudio() {
#ifdef MUZEON_HAS_WEBVIEW2
    if (impl_ && impl_->webview) {
        impl_->webview->ExecuteScript(
            L"Array.from(document.querySelectorAll('audio,source,a[href]')).map(e => e.src || e.href).filter(u => /\\.(mp3|flac|wav|ogg)/i.test(u))",
            nullptr
        );
    }
#endif
}

std::vector<TrackMetadata> WebBrowserHost::parsePageAudioLinks(
    const std::string& pageUrl,
    const std::vector<std::string>& customRules,
    std::string& outPageTitle,
    std::string& outError
) {
    std::vector<TrackMetadata> results;
    std::unordered_set<std::string> seenUrls;

    // 0. SoundCloud track / playlist / user resolver
    {
        const std::string lowerPageUrl = toLowerAscii(pageUrl);
        if (lowerPageUrl.find("soundcloud.com/") != std::string::npos ||
            lowerPageUrl.find("snd.sc/") != std::string::npos) {
            auto scTracks = ParserEngine::resolveSoundCloudPageTracks(pageUrl, customRules, outPageTitle, outError);
            if (!scTracks.empty() || !outError.empty()) {
                return scTracks;
            }
        }
    }

    // 1. Archive.org Item Metadata API
    {
        static const std::regex archiveDetailsRe(R"(archive\.org/details/([^/?#]+))", std::regex_constants::icase);
        std::smatch archMatch;
        if (std::regex_search(pageUrl, archMatch, archiveDetailsRe) && archMatch.size() > 1) {
            const std::string itemId = archMatch[1].str();
            const HttpResponse metaRes = HttpClient::get("https://archive.org/metadata/" + HttpClient::urlEncode(itemId), 12000);
            if (metaRes.ok()) {
                try {
                    const auto j = nlohmann::json::parse(metaRes.text());
                    if (j.is_object() && j.contains("files") && j["files"].is_array()) {
                        std::string itemTitle = itemId;
                        std::string itemCreator;
                        std::string itemYear = "—";
                        std::string itemGenre;
                        if (j.contains("metadata") && j["metadata"].is_object()) {
                            const auto& md = j["metadata"];
                            itemTitle = Sanitizer::cleanText(jsonStr(md, "title", itemId), customRules).cleaned;
                            itemCreator = Sanitizer::cleanText(jsonStr(md, "creator"), customRules).cleaned;
                            itemYear = jsonStr(md, "year");
                            if (itemYear.empty()) itemYear = jsonStr(md, "date");
                            if (itemYear.size() > 4) itemYear = itemYear.substr(0, 4);
                            itemGenre = jsonStr(md, "genre");
                        }
                        outPageTitle = itemTitle;
                        const std::string coverUrl = "https://archive.org/services/img/" + HttpClient::urlEncode(itemId);

                        for (const auto& f : j["files"]) {
                            if (!f.is_object()) continue;
                            const std::string fname = jsonStr(f, "name");
                            if (fname.empty()) continue;
                            const std::string lowerName = toLowerAscii(fname);
                            const bool isAudio =
                                (lowerName.size() > 4 && lowerName.rfind(".mp3") == lowerName.size() - 4) ||
                                (lowerName.size() > 5 && lowerName.rfind(".flac") == lowerName.size() - 5) ||
                                (lowerName.size() > 4 && lowerName.rfind(".ogg") == lowerName.size() - 4) ||
                                (lowerName.size() > 4 && lowerName.rfind(".wav") == lowerName.size() - 4) ||
                                (lowerName.size() > 4 && lowerName.rfind(".m4a") == lowerName.size() - 4);
                            if (!isAudio) continue;

                            const std::string fullUrl =
                                "https://archive.org/download/" + HttpClient::urlEncode(itemId) + "/" + HttpClient::urlEncodePath(fname);
                            if (!seenUrls.insert(fullUrl).second) continue;

                            TrackMetadata t;
                            t.sourceLabel = "Archive.org";
                            t.sourceUrl = pageUrl;
                            t.title = jsonStr(f, "title");
                            t.artist = jsonStr(f, "artist");
                            if (t.artist.empty()) t.artist = jsonStr(f, "creator", itemCreator);
                            t.album = jsonStr(f, "album", itemTitle);
                            t.year = itemYear;
                            t.genre = itemGenre;
                            t.durationSec = parseDurationSec(jsonStr(f, "length"));
                            t.bitrate = jsonStr(f, "bitrate");

                            const size_t slash = fname.find_last_of('/');
                            const std::string rawName = (slash == std::string::npos) ? fname : fname.substr(slash + 1);
                            finalizeTrackMetadata(t, fullUrl, rawName, customRules, itemCreator, coverUrl);
                            results.push_back(std::move(t));
                            if (results.size() >= 200) break;
                        }
                        if (!results.empty()) {
                            return results;
                        }
                    }
                } catch (...) {
                }
            }
        }
    }

    const HttpResponse res = HttpClient::get(pageUrl, 12000);
    if (!res.ok()) {
        outError = res.error.empty()
            ? ("HTTP " + std::to_string(res.statusCode))
            : res.error;
        return results;
    }

    const std::string html = res.text();
    {
        const size_t tOpen = findAsciiNoCase(html, "<title", 0);
        if (tOpen != std::string::npos) {
            const size_t tGt = html.find('>', tOpen);
            const size_t tClose = (tGt != std::string::npos) ? findAsciiNoCase(html, "</title", tGt + 1) : std::string::npos;
            if (tGt != std::string::npos && tClose != std::string::npos && tClose > tGt + 1) {
                outPageTitle = Sanitizer::cleanText(stripHtmlTags(html.substr(tGt + 1, tClose - tGt - 1)), customRules).cleaned;
            }
        }
    }
    if (outPageTitle.empty()) {
        outPageTitle = pageUrl;
    }

    std::string ogTitle = extractFirstCapture(html, std::regex(R"(<meta[^>]+property=["']og:title["'][^>]+content=["']([^"']+)["'])", std::regex_constants::icase));
    if (ogTitle.empty()) {
        ogTitle = extractFirstCapture(html, std::regex(R"(<meta[^>]+content=["']([^"']+)["'][^>]+property=["']og:title["'])", std::regex_constants::icase));
    }
    std::string ogArtist = extractFirstCapture(html, std::regex(R"(<meta[^>]+(?:property=["']music:musician["']|name=["']author["'])[^>]+content=["']([^"']+)["'])", std::regex_constants::icase));
    std::string ogImage = extractFirstCapture(html, std::regex(R"(<meta[^>]+property=["']og:image["'][^>]+content=["']([^"']+)["'])", std::regex_constants::icase));

    std::string origin;
    const size_t schemeEnd = pageUrl.find("://");
    if (schemeEnd != std::string::npos) {
        const size_t hostEnd = pageUrl.find('/', schemeEnd + 3);
        origin = (hostEnd == std::string::npos) ? pageUrl : pageUrl.substr(0, hostEnd);
    }
    if (!ogImage.empty()) {
        ogImage = resolveUrl(ogImage, origin, pageUrl);
    }

    const std::string pageArtistFallback = !ogArtist.empty()
        ? Sanitizer::cleanText(ogArtist, customRules).cleaned
        : ((outPageTitle != pageUrl) ? outPageTitle : "Web Audio");

    constexpr size_t kMaxParsedTracks = 200;

    // 1b. muzritm.top structured catalog parser
    if (findAsciiNoCase(pageUrl, "muzritm.top", 0) != std::string::npos ||
        (html.find("nl-row") != std::string::npos && findAsciiNoCase(html, "muzritm.top/dl/", 0) != std::string::npos)) {
        auto muzTracks = ParserEngine::parseMuzritmHtml(html, customRules);
        for (auto& t : muzTracks) {
            if (!t.streamUrl.empty() && seenUrls.insert(t.streamUrl).second) {
                results.push_back(std::move(t));
                if (results.size() >= kMaxParsedTracks) break;
            }
        }
        if (!results.empty()) {
            return results;
        }
    }

    // 1c. zaycev.net structured catalog & track page parser
    if (findAsciiNoCase(pageUrl, "zaycev.net", 0) != std::string::npos ||
        html.find("musicset-track") != std::string::npos) {
        auto zTracks = ParserEngine::parseZaycevPageTracks(pageUrl, html, res.setCookie, customRules);
        for (auto& t : zTracks) {
            if (!t.streamUrl.empty() && seenUrls.insert(t.streamUrl).second) {
                results.push_back(std::move(t));
                if (results.size() >= kMaxParsedTracks) break;
            }
        }
        if (!results.empty()) {
            return results;
        }
    }

    // 2. Parse <script class="data-song" type="text/plain"> JSON blocks
    {
        const auto dataSongBlocks = extractScriptBlocksByMarker(html, "data-song");
        for (const std::string& rawJson : dataSongBlocks) {
            if (rawJson.empty()) continue;
            try {
                const auto j = nlohmann::json::parse(rawJson);
                if (!j.is_object()) continue;
                std::string rawUrl = jsonStr(j, "url");
                if (rawUrl.empty()) rawUrl = jsonStr(j, "URL");
                if (rawUrl.empty()) rawUrl = jsonStr(j, "src");
                const std::string fullUrl = resolveUrl(rawUrl, origin, pageUrl);
                if (fullUrl.empty() || !seenUrls.insert(fullUrl).second) continue;

                TrackMetadata t;
                t.sourceLabel = "Парсер по ссылке";
                t.sourceUrl = pageUrl;

                t.title = stripHtmlTags(jsonStr(j, "name"));
                if (t.title.empty()) t.title = stripHtmlTags(jsonStr(j, "Name"));
                if (t.title.empty()) t.title = stripHtmlTags(jsonStr(j, "title"));

                t.artist = stripHtmlTags(jsonStr(j, "author"));
                if (t.artist.empty()) t.artist = stripHtmlTags(jsonStr(j, "Author"));
                if (t.artist.empty() && j.contains("artist")) {
                    if (j["artist"].is_object()) t.artist = stripHtmlTags(jsonStr(j["artist"], "name"));
                    else if (j["artist"].is_string()) t.artist = stripHtmlTags(j["artist"].get<std::string>());
                }

                t.album = stripHtmlTags(jsonStr(j, "album"));
                if (t.album.empty()) t.album = stripHtmlTags(jsonStr(j, "Album"));
                if (t.album.empty()) {
                    std::string rawAlb = stripHtmlTags(jsonStr(j, "albumUrlTextHtml"));
                    if (!rawAlb.empty()) {
                        std::replace(rawAlb.begin(), rawAlb.end(), '_', ' ');
                        const size_t firstDash = rawAlb.find('-');
                        const size_t lastDash = rawAlb.find_last_of('-');
                        if (firstDash != std::string::npos && lastDash != std::string::npos && lastDash > firstDash) {
                            const std::string mid = trimCopy(rawAlb.substr(firstDash + 1, lastDash - firstDash - 1));
                            if (!mid.empty()) t.album = mid;
                        }
                    }
                }

                t.durationSec = jsonInt(j, "durationInSeconds");
                if (t.durationSec <= 0) t.durationSec = jsonInt(j, "Duration");
                if (t.durationSec <= 0) t.durationSec = jsonInt(j, "duration");
                if (t.durationSec <= 0) t.durationSec = parseDurationSec(jsonStr(j, "durationStr"));

                t.artworkUrl = resolveUrl(jsonStr(j, "albumCoverURL"), origin, pageUrl);
                if (t.artworkUrl.empty()) t.artworkUrl = resolveUrl(jsonStr(j, "filedAlbumCoverURL"), origin, pageUrl);
                if (t.artworkUrl.empty()) t.artworkUrl = resolveUrl(jsonStr(j, "Cover"), origin, pageUrl);
                if (t.artworkUrl.empty()) t.artworkUrl = resolveUrl(jsonStr(j, "cover"), origin, pageUrl);

                const size_t qPos = fullUrl.find('?');
                const std::string noQuery = (qPos == std::string::npos) ? fullUrl : fullUrl.substr(0, qPos);
                const size_t slash = noQuery.find_last_of('/');
                const std::string rawName = urlDecodeUtf8(slash != std::string::npos ? noQuery.substr(slash + 1) : "track.mp3");
                finalizeTrackMetadata(t, fullUrl, rawName, customRules, pageArtistFallback, ogImage);
                results.push_back(std::move(t));
                if (results.size() >= kMaxParsedTracks) break;
            } catch (...) {
            }
        }
    }

    // 3. Parse data-musmeta='{...}' blocks
    if (results.size() < kMaxParsedTracks) {
        size_t pos = 0;
        while ((pos = findAsciiNoCase(html, "data-musmeta", pos)) != std::string::npos) {
            size_t eq = pos + 12;
            while (eq < html.size() && static_cast<unsigned char>(html[eq]) <= 32) ++eq;
            if (eq >= html.size() || html[eq] != '=') {
                pos += 12;
                continue;
            }
            size_t qStart = eq + 1;
            while (qStart < html.size() && static_cast<unsigned char>(html[qStart]) <= 32) ++qStart;
            if (qStart >= html.size() || (html[qStart] != '\'' && html[qStart] != '"')) {
                pos = qStart;
                continue;
            }
            const char quoteCh = html[qStart];
            const size_t valStart = qStart + 1;
            const size_t valEnd = html.find(quoteCh, valStart);
            if (valEnd == std::string::npos) break;

            const std::string rawAttr = html.substr(valStart, valEnd - valStart);
            pos = valEnd + 1;

            try {
                const std::string decoded = decodeHtmlEntities(rawAttr);
                const auto j = nlohmann::json::parse(decoded);
                if (!j.is_object()) continue;
                std::string rawUrl = jsonStr(j, "url");
                if (rawUrl.empty()) rawUrl = jsonStr(j, "src");
                const std::string fullUrl = resolveUrl(rawUrl, origin, pageUrl);
                if (fullUrl.empty() || !seenUrls.insert(fullUrl).second) continue;

                TrackMetadata t;
                t.sourceLabel = "Парсер по ссылке";
                t.sourceUrl = pageUrl;
                t.artist = stripHtmlTags(jsonStr(j, "artist"));
                t.title = stripHtmlTags(jsonStr(j, "title"));
                t.album = stripHtmlTags(jsonStr(j, "album"));
                t.artworkUrl = resolveUrl(jsonStr(j, "img"), origin, pageUrl);
                t.durationSec = jsonInt(j, "duration");

                if (t.durationSec <= 0) {
                    const size_t winEnd = std::min(html.size(), valEnd + 700);
                    const std::string after = html.substr(valEnd, winEnd - valEnd);
                    const std::string durStr = extractFirstCapture(after, std::regex(R"((\d{1,2}:\d{2}))"));
                    t.durationSec = parseDurationSec(durStr);
                }

                const size_t qPos = fullUrl.find('?');
                const std::string noQuery = (qPos == std::string::npos) ? fullUrl : fullUrl.substr(0, qPos);
                const size_t slash = noQuery.find_last_of('/');
                const std::string rawName = urlDecodeUtf8(slash != std::string::npos ? noQuery.substr(slash + 1) : "track.mp3");
                finalizeTrackMetadata(t, fullUrl, rawName, customRules, pageArtistFallback, ogImage);
                results.push_back(std::move(t));
                if (results.size() >= kMaxParsedTracks) break;
            } catch (...) {
            }
        }
    }

    // 4. Parse JSON-LD MusicRecording / AudioObject blocks
    if (results.size() < kMaxParsedTracks) {
        const auto ldBlocks = extractScriptBlocksByMarker(html, "application/ld+json");
        auto inspectLdNode = [&](auto& self, const nlohmann::json& node, const std::string& parentArtist, const std::string& parentAlbum) -> void {
            if (results.size() >= kMaxParsedTracks) return;
            if (node.is_array()) {
                for (const auto& el : node) self(self, el, parentArtist, parentAlbum);
                return;
            }
            if (!node.is_object()) return;

            std::string curArtist = parentArtist;
            if (node.contains("byArtist")) {
                if (node["byArtist"].is_object()) curArtist = jsonStr(node["byArtist"], "name", curArtist);
                else if (node["byArtist"].is_string()) curArtist = node["byArtist"].get<std::string>();
            }
            std::string curAlbum = parentAlbum;
            if (node.contains("inAlbum") && node["inAlbum"].is_object()) {
                curAlbum = jsonStr(node["inAlbum"], "name", curAlbum);
            }

            std::string audioUrl = jsonStr(node, "contentUrl");
            if (audioUrl.empty()) audioUrl = jsonStr(node, "audio");
            const std::string lowerAudio = toLowerAscii(audioUrl);
            if (!audioUrl.empty() &&
                (lowerAudio.find(".mp3") != std::string::npos ||
                 lowerAudio.find(".flac") != std::string::npos ||
                 lowerAudio.find(".ogg") != std::string::npos ||
                 lowerAudio.find(".wav") != std::string::npos ||
                 lowerAudio.find(".m4a") != std::string::npos)) {
                const std::string fullUrl = resolveUrl(audioUrl, origin, pageUrl);
                if (!fullUrl.empty() && seenUrls.insert(fullUrl).second) {
                    TrackMetadata t;
                    t.sourceLabel = "Парсер по ссылке";
                    t.sourceUrl = pageUrl;
                    t.title = jsonStr(node, "name");
                    t.artist = curArtist;
                    t.album = curAlbum;
                    t.durationSec = parseDurationSec(jsonStr(node, "duration"));
                    t.artworkUrl = resolveUrl(jsonStr(node, "image"), origin, pageUrl);
                    const size_t qPos = fullUrl.find('?');
                    const std::string noQuery = (qPos == std::string::npos) ? fullUrl : fullUrl.substr(0, qPos);
                    const size_t slash = noQuery.find_last_of('/');
                    const std::string rawName = urlDecodeUtf8(slash != std::string::npos ? noQuery.substr(slash + 1) : "track.mp3");
                    finalizeTrackMetadata(t, fullUrl, rawName, customRules, pageArtistFallback, ogImage);
                    results.push_back(std::move(t));
                }
            }

            if (node.contains("track")) self(self, node["track"], curArtist, jsonStr(node, "name", curAlbum));
            if (node.contains("@graph")) self(self, node["@graph"], curArtist, curAlbum);
        };

        for (const std::string& rawLd : ldBlocks) {
            if (rawLd.empty()) continue;
            try {
                const auto j = nlohmann::json::parse(rawLd);
                inspectLdNode(inspectLdNode, j, "", "");
            } catch (...) {
            }
        }
    }

    // 5. Generic HTML links & audio attributes
    if (results.size() < kMaxParsedTracks) {
        static const std::regex linkRe(
            R"((?:href|src|data-url|data-js-url|data-sound-url|data-src|data-mp3)\s*=\s*["']([^"']+\.(?:mp3|flac|wav|ogg|m4a)(?:\?[^"']*)?)["'])",
            std::regex_constants::icase
        );

        std::sregex_iterator it(html.begin(), html.end(), linkRe);
        std::sregex_iterator end;
        for (; it != end; ++it) {
            const std::string fullUrl = resolveUrl((*it)[1].str(), origin, pageUrl);
            if (fullUrl.empty() || !seenUrls.insert(fullUrl).second) continue;

            const size_t qPos = fullUrl.find('?');
            const std::string noQuery = (qPos == std::string::npos) ? fullUrl : fullUrl.substr(0, qPos);
            const size_t slash = noQuery.find_last_of('/');
            const std::string rawName = urlDecodeUtf8(slash != std::string::npos ? noQuery.substr(slash + 1) : "track.mp3");

            const size_t matchPos = static_cast<size_t>((*it).position());
            const size_t ctxStart = (matchPos > 1100) ? (matchPos - 1100) : 0;
            const size_t ctxEnd = std::min(html.size(), matchPos + static_cast<size_t>((*it).length()) + 700);
            const std::string ctx = html.substr(ctxStart, ctxEnd - ctxStart);

            const size_t relPos = matchPos - ctxStart;
            size_t tagOpen = ctx.rfind('<', relPos);
            if (tagOpen == std::string::npos) tagOpen = 0;
            size_t tagClose = ctx.find('>', relPos);
            if (tagClose == std::string::npos) tagClose = ctx.size();
            const std::string elemTag = ctx.substr(tagOpen, tagClose - tagOpen + 1);

            TrackMetadata t;
            t.sourceLabel = "Парсер по ссылке";
            t.sourceUrl = pageUrl;

            t.artist = extractFirstCapture(elemTag, std::regex(R"((?:data-artist|data-author|data-singer)\s*=\s*["']([^"']+)["'])", std::regex_constants::icase));
            t.title = extractFirstCapture(elemTag, std::regex(R"((?:data-title|data-name|data-song|title)\s*=\s*["']([^"']+)["'])", std::regex_constants::icase));
            const std::string durAttr = extractFirstCapture(elemTag, std::regex(R"(data-duration\s*=\s*["']([^"']+)["'])", std::regex_constants::icase));
            if (!durAttr.empty()) t.durationSec = parseDurationSec(durAttr);

            if (t.artist.empty()) {
                t.artist = extractFirstCapture(ctx, std::regex(R"(class=["'][^"']*(?:track__user|track__desc|song-item__author|audio_row__performer|artist|performer)[^"']*["'][^>]*>([^<]{1,250})</(?:a|div|span)>)", std::regex_constants::icase));
            }
            if (t.title.empty()) {
                t.title = extractFirstCapture(ctx, std::regex(R"(class=["'][^"']*(?:track__title|song-item__name|audio_row__title|track-title|song-name)[^"']*["'][^>]*>([^<]{1,250})</(?:a|div|span)>)", std::regex_constants::icase));
            }
            if (t.title.empty() && elemTag.rfind("<a", 0) == 0) {
                const size_t anchorEnd = ctx.find("</a>", tagClose);
                if (anchorEnd != std::string::npos && anchorEnd > tagClose) {
                    const std::string linkText = stripHtmlTags(ctx.substr(tagClose + 1, anchorEnd - tagClose - 1));
                    const std::string lowerText = toLowerAscii(linkText);
                    if (!linkText.empty() &&
                        lowerText.find("download") == std::string::npos &&
                        lowerText.find("скачать") == std::string::npos &&
                        lowerText != "mp3" && lowerText != "play" && lowerText != "слушать") {
                        t.title = linkText;
                    }
                }
            }
            if (t.durationSec <= 0) {
                const std::string durCard = extractFirstCapture(ctx, std::regex(R"(class=["'][^"']*(?:full-time|duration|track__time|time)[^"']*["'][^>]*>[^0-9]*(\d{1,2}:\d{2}))", std::regex_constants::icase));
                if (!durCard.empty()) t.durationSec = parseDurationSec(durCard);
            }

            if (t.title.empty() && t.artist.empty() && !ogTitle.empty() && results.empty()) {
                std::string ogA, ogT;
                splitArtistTitleIfPresent(ogTitle, ogA, ogT);
                if (!ogA.empty() && !ogT.empty()) {
                    t.artist = ogA;
                    t.title = ogT;
                }
            }

            finalizeTrackMetadata(t, fullUrl, rawName, customRules, pageArtistFallback, ogImage);
            results.push_back(std::move(t));
            if (results.size() >= kMaxParsedTracks) break;
        }
    }

    // 5b. Fallback scan for bare moosic.my.mail.ru direct MP3 URLs
    if (results.empty()) {
        size_t pos = 0;
        while ((pos = findAsciiNoCase(html, "moosic.my.mail.ru/", pos)) != std::string::npos) {
            size_t start = pos;
            if (start >= 8 && html.compare(start - 8, 8, "https://") == 0) start -= 8;
            else if (start >= 7 && html.compare(start - 7, 7, "http://") == 0) start -= 7;
            else if (start >= 2 && html.compare(start - 2, 2, "//") == 0) start -= 2;

            size_t endPos = pos;
            while (endPos < html.size()) {
                const char c = html[endPos];
                if (c == '"' || c == '\'' || c == ' ' || c == '<' || c == '>' || c == '\\' || static_cast<unsigned char>(c) < 32) {
                    break;
                }
                ++endPos;
            }
            const std::string rawUrl = html.substr(start, endPos - start);
            pos = endPos;
            if (rawUrl.find(".mp3") == std::string::npos) continue;

            const std::string fullUrl = resolveUrl(rawUrl, origin, pageUrl);
            if (fullUrl.empty() || !seenUrls.insert(fullUrl).second) continue;

            const size_t qPos = fullUrl.find('?');
            const std::string noQuery = (qPos == std::string::npos) ? fullUrl : fullUrl.substr(0, qPos);
            const size_t slash = noQuery.find_last_of('/');
            const std::string rawName = urlDecodeUtf8(slash != std::string::npos ? noQuery.substr(slash + 1) : "track.mp3");

            TrackMetadata t;
            t.sourceLabel = "Парсер по ссылке";
            t.sourceUrl = pageUrl;
            if (!ogTitle.empty()) {
                std::string ogA, ogT;
                splitArtistTitleIfPresent(ogTitle, ogA, ogT);
                if (!ogA.empty() && !ogT.empty()) {
                    t.artist = ogA;
                    t.title = ogT;
                }
            }
            finalizeTrackMetadata(t, fullUrl, rawName, customRules, pageArtistFallback, ogImage);
            results.push_back(std::move(t));
            if (results.size() >= kMaxParsedTracks) break;
        }
    }

    // 6. Parallel ID3v2 header probe for tracks still missing clean artist/title metadata (first 12)
    std::vector<size_t> probeIndices;
    for (size_t i = 0; i < results.size() && probeIndices.size() < 12; ++i) {
        if (results[i].format == "MP3" && needsMetadataEnrichment(results[i], outPageTitle)) {
            probeIndices.push_back(i);
        }
    }
    if (!probeIndices.empty()) {
        std::vector<std::future<Id3HeaderTags>> futures;
        futures.reserve(probeIndices.size());
        for (size_t idx : probeIndices) {
            const std::string urlCopy = results[idx].streamUrl;
            futures.push_back(std::async(std::launch::async, [urlCopy, pageUrl]() {
                const HttpResponse headRes = HttpClient::getHeadBytes(urlCopy, 32768, 4000, pageUrl);
                if (headRes.statusCode >= 200 && headRes.statusCode < 300 && headRes.body.size() >= 16) {
                    return parseId3v2Head(headRes.body);
                }
                return Id3HeaderTags{};
            }));
        }
        for (size_t k = 0; k < probeIndices.size(); ++k) {
            const Id3HeaderTags tags = futures[k].get();
            if (!tags.foundAny) continue;
            TrackMetadata& t = results[probeIndices[k]];
            const std::string cleanTagArtist = Sanitizer::cleanText(tags.artist, customRules).cleaned;
            const std::string cleanTagTitle = Sanitizer::cleanText(tags.title, customRules).cleaned;
            const std::string cleanTagAlbum = Sanitizer::cleanText(tags.album, customRules).cleaned;
            if (!cleanTagArtist.empty()) t.artist = cleanTagArtist;
            if (!cleanTagTitle.empty()) t.title = cleanTagTitle;
            if (!cleanTagAlbum.empty() && t.album.empty()) t.album = cleanTagAlbum;
            if (!tags.year.empty() && t.year == "—") t.year = tags.year;
            finalizeTrackMetadata(t, t.streamUrl, t.rawFilename, customRules, pageArtistFallback, ogImage);
        }
    }

    return results;
}

} // namespace muzeon
