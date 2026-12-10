#include "HttpClient.hpp"
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <future>
#include <iomanip>
#include <sstream>

namespace muzeon {

namespace {

struct WinHttpHandle {
    HINTERNET h = nullptr;
    ~WinHttpHandle() {
        if (h) WinHttpCloseHandle(h);
    }
    operator HINTERNET() const { return h; }
};

std::string toLowerAsciiCopy(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trimAsciiCopy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && static_cast<unsigned char>(s[a]) <= 32) ++a;
    size_t b = s.size();
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 32) --b;
    return s.substr(a, b - a);
}

bool isAsciiSafeHeaderVal(const std::string& v) {
    for (unsigned char c : v) {
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}

bool hasValidAudioPayload(const std::vector<uint8_t>& b) {
    if (b.size() < 64) {
        return false;
    }

    const size_t headCheckLen = std::min<size_t>(b.size(), 256);
    const std::string head(b.begin(), b.begin() + headCheckLen);
    const std::string lowerHead = toLowerAsciiCopy(head);
    if (lowerHead.find("<!doctype") != std::string::npos ||
        lowerHead.find("<html") != std::string::npos ||
        lowerHead.find("<head") != std::string::npos ||
        lowerHead.find("<script") != std::string::npos ||
        lowerHead.find("<?xml") != std::string::npos ||
        lowerHead.find("failed to get") != std::string::npos ||
        lowerHead.find("\"error\"") != std::string::npos ||
        lowerHead.find("access denied") != std::string::npos ||
        lowerHead.find("403 forbidden") != std::string::npos ||
        lowerHead.find("404 not found") != std::string::npos) {
        return false;
    }

    // Standard container / tag headers at offset 0
    const bool isId3 = b[0] == 'I' && b[1] == 'D' && b[2] == '3';
    const bool isFlac = b[0] == 'f' && b[1] == 'L' && b[2] == 'a' && b[3] == 'C';
    const bool isOgg = b[0] == 'O' && b[1] == 'g' && b[2] == 'g' && b[3] == 'S';
    const bool isRiffWave = b.size() >= 12 &&
                            b[0] == 'R' && b[1] == 'I' && b[2] == 'F' && b[3] == 'F' &&
                            b[8] == 'W' && b[9] == 'A' && b[10] == 'V' && b[11] == 'E';
    const bool isFtyp = b.size() >= 12 && b[4] == 'f' && b[5] == 't' && b[6] == 'y' && b[7] == 'p';
    if (isId3 || isFlac || isOgg || isRiffWave || isFtyp) {
        return true;
    }

    // Reject mostly-printable-ASCII text/JSON stubs before scanning for raw sync bytes
    size_t printableAscii = 0;
    const size_t textProbeLen = std::min<size_t>(b.size(), 96);
    for (size_t i = 0; i < textProbeLen; ++i) {
        const uint8_t ch = b[i];
        if ((ch >= 0x20 && ch <= 0x7E) || ch == '\r' || ch == '\n' || ch == '\t') {
            ++printableAscii;
        }
    }
    if (printableAscii * 10 >= textProbeLen * 9) {
        return false;
    }

    // Scan leading bytes (or after zero-padding) for genuine MPEG/ADTS audio frame sync
    const size_t scanLimit = std::min<size_t>(b.size() - 3, 512);
    for (size_t i = 0; i < scanLimit; ++i) {
        if (b[i] == 0xFF) {
            const uint8_t b1 = b[i + 1];
            const uint8_t b2 = b[i + 2];
            const bool isMpegSync = ((b1 & 0xE0) == 0xE0) &&
                                    ((b1 & 0x06) != 0x00) &&
                                    ((b2 & 0xF0) != 0xF0) &&
                                    ((b2 & 0x0C) != 0x0C);
            const bool isAdtsSync = ((b1 & 0xF6) == 0xF0) &&
                                    ((b2 & 0x3C) != 0x3C);
            if (isMpegSync || isAdtsSync) {
                return true;
            }
        }
    }

    return false;
}

bool startsWithExtM3u(const std::vector<uint8_t>& b) {
    if (b.size() < 7) return false;
    size_t pos = 0;
    if (b.size() >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) {
        pos = 3;
    }
    while (pos < b.size() && (b[pos] == ' ' || b[pos] == '\t' || b[pos] == '\r' || b[pos] == '\n')) {
        ++pos;
    }
    if (pos + 7 > b.size()) return false;
    return std::string(reinterpret_cast<const char*>(b.data() + pos), 7) == "#EXTM3U";
}

std::string resolveRelativePlaylistUrl(const std::string& rawUri, const std::string& playlistUrl) {
    const std::string uri = trimAsciiCopy(rawUri);
    if (uri.empty()) return "";
    if (uri.rfind("http://", 0) == 0 || uri.rfind("https://", 0) == 0) return uri;
    if (uri.rfind("//", 0) == 0) return "https:" + uri;

    const size_t schemeEnd = playlistUrl.find("://");
    if (schemeEnd == std::string::npos) return uri;
    const size_t hostEnd = playlistUrl.find('/', schemeEnd + 3);
    const std::string origin = (hostEnd == std::string::npos) ? playlistUrl : playlistUrl.substr(0, hostEnd);
    if (uri[0] == '/') return origin + uri;

    const size_t qPos = playlistUrl.find('?');
    const std::string baseNoQ = (qPos == std::string::npos) ? playlistUrl : playlistUrl.substr(0, qPos);
    const size_t slash = baseNoQ.find_last_of('/');
    if (slash != std::string::npos && slash > schemeEnd + 2) {
        return baseNoQ.substr(0, slash + 1) + uri;
    }
    return origin + "/" + uri;
}

bool parseM3u8AudioSegments(
    const std::string& m3u8Text,
    const std::string& playlistUrl,
    std::vector<std::string>& outSegments,
    bool& outEncrypted
) {
    outSegments.clear();
    outEncrypted = false;

    std::istringstream iss(m3u8Text);
    std::string line;
    bool hasExtM3u = false;

    while (std::getline(iss, line)) {
        const std::string trimmed = trimAsciiCopy(line);
        if (trimmed.empty()) continue;

        if (!hasExtM3u) {
            std::string check = trimmed;
            if (check.size() >= 3 &&
                static_cast<unsigned char>(check[0]) == 0xEF &&
                static_cast<unsigned char>(check[1]) == 0xBB &&
                static_cast<unsigned char>(check[2]) == 0xBF) {
                check = trimAsciiCopy(check.substr(3));
            }
            if (check == "#EXTM3U") {
                hasExtM3u = true;
                continue;
            }
        }

        if (trimmed[0] == '#') {
            const std::string lower = toLowerAsciiCopy(trimmed);
            if (lower.rfind("#ext-x-key", 0) == 0) {
                if (lower.find("method=none") == std::string::npos) {
                    outEncrypted = true;
                    return false;
                }
            } else if (lower.rfind("#ext-x-stream-inf", 0) == 0) {
                return false;
            } else if (lower.rfind("#ext-x-map:", 0) == 0) {
                const size_t uriKey = lower.find("uri=");
                if (uriKey != std::string::npos) {
                    size_t valStart = uriKey + 4;
                    while (valStart < trimmed.size() && (trimmed[valStart] == ' ' || trimmed[valStart] == '"' || trimmed[valStart] == '\'')) {
                        ++valStart;
                    }
                    size_t valEnd = valStart;
                    while (valEnd < trimmed.size() && trimmed[valEnd] != '"' && trimmed[valEnd] != '\'' && trimmed[valEnd] != ',') {
                        ++valEnd;
                    }
                    const std::string mapUri = resolveRelativePlaylistUrl(
                        trimmed.substr(valStart, valEnd - valStart),
                        playlistUrl
                    );
                    if (!mapUri.empty()) {
                        outSegments.push_back(mapUri);
                    }
                }
            }
            continue;
        }

        const std::string segUrl = resolveRelativePlaylistUrl(trimmed, playlistUrl);
        if (segUrl.rfind("http://", 0) == 0 || segUrl.rfind("https://", 0) == 0) {
            outSegments.push_back(segUrl);
        }
    }

    return hasExtM3u && !outSegments.empty();
}

HttpResponse executeRequest(
    const std::string& url,
    const wchar_t* method,
    const std::string& body,
    const std::vector<std::string>& extraHeaders,
    int timeoutMs,
    const std::string& referer,
    const std::string& cookie,
    bool readBody,
    size_t maxBodyBytes = 0
) {
    HttpResponse result;
    const std::wstring wUrl = HttpClient::utf8ToWide(url);

    URL_COMPONENTS comps{};
    comps.dwStructSize = sizeof(comps);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[2048]{};
    comps.lpszHostName = hostBuf;
    comps.dwHostNameLength = _countof(hostBuf);
    comps.lpszUrlPath = pathBuf;
    comps.dwUrlPathLength = _countof(pathBuf);

    if (!WinHttpCrackUrl(wUrl.c_str(), 0, 0, &comps)) {
        result.error = "Invalid URL (" + std::to_string(GetLastError()) + ")";
        return result;
    }

    WinHttpHandle session{ WinHttpOpen(
        L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    ) };
    if (!session.h) {
        result.error = "WinHttpOpen failed (" + std::to_string(GetLastError()) + ")";
        return result;
    }

    WinHttpSetTimeouts(session, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

#ifdef WINHTTP_OPTION_DECOMPRESSION
    DWORD decompFlags = WINHTTP_DECOMPRESSION_FLAG_ALL;
    WinHttpSetOption(session, WINHTTP_OPTION_DECOMPRESSION, &decompFlags, sizeof(decompFlags));
#endif

    WinHttpHandle connect{ WinHttpConnect(session, hostBuf, comps.nPort, 0) };
    if (!connect.h) {
        result.error = "WinHttpConnect failed (" + std::to_string(GetLastError()) + ")";
        return result;
    }

    const DWORD flags = (comps.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    WinHttpHandle request{ WinHttpOpenRequest(
        connect,
        method,
        pathBuf,
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        flags
    ) };
    if (!request.h) {
        result.error = "WinHttpOpenRequest failed (" + std::to_string(GetLastError()) + ")";
        return result;
    }

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    std::wstring headersStr =
        L"Accept: text/html,application/json,application/xhtml+xml,*/*;q=0.8\r\n"
        L"Accept-Language: ru-RU,ru;q=0.9,en-US;q=0.8,en;q=0.7\r\n";
    if (!referer.empty() && isAsciiSafeHeaderVal(referer)) {
        headersStr += L"Referer: " + HttpClient::utf8ToWide(referer) + L"\r\n";
    }
    if (!cookie.empty() && isAsciiSafeHeaderVal(cookie)) {
        headersStr += L"Cookie: " + HttpClient::utf8ToWide(cookie) + L"\r\n";
    }
    for (const auto& h : extraHeaders) {
        headersStr += HttpClient::utf8ToWide(h);
        headersStr += L"\r\n";
    }

    const void* payload = body.empty() ? WINHTTP_NO_REQUEST_DATA : body.data();
    const DWORD payloadSize = static_cast<DWORD>(body.size());

    if (!WinHttpSendRequest(
            request,
            headersStr.c_str(),
            static_cast<DWORD>(headersStr.size()),
            const_cast<void*>(payload),
            payloadSize,
            payloadSize,
            0
        )) {
        result.error = "WinHttpSendRequest failed (" + std::to_string(GetLastError()) + ")";
        return result;
    }

    if (!WinHttpReceiveResponse(request, nullptr)) {
        result.error = "WinHttpReceiveResponse failed (" + std::to_string(GetLastError()) + ")";
        return result;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(
        request,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX,
        &statusCode,
        &statusSize,
        WINHTTP_NO_HEADER_INDEX
    );
    result.statusCode = static_cast<int>(statusCode);

    wchar_t ctBuf[256]{};
    DWORD ctSize = sizeof(ctBuf);
    if (WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_CONTENT_TYPE,
            WINHTTP_HEADER_NAME_BY_INDEX,
            ctBuf,
            &ctSize,
            WINHTTP_NO_HEADER_INDEX
        )) {
        result.contentType = toLowerAsciiCopy(HttpClient::wideToUtf8(ctBuf));
    }

    // Parse total resource length from Content-Range ("bytes 0-1023/123456") or Content-Length
    wchar_t crBuf[128]{};
    DWORD crSize = sizeof(crBuf);
    if (WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_CONTENT_RANGE,
            WINHTTP_HEADER_NAME_BY_INDEX,
            crBuf,
            &crSize,
            WINHTTP_NO_HEADER_INDEX
        )) {
        const std::string cr = HttpClient::wideToUtf8(crBuf);
        const size_t slash = cr.find('/');
        if (slash != std::string::npos) {
            const std::string totalStr = trimAsciiCopy(cr.substr(slash + 1));
            if (!totalStr.empty() && totalStr != "*") {
                try {
                    result.totalLength = std::stoll(totalStr);
                } catch (...) {
                }
            }
        }
    }
    if (result.totalLength < 0) {
        wchar_t clBuf[64]{};
        DWORD clSize = sizeof(clBuf);
        if (WinHttpQueryHeaders(
                request,
                WINHTTP_QUERY_CONTENT_LENGTH,
                WINHTTP_HEADER_NAME_BY_INDEX,
                clBuf,
                &clSize,
                WINHTTP_NO_HEADER_INDEX
            )) {
            try {
                result.totalLength = std::stoll(trimAsciiCopy(HttpClient::wideToUtf8(clBuf)));
            } catch (...) {
            }
        }
    }

    // Collect Set-Cookie pairs (name=value)
    {
        DWORD cookieIdx = 0;
        while (true) {
            wchar_t ckBuf[1024]{};
            DWORD ckSize = sizeof(ckBuf);
            if (!WinHttpQueryHeaders(
                    request,
                    WINHTTP_QUERY_SET_COOKIE,
                    WINHTTP_HEADER_NAME_BY_INDEX,
                    ckBuf,
                    &ckSize,
                    &cookieIdx
                )) {
                break;
            }
            const std::string rawCk = HttpClient::wideToUtf8(ckBuf);
            const size_t semi = rawCk.find(';');
            const std::string pair = trimAsciiCopy(semi == std::string::npos ? rawCk : rawCk.substr(0, semi));
            if (!pair.empty() && pair.find('=') != std::string::npos) {
                if (!result.setCookie.empty()) result.setCookie += "; ";
                result.setCookie += pair;
            }
        }
    }

    if (!readBody) {
        return result;
    }

    DWORD bytesAvailable = 0;
    while (WinHttpQueryDataAvailable(request, &bytesAvailable) && bytesAvailable > 0) {
        DWORD toRead = bytesAvailable;
        if (maxBodyBytes > 0) {
            if (result.body.size() >= maxBodyBytes) break;
            const size_t remaining = maxBodyBytes - result.body.size();
            if (toRead > remaining) toRead = static_cast<DWORD>(remaining);
        }
        const size_t offset = result.body.size();
        result.body.resize(offset + toRead);
        DWORD bytesRead = 0;
        if (!WinHttpReadData(request, result.body.data() + offset, toRead, &bytesRead)) {
            result.error = "WinHttpReadData failed (" + std::to_string(GetLastError()) + ")";
            break;
        }
        result.body.resize(offset + bytesRead);
        if (bytesRead == 0 || (maxBodyBytes > 0 && result.body.size() >= maxBodyBytes)) {
            break;
        }
    }

    return result;
}

} // namespace

HttpResponse HttpClient::get(const std::string& url, int timeoutMs, const std::string& referer, const std::string& cookie) {
    return executeRequest(url, L"GET", "", {}, timeoutMs, referer, cookie, true);
}

HttpResponse HttpClient::getHeadBytes(const std::string& url, size_t maxBytes, int timeoutMs, const std::string& referer, const std::string& cookie) {
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        HttpResponse invalid;
        invalid.error = "Invalid URL scheme";
        return invalid;
    }
    const size_t cap = std::max<size_t>(512, maxBytes);
    const std::string rangeHdr = "Range: bytes=0-" + std::to_string(cap - 1);
    HttpResponse res = executeRequest(url, L"GET", "", { rangeHdr }, timeoutMs, referer, cookie, true, cap);
    if (res.statusCode == 416 || res.statusCode == 400 || res.statusCode == 405 || res.statusCode == 501 || res.statusCode == 0) {
        res = executeRequest(url, L"GET", "", {}, timeoutMs, referer, cookie, true, cap);
    }
    if ((res.statusCode == 403 || res.statusCode == 400) && !referer.empty()) {
        res = executeRequest(url, L"GET", "", { rangeHdr }, timeoutMs, "", cookie, true, cap);
        if (res.statusCode < 200 || res.statusCode >= 300) {
            res = executeRequest(url, L"GET", "", {}, timeoutMs, "", cookie, true, cap);
        }
    }
    return res;
}

