#include "ParserEngine.hpp"
#include "HttpClient.hpp"
#include "Sanitizer.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <mutex>
#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

using json = nlohmann::json;

namespace muzeon {

namespace {

std::string trimCopy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && static_cast<unsigned char>(s[a]) <= 32) ++a;
    size_t b = s.size();
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 32) --b;
    return s.substr(a, b - a);
}

std::string jsonStr(const json& obj, const char* key, const std::string& fallback = "") {
    if (!obj.is_object() || !obj.contains(key)) return fallback;
    const auto& v = obj[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number_unsigned()) return std::to_string(v.get<unsigned long long>());
    if (v.is_array() && !v.empty() && v[0].is_string()) return v[0].get<std::string>();
    return fallback;
}

int jsonInt(const json& obj, const char* key, int fallback = 0) {
    if (!obj.is_object() || !obj.contains(key)) return fallback;
    const auto& v = obj[key];
    if (v.is_number()) return static_cast<int>(v.get<double>());
    if (v.is_string()) {
        try {
            return std::stoi(v.get<std::string>());
        } catch (...) {
        }
    }
    return fallback;
}

long long jsonInt64(const json& obj, const char* key, long long fallback = 0) {
    if (!obj.is_object() || !obj.contains(key)) return fallback;
    const auto& v = obj[key];
    if (v.is_number()) return static_cast<long long>(v.get<double>());
    return fallback;
}

std::string toUpperAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

int parseDurationSec(const std::string& raw) {
    const std::string s = trimCopy(raw);
    if (s.empty()) return 0;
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

std::string foldForMatch(const std::string& input) {
    std::string s = input;
    auto replaceAll = [&](const std::string& from, const std::string& to) {
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, from.size(), to);
            pos += to.size();
        }
    };
    replaceAll("é", "e"); replaceAll("É", "e");
    replaceAll("è", "e"); replaceAll("È", "e");
    replaceAll("ê", "e"); replaceAll("Ê", "e");
    replaceAll("ë", "e"); replaceAll("Ë", "e");
    replaceAll("á", "a"); replaceAll("Á", "a");
    replaceAll("à", "a"); replaceAll("À", "a");
    replaceAll("â", "a"); replaceAll("Â", "a");
    replaceAll("ä", "a"); replaceAll("Ä", "a");
    replaceAll("å", "a"); replaceAll("Å", "a");
    replaceAll("í", "i"); replaceAll("Í", "i");
    replaceAll("ì", "i"); replaceAll("Ì", "i");
    replaceAll("î", "i"); replaceAll("Î", "i");
    replaceAll("ï", "i"); replaceAll("Ï", "i");
    replaceAll("ó", "o"); replaceAll("Ó", "o");
    replaceAll("ò", "o"); replaceAll("Ò", "o");
    replaceAll("ô", "o"); replaceAll("Ô", "o");
    replaceAll("ö", "o"); replaceAll("Ö", "o");
    replaceAll("ø", "o"); replaceAll("Ø", "o");
    replaceAll("ú", "u"); replaceAll("Ú", "u");
    replaceAll("ù", "u"); replaceAll("Ù", "u");
    replaceAll("û", "u"); replaceAll("Û", "u");
    replaceAll("ü", "u"); replaceAll("Ü", "u");
    replaceAll("ç", "c"); replaceAll("Ç", "c");
    replaceAll("ñ", "n"); replaceAll("Ñ", "n");
    replaceAll("š", "s"); replaceAll("Š", "s");
    replaceAll("ž", "z"); replaceAll("Ž", "z");
    replaceAll("č", "c"); replaceAll("Č", "c");
    replaceAll("ł", "l"); replaceAll("Ł", "l");
    replaceAll("ś", "s"); replaceAll("Ś", "s");
    replaceAll("ń", "n"); replaceAll("Ń", "n");
    replaceAll("ź", "z"); replaceAll("Ź", "z");
    replaceAll("ż", "z"); replaceAll("Ż", "z");
    replaceAll("ß", "ss");

    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
                out.push_back(static_cast<char>(c));
            } else if (c >= 'A' && c <= 'Z') {
                out.push_back(static_cast<char>(c - 'A' + 'a'));
            } else {
                out.push_back(' ');
            }
        } else if (i + 1 < s.size()) {
            const unsigned char c2 = static_cast<unsigned char>(s[i + 1]);
            if (c == 0xD0 && c2 >= 0x90 && c2 <= 0x9F) {
                out.push_back(static_cast<char>(0xD0));
                out.push_back(static_cast<char>(c2 + 0x20));
                ++i;
            } else if (c == 0xD0 && c2 >= 0xA0 && c2 <= 0xAF) {
                out.push_back(static_cast<char>(0xD1));
                out.push_back(static_cast<char>(c2 - 0x20));
                ++i;
            } else if (c == 0xD0 && c2 == 0x81) {
                out.push_back(static_cast<char>(0xD1));
                out.push_back(static_cast<char>(0x91));
                ++i;
            } else {
                out.push_back(static_cast<char>(c));
                out.push_back(static_cast<char>(c2));
                ++i;
            }
        }
    }
    return out;
}

std::vector<std::string> tokenizeQuery(const std::string& query) {
    const std::string folded = foldForMatch(query);
    std::stringstream ss(folded);
    std::string tok;
    std::vector<std::string> tokens;
    while (ss >> tok) {
        if (tok.size() < 2) continue;
        if (tok == "feat" || tok == "ft" || tok == "mp3" || tok == "flac" ||
            tok == "wav" || tok == "ogg" || tok == "the" || tok == "and") {
            continue;
        }
        tokens.push_back(tok);
    }
    return tokens;
}

bool isRelevantTrack(const std::vector<std::string>& qTokens, const TrackMetadata& t) {
    if (qTokens.empty()) return true;
    if (t.streamUrl.rfind("http://", 0) != 0 && t.streamUrl.rfind("https://", 0) != 0) {
        return false;
    }
    const std::string haystack = foldForMatch(
        t.artist + " " + t.title + " " + t.album + " " + t.rawFilename
    );
    size_t matched = 0;
    for (const auto& tok : qTokens) {
        if (haystack.find(tok) != std::string::npos) {
            ++matched;
        }
    }
    if (qTokens.size() <= 2) {
        return matched == qTokens.size();
    }
    return matched * 10 >= qTokens.size() * 6;
}

std::string collapseAsciiSpaces(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prevSpace = true;
    for (unsigned char ch : s) {
        if (ch <= 32) {
            if (!prevSpace) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back(static_cast<char>(ch));
            prevSpace = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string makeTrackDedupKey(const TrackMetadata& t) {
    const std::string normTitle = collapseAsciiSpaces(foldForMatch(t.title));
    if (t.durationSec > 0) {
        return "td|" + normTitle + "|" + std::to_string(t.durationSec);
    }
    const std::string normArtist = collapseAsciiSpaces(foldForMatch(t.artist));
    return "at|" + normArtist + "|" + normTitle;
}

bool isValidStreamUrlSyntax(const std::string& url) {
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return false;
    const std::string lower = foldForMatch(url);
    if (lower.find("m3u8") != std::string::npos || lower.find("javascript") != std::string::npos) {
        return false;
    }
    return true;
}

std::string resolveUrl(const std::string& origin, const std::string& href) {
    if (href.rfind("http://", 0) == 0 || href.rfind("https://", 0) == 0) return href;
    if (href.rfind("//", 0) == 0) return "https:" + href;
    if (!href.empty() && href[0] == '/') return origin + href;
    return origin + "/" + href;
}

std::string formatFromFilename(const std::string& name) {
    const size_t q = name.find('?');
    const std::string clean = (q == std::string::npos) ? name : name.substr(0, q);
    const size_t dot = clean.find_last_of('.');
    if (dot == std::string::npos) return "MP3";
    const std::string ext = toUpperAscii(clean.substr(dot + 1));
    if (ext == "MP3" || ext == "FLAC" || ext == "WAV" || ext == "OGG" || ext == "M4A") {
        return ext;
    }
    return "MP3";
}

bool endsWithAudioExt(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return false;
    const std::string ext = toUpperAscii(name.substr(dot + 1));
    return ext == "MP3" || ext == "FLAC" || ext == "WAV" || ext == "OGG" || ext == "M4A";
}

bool containsCyrillic(const std::string& s) {
    for (size_t i = 0; i + 1 < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0xD0 || c == 0xD1) return true;
    }
    return false;
}

struct SourceResult {
    std::vector<TrackMetadata> tracks;
    std::string label;
    bool requiresUrlProbe = false;
    std::string referer;
    std::string cookie;
};

// 1. Audius Open
SourceResult searchAudiusTracks(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "Audius";
    const std::string url =
        "https://api.audius.co/v1/tracks/search?query=" +
        HttpClient::urlEncode(query) + "&app_name=Muzeon&limit=50";
    const HttpResponse res = HttpClient::get(url, 8000);
    if (!res.ok()) return sr;

    try {
        const auto root = json::parse(res.text());
        if (!root.contains("data") || !root["data"].is_array()) return sr;

        for (const auto& item : root["data"]) {
            if (!item.is_object()) continue;
            const std::string id = jsonStr(item, "id");
            if (id.empty()) continue;

            TrackMetadata t;
            t.id = "audius-" + id;
            t.source = "audius";
            t.sourceLabel = "Audius Open";
            t.title = jsonStr(item, "title", "Untitled");
            t.artist = (item.contains("user") && item["user"].is_object())
                ? jsonStr(item["user"], "name", "Unknown")
                : "Unknown";
            t.album = "Open Release";
            t.genre = jsonStr(item, "genre", "Music");
            t.durationSec = jsonInt(item, "duration", 0);
            t.isFullTrack = true;

            const std::string releaseDate = jsonStr(item, "release_date");
            t.year = releaseDate.size() >= 4 ? releaseDate.substr(0, 4) : "—";

            const std::string orig = jsonStr(item, "orig_filename");
            t.format = orig.empty() ? "MP3" : formatFromFilename(orig);
            t.bitrate = "Full · " + t.format;

            if (item.contains("artwork") && item["artwork"].is_object()) {
                const auto& art = item["artwork"];
                t.artworkUrl = jsonStr(art, "480x480");
                if (t.artworkUrl.empty()) t.artworkUrl = jsonStr(art, "150x150");
            }

            std::string extLower = t.format;
            std::transform(extLower.begin(), extLower.end(), extLower.begin(), ::tolower);
            t.rawFilename = orig.empty() ? (t.artist + " - " + t.title + "." + extLower) : orig;
            const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
            t.cleanFilename = san.cleaned;
            t.removedAds = san.removedFragments;

            const std::string permalink = jsonStr(item, "permalink");
            t.sourceUrl = permalink.empty() ? "https://audius.co" : ("https://audius.co" + permalink);
            t.streamUrl =
                "https://api.audius.co/v1/tracks/" +
                HttpClient::urlEncode(id) + "/stream?app_name=Muzeon";

            sr.tracks.push_back(std::move(t));
        }
    } catch (...) {
    }
    return sr;
}

// 2. Internet Archive
SourceResult searchArchiveTracks(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "Archive";
    std::string cleanQ = query;
    for (char& c : cleanQ) {
        if (c == '(' || c == ')' || c == '[' || c == ']' || c == '"' || c == ':') c = ' ';
    }
    cleanQ = trimCopy(cleanQ);
    if (cleanQ.empty()) return sr;

    const std::string searchUrl =
        "https://archive.org/advancedsearch.php?q=" +
        HttpClient::urlEncode("(title:(" + cleanQ + ") OR creator:(" + cleanQ + ")) AND mediatype:(audio)") +
        "&fl[]=identifier,title,creator,year&rows=10&output=json";
    const HttpResponse res = HttpClient::get(searchUrl, 8000);
    if (!res.ok()) return sr;

    try {
        const auto root = json::parse(res.text());
        if (!root.contains("response") || !root["response"].is_object() ||
            !root["response"].contains("docs") || !root["response"]["docs"].is_array()) {
            return sr;
        }

        std::vector<std::future<std::vector<TrackMetadata>>> futures;
        int count = 0;
        for (const auto& doc : root["response"]["docs"]) {
            if (!doc.is_object()) continue;
            if (++count > 8) break;
            const std::string identifier = jsonStr(doc, "identifier");
            if (identifier.empty()) continue;

            const std::string docTitle = jsonStr(doc, "title", identifier);
            const std::string docArtist = jsonStr(doc, "creator", "Archive Artist");
            const std::string docYear = jsonStr(doc, "year", "—");

            futures.push_back(std::async(std::launch::async, [=]() {
                std::vector<TrackMetadata> items;
                const HttpResponse metaRes = HttpClient::get(
                    "https://archive.org/metadata/" + HttpClient::urlEncode(identifier),
                    7000
                );
                if (!metaRes.ok()) return items;
                try {
                    const auto meta = json::parse(metaRes.text());
                    if (!meta.contains("files") || !meta["files"].is_array()) return items;

                    std::string artwork = "https://archive.org/services/img/" + HttpClient::urlEncode(identifier);
                    for (const auto& f : meta["files"]) {
                        if (!f.is_object()) continue;
                        const std::string fname = jsonStr(f, "name");
                        if (fname.size() > 4 && fname.rfind("__", 0) != 0) {
                            const std::string upper = toUpperAscii(fname);
                            if (upper.ends_with(".JPG") || upper.ends_with(".PNG")) {
                                artwork = "https://archive.org/download/" + HttpClient::urlEncode(identifier) + "/" + HttpClient::urlEncodePath(fname);
                                break;
                            }
                        }
                    }

                    std::unordered_set<std::string> seenStems;
                    int added = 0;
                    for (const auto& f : meta["files"]) {
                        if (!f.is_object()) continue;
                        if (added >= 20) break;
                        const std::string fname = jsonStr(f, "name");
                        if (!endsWithAudioExt(fname)) continue;
                        if (fname.find("_64kb") != std::string::npos || fname.find("-old.") != std::string::npos) continue;

                        const size_t dot = fname.find_last_of('.');
                        const std::string stem = (dot == std::string::npos) ? fname : fname.substr(0, dot);
                        if (!seenStems.insert(stem).second) continue;

                        TrackMetadata t;
                        t.id = "archive-" + identifier + "-" + fname;
                        t.source = "archive";
                        t.sourceLabel = "Internet Archive";
                        t.sourceUrl = "https://archive.org/details/" + HttpClient::urlEncode(identifier);
                        t.rawFilename = fname;
                        t.format = formatFromFilename(fname);
                        t.bitrate = "Full · " + t.format;
                        t.isFullTrack = true;
                        t.artist = jsonStr(f, "artist", docArtist);
                        t.title = jsonStr(f, "title", stem);
                        t.album = jsonStr(f, "album", docTitle);
                        t.year = docYear;
                        t.genre = "Open Archive";
                        t.durationSec = parseDurationSec(jsonStr(f, "length"));
                        t.artworkUrl = artwork;
                        t.streamUrl = "https://archive.org/download/" + HttpClient::urlEncode(identifier) + "/" + HttpClient::urlEncodePath(fname);

                        const auto san = Sanitizer::cleanFilename(fname, customRules);
                        t.cleanFilename = san.cleaned;
                        t.removedAds = san.removedFragments;

                        items.push_back(std::move(t));
                        ++added;
                    }
                } catch (...) {
                }
                return items;
            }));
        }

        for (auto& fut : futures) {
            auto part = fut.get();
            sr.tracks.insert(sr.tracks.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
        }
    } catch (...) {
    }
    return sr;
}

// 3. ccMixter Open Audio Catalog
SourceResult searchCcMixterTracks(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "ccMixter";
    const std::string url =
        "http://ccmixter.org/api/query?f=json&limit=30&search=" + HttpClient::urlEncode(query);
    const HttpResponse res = HttpClient::get(url, 7000);
    if (!res.ok()) return sr;

    try {
        const auto arr = json::parse(res.text());
        if (!arr.is_array()) return sr;
        for (const auto& item : arr) {
            if (!item.is_object() || !item.contains("files") || !item["files"].is_array()) continue;
            std::string streamUrl;
            std::string rawName;
            for (const auto& f : item["files"]) {
                if (!f.is_object()) continue;
                const std::string dUrl = jsonStr(f, "download_url");
                if (isValidStreamUrlSyntax(dUrl)) {
                    streamUrl = dUrl;
                    rawName = jsonStr(f, "file_name");
                    break;
                }
            }
            if (streamUrl.empty()) continue;

            TrackMetadata t;
            t.id = "ccm-" + std::to_string(jsonInt64(item, "upload_id"));
            t.source = "ccmixter";
            t.sourceLabel = "ccMixter";
            t.sourceUrl = jsonStr(item, "file_page_url", "https://ccmixter.org");
            t.title = jsonStr(item, "upload_name", "Track");
            t.artist = jsonStr(item, "user_real_name");
            if (t.artist.empty()) t.artist = jsonStr(item, "user_name", "Artist");
            t.album = "ccMixter Release";
            t.year = "—";
            t.format = formatFromFilename(rawName.empty() ? streamUrl : rawName);
            t.bitrate = "Full · " + t.format;
            t.isFullTrack = true;
            t.streamUrl = streamUrl;
            t.rawFilename = rawName.empty() ? (t.artist + " - " + t.title + ".mp3") : rawName;
            const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
            t.cleanFilename = san.cleaned;
            t.removedAds = san.removedFragments;
            sr.tracks.push_back(std::move(t));
        }
    } catch (...) {
    }
    return sr;
}

std::string cleanScrapedText(std::string s) {
    s = stripHtmlTags(std::move(s));
    const char* noisePhrases[] = {
        "Перейти на страницу трека", "перейти на страницу трека",
        "Перейти к треку", "перейти к треку",
        "Скачать песню", "скачать песню",
        "Слушать онлайн", "слушать онлайн",
        "Скачать mp3", "скачать mp3", "Скачать MP3",
        "Скачать бесплатно", "скачать бесплатно"
    };
    for (const char* phrase : noisePhrases) {
        const std::string p(phrase);
        size_t pos = 0;
        while ((pos = s.find(p, pos)) != std::string::npos) {
            s.replace(pos, p.size(), " ");
        }
    }
    static const std::regex wsRe(R"(\s{2,})");
    return trimCopy(std::regex_replace(s, wsRe, " "));
}

std::vector<TrackMetadata> parseHtmlCatalogTracks(
    const std::string& html,
    const std::string& origin,
    const std::string& sourceId,
    const std::string& sourceLabel,
    const std::vector<std::string>& customRules
) {
    std::vector<TrackMetadata> tracks;
    std::unordered_set<std::string> seenUrls;

    // Strategy A: data-musmeta JSON blocks (Hitmotop and similar)
    static const std::regex musmetaRe(
        R"re(data-musmeta\s*=\s*'([^']+)'|data-musmeta\s*=\s*"([^"]+)")re",
        std::regex_constants::icase
    );
    static const std::regex durRe(R"(\b(\d{1,2}:\d{2})\b)");
    {
        std::sregex_iterator it(html.begin(), html.end(), musmetaRe);
        std::sregex_iterator end;
        for (; it != end; ++it) {
            std::string rawJson = (*it)[1].matched ? (*it)[1].str() : (*it)[2].str();
            rawJson = decodeHtmlEntities(rawJson);
            try {
                const auto j = json::parse(rawJson);
                std::string streamUrl = jsonStr(j, "url");
                if (streamUrl.empty()) continue;
                streamUrl = resolveUrl(origin, streamUrl);
                if (!isValidStreamUrlSyntax(streamUrl) || !seenUrls.insert(streamUrl).second) continue;

                int durationSec = parseDurationSec(jsonStr(j, "duration"));
                if (durationSec <= 0) {
                    const size_t pos = static_cast<size_t>(it->position());
                    const size_t nextMus = html.find("data-musmeta", pos + 16);
                    const size_t winEnd = std::min(html.size(), (nextMus == std::string::npos) ? pos + 900 : std::min(pos + 900, nextMus));
                    const std::string afterCtx = html.substr(pos, winEnd - pos);
                    std::smatch dm;
                    if (std::regex_search(afterCtx, dm, durRe) && dm.size() > 1) {
                        durationSec = parseDurationSec(dm[1].str());
                    }
                }

                TrackMetadata t;
                t.id = sourceId + "-" + std::to_string(std::hash<std::string>{}(streamUrl));
                t.source = sourceId;
                t.sourceLabel = sourceLabel;
                t.sourceUrl = origin + "/";
                t.streamUrl = streamUrl;
                t.title = cleanScrapedText(jsonStr(j, "title", "Unknown"));
                t.artist = cleanScrapedText(jsonStr(j, "artist", "Unknown"));
                t.album = sourceLabel;
                t.year = "—";
                t.artworkUrl = jsonStr(j, "img");
                t.durationSec = durationSec;
                t.format = formatFromFilename(streamUrl);
                t.bitrate = "Full · " + t.format;
                t.isFullTrack = true;

                std::string extLower = t.format;
                std::transform(extLower.begin(), extLower.end(), extLower.begin(), ::tolower);
                t.rawFilename = t.artist + " - " + t.title + "." + extLower;
                const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
                t.cleanFilename = san.cleaned;
                t.removedAds = san.removedFragments;
                tracks.push_back(std::move(t));
                if (tracks.size() >= 80) return tracks;
            } catch (...) {
            }
        }
    }

    // Strategy B: data-sound-url / data-url / data-js-url / direct audio links bounded strictly to each track card
    static const std::regex itemUrlRe(
        R"re((?:data-sound-url|data-js-url|data-url|data-mp3|data-src|data-track|data-audio|data-file|src|href)\s*=\s*["']([^"']+(?:\.(?:mp3|flac|ogg|wav|m4a)|/online/|/get/|/load/|/dl/|/track/dl)[^"']*)["'])re",
        std::regex_constants::icase
    );
    static const std::regex artistClassRe(
        R"re(<(?:div|a|span|p)\b[^>]*class\s*=\s*["'][^"']*(?:track__user|song-item__author|artist|author|singer|performer)[^"']*["'][^>]*>([\s\S]{1,220}?)</(?:div|a|span|p)>)re",
        std::regex_constants::icase
    );
    static const std::regex titleClassRe(
        R"re(<(?:div|a|span|p)\b[^>]*class\s*=\s*["'][^"']*(?:track__title|song-item__name|track-name|song-name|sound-title|title|\bsong\b)[^"']*["'][^>]*>([\s\S]{1,280}?)</(?:div|a|span|p)>)re",
        std::regex_constants::icase
    );
    static const std::regex musicAnchorRe(
        R"re(<a[^>]+href\s*=\s*["'][^"']*(?:/music/|/song/|/track/)[^"']*["'][^>]*>([\s\S]{2,220}?)</a>)re",
        std::regex_constants::icase
    );
    static const std::regex titleAttrRe(
        R"re((?:data-title|data-name)\s*=\s*["']([^"']{3,160})["'])re",
        std::regex_constants::icase
    );

    auto findLastBoundary = [&](size_t pos, size_t minBound) -> size_t {
        size_t best = minBound;
        const char* markers[] = {
            "</li>", "</tr>", "</article>",
            "class=\"track", "class='track",
            "class=\"song-item", "class='song-item",
            "class=\"playlist__item", "class=\"main-songs__item",
            "class=\"item"
        };
        for (const char* m : markers) {
            const size_t idx = html.rfind(m, pos);
            if (idx != std::string::npos && idx >= minBound) {
                const size_t candidate = (m[0] == '<') ? (idx + std::strlen(m)) : idx;
                if (candidate > best && candidate <= pos) best = candidate;
            }
        }
        return best;
    };

    auto findNextBoundary = [&](size_t pos, size_t maxBound) -> size_t {
        size_t best = maxBound;
        const char* markers[] = {
            "</li>", "</tr>", "</article>",
            "class=\"track", "class='track",
            "class=\"song-item", "class='song-item",
            "class=\"playlist__item", "class=\"main-songs__item",
            "class=\"item"
        };
        for (const char* m : markers) {
            const size_t idx = html.find(m, pos + 10);
            if (idx != std::string::npos && idx < best) {
                best = idx;
            }
        }
        return best;
    };

    std::sregex_iterator it(html.begin(), html.end(), itemUrlRe);
    std::sregex_iterator end;
    for (; it != end; ++it) {
        const std::string rawHref = (*it)[1].str();
        const std::string streamUrl = resolveUrl(origin, rawHref);
        if (!isValidStreamUrlSyntax(streamUrl) || !seenUrls.insert(streamUrl).second) continue;

        const size_t matchPos = static_cast<size_t>(it->position());
        const size_t minWin = matchPos > 450 ? matchPos - 450 : 0;
        const size_t maxWin = std::min(html.size(), matchPos + 450);
        const size_t winStart = findLastBoundary(matchPos, minWin);
        const size_t winEnd = findNextBoundary(matchPos, maxWin);

        const std::string ctx = html.substr(winStart, winEnd - winStart);

        std::string artist;
        std::string title;
        std::smatch am, tm;
        if (std::regex_search(ctx, am, artistClassRe) && am.size() > 1) {
            artist = cleanScrapedText(stripHtmlTags(am[1].str()));
        }
        if (std::regex_search(ctx, tm, titleClassRe) && tm.size() > 1) {
            title = cleanScrapedText(stripHtmlTags(tm[1].str()));
        }

        if (title.empty()) {
            std::smatch attrM;
            if (std::regex_search(ctx, attrM, titleAttrRe) && attrM.size() > 1) {
                title = cleanScrapedText(attrM[1].str());
            }
        }

        if (title.empty()) {
            std::smatch anchM;
            if (std::regex_search(ctx, anchM, musicAnchorRe) && anchM.size() > 1) {
                title = cleanScrapedText(stripHtmlTags(anchM[1].str()));
            }
        }

        if (title.empty()) {
            const size_t slash = streamUrl.find_last_of('/');
            std::string fallback = (slash != std::string::npos) ? streamUrl.substr(slash + 1) : "audio_track.mp3";
            const size_t q = fallback.find('?');
            if (q != std::string::npos) fallback = fallback.substr(0, q);
            title = cleanScrapedText(fallback);
        }

        if (artist.empty()) {
            const size_t dashPos = title.find(" - ");
            const size_t emDashPos = title.find(" — ");
            const size_t enDashPos = title.find(" – ");
            if (dashPos != std::string::npos) {
                artist = trimCopy(title.substr(0, dashPos));
                title = trimCopy(title.substr(dashPos + 3));
            } else if (emDashPos != std::string::npos) {
                artist = trimCopy(title.substr(0, emDashPos));
                title = trimCopy(title.substr(emDashPos + 5));
            } else if (enDashPos != std::string::npos) {
                artist = trimCopy(title.substr(0, enDashPos));
                title = trimCopy(title.substr(enDashPos + 5));
            } else {
                artist = sourceLabel;
            }
        }

        int durationSec = 0;
        std::smatch dm;
        if (std::regex_search(ctx, dm, durRe) && dm.size() > 1) {
            durationSec = parseDurationSec(dm[1].str());
        }

        TrackMetadata t;
        t.id = sourceId + "-" + std::to_string(std::hash<std::string>{}(streamUrl));
        t.source = sourceId;
        t.sourceLabel = sourceLabel;
        t.sourceUrl = origin + "/";
        t.streamUrl = streamUrl;
        t.artist = artist.empty() ? sourceLabel : artist;
        t.title = title.empty() ? "Unknown Track" : title;
        t.album = sourceLabel;
        t.year = "—";
        t.durationSec = durationSec;
        t.format = formatFromFilename(streamUrl);
        t.bitrate = "Full · " + t.format;
        t.isFullTrack = true;

        std::string extLower = t.format;
        std::transform(extLower.begin(), extLower.end(), extLower.begin(), ::tolower);
        t.rawFilename = t.artist + " - " + t.title + "." + extLower;
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;

        tracks.push_back(std::move(t));
        if (tracks.size() >= 80) break;
    }

    return tracks;
}

// 4. mp3.pm
SourceResult searchMp3Pm(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "mp3.pm";
    sr.requiresUrlProbe = true;
    sr.referer = "https://mp3.pm/";
    const std::string encoded = HttpClient::urlEncode(query);
    HttpResponse res = HttpClient::get("https://mp3.pm/search?q=" + encoded, 7000, sr.referer);
    if (!res.ok()) {
        res = HttpClient::get("https://mp3.pm/?s=" + encoded, 7000, sr.referer);
    }
    if (!res.ok()) return sr;
    sr.tracks = parseHtmlCatalogTracks(res.text(), "https://mp3.pm", "mp3pm", "mp3.pm", customRules);
    return sr;
}

// 5. mp3party.net (with session cookie capture + track detail page resolution + strict CDN validation)
SourceResult searchMp3Party(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "mp3party.net";
    sr.requiresUrlProbe = true;
    sr.referer = "https://mp3party.net/";
    const std::string encoded = HttpClient::urlEncode(query);
    HttpResponse res = HttpClient::get(
        "https://mp3party.net/search?q=" + encoded,
        7000,
        sr.referer
    );
    if (!res.ok()) {
        res = HttpClient::get("https://mp3party.net/s?q=" + encoded, 7000, sr.referer);
    }
    if (!res.ok()) return sr;

    sr.cookie = res.setCookie;
    const std::string html = res.text();
    if (html.find("geo_verify") != std::string::npos) {
        return sr;
    }

    static const std::regex cardStartRe(
        R"re(<(?:div|li|tr)\b[^>]*class\s*=\s*["'][^"']*(?:song-item|track\b|playlist__item)[^"']*["'][^>]*>)re",
        std::regex_constants::icase
    );
    static const std::regex directAudioAttrRe(
        R"re((?:data-js-url|data-sound-url|data-mp3|data-audio|data-file|data-src|data-url)\s*=\s*["']([^"']+)["'])re",
        std::regex_constants::icase
    );
    static const std::regex mp3LinkRe(
        R"re(href\s*=\s*["']([^"']*(?:\.mp3|/online/|/download/)[^"']*)["'])re",
        std::regex_constants::icase
    );
    static const std::regex detailLinkRe(
        R"re(href\s*=\s*["']([^"']*/music/\d+[^"']*)["'])re",
        std::regex_constants::icase
    );
    static const std::regex songIdRe(
        R"re((?:data-id\s*=\s*["'](\d{4,12})["']|href\s*=\s*["'][^"']*/music/(\d{4,12})[^"']*["']))re",
        std::regex_constants::icase
    );
    static const std::regex mp3PartyArtistRe(
        R"re(<div[^>]*class\s*=\s*["'][^"']*(?:track__user-panel|track__user|song-item__author|artist|singer)[^"']*["'][^>]*>([\s\S]{1,400}?)</div>)re",
        std::regex_constants::icase
    );
    static const std::regex mp3PartyTitleRe(
        R"re(<div[^>]*class\s*=\s*["'][^"']*(?:track__title|song-item__name|name)[^"']*["'][^>]*>([\s\S]{1,500}?)</div>)re",
        std::regex_constants::icase
    );
    static const std::regex musicLinkTextRe(
        R"re(<a[^>]+href\s*=\s*["'][^"']*/music/\d+[^"']*["'][^>]*>([\s\S]{1,350}?)</a>)re",
        std::regex_constants::icase
    );
    static const std::regex detailAudioRe(
        R"re((?:https?:)?//[A-Za-z0-9.-]*mp3party\.net/[^"'\s<>]+\.mp3(?:\?[^"'\s<>]*)?|(?:data-js-url|data-sound-url|data-mp3|data-url|src)\s*=\s*["']([^"']+\.mp3(?:\?[^"']*)?)["'])re",
        std::regex_constants::icase
    );
    static const std::regex durRe(R"(\b(\d{1,2}:\d{2})\b)");

    struct Mp3PartyDraft {
        std::string directUrl;
        std::string detailUrl;
        std::string sid;
        std::string artist;
        std::string title;
        int durationSec = 0;
    };

    std::vector<size_t> starts;
    {
        std::sregex_iterator it(html.begin(), html.end(), cardStartRe);
        std::sregex_iterator end;
        for (; it != end; ++it) {
            starts.push_back(static_cast<size_t>(it->position()));
        }
    }

    std::vector<Mp3PartyDraft> drafts;
    for (size_t idx = 0; idx < starts.size(); ++idx) {
        const size_t pos = starts[idx];
        const size_t nextPos = (idx + 1 < starts.size())
            ? std::min(starts[idx + 1], pos + 2400)
            : std::min(html.size(), pos + 2400);
        const std::string card = html.substr(pos, nextPos - pos);

        Mp3PartyDraft d;
        {
            std::sregex_iterator ait(card.begin(), card.end(), directAudioAttrRe);
            std::sregex_iterator aend;
            for (; ait != aend; ++ait) {
                const std::string cand = resolveUrl("https://mp3party.net", decodeHtmlEntities((*ait)[1].str()));
                if (isValidStreamUrlSyntax(cand) &&
                    (cand.find(".mp3") != std::string::npos || cand.find("/online/") != std::string::npos || cand.find("/download/") != std::string::npos)) {
                    d.directUrl = cand;
                    break;
                }
            }
        }
        if (d.directUrl.empty()) {
            std::smatch lm;
            if (std::regex_search(card, lm, mp3LinkRe) && lm.size() > 1) {
                const std::string cand = resolveUrl("https://mp3party.net", decodeHtmlEntities(lm[1].str()));
                if (isValidStreamUrlSyntax(cand)) d.directUrl = cand;
            }
        }
        {
            std::smatch dlm;
            if (std::regex_search(card, dlm, detailLinkRe) && dlm.size() > 1) {
                d.detailUrl = resolveUrl("https://mp3party.net", decodeHtmlEntities(dlm[1].str()));
            }
        }
        {
            std::smatch idm;
            if (std::regex_search(card, idm, songIdRe)) {
                d.sid = idm[1].matched ? idm[1].str() : idm[2].str();
                if (d.detailUrl.empty() && !d.sid.empty()) {
                    d.detailUrl = "https://mp3party.net/music/" + d.sid;
                }
            }
        }
        if (d.directUrl.empty() && d.detailUrl.empty() && d.sid.empty()) continue;

        std::smatch am, tm;
        if (std::regex_search(card, am, mp3PartyArtistRe) && am.size() > 1) {
            d.artist = cleanScrapedText(stripHtmlTags(am[1].str()));
        }
        if (std::regex_search(card, tm, mp3PartyTitleRe) && tm.size() > 1) {
            d.title = cleanScrapedText(stripHtmlTags(tm[1].str()));
        }
        if (d.title.empty()) {
            std::smatch mlm;
            if (std::regex_search(card, mlm, musicLinkTextRe) && mlm.size() > 1) {
                d.title = cleanScrapedText(stripHtmlTags(mlm[1].str()));
            }
        }
        if (d.title.empty()) continue;

        if (d.artist.empty()) {
            const size_t dashPos = d.title.find(" - ");
            const size_t emDashPos = d.title.find(" — ");
            const size_t enDashPos = d.title.find(" – ");
            if (dashPos != std::string::npos) {
                d.artist = trimCopy(d.title.substr(0, dashPos));
                d.title = trimCopy(d.title.substr(dashPos + 3));
            } else if (emDashPos != std::string::npos) {
                d.artist = trimCopy(d.title.substr(0, emDashPos));
                d.title = trimCopy(d.title.substr(emDashPos + 5));
            } else if (enDashPos != std::string::npos) {
                d.artist = trimCopy(d.title.substr(0, enDashPos));
                d.title = trimCopy(d.title.substr(enDashPos + 5));
            } else {
                d.artist = "mp3party.net";
            }
        }

        std::smatch dm;
        if (std::regex_search(card, dm, durRe) && dm.size() > 1) {
            d.durationSec = parseDurationSec(dm[1].str());
        }

        drafts.push_back(std::move(d));
        if (drafts.size() >= 40) break;
    }

    // Resolve actual CDN audio URLs from track detail pages when search cards omit direct MP3 URLs
    std::vector<size_t> needDetailIndices;
    for (size_t i = 0; i < drafts.size() && needDetailIndices.size() < 15; ++i) {
        if (drafts[i].directUrl.empty() && !drafts[i].detailUrl.empty()) {
            needDetailIndices.push_back(i);
        }
    }
    if (!needDetailIndices.empty()) {
        std::vector<std::future<std::string>> detailFutures;
        detailFutures.reserve(needDetailIndices.size());
        for (size_t idx : needDetailIndices) {
            const std::string pageUrl = drafts[idx].detailUrl;
            const std::string cookieCopy = sr.cookie;
            detailFutures.push_back(std::async(std::launch::async, [pageUrl, cookieCopy]() -> std::string {
                const HttpResponse dr = HttpClient::get(pageUrl, 5000, "https://mp3party.net/", cookieCopy);
                if (!dr.ok()) return "";
                const std::string body = dr.text();
                std::smatch m;
                if (std::regex_search(body, m, detailAudioRe)) {
                    const std::string raw = (m.size() > 1 && m[1].matched) ? m[1].str() : m[0].str();
                    const std::string resolved = resolveUrl("https://mp3party.net", decodeHtmlEntities(raw));
                    if (isValidStreamUrlSyntax(resolved)) return resolved;
                }
                return "";
            }));
        }
        for (size_t k = 0; k < needDetailIndices.size(); ++k) {
            const std::string foundUrl = detailFutures[k].get();
            if (!foundUrl.empty()) {
                drafts[needDetailIndices[k]].directUrl = foundUrl;
            }
        }
    }

    std::unordered_set<std::string> seen;
    for (const auto& d : drafts) {
        std::string streamUrl = d.directUrl;
        if (streamUrl.empty() && !d.sid.empty()) {
            streamUrl = "https://dl2.mp3party.net/online/" + d.sid + ".mp3";
        }
        if (streamUrl.empty() || !seen.insert(streamUrl).second) continue;

        TrackMetadata t;
        t.id = "mp3party-" + std::to_string(std::hash<std::string>{}(streamUrl));
        t.source = "mp3party";
        t.sourceLabel = "mp3party.net";
        t.sourceUrl = d.detailUrl.empty() ? "https://mp3party.net/" : d.detailUrl;
        t.streamUrl = streamUrl;
        t.httpCookie = sr.cookie;
        t.artist = d.artist;
        t.title = d.title;
        t.album = "mp3party.net";
        t.year = "—";
        t.durationSec = d.durationSec;
        t.format = "MP3";
        t.bitrate = "Full · MP3";
        t.isFullTrack = true;
        t.rawFilename = t.artist + " - " + t.title + ".mp3";
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;
        sr.tracks.push_back(std::move(t));
    }

    if (sr.tracks.empty()) {
        sr.tracks = parseHtmlCatalogTracks(html, "https://mp3party.net", "mp3party", "mp3party.net", customRules);
        for (auto& t : sr.tracks) {
            t.httpCookie = sr.cookie;
        }
    }
    return sr;
}

