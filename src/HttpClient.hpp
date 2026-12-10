#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace muzeon {

struct HttpResponse {
    int statusCode = 0;
    std::string contentType;
    std::string setCookie;
    long long totalLength = -1;
    std::vector<uint8_t> body;
    std::string error;

    bool ok() const { return statusCode >= 200 && statusCode < 300; }
    std::string text() const {
        return std::string(body.begin(), body.end());
    }
};

class HttpClient {
public:
    static HttpResponse get(
        const std::string& url,
        int timeoutMs = 12000,
        const std::string& referer = "",
        const std::string& cookie = ""
    );
    static HttpResponse getHeadBytes(
        const std::string& url,
        size_t maxBytes = 32768,
        int timeoutMs = 4500,
        const std::string& referer = "",
        const std::string& cookie = ""
    );
    static HttpResponse postJson(
        const std::string& url,
        const std::string& jsonBody,
        const std::vector<std::string>& extraHeaders = {},
        int timeoutMs = 15000
    );
    static HttpResponse postForm(
        const std::string& url,
        const std::string& formBody,
        const std::vector<std::string>& extraHeaders = {},
        int timeoutMs = 12000,
        const std::string& referer = ""
    );
    static bool checkAudioUrlValid(
        const std::string& url,
        int timeoutMs = 3000,
        const std::string& referer = "",
        const std::string& cookie = ""
    );
    static bool downloadToFile(
        const std::string& url,
        const std::wstring& destinationPath,
        std::string& outError,
        const std::string& referer = "",
        const std::string& cookie = ""
    );
    static std::string urlEncode(const std::string& value);
    static std::string urlEncodePath(const std::string& path);
    static std::wstring utf8ToWide(const std::string& utf8);
    static std::string wideToUtf8(const std::wstring& wide);
};

} // namespace muzeon
