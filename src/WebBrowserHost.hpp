#pragma once
#include "Types.hpp"
#include <functional>
#include <string>
#include <vector>
#include <windows.h>

namespace muzeon {

class WebBrowserHost {
public:
    using AudioDetectedCallback = std::function<void(const std::string& url, const std::string& title)>;

    WebBrowserHost() = default;
    ~WebBrowserHost();

    bool hasNativeWebView() const;
    void initialize(HWND parentHwnd, const RECT& bounds, AudioDetectedCallback onAudioFound);
    void setBounds(const RECT& bounds);
    void setVisible(bool visible);
    void navigate(const std::string& url);
    void goBack();
    void goForward();
    void reload();
    void scanPageForAudio();

    // Fast WinHTTP HTML/audio link extractor (works with or without WebView2)
    static std::vector<TrackMetadata> parsePageAudioLinks(
        const std::string& pageUrl,
        const std::vector<std::string>& customRules,
        std::string& outPageTitle,
        std::string& outError
    );

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace muzeon