// 6. my.mail.ru / moosic.my.mail.ru
SourceResult searchMailRu(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "my.mail.ru";
    sr.requiresUrlProbe = true;
    sr.referer = "https://my.mail.ru/music";

    const std::string trimmedQ = trimCopy(query);
    if (trimmedQ.empty()) return sr;
    const std::string encoded = HttpClient::urlEncode(trimmedQ);

    auto hasMailRuTracks = [](const HttpResponse& r) {
        if (!r.ok()) return false;
        const std::string txt = r.text();
        return txt.find("data-song") != std::string::npos ||
               txt.find("moosic.my.mail.ru") != std::string::npos;
    };

    HttpResponse res = HttpClient::get("https://my.mail.ru/music/search?query=" + encoded, 7000, sr.referer);
    if (!hasMailRuTracks(res)) {
        const HttpResponse alt = HttpClient::get("https://my.mail.ru/music/search/" + encoded, 7000, sr.referer);
        if (hasMailRuTracks(alt)) res = alt;
    }
    if (!hasMailRuTracks(res)) {
        const HttpResponse art = HttpClient::get("https://my.mail.ru/music/artists/" + encoded, 7000, sr.referer);
        if (hasMailRuTracks(art)) res = art;
    }
    if (!hasMailRuTracks(res)) {
        const size_t sp = trimmedQ.find(' ');
        if (sp != std::string::npos) {
            const std::string firstWord = trimCopy(trimmedQ.substr(0, sp));
            if (firstWord.size() >= 2) {
                const HttpResponse artFirst = HttpClient::get(
                    "https://my.mail.ru/music/artists/" + HttpClient::urlEncode(firstWord),
                    7000,
                    sr.referer
                );
                if (hasMailRuTracks(artFirst)) res = artFirst;
            }
        }
    }
    if (!res.ok()) return sr;

    const std::string html = res.text();
    const auto blocks = extractScriptBlocksByMarker(html, "data-song");
    std::unordered_set<std::string> seen;

    for (const std::string& rawJson : blocks) {
        if (rawJson.empty()) continue;
        try {
            const auto j = json::parse(rawJson);
            if (!j.is_object()) continue;

            std::string streamUrl = jsonStr(j, "url");
            if (streamUrl.empty()) streamUrl = jsonStr(j, "URL");
            if (streamUrl.empty()) streamUrl = jsonStr(j, "src");
            if (streamUrl.empty()) continue;

            streamUrl = decodeHtmlEntities(streamUrl);
            if (streamUrl.rfind("//", 0) == 0) streamUrl = "https:" + streamUrl;
            else streamUrl = resolveUrl("https://my.mail.ru", streamUrl);
            if (!isValidStreamUrlSyntax(streamUrl) || !seen.insert(streamUrl).second) continue;

            std::string title = cleanScrapedText(jsonStr(j, "name"));
            if (title.empty()) title = cleanScrapedText(jsonStr(j, "Name"));
            if (title.empty()) title = cleanScrapedText(jsonStr(j, "title"));
            if (title.empty()) continue;

            std::string artist = cleanScrapedText(jsonStr(j, "author"));
            if (artist.empty()) artist = cleanScrapedText(jsonStr(j, "Author"));
            if (artist.empty() && j.contains("artist")) {
                if (j["artist"].is_object()) artist = cleanScrapedText(jsonStr(j["artist"], "name"));
                else if (j["artist"].is_string()) artist = cleanScrapedText(j["artist"].get<std::string>());
            }
            if (artist.empty()) artist = "my.mail.ru";

            int durationSec = jsonInt(j, "durationInSeconds", 0);
            if (durationSec <= 0) durationSec = jsonInt(j, "Duration", 0);
            if (durationSec <= 0) durationSec = jsonInt(j, "duration", 0);
            if (durationSec <= 0) durationSec = parseDurationSec(jsonStr(j, "durationStr"));

            std::string album = cleanScrapedText(jsonStr(j, "album"));
            if (album.empty()) album = cleanScrapedText(jsonStr(j, "Album"));
            if (album.empty()) {
                std::string rawAlb = cleanScrapedText(jsonStr(j, "albumUrlTextHtml"));
                if (!rawAlb.empty()) {
                    std::replace(rawAlb.begin(), rawAlb.end(), '_', ' ');
                    const size_t firstDash = rawAlb.find('-');
                    const size_t lastDash = rawAlb.find_last_of('-');
                    if (firstDash != std::string::npos && lastDash != std::string::npos && lastDash > firstDash) {
                        const std::string mid = trimCopy(rawAlb.substr(firstDash + 1, lastDash - firstDash - 1));
                        if (!mid.empty()) album = mid;
                    }
                }
            }
            if (album.empty()) album = "my.mail.ru";

            std::string artUrl = decodeHtmlEntities(jsonStr(j, "albumCoverURL"));
            if (artUrl.empty()) artUrl = decodeHtmlEntities(jsonStr(j, "filedAlbumCoverURL"));
            if (artUrl.empty()) artUrl = decodeHtmlEntities(jsonStr(j, "Cover"));
            if (artUrl.empty()) artUrl = decodeHtmlEntities(jsonStr(j, "cover"));
            if (artUrl.rfind("//", 0) == 0) artUrl = "https:" + artUrl;

            TrackMetadata t;
            t.id = "mailru-" + std::to_string(std::hash<std::string>{}(streamUrl));
            t.source = "mailru";
            t.sourceLabel = "my.mail.ru";
            t.sourceUrl = "https://my.mail.ru/music";
            t.streamUrl = streamUrl;
            t.title = title;
            t.artist = artist;
            t.album = album;
            t.year = "—";
            t.durationSec = durationSec;
            t.artworkUrl = artUrl;
            t.format = "MP3";
            t.bitrate = (jsonInt(j, "isHQ", 0) == 1) ? "HQ · MP3" : "Full · MP3";
            t.isFullTrack = true;
            t.rawFilename = t.artist + " - " + t.title + ".mp3";
            const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
            t.cleanFilename = san.cleaned;
            t.removedAds = san.removedFragments;

            sr.tracks.push_back(std::move(t));
            if (sr.tracks.size() >= 150) break;
        } catch (...) {
        }
    }

    if (sr.tracks.empty()) {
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
            std::string streamUrl = html.substr(start, endPos - start);
            pos = endPos;

            if (streamUrl.find(".mp3") == std::string::npos) continue;
            if (streamUrl.rfind("//", 0) == 0) streamUrl = "https:" + streamUrl;
            else if (streamUrl.rfind("moosic.", 0) == 0) streamUrl = "https://" + streamUrl;
            if (!isValidStreamUrlSyntax(streamUrl) || !seen.insert(streamUrl).second) continue;

            TrackMetadata t;
            t.id = "mailru-" + std::to_string(std::hash<std::string>{}(streamUrl));
            t.source = "mailru";
            t.sourceLabel = "my.mail.ru";
            t.sourceUrl = "https://my.mail.ru/music";
            t.streamUrl = streamUrl;
            t.title = trimmedQ;
            t.artist = "my.mail.ru";
            t.format = "MP3";
            t.bitrate = "Full · MP3";
            t.isFullTrack = true;
            t.rawFilename = "mailru_track.mp3";
            const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
            t.cleanFilename = san.cleaned;
            t.removedAds = san.removedFragments;
            sr.tracks.push_back(std::move(t));
            if (sr.tracks.size() >= 30) break;
        }
    }
    return sr;
}

// 7. en.muzmo.cc
SourceResult searchMuzmo(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "muzmo.cc";
    sr.requiresUrlProbe = true;
    sr.referer = "https://en.muzmo.cc/";
    const HttpResponse res = HttpClient::get(
        "https://en.muzmo.cc/search?q=" + HttpClient::urlEncode(query),
        7000,
        sr.referer
    );
    if (!res.ok()) return sr;
    sr.tracks = parseHtmlCatalogTracks(res.text(), "https://en.muzmo.cc", "muzmo", "en.muzmo.cc", customRules);
    return sr;
}

// 8. rus.hitmotop.com
SourceResult searchHitmotop(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "Hitmotop";
    sr.requiresUrlProbe = true;
    sr.referer = "https://rus.hitmotop.com/";
    const HttpResponse res = HttpClient::get(
        "https://rus.hitmotop.com/search?q=" + HttpClient::urlEncode(query),
        7000,
        sr.referer
    );
    if (!res.ok()) return sr;
    sr.tracks = parseHtmlCatalogTracks(res.text(), "https://rus.hitmotop.com", "hitmotop", "Hitmotop", customRules);
    return sr;
}

// 9. muzofond.fm
SourceResult searchMuzofond(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "Muzofond";
    sr.requiresUrlProbe = true;
    sr.referer = "https://muzofond.fm/";
    const HttpResponse res = HttpClient::get(
        "https://muzofond.fm/search/" + HttpClient::urlEncode(query),
        7000,
        sr.referer
    );
    if (!res.ok()) return sr;
    sr.tracks = parseHtmlCatalogTracks(res.text(), "https://muzofond.fm", "muzofond", "Muzofond", customRules);
    return sr;
}

std::string buildSearchSlug(const std::string& query) {
    std::string slug;
    bool prevDash = true;
    for (unsigned char c : trimCopy(query)) {
        if (c == ' ' || c == '\t' || c == '+' || c == '_') {
            if (!prevDash) {
                slug.push_back('-');
                prevDash = true;
            }
        } else {
            slug.push_back(static_cast<char>(c));
            prevDash = false;
        }
    }
    if (!slug.empty() && slug.back() == '-') slug.pop_back();
    return slug;
}

// 10. nmuz.net
SourceResult searchNmuz(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "nmuz.net";
    sr.requiresUrlProbe = true;
    sr.referer = "https://nmuz.net/";

    const std::string slug = buildSearchSlug(query);
    HttpResponse res = HttpClient::get(
        "https://nmuz.net/search/" + HttpClient::urlEncode(slug),
        7000,
        sr.referer
    );
    if (!res.ok() || res.text().find("search-track") == std::string::npos) {
        const HttpResponse alt = HttpClient::get(
            "https://nmuz.net/index.php?do=search&subaction=search&story=" + HttpClient::urlEncode(query),
            7000,
            sr.referer
        );
        if (alt.ok()) res = alt;
    }
    if (!res.ok()) return sr;

    const std::string html = res.text();
    static const std::regex cardRe(
        R"re(<a[^>]+href\s*=\s*["']([^"']*/detail/([A-Za-z0-9]+)\.html)["'][^>]*>([\s\S]{1,1800}?)</a>)re",
        std::regex_constants::icase
    );
    static const std::regex artistRe(
        R"re(class\s*=\s*["'][^"']*short-artist[^"']*["'][^>]*>([\s\S]{1,140}?)</div>)re",
        std::regex_constants::icase
    );
    static const std::regex titleRe(
        R"re(class\s*=\s*["'][^"']*short-title[^"']*["'][^>]*>([\s\S]{1,160}?)</div>)re",
        std::regex_constants::icase
    );
    static const std::regex timeRe(
        R"re(class\s*=\s*["'][^"']*short-time[^"']*["'][^>]*>([\s\S]{1,32}?)</span>)re",
        std::regex_constants::icase
    );

    std::unordered_set<std::string> seen;
    std::sregex_iterator it(html.begin(), html.end(), cardRe);
    std::sregex_iterator end;
    for (; it != end; ++it) {
        const std::string detailHref = (*it)[1].str();
        const std::string trackId = (*it)[2].str();
        const std::string body = (*it)[3].str();
        if (trackId.empty()) continue;

        const std::string streamUrl = "https://nmuz.net/load/" + trackId + ".mp3";
        if (!seen.insert(streamUrl).second) continue;

        std::string artist = "nmuz.net";
        std::string title = "Unknown Track";
        int durationSec = 0;

        std::smatch am, tm, dm;
        if (std::regex_search(body, am, artistRe) && am.size() > 1) {
            artist = cleanScrapedText(stripHtmlTags(am[1].str()));
        }
        if (std::regex_search(body, tm, titleRe) && tm.size() > 1) {
            title = cleanScrapedText(stripHtmlTags(tm[1].str()));
        }
        if (std::regex_search(body, dm, timeRe) && dm.size() > 1) {
            durationSec = parseDurationSec(stripHtmlTags(dm[1].str()));
        }

        TrackMetadata t;
        t.id = "nmuz-" + trackId;
        t.source = "nmuz";
        t.sourceLabel = "nmuz.net";
        t.sourceUrl = resolveUrl("https://nmuz.net", detailHref);
        t.streamUrl = streamUrl;
        t.artist = artist.empty() ? "nmuz.net" : artist;
        t.title = title.empty() ? "Unknown Track" : title;
        t.album = "nmuz.net";
        t.year = "—";
        t.durationSec = durationSec;
        t.format = "MP3";
        t.bitrate = "Full · MP3";
        t.isFullTrack = true;
        t.rawFilename = t.artist + " - " + t.title + ".mp3";
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;

        sr.tracks.push_back(std::move(t));
        if (sr.tracks.size() >= 80) break;
    }

    if (sr.tracks.empty()) {
        sr.tracks = parseHtmlCatalogTracks(html, "https://nmuz.net", "nmuz", "nmuz.net", customRules);
    }
    return sr;
}