HttpResponse HttpClient::postJson(
    const std::string& url,
    const std::string& jsonBody,
    const std::vector<std::string>& extraHeaders,
    int timeoutMs
) {
    std::vector<std::string> headers = extraHeaders;
    headers.push_back("Content-Type: application/json");
    return executeRequest(url, L"POST", jsonBody, headers, timeoutMs, "", "", true);
}

HttpResponse HttpClient::postForm(
    const std::string& url,
    const std::string& formBody,
    const std::vector<std::string>& extraHeaders,
    int timeoutMs,
    const std::string& referer
) {
    std::vector<std::string> headers = extraHeaders;
    headers.push_back("Content-Type: application/x-www-form-urlencoded");
    return executeRequest(url, L"POST", formBody, headers, timeoutMs, referer, "", true);
}

bool HttpClient::checkAudioUrlValid(const std::string& url, int timeoutMs, const std::string& referer, const std::string& cookie) {
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        return false;
    }

    const std::string lowerUrl = toLowerAsciiCopy(url);
    const bool likelyM3u8 = (lowerUrl.find(".m3u8") != std::string::npos);

    auto probeM3u8Segments = [&](const std::string& playlistText) -> bool {
        std::vector<std::string> segments;
        bool encrypted = false;
        if (!parseM3u8AudioSegments(playlistText, url, segments, encrypted) || encrypted || segments.empty()) {
            return false;
        }
        const std::string& firstSeg = segments[0];
        HttpResponse segRes = executeRequest(firstSeg, L"GET", "", { "Range: bytes=0-1023" }, timeoutMs, referer, cookie, true, 1024);
        if (segRes.statusCode == 416 || segRes.statusCode == 400 || segRes.statusCode == 405 || segRes.statusCode == 501 || segRes.statusCode == 0) {
            segRes = executeRequest(firstSeg, L"GET", "", {}, timeoutMs, referer, cookie, true, 1024);
        }
        return segRes.ok() && hasValidAudioPayload(segRes.body);
    };

    if (likelyM3u8) {
        const HttpResponse m3Res = executeRequest(url, L"GET", "", {}, timeoutMs, referer, cookie, true, 262144);
        if (!m3Res.ok() || !startsWithExtM3u(m3Res.body)) {
            return false;
        }
        return probeM3u8Segments(m3Res.text());
    }

    HttpResponse res = executeRequest(url, L"GET", "", { "Range: bytes=0-1023" }, timeoutMs, referer, cookie, true, 1024);
    if (res.statusCode == 416 || res.statusCode == 400 || res.statusCode == 405 || res.statusCode == 501 || res.statusCode == 0) {
        res = executeRequest(url, L"GET", "", {}, timeoutMs, referer, cookie, true, 1024);
    }
    if ((res.statusCode == 403 || res.statusCode == 400) && !referer.empty()) {
        res = executeRequest(url, L"GET", "", { "Range: bytes=0-1023" }, timeoutMs, "", cookie, true, 1024);
        if (res.statusCode < 200 || res.statusCode >= 300) {
            res = executeRequest(url, L"GET", "", {}, timeoutMs, "", cookie, true, 1024);
        }
    }
    if (res.statusCode < 200 || res.statusCode >= 300) {
        return false;
    }
    if (startsWithExtM3u(res.body)) {
        const HttpResponse fullM3 = executeRequest(url, L"GET", "", {}, timeoutMs, referer, cookie, true, 262144);
        if (!fullM3.ok() || !startsWithExtM3u(fullM3.body)) return false;
        return probeM3u8Segments(fullM3.text());
    }
    if (res.contentType.find("text/html") != std::string::npos ||
        res.contentType.find("application/xhtml") != std::string::npos ||
        res.contentType.find("text/plain") != std::string::npos ||
        res.contentType.find("application/json") != std::string::npos ||
        res.contentType.find("application/xml") != std::string::npos) {
        return false;
    }
    // Reject tiny error stubs (e.g. 29-byte "failed to get file info" or 2KB protection/error pages)
    if (res.totalLength >= 0 && res.totalLength < 16384) {
        return false;
    }
    if (res.statusCode == 200 && res.totalLength < 0 && res.body.size() < 512) {
        return false;
    }
    return hasValidAudioPayload(res.body);
}