// 11. pesni.cc
SourceResult searchPesniCc(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "pesni.cc";
    sr.requiresUrlProbe = true;
    sr.referer = "https://pesni.cc/";

    const std::string encoded = HttpClient::urlEncode(query);
    const std::string slug = HttpClient::urlEncode(buildSearchSlug(query));
    HttpResponse res = HttpClient::get("https://pesni.cc/search/" + slug, 7000, sr.referer);
    if (!res.ok()) {
        res = HttpClient::get("https://pesni.cc/search?q=" + encoded, 7000, sr.referer);
    }
    if (!res.ok()) {
        res = HttpClient::get("https://pesni.cc/?q=" + encoded, 7000, sr.referer);
    }
    if (!res.ok()) return sr;

    sr.tracks = parseHtmlCatalogTracks(res.text(), "https://pesni.cc", "pesnicc", "pesni.cc", customRules);
    return sr;
}

// 12. ruspublic.ru
SourceResult searchRuspublic(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "ruspublic.ru";
    sr.requiresUrlProbe = true;
    sr.referer = "https://ruspublic.ru/music/";

    const HttpResponse res = HttpClient::get(
        "https://ruspublic.ru/music/?search_text=" + HttpClient::urlEncode(query),
        8000,
        sr.referer
    );
    if (!res.ok()) return sr;

    const std::string html = res.text();
    static const std::regex itemRe(
        R"re(<a[^>]+class\s*=\s*["'][^"']*audio_play[^"']*["'][^>]+data-src\s*=\s*["']([^"']+\.(?:mp3|ogg|flac|wav|m4a))["'][^>]*>([\s\S]{1,700}?)</a>)re",
        std::regex_constants::icase
    );
    static const std::regex nameRe(
        R"re(class\s*=\s*["'][^"']*audio_name[^"']*["'][^>]*>([\s\S]{1,220}?)</div>)re",
        std::regex_constants::icase
    );
    static const std::regex authorRe(
        R"re(class\s*=\s*["'][^"']*audio_author[^"']*["'][^>]*>([\s\S]{1,220}?)</div>)re",
        std::regex_constants::icase
    );

    std::unordered_set<std::string> seen;
    std::sregex_iterator it(html.begin(), html.end(), itemRe);
    std::sregex_iterator end;
    for (; it != end; ++it) {
        const std::string streamUrl = resolveUrl("https://ruspublic.ru", (*it)[1].str());
        if (!isValidStreamUrlSyntax(streamUrl) || !seen.insert(streamUrl).second) continue;
        const std::string body = (*it)[2].str();

        std::string title;
        std::string artist;
        std::smatch nm, am;
        if (std::regex_search(body, nm, nameRe) && nm.size() > 1) {
            title = cleanScrapedText(stripHtmlTags(nm[1].str()));
        }
        if (std::regex_search(body, am, authorRe) && am.size() > 1) {
            artist = cleanScrapedText(stripHtmlTags(am[1].str()));
        }
        if (title.empty()) continue;
        if (artist.empty()) artist = "ruspublic.ru";

        TrackMetadata t;
        t.id = "ruspublic-" + std::to_string(std::hash<std::string>{}(streamUrl));
        t.source = "ruspublic";
        t.sourceLabel = "ruspublic.ru";
        t.sourceUrl = "https://ruspublic.ru/music/";
        t.streamUrl = streamUrl;
        t.artist = artist;
        t.title = title;
        t.album = "ruspublic.ru";
        t.year = "—";
        t.format = formatFromFilename(streamUrl);
        t.bitrate = "Full · " + t.format;
        t.isFullTrack = true;

        std::string extLower = t.format;
        std::transform(extLower.begin(), extLower.end(), extLower.begin(), ::tolower);
        t.rawFilename = t.artist + " - " + t.title + "." + extLower;
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;

        sr.tracks.push_back(std::move(t));
        if (sr.tracks.size() >= 80) break;
    }
    return sr;
}

// Preview sources: iTunes + Deezer
SourceResult searchItunesPreviews(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "iTunes";
    const std::string url =
        "https://itunes.apple.com/search?term=" + HttpClient::urlEncode(query) +
        "&media=music&entity=song&limit=50";
    const HttpResponse res = HttpClient::get(url, 8000);
    if (!res.ok()) return sr;

    try {
        const auto root = json::parse(res.text());
        if (!root.contains("results") || !root["results"].is_array()) return sr;

        for (const auto& item : root["results"]) {
            if (!item.is_object()) continue;
            const std::string preview = jsonStr(item, "previewUrl");
            if (preview.empty()) continue;

            TrackMetadata t;
            t.id = "itunes-" + std::to_string(jsonInt64(item, "trackId"));
            t.source = "itunes";
            t.sourceLabel = "iTunes Preview";
            t.sourceUrl = jsonStr(item, "trackViewUrl", "https://music.apple.com");
            t.title = jsonStr(item, "trackName", "Unknown");
            t.artist = jsonStr(item, "artistName", "Unknown");
            t.album = jsonStr(item, "collectionName", "Single");
            const std::string rel = jsonStr(item, "releaseDate");
            t.year = rel.size() >= 4 ? rel.substr(0, 4) : "—";
            t.genre = jsonStr(item, "primaryGenreName", "Music");
            const int ms = jsonInt(item, "trackTimeMillis", 30000);
            t.durationSec = std::max(30, ms / 1000);
            t.format = "M4A";
            t.bitrate = "256 kbps Preview";
            t.isFullTrack = false;
            t.artworkUrl = jsonStr(item, "artworkUrl100");
            t.rawFilename = t.artist + " - " + t.title + ".m4a";
            const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
            t.cleanFilename = san.cleaned;
            t.removedAds = san.removedFragments;
            t.streamUrl = preview;
            sr.tracks.push_back(std::move(t));
        }
    } catch (...) {
    }
    return sr;
}

SourceResult searchDeezerPreviews(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "Deezer";
    const std::string url =
        "https://api.deezer.com/search?q=" + HttpClient::urlEncode(query) + "&limit=50";
    const HttpResponse res = HttpClient::get(url, 8000);
    if (!res.ok()) return sr;

    try {
        const auto root = json::parse(res.text());
        if (!root.contains("data") || !root["data"].is_array()) return sr;

        for (const auto& item : root["data"]) {
            if (!item.is_object()) continue;
            const std::string preview = jsonStr(item, "preview");
            if (preview.empty()) continue;

            TrackMetadata t;
            t.id = "deezer-" + std::to_string(jsonInt64(item, "id"));
            t.source = "deezer";
            t.sourceLabel = "Deezer Preview";
            t.sourceUrl = jsonStr(item, "link", "https://www.deezer.com");
            t.title = jsonStr(item, "title", "Unknown");
            t.artist = (item.contains("artist") && item["artist"].is_object())
                ? jsonStr(item["artist"], "name", "Unknown")
                : "Unknown";
            t.album = (item.contains("album") && item["album"].is_object())
                ? jsonStr(item["album"], "title", "Single")
                : "Single";
            t.year = "—";
            t.durationSec = jsonInt(item, "duration", 30);
            t.format = "MP3";
            t.bitrate = "128 kbps Preview";
            t.isFullTrack = false;
            if (item.contains("album") && item["album"].is_object()) {
                t.artworkUrl = jsonStr(item["album"], "cover_big");
                if (t.artworkUrl.empty()) t.artworkUrl = jsonStr(item["album"], "cover_medium");
            }
            t.rawFilename = t.artist + " - " + t.title + ".mp3";
            const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
            t.cleanFilename = san.cleaned;
            t.removedAds = san.removedFragments;
            t.streamUrl = preview;
            sr.tracks.push_back(std::move(t));
        }
    } catch (...) {
    }
    return sr;
}

// 13. muzritm.top
SourceResult searchMuzritm(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "muzritm.top";
    sr.requiresUrlProbe = true;
    sr.referer = "https://muzritm.top/";
    const std::string trimmed = trimCopy(query);
    if (trimmed.empty()) return sr;

    const HttpResponse res = HttpClient::get(
        "https://muzritm.top/search/?q=" + HttpClient::urlEncode(trimmed),
        8000,
        sr.referer
    );
    if (!res.ok()) return sr;
    sr.tracks = ParserEngine::parseMuzritmHtml(res.text(), customRules);
    return sr;
}

// 14. SoundCloud (api-v2 dynamic client_id + multi-transcoding fallback + HLS M4A/MP3)
std::string getSoundCloudClientId(bool forceRefresh = false) {
    static std::mutex cidMutex;
    static std::string cachedCid;
    static std::chrono::steady_clock::time_point cachedAt{};

    {
        std::lock_guard<std::mutex> lock(cidMutex);
        if (!forceRefresh && !cachedCid.empty()) {
            const auto age = std::chrono::steady_clock::now() - cachedAt;
            if (age < std::chrono::minutes(30)) {
                return cachedCid;
            }
        }
    }

    const HttpResponse home = HttpClient::get("https://soundcloud.com/", 8000);
    if (!home.ok()) {
        std::lock_guard<std::mutex> lock(cidMutex);
        return cachedCid;
    }

    const std::string html = home.text();
    static const std::regex scriptUrlRe(
        R"re(https://a-v2\.sndcdn\.com/assets/[^"'\s<>]+\.js)re",
        std::regex_constants::icase
    );
    std::vector<std::string> jsUrls;
    {
        std::sregex_iterator it(html.begin(), html.end(), scriptUrlRe);
        std::sregex_iterator end;
        for (; it != end; ++it) {
            jsUrls.push_back((*it)[0].str());
        }
    }

    static const std::regex cidRe1(R"re(client_id\s*[:=]\s*["']([A-Za-z0-9]{20,40})["'])re");
    static const std::regex cidRe2(R"re(client_id=([A-Za-z0-9]{20,40}))re");

    std::string foundCid;
    size_t checked = 0;
    for (auto rit = jsUrls.rbegin(); rit != jsUrls.rend() && checked < 6; ++rit, ++checked) {
        const HttpResponse jsRes = HttpClient::get(*rit, 7000, "https://soundcloud.com/");
        if (!jsRes.ok()) continue;
        const std::string jsBody = jsRes.text();
        std::smatch m;
        if (std::regex_search(jsBody, m, cidRe1) && m.size() > 1) {
            foundCid = m[1].str();
            break;
        }
        if (std::regex_search(jsBody, m, cidRe2) && m.size() > 1) {
            foundCid = m[1].str();
            break;
        }
    }

    if (!foundCid.empty()) {
        std::lock_guard<std::mutex> lock(cidMutex);
        cachedCid = foundCid;
        cachedAt = std::chrono::steady_clock::now();
    }
    return foundCid;
}

struct ScTranscodingOption {
    std::string apiUrl;
    std::string format;
    bool isFull = true;
    int priority = 0;
};

struct SoundCloudDraft {
    TrackMetadata base;
    std::string trackAuth;
    std::vector<ScTranscodingOption> options;
};

bool buildSoundCloudDraft(
    const json& item,
    bool allowPreview,
    const std::vector<std::string>& customRules,
    SoundCloudDraft& outDraft
) {
    if (!item.is_object()) return false;
    if (!item.contains("media") || !item["media"].is_object()) return false;
    const auto& media = item["media"];
    if (!media.contains("transcodings") || !media["transcodings"].is_array()) return false;

    std::vector<ScTranscodingOption> opts;
    for (const auto& tr : media["transcodings"]) {
        if (!tr.is_object()) continue;
        const bool snipped = tr.contains("snipped") && tr["snipped"].is_boolean() && tr["snipped"].get<bool>();
        if (!allowPreview && snipped) continue;

        const std::string trUrl = jsonStr(tr, "url");
        if (trUrl.rfind("http://", 0) != 0 && trUrl.rfind("https://", 0) != 0) continue;
        if (!tr.contains("format") || !tr["format"].is_object()) continue;

        const auto& fmtObj = tr["format"];
        std::string protocol = jsonStr(fmtObj, "protocol");
        std::string mime = jsonStr(fmtObj, "mime_type");
        std::transform(protocol.begin(), protocol.end(), protocol.begin(), ::tolower);
        std::transform(mime.begin(), mime.end(), mime.begin(), ::tolower);

        // Skip DRM-encrypted HLS streams
        if (protocol.find("encrypted") != std::string::npos) continue;

        ScTranscodingOption opt;
        opt.apiUrl = trUrl;
        opt.isFull = !snipped;

        if (protocol == "progressive" && mime.find("mpeg") != std::string::npos) {
            opt.format = "MP3";
            opt.priority = snipped ? 100 : 300;
        } else if (protocol == "hls" && (mime.find("mpegurl") != std::string::npos || mime.find("mpeg") != std::string::npos)) {
            opt.format = "MP3";
            opt.priority = snipped ? 90 : 250;
        } else if (protocol == "hls" && mime.find("mp4") != std::string::npos) {
            opt.format = "M4A";
            opt.priority = snipped ? 80 : 200;
        } else {
            continue;
        }
        opts.push_back(std::move(opt));
    }
    if (opts.empty()) return false;

    std::sort(opts.begin(), opts.end(), [](const ScTranscodingOption& a, const ScTranscodingOption& b) {
        return a.priority > b.priority;
    });

    const std::string rawTitle = cleanScrapedText(jsonStr(item, "title"));
    if (rawTitle.empty()) return false;

    std::string username = (item.contains("user") && item["user"].is_object())
        ? cleanScrapedText(jsonStr(item["user"], "username"))
        : "";
    std::string pubArtist;
    std::string pubAlbum;
    if (item.contains("publisher_metadata") && item["publisher_metadata"].is_object()) {
        pubArtist = cleanScrapedText(jsonStr(item["publisher_metadata"], "artist"));
        pubAlbum = cleanScrapedText(jsonStr(item["publisher_metadata"], "album_title"));
    }

    std::string finalArtist = pubArtist;
    std::string finalTitle = rawTitle;
    if (finalArtist.empty()) {
        size_t sep = rawTitle.find(" — ");
        size_t sepLen = 5;
        if (sep == std::string::npos) { sep = rawTitle.find(" – "); sepLen = 5; }
        if (sep == std::string::npos) { sep = rawTitle.find(" - "); sepLen = 3; }
        if (sep != std::string::npos && sep > 0) {
            finalArtist = trimCopy(rawTitle.substr(0, sep));
            finalTitle = trimCopy(rawTitle.substr(sep + sepLen));
        }
    }
    if (finalArtist.empty()) {
        finalArtist = username.empty() ? "SoundCloud" : username;
    }
    if (finalTitle.empty()) finalTitle = rawTitle;

    TrackMetadata t;
    t.id = "sc-" + std::to_string(jsonInt64(item, "id"));
    t.source = "soundcloud";
    t.sourceLabel = allowPreview && !opts[0].isFull ? "SoundCloud Preview" : "SoundCloud";
    t.sourceUrl = jsonStr(item, "permalink_url", "https://soundcloud.com");
    t.artist = Sanitizer::cleanText(finalArtist, customRules).cleaned;
    t.title = Sanitizer::cleanText(finalTitle, customRules).cleaned;
    t.album = Sanitizer::cleanText(pubAlbum.empty() ? "SoundCloud" : pubAlbum, customRules).cleaned;
    if (t.artist.empty()) t.artist = finalArtist;
    if (t.title.empty()) t.title = finalTitle;
    t.genre = jsonStr(item, "genre", "Music");

    const std::string createdAt = jsonStr(item, "created_at");
    t.year = createdAt.size() >= 4 ? createdAt.substr(0, 4) : "—";

    int durMs = jsonInt(item, "duration", 0);
    if (!allowPreview && item.contains("full_duration")) {
        const int fullMs = jsonInt(item, "full_duration", 0);
        if (fullMs > 0) durMs = fullMs;
    }
    t.durationSec = std::max(0, durMs / 1000);

    std::string art = jsonStr(item, "artwork_url");
    if (art.empty() && item.contains("user") && item["user"].is_object()) {
        art = jsonStr(item["user"], "avatar_url");
    }
    if (!art.empty()) {
        const size_t lg = art.find("-large.");
        if (lg != std::string::npos) {
            art.replace(lg, 7, "-t500x500.");
        }
    }
    t.artworkUrl = art;

    outDraft.base = std::move(t);
    outDraft.trackAuth = jsonStr(item, "track_authorization");
    outDraft.options = std::move(opts);
    return true;
}

std::vector<TrackMetadata> resolveSoundCloudDrafts(
    std::vector<SoundCloudDraft>& drafts,
    const std::string& clientId,
    const std::vector<std::string>& customRules,
    size_t maxResolveCount
) {
    std::vector<TrackMetadata> resolved;
    if (drafts.empty() || clientId.empty()) return resolved;

    const size_t limit = std::min(drafts.size(), maxResolveCount);
    std::vector<TrackMetadata> slots(limit);
    std::vector<bool> slotOk(limit, false);
    std::atomic<size_t> nextIdx{ 0 };
    const size_t workerCount = std::min<size_t>(6, limit);

    std::vector<std::future<void>> workers;
    workers.reserve(workerCount);
    for (size_t w = 0; w < workerCount; ++w) {
        workers.push_back(std::async(std::launch::async, [&]() {
            while (true) {
                const size_t idx = nextIdx.fetch_add(1);
                if (idx >= limit) break;

                const auto& draft = drafts[idx];
                for (const auto& opt : draft.options) {
                    std::string api = opt.apiUrl + "?client_id=" + HttpClient::urlEncode(clientId);
                    if (!draft.trackAuth.empty()) {
                        api += "&track_authorization=" + HttpClient::urlEncode(draft.trackAuth);
                    }
                    const HttpResponse r = HttpClient::get(api, 5000, "https://soundcloud.com/");
                    if (!r.ok()) continue;

                    try {
                        const auto j = json::parse(r.text());
                        const std::string streamUrl = jsonStr(j, "url");
                        if (streamUrl.rfind("http://", 0) != 0 && streamUrl.rfind("https://", 0) != 0) {
                            continue;
                        }

                        TrackMetadata t = draft.base;
                        t.streamUrl = streamUrl;
                        t.format = opt.format;
                        t.isFullTrack = opt.isFull;
                        t.sourceLabel = opt.isFull ? "SoundCloud" : "SoundCloud Preview";
                        t.bitrate = std::string(opt.isFull ? "Full · " : "30s Preview · ") + t.format;

                        std::string extLower = t.format;
                        std::transform(extLower.begin(), extLower.end(), extLower.begin(), ::tolower);
                        t.rawFilename = t.artist + " - " + t.title + "." + extLower;
                        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
                        t.cleanFilename = san.cleaned;
                        t.removedAds = san.removedFragments;

                        slots[idx] = std::move(t);
                        slotOk[idx] = true;
                        break;
                    } catch (...) {
                    }
                }
            }
        }));
    }

    for (auto& fut : workers) {
        fut.get();
    }

    resolved.reserve(limit);
    for (size_t i = 0; i < limit; ++i) {
        if (slotOk[i]) {
            resolved.push_back(std::move(slots[i]));
        }
    }
    return resolved;
}

SourceResult searchSoundCloud(const std::string& query, SearchMode mode, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "SoundCloud";
    sr.requiresUrlProbe = false;
    sr.referer = "https://soundcloud.com/";

    const std::string trimmed = trimCopy(query);
    if (trimmed.empty()) return sr;

    std::string cid = getSoundCloudClientId(false);
    if (cid.empty()) return sr;

    const std::string encodedQ = HttpClient::urlEncode(trimmed);
    HttpResponse res = HttpClient::get(
        "https://api-v2.soundcloud.com/search/tracks?q=" + encodedQ + "&client_id=" + HttpClient::urlEncode(cid) + "&limit=35",
        8000,
        sr.referer
    );
    if (res.statusCode == 401 || res.statusCode == 403) {
        cid = getSoundCloudClientId(true);
        if (cid.empty()) return sr;
        res = HttpClient::get(
            "https://api-v2.soundcloud.com/search/tracks?q=" + encodedQ + "&client_id=" + HttpClient::urlEncode(cid) + "&limit=35",
            8000,
            sr.referer
        );
    }
    if (!res.ok()) return sr;

    try {
        const auto root = json::parse(res.text());
        if (!root.contains("collection") || !root["collection"].is_array()) return sr;

        const bool allowPreview = (mode == SearchMode::Preview);
        std::vector<SoundCloudDraft> drafts;
        for (const auto& item : root["collection"]) {
            SoundCloudDraft draft;
            if (buildSoundCloudDraft(item, allowPreview, customRules, draft)) {
                if (allowPreview && draft.options[0].isFull) {
                    continue;
                }
                drafts.push_back(std::move(draft));
                if (drafts.size() >= 24) break;
            }
        }
        sr.tracks = resolveSoundCloudDrafts(drafts, cid, customRules, 24);
    } catch (...) {
    }
    return sr;
}

SourceResult searchSoundCloudFull(const std::string& query, const std::vector<std::string>& customRules) {
    return searchSoundCloud(query, SearchMode::FullTrack, customRules);
}

SourceResult searchSoundCloudPreview(const std::string& query, const std::vector<std::string>& customRules) {
    return searchSoundCloud(query, SearchMode::Preview, customRules);
}

// 15. zaycev.net (HTML + __NEXT_DATA__ + data-url JSON + api/external/track/filezmeta + play resolver)
struct ZaycevDraft {
    std::string trackId;
    std::string artist;
    std::string title;
    std::string detailUrl;
    std::string playJsonUrl;
    std::string directStreamUrl;
    std::string artworkUrl;
    int durationSec = 0;
};

void collectZaycevJsonDrafts(
    const json& node,
    const std::string& origin,
    const std::string& pageUrl,
    std::vector<ZaycevDraft>& drafts,
    std::unordered_set<std::string>& seenKeys
) {
    if (drafts.size() >= 60) return;
    if (node.is_array()) {
        for (const auto& el : node) {
            collectZaycevJsonDrafts(el, origin, pageUrl, drafts, seenKeys);
            if (drafts.size() >= 60) break;
        }
        return;
    }
    if (!node.is_object()) return;

    std::string idStr = jsonStr(node, "id");
    if (idStr.empty()) idStr = jsonStr(node, "trackId");
    const bool numericId = !idStr.empty() && std::all_of(idStr.begin(), idStr.end(), [](unsigned char c) {
        return c >= '0' && c <= '9';
    });

    std::string title = cleanScrapedText(jsonStr(node, "trackName"));
    if (title.empty()) title = cleanScrapedText(jsonStr(node, "title"));
    if (title.empty()) title = cleanScrapedText(jsonStr(node, "name"));

    std::string artist = cleanScrapedText(jsonStr(node, "artistName"));
    if (artist.empty()) artist = cleanScrapedText(jsonStr(node, "artistsNames"));
    if (artist.empty() && node.contains("artist")) {
        if (node["artist"].is_object()) artist = cleanScrapedText(jsonStr(node["artist"], "name"));
        else if (node["artist"].is_string()) artist = cleanScrapedText(node["artist"].get<std::string>());
    }
    if (artist.empty() && node.contains("artists") && node["artists"].is_array()) {
        for (const auto& a : node["artists"]) {
            std::string an = a.is_object() ? cleanScrapedText(jsonStr(a, "name"))
                : (a.is_string() ? cleanScrapedText(a.get<std::string>()) : "");
            if (!an.empty()) {
                if (!artist.empty()) artist += ", ";
                artist += an;
            }
        }
    }

    std::string directUrl;
    for (const char* k : { "streamUrl", "playUrl", "mp3", "file", "downloadUrl", "url" }) {
        const std::string v = decodeHtmlEntities(jsonStr(node, k));
        if (v.empty()) continue;
        const std::string resolved = resolveUrl(origin, v);
        if (resolved.find(".mp3") != std::string::npos && isValidStreamUrlSyntax(resolved)) {
            directUrl = resolved;
            break;
        }
    }

    std::string playJsonUrl;
    for (const char* k : { "playJsonUrl", "dataUrl", "streaming" }) {
        const std::string v = decodeHtmlEntities(jsonStr(node, k));
        if (v.empty()) continue;
        if (v.find("dlKind=play") != std::string::npos || v.find("/play/") != std::string::npos || v.find(".json") != std::string::npos) {
            playJsonUrl = resolveUrl(origin, v);
            break;
        }
        if (std::string(k) == "streaming" && v.rfind("http", 0) != 0 && v.find('/') == std::string::npos) {
            playJsonUrl = origin + "/api/external/track/play/" + HttpClient::urlEncode(v);
            break;
        }
    }

    if (numericId && !title.empty() && (!artist.empty() || !directUrl.empty() || !playJsonUrl.empty())) {
        const std::string dedupKey = idStr + "|" + foldForMatch(artist + "|" + title);
        if (seenKeys.insert(dedupKey).second) {
            ZaycevDraft d;
            d.trackId = idStr;
            d.artist = artist.empty() ? "zaycev.net" : artist;
            d.title = title;
            d.detailUrl = jsonStr(node, "url");
            if (!d.detailUrl.empty() && d.detailUrl.find(".mp3") == std::string::npos) {
                d.detailUrl = resolveUrl(origin, d.detailUrl);
            } else {
                d.detailUrl = pageUrl;
            }
            d.playJsonUrl = playJsonUrl;
            d.directStreamUrl = directUrl;
            d.durationSec = jsonInt(node, "duration", 0);
            if (d.durationSec > 3600) d.durationSec /= 1000;
            d.artworkUrl = resolveUrl(origin, jsonStr(node, "img"));
            if (d.artworkUrl.empty()) d.artworkUrl = resolveUrl(origin, jsonStr(node, "cover"));
            if (d.artworkUrl.empty()) d.artworkUrl = resolveUrl(origin, jsonStr(node, "image"));
            drafts.push_back(std::move(d));
        }
    }

    for (auto it = node.begin(); it != node.end(); ++it) {
        if (it.value().is_object() || it.value().is_array()) {
            collectZaycevJsonDrafts(it.value(), origin, pageUrl, drafts, seenKeys);
            if (drafts.size() >= 60) break;
        }
    }
}

std::string extractZaycevUrlFromPlayResponse(const std::string& body, const std::string& origin) {
    if (body.empty()) return "";
    try {
        const auto j = json::parse(body);
        if (j.is_object()) {
            for (const char* k : { "url", "streamUrl", "playUrl", "file", "src", "link" }) {
                std::string cand = decodeHtmlEntities(jsonStr(j, k));
                if (!cand.empty()) {
                    cand = resolveUrl(origin, cand);
                    if (isValidStreamUrlSyntax(cand)) return cand;
                }
            }
        }
    } catch (...) {
    }
    static const std::regex mp3Re(
        R"re((?:https?:)?//[A-Za-z0-9.-]*zaycev\.net/[^"'\s<>\\]+\.mp3(?:\?[^"'\s<>\\]*)?)re",
        std::regex_constants::icase
    );
    std::smatch m;
    if (std::regex_search(body, m, mp3Re)) {
        const std::string cand = resolveUrl(origin, decodeHtmlEntities(m[0].str()));
        if (isValidStreamUrlSyntax(cand)) return cand;
    }
    return "";
}

std::vector<TrackMetadata> parseZaycevHtmlAndResolve(
    const std::string& pageUrl,
    const std::string& html,
    const std::string& cookie,
    const std::vector<std::string>& customRules
) {
    std::vector<TrackMetadata> tracks;
    if (html.empty()) return tracks;

    const std::string origin = "https://zaycev.net";
    const std::string effectiveRef = pageUrl.empty() ? "https://zaycev.net/" : pageUrl;
    std::vector<ZaycevDraft> drafts;
    std::unordered_set<std::string> seenKeys;

    // 1. Check Next.js __NEXT_DATA__ script JSON
    {
        const auto nextBlocks = extractScriptBlocksByMarker(html, "__next_data__");
        for (const auto& block : nextBlocks) {
            if (block.empty()) continue;
            try {
                const auto j = json::parse(block);
                collectZaycevJsonDrafts(j, origin, effectiveRef, drafts, seenKeys);
            } catch (...) {
            }
        }
    }

    // 2. Classic HTML cards (musicset-track, data-url, /pages/.../{id}.shtml, /track/{id})
    {
        static const std::regex dataUrlCardRe(
            R"re(data-url\s*=\s*["']([^"']+(?:\.json|dlKind=play|/play/)[^"']*)["'])re",
            std::regex_constants::icase
        );
        static const std::regex trackIdAttrRe(
            R"re((?:data-track-id|data-id)\s*=\s*["'](\d{4,12})["'])re",
            std::regex_constants::icase
        );
        static const std::regex pagesHrefRe(
            R"re(href\s*=\s*["']([^"']*(?:/pages/\d+/(\d{4,12})\.shtml|/track/(\d{4,12})))["'])re",
            std::regex_constants::icase
        );
        static const std::regex artistClassRe(
            R"re(class\s*=\s*["'][^"']*(?:musicset-track__artist|track-artist|artist)[^"']*["'][^>]*>([\s\S]{1,280}?)</(?:a|div|span)>)re",
            std::regex_constants::icase
        );
        static const std::regex titleClassRe(
            R"re(class\s*=\s*["'][^"']*(?:musicset-track__track-name|track-name|track__title|song-title)[^"']*["'][^>]*>([\s\S]{1,320}?)</(?:a|div|span)>)re",
            std::regex_constants::icase
        );
        static const std::regex durAttrRe(R"re(data-duration\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
        static const std::regex durTextRe(R"(\b(\d{1,2}:\d{2})\b)");

        size_t pos = 0;
        while (pos < html.size() && drafts.size() < 60) {
            size_t hitPos = html.find("musicset-track", pos);
            const size_t dataUrlPos = html.find("data-url", pos);
            if (dataUrlPos != std::string::npos && (hitPos == std::string::npos || dataUrlPos < hitPos)) {
                hitPos = dataUrlPos;
            }
            if (hitPos == std::string::npos) break;

            const size_t cardStart = (hitPos > 160) ? (hitPos - 160) : 0;
            const size_t nextCard = html.find("musicset-track", hitPos + 14);
            size_t cardEnd = std::min(html.size(), hitPos + 1800);
            if (nextCard != std::string::npos && nextCard < cardEnd) {
                cardEnd = nextCard;
            }
            pos = hitPos + 14;

            const std::string card = html.substr(cardStart, cardEnd - cardStart);
            ZaycevDraft d;

            std::smatch m;
            if (std::regex_search(card, m, dataUrlCardRe) && m.size() > 1) {
                d.playJsonUrl = resolveUrl(origin, decodeHtmlEntities(m[1].str()));
            }
            if (std::regex_search(card, m, trackIdAttrRe) && m.size() > 1) {
                d.trackId = m[1].str();
            }
            if (std::regex_search(card, m, pagesHrefRe) && m.size() > 1) {
                d.detailUrl = resolveUrl(origin, decodeHtmlEntities(m[1].str()));
                if (d.trackId.empty()) {
                    if (m[2].matched) d.trackId = m[2].str();
                    else if (m[3].matched) d.trackId = m[3].str();
                }
            }
            if (d.trackId.empty() && !d.playJsonUrl.empty()) {
                static const std::regex idInUrlRe(R"((\d{4,12})(?:\.json|/play|$))");
                std::smatch um;
                if (std::regex_search(d.playJsonUrl, um, idInUrlRe) && um.size() > 1) {
                    d.trackId = um[1].str();
                }
            }
            if (d.playJsonUrl.empty() && d.trackId.empty()) continue;

            if (std::regex_search(card, m, artistClassRe) && m.size() > 1) {
                d.artist = cleanScrapedText(stripHtmlTags(m[1].str()));
            }
            if (std::regex_search(card, m, titleClassRe) && m.size() > 1) {
                d.title = cleanScrapedText(stripHtmlTags(m[1].str()));
            }
            if (d.title.empty() && !d.detailUrl.empty()) {
                std::smatch anchorM;
                static const std::regex anchorTxtRe(R"re(<a[^>]+href\s*=\s*["'][^"']*(?:/pages/|/track/)[^"']*["'][^>]*>([\s\S]{1,320}?)</a>)re", std::regex_constants::icase);
                if (std::regex_search(card, anchorM, anchorTxtRe) && anchorM.size() > 1) {
                    d.title = cleanScrapedText(stripHtmlTags(anchorM[1].str()));
                }
            }
            if (d.title.empty()) continue;

            if (d.artist.empty()) {
                const size_t sepDash = d.title.find(" - ");
                const size_t sepEm = d.title.find(" — ");
                if (sepDash != std::string::npos && sepDash > 0) {
                    d.artist = trimCopy(d.title.substr(0, sepDash));
                    d.title = trimCopy(d.title.substr(sepDash + 3));
                } else if (sepEm != std::string::npos && sepEm > 0) {
                    d.artist = trimCopy(d.title.substr(0, sepEm));
                    d.title = trimCopy(d.title.substr(sepEm + 5));
                } else {
                    d.artist = "zaycev.net";
                }
            }

            if (std::regex_search(card, m, durAttrRe) && m.size() > 1) {
                d.durationSec = parseDurationSec(m[1].str());
            } else if (std::regex_search(card, m, durTextRe) && m.size() > 1) {
                d.durationSec = parseDurationSec(m[1].str());
            }
            if (d.detailUrl.empty()) d.detailUrl = effectiveRef;

            const std::string dedupKey = d.trackId + "|" + foldForMatch(d.artist + "|" + d.title);
            if (seenKeys.insert(dedupKey).second) {
                drafts.push_back(std::move(d));
            }
        }
    }

    if (drafts.empty()) return tracks;

    const size_t resolveLimit = std::min<size_t>(drafts.size(), 24);

    // 3a. Batch lookup streaming tokens via /api/external/track/filezmeta for drafts without direct URLs
    std::vector<std::string> batchIds;
    std::unordered_map<std::string, size_t> idToDraftIdx;
    for (size_t i = 0; i < resolveLimit; ++i) {
        if (drafts[i].directStreamUrl.empty() && drafts[i].playJsonUrl.empty() && !drafts[i].trackId.empty()) {
            batchIds.push_back(drafts[i].trackId);
            idToDraftIdx[drafts[i].trackId] = i;
        }
    }
    if (!batchIds.empty()) {
        try {
            json payload = {
                { "trackIds", batchIds },
                { "subscription", false }
            };
            std::vector<std::string> headers = {
                "Accept: application/json",
                "Referer: https://zaycev.net/",
                "Origin: https://zaycev.net"
            };
            if (!cookie.empty()) {
                headers.push_back("Cookie: " + cookie);
            }
            const HttpResponse metaRes = HttpClient::postJson(
                "https://zaycev.net/api/external/track/filezmeta",
                payload.dump(),
                headers,
                6000
            );
            if (metaRes.ok()) {
                const auto mj = json::parse(metaRes.text());
                const json* tracksNode = nullptr;
                if (mj.is_object() && mj.contains("tracks")) tracksNode = &mj["tracks"];
                else if (mj.is_array()) tracksNode = &mj;

                if (tracksNode && tracksNode->is_array()) {
                    for (const auto& item : *tracksNode) {
                        if (!item.is_object()) continue;
                        std::string tid = jsonStr(item, "id");
                        if (tid.empty()) tid = jsonStr(item, "trackId");
                        const auto mapIt = idToDraftIdx.find(tid);
                        if (mapIt == idToDraftIdx.end()) continue;
                        ZaycevDraft& dr = drafts[mapIt->second];

                        const std::string dl = decodeHtmlEntities(jsonStr(item, "download"));
                        const std::string st = decodeHtmlEntities(jsonStr(item, "streaming"));
                        const std::string direct = decodeHtmlEntities(jsonStr(item, "url"));
                        if (!direct.empty() && direct.find(".mp3") != std::string::npos) {
                            dr.directStreamUrl = resolveUrl(origin, direct);
                        } else if (!st.empty()) {
                            if (st.rfind("http", 0) == 0 && st.find(".mp3") != std::string::npos) {
                                dr.directStreamUrl = st;
                            } else if (st.find(".json") != std::string::npos || st.find('/') != std::string::npos) {
                                dr.playJsonUrl = resolveUrl(origin, st);
                            } else {
                                dr.playJsonUrl = "https://zaycev.net/api/external/track/play/" + HttpClient::urlEncode(st);
                            }
                        } else if (!dl.empty()) {
                            if (dl.find(".mp3") != std::string::npos) {
                                dr.directStreamUrl = resolveUrl(origin, dl);
                            } else {
                                dr.playJsonUrl = resolveUrl(origin, dl);
                            }
                        }
                    }
                }
            }
        } catch (...) {
        }
    }

    // 3b. Resolve play JSON endpoints in parallel
    std::vector<size_t> toResolve;
    for (size_t i = 0; i < resolveLimit; ++i) {
        if (drafts[i].directStreamUrl.empty()) {
            if (drafts[i].playJsonUrl.empty() && !drafts[i].trackId.empty()) {
                drafts[i].playJsonUrl = "https://zaycev.net/api/external/track/play/" + drafts[i].trackId;
            }
            if (!drafts[i].playJsonUrl.empty()) {
                toResolve.push_back(i);
            }
        }
    }
    if (!toResolve.empty()) {
        std::atomic<size_t> cursor{ 0 };
        const size_t workersN = std::min<size_t>(6, toResolve.size());
        std::vector<std::future<void>> workers;
        workers.reserve(workersN);
        for (size_t w = 0; w < workersN; ++w) {
            workers.push_back(std::async(std::launch::async, [&]() {
                while (true) {
                    const size_t k = cursor.fetch_add(1);
                    if (k >= toResolve.size()) break;
                    ZaycevDraft& d = drafts[toResolve[k]];
                    const HttpResponse pr = HttpClient::get(d.playJsonUrl, 4500, d.detailUrl, cookie);
                    if (pr.ok()) {
                        const std::string resolved = extractZaycevUrlFromPlayResponse(pr.text(), origin);
                        if (!resolved.empty()) {
                            d.directStreamUrl = resolved;
                        }
                    }
                }
            }));
        }
        for (auto& wf : workers) wf.get();
    }

    std::unordered_set<std::string> seenUrls;
    for (size_t i = 0; i < drafts.size(); ++i) {
        const auto& d = drafts[i];
        if (d.directStreamUrl.empty() || !isValidStreamUrlSyntax(d.directStreamUrl)) continue;
        if (!seenUrls.insert(d.directStreamUrl).second) continue;

        TrackMetadata t;
        t.id = d.trackId.empty()
            ? ("zaycev-" + std::to_string(std::hash<std::string>{}(d.directStreamUrl)))
            : ("zaycev-" + d.trackId);
        t.source = "zaycev";
        t.sourceLabel = "zaycev.net";
        t.sourceUrl = d.detailUrl.empty() ? effectiveRef : d.detailUrl;
        t.streamUrl = d.directStreamUrl;
        t.httpCookie = cookie;
        t.artist = d.artist.empty() ? "zaycev.net" : d.artist;
        t.title = d.title.empty() ? "Unknown Track" : d.title;
        t.album = "zaycev.net";
        t.year = "—";
        t.durationSec = d.durationSec;
        t.artworkUrl = d.artworkUrl;
        t.format = formatFromFilename(d.directStreamUrl);
        t.bitrate = "Full · " + t.format;
        t.isFullTrack = true;

        std::string extLower = t.format;
        std::transform(extLower.begin(), extLower.end(), extLower.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        t.rawFilename = t.artist + " - " + t.title + "." + extLower;
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;
        tracks.push_back(std::move(t));
        if (tracks.size() >= 60) break;
    }
    return tracks;
}

SourceResult searchZaycevNet(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "zaycev.net";
    sr.requiresUrlProbe = true;
    sr.referer = "https://zaycev.net/";

    const std::string trimmed = trimCopy(query);
    if (trimmed.empty()) return sr;
    const std::string encoded = HttpClient::urlEncode(trimmed);

    HttpResponse res = HttpClient::get(
        "https://zaycev.net/search?query_search=" + encoded,
        7500,
        sr.referer
    );
    if (!res.ok() ||
        (res.text().find("musicset-track") == std::string::npos &&
         res.text().find("__NEXT_DATA__") == std::string::npos)) {
        const HttpResponse alt = HttpClient::get(
            "https://zaycev.net/search.html?query_search=" + encoded,
            7500,
            sr.referer
        );
        if (alt.ok()) {
            res = alt;
        }
    }
    if (!res.ok()) return sr;

    sr.cookie = res.setCookie;
    sr.tracks = parseZaycevHtmlAndResolve("https://zaycev.net/", res.text(), sr.cookie, customRules);
    return sr;
}

// 15b. DLE data-track catalogs (mp3uk.net, muzrecord.com)
std::vector<TrackMetadata> parseDleDataTrackHtml(
    const std::string& html,
    const std::string& origin,
    const std::string& sourceId,
    const std::string& sourceLabel,
    const std::vector<std::string>& customRules
) {
    std::vector<TrackMetadata> tracks;
    if (html.empty()) return tracks;

    static const std::regex attrTrackRe(
        R"re(data-track\s*=\s*["']([^"']+)["'])re",
        std::regex_constants::icase
    );
    static const std::regex attrTitleRe(
        R"re(data-title\s*=\s*["']([^"']+)["'])re",
        std::regex_constants::icase
    );
    static const std::regex attrArtistRe(
        R"re(data-artist\s*=\s*["']([^"']+)["'])re",
        std::regex_constants::icase
    );
    static const std::regex attrImgRe(
        R"re(data-img\s*=\s*["']([^"']+)["'])re",
        std::regex_constants::icase
    );
    static const std::regex durRe(R"(\b(\d{1,2}:\d{2})\b)");

    std::unordered_set<std::string> seenUrls;
    size_t pos = 0;
    while (pos < html.size() && tracks.size() < 60) {
        const size_t hit = findAsciiNoCase(html, "data-track", pos);
        if (hit == std::string::npos) break;

        size_t tagStart = html.rfind('<', hit);
        if (tagStart == std::string::npos || hit - tagStart > 1200) {
            tagStart = (hit > 320) ? (hit - 320) : 0;
        }
        size_t tagEnd = html.find('>', hit);
        if (tagEnd == std::string::npos || tagEnd - tagStart > 1800) {
            tagEnd = std::min(html.size(), hit + 700);
        }
        const size_t cardEnd = std::min(html.size(), tagEnd + 700);
        pos = hit + 10;

        const std::string tag = html.substr(tagStart, tagEnd - tagStart + 1);
        const std::string card = html.substr(tagStart, cardEnd - tagStart);

        std::smatch tm;
        if (!std::regex_search(tag, tm, attrTrackRe) || tm.size() < 2) continue;
        const std::string rawStream = decodeHtmlEntities(tm[1].str());
        const std::string streamUrl = resolveUrl(origin, rawStream);
        if (!isValidStreamUrlSyntax(streamUrl) || !seenUrls.insert(streamUrl).second) continue;

        std::string title;
        std::string artist;
        std::string artwork;
        std::smatch m;
        if (std::regex_search(tag, m, attrTitleRe) && m.size() > 1) {
            title = cleanScrapedText(m[1].str());
        }
        if (std::regex_search(tag, m, attrArtistRe) && m.size() > 1) {
            artist = cleanScrapedText(m[1].str());
        }
        if (std::regex_search(tag, m, attrImgRe) && m.size() > 1) {
            artwork = resolveUrl(origin, decodeHtmlEntities(m[1].str()));
        }
        if (title.empty()) continue;
        if (artist.empty()) artist = sourceLabel;

        int durationSec = 0;
        if (std::regex_search(card, m, durRe) && m.size() > 1) {
            durationSec = parseDurationSec(m[1].str());
        }

        TrackMetadata t;
        t.id = sourceId + "-" + std::to_string(std::hash<std::string>{}(streamUrl));
        t.source = sourceId;
        t.sourceLabel = sourceLabel;
        t.sourceUrl = origin + "/";
        t.streamUrl = streamUrl;
        t.artist = artist;
        t.title = title;
        t.album = sourceLabel;
        t.year = "—";
        t.durationSec = durationSec;
        t.artworkUrl = artwork;
        t.format = formatFromFilename(streamUrl);
        t.bitrate = "Full · " + t.format;
        t.isFullTrack = true;

        std::string extLower = t.format;
        std::transform(extLower.begin(), extLower.end(), extLower.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        t.rawFilename = t.artist + " - " + t.title + "." + extLower;
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;
        tracks.push_back(std::move(t));
    }

    if (tracks.empty()) {
        tracks = parseHtmlCatalogTracks(html, origin, sourceId, sourceLabel, customRules);
    }
    return tracks;
}

SourceResult searchMp3Uk(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "mp3uk.net";
    sr.requiresUrlProbe = true;
    sr.referer = "https://mp3uk.net/";
    const std::string trimmed = trimCopy(query);
    if (trimmed.empty()) return sr;

    const std::string form = "do=search&subaction=search&story=" + HttpClient::urlEncode(trimmed);
    HttpResponse res = HttpClient::postForm(
        "https://mp3uk.net/index.php?do=search",
        form,
        { "Origin: https://mp3uk.net" },
        7500,
        sr.referer
    );
    if (!res.ok() || res.text().find("data-track") == std::string::npos) {
        const HttpResponse alt = HttpClient::get(
            "https://mp3uk.net/index.php?do=search&subaction=search&story=" + HttpClient::urlEncode(trimmed),
            7000,
            sr.referer
        );
        if (alt.ok()) res = alt;
    }
    if (!res.ok()) return sr;

    sr.cookie = res.setCookie;
    sr.tracks = parseDleDataTrackHtml(res.text(), "https://mp3uk.net", "mp3uk", "mp3uk.net", customRules);
    for (auto& t : sr.tracks) {
        t.httpCookie = sr.cookie;
    }
    return sr;
}

SourceResult searchMuzrecord(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "muzrecord.com";
    sr.requiresUrlProbe = true;
    sr.referer = "https://muzrecord.com/";
    const std::string trimmed = trimCopy(query);
    if (trimmed.empty()) return sr;

    const std::string form = "do=search&subaction=search&story=" + HttpClient::urlEncode(trimmed);
    HttpResponse res = HttpClient::postForm(
        "https://muzrecord.com/index.php?do=search",
        form,
        { "Origin: https://muzrecord.com" },
        7500,
        sr.referer
    );
    if (!res.ok() || res.text().find("data-track") == std::string::npos) {
        const HttpResponse alt = HttpClient::get(
            "https://muzrecord.com/index.php?do=search&subaction=search&story=" + HttpClient::urlEncode(trimmed),
            7000,
            sr.referer
        );
        if (alt.ok()) res = alt;
    }
    if (!res.ok()) return sr;

    sr.cookie = res.setCookie;
    sr.tracks = parseDleDataTrackHtml(res.text(), "https://muzrecord.com", "muzrecord", "muzrecord.com", customRules);
    for (auto& t : sr.tracks) {
        t.httpCookie = sr.cookie;
    }
    return sr;
}