bool HttpClient::downloadToFile(
    const std::string& url,
    const std::wstring& destinationPath,
    std::string& outError,
    const std::string& referer,
    const std::string& cookie
) {
    HttpResponse res = get(url, 45000, referer, cookie);
    if ((res.statusCode == 403 || res.statusCode == 400) && !referer.empty()) {
        res = get(url, 45000, "", cookie);
    }
    if (!res.ok()) {
        outError = res.error.empty()
            ? ("HTTP error " + std::to_string(res.statusCode))
            : res.error;
        return false;
    }

    if (startsWithExtM3u(res.body)) {
        std::vector<std::string> segments;
        bool encrypted = false;
        if (!parseM3u8AudioSegments(res.text(), url, segments, encrypted)) {
            outError = encrypted
                ? "Аудиопоток защищён DRM"
                : "Плейлист HLS не содержит поддерживаемых аудиосегментов";
            return false;
        }

        std::vector<std::vector<uint8_t>> segBuffers(segments.size());
        std::atomic<size_t> nextIdx{ 0 };
        std::atomic<bool> failed{ false };
        const size_t workerCount = std::min<size_t>(6, segments.size());

        std::vector<std::future<void>> workers;
        workers.reserve(workerCount);
        for (size_t w = 0; w < workerCount; ++w) {
            workers.push_back(std::async(std::launch::async, [&]() {
                while (!failed.load()) {
                    const size_t idx = nextIdx.fetch_add(1);
                    if (idx >= segments.size()) break;
                    HttpResponse segRes = get(segments[idx], 20000, referer, cookie);
                    if (!segRes.ok() && !referer.empty()) {
                        segRes = get(segments[idx], 20000, "", cookie);
                    }
                    if (!segRes.ok() || segRes.body.empty()) {
                        failed.store(true);
                        return;
                    }
                    segBuffers[idx] = std::move(segRes.body);
                }
            }));
        }
        for (auto& fut : workers) {
            fut.get();
        }
        if (failed.load()) {
            outError = "Не удалось скачать один из аудиосегментов HLS";
            return false;
        }

        size_t totalSize = 0;
        for (const auto& sb : segBuffers) totalSize += sb.size();
        std::vector<uint8_t> assembled;
        assembled.reserve(totalSize);
        for (const auto& sb : segBuffers) {
            assembled.insert(assembled.end(), sb.begin(), sb.end());
        }

        if (assembled.size() < 8192 || !hasValidAudioPayload(assembled)) {
            outError = "Собранный HLS-поток не содержит корректных аудиоданных (" +
                       std::to_string(assembled.size()) + " Б)";
            return false;
        }

        std::ofstream file(destinationPath, std::ios::binary | std::ios::trunc);
        if (!file) {
            outError = "Cannot open target file for writing";
            return false;
        }
        file.write(reinterpret_cast<const char*>(assembled.data()), static_cast<std::streamsize>(assembled.size()));
        return file.good();
    }

    if (res.contentType.find("text/html") != std::string::npos ||
        res.contentType.find("application/xhtml") != std::string::npos ||
        res.contentType.find("application/json") != std::string::npos) {
        outError = "Источник вернул HTML/JSON вместо аудиофайла";
        return false;
    }
    if (res.body.size() < 8192 || !hasValidAudioPayload(res.body)) {
        outError = "Сервер вернул некорректный аудиопоток или заглушку (" +
                   std::to_string(res.body.size()) + " Б)";
        return false;
    }

    std::ofstream file(destinationPath, std::ios::binary | std::ios::trunc);
    if (!file) {
        outError = "Cannot open target file for writing";
        return false;
    }
    file.write(reinterpret_cast<const char*>(res.body.data()), static_cast<std::streamsize>(res.body.size()));
    return file.good();
}

std::string HttpClient::urlEncode(const std::string& value) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex;

    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << static_cast<char>(c);
        } else {
            escaped << std::uppercase << '%' << std::setw(2) << static_cast<int>(c) << std::nouppercase;
        }
    }
    return escaped.str();
}

std::string HttpClient::urlEncodePath(const std::string& path) {
    std::string out;
    out.reserve(path.size() * 2);
    size_t start = 0;
    while (start <= path.size()) {
        const size_t slash = path.find('/', start);
        const std::string seg = (slash == std::string::npos)
            ? path.substr(start)
            : path.substr(start, slash - start);
        out += urlEncode(seg);
        if (slash == std::string::npos) break;
        out.push_back('/');
        start = slash + 1;
    }
    return out;
}

std::wstring HttpClient::utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), len);
    return wide;
}

std::string HttpClient::wideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string utf8(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), len, nullptr, nullptr);
    return utf8;
}

} // namespace muzeon