// 15c. lmusic.kz (c-card-mp3 with /api/stream/{id})
SourceResult searchLmusicKz(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "lmusic.kz";
    sr.requiresUrlProbe = true;
    sr.referer = "https://lmusic.kz/";
    const std::string trimmed = trimCopy(query);
    if (trimmed.empty()) return sr;

    const std::string searchUrl = "https://lmusic.kz/search?q=" + HttpClient::urlEncode(trimmed);
    const HttpResponse res = HttpClient::get(searchUrl, 7500, sr.referer);
    if (!res.ok()) return sr;

    sr.cookie = res.setCookie;
    const std::string html = res.text();
    const std::string origin = "https://lmusic.kz";

    static const std::regex idRe(R"re(data-mp3_id\s*=\s*["'](\d+)["'])re", std::regex_constants::icase);
    static const std::regex artistRe(R"re(data-artist_name\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex songRe(R"re(data-song_name\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex coverRe(R"re(data-cover_url\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex urlRe(R"re(data-url\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex srcRe(R"re(data-src_url\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex dlRe(R"re(data-download_url\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex durRe(R"re(c-card-mp3__duration[^>]*>\s*(\d{1,2}:\d{2}))re", std::regex_constants::icase);

    std::unordered_set<std::string> seenUrls;
    size_t pos = 0;
    while (pos < html.size() && sr.tracks.size() < 60) {
        const size_t hit = html.find("c-card-mp3 ", pos);
        const size_t hitQuote = html.find("c-card-mp3\"", pos);
        size_t cardPos = hit;
        if (hitQuote != std::string::npos && (cardPos == std::string::npos || hitQuote < cardPos)) {
            cardPos = hitQuote;
        }
        if (cardPos == std::string::npos) break;

        size_t openEnd = html.find('>', cardPos);
        if (openEnd == std::string::npos) break;
        const size_t nextCard = html.find("c-card-mp3 js-item-mp3", cardPos + 20);
        const size_t cardEnd = std::min(
            html.size(),
            (nextCard != std::string::npos && nextCard - cardPos < 2600) ? nextCard : (cardPos + 2400)
        );
        pos = cardPos + 20;

        const std::string tag = html.substr(cardPos, openEnd - cardPos + 1);
        const std::string card = html.substr(cardPos, cardEnd - cardPos);

        std::string streamUrl;
        std::smatch m;
        if (std::regex_search(tag, m, srcRe) && m.size() > 1) {
            streamUrl = resolveUrl(origin, decodeHtmlEntities(m[1].str()));
        } else if (std::regex_search(tag, m, dlRe) && m.size() > 1) {
            streamUrl = resolveUrl(origin, decodeHtmlEntities(m[1].str()));
        } else if (std::regex_search(tag, m, idRe) && m.size() > 1) {
            streamUrl = origin + "/api/stream/" + m[1].str();
        }
        if (!isValidStreamUrlSyntax(streamUrl) || !seenUrls.insert(streamUrl).second) continue;

        std::string title;
        std::string artist;
        std::string artwork;
        std::string detailUrl = searchUrl;
        std::string trackId;

        if (std::regex_search(tag, m, songRe) && m.size() > 1) title = cleanScrapedText(m[1].str());
        if (std::regex_search(tag, m, artistRe) && m.size() > 1) artist = cleanScrapedText(m[1].str());
        if (std::regex_search(tag, m, coverRe) && m.size() > 1) artwork = resolveUrl(origin, decodeHtmlEntities(m[1].str()));
        if (std::regex_search(tag, m, urlRe) && m.size() > 1) detailUrl = resolveUrl(origin, decodeHtmlEntities(m[1].str()));
        if (std::regex_search(tag, m, idRe) && m.size() > 1) trackId = m[1].str();
        if (title.empty()) continue;
        if (artist.empty()) artist = "lmusic.kz";

        int durationSec = 0;
        if (std::regex_search(card, m, durRe) && m.size() > 1) {
            durationSec = parseDurationSec(m[1].str());
        }

        TrackMetadata t;
        t.id = trackId.empty()
            ? ("lmusic-" + std::to_string(std::hash<std::string>{}(streamUrl)))
            : ("lmusic-" + trackId);
        t.source = "lmusic";
        t.sourceLabel = "lmusic.kz";
        t.sourceUrl = detailUrl;
        t.streamUrl = streamUrl;
        t.httpCookie = sr.cookie;
        t.artist = artist;
        t.title = title;
        t.album = "lmusic.kz";
        t.year = "—";
        t.durationSec = durationSec;
        t.artworkUrl = artwork;
        t.format = "MP3";
        t.bitrate = "Full · MP3";
        t.isFullTrack = true;
        t.rawFilename = t.artist + " - " + t.title + ".mp3";
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;
        sr.tracks.push_back(std::move(t));
    }
    return sr;
}

// 15d. mp3bob.ru (DLE catalog with data-url-hq for full tracks, skipping *_sample.mp3)
SourceResult searchMp3Bob(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "mp3bob.ru";
    sr.requiresUrlProbe = true;
    sr.referer = "https://mp3bob.ru/";
    const std::string trimmed = trimCopy(query);
    if (trimmed.empty()) return sr;

    const std::string form = "do=search&subaction=search&story=" + HttpClient::urlEncode(trimmed);
    HttpResponse res = HttpClient::postForm(
        "https://mp3bob.ru/index.php?do=search",
        form,
        { "Origin: https://mp3bob.ru" },
        7500,
        sr.referer
    );
    if (!res.ok() || res.text().find("data-url-hq") == std::string::npos) {
        const HttpResponse alt = HttpClient::get(
            "https://mp3bob.ru/?do=search&subaction=search&story=" + HttpClient::urlEncode(trimmed),
            7000,
            sr.referer
        );
        if (alt.ok() && alt.text().find("data-url-hq") != std::string::npos) {
            res = alt;
        }
    }
    if (!res.ok()) return sr;

    sr.cookie = res.setCookie;
    const std::string html = res.text();
    const std::string origin = "https://mp3bob.ru";

    static const std::regex hqRe(R"re(data-url-hq\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex fallbackUrlRe(R"re(data-url\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex titleRe(R"re(class\s*=\s*["'][^"']*song_nazv[^"']*["'][^>]*>([\s\S]{1,220}?)</span>)re", std::regex_constants::icase);
    static const std::regex artistRe(R"re(class\s*=\s*["'][^"']*song_artist[^"']*["'][^>]*>([\s\S]{1,220}?)</span>)re", std::regex_constants::icase);
    static const std::regex detailRe(R"re(href\s*=\s*["']([^"']*/news/[^"']+)["'])re", std::regex_constants::icase);
    static const std::regex durRe(R"(\b(\d{1,2}:\d{2})\b)");

    std::unordered_set<std::string> seenUrls;
    size_t pos = 0;
    while (pos < html.size() && sr.tracks.size() < 60) {
        const size_t hit = html.find("class=\"song-item\"", pos);
        if (hit == std::string::npos) break;
        const size_t nextHit = html.find("class=\"song-item\"", hit + 17);
        const size_t cardEnd = std::min(
            html.size(),
            (nextHit != std::string::npos && nextHit - hit < 2200) ? nextHit : (hit + 1800)
        );
        pos = hit + 17;

        const std::string card = html.substr(hit, cardEnd - hit);
        std::string rawStream;
        std::smatch m;
        if (std::regex_search(card, m, hqRe) && m.size() > 1) {
            rawStream = decodeHtmlEntities(m[1].str());
        } else if (std::regex_search(card, m, fallbackUrlRe) && m.size() > 1) {
            const std::string cand = decodeHtmlEntities(m[1].str());
            if (cand.find("_sample.") == std::string::npos) {
                rawStream = cand;
            }
        }
        if (rawStream.empty()) continue;

        const std::string streamUrl = resolveUrl(origin, rawStream);
        if (!isValidStreamUrlSyntax(streamUrl) || !seenUrls.insert(streamUrl).second) continue;

        std::string title;
        std::string artist;
        std::string detailUrl = sr.referer;
        if (std::regex_search(card, m, titleRe) && m.size() > 1) title = cleanScrapedText(stripHtmlTags(m[1].str()));
        if (std::regex_search(card, m, artistRe) && m.size() > 1) artist = cleanScrapedText(stripHtmlTags(m[1].str()));
        if (std::regex_search(card, m, detailRe) && m.size() > 1) detailUrl = resolveUrl(origin, decodeHtmlEntities(m[1].str()));
        if (title.empty()) continue;
        if (artist.empty()) artist = "mp3bob.ru";

        int durationSec = 0;
        if (std::regex_search(card, m, durRe) && m.size() > 1) {
            durationSec = parseDurationSec(m[1].str());
        }

        TrackMetadata t;
        t.id = "mp3bob-" + std::to_string(std::hash<std::string>{}(streamUrl));
        t.source = "mp3bob";
        t.sourceLabel = "mp3bob.ru";
        t.sourceUrl = detailUrl;
        t.streamUrl = streamUrl;
        t.httpCookie = sr.cookie;
        t.artist = artist;
        t.title = title;
        t.album = "mp3bob.ru";
        t.year = "—";
        t.durationSec = durationSec;
        t.format = formatFromFilename(streamUrl);
        t.bitrate = "HQ · " + t.format;
        t.isFullTrack = true;

        std::string extLower = t.format;
        std::transform(extLower.begin(), extLower.end(), extLower.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        t.rawFilename = t.artist + " - " + t.title + "." + extLower;
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;
        sr.tracks.push_back(std::move(t));
    }
    return sr;
}

// 15e. populars-music.ru (vk-track-item / data-track-url catalog)
SourceResult searchPopularsMusic(const std::string& query, const std::vector<std::string>& customRules) {
    SourceResult sr;
    sr.label = "populars-music.ru";
    sr.requiresUrlProbe = true;
    sr.referer = "https://populars-music.ru/";
    const std::string trimmed = trimCopy(query);
    if (trimmed.empty()) return sr;

    const std::string url =
        "https://populars-music.ru/index.php?do=search&subaction=search&story=" + HttpClient::urlEncode(trimmed);
    const HttpResponse res = HttpClient::get(url, 7500, sr.referer);
    if (!res.ok()) return sr;

    sr.cookie = res.setCookie;
    const std::string html = res.text();
    const std::string origin = "https://populars-music.ru";

    static const std::regex trackUrlRe(R"re(data-track-url\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex trackTitleRe(R"re(data-track-title\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex trackArtistRe(R"re(data-track-artist\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex trackCoverRe(R"re(data-track-cover\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex durRe(R"(\b(\d{1,2}:\d{2})\b)");

    std::unordered_set<std::string> seenUrls;
    size_t pos = 0;
    while (pos < html.size() && sr.tracks.size() < 60) {
        const size_t hit = findAsciiNoCase(html, "data-track-url", pos);
        if (hit == std::string::npos) break;

        size_t tagStart = html.rfind('<', hit);
        if (tagStart == std::string::npos || hit - tagStart > 1000) {
            tagStart = (hit > 240) ? (hit - 240) : 0;
        }
        size_t tagEnd = html.find('>', hit);
        if (tagEnd == std::string::npos || tagEnd - tagStart > 2200) {
            tagEnd = std::min(html.size(), hit + 900);
        }
        const size_t cardEnd = std::min(html.size(), tagEnd + 900);
        pos = hit + 14;

        const std::string tag = html.substr(tagStart, tagEnd - tagStart + 1);
        const std::string card = html.substr(tagStart, cardEnd - tagStart);

        std::smatch m;
        if (!std::regex_search(tag, m, trackUrlRe) || m.size() < 2) continue;
        const std::string streamUrl = resolveUrl(origin, decodeHtmlEntities(m[1].str()));
        if (!isValidStreamUrlSyntax(streamUrl) || !seenUrls.insert(streamUrl).second) continue;

        std::string title;
        std::string artist;
        std::string artwork;
        if (std::regex_search(tag, m, trackTitleRe) && m.size() > 1) title = cleanScrapedText(m[1].str());
        if (std::regex_search(tag, m, trackArtistRe) && m.size() > 1) artist = cleanScrapedText(m[1].str());
        if (std::regex_search(tag, m, trackCoverRe) && m.size() > 1) {
            const std::string rawCov = decodeHtmlEntities(m[1].str());
            if (rawCov.find("no-image") == std::string::npos) {
                artwork = resolveUrl(origin, rawCov);
            }
        }
        if (title.empty()) continue;
        if (artist.empty()) artist = "populars-music.ru";

        int durationSec = 0;
        if (std::regex_search(card, m, durRe) && m.size() > 1) {
            durationSec = parseDurationSec(m[1].str());
        }

        TrackMetadata t;
        t.id = "popmus-" + std::to_string(std::hash<std::string>{}(streamUrl));
        t.source = "popmus";
        t.sourceLabel = "populars-music.ru";
        t.sourceUrl = origin + "/";
        t.streamUrl = streamUrl;
        t.httpCookie = sr.cookie;
        t.artist = artist;
        t.title = title;
        t.album = "populars-music.ru";
        t.year = "—";
        t.durationSec = durationSec;
        t.artworkUrl = artwork;
        t.format = formatFromFilename(streamUrl);
        t.bitrate = "Full · " + t.format;
        t.isFullTrack = true;

        std::string extLower = t.format;
        std::transform(extLower.begin(), extLower.end(), extLower.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        t.rawFilename = t.artist + " - " + t.title + "." + extLower;
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;
        sr.tracks.push_back(std::move(t));
    }
    return sr;
}

// 16. Wave (Shazam Top 200 Chart + Full-Track Matching)
std::string cleanWaveTrackTitleForSearch(const std::string& rawTitle) {
    static const std::regex featParenRe(
        R"(\s*[\[(][^\]\)]*(?:feat\.?|ft\.?|with\b|single version|radio edit|album version|explicit|clean|remaster|from\b|bonus track)[^\]\)]*[\])])",
        std::regex_constants::icase
    );
    static const std::regex featTailRe(
        R"(\s+(?:feat\.?|ft\.?)\s+.*$)",
        std::regex_constants::icase
    );
    std::string out = std::regex_replace(rawTitle, featParenRe, "");
    out = std::regex_replace(out, featTailRe, "");
    out = trimCopy(collapseAsciiSpaces(out));
    return out.empty() ? trimCopy(rawTitle) : out;
}

std::string extractPrimaryArtistForSearch(const std::string& rawArtist) {
    std::string s = trimCopy(rawArtist);
    for (const char* sep : { ",", " & ", " feat.", " feat ", " ft.", " ft ", " x ", " X ", " / " }) {
        const size_t pos = findAsciiNoCase(s, sep, 0);
        if (pos != std::string::npos && pos >= 2) {
            s = trimCopy(s.substr(0, pos));
        }
    }
    return s.empty() ? trimCopy(rawArtist) : s;
}

void splitArtistTitleFromChartLine(const std::string& line, std::string& outArtist, std::string& outTitle) {
    const std::string clean = cleanScrapedText(line);
    size_t sep = clean.find(" - ");
    size_t sepLen = 3;
    if (sep == std::string::npos) {
        sep = clean.find(" \xE2\x80\x94 "); // UTF-8 em dash " — "
        sepLen = 5;
    }
    if (sep == std::string::npos) {
        sep = clean.find(" \xE2\x80\x93 "); // UTF-8 en dash " – "
        sepLen = 5;
    }
    if (sep != std::string::npos && sep > 0 && sep + sepLen < clean.size()) {
        outArtist = trimCopy(clean.substr(0, sep));
        outTitle = trimCopy(clean.substr(sep + sepLen));
    } else {
        outArtist = "Various Artists";
        outTitle = clean;
    }
}

TrackMetadata makeWaveTrackEntry(
    int rank,
    const std::string& region,
    const std::string& artist,
    const std::string& title,
    const std::string& chartLabel,
    const std::string& shazamRefUrl,
    const std::string& artworkUrl,
    int approxDurationSec,
    const std::vector<std::string>& customRules
) {
    TrackMetadata t;
    t.chartRank = rank;
    t.id = "wave-" + region + "-" + std::to_string(rank) + "-" +
           std::to_string(std::hash<std::string>{}(artist + "|" + title));
    t.source = "wave";
    t.sourceLabel = chartLabel;
    t.sourceUrl = shazamRefUrl;
    t.artist = artist.empty() ? "Unknown Artist" : artist;
    t.title = title.empty() ? "Unknown Track" : title;
    t.album = chartLabel;
    t.year = "—";
    t.durationSec = approxDurationSec;
    t.format = "MP3";
    t.bitrate = "Full · MP3";
    t.isFullTrack = true;
    t.artworkUrl = artworkUrl;
    t.waveResolveState = 0;

    t.rawFilename = t.artist + " - " + t.title + ".mp3";
    const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
    t.cleanFilename = san.cleaned;
    t.removedAds = san.removedFragments;
    return t;
}

std::vector<TrackMetadata> parseKworbChartHtml(
    const std::string& html,
    const std::string& region,
    const std::string& chartLabel,
    const std::string& shazamRefUrl,
    const std::vector<std::string>& customRules
) {
    std::vector<TrackMetadata> tracks;
    if (html.empty()) return tracks;

    static const std::regex rowRe(
        R"re(<tr[^>]*>\s*<td[^>]*>\s*(\d{1,3})\s*</td>[\s\S]*?<td[^>]*class\s*=\s*["'][^"']*mp text[^"']*["'][^>]*>\s*<div>([\s\S]*?)</div>\s*</td>)re",
        std::regex_constants::icase
    );
    auto it = std::sregex_iterator(html.begin(), html.end(), rowRe);
    auto end = std::sregex_iterator();
    for (; it != end; ++it) {
        const auto& m = *it;
        int rank = 0;
        try {
            rank = std::stoi(m[1].str());
        } catch (...) {
            continue;
        }
        const std::string text = decodeHtmlEntities(stripHtmlTags(m[2].str()));
        if (text.empty()) continue;

        std::string artist;
        std::string title;
        splitArtistTitleFromChartLine(text, artist, title);
        if (title.empty()) continue;

        tracks.push_back(makeWaveTrackEntry(
            rank,
            region,
            artist,
            title,
            chartLabel,
            shazamRefUrl,
            "",
            0,
            customRules
        ));
        if (tracks.size() >= 200) break;
    }
    return tracks;
}

std::vector<TrackMetadata> parseDirectShazamChartHtml(
    const std::string& html,
    const std::string& region,
    const std::string& chartLabel,
    const std::string& shazamRefUrl,
    const std::vector<std::string>& customRules
) {
    std::vector<TrackMetadata> tracks;
    if (html.empty()) return tracks;

    const auto blocks = extractScriptBlocksByMarker(html, "__next_data__");
    for (const auto& block : blocks) {
        if (block.empty()) continue;
        try {
            const auto j = json::parse(block);
            std::unordered_set<std::string> seen;
            int nextRank = 1;
            std::function<void(const json&)> walk = [&](const json& node) {
                if (tracks.size() >= 200) return;
                if (node.is_array()) {
                    for (const auto& el : node) {
                        walk(el);
                        if (tracks.size() >= 200) break;
                    }
                    return;
                }
                if (!node.is_object()) return;

                std::string title;
                std::string artist;
                if (node.contains("attributes") && node["attributes"].is_object()) {
                    const auto& attr = node["attributes"];
                    title = cleanScrapedText(jsonStr(attr, "name"));
                    artist = cleanScrapedText(jsonStr(attr, "artistName"));
                }
                if (title.empty()) {
                    title = cleanScrapedText(jsonStr(node, "title"));
                    if (artist.empty()) artist = cleanScrapedText(jsonStr(node, "subtitle"));
                    if (artist.empty()) artist = cleanScrapedText(jsonStr(node, "artistName"));
                }
                if (!title.empty() && !artist.empty() &&
                    (node.contains("share") || node.contains("hub") || node.contains("url") || node.contains("attributes"))) {
                    const std::string key = foldForMatch(artist + "|" + title);
                    if (seen.insert(key).second) {
                        tracks.push_back(makeWaveTrackEntry(
                            nextRank++,
                            region,
                            artist,
                            title,
                            chartLabel,
                            shazamRefUrl,
                            "",
                            0,
                            customRules
                        ));
                    }
                }
                for (auto kv = node.begin(); kv != node.end(); ++kv) {
                    if (kv.value().is_object() || kv.value().is_array()) {
                        walk(kv.value());
                        if (tracks.size() >= 200) break;
                    }
                }
            };
            walk(j);
            if (!tracks.empty()) return tracks;
        } catch (...) {
        }
    }
    return tracks;
}

std::vector<TrackMetadata> parseAppleMarketingFeed(
    const std::string& body,
    const std::string& region,
    const std::string& chartLabel,
    const std::string& shazamRefUrl,
    const std::vector<std::string>& customRules
) {
    std::vector<TrackMetadata> tracks;
    if (body.empty()) return tracks;
    try {
        const auto j = json::parse(body);
        if (!j.is_object() || !j.contains("feed") || !j["feed"].contains("results")) return tracks;
        const auto& arr = j["feed"]["results"];
        if (!arr.is_array()) return tracks;
        int rank = 1;
        for (const auto& item : arr) {
            if (!item.is_object()) continue;
            const std::string title = cleanScrapedText(jsonStr(item, "name"));
            const std::string artist = cleanScrapedText(jsonStr(item, "artistName"));
            const std::string art = jsonStr(item, "artworkUrl100");
            if (title.empty()) continue;
            tracks.push_back(makeWaveTrackEntry(
                rank++,
                region,
                artist,
                title,
                chartLabel,
                shazamRefUrl,
                art,
                0,
                customRules
            ));
            if (tracks.size() >= 200) break;
        }
    } catch (...) {
    }
    return tracks;
}

std::vector<TrackMetadata> parseDeezerChartFeed(
    const std::string& body,
    const std::string& region,
    const std::string& chartLabel,
    const std::string& shazamRefUrl,
    const std::vector<std::string>& customRules
) {
    std::vector<TrackMetadata> tracks;
    if (body.empty()) return tracks;
    try {
        const auto j = json::parse(body);
        if (!j.is_object() || !j.contains("data") || !j["data"].is_array()) return tracks;
        int rank = 1;
        for (const auto& item : j["data"]) {
            if (!item.is_object()) continue;
            const std::string title = cleanScrapedText(jsonStr(item, "title"));
            std::string artist;
            if (item.contains("artist") && item["artist"].is_object()) {
                artist = cleanScrapedText(jsonStr(item["artist"], "name"));
            }
            std::string art;
            if (item.contains("album") && item["album"].is_object()) {
                art = jsonStr(item["album"], "cover_medium");
            }
            const int dur = jsonInt(item, "duration", 0);
            if (title.empty()) continue;
            tracks.push_back(makeWaveTrackEntry(
                rank++,
                region,
                artist,
                title,
                chartLabel,
                shazamRefUrl,
                art,
                dur,
                customRules
            ));
            if (tracks.size() >= 200) break;
        }
    } catch (...) {
    }
    return tracks;
}

std::vector<TrackMetadata> parseItunesRssFeed(
    const std::string& body,
    const std::string& region,
    const std::string& chartLabel,
    const std::string& refUrl,
    const std::vector<std::string>& customRules
) {
    std::vector<TrackMetadata> tracks;
    if (body.empty()) return tracks;
    try {
        const auto j = json::parse(body);
        if (!j.is_object() || !j.contains("feed") || !j["feed"].contains("entry")) return tracks;
        const auto& arr = j["feed"]["entry"];
        if (!arr.is_array()) return tracks;
        int rank = 1;
        for (const auto& item : arr) {
            if (!item.is_object()) continue;
            std::string title;
            std::string artist;
            std::string art;
            if (item.contains("im:name") && item["im:name"].is_object()) {
                title = cleanScrapedText(jsonStr(item["im:name"], "label"));
            }
            if (item.contains("im:artist") && item["im:artist"].is_object()) {
                artist = cleanScrapedText(jsonStr(item["im:artist"], "label"));
            }
            if (item.contains("im:image") && item["im:image"].is_array() && !item["im:image"].empty()) {
                art = jsonStr(item["im:image"].back(), "label");
            }
            if (title.empty()) continue;
            tracks.push_back(makeWaveTrackEntry(
                rank++,
                region,
                artist,
                title,
                chartLabel,
                refUrl,
                art,
                0,
                customRules
            ));
            if (tracks.size() >= 200) break;
        }
    } catch (...) {
    }
    return tracks;
}

std::vector<TrackMetadata> fetchWaveChartImpl(
    const std::string& regionIn,
    const std::vector<std::string>& customRules,
    std::string& outStatusInfo,
    bool english
) {
    const bool isApple = (regionIn.rfind("apple_", 0) == 0);
    if (isApple) {
        std::string subRegion = "world";
        std::string regionNameRu = "Apple Music — Мир";
        std::string regionNameEn = "Apple Music — World";
        std::string appleRefUrl = "https://music.apple.com/us/browse/top-charts";
        const std::string chartLabel = "Apple Music Top 200";

        if (regionIn == "apple_us") {
            subRegion = "us";
            regionNameRu = "Apple Music — Америка";
            regionNameEn = "Apple Music — America";
            appleRefUrl = "https://music.apple.com/us/charts";
        } else if (regionIn == "apple_eu") {
            subRegion = "eu";
            regionNameRu = "Apple Music — Европа";
            regionNameEn = "Apple Music — Europe";
            appleRefUrl = "https://music.apple.com/de/charts";
        } else if (regionIn == "apple_ru") {
            subRegion = "ru";
            regionNameRu = "Apple Music — Россия";
            regionNameEn = "Apple Music — Russia";
            appleRefUrl = "https://music.apple.com/ru/charts";
        }

        std::vector<TrackMetadata> tracks;
        if (subRegion == "world") {
            const HttpResponse wwRes = HttpClient::get("https://kworb.net/apple_songs/", 9000, "https://kworb.net/charts/");
            if (wwRes.ok()) {
                tracks = parseKworbChartHtml(wwRes.text(), regionIn, chartLabel, appleRefUrl, customRules);
            }
            if (tracks.empty()) {
                const HttpResponse apRes = HttpClient::get("https://rss.marketingtools.apple.com/api/v2/us/music/most-played/50/songs.json", 7000, "https://www.apple.com/");
                if (apRes.ok()) {
                    tracks = parseAppleMarketingFeed(apRes.text(), regionIn, "Apple Music Top 50", appleRefUrl, customRules);
                }
            }
        } else if (subRegion == "eu") {
            const HttpResponse deRes = HttpClient::get("https://kworb.net/charts/apple_s/de.html", 8500, "https://kworb.net/charts/");
            const HttpResponse frRes = HttpClient::get("https://kworb.net/charts/apple_s/fr.html", 8500, "https://kworb.net/charts/");
            const auto deTracks = deRes.ok() ? parseKworbChartHtml(deRes.text(), regionIn, chartLabel, appleRefUrl, customRules) : std::vector<TrackMetadata>{};
            const auto frTracks = frRes.ok() ? parseKworbChartHtml(frRes.text(), regionIn, chartLabel, appleRefUrl, customRules) : std::vector<TrackMetadata>{};

            std::unordered_set<std::string> seen;
            int rank = 1;
            const size_t maxLen = std::max(deTracks.size(), frTracks.size());
            for (size_t idx = 0; idx < maxLen && tracks.size() < 200; ++idx) {
                if (idx < deTracks.size()) {
                    auto t = deTracks[idx];
                    const std::string k = foldForMatch(t.artist + "|" + t.title);
                    if (seen.insert(k).second) {
                        t.chartRank = rank++;
                        tracks.push_back(std::move(t));
                    }
                }
                if (idx < frTracks.size() && tracks.size() < 200) {
                    auto t = frTracks[idx];
                    const std::string k = foldForMatch(t.artist + "|" + t.title);
                    if (seen.insert(k).second) {
                        t.chartRank = rank++;
                        tracks.push_back(std::move(t));
                    }
                }
            }
            if (tracks.empty()) {
                const HttpResponse gbRes = HttpClient::get("https://rss.marketingtools.apple.com/api/v2/gb/music/most-played/50/songs.json", 7000, "https://www.apple.com/");
                if (gbRes.ok()) {
                    tracks = parseAppleMarketingFeed(gbRes.text(), regionIn, "Apple Music Top 50", appleRefUrl, customRules);
                }
            }
            if (tracks.empty()) {
                const HttpResponse itDe = HttpClient::get("https://itunes.apple.com/de/rss/topsongs/limit=100/json", 8000, "https://www.apple.com/");
                if (itDe.ok()) {
                    tracks = parseItunesRssFeed(itDe.text(), regionIn, "iTunes Europe Top", appleRefUrl, customRules);
                }
            }
        } else {
            const std::string kwUrl = (subRegion == "ru")
                ? "https://kworb.net/charts/apple_s/ru.html"
                : "https://kworb.net/charts/apple_s/us.html";
            const HttpResponse kwRes = HttpClient::get(kwUrl, 9000, "https://kworb.net/charts/");
            if (kwRes.ok()) {
                tracks = parseKworbChartHtml(kwRes.text(), regionIn, chartLabel, appleRefUrl, customRules);
            }
            if (tracks.empty()) {
                const std::string feedUrl = "https://rss.marketingtools.apple.com/api/v2/" + subRegion + "/music/most-played/50/songs.json";
                const HttpResponse apRes = HttpClient::get(feedUrl, 7000, "https://www.apple.com/");
                if (apRes.ok()) {
                    tracks = parseAppleMarketingFeed(apRes.text(), regionIn, "Apple Music Top 50", appleRefUrl, customRules);
                }
            }
            if (tracks.empty()) {
                const std::string itUrl = "https://itunes.apple.com/" + subRegion + "/rss/topsongs/limit=100/json";
                const HttpResponse itRes = HttpClient::get(itUrl, 8000, "https://www.apple.com/");
                if (itRes.ok()) {
                    tracks = parseItunesRssFeed(itRes.text(), regionIn, "iTunes Top Chart", appleRefUrl, customRules);
                }
            }
        }

        if (tracks.empty()) {
            outStatusInfo = english
                ? "Failed to load Apple Music chart"
                : "Не удалось загрузить чарт Apple Music";
        } else {
            outStatusInfo = english
                ? (regionNameEn + ": " + std::to_string(tracks.size()) + " tracks")
                : (regionNameRu + ": треков " + std::to_string(tracks.size()));
        }
        return tracks;
    }

    const std::string region = (regionIn == "ru" || regionIn == "us") ? regionIn : "world";
    const std::string shazamSlug = (region == "ru") ? "russia" : ((region == "us") ? "united-states" : "world");
    const std::string shazamRefUrl = "https://www.shazam.com/ru-ru/charts/top-200/" + shazamSlug;
    const std::string regionNameRu = (region == "ru") ? "Shazam — Россия" : ((region == "us") ? "Shazam — США" : "Shazam — Мир");
    const std::string regionNameEn = (region == "ru") ? "Shazam — Russia" : ((region == "us") ? "Shazam — USA" : "Shazam — World");
    const std::string chartLabel = "Shazam Top 200";

    std::vector<TrackMetadata> tracks;

    // 1. Primary reliable Shazam Top 200 chart mirror (exact 1..200 Shazam chart ranking)
    const std::string kworbUrl = (region == "ru")
        ? "https://kworb.net/charts/shazam/ru.html"
        : ((region == "us") ? "https://kworb.net/charts/shazam/us.html" : "https://kworb.net/charts/shazam/ww.html");
    const HttpResponse kwRes = HttpClient::get(kworbUrl, 9000, "https://kworb.net/charts/");
    if (kwRes.ok()) {
        tracks = parseKworbChartHtml(kwRes.text(), region, chartLabel, shazamRefUrl, customRules);
    }

    // 2. Fallback: direct Shazam chart page (on residential environments where Fastly allows it)
    if (tracks.empty()) {
        const HttpResponse shRes = HttpClient::get(shazamRefUrl, 9000, "https://www.shazam.com/");
        if (shRes.ok()) {
            tracks = parseDirectShazamChartHtml(shRes.text(), region, chartLabel, shazamRefUrl, customRules);
        }
    }

    // 3. Fallback: Apple Music Most Played / Kworb Apple Worldwide Top 200 / Deezer World Top 100
    if (tracks.empty()) {
        const std::string appleFeedUrl = (region == "ru")
            ? "https://rss.marketingtools.apple.com/api/v2/ru/music/most-played/50/songs.json"
            : "https://rss.marketingtools.apple.com/api/v2/us/music/most-played/50/songs.json";
        const HttpResponse apRes = HttpClient::get(appleFeedUrl, 7000, "https://www.apple.com/");
        if (apRes.ok()) {
            tracks = parseAppleMarketingFeed(apRes.text(), region, "Apple Chart", shazamRefUrl, customRules);
        }
    }
    if (tracks.empty() && region == "world") {
        const HttpResponse apWwRes = HttpClient::get("https://kworb.net/apple_songs/", 8000, "https://kworb.net/");
        if (apWwRes.ok()) {
            tracks = parseKworbChartHtml(apWwRes.text(), region, "Apple Top 200", shazamRefUrl, customRules);
        }
    }
    if (tracks.empty()) {
        const HttpResponse dzRes = HttpClient::get("https://api.deezer.com/chart/0/tracks?limit=100", 8000, "https://www.deezer.com/");
        if (dzRes.ok()) {
            tracks = parseDeezerChartFeed(dzRes.text(), region, "Top Chart", shazamRefUrl, customRules);
        }
    }

    if (tracks.empty()) {
        outStatusInfo = english
            ? "Failed to load Wave chart"
            : "Не удалось загрузить чарт Волны";
    } else {
        outStatusInfo = english
            ? ("Wave (" + regionNameEn + "): " + std::to_string(tracks.size()) + " tracks")
            : ("Волна (" + regionNameRu + "): треков " + std::to_string(tracks.size()));
    }
    return tracks;
}

bool isBadRemixOrCoverVariant(const std::string& origFold, const std::string& candFold) {
    static const char* modifiers[] = {
        "slowed", "reverb", "nightcore", "sped up", "8d audio", "karaoke",
        "instrumental", "minus", "минус", "караоке", "кавер", "cover",
        "tribute", "ringtone", "рингтон", "remix", "ремикс"
    };
    for (const char* mod : modifiers) {
        if (candFold.find(mod) != std::string::npos && origFold.find(mod) == std::string::npos) {
            return true;
        }
    }
    return false;
}

bool resolveFullVersionImpl(
    TrackMetadata& track,
    const std::vector<std::string>& customRules,
    const CancelCheckFn& isCancelled
) {
    auto cancelled = [&]() -> bool {
        return isCancelled && isCancelled();
    };
    if (cancelled()) return false;

    const std::string cleanTitle = cleanWaveTrackTitleForSearch(track.title);
    const std::string primaryArtist = extractPrimaryArtistForSearch(track.artist);
    std::string searchQuery = trimCopy(primaryArtist + " " + cleanTitle);
    if (searchQuery.empty()) return false;

    const auto titleTokens = tokenizeQuery(cleanTitle);
    const auto artistTokens = tokenizeQuery(primaryArtist);
    const std::string origFold = foldForMatch(track.artist + " " + track.title);
    const std::string cleanTitleFold = collapseAsciiSpaces(foldForMatch(cleanTitle));
    const std::string primaryArtistFold = collapseAsciiSpaces(foldForMatch(primaryArtist));

    using SourceFetcherFn = SourceResult(*)(const std::string&, const std::vector<std::string>&);
    const std::vector<SourceFetcherFn> fetchers = {
        searchLmusicKz,
        searchMp3Bob,
        searchPopularsMusic,
        searchMp3Uk,
        searchMuzrecord,
        searchHitmotop,
        searchNmuz,
        searchZaycevNet,
        searchMuzmo,
        searchMuzritm,
        searchPesniCc,
        searchMuzofond,
        searchRuspublic,
        searchMailRu,
        searchMp3Party,
        searchMp3Pm,
        searchSoundCloudFull,
        searchAudiusTracks
    };

    struct ScoredCandidate {
        TrackMetadata track;
        std::string sourceLabel;
        bool requiresProbe = true;
        int score = 0;
    };

    std::mutex candMutex;
    std::vector<ScoredCandidate> scored;

    auto collectFromQuery = [&](const std::string& q, const std::vector<SourceFetcherFn>& fns) {
        std::vector<std::future<void>> workers;
        workers.reserve(fns.size());
        for (SourceFetcherFn fn : fns) {
            workers.push_back(std::async(std::launch::async, [&, fn]() {
                if (cancelled()) return;
                SourceResult sr = fn(q, customRules);
                if (cancelled() || sr.tracks.empty()) return;

                std::vector<ScoredCandidate> local;
                for (auto& c : sr.tracks) {
                    if (!isValidStreamUrlSyntax(c.streamUrl)) continue;
                    // Reject short previews/teasers (< 55 seconds)
                    if (c.durationSec > 0 && c.durationSec < 55) continue;

                    const std::string candTitleFold = collapseAsciiSpaces(foldForMatch(c.title));
                    const std::string candArtistFold = collapseAsciiSpaces(foldForMatch(c.artist));
                    const std::string candHaystack = foldForMatch(c.artist + " " + c.title + " " + c.rawFilename);

                    size_t titleHits = 0;
                    for (const auto& tok : titleTokens) {
                        if (candHaystack.find(tok) != std::string::npos) ++titleHits;
                    }
                    if (!titleTokens.empty() && titleHits * 10 < titleTokens.size() * 6) {
                        continue;
                    }

                    size_t artistHits = 0;
                    for (const auto& tok : artistTokens) {
                        if (candHaystack.find(tok) != std::string::npos) ++artistHits;
                    }
                    if (!artistTokens.empty() && artistHits == 0) {
                        continue;
                    }

                    int sc = static_cast<int>(titleHits * 25 + artistHits * 20);
                    if (!cleanTitleFold.empty() && candTitleFold.find(cleanTitleFold) != std::string::npos) sc += 40;
                    if (!primaryArtistFold.empty() && candArtistFold.find(primaryArtistFold) != std::string::npos) sc += 30;
                    if (c.format == "MP3") sc += 22;
                    else if (c.format == "M4A" || c.format == "FLAC") sc += 10;

                    if (c.durationSec >= 90 && c.durationSec <= 480) sc += 25;
                    else if (c.durationSec >= 55) sc += 10;

                    if (isBadRemixOrCoverVariant(origFold, candHaystack)) {
                        sc -= 60;
                    } else {
                        sc += 15;
                    }

                    if (c.source == "lmusic" || c.source == "mp3bob" || c.source == "popmus" ||
                        c.source == "mp3uk" || c.source == "muzrecord" ||
                        c.source == "hitmotop" || c.source == "nmuz" ||
                        c.source == "zaycev" || c.source == "muzmo") {
                        sc += 8;
                    }

                    ScoredCandidate item;
                    item.track = std::move(c);
                    item.sourceLabel = sr.label;
                    item.requiresProbe = sr.requiresUrlProbe;
                    item.score = sc;
                    local.push_back(std::move(item));
                }

                if (!local.empty()) {
                    std::lock_guard<std::mutex> lock(candMutex);
                    scored.insert(scored.end(), std::make_move_iterator(local.begin()), std::make_move_iterator(local.end()));
                }
            }));
        }
        for (auto& w : workers) w.get();
    };

    collectFromQuery(searchQuery, fetchers);

    // Secondary query passes for portals whose search indexes require shorter or single-field queries
    if (scored.empty() && !cancelled()) {
        std::string altQuery = trimCopy(track.artist + " " + track.title);
        if (altQuery != searchQuery && !altQuery.empty()) {
            collectFromQuery(altQuery, {
                searchLmusicKz, searchMp3Bob, searchPopularsMusic,
                searchMp3Uk, searchMuzrecord, searchHitmotop,
                searchNmuz, searchZaycevNet, searchMuzmo, searchSoundCloudFull
            });
        }
    }
    if (scored.empty() && !cancelled() && cleanTitle.size() >= 3 && cleanTitle != searchQuery) {
        collectFromQuery(cleanTitle, {
            searchLmusicKz, searchMp3Bob, searchPopularsMusic,
            searchMp3Uk, searchMuzrecord, searchHitmotop,
            searchNmuz, searchZaycevNet, searchMuzmo, searchMuzofond, searchPesniCc
        });
    }
    if (scored.empty() && !cancelled() && primaryArtist.size() >= 2 && primaryArtist != searchQuery && primaryArtist != cleanTitle) {
        collectFromQuery(primaryArtist, {
            searchLmusicKz, searchMp3Bob, searchPopularsMusic,
            searchMp3Uk, searchMuzrecord, searchHitmotop, searchZaycevNet
        });
    }

    if (scored.empty() || cancelled()) {
        track.waveResolveState = -1;
        return false;
    }

    std::sort(scored.begin(), scored.end(), [](const ScoredCandidate& a, const ScoredCandidate& b) {
        return a.score > b.score;
    });

    std::unordered_set<std::string> checkedUrls;
    std::unordered_map<std::string, size_t> probesPerSource;
    size_t probesDone = 0;
    for (const auto& cand : scored) {
        if (cancelled()) return false;
        if (!checkedUrls.insert(cand.track.streamUrl).second) continue;

        bool valid = !cand.requiresProbe;
        if (cand.requiresProbe) {
            if (probesPerSource[cand.track.source] >= 3) continue;
            if (probesDone >= 16) break;
            ++probesPerSource[cand.track.source];
            ++probesDone;
            valid = HttpClient::checkAudioUrlValid(
                cand.track.streamUrl,
                4200,
                cand.track.sourceUrl,
                cand.track.httpCookie
            );
        }

        if (valid) {
            track.streamUrl = cand.track.streamUrl;
            track.httpCookie = cand.track.httpCookie;
            if (!cand.track.sourceUrl.empty()) {
                track.sourceUrl = cand.track.sourceUrl;
            }
            if (cand.track.durationSec > 0) {
                track.durationSec = cand.track.durationSec;
            }
            track.format = cand.track.format.empty() ? "MP3" : cand.track.format;
            track.bitrate = cand.track.bitrate.empty() ? ("Full · " + track.format) : cand.track.bitrate;
            if (!cand.track.artworkUrl.empty()) {
                track.artworkUrl = cand.track.artworkUrl;
            }
            track.isFullTrack = true;
            const std::string chartPrefix = (track.sourceLabel.find("Apple") != std::string::npos || track.sourceLabel.find("iTunes") != std::string::npos)
                ? "Apple Music"
                : "Shazam";
            track.sourceLabel = chartPrefix + " · " + (cand.sourceLabel.empty() ? cand.track.sourceLabel : cand.sourceLabel);

            std::string extLower = track.format;
            std::transform(extLower.begin(), extLower.end(), extLower.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            track.rawFilename = track.artist + " - " + track.title + "." + extLower;
            const auto san = Sanitizer::cleanFilename(track.rawFilename, customRules);
            track.cleanFilename = san.cleaned;
            track.removedAds = san.removedFragments;
            track.waveResolveState = 2;
            return true;
        }
    }

    track.waveResolveState = -1;
    return false;
}

} // namespace

void ParserEngine::searchTracksStreaming(
    const std::string& query,
    SearchMode mode,
    const std::string& formatFilter,
    const std::vector<std::string>& customRules,
    const CancelCheckFn& isCancelled,
    const TrackBatchCallback& onBatch,
    bool english
) {
    auto cancelled = [&]() -> bool {
        return isCancelled && isCancelled();
    };

    if (trimCopy(query).empty()) {
        if (onBatch && !cancelled()) {
            onBatch({}, english ? "Enter a search query" : "Введите поисковый запрос", true);
        }
        return;
    }

    const auto qTokens = tokenizeQuery(query);
    std::mutex stateMutex;
    std::unordered_set<std::string> seenDedupKeys;
    std::unordered_map<std::string, int> sourceCounts;
    std::vector<std::string> sourceOrder;
    size_t totalFound = 0;

    auto buildStatusString = [&](bool finished) -> std::string {
        std::string parts;
        for (const auto& label : sourceOrder) {
            const auto it = sourceCounts.find(label);
            if (it == sourceCounts.end() || it->second <= 0) continue;
            if (!parts.empty()) parts += " · ";
            parts += label + ": " + std::to_string(it->second);
        }

        if (!finished) {
            if (totalFound == 0) {
                return english ? "Searching open sources..." : "Поиск в открытых источниках...";
            }
            return std::string(english ? "Searching... tracks found: " : "Поиск... найдено треков: ") +
                   std::to_string(totalFound) +
                   (parts.empty() ? "" : (" (" + parts + ")"));
        }

        if (totalFound == 0) {
            if (mode == SearchMode::Preview) {
                return english ? "No previews found for this query" : "Превью по запросу не найдены";
            }
            return english
                ? "No valid full tracks found (try Preview or another query)"
                : "Валидных полных треков не найдено (попробуйте Превью или другой запрос)";
        }
        const std::string prefix = (mode == SearchMode::Preview)
            ? (english ? "Previews: " : "Превью: ")
            : (english ? "Tracks found: " : "Найдено треков: ");
        return prefix + std::to_string(totalFound) + (parts.empty() ? "" : (" (" + parts + ")"));
    };

    auto passesBasicFilter = [&](const TrackMetadata& t) -> bool {
        if (!formatFilter.empty() && formatFilter != "ALL" && t.format != formatFilter) {
            return false;
        }
        return isRelevantTrack(qTokens, t);
    };

    auto isKeyAlreadySeen = [&](const std::string& key) -> bool {
        std::lock_guard<std::mutex> lock(stateMutex);
        return seenDedupKeys.find(key) != seenDedupKeys.end();
    };

    auto emitAcceptedBatch = [&](const std::string& sourceLabel, std::vector<TrackMetadata>&& candidates) {
        if (candidates.empty() || cancelled()) return;
        std::vector<TrackMetadata> accepted;
        std::string statusText;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (cancelled()) return;
            for (auto& t : candidates) {
                const std::string key = makeTrackDedupKey(t);
                if (seenDedupKeys.insert(key).second) {
                    accepted.push_back(std::move(t));
                }
            }
            if (!accepted.empty()) {
                if (sourceCounts.find(sourceLabel) == sourceCounts.end()) {
                    sourceOrder.push_back(sourceLabel);
                }
                sourceCounts[sourceLabel] += static_cast<int>(accepted.size());
                totalFound += accepted.size();
                statusText = buildStatusString(false);
            }
        }
        if (!accepted.empty() && onBatch && !cancelled()) {
            onBatch(std::move(accepted), statusText, false);
        }
    };

    using SourceFetcherFn = SourceResult(*)(const std::string&, const std::vector<std::string>&);
    std::vector<SourceFetcherFn> fetchers;
    if (mode == SearchMode::Preview) {
        fetchers = {
            searchItunesPreviews,
            searchDeezerPreviews,
            searchSoundCloudPreview
        };
    } else {
        fetchers = {
            searchAudiusTracks,
            searchSoundCloudFull,
            searchLmusicKz,
            searchMp3Bob,
            searchPopularsMusic,
            searchMp3Uk,
            searchMuzrecord,
            searchZaycevNet,
            searchMuzritm,
            searchRuspublic,
            searchNmuz,
            searchPesniCc,
            searchHitmotop,
            searchMuzofond,
            searchMp3Pm,
            searchMp3Party,
            searchMailRu,
            searchMuzmo,
            searchCcMixterTracks,
            searchArchiveTracks
        };
    }

    std::vector<std::future<void>> workers;
    workers.reserve(fetchers.size());

    for (SourceFetcherFn fn : fetchers) {
        workers.push_back(std::async(std::launch::async, [&, fn]() {
            if (cancelled()) return;
            SourceResult sr = fn(query, customRules);
            if (cancelled()) return;

            std::vector<TrackMetadata> relevant;
            relevant.reserve(sr.tracks.size());
            for (auto& t : sr.tracks) {
                if (passesBasicFilter(t)) {
                    relevant.push_back(std::move(t));
                }
            }
            if (relevant.empty() || cancelled()) return;

            if (!sr.requiresUrlProbe) {
                emitAcceptedBatch(sr.label, std::move(relevant));
                return;
            }

            constexpr size_t kWaveSize = 6;
            size_t cursor = 0;
            while (cursor < relevant.size() && !cancelled()) {
                std::vector<TrackMetadata> waveCandidates;
                std::unordered_set<std::string> waveLocalKeys;
                while (cursor < relevant.size() && waveCandidates.size() < kWaveSize) {
                    TrackMetadata& cand = relevant[cursor++];
                    const std::string key = makeTrackDedupKey(cand);
                    if (!waveLocalKeys.insert(key).second) continue;
                    if (isKeyAlreadySeen(key)) continue;
                    waveCandidates.push_back(std::move(cand));
                }
                if (waveCandidates.empty() || cancelled()) continue;

                std::vector<std::future<bool>> checks;
                checks.reserve(waveCandidates.size());
                for (const auto& cand : waveCandidates) {
                    const std::string checkUrl = cand.streamUrl;
                    const std::string ref = cand.sourceUrl.empty() ? sr.referer : cand.sourceUrl;
                    const std::string cookieCopy = cand.httpCookie.empty() ? sr.cookie : cand.httpCookie;
                    checks.push_back(std::async(std::launch::async, [checkUrl, ref, cookieCopy]() {
                        return HttpClient::checkAudioUrlValid(checkUrl, 4000, ref, cookieCopy);
                    }));
                }

                std::vector<TrackMetadata> wavePassed;
                for (size_t i = 0; i < waveCandidates.size(); ++i) {
                    if (checks[i].get() && !cancelled()) {
                        wavePassed.push_back(std::move(waveCandidates[i]));
                    }
                }
                if (!wavePassed.empty() && !cancelled()) {
                    emitAcceptedBatch(sr.label, std::move(wavePassed));
                }
            }
        }));
    }

    for (auto& w : workers) {
        w.get();
    }

    if (!cancelled() && onBatch) {
        std::string finalStatus;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            finalStatus = buildStatusString(true);
        }
        onBatch({}, finalStatus, true);
    }
}

std::vector<TrackMetadata> ParserEngine::searchTracks(
    const std::string& query,
    SearchMode mode,
    const std::string& formatFilter,
    const std::vector<std::string>& customRules,
    std::string& outStatusInfo,
    bool english
) {
    std::vector<TrackMetadata> results;
    searchTracksStreaming(
        query,
        mode,
        formatFilter,
        customRules,
        nullptr,
        [&](std::vector<TrackMetadata>&& batch, const std::string& status, bool) {
            if (!batch.empty()) {
                results.insert(
                    results.end(),
                    std::make_move_iterator(batch.begin()),
                    std::make_move_iterator(batch.end())
                );
            }
            outStatusInfo = status;
        },
        english
    );
    return results;
}

std::vector<AlbumMetadata> ParserEngine::searchAlbums(
    const std::string& query,
    SearchMode mode,
    const std::vector<std::string>& customRules,
    std::string& outStatusInfo,
    bool english
) {
    std::vector<AlbumMetadata> albums;
    if (trimCopy(query).empty()) {
        outStatusInfo = english ? "Enter a search query" : "Введите запрос";
        return albums;
    }

    const auto qTokens = tokenizeQuery(query);

    if (mode == SearchMode::FullTrack) {
        std::string cleanQ = query;
        for (char& c : cleanQ) {
            if (c == '(' || c == ')' || c == '[' || c == ']' || c == '"' || c == ':') c = ' ';
        }
        cleanQ = trimCopy(cleanQ);
        const std::string searchUrl =
            "https://archive.org/advancedsearch.php?q=" +
            HttpClient::urlEncode("(title:(" + cleanQ + ") OR creator:(" + cleanQ + ")) AND mediatype:(audio)") +
            "&fl[]=identifier,title,creator,year&rows=6&output=json";
        const HttpResponse res = HttpClient::get(searchUrl, 10000);
        if (!res.ok()) {
            outStatusInfo = english ? "No albums found" : "Альбомов не найдено";
            return albums;
        }

        try {
            const auto root = json::parse(res.text());
            if (!root.contains("response") || !root["response"].contains("docs")) {
                outStatusInfo = english ? "No albums found" : "Альбомов не найдено";
                return albums;
            }
            for (const auto& doc : root["response"]["docs"]) {
                if (!doc.is_object()) continue;
                const std::string identifier = jsonStr(doc, "identifier");
                if (identifier.empty()) continue;

                const HttpResponse metaRes = HttpClient::get(
                    "https://archive.org/metadata/" + HttpClient::urlEncode(identifier),
                    8000
                );
                if (!metaRes.ok()) continue;

                const auto meta = json::parse(metaRes.text());
                if (!meta.contains("files") || !meta["files"].is_array()) continue;

                AlbumMetadata alb;
                alb.id = "album-" + identifier;
                alb.sourceLabel = english ? "Internet Archive (Full Album)" : "Internet Archive (Полный альбом)";
                alb.sourceUrl = "https://archive.org/details/" + HttpClient::urlEncode(identifier);
                alb.title = jsonStr(doc, "title", identifier);
                alb.artist = jsonStr(doc, "creator", "Archive Artist");
                alb.year = jsonStr(doc, "year", "—");
                alb.artworkUrl = "https://archive.org/services/img/" + HttpClient::urlEncode(identifier);

                std::unordered_set<std::string> seenStems;
                std::unordered_set<std::string> formats;
                for (const auto& f : meta["files"]) {
                    if (!f.is_object()) continue;
                    const std::string fname = jsonStr(f, "name");
                    if (!endsWithAudioExt(fname)) continue;
                    if (fname.find("_64kb") != std::string::npos || fname.find("-old.") != std::string::npos) continue;

                    const size_t dot = fname.find_last_of('.');
                    const std::string stem = dot == std::string::npos ? fname : fname.substr(0, dot);
                    if (!seenStems.insert(stem).second) continue;

                    TrackMetadata t;
                    t.id = alb.id + "-" + fname;
                    t.source = "archive";
                    t.sourceLabel = "Internet Archive";
                    t.sourceUrl = alb.sourceUrl;
                    t.title = jsonStr(f, "title", stem);
                    t.artist = jsonStr(f, "artist", alb.artist);
                    t.album = alb.title;
                    t.year = alb.year;
                    t.durationSec = parseDurationSec(jsonStr(f, "length"));
                    t.format = formatFromFilename(fname);
                    t.bitrate = "Full · " + t.format;
                    t.isFullTrack = true;
                    t.artworkUrl = alb.artworkUrl;
                    t.rawFilename = fname;
                    const auto san = Sanitizer::cleanFilename(fname, customRules);
                    t.cleanFilename = san.cleaned;
                    t.removedAds = san.removedFragments;
                    t.streamUrl = "https://archive.org/download/" + HttpClient::urlEncode(identifier) + "/" + HttpClient::urlEncodePath(fname);

                    formats.insert(t.format);
                    alb.tracks.push_back(std::move(t));
                    if (alb.tracks.size() >= 30) break;
                }

                if (alb.tracks.size() >= 2) {
                    const std::string hay = foldForMatch(alb.artist + " " + alb.title);
                    bool match = qTokens.empty();
                    for (const auto& tok : qTokens) {
                        if (hay.find(tok) != std::string::npos) {
                            match = true;
                            break;
                        }
                    }
                    if (!match) continue;

                    alb.trackCount = static_cast<int>(alb.tracks.size());
                    for (const auto& fmt : formats) {
                        if (!alb.formatsSummary.empty()) alb.formatsSummary += " / ";
                        alb.formatsSummary += fmt;
                    }
                    albums.push_back(std::move(alb));
                }
            }
            outStatusInfo = (english ? "Albums found: " : "Найдено альбомов: ") + std::to_string(albums.size());
        } catch (...) {
            outStatusInfo = english ? "No albums found" : "Альбомов не найдено";
        }
    } else {
        const std::string url =
            "https://itunes.apple.com/search?term=" + HttpClient::urlEncode(query) +
            "&media=music&entity=album&limit=4";
        const HttpResponse res = HttpClient::get(url, 10000);
        if (!res.ok()) {
            outStatusInfo = english ? "No albums found" : "Альбомов не найдено";
            return albums;
        }

        try {
            const auto root = json::parse(res.text());
            for (const auto& item : root["results"]) {
                if (!item.is_object()) continue;
                const long long cid = jsonInt64(item, "collectionId");
                if (cid == 0) continue;

                const HttpResponse lookup = HttpClient::get(
                    "https://itunes.apple.com/lookup?id=" + std::to_string(cid) + "&entity=song",
                    8000
                );
                if (!lookup.ok()) continue;

                const auto lJson = json::parse(lookup.text());
                AlbumMetadata alb;
                alb.id = "itunes-alb-" + std::to_string(cid);
                alb.sourceLabel = english ? "iTunes Album (Preview)" : "iTunes Album (Превью)";
                alb.sourceUrl = jsonStr(item, "collectionViewUrl");
                alb.title = jsonStr(item, "collectionName", "Album");
                alb.artist = jsonStr(item, "artistName", "Artist");
                const std::string rel = jsonStr(item, "releaseDate");
                alb.year = rel.size() >= 4 ? rel.substr(0, 4) : "—";
                alb.artworkUrl = jsonStr(item, "artworkUrl100");
                alb.formatsSummary = "M4A";

                for (const auto& row : lJson["results"]) {
                    if (!row.is_object()) continue;
                    if (jsonStr(row, "wrapperType") != "track") continue;
                    const std::string preview = jsonStr(row, "previewUrl");
                    if (preview.empty()) continue;

                    TrackMetadata t;
                    t.id = "itunes-t-" + std::to_string(jsonInt64(row, "trackId"));
                    t.source = "itunes";
                    t.sourceLabel = "iTunes Preview";
                    t.title = jsonStr(row, "trackName", "Track");
                    t.artist = jsonStr(row, "artistName", alb.artist);
                    t.album = alb.title;
                    t.year = alb.year;
                    t.durationSec = std::max(30, jsonInt(row, "trackTimeMillis", 30000) / 1000);
                    t.format = "M4A";
                    t.bitrate = "256 kbps Preview";
                    t.isFullTrack = false;
                    t.artworkUrl = alb.artworkUrl;
                    t.rawFilename = t.artist + " - " + t.title + ".m4a";
                    t.cleanFilename = Sanitizer::cleanFilename(t.rawFilename, customRules).cleaned;
                    t.streamUrl = preview;
                    alb.tracks.push_back(std::move(t));
                }

                if (!alb.tracks.empty()) {
                    alb.trackCount = static_cast<int>(alb.tracks.size());
                    albums.push_back(std::move(alb));
                }
            }
            outStatusInfo = (english ? "Preview albums found: " : "Найдено превью-альбомов: ") + std::to_string(albums.size());
        } catch (...) {
            outStatusInfo = english ? "No albums found" : "Альбомов не найдено";
        }
    }

    return albums;
}

std::vector<LyricsCandidate> ParserEngine::identifyByLyrics(
    const std::string& lyricsSnippet,
    std::string& outError,
    bool english
) {
    std::vector<LyricsCandidate> out;
    const std::string snippet = trimCopy(lyricsSnippet);
    if (snippet.size() < 4) {
        outError = english ? "Enter at least 4 characters from the lyrics" : "Введите минимум 4 символа из текста песни";
        return out;
    }

    std::string cleanWordsQuery = snippet;
    for (const std::string& dash : { "—", "–", "«", "»", "„", "“", "”" }) {
        size_t pos = 0;
        while ((pos = cleanWordsQuery.find(dash, pos)) != std::string::npos) {
            cleanWordsQuery.replace(pos, dash.size(), " ");
        }
    }
    for (char& ch : cleanWordsQuery) {
        if (ch == ',' || ch == '.' || ch == '!' || ch == '?' || ch == ':' ||
            ch == ';' || ch == '"' || ch == '(' || ch == ')' || ch == '[' ||
            ch == ']' || ch == '\r' || ch == '\n') {
            ch = ' ';
        }
    }
    cleanWordsQuery = cleanScrapedText(cleanWordsQuery);
    if (cleanWordsQuery.empty()) cleanWordsQuery = snippet;

    const bool isRus = containsCyrillic(snippet);

    auto fGenius = std::async(std::launch::async, [&]() {
        std::vector<LyricsCandidate> items;
        const std::string enc = HttpClient::urlEncode(cleanWordsQuery);
        HttpResponse res = HttpClient::get(
            "https://genius.com/api/search/lyric?q=" + enc,
            6000,
            "https://genius.com/"
        );
        if (!res.ok() || res.text().find("\"sections\"") == std::string::npos) {
            res = HttpClient::get(
                "https://genius.com/api/search/multi?per_page=8&q=" + enc,
                6000,
                "https://genius.com/"
            );
        }
        if (res.ok() && res.text().find("\"sections\"") != std::string::npos) {
            try {
                const auto root = json::parse(res.text());
                if (root.contains("response") && root["response"].is_object() &&
                    root["response"].contains("sections") && root["response"]["sections"].is_array()) {
                    for (const auto& sec : root["response"]["sections"]) {
                        if (!sec.is_object() || !sec.contains("hits") || !sec["hits"].is_array()) continue;
                        const std::string secType = jsonStr(sec, "type");
                        if (!secType.empty() && secType != "lyric" && secType != "song" && secType != "top_hit") continue;
                        for (const auto& hit : sec["hits"]) {
                            if (!hit.is_object() || !hit["result"].is_object()) continue;
                            const auto& r = hit["result"];
                            const std::string title = cleanScrapedText(jsonStr(r, "title"));
                            if (title.empty()) continue;

                            std::string artist = cleanScrapedText(jsonStr(r, "artist_names"));
                            if (artist.empty() && r.contains("primary_artist") && r["primary_artist"].is_object()) {
                                artist = cleanScrapedText(jsonStr(r["primary_artist"], "name"));
                            }
                            if (artist.empty()) artist = "Genius";

                            std::string year = "—";
                            if (r.contains("release_date_components") && r["release_date_components"].is_object()) {
                                const int yr = jsonInt(r["release_date_components"], "year", 0);
                                if (yr > 1900) year = std::to_string(yr);
                            }

                            LyricsCandidate c;
                            c.title = title;
                            c.artist = artist;
                            c.album = "Genius Lyrics";
                            c.year = year;
                            c.confidence = "high";
                            c.note = "Genius";
                            c.searchQuery = artist + " " + title;
                            items.push_back(std::move(c));
                            if (items.size() >= 6) break;
                        }
                        if (items.size() >= 6) break;
                    }
                }
            } catch (...) {
            }
        }
        return items;
    });

    auto fYouTube = std::async(std::launch::async, [&]() {
        std::vector<LyricsCandidate> items;
        const std::string q = cleanWordsQuery + (isRus ? " текст песни" : " lyrics");
        const HttpResponse res = HttpClient::get(
            "https://www.youtube.com/results?search_query=" + HttpClient::urlEncode(q),
            8000,
            "https://www.youtube.com/"
        );
        if (!res.ok()) return items;

        const std::string html = res.text();
        const std::string marker = "var ytInitialData = ";
        const size_t start = html.find(marker);
        if (start == std::string::npos) return items;
        const size_t jsonStart = start + marker.size();
        const size_t jsonEnd = html.find(";</script>", jsonStart);
        if (jsonEnd == std::string::npos || jsonEnd <= jsonStart) return items;

        try {
            const auto root = json::parse(html.substr(jsonStart, jsonEnd - jsonStart));
            const auto& sections = root
                .at("contents")
                .at("twoColumnSearchResultsRenderer")
                .at("primaryContents")
                .at("sectionListRenderer")
                .at("contents");

            static const std::regex bracketCleanRe(
                R"(\s*[\[(][^\]\)]*(?:lyrics|lyric|audio|video|clip|official|клип|текст|слова|караоке|karaoke|remix|hd|4k|remaster|visualizer|премьера|\d{4})[^\]\)]*[\])])",
                std::regex_constants::icase
            );
            static const std::regex trailingLyricsWordRe(
                R"(\s+(?:lyrics|текст песни|текст|слова песни|слова)$)",
                std::regex_constants::icase
            );

            for (const auto& sec : sections) {
                if (!sec.is_object() || !sec.contains("itemSectionRenderer")) continue;
                const auto& ir = sec["itemSectionRenderer"];
                if (!ir.contains("contents") || !ir["contents"].is_array()) continue;

                for (const auto& node : ir["contents"]) {
                    if (!node.is_object() || !node.contains("videoRenderer")) continue;
                    const auto& vr = node["videoRenderer"];
                    std::string rawTitle;
                    if (vr.contains("title") && vr["title"].contains("runs") && vr["title"]["runs"].is_array() && !vr["title"]["runs"].empty()) {
                        rawTitle = jsonStr(vr["title"]["runs"][0], "text");
                    }
                    if (rawTitle.empty()) continue;

                    const std::string lowRaw = foldForMatch(rawTitle);
                    if (lowRaw.find("karaoke") != std::string::npos ||
                        lowRaw.find("караоке") != std::string::npos ||
                        lowRaw.find("забыл текст") != std::string::npos ||
                        lowRaw.find("reaction") != std::string::npos ||
                        lowRaw.find("реакция") != std::string::npos) {
                        continue;
                    }

                    std::string channelName;
                    if (vr.contains("ownerText") && vr["ownerText"].contains("runs") && vr["ownerText"]["runs"].is_array() && !vr["ownerText"]["runs"].empty()) {
                        channelName = jsonStr(vr["ownerText"]["runs"][0], "text");
                    }

                    int durationSec = 0;
                    if (vr.contains("lengthText") && vr["lengthText"].is_object()) {
                        durationSec = parseDurationSec(jsonStr(vr["lengthText"], "simpleText"));
                    }
                    if (durationSec > 0 && (durationSec < 40 || durationSec > 660)) continue;

                    std::string cleaned = std::regex_replace(rawTitle, bracketCleanRe, "");
                    cleaned = trimCopy(std::regex_replace(cleaned, trailingLyricsWordRe, ""));
                    if (cleaned.size() < 3) continue;

                    std::string artist;
                    std::string title = cleaned;
                    size_t sep = cleaned.find(" — ");
                    size_t sepLen = 5;
                    if (sep == std::string::npos) { sep = cleaned.find(" – "); sepLen = 5; }
                    if (sep == std::string::npos) { sep = cleaned.find(" - "); sepLen = 3; }
                    if (sep != std::string::npos) {
                        artist = trimCopy(cleaned.substr(0, sep));
                        title = trimCopy(cleaned.substr(sep + sepLen));
                        if (artist.size() > 36 && title.size() < 24) {
                            std::swap(artist, title);
                        }
                    } else if (!channelName.empty()) {
                        std::string ch = channelName;
                        const size_t topic = ch.find(" - Topic");
                        if (topic != std::string::npos) ch = ch.substr(0, topic);
                        artist = trimCopy(ch);
                    }
                    if (title.empty()) continue;
                    if (artist.empty()) artist = english ? "Unknown Artist" : "Неизвестный исполнитель";

                    LyricsCandidate c;
                    c.artist = artist;
                    c.title = title;
                    c.album = english ? "Lyrics Search" : "Поиск по тексту";
                    c.year = "—";
                    c.durationSec = durationSec;
                    c.confidence = "high";
                    c.note = "YouTube Lyrics";
                    c.searchQuery = artist + " " + title;
                    items.push_back(std::move(c));
                    if (items.size() >= 6) break;
                }
                if (items.size() >= 6) break;
            }
        } catch (...) {
        }
        return items;
    });

    auto fRuspublicLyrics = std::async(std::launch::async, [&]() {
        std::vector<LyricsCandidate> items;
        std::stringstream ss(cleanWordsQuery);
        std::string w;
        std::vector<std::string> words;
        while (ss >> w) {
            if (w.size() >= 4) words.push_back(w);
        }
        std::string q = cleanWordsQuery;
        if (words.size() >= 2) {
            std::sort(words.begin(), words.end(), [](const std::string& a, const std::string& b) {
                return a.size() > b.size();
            });
            q = words[0];
        }
        const SourceResult sr = searchRuspublic(q, {});
        for (const auto& t : sr.tracks) {
            LyricsCandidate c;
            c.artist = t.artist;
            c.title = t.title;
            c.album = "ruspublic.ru";
            c.year = "—";
            c.durationSec = t.durationSec;
            c.confidence = "high";
            c.note = "ruspublic.ru";
            c.searchQuery = t.artist + " " + t.title;
            items.push_back(std::move(c));
            if (items.size() >= 5) break;
        }
        return items;
    });

    auto fLrc = std::async(std::launch::async, [&]() {
        std::vector<LyricsCandidate> items;
        const HttpResponse res = HttpClient::get(
            "https://lrclib.net/api/search?q=" + HttpClient::urlEncode(cleanWordsQuery),
            6000
        );
        if (!res.ok()) return items;
        try {
            const auto arr = json::parse(res.text());
            if (!arr.is_array()) return items;
            for (const auto& item : arr) {
                if (!item.is_object()) continue;
                LyricsCandidate c;
                c.title = jsonStr(item, "trackName");
                c.artist = jsonStr(item, "artistName");
                c.album = jsonStr(item, "albumName", "Single");
                c.year = "—";
                c.durationSec = jsonInt(item, "duration", 0);
                c.confidence = "high";
                c.note = "LRCLib";
                c.searchQuery = c.artist + " " + c.title;
                if (!c.title.empty()) items.push_back(std::move(c));
                if (items.size() >= 4) break;
            }
        } catch (...) {
        }
        return items;
    });

    auto fCatalog = std::async(std::launch::async, [&]() {
        std::vector<LyricsCandidate> items;
        const HttpResponse res = HttpClient::get(
            "https://itunes.apple.com/search?term=" + HttpClient::urlEncode(cleanWordsQuery) + "&media=music&entity=song&limit=4",
            6000
        );
        if (!res.ok()) return items;
        try {
            const auto root = json::parse(res.text());
            if (!root.contains("results") || !root["results"].is_array()) return items;
            for (const auto& item : root["results"]) {
                if (!item.is_object()) continue;
                LyricsCandidate c;
                c.title = jsonStr(item, "trackName");
                c.artist = jsonStr(item, "artistName");
                c.album = jsonStr(item, "collectionName", "Single");
                const std::string rel = jsonStr(item, "releaseDate");
                c.year = rel.size() >= 4 ? rel.substr(0, 4) : "—";
                c.durationSec = jsonInt(item, "trackTimeMillis", 0) / 1000;
                c.confidence = "medium";
                c.note = "iTunes";
                c.searchQuery = c.artist + " " + c.title;
                if (!c.title.empty()) items.push_back(std::move(c));
            }
        } catch (...) {
        }
        return items;
    });

    auto geniusList = fGenius.get();
    auto ytList = fYouTube.get();
    auto rpList = fRuspublicLyrics.get();
    auto lrcList = fLrc.get();
    auto catList = fCatalog.get();

    std::unordered_set<std::string> seen;
    auto pushUnique = [&](std::vector<LyricsCandidate>& src) {
        for (auto& c : src) {
            const std::string k = foldForMatch(c.artist + "|" + c.title);
            if (seen.insert(k).second) {
                out.push_back(std::move(c));
            }
        }
    };

    pushUnique(geniusList);
    pushUnique(ytList);
    pushUnique(rpList);
    pushUnique(lrcList);
    pushUnique(catList);

    if (out.size() > 12) out.resize(12);
    if (out.empty()) {
        outError = english
            ? "No song matched this snippet — try a more distinctive chorus line"
            : "По этому фрагменту трек не найден — попробуйте более характерную строку из припева";
    }
    return out;
}

std::vector<TrackMetadata> ParserEngine::parseMuzritmHtml(
    const std::string& html,
    const std::vector<std::string>& customRules
) {
    std::vector<TrackMetadata> tracks;
    std::unordered_set<std::string> seenUrls;

    static const std::regex dataIdRe(R"re(data-id\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex durAttrRe(R"re(duration-minute\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex artistRe(R"re(class\s*=\s*["'][^"']*nl-artist[^"']*["'][^>]*>([\s\S]{1,240}?)</span>)re", std::regex_constants::icase);
    static const std::regex nameRe(R"re(class\s*=\s*["'][^"']*nl-name[^"']*["'][^>]*>([\s\S]{1,320}?)</span>)re", std::regex_constants::icase);
    static const std::regex durSpanRe(R"re(class\s*=\s*["'][^"']*nl-dur[^"']*["'][^>]*>([\s\S]{1,40}?)</span>)re", std::regex_constants::icase);
    static const std::regex coverRe(R"re(class\s*=\s*["'][^"']*nl-cover[^"']*["'][^>]*\bsrc\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);
    static const std::regex infoHrefRe(R"re(class\s*=\s*["'][^"']*nl-info[^"']*["'][^>]*\bhref\s*=\s*["']([^"']+)["'])re", std::regex_constants::icase);

    size_t pos = 0;
    while (pos < html.size() && tracks.size() < 80) {
        size_t rowPos = html.find("nl-row", pos);
        if (rowPos == std::string::npos) break;

        size_t nextRow = html.find("nl-row", rowPos + 6);
        size_t rowEnd = (nextRow == std::string::npos)
            ? std::min(html.size(), rowPos + 2800)
            : std::min(nextRow, rowPos + 2800);
        pos = rowPos + 6;

        const std::string card = html.substr(rowPos, rowEnd - rowPos);
        std::smatch dm;
        if (!std::regex_search(card, dm, dataIdRe) || dm.size() < 2) continue;

        std::string rawDl = decodeHtmlEntities(dm[1].str());
        while (!rawDl.empty() && rawDl.back() == '\\') {
            rawDl.pop_back();
        }
        const std::string streamUrl = resolveUrl("https://muzritm.top", rawDl);
        if (!isValidStreamUrlSyntax(streamUrl) || !seenUrls.insert(streamUrl).second) continue;

        std::string artist;
        std::string title;
        std::smatch am, nm;
        if (std::regex_search(card, am, artistRe) && am.size() > 1) {
            artist = cleanScrapedText(stripHtmlTags(am[1].str()));
        }
        if (std::regex_search(card, nm, nameRe) && nm.size() > 1) {
            title = cleanScrapedText(stripHtmlTags(nm[1].str()));
        }
        if (title.empty()) continue;
        if (artist.empty()) artist = "muzritm.top";

        int durationSec = 0;
        std::smatch durM;
        if (std::regex_search(card, durM, durAttrRe) && durM.size() > 1) {
            durationSec = parseDurationSec(durM[1].str());
        }
        if (durationSec <= 0 && std::regex_search(card, durM, durSpanRe) && durM.size() > 1) {
            durationSec = parseDurationSec(stripHtmlTags(durM[1].str()));
        }

        std::string artworkUrl;
        std::smatch cm;
        if (std::regex_search(card, cm, coverRe) && cm.size() > 1) {
            artworkUrl = resolveUrl("https://muzritm.top", decodeHtmlEntities(cm[1].str()));
        }

        std::string pageUrl = "https://muzritm.top/";
        std::smatch im;
        if (std::regex_search(card, im, infoHrefRe) && im.size() > 1) {
            pageUrl = resolveUrl("https://muzritm.top", decodeHtmlEntities(im[1].str()));
        }

        TrackMetadata t;
        t.id = "muzritm-" + std::to_string(std::hash<std::string>{}(streamUrl));
        t.source = "muzritm";
        t.sourceLabel = "muzritm.top";
        t.sourceUrl = pageUrl;
        t.streamUrl = streamUrl;
        t.artist = artist;
        t.title = title;
        t.album = "muzritm.top";
        t.year = "—";
        t.durationSec = durationSec;
        t.format = "MP3";
        t.bitrate = "Full · MP3";
        t.isFullTrack = true;
        t.artworkUrl = artworkUrl;
        t.rawFilename = t.artist + " - " + t.title + ".mp3";
        const auto san = Sanitizer::cleanFilename(t.rawFilename, customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;
        tracks.push_back(std::move(t));
    }

    return tracks;
}

std::vector<TrackMetadata> ParserEngine::parseZaycevPageTracks(
    const std::string& pageUrl,
    const std::string& html,
    const std::string& cookie,
    const std::vector<std::string>& customRules
) {
    return parseZaycevHtmlAndResolve(pageUrl, html, cookie, customRules);
}

std::vector<TrackMetadata> ParserEngine::resolveSoundCloudPageTracks(
    const std::string& pageUrl,
    const std::vector<std::string>& customRules,
    std::string& outPageTitle,
    std::string& outError
) {
    std::vector<TrackMetadata> out;
    std::string cid = getSoundCloudClientId(false);
    if (cid.empty()) {
        outError = "Не удалось получить SoundCloud client_id";
        return out;
    }

    const std::string encodedUrl = HttpClient::urlEncode(pageUrl);
    HttpResponse res = HttpClient::get(
        "https://api-v2.soundcloud.com/resolve?url=" + encodedUrl + "&client_id=" + HttpClient::urlEncode(cid),
        9000,
        "https://soundcloud.com/"
    );
    if (res.statusCode == 401 || res.statusCode == 403) {
        cid = getSoundCloudClientId(true);
        if (!cid.empty()) {
            res = HttpClient::get(
                "https://api-v2.soundcloud.com/resolve?url=" + encodedUrl + "&client_id=" + HttpClient::urlEncode(cid),
                9000,
                "https://soundcloud.com/"
            );
        }
    }
    if (!res.ok()) {
        outError = res.error.empty() ? ("HTTP " + std::to_string(res.statusCode)) : res.error;
        return out;
    }

    try {
        const auto j = json::parse(res.text());
        const std::string kind = jsonStr(j, "kind");
        std::vector<SoundCloudDraft> drafts;

        if (kind == "track") {
            outPageTitle = cleanScrapedText(jsonStr(j, "title", pageUrl));
            SoundCloudDraft d;
            if (buildSoundCloudDraft(j, true, customRules, d)) {
                drafts.push_back(std::move(d));
            }
        } else if (kind == "playlist") {
            outPageTitle = cleanScrapedText(jsonStr(j, "title", pageUrl));
            if (j.contains("tracks") && j["tracks"].is_array()) {
                std::vector<long long> missingIds;
                for (const auto& item : j["tracks"]) {
                    SoundCloudDraft d;
                    if (buildSoundCloudDraft(item, true, customRules, d)) {
                        drafts.push_back(std::move(d));
                    } else if (item.is_object()) {
                        const long long tid = jsonInt64(item, "id", 0);
                        if (tid > 0) missingIds.push_back(tid);
                    }
                    if (drafts.size() + missingIds.size() >= 50) break;
                }
                for (size_t offset = 0; offset < missingIds.size(); offset += 20) {
                    std::string idsCsv;
                    const size_t end = std::min(missingIds.size(), offset + 20);
                    for (size_t k = offset; k < end; ++k) {
                        if (!idsCsv.empty()) idsCsv += ",";
                        idsCsv += std::to_string(missingIds[k]);
                    }
                    const HttpResponse batchRes = HttpClient::get(
                        "https://api-v2.soundcloud.com/tracks?ids=" + idsCsv + "&client_id=" + HttpClient::urlEncode(cid),
                        8000,
                        "https://soundcloud.com/"
                    );
                    if (batchRes.ok()) {
                        const auto arr = json::parse(batchRes.text());
                        if (arr.is_array()) {
                            for (const auto& item : arr) {
                                SoundCloudDraft d;
                                if (buildSoundCloudDraft(item, true, customRules, d)) {
                                    drafts.push_back(std::move(d));
                                }
                            }
                        }
                    }
                }
            }
        } else if (kind == "user") {
            outPageTitle = cleanScrapedText(jsonStr(j, "username", pageUrl));
            const long long uid = jsonInt64(j, "id", 0);
            if (uid > 0) {
                const HttpResponse userTracks = HttpClient::get(
                    "https://api-v2.soundcloud.com/users/" + std::to_string(uid) + "/tracks?client_id=" + HttpClient::urlEncode(cid) + "&limit=40",
                    9000,
                    "https://soundcloud.com/"
                );
                if (userTracks.ok()) {
                    const auto root = json::parse(userTracks.text());
                    if (root.contains("collection") && root["collection"].is_array()) {
                        for (const auto& item : root["collection"]) {
                            SoundCloudDraft d;
                            if (buildSoundCloudDraft(item, true, customRules, d)) {
                                drafts.push_back(std::move(d));
                            }
                        }
                    }
                }
            }
        }

        out = resolveSoundCloudDrafts(drafts, cid, customRules, 50);
    } catch (...) {
    }

    if (out.empty() && outError.empty()) {
        outError = "На странице SoundCloud не найдено доступных аудиопотоков (возможно, трек защищён DRM)";
    }
    return out;
}

std::string ParserEngine::refreshSoundCloudStreamUrl(
    const std::string& trackPageUrl,
    bool allowPreview
) {
    if (trackPageUrl.find("soundcloud.com") == std::string::npos) return "";
    std::string cid = getSoundCloudClientId(false);
    if (cid.empty()) return "";

    const std::string encodedUrl = HttpClient::urlEncode(trackPageUrl);
    HttpResponse res = HttpClient::get(
        "https://api-v2.soundcloud.com/resolve?url=" + encodedUrl + "&client_id=" + HttpClient::urlEncode(cid),
        7000,
        "https://soundcloud.com/"
    );
    if (res.statusCode == 401 || res.statusCode == 403) {
        cid = getSoundCloudClientId(true);
        if (cid.empty()) return "";
        res = HttpClient::get(
            "https://api-v2.soundcloud.com/resolve?url=" + encodedUrl + "&client_id=" + HttpClient::urlEncode(cid),
            7000,
            "https://soundcloud.com/"
        );
    }
    if (!res.ok()) return "";

    try {
        const auto j = json::parse(res.text());
        SoundCloudDraft draft;
        if (!buildSoundCloudDraft(j, allowPreview, {}, draft)) return "";
        std::vector<SoundCloudDraft> one{ std::move(draft) };
        const auto tracks = resolveSoundCloudDrafts(one, cid, {}, 1);
        if (!tracks.empty()) return tracks[0].streamUrl;
    } catch (...) {
    }
    return "";
}

std::vector<TrackMetadata> ParserEngine::fetchWaveChart(
    const std::string& region,
    const std::vector<std::string>& customRules,
    std::string& outStatusInfo,
    bool english
) {
    return fetchWaveChartImpl(region, customRules, outStatusInfo, english);
}

bool ParserEngine::resolveFullVersionForTrack(
    TrackMetadata& track,
    const std::vector<std::string>& customRules,
    const CancelCheckFn& isCancelled
) {
    return resolveFullVersionImpl(track, customRules, isCancelled);
}

namespace {

std::vector<LyricLine> parseLrcSyncedLines(const std::string& lrcText) {
    std::vector<LyricLine> out;
    if (lrcText.empty()) return out;

    static const std::regex tsRe(R"(\[(\d{1,2}):(\d{2})(?:[.:](\d{1,3}))?\])");
    std::istringstream ss(lrcText);
    std::string rawLine;
    while (std::getline(ss, rawLine)) {
        if (!rawLine.empty() && rawLine.back() == '\r') rawLine.pop_back();

        std::vector<double> stamps;
        std::sregex_iterator it(rawLine.begin(), rawLine.end(), tsRe);
        std::sregex_iterator end;
        size_t lastEnd = 0;
        for (; it != end; ++it) {
            const auto& m = *it;
            try {
                const int mins = std::stoi(m[1].str());
                const int secs = std::stoi(m[2].str());
                double sub = 0.0;
                if (m.size() > 3 && m[3].matched) {
                    const std::string fracStr = m[3].str();
                    const int fracVal = std::stoi(fracStr);
                    if (fracStr.size() == 1) sub = fracVal / 10.0;
                    else if (fracStr.size() == 2) sub = fracVal / 100.0;
                    else sub = fracVal / 1000.0;
                }
                stamps.push_back(mins * 60.0 + secs + sub);
            } catch (...) {
            }
            lastEnd = static_cast<size_t>(m.position() + m.length());
        }
        if (stamps.empty()) continue;

        const std::string body = trimCopy(rawLine.substr(lastEnd));
        if (body.empty()) continue;
        for (double ts : stamps) {
            LyricLine l;
            l.timeSec = ts;
            l.text = body;
            out.push_back(std::move(l));
        }
    }

    std::sort(out.begin(), out.end(), [](const LyricLine& a, const LyricLine& b) {
        return a.timeSec < b.timeSec;
    });
    return out;
}

std::vector<LyricLine> parsePlainLyricLines(const std::string& plainText) {
    std::vector<LyricLine> out;
    if (plainText.empty()) return out;

    std::istringstream ss(plainText);
    std::string line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string clean = decodeHtmlEntities(trimCopy(line));
        if (clean.empty()) continue;
        LyricLine l;
        l.timeSec = -1.0;
        l.text = clean;
        out.push_back(std::move(l));
    }
    return out;
}

std::string extractGeniusLyricsFromHtml(const std::string& html) {
    if (html.empty()) return "";
    std::string combined;
    size_t pos = 0;

    while (pos < html.size()) {
        const size_t marker = findAsciiNoCase(html, "data-lyrics-container=\"true\"", pos);
        const size_t markerSq = findAsciiNoCase(html, "data-lyrics-container='true'", pos);
        size_t hit = std::min(marker, markerSq);
        if (hit == std::string::npos) break;

        size_t tagOpenEnd = html.find('>', hit);
        if (tagOpenEnd == std::string::npos) break;
        const size_t contentStart = tagOpenEnd + 1;

        int depth = 1;
        size_t cur = contentStart;
        size_t blockEnd = std::string::npos;
        while (cur < html.size() && depth > 0) {
            const size_t nextLt = html.find('<', cur);
            if (nextLt == std::string::npos) break;
            if (findAsciiNoCase(html, "<div", nextLt) == nextLt) {
                ++depth;
                cur = nextLt + 4;
            } else if (findAsciiNoCase(html, "</div", nextLt) == nextLt) {
                --depth;
                if (depth == 0) {
                    blockEnd = nextLt;
                    break;
                }
                cur = nextLt + 5;
            } else {
                cur = nextLt + 1;
            }
        }
        if (blockEnd == std::string::npos || blockEnd <= contentStart) {
            pos = contentStart;
            continue;
        }

        std::string frag = html.substr(contentStart, blockEnd - contentStart);
        // Strip inline editorial/header divs inside Lyrics__Container
        static const std::regex headerDivRe(
            R"re(<div[^>]*class\s*=\s*["'][^"']*(?:LyricsHeader|Contributors|SongBioPreview)[^"']*["'][^>]*>[\s\S]*?</div>)re",
            std::regex_constants::icase
        );
        frag = std::regex_replace(frag, headerDivRe, "\n");
        static const std::regex brRe(R"(<br\s*/?>)", std::regex_constants::icase);
        frag = std::regex_replace(frag, brRe, "\n");
        static const std::regex anyTagRe(R"(<[^>]+>)");
        frag = std::regex_replace(frag, anyTagRe, "");
        frag = decodeHtmlEntities(frag);

        if (!frag.empty()) {
            if (!combined.empty()) combined += "\n";
            combined += frag;
        }
        pos = blockEnd + 6;
    }
    return combined;
}

bool matchTrackMetadataTokens(
    const std::vector<std::string>& titleTokens,
    const std::vector<std::string>& artistTokens,
    const std::string& candTitle,
    const std::string& candArtist
) {
    const std::string hay = foldForMatch(candArtist + " " + candTitle);
    if (!titleTokens.empty()) {
        size_t hits = 0;
        for (const auto& tok : titleTokens) {
            if (hay.find(tok) != std::string::npos) ++hits;
        }
        if (hits * 10 < titleTokens.size() * 6) return false;
    }
    if (!artistTokens.empty()) {
        size_t aHits = 0;
        for (const auto& tok : artistTokens) {
            if (hay.find(tok) != std::string::npos) ++aHits;
        }
        if (aHits == 0) return false;
    }
    return true;
}

TrackLyricsResult fetchFromLrcLib(
    const std::string& primaryArtist,
    const std::string& cleanTitle,
    int durationSec,
    const std::vector<std::string>& titleTokens,
    const std::vector<std::string>& artistTokens,
    const CancelCheckFn& isCancelled
) {
    TrackLyricsResult res;
    if (isCancelled && isCancelled()) return res;

    auto extractFromItem = [&](const json& item, TrackLyricsResult& out) -> bool {
        if (!item.is_object()) return false;
        const bool isInst = item.contains("instrumental") && item["instrumental"].is_boolean() && item["instrumental"].get<bool>();
        if (isInst) return false;

        const std::string synced = jsonStr(item, "syncedLyrics");
        const std::string plain = jsonStr(item, "plainLyrics");
        if (!synced.empty()) {
            auto lines = parseLrcSyncedLines(synced);
            if (lines.size() >= 3) {
                out.found = true;
                out.hasTimestamps = true;
                out.sourceLabel = "LRCLib (Sync)";
                out.lines = std::move(lines);
                return true;
            }
        }
        if (!plain.empty()) {
            auto lines = parsePlainLyricLines(plain);
            if (lines.size() >= 3) {
                out.found = true;
                out.hasTimestamps = false;
                out.sourceLabel = "LRCLib";
                out.lines = std::move(lines);
                return true;
            }
        }
        return false;
    };

    // 1. Exact endpoint /api/get
    if (!primaryArtist.empty() && !cleanTitle.empty()) {
        std::string getUrl =
            "https://lrclib.net/api/get?artist_name=" + HttpClient::urlEncode(primaryArtist) +
            "&track_name=" + HttpClient::urlEncode(cleanTitle);
        if (durationSec > 10) {
            getUrl += "&duration=" + std::to_string(durationSec);
        }
        const HttpResponse r = HttpClient::get(getUrl, 5500, "https://lrclib.net/");
        if (r.ok()) {
            try {
                const auto j = json::parse(r.text());
                if (extractFromItem(j, res) && res.hasTimestamps) {
                    return res;
                }
            } catch (...) {
            }
        }
    }
    if (isCancelled && isCancelled()) return res;

    // 2. Search endpoint /api/search
    std::vector<std::string> searchUrls;
    if (!primaryArtist.empty() && !cleanTitle.empty()) {
        searchUrls.push_back(
            "https://lrclib.net/api/search?track_name=" + HttpClient::urlEncode(cleanTitle) +
            "&artist_name=" + HttpClient::urlEncode(primaryArtist)
        );
    }
    searchUrls.push_back(
        "https://lrclib.net/api/search?q=" + HttpClient::urlEncode(trimCopy(primaryArtist + " " + cleanTitle))
    );

    TrackLyricsResult bestPlain = res;
    for (const auto& sUrl : searchUrls) {
        if (isCancelled && isCancelled()) return res;
        const HttpResponse sr = HttpClient::get(sUrl, 6000, "https://lrclib.net/");
        if (!sr.ok()) continue;

        try {
            const auto arr = json::parse(sr.text());
            if (!arr.is_array()) continue;

            int bestScore = -1;
            TrackLyricsResult bestSynced;
            for (const auto& item : arr) {
                if (!item.is_object()) continue;
                const std::string candArtist = jsonStr(item, "artistName");
                const std::string candTitle = jsonStr(item, "trackName");
                if (!matchTrackMetadataTokens(titleTokens, artistTokens, candTitle, candArtist)) continue;

                TrackLyricsResult cand;
                if (!extractFromItem(item, cand)) continue;

                int sc = cand.hasTimestamps ? 100 : 10;
                const int d = jsonInt(item, "duration", 0);
                if (durationSec > 10 && d > 10 && std::abs(d - durationSec) <= 8) sc += 25;
                if (sc > bestScore) {
                    bestScore = sc;
                    if (cand.hasTimestamps) bestSynced = std::move(cand);
                    else if (!bestPlain.found) bestPlain = std::move(cand);
                }
            }
            if (bestSynced.found) return bestSynced;
        } catch (...) {
        }
    }
    return bestPlain;
}

TrackLyricsResult fetchFromGenius(
    const std::string& primaryArtist,
    const std::string& cleanTitle,
    const std::vector<std::string>& titleTokens,
    const std::vector<std::string>& artistTokens,
    const CancelCheckFn& isCancelled
) {
    TrackLyricsResult res;
    if (isCancelled && isCancelled()) return res;

    const std::string q = trimCopy(primaryArtist + " " + cleanTitle);
    if (q.empty()) return res;

    const HttpResponse searchRes = HttpClient::get(
        "https://genius.com/api/search/multi?per_page=6&q=" + HttpClient::urlEncode(q),
        6500,
        "https://genius.com/"
    );
    if (!searchRes.ok()) return res;

    struct GeniusCandidate {
        std::string url;
        int score = 0;
    };
    std::vector<GeniusCandidate> candidates;

    try {
        const auto root = json::parse(searchRes.text());
        if (root.contains("response") && root["response"].is_object() &&
            root["response"].contains("sections") && root["response"]["sections"].is_array()) {
            for (const auto& sec : root["response"]["sections"]) {
                if (!sec.is_object() || !sec.contains("hits") || !sec["hits"].is_array()) continue;
                const std::string secType = jsonStr(sec, "type");
                if (!secType.empty() && secType != "song" && secType != "top_hit") continue;

                for (const auto& hit : sec["hits"]) {
                    if (!hit.is_object() || !hit["result"].is_object()) continue;
                    const auto& r = hit["result"];
                    const std::string gUrl = jsonStr(r, "url");
                    if (gUrl.rfind("https://genius.com/", 0) != 0) continue;

                    const std::string gTitle = cleanScrapedText(jsonStr(r, "title"));
                    std::string gArtist = cleanScrapedText(jsonStr(r, "artist_names"));
                    if (gArtist.empty() && r.contains("primary_artist") && r["primary_artist"].is_object()) {
                        gArtist = cleanScrapedText(jsonStr(r["primary_artist"], "name"));
                    }
                    if (!matchTrackMetadataTokens(titleTokens, artistTokens, gTitle, gArtist)) continue;

                    const std::string lowUrl = foldForMatch(gUrl);
                    int sc = (secType == "top_hit") ? 20 : 10;
                    if (lowUrl.find("romaniz") != std::string::npos ||
                        lowUrl.find("translat") != std::string::npos ||
                        lowUrl.find("traduction") != std::string::npos) {
                        sc -= 40;
                    }
                    candidates.push_back({ gUrl, sc });
                    if (candidates.size() >= 3) break;
                }
            }
        }
    } catch (...) {
    }

    std::sort(candidates.begin(), candidates.end(), [](const GeniusCandidate& a, const GeniusCandidate& b) {
        return a.score > b.score;
    });

    for (const auto& cand : candidates) {
        if (isCancelled && isCancelled()) return res;
        const HttpResponse pageRes = HttpClient::get(cand.url, 7500, "https://genius.com/");
        if (!pageRes.ok()) continue;

        const std::string text = extractGeniusLyricsFromHtml(pageRes.text());
        auto lines = parsePlainLyricLines(text);
        if (lines.size() >= 3) {
            res.found = true;
            res.hasTimestamps = false;
            res.sourceLabel = "Genius";
            res.url = cand.url;
            res.lines = std::move(lines);
            return res;
        }
    }
    return res;
}

TrackLyricsResult fetchFromLyricsOvh(
    const std::string& primaryArtist,
    const std::string& cleanTitle,
    const CancelCheckFn& isCancelled
) {
    TrackLyricsResult res;
    if (primaryArtist.empty() || cleanTitle.empty() || (isCancelled && isCancelled())) return res;

    const std::string url =
        "https://api.lyrics.ovh/v1/" +
        HttpClient::urlEncode(primaryArtist) + "/" +
        HttpClient::urlEncode(cleanTitle);
    const HttpResponse r = HttpClient::get(url, 5500, "https://lyrics.ovh/");
    if (!r.ok()) return res;

    try {
        const auto j = json::parse(r.text());
        const std::string raw = jsonStr(j, "lyrics");
        auto lines = parsePlainLyricLines(raw);
        if (lines.size() >= 3) {
            res.found = true;
            res.hasTimestamps = false;
            res.sourceLabel = "Lyrics.ovh";
            res.lines = std::move(lines);
        }
    } catch (...) {
    }
    return res;
}

bool translateTextChunk(
    const std::string& text,
    const std::string& tl,
    std::string& outTranslated
) {
    if (text.empty()) {
        outTranslated.clear();
        return true;
    }
    const std::string enc = HttpClient::urlEncode(text);

    // 1. Primary: clients5.google.com/translate_a/t
    {
        const std::string url =
            "https://clients5.google.com/translate_a/t?client=dict-chrome-ex&sl=auto&tl=" +
            tl + "&q=" + enc;
        const HttpResponse r = HttpClient::get(url, 8000, "https://translate.google.com/");
        if (r.ok()) {
            try {
                const auto j = json::parse(r.text());
                if (j.is_array() && !j.empty()) {
                    std::string joined;
                    for (const auto& item : j) {
                        if (item.is_array() && !item.empty() && item[0].is_string()) {
                            joined += item[0].get<std::string>();
                        } else if (item.is_string()) {
                            joined += item.get<std::string>();
                        }
                    }
                    if (!joined.empty()) {
                        outTranslated = std::move(joined);
                        return true;
                    }
                }
            } catch (...) {
            }
        }
    }

    // 2. Secondary fallback: translate.googleapis.com/translate_a/single
    {
        const std::string url =
            "https://translate.googleapis.com/translate_a/single?client=gtx&sl=auto&tl=" +
            tl + "&dt=t&q=" + enc;
        const HttpResponse r = HttpClient::get(url, 8000, "https://translate.google.com/");
        if (r.ok()) {
            try {
                const auto j = json::parse(r.text());
                if (j.is_array() && !j.empty() && j[0].is_array()) {
                    std::string joined;
                    for (const auto& seg : j[0]) {
                        if (seg.is_array() && !seg.empty() && seg[0].is_string()) {
                            joined += seg[0].get<std::string>();
                        }
                    }
                    if (!joined.empty()) {
                        outTranslated = std::move(joined);
                        return true;
                    }
                }
            } catch (...) {
            }
        }
    }

    return false;
}

} // namespace

TrackLyricsResult ParserEngine::fetchTrackLyrics(
    const std::string& artist,
    const std::string& title,
    int durationSec,
    const CancelCheckFn& isCancelled
) {
    TrackLyricsResult result;
    auto cancelled = [&]() -> bool {
        return isCancelled && isCancelled();
    };
    if (cancelled()) return result;

    std::string cleanTitle = cleanWaveTrackTitleForSearch(title);
    std::string primaryArtist = extractPrimaryArtistForSearch(artist);
    if (foldForMatch(primaryArtist) == "unknown" || foldForMatch(primaryArtist) == "unknown artist" ||
        foldForMatch(primaryArtist) == "web source" || foldForMatch(primaryArtist) == "various artists") {
        primaryArtist.clear();
    }
    if (cleanTitle.empty()) return result;

    const auto titleTokens = tokenizeQuery(cleanTitle);
    const auto artistTokens = tokenizeQuery(primaryArtist);

    auto fLrc = std::async(std::launch::async, [&]() {
        return fetchFromLrcLib(primaryArtist, cleanTitle, durationSec, titleTokens, artistTokens, isCancelled);
    });
    auto fGenius = std::async(std::launch::async, [&]() {
        return fetchFromGenius(primaryArtist, cleanTitle, titleTokens, artistTokens, isCancelled);
    });

    TrackLyricsResult lrcRes = fLrc.get();
    TrackLyricsResult genRes = fGenius.get();

    if (cancelled()) return result;

    if (lrcRes.found && lrcRes.hasTimestamps) {
        if (genRes.found && !genRes.url.empty()) {
            lrcRes.url = genRes.url;
        }
        return lrcRes;
    }
    if (genRes.found) {
        return genRes;
    }
    if (lrcRes.found) {
        return lrcRes;
    }

    return fetchFromLyricsOvh(primaryArtist, cleanTitle, isCancelled);
}

bool ParserEngine::translateLyricsLines(
    const std::vector<std::string>& sourceLines,
    const std::string& targetLang,
    std::vector<std::string>& outTranslated,
    const CancelCheckFn& isCancelled
) {
    outTranslated.assign(sourceLines.size(), "");
    if (sourceLines.empty()) return false;

    const std::string tl = (targetLang == "en" || targetLang == "EN") ? "en" : "ru";
    bool anyOk = false;

    constexpr size_t kBatchSize = 14;
    for (size_t start = 0; start < sourceLines.size(); start += kBatchSize) {
        if (isCancelled && isCancelled()) return false;
        const size_t end = std::min(sourceLines.size(), start + kBatchSize);

        std::vector<size_t> activeIdx;
        std::string payload;
        for (size_t i = start; i < end; ++i) {
            std::string clean = trimCopy(sourceLines[i]);
            for (char& ch : clean) {
                if (ch == '\r' || ch == '\n') ch = ' ';
            }
            if (clean.empty()) continue;
            // Preserve Genius section markers like [Chorus] as-is or translate them inside batch cleanly
            if (!payload.empty()) payload += "\n";
            payload += clean;
            activeIdx.push_back(i);
        }
        if (activeIdx.empty()) continue;

        std::string translatedChunk;
        bool ok = translateTextChunk(payload, tl, translatedChunk);
        std::vector<std::string> splitLines;
        if (ok) {
            std::istringstream iss(translatedChunk);
            std::string part;
            while (std::getline(iss, part)) {
                if (!part.empty() && part.back() == '\r') part.pop_back();
                splitLines.push_back(trimCopy(part));
            }
        }

        if (ok && splitLines.size() == activeIdx.size()) {
            for (size_t k = 0; k < activeIdx.size(); ++k) {
                outTranslated[activeIdx[k]] = splitLines[k];
                if (!splitLines[k].empty()) anyOk = true;
            }
        } else {
            // Fallback per-line translation for this small batch so line mapping never drifts
            for (size_t idx : activeIdx) {
                if (isCancelled && isCancelled()) return false;
                std::string singleOut;
                if (translateTextChunk(trimCopy(sourceLines[idx]), tl, singleOut) && !singleOut.empty()) {
                    outTranslated[idx] = trimCopy(singleOut);
                    anyOk = true;
                } else {
                    outTranslated[idx] = sourceLines[idx];
                }
            }
        }
    }

    return anyOk;
}

} // namespace muzeon
