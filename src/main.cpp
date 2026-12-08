#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include "AppIconData.hpp"
#include "AudioConverter.hpp"
#include "AudioPlayer.hpp"
#include "HttpClient.hpp"
#include "ParserEngine.hpp"
#include "Sanitizer.hpp"
#include "TagWriter.hpp"
#include "Types.hpp"
#include "WebBrowserHost.hpp"
#include "resource.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

ID3D11Device* g_pd3dDevice = nullptr;
ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
IDXGISwapChain* g_pSwapChain = nullptr;
ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

void CreateRenderTarget() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer))) && pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    const HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        0,
        featureLevelArray,
        2,
        D3D11_SDK_VERSION,
        &sd,
        &g_pSwapChain,
        &g_pd3dDevice,
        &featureLevel,
        &g_pd3dDeviceContext
    );
    if (FAILED(res)) return false;
    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

ID3D11ShaderResourceView* CreateTextureFromMemory(const uint8_t* bytes, size_t size) {
    if (!g_pd3dDevice || !bytes || size == 0) return nullptr;
    int w = 0, h = 0, channels = 0;
    unsigned char* pixels = stbi_load_from_memory(bytes, static_cast<int>(size), &w, &h, &channels, 4);
    if (!pixels) return nullptr;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(w);
    desc.Height = static_cast<UINT>(h);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA subResource{};
    subResource.pSysMem = pixels;
    subResource.SysMemPitch = static_cast<UINT>(w * 4);

    ID3D11Texture2D* pTexture = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (SUCCEEDED(g_pd3dDevice->CreateTexture2D(&desc, &subResource, &pTexture)) && pTexture) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = desc.MipLevels;
        g_pd3dDevice->CreateShaderResourceView(pTexture, &srvDesc, &srv);
        pTexture->Release();
    }

    stbi_image_free(pixels);
    return srv;
}

HICON CreateHIconFromPngBytes(const uint8_t* pngBytes, size_t pngSize, int targetSize) {
    if (!pngBytes || pngSize == 0 || targetSize <= 0) return nullptr;
    int sw = 0, sh = 0, channels = 0;
    unsigned char* src = stbi_load_from_memory(pngBytes, static_cast<int>(pngSize), &sw, &sh, &channels, 4);
    if (!src || sw <= 0 || sh <= 0) {
        if (src) stbi_image_free(src);
        return nullptr;
    }

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = targetSize;
    bi.bV5Height = -targetSize; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    HDC hdc = GetDC(nullptr);
    void* bitsPtr = nullptr;
    HBITMAP hColorBmp = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bitsPtr, nullptr, 0);
    ReleaseDC(nullptr, hdc);

    if (!hColorBmp || !bitsPtr) {
        if (hColorBmp) DeleteObject(hColorBmp);
        stbi_image_free(src);
        return nullptr;
    }

    auto* dst = static_cast<uint8_t*>(bitsPtr);
    for (int dy = 0; dy < targetSize; ++dy) {
        const double y0 = (static_cast<double>(dy) * sh) / targetSize;
        const double y1 = (static_cast<double>(dy + 1) * sh) / targetSize;
        const int iy0 = std::max(0, static_cast<int>(y0));
        const int iy1 = std::min(sh, std::max(iy0 + 1, static_cast<int>(std::ceil(y1))));

        for (int dx = 0; dx < targetSize; ++dx) {
            const double x0 = (static_cast<double>(dx) * sw) / targetSize;
            const double x1 = (static_cast<double>(dx + 1) * sw) / targetSize;
            const int ix0 = std::max(0, static_cast<int>(x0));
            const int ix1 = std::min(sw, std::max(ix0 + 1, static_cast<int>(std::ceil(x1))));

            double r = 0.0, g = 0.0, b = 0.0, a = 0.0, cnt = 0.0;
            for (int sy = iy0; sy < iy1; ++sy) {
                for (int sx = ix0; sx < ix1; ++sx) {
                    const size_t sIdx = static_cast<size_t>(sy * sw + sx) * 4;
                    const double pa = src[sIdx + 3] / 255.0;
                    r += src[sIdx + 0] * pa;
                    g += src[sIdx + 1] * pa;
                    b += src[sIdx + 2] * pa;
                    a += pa;
                    cnt += 1.0;
                }
            }

            const size_t dIdx = static_cast<size_t>(dy * targetSize + dx) * 4;
            if (a > 1e-6) {
                dst[dIdx + 0] = static_cast<uint8_t>(std::clamp(std::lround(b / a), 0L, 255L));
                dst[dIdx + 1] = static_cast<uint8_t>(std::clamp(std::lround(g / a), 0L, 255L));
                dst[dIdx + 2] = static_cast<uint8_t>(std::clamp(std::lround(r / a), 0L, 255L));
                dst[dIdx + 3] = static_cast<uint8_t>(std::clamp(std::lround((a / cnt) * 255.0), 0L, 255L));
            } else {
                dst[dIdx + 0] = 0;
                dst[dIdx + 1] = 0;
                dst[dIdx + 2] = 0;
                dst[dIdx + 3] = 0;
            }
        }
    }

    stbi_image_free(src);

    HBITMAP hMaskBmp = CreateBitmap(targetSize, targetSize, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = hMaskBmp;
    ii.hbmColor = hColorBmp;
    HICON hIcon = CreateIconIndirect(&ii);

    if (hMaskBmp) DeleteObject(hMaskBmp);
    DeleteObject(hColorBmp);
    return hIcon;
}

std::wstring GetDownloadsFolder() {
    PWSTR pathPtr = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &pathPtr)) && pathPtr) {
        std::wstring result(pathPtr);
        CoTaskMemFree(pathPtr);
        return result;
    }
    return L"C:\\";
}

std::wstring GetLocalAppDataFolder() {
    PWSTR pathPtr = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &pathPtr)) && pathPtr) {
        std::wstring result(pathPtr);
        CoTaskMemFree(pathPtr);
        return result;
    }
    return GetDownloadsFolder();
}

inline const char* T(bool en, const char* ru, const char* enText) {
    return en ? enText : ru;
}

bool DetectSystemDarkTheme() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    const LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size
    );
    if (st == ERROR_SUCCESS) {
        return value == 0;
    }
    return true;
}

bool DetectSystemEnglishLanguage() {
    const LANGID langId = GetUserDefaultUILanguage();
    return PRIMARYLANGID(langId) != LANG_RUSSIAN;
}

bool ResolveDarkTheme(int themeMode) {
    if (themeMode == 1) return true;
    if (themeMode == 2) return false;
    return DetectSystemDarkTheme();
}

bool ResolveEnglishLanguage(int langMode) {
    if (langMode == 1) return false;
    if (langMode == 2) return true;
    return DetectSystemEnglishLanguage();
}

void UpdateMainWindowTitle(HWND hwnd, bool isEnglish) {
    if (!hwnd) return;
    SetWindowTextW(
        hwnd,
        isEnglish
            ? L"Muzeon — Track Parser, Lyrics Search, Normalizer & Player"
            : L"Muzeon — Парсер треков, поиск по тексту, нормалайзер и плеер"
    );
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring PickFolderDialog(HWND owner, const wchar_t* title = L"Выберите папку с музыкой") {
    std::wstring chosen;
    IFileOpenDialog* pDialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pDialog))) && pDialog) {
        DWORD opts = 0;
        if (SUCCEEDED(pDialog->GetOptions(&opts))) {
            pDialog->SetOptions(opts | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);
        }
        pDialog->SetTitle(title);
        if (SUCCEEDED(pDialog->Show(owner))) {
            IShellItem* pItem = nullptr;
            if (SUCCEEDED(pDialog->GetResult(&pItem)) && pItem) {
                PWSTR pathPtr = nullptr;
                if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &pathPtr)) && pathPtr) {
                    chosen = pathPtr;
                    CoTaskMemFree(pathPtr);
                }
                pItem->Release();
            }
        }
        pDialog->Release();
    }
    return chosen;
}

std::string GetLowerExtension(const fs::path& p) {
    std::string ext = WideToUtf8(p.extension().wstring());
    for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return ext;
}

bool IsAudioFilePath(const fs::path& p) {
    const std::string ext = GetLowerExtension(p);
    return ext == ".mp3" || ext == ".flac" || ext == ".wav" ||
           ext == ".ogg" || ext == ".m4a" || ext == ".aac" ||
           ext == ".opus" || ext == ".wma";
}

std::string FormatFileSize(uint64_t bytes, bool en = false) {
    char buf[32]{};
    if (bytes >= 1024ULL * 1024ULL) {
        snprintf(buf, sizeof(buf), en ? "%.1f MB" : "%.1f МБ", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        snprintf(buf, sizeof(buf), en ? "%llu KB" : "%llu КБ", static_cast<unsigned long long>(bytes / 1024ULL));
    } else {
        snprintf(buf, sizeof(buf), en ? "%llu B" : "%llu Б", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

bool IsStrangeFilename(const std::string& filename) {
    const size_t dot = filename.find_last_of('.');
    const std::string stem = (dot == std::string::npos) ? filename : filename.substr(0, dot);
    std::string trimmed;
    for (unsigned char ch : stem) {
        if (ch > 32) trimmed.push_back(static_cast<char>(ch));
    }
    if (trimmed.size() <= 2) return true;

    std::string lowerAscii;
    lowerAscii.reserve(stem.size());
    size_t digitCount = 0;
    size_t letterCount = 0;
    size_t alnumCount = 0;
    size_t hexOrSepCount = 0;
    size_t vowelCount = 0;
    bool hasUtf8NonAscii = false;

    for (unsigned char ch : stem) {
        if (ch >= 0x80) {
            hasUtf8NonAscii = true;
            ++letterCount;
            ++alnumCount;
        } else if (ch >= '0' && ch <= '9') {
            ++digitCount;
            ++alnumCount;
            ++hexOrSepCount;
            lowerAscii.push_back(static_cast<char>(ch));
        } else if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
            const char lc = static_cast<char>(std::tolower(ch));
            ++letterCount;
            ++alnumCount;
            lowerAscii.push_back(lc);
            if ((lc >= 'a' && lc <= 'f')) ++hexOrSepCount;
            if (lc == 'a' || lc == 'e' || lc == 'i' || lc == 'o' || lc == 'u' || lc == 'y') ++vowelCount;
        } else {
            if (ch == '_' || ch == '-') ++hexOrSepCount;
            if (ch == ' ' || ch == '_' || ch == '-') lowerAscii.push_back(static_cast<char>(ch));
        }
    }

    if (letterCount == 0 && !hasUtf8NonAscii) return true;

    static const char* const kGenericStems[] = {
        "audio_track", "audiotrack", "audio track", "track", "song", "music",
        "audio", "sound", "record", "recording", "voice", "untitled",
        "unknown", "download", "file", "noname", "sample", "demo", "mp3"
    };
    for (const char* g : kGenericStems) {
        if (lowerAscii == g) return true;
    }

    static const char* const kGenericPrefixes[] = {
        "track_", "track ", "track-", "audio_", "audio-", "aud_", "aud-",
        "rec_", "rec-", "vk_", "vk-", "moosic_", "song_", "file_", "download_"
    };
    for (const char* pref : kGenericPrefixes) {
        if (lowerAscii.rfind(pref, 0) == 0 && digitCount >= 2) {
            return true;
        }
    }

    if (!hasUtf8NonAscii && stem.size() >= 8 && hexOrSepCount == stem.size() && digitCount >= 2) {
        return true;
    }
    if (alnumCount > 0 && (digitCount * 100 / alnumCount) >= 55) {
        return true;
    }
    if (!hasUtf8NonAscii && letterCount >= 5 && vowelCount == 0) {
        return true;
    }
    return false;
}

std::string FoldUtf8ForFilter(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(input[i]);
        if (c < 0x80) {
            if (c >= 'A' && c <= 'Z') {
                out.push_back(static_cast<char>(c - 'A' + 'a'));
            } else if (c <= 32) {
                out.push_back(' ');
            } else {
                out.push_back(static_cast<char>(c));
            }
        } else if (i + 1 < input.size()) {
            const unsigned char c2 = static_cast<unsigned char>(input[i + 1]);
            if (c == 0xD0 && c2 >= 0x90 && c2 <= 0x9F) {
                out.push_back(static_cast<char>(0xD0));
                out.push_back(static_cast<char>(c2 + 0x20));
                ++i;
            } else if (c == 0xD0 && c2 >= 0xA0 && c2 <= 0xAF) {
                out.push_back(static_cast<char>(0xD1));
                out.push_back(static_cast<char>(c2 - 0x20));
                ++i;
            } else if (c == 0xD0 && c2 == 0x81) {
                // Ё -> е for convenient matching
                out.push_back(static_cast<char>(0xD0));
                out.push_back(static_cast<char>(0xB5));
                ++i;
            } else if (c == 0xD1 && c2 == 0x91) {
                // ё -> е
                out.push_back(static_cast<char>(0xD0));
                out.push_back(static_cast<char>(0xB5));
                ++i;
            } else {
                out.push_back(static_cast<char>(c));
                out.push_back(static_cast<char>(c2));
                ++i;
            }
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::vector<std::string> SplitFilterTokens(const std::string& filterRaw) {
    const std::string folded = FoldUtf8ForFilter(filterRaw);
    std::stringstream ss(folded);
    std::string tok;
    std::vector<std::string> tokens;
    while (ss >> tok) {
        tokens.push_back(std::move(tok));
    }
    return tokens;
}

bool MatchesTrackFilter(
    const muzeon::TrackMetadata& t,
    const std::vector<std::string>& tokens,
    bool includeFavoriteStatus = false
) {
    if (tokens.empty()) return true;
    std::string hay = t.artist + " " + t.title + " " + t.album + " " +
                      t.format + " " + t.sourceLabel + " " + t.cleanFilename;
    if (includeFavoriteStatus) {
        hay += t.isDownloaded ? " скачано downloaded" : " не скачано not downloaded";
    }
    const std::string foldedHay = FoldUtf8ForFilter(hay);
    for (const auto& tok : tokens) {
        if (foldedHay.find(tok) == std::string::npos) {
            return false;
        }
    }
    return true;
}

bool MatchesAlbumFilter(
    const muzeon::AlbumMetadata& alb,
    const std::vector<std::string>& tokens
) {
    if (tokens.empty()) return true;
    std::string hay = alb.artist + " " + alb.title + " " + alb.sourceLabel + " " + alb.formatsSummary;
    for (const auto& t : alb.tracks) {
        hay += " " + t.artist + " " + t.title + " " + t.format;
    }
    const std::string foldedHay = FoldUtf8ForFilter(hay);
    for (const auto& tok : tokens) {
        if (foldedHay.find(tok) == std::string::npos) {
            return false;
        }
    }
    return true;
}

std::vector<size_t> BuildFilteredSortedTrackIndices(
    const std::vector<muzeon::TrackMetadata>& list,
    const std::vector<std::string>& tokens,
    int sortMode,
    bool includeFavoriteStatus = false
) {
    std::vector<size_t> indices;
    indices.reserve(list.size());
    for (size_t i = 0; i < list.size(); ++i) {
        if (MatchesTrackFilter(list[i], tokens, includeFavoriteStatus)) {
            indices.push_back(i);
        }
    }
    if (sortMode == 0 || indices.size() <= 1) {
        return indices;
    }

    auto cmpFold = [](const std::string& a, const std::string& b) {
        return FoldUtf8ForFilter(a) < FoldUtf8ForFilter(b);
    };

    std::stable_sort(indices.begin(), indices.end(), [&](size_t ia, size_t ib) {
        const auto& a = list[ia];
        const auto& b = list[ib];
        switch (sortMode) {
        case 1: return cmpFold(a.title, b.title);
        case 2: return cmpFold(a.artist, b.artist);
        case 3: {
            const int da = a.durationSec > 0 ? a.durationSec : 999999;
            const int db = b.durationSec > 0 ? b.durationSec : 999999;
            return da < db;
        }
        case 4: return a.durationSec > b.durationSec;
        case 5: return cmpFold(a.format, b.format);
        case 6: return cmpFold(a.sourceLabel, b.sourceLabel);
        default: return ia < ib;
        }
    });
    return indices;
}

std::string FormatTime(float sec) {
    if (sec <= 0.0f) return "0:00";
    const int total = static_cast<int>(sec);
    const int m = total / 60;
    const int s = total % 60;
    char buf[16]{};
    snprintf(buf, sizeof(buf), "%d:%02d", m, s);
    return buf;
}

std::string FormatDurationCol(int sec) {
    if (sec <= 0) return "—:—";
    const int m = sec / 60;
    const int s = sec % 60;
    char buf[16]{};
    snprintf(buf, sizeof(buf), "%02d:%02d", m, s);
    return buf;
}

std::string EllipsizeUtf8ToWidth(const std::string& raw, float maxWidth) {
    std::string clean;
    clean.reserve(raw.size());
    bool prevSpace = false;
    for (unsigned char ch : raw) {
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
            if (!prevSpace && !clean.empty()) {
                clean.push_back(' ');
                prevSpace = true;
            }
        } else {
            clean.push_back(static_cast<char>(ch));
            prevSpace = false;
        }
    }
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    if (clean.empty()) return "";
    if (maxWidth <= 24.0f) return "...";
    if (ImGui::CalcTextSize(clean.c_str()).x <= maxWidth) return clean;

    size_t cut = clean.size();
    while (cut > 0) {
        --cut;
        if ((static_cast<unsigned char>(clean[cut]) & 0xC0) == 0x80) continue;
        std::string candidate = clean.substr(0, cut);
        while (!candidate.empty() && candidate.back() == ' ') candidate.pop_back();
        candidate += "...";
        if (ImGui::CalcTextSize(candidate.c_str()).x <= maxWidth) {
            return candidate;
        }
    }
    return "...";
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) {
        return TRUE;
    }
    switch (msg) {
    case WM_SIZE:
        if (g_pd3dDevice && wParam != SIZE_MINIMIZED) {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, LOWORD(lParam), HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

struct FolderSanitizeEntry {
    fs::path srcPath;
    std::string originalName;
    std::string cleanedName;
    std::string finalTargetName;
    std::string removedSummary;
    muzeon::AudioFileTagInfo tagInfo;
    bool hasStrangeName = false;
    bool useMetadataName = false;
    bool willChange = false;
    bool copied = false;
};

struct FolderConvertEntry {
    fs::path srcPath;
    std::string originalName;
    std::string srcFormat;
    uint64_t sizeBytes = 0;
    std::string targetName;
    std::string statusText = "В очереди";
    int statusState = 0; // 0=pending, 1=running, 2=done, 3=already exists, -1=error
    bool selected = true;
};

struct AppState {
    int activeTab = 0; // 0=Search, 1=Favorites, 2=Wave, 3=Lyrics, 4=Sanitizer, 5=URL Parser, 6=Converter
    int themeMode = 0; // 0=System, 1=Dark, 2=Light
    int langMode = 0;  // 0=System, 1=Russian, 2=English
    bool isDarkTheme = true;
    bool isEnglish = false;
    bool pendingApplyAppearance = false;

    bool openSettingsPopup = false;
    char settingsDirBuf[1024] = "";
    int settingsThemeDraft = 0;
    int settingsLangDraft = 0;
    std::string settingsErrorText;

    char searchBuf[512] = "Daft Punk";
    char browserUrlBuf[1024] = "https://archive.org/details/audio";
    char lyricsBuf[2048] = "";
    char sanFolderBuf[1024] = "";
    char convFolderBuf[1024] = "";

    bool showTableFilter = false;
    char tableFilterBuf[256] = "";
    int tableSortMode = 0; // 0=Default, 1=Title, 2=Artist, 3=DurAsc, 4=DurDesc, 5=Format, 6=Source

    muzeon::SearchMode searchMode = muzeon::SearchMode::FullTrack;
    muzeon::EntityMode entityMode = muzeon::EntityMode::Tracks;
    int formatIdx = 1; // Default: 1=MP3 (0=ALL, 1=MP3, 2=M4A, 3=FLAC, 4=WAV, 5=OGG)
    bool skipDownloadedFavorites = true;

    int convFormatIdx = 0;   // 0=MP3, 1=M4A, 2=WAV, 3=WMA
    int convBitrateIdx = 3;  // 0=128, 1=192, 2=256, 3=320 kbps
    bool convPreserveTags = true;
    bool convSkipExisting = true;
    std::vector<FolderConvertEntry> convFiles;
    std::string convOutputDirUtf8;
    std::atomic<bool> isConverting{ false };
    std::atomic<bool> convCancelRequested{ false };
    int convProgressDone = 0;
    int convProgressTotal = 0;

    std::vector<std::string> customRules;
    std::vector<muzeon::TrackMetadata> tracks;
    std::vector<muzeon::AlbumMetadata> albums;
    std::vector<muzeon::TrackMetadata> favorites;
    std::vector<muzeon::TrackMetadata> waveTracks;
    std::vector<muzeon::TrackMetadata> detectedBrowserTracks;
    std::vector<muzeon::LyricsCandidate> lyricsCandidates;
    std::vector<FolderSanitizeEntry> sanFiles;
    std::string sanOutputDirUtf8;

    int waveRegionIdx = 0; // 0=World, 1=Russia, 2=USA
    std::atomic<bool> isWaveBusy{ false };
    std::atomic<bool> isWaveBatchResolving{ false };
    std::atomic<uint64_t> waveGenSeq{ 0 };

    muzeon::TrackMetadata currentTrack;
    bool hasCurrentTrack = false;

    struct SearchControl {
        std::mutex m;
        bool destroyed = false;
        std::atomic<bool> shuttingDown{ false };
        std::atomic<uint64_t> activeSeq{ 0 };
    };
    std::shared_ptr<SearchControl> searchCtrl = std::make_shared<SearchControl>();

    std::mutex dataMutex;
    std::atomic<bool> isBusy{ false };
    std::atomic<bool> isLyricsBusy{ false };
    std::atomic<bool> isDownloadingFavorites{ false };
    std::string statusMessage = "Готово к поиску (MP3 · Полный трек)";

    ID3D11ShaderResourceView* appLogoTex = nullptr;
    ID3D11ShaderResourceView* currentCoverTex = nullptr;
    std::string currentCoverUrl;
    std::vector<uint8_t> pendingCoverBytes;
    std::string pendingCoverUrl;
    bool hasPendingCover = false;
    muzeon::TrackMetadata pendingWavePlayTrack;
    bool hasPendingWavePlay = false;
    bool isSeeking = false;
    float seekPreviewSec = 0.0f;

    muzeon::AudioPlayer player;
    muzeon::WebBrowserHost browser;
    std::wstring defaultDownloadDir;
    std::wstring downloadDir;
    std::wstring favoritesDir;
    std::wstring favoritesJsonPath;
    std::wstring settingsJsonPath;
};

void ApplyMuzeonStyle(bool isDark) {
    if (isDark) {
        ImGui::StyleColorsDark();
    } else {
        ImGui::StyleColorsLight();
    }

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 10.0f;
    style.ChildRounding = 10.0f;
    style.FrameRounding = 8.0f;
    style.GrabRounding = 6.0f;
    style.ScrollbarRounding = 8.0f;
    style.WindowPadding = ImVec2(20.0f, 16.0f);
    style.FramePadding = ImVec2(14.0f, 10.0f);
    style.CellPadding = ImVec2(10.0f, 10.0f);
    style.ItemSpacing = ImVec2(10.0f, 10.0f);
    style.ButtonTextAlign = ImVec2(0.5f, 0.5f);
    style.FrameBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.PopupRounding = 10.0f;

    const ImVec4 accent(0.071f, 0.831f, 0.000f, 1.0f);       // #12D400
    const ImVec4 accentHover(0.063f, 0.729f, 0.000f, 1.0f);  // #10BA00
    const ImVec4 accentActive(0.055f, 0.631f, 0.000f, 1.0f); // #0EA100

    ImVec4* c = style.Colors;
    c[ImGuiCol_CheckMark] = isDark ? accent : ImVec4(0.039f, 0.560f, 0.000f, 1.0f);
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = accentHover;
    c[ImGuiCol_Button] = accent;
    c[ImGuiCol_ButtonHovered] = accentHover;
    c[ImGuiCol_ButtonActive] = accentActive;
    c[ImGuiCol_Header] = ImVec4(0.071f, 0.831f, 0.000f, isDark ? 0.22f : 0.16f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.071f, 0.831f, 0.000f, isDark ? 0.32f : 0.24f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.071f, 0.831f, 0.000f, isDark ? 0.44f : 0.34f);
    c[ImGuiCol_TextSelectedBg] = ImVec4(0.071f, 0.831f, 0.000f, 0.28f);
    c[ImGuiCol_NavHighlight] = accent;
    c[ImGuiCol_SeparatorHovered] = accentHover;
    c[ImGuiCol_SeparatorActive] = accentActive;

    if (isDark) {
        c[ImGuiCol_WindowBg] = ImVec4(0.039f, 0.051f, 0.055f, 1.0f);
        c[ImGuiCol_ChildBg] = ImVec4(0.067f, 0.086f, 0.094f, 1.0f);
        c[ImGuiCol_PopupBg] = ImVec4(0.078f, 0.102f, 0.110f, 1.0f);
        c[ImGuiCol_Border] = ImVec4(0.122f, 0.165f, 0.176f, 1.0f);
        c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_TitleBg] = ImVec4(0.051f, 0.067f, 0.075f, 1.0f);
        c[ImGuiCol_TitleBgActive] = ImVec4(0.067f, 0.086f, 0.094f, 1.0f);
        c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.051f, 0.067f, 0.075f, 1.0f);
        c[ImGuiCol_FrameBg] = ImVec4(0.051f, 0.067f, 0.075f, 1.0f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.110f, 0.145f, 0.157f, 1.0f);
        c[ImGuiCol_FrameBgActive] = ImVec4(0.137f, 0.180f, 0.196f, 1.0f);
        c[ImGuiCol_ScrollbarBg] = ImVec4(0.051f, 0.067f, 0.075f, 1.0f);
        c[ImGuiCol_ScrollbarGrab] = ImVec4(0.180f, 0.231f, 0.247f, 1.0f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.240f, 0.302f, 0.322f, 1.0f);
        c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.290f, 0.365f, 0.388f, 1.0f);
        c[ImGuiCol_TableHeaderBg] = ImVec4(0.051f, 0.071f, 0.078f, 1.0f);
        c[ImGuiCol_TableBorderStrong] = ImVec4(0.122f, 0.165f, 0.176f, 1.0f);
        c[ImGuiCol_TableBorderLight] = ImVec4(0.102f, 0.137f, 0.149f, 1.0f);
        c[ImGuiCol_TableRowBg] = ImVec4(0.067f, 0.086f, 0.094f, 1.0f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(0.082f, 0.106f, 0.114f, 1.0f);
        c[ImGuiCol_Separator] = ImVec4(0.122f, 0.165f, 0.176f, 1.0f);
        c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.020f, 0.027f, 0.031f, 0.68f);
        c[ImGuiCol_Text] = ImVec4(0.945f, 0.961f, 0.976f, 1.0f);
        c[ImGuiCol_TextDisabled] = ImVec4(0.580f, 0.639f, 0.678f, 1.0f);
    } else {
        c[ImGuiCol_WindowBg] = ImVec4(0.953f, 0.965f, 0.957f, 1.0f);
        c[ImGuiCol_ChildBg] = ImVec4(1.000f, 1.000f, 1.000f, 1.0f);
        c[ImGuiCol_PopupBg] = ImVec4(1.000f, 1.000f, 1.000f, 1.0f);
        c[ImGuiCol_Border] = ImVec4(0.788f, 0.835f, 0.808f, 1.0f);
        c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_TitleBg] = ImVec4(0.902f, 0.937f, 0.914f, 1.0f);
        c[ImGuiCol_TitleBgActive] = ImVec4(0.875f, 0.918f, 0.890f, 1.0f);
        c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.902f, 0.937f, 0.914f, 1.0f);
        c[ImGuiCol_FrameBg] = ImVec4(1.000f, 1.000f, 1.000f, 1.0f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.933f, 0.957f, 0.941f, 1.0f);
        c[ImGuiCol_FrameBgActive] = ImVec4(0.882f, 0.925f, 0.898f, 1.0f);
        c[ImGuiCol_ScrollbarBg] = ImVec4(0.937f, 0.953f, 0.941f, 1.0f);
        c[ImGuiCol_ScrollbarGrab] = ImVec4(0.710f, 0.773f, 0.737f, 1.0f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.560f, 0.639f, 0.592f, 1.0f);
        c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.450f, 0.530f, 0.485f, 1.0f);
        c[ImGuiCol_TableHeaderBg] = ImVec4(0.902f, 0.937f, 0.914f, 1.0f);
        c[ImGuiCol_TableBorderStrong] = ImVec4(0.788f, 0.835f, 0.808f, 1.0f);
        c[ImGuiCol_TableBorderLight] = ImVec4(0.863f, 0.898f, 0.878f, 1.0f);
        c[ImGuiCol_TableRowBg] = ImVec4(1.000f, 1.000f, 1.000f, 1.0f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(0.965f, 0.980f, 0.973f, 1.0f);
        c[ImGuiCol_Separator] = ImVec4(0.816f, 0.859f, 0.831f, 1.0f);
        c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.067f, 0.094f, 0.153f, 0.34f);
        c[ImGuiCol_Text] = ImVec4(0.067f, 0.094f, 0.153f, 1.0f);
        c[ImGuiCol_TextDisabled] = ImVec4(0.357f, 0.408f, 0.459f, 1.0f);
    }
}

void PushAccentButtonColors() {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.071f, 0.831f, 0.000f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.063f, 0.729f, 0.000f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.055f, 0.631f, 0.000f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.027f, 0.071f, 0.016f, 1.0f));
}

void PushSecondaryButtonColors(bool isDark) {
    if (isDark) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.114f, 0.149f, 0.161f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.165f, 0.212f, 0.227f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.200f, 0.255f, 0.275f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.910f, 0.941f, 0.957f, 1.0f));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.925f, 0.906f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.824f, 0.871f, 0.843f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.761f, 0.824f, 0.784f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.067f, 0.094f, 0.153f, 1.0f));
    }
}

bool StyledCombo(const char* label, int* currentItem, const char* const items[], int itemsCount, bool isDark) {
    const ImVec4 btnCol = isDark ? ImVec4(0.086f, 0.114f, 0.125f, 1.0f) : ImVec4(0.933f, 0.957f, 0.941f, 1.0f);
    const ImVec4 btnHover = isDark ? ImVec4(0.125f, 0.165f, 0.180f, 1.0f) : ImVec4(0.878f, 0.918f, 0.894f, 1.0f);
    const ImVec4 btnActive = isDark ? ImVec4(0.155f, 0.200f, 0.220f, 1.0f) : ImVec4(0.824f, 0.875f, 0.843f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, btnCol);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, btnHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, btnActive);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    const bool changed = ImGui::Combo(label, currentItem, items, itemsCount);
    ImGui::PopStyleVar(1);
    ImGui::PopStyleColor(3);
    return changed;
}

float GetCapGlyphMidOffset(ImWchar primaryChar) {
#if defined(IMGUI_VERSION_NUM) && IMGUI_VERSION_NUM >= 19200
    if (ImFontBaked* baked = ImGui::GetFontBaked()) {
        const ImFontGlyph* g = baked->FindGlyphNoFallback(primaryChar);
        if (!g) g = baked->FindGlyphNoFallback('H');
        if (!g) g = baked->FindGlyph('H');
        if (g) return (g->Y0 + g->Y1) * 0.5f;
    }
    return ImGui::GetFontSize() * 0.5f;
#else
    if (ImFont* font = ImGui::GetFont()) {
        const ImFontGlyph* g = font->FindGlyphNoFallback(primaryChar);
        if (!g) g = font->FindGlyphNoFallback('H');
        if (!g) g = font->FindGlyph('H');
        if (g) return (g->Y0 + g->Y1) * 0.5f;
    }
    return ImGui::GetFontSize() * 0.5f;
#endif
}

bool CenteredComboBox(
    const char* id,
    int* currentItem,
    const char* const items[],
    int itemsCount,
    const ImVec2& sizeArg,
    bool isDark
) {
    if (!currentItem || !items || itemsCount <= 0) return false;
    const int safeIdx = std::clamp(*currentItem, 0, itemsCount - 1);
    const char* activeLabel = items[safeIdx] ? items[safeIdx] : "";

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float w = (sizeArg.x > 0.0f) ? sizeArg.x : 96.0f;
    const float h = (sizeArg.y > 0.0f) ? sizeArg.y : 38.0f;
    const ImVec2 boxMax(pos.x + w, pos.y + h);

    const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const std::string popupId = std::string(id) + "_popup";
    if (pressed) {
        ImGui::OpenPopup(popupId.c_str());
    }
    const bool popupOpen = ImGui::IsPopupOpen(popupId.c_str());

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 bgCol = isDark
        ? ((hovered || popupOpen) ? IM_COL32(34, 45, 49, 255) : IM_COL32(25, 34, 37, 255))
        : ((hovered || popupOpen) ? IM_COL32(236, 242, 238, 255) : IM_COL32(255, 255, 255, 255));
    const ImU32 borderCol = isDark ? IM_COL32(42, 56, 60, 255) : IM_COL32(201, 213, 206, 255);
    const ImU32 dividerCol = isDark ? IM_COL32(42, 56, 60, 210) : IM_COL32(206, 217, 210, 230);
    const ImU32 textCol = isDark ? IM_COL32(241, 245, 249, 255) : IM_COL32(17, 24, 39, 255);
    const ImU32 arrowCol = isDark ? IM_COL32(180, 196, 204, 255) : IM_COL32(55, 72, 86, 255);

    dl->AddRectFilled(pos, boxMax, bgCol, 8.0f);
    dl->AddRect(pos, boxMax, borderCol, 8.0f, 0, 1.0f);

    const float arrowW = 26.0f;
    const float textAreaW = std::max(24.0f, w - arrowW);
    const float dividerX = std::floor(pos.x + textAreaW + 0.5f);
    dl->AddLine(ImVec2(dividerX, pos.y + 7.0f), ImVec2(dividerX, boxMax.y - 7.0f), dividerCol, 1.0f);

    const float arrowCx = pos.x + textAreaW + arrowW * 0.5f;
    const float arrowCy = pos.y + h * 0.5f;
    dl->AddTriangleFilled(
        ImVec2(arrowCx - 4.5f, arrowCy - 2.2f),
        ImVec2(arrowCx + 4.5f, arrowCy - 2.2f),
        ImVec2(arrowCx, arrowCy + 3.0f),
        arrowCol
    );

    const ImVec2 textSz = ImGui::CalcTextSize(activeLabel, nullptr, false);
    const float midGlyph = GetCapGlyphMidOffset(0x041F);
    const float textX = std::floor(pos.x + (textAreaW - textSz.x) * 0.5f + 0.5f);
    const float textY = std::floor(pos.y + h * 0.5f - midGlyph + 0.5f);
    dl->PushClipRect(ImVec2(pos.x + 2.0f, pos.y + 1.0f), ImVec2(dividerX - 2.0f, boxMax.y - 1.0f), true);
    dl->AddText(ImVec2(textX, textY), textCol, activeLabel);
    dl->PopClipRect();

    bool changed = false;
    ImGui::SetNextWindowPos(ImVec2(pos.x, boxMax.y + 4.0f));
    ImGui::SetNextWindowSize(ImVec2(w, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 6.0f));
    if (ImGui::BeginPopup(popupId.c_str())) {
        for (int i = 0; i < itemsCount; ++i) {
            const bool isSelected = (i == safeIdx);
            const char* itemText = items[i] ? items[i] : "";
            std::string itemId = std::string("##cbox_item_") + std::to_string(i);
            if (ImGui::Selectable(itemId.c_str(), isSelected, 0, ImVec2(0.0f, 30.0f))) {
                if (*currentItem != i) {
                    *currentItem = i;
                    changed = true;
                }
                ImGui::CloseCurrentPopup();
            }
            const ImVec2 rMin = ImGui::GetItemRectMin();
            const ImVec2 rMax = ImGui::GetItemRectMax();
            const ImVec2 itemSz = ImGui::CalcTextSize(itemText, nullptr, false);
            const float ix = std::floor((rMin.x + rMax.x - itemSz.x) * 0.5f + 0.5f);
            const float iy = std::floor((rMin.y + rMax.y) * 0.5f - midGlyph + 0.5f);
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(ix, iy),
                isSelected ? IM_COL32(18, 212, 0, 255) : textCol,
                itemText
            );
            if (isSelected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(1);
    return changed;
}

bool CenteredButton(const char* label, const ImVec2& sizeArg = ImVec2(0.0f, 0.0f)) {
    ImVec2 sz = sizeArg;
    if (sz.y == 0.0f) sz.y = 38.0f;

    const char* hashPos = std::strstr(label, "##");
    const std::string visibleText = hashPos ? std::string(label, hashPos) : std::string(label);
    const ImVec2 textSize = visibleText.empty()
        ? ImVec2(0.0f, 0.0f)
        : ImGui::CalcTextSize(visibleText.c_str(), nullptr, false);

    if (sz.x <= 0.0f) {
        sz.x = textSize.x + 28.0f;
    }

    std::string hiddenId = "##";
    hiddenId += label;

    const bool clicked = ImGui::Button(hiddenId.c_str(), sz);

    if (!visibleText.empty()) {
        const ImVec2 bbMin = ImGui::GetItemRectMin();
        const ImVec2 bbMax = ImGui::GetItemRectMax();
        const float midGlyphOffset = GetCapGlyphMidOffset(0x041F);

        const float textX = std::floor((bbMin.x + bbMax.x - textSize.x) * 0.5f + 0.5f);
        const float textY = std::floor((bbMin.y + bbMax.y) * 0.5f - midGlyphOffset + 0.5f);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(bbMin, bbMax, true);
        dl->AddText(ImVec2(textX, textY), ImGui::GetColorU32(ImGuiCol_Text), visibleText.c_str());
        dl->PopClipRect();
    }

    return clicked;
}

void DrawSortToggleButton(AppState& state) {
    const bool en = state.isEnglish;
    if (state.showTableFilter) PushAccentButtonColors();
    else PushSecondaryButtonColors(state.isDarkTheme);
    if (CenteredButton(T(en, "Сортировать##toggle_sort", "Sort##toggle_sort"), ImVec2(118.0f, 38.0f))) {
        state.showTableFilter = !state.showTableFilter;
    }
    ImGui::PopStyleColor(4);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", T(en,
            "Показать/скрыть поиск и сортировку в таблице текущего окна",
            "Show/hide search & sorting controls in the current table"));
    }
}

void DrawSortFilterBar(AppState& state, size_t shownCount, size_t totalCount, bool allowSortDropdown = true) {
    if (!state.showTableFilter) return;
    const bool en = state.isEnglish;

    ImGui::TextDisabled("%s", T(en, "Фильтр в таблице:", "Table filter:"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(320.0f);
    ImGui::InputTextWithHint(
        "##table_filter_input",
        T(en, "Введите слово (исполнитель, название, формат, источник)...",
              "Filter by artist, title, format, source..."),
        state.tableFilterBuf,
        sizeof(state.tableFilterBuf)
    );

    if (allowSortDropdown) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(178.0f);
        const char* sortItemsRu[] = {
            "Без сортировки",
            "Название (А-Я)",
            "Исполнитель (А-Я)",
            "Время (короче)",
            "Время (длиннее)",
            "Формат",
            "Источник"
        };
        const char* sortItemsEn[] = {
            "Default Order",
            "Title (A-Z)",
            "Artist (A-Z)",
            "Duration (Shorter)",
            "Duration (Longer)",
            "Format",
            "Source"
        };
        StyledCombo("##table_sort_combo", &state.tableSortMode, en ? sortItemsEn : sortItemsRu, 7, state.isDarkTheme);
    }

    ImGui::SameLine();
    PushSecondaryButtonColors(state.isDarkTheme);
    if (CenteredButton(T(en, "Сброс##clear_table_filter", "Reset##clear_table_filter"), ImVec2(82.0f, 38.0f))) {
        state.tableFilterBuf[0] = '\0';
        state.tableSortMode = 0;
    }
    ImGui::PopStyleColor(4);

    ImGui::SameLine();
    ImGui::TextDisabled(T(en, "Показано: %zu из %zu", "Shown: %zu of %zu"), shownCount, totalCount);
}

bool DrawTracksAlbumsToggle(const AppState& state, bool& isAlbums) {
    const bool en = state.isEnglish;
    const bool dark = state.isDarkTheme;
    const char* leftLabel = T(en, "Треки", "Tracks");
    const char* rightLabel = T(en, "Альбомы", "Albums");

    const ImVec2 leftSz = ImGui::CalcTextSize(leftLabel);
    const ImVec2 rightSz = ImGui::CalcTextSize(rightLabel);
    const float switchW = 46.0f;
    const float switchH = 24.0f;
    const float gap = 8.0f;
    const float padX = 12.0f;
    const float totalH = 38.0f;
    const float totalW = padX + leftSz.x + gap + switchW + gap + rightSz.x + padX;

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##entity_toggle_switch", ImVec2(totalW, totalH));
    const bool hovered = ImGui::IsItemHovered();

    bool changed = false;
    if (pressed) {
        const float mouseX = ImGui::GetIO().MousePos.x - pos.x;
        const float leftZoneEnd = padX + leftSz.x + gap * 0.5f;
        const float rightZoneStart = padX + leftSz.x + gap + switchW + gap * 0.5f;
        bool nextAlbums = !isAlbums;
        if (mouseX < leftZoneEnd) {
            nextAlbums = false;
        } else if (mouseX > rightZoneStart) {
            nextAlbums = true;
        }
        if (nextAlbums != isAlbums) {
            isAlbums = nextAlbums;
            changed = true;
        }
    }

    static float animT = isAlbums ? 1.0f : 0.0f;
    const float targetT = isAlbums ? 1.0f : 0.0f;
    const float step = std::min(1.0f, ImGui::GetIO().DeltaTime * 14.0f);
    animT += (targetT - animT) * step;
    if (std::abs(targetT - animT) < 0.005f) animT = targetT;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 boxMax(pos.x + totalW, pos.y + totalH);
    const ImU32 boxBg = dark
        ? (hovered ? IM_COL32(34, 45, 49, 255) : IM_COL32(25, 34, 37, 255))
        : (hovered ? IM_COL32(236, 242, 238, 255) : IM_COL32(255, 255, 255, 255));
    const ImU32 boxBorder = dark ? IM_COL32(42, 56, 60, 255) : IM_COL32(201, 213, 206, 255);
    dl->AddRectFilled(pos, boxMax, boxBg, 8.0f);
    dl->AddRect(pos, boxMax, boxBorder, 8.0f, 0, 1.0f);

    const ImU32 activeTextCol = dark ? IM_COL32(241, 245, 249, 255) : IM_COL32(17, 24, 39, 255);
    const ImU32 mutedTextCol = dark ? IM_COL32(142, 158, 168, 255) : IM_COL32(91, 104, 117, 255);
    const ImU32 leftCol = !isAlbums ? activeTextCol : mutedTextCol;
    const ImU32 rightCol = isAlbums ? activeTextCol : mutedTextCol;

    const float midGlyph = GetCapGlyphMidOffset(0x041F);
    const float textY = std::floor(pos.y + totalH * 0.5f - midGlyph + 0.5f);
    const float leftX = pos.x + padX;
    const float trackX = leftX + leftSz.x + gap;
    const float rightX = trackX + switchW + gap;

    dl->AddText(ImVec2(leftX, textY), leftCol, leftLabel);
    dl->AddText(ImVec2(rightX, textY), rightCol, rightLabel);

    const float trackY = std::floor(pos.y + (totalH - switchH) * 0.5f);
    const ImVec2 trMin(trackX, trackY);
    const ImVec2 trMax(trackX + switchW, trackY + switchH);
    const ImU32 trackFill = isAlbums
        ? IM_COL32(18, 212, 0, 235)
        : (dark ? IM_COL32(15, 21, 23, 255) : IM_COL32(226, 235, 229, 255));
    const ImU32 trackBorder = isAlbums
        ? IM_COL32(14, 175, 0, 255)
        : (dark ? IM_COL32(58, 74, 79, 255) : IM_COL32(178, 194, 185, 255));
    dl->AddRectFilled(trMin, trMax, trackFill, switchH * 0.5f);
    dl->AddRect(trMin, trMax, trackBorder, switchH * 0.5f, 0, 1.2f);

    const float knobR = 8.5f;
    const float knobMinX = trackX + 3.5f + knobR;
    const float knobMaxX = trackX + switchW - 3.5f - knobR;
    const float knobX = knobMinX + (knobMaxX - knobMinX) * animT;
    const float knobY = trackY + switchH * 0.5f;
    const ImU32 knobCol = isAlbums
        ? IM_COL32(255, 255, 255, 255)
        : IM_COL32(18, 212, 0, 255);
    dl->AddCircleFilled(ImVec2(knobX, knobY), knobR, knobCol, 24);

    if (hovered) {
        ImGui::SetTooltip("%s", T(en,
            "Переключатель режима: влево — треки, вправо — альбомы целиком",
            "Search mode toggle: left = tracks, right = full albums"));
    }
    return changed;
}

bool g_uiEnglish = false;

void SelectableCellText(const char* id, const std::string& text, const ImVec4* customColor = nullptr, const char* tooltip = nullptr) {
    char buf[1024]{};
    snprintf(buf, sizeof(buf), "%s", text.c_str());

    const ImVec4 activeTextCol = customColor ? *customColor : ImGui::GetStyleColorVec4(ImGuiCol_Text);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, activeTextCol);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 4.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputText(id, buf, sizeof(buf), ImGuiInputTextFlags_ReadOnly);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(5);

    if (tooltip && tooltip[0] != '\0' && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tooltip);
    }
    if (ImGui::BeginPopupContextItem()) {
        if (ImGui::MenuItem(T(g_uiEnglish, "Копировать", "Copy"))) {
            ImGui::SetClipboardText(text.c_str());
        }
        ImGui::EndPopup();
    }
}

ImVec2 HeartPoint(float t, ImVec2 center, float r) {
    const float st = std::sin(t);
    const float hx = 16.0f * st * st * st;
    const float hy = -(13.0f * std::cos(t) - 5.0f * std::cos(2.0f * t) - 2.0f * std::cos(3.0f * t) - std::cos(4.0f * t));
    return ImVec2(center.x + (hx / 16.0f) * r, center.y + (hy / 16.0f) * r);
}

void DrawHeartIcon(ImDrawList* dl, ImVec2 c, float r, bool filled, ImU32 color) {
    constexpr float kPi = 3.14159265f;
    if (filled) {
        const int segs = 32;
        const ImVec2 hub(c.x, c.y + r * 0.08f);
        ImVec2 prev = HeartPoint(0.0f, c, r);
        for (int i = 1; i <= segs; ++i) {
            const float t = (2.0f * kPi * static_cast<float>(i)) / static_cast<float>(segs);
            const ImVec2 curr = HeartPoint(t, c, r);
            dl->AddTriangleFilled(hub, prev, curr, color);
            prev = curr;
        }
    } else {
        const float gapX = r * 0.16f;
        const int halfSegs = 16;

        const ImVec2 leftCenter(c.x - gapX, c.y);
        const ImVec2 leftHub(leftCenter.x - r * 0.36f, leftCenter.y + r * 0.02f);
        const ImVec2 leftCrack[5] = {
            ImVec2(leftCenter.x, leftCenter.y - r * 0.312f),
            ImVec2(leftCenter.x - r * 0.10f, leftCenter.y - r * 0.02f),
            ImVec2(leftCenter.x + r * 0.07f, leftCenter.y + r * 0.28f),
            ImVec2(leftCenter.x - r * 0.07f, leftCenter.y + r * 0.60f),
            ImVec2(leftCenter.x, leftCenter.y + r * 1.05f)
        };
        for (int i = 0; i < 4; ++i) {
            dl->AddTriangleFilled(leftHub, leftCrack[i], leftCrack[i + 1], color);
        }
        ImVec2 prevL = HeartPoint(kPi, leftCenter, r);
        for (int i = 1; i <= halfSegs; ++i) {
            const float t = kPi + (kPi * static_cast<float>(i)) / static_cast<float>(halfSegs);
            const ImVec2 curr = HeartPoint(t, leftCenter, r);
            dl->AddTriangleFilled(leftHub, prevL, curr, color);
            prevL = curr;
        }

        const ImVec2 rightCenter(c.x + gapX, c.y);
        const ImVec2 rightHub(rightCenter.x + r * 0.36f, rightCenter.y + r * 0.02f);
        ImVec2 prevR = HeartPoint(0.0f, rightCenter, r);
        for (int i = 1; i <= halfSegs; ++i) {
            const float t = (kPi * static_cast<float>(i)) / static_cast<float>(halfSegs);
            const ImVec2 curr = HeartPoint(t, rightCenter, r);
            dl->AddTriangleFilled(rightHub, prevR, curr, color);
            prevR = curr;
        }
        const ImVec2 rightCrack[5] = {
            ImVec2(rightCenter.x, rightCenter.y + r * 1.05f),
            ImVec2(rightCenter.x - r * 0.07f, rightCenter.y + r * 0.60f),
            ImVec2(rightCenter.x + r * 0.07f, rightCenter.y + r * 0.28f),
            ImVec2(rightCenter.x - r * 0.10f, rightCenter.y - r * 0.02f),
            ImVec2(rightCenter.x, rightCenter.y - r * 0.312f)
        };
        for (int i = 0; i < 4; ++i) {
            dl->AddTriangleFilled(rightHub, rightCrack[i], rightCrack[i + 1], color);
        }
    }
}

void DrawGearIcon(ImDrawList* dl, ImVec2 c, float outerR, ImU32 color, ImU32 holeColor) {
    constexpr float kPi = 3.14159265f;
    constexpr int kTeeth = 8;
    const float innerR = outerR * 0.68f;
    const float bodyR = outerR * 0.72f;
    const float holeR = outerR * 0.29f;
    const float halfBaseAngle = 0.21f;
    const float halfTipAngle = 0.13f;

    for (int i = 0; i < kTeeth; ++i) {
        const float a = (2.0f * kPi * static_cast<float>(i)) / static_cast<float>(kTeeth);
        const ImVec2 p0(c.x + std::cos(a - halfBaseAngle) * innerR, c.y + std::sin(a - halfBaseAngle) * innerR);
        const ImVec2 p1(c.x + std::cos(a - halfTipAngle) * outerR, c.y + std::sin(a - halfTipAngle) * outerR);
        const ImVec2 p2(c.x + std::cos(a + halfTipAngle) * outerR, c.y + std::sin(a + halfTipAngle) * outerR);
        const ImVec2 p3(c.x + std::cos(a + halfBaseAngle) * innerR, c.y + std::sin(a + halfBaseAngle) * innerR);
        dl->AddQuadFilled(p0, p1, p2, p3, color);
    }
    dl->AddCircleFilled(c, bodyR, color, 28);
    dl->AddCircleFilled(c, holeR, holeColor, 20);
}

void DrawRepeatIcon(ImDrawList* dl, ImVec2 c, ImU32 color) {
    const float w = 7.5f;
    const float h = 4.6f;
    const float t = 1.9f;
    const ImVec2 topPts[3] = {
        ImVec2(c.x - w, c.y - 0.5f),
        ImVec2(c.x - w, c.y - h),
        ImVec2(c.x + w - 2.0f, c.y - h)
    };
    dl->AddPolyline(topPts, 3, color, 0, t);
    dl->AddTriangleFilled(
        ImVec2(c.x + w - 3.5f, c.y - h - 3.5f),
        ImVec2(c.x + w + 1.5f, c.y - h),
        ImVec2(c.x + w - 3.5f, c.y - h + 3.5f),
        color
    );

    const ImVec2 botPts[3] = {
        ImVec2(c.x + w, c.y + 0.5f),
        ImVec2(c.x + w, c.y + h),
        ImVec2(c.x - w + 2.0f, c.y + h)
    };
    dl->AddPolyline(botPts, 3, color, 0, t);
    dl->AddTriangleFilled(
        ImVec2(c.x - w + 3.5f, c.y + h - 3.5f),
        ImVec2(c.x - w - 1.5f, c.y + h),
        ImVec2(c.x - w + 3.5f, c.y + h + 3.5f),
        color
    );
}

void SaveFavorites(AppState& state) {
    std::vector<muzeon::TrackMetadata> copy;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        copy = state.favorites;
    }
    try {
        std::error_code ec;
        fs::create_directories(fs::path(state.favoritesJsonPath).parent_path(), ec);
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& t : copy) {
            arr.push_back({
                { "id", t.id },
                { "source", t.source },
                { "sourceLabel", t.sourceLabel },
                { "sourceUrl", t.sourceUrl },
                { "title", t.title },
                { "artist", t.artist },
                { "album", t.album },
                { "year", t.year },
                { "genre", t.genre },
                { "durationSec", t.durationSec },
                { "format", t.format },
                { "bitrate", t.bitrate },
                { "isFullTrack", t.isFullTrack },
                { "artworkUrl", t.artworkUrl },
                { "rawFilename", t.rawFilename },
                { "cleanFilename", t.cleanFilename },
                { "streamUrl", t.streamUrl },
                { "isDownloaded", t.isDownloaded },
                { "selected", t.selected }
            });
        }
        std::ofstream out(state.favoritesJsonPath, std::ios::binary | std::ios::trunc);
        if (out) {
            out << arr.dump(2);
        }
    } catch (...) {
    }
}

void SyncFavoritesDiskStatus(AppState& state) {
    std::lock_guard<std::mutex> lock(state.dataMutex);
    std::error_code ec;
    for (auto& t : state.favorites) {
        const fs::path p = fs::path(state.favoritesDir) / muzeon::HttpClient::utf8ToWide(t.cleanFilename);
        t.isDownloaded = !t.cleanFilename.empty() && fs::exists(p, ec) && fs::file_size(p, ec) > 0;
    }
}

void SaveSettings(const AppState& state) {
    try {
        std::error_code ec;
        fs::create_directories(fs::path(state.settingsJsonPath).parent_path(), ec);
        nlohmann::json j = {
            { "downloadDir", WideToUtf8(state.downloadDir) },
            { "themeMode", state.themeMode },
            { "langMode", state.langMode }
        };
        std::ofstream out(state.settingsJsonPath, std::ios::binary | std::ios::trunc);
        if (out) {
            out << j.dump(2);
        }
    } catch (...) {
    }
}

bool ApplySaveDirectory(AppState& state, const std::wstring& requestedDir, bool syncFavorites = true) {
    std::wstring trimmed = requestedDir;
    while (!trimmed.empty() && (trimmed.back() == L' ' || trimmed.back() == L'\t')) trimmed.pop_back();
    size_t lead = 0;
    while (lead < trimmed.size() && (trimmed[lead] == L' ' || trimmed[lead] == L'\t')) ++lead;
    if (lead > 0) trimmed.erase(0, lead);
    if (trimmed.empty()) return false;

    fs::path cleanDir = fs::path(trimmed).lexically_normal();
    std::wstring cleanStr = cleanDir.wstring();
    if (cleanStr.size() > 3 && (cleanStr.back() == L'\\' || cleanStr.back() == L'/')) {
        cleanStr.pop_back();
        cleanDir = fs::path(cleanStr);
    }

    std::error_code ec;
    fs::create_directories(cleanDir, ec);
    if (ec || !fs::exists(cleanDir, ec) || !fs::is_directory(cleanDir, ec)) {
        return false;
    }

    const fs::path favDir = cleanDir / (state.isEnglish ? L"Favorites" : L"Избранное");
    fs::create_directories(favDir, ec);
    if (ec) {
        return false;
    }

    state.downloadDir = cleanDir.wstring();
    state.favoritesDir = favDir.wstring();
    if (syncFavorites) {
        SyncFavoritesDiskStatus(state);
    }
    return true;
}

void LoadStartupSettings(const std::wstring& settingsPath, int& outThemeMode, int& outLangMode, std::wstring& outDownloadDir) {
    outThemeMode = 0;
    outLangMode = 0;
    outDownloadDir.clear();
    try {
        std::ifstream in(settingsPath, std::ios::binary);
        if (!in) return;
        const auto j = nlohmann::json::parse(in);
        if (!j.is_object()) return;
        outThemeMode = std::clamp(j.value("themeMode", 0), 0, 2);
        outLangMode = std::clamp(j.value("langMode", 0), 0, 2);
        const std::string dlUtf8 = j.value("downloadDir", "");
        if (!dlUtf8.empty()) {
            outDownloadDir = muzeon::HttpClient::utf8ToWide(dlUtf8);
        }
    } catch (...) {
    }
}

void ApplyAppearanceSettings(AppState& state, HWND hwnd) {
    state.isDarkTheme = ResolveDarkTheme(state.themeMode);
    state.isEnglish = ResolveEnglishLanguage(state.langMode);
    g_uiEnglish = state.isEnglish;
    ApplyMuzeonStyle(state.isDarkTheme);
    if (hwnd) {
        const BOOL dk = state.isDarkTheme ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd, 20, &dk, sizeof(dk));
        UpdateMainWindowTitle(hwnd, state.isEnglish);
    }
}

void LoadFavorites(AppState& state) {
    try {
        std::ifstream in(state.favoritesJsonPath, std::ios::binary);
        if (!in) return;
        const auto arr = nlohmann::json::parse(in);
        if (!arr.is_array()) return;

        std::vector<muzeon::TrackMetadata> loaded;
        std::error_code ec;
        for (const auto& item : arr) {
            if (!item.is_object()) continue;
            muzeon::TrackMetadata t;
            t.id = item.value("id", "");
            t.source = item.value("source", "");
            t.sourceLabel = item.value("sourceLabel", "");
            t.sourceUrl = item.value("sourceUrl", "");
            t.title = item.value("title", "");
            t.artist = item.value("artist", "");
            t.album = item.value("album", "");
            t.year = item.value("year", "—");
            t.genre = item.value("genre", "Music");
            t.durationSec = item.value("durationSec", 0);
            t.format = item.value("format", "MP3");
            t.bitrate = item.value("bitrate", "");
            t.isFullTrack = item.value("isFullTrack", true);
            t.artworkUrl = item.value("artworkUrl", "");
            t.rawFilename = item.value("rawFilename", "");
            t.cleanFilename = item.value("cleanFilename", "");
            t.streamUrl = item.value("streamUrl", "");
            t.isDownloaded = item.value("isDownloaded", false);
            const fs::path target = fs::path(state.favoritesDir) / muzeon::HttpClient::utf8ToWide(t.cleanFilename);
            if (fs::exists(target, ec) && fs::file_size(target, ec) > 0) {
                t.isDownloaded = true;
            }
            t.selected = item.value("selected", !t.isDownloaded);
            if (!t.streamUrl.empty() && !t.cleanFilename.empty()) {
                loaded.push_back(std::move(t));
            }
        }
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.favorites = std::move(loaded);
    } catch (...) {
    }
}

bool TracksMatchForFavorite(const muzeon::TrackMetadata& a, const muzeon::TrackMetadata& b) {
    if (!a.id.empty() && a.id == b.id && a.source == "soundcloud" && b.source == "soundcloud") {
        return true;
    }
    if (!a.streamUrl.empty() && !b.streamUrl.empty()) {
        return a.streamUrl == b.streamUrl;
    }
    return !a.id.empty() && a.id == b.id;
}

bool IsTrackFavorite(const std::vector<muzeon::TrackMetadata>& favs, const muzeon::TrackMetadata& t) {
    return std::any_of(favs.begin(), favs.end(), [&](const auto& f) {
        return TracksMatchForFavorite(f, t);
    });
}

void UpdateFavoriteStreamUrl(AppState& state, const muzeon::TrackMetadata& t, const std::string& newStreamUrl) {
    if (newStreamUrl.empty()) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        for (auto& f : state.favorites) {
            if (TracksMatchForFavorite(f, t) && f.streamUrl != newStreamUrl) {
                f.streamUrl = newStreamUrl;
                changed = true;
            }
        }
    }
    if (changed) {
        SaveFavorites(state);
    }
}

void MarkFavoriteDownloaded(AppState& state, const muzeon::TrackMetadata& t) {
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        for (auto& f : state.favorites) {
            if (TracksMatchForFavorite(f, t)) {
                f.isDownloaded = true;
                f.selected = false;
            }
        }
    }
    SaveFavorites(state);
}

void ToggleFavorite(AppState& state, const muzeon::TrackMetadata& t) {
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        auto it = std::find_if(state.favorites.begin(), state.favorites.end(), [&](const auto& f) {
            return TracksMatchForFavorite(f, t);
        });
        if (it != state.favorites.end()) {
            state.favorites.erase(it);
            state.statusMessage = T(state.isEnglish, "Убрано из избранного: ", "Removed from Favorites: ") + t.title;
        } else {
            muzeon::TrackMetadata copy = t;
            std::error_code ec;
            const fs::path target = fs::path(state.favoritesDir) / muzeon::HttpClient::utf8ToWide(copy.cleanFilename);
            copy.isDownloaded = fs::exists(target, ec) && fs::file_size(target, ec) > 0;
            copy.selected = !copy.isDownloaded;
            state.favorites.insert(state.favorites.begin(), std::move(copy));
            state.statusMessage = T(state.isEnglish, "Добавлено в избранное: ", "Added to Favorites: ") + t.artist + " — " + t.title;
        }
    }
    SaveFavorites(state);
}

void DeduplicateFolderTargetNames(std::vector<FolderSanitizeEntry>& entries, const fs::path& outDir) {
    std::unordered_set<std::string> usedNames;
    std::error_code ec;
    for (auto& item : entries) {
        std::string candidate = (item.useMetadataName && item.tagInfo.hasUsableMetadata)
            ? item.tagInfo.metadataSuggestedFilename
            : item.cleanedName;
        if (candidate.empty()) {
            candidate = item.originalName;
        }

        if (!usedNames.insert(candidate).second) {
            const size_t dot = candidate.find_last_of('.');
            const std::string stem = (dot == std::string::npos) ? candidate : candidate.substr(0, dot);
            const std::string ext = (dot == std::string::npos) ? "" : candidate.substr(dot);
            int suffix = 2;
            while (!usedNames.insert(stem + " (" + std::to_string(suffix) + ")" + ext).second) {
                ++suffix;
            }
            candidate = stem + " (" + std::to_string(suffix) + ")" + ext;
        }

        item.finalTargetName = candidate;
        item.willChange = (item.originalName != item.finalTargetName) ||
                          (item.removedSummary != "чисто" && item.removedSummary != "clean") ||
                          item.tagInfo.tagsHadAds;
        const fs::path dst = outDir / muzeon::HttpClient::utf8ToWide(item.finalTargetName);
        item.copied = fs::exists(dst, ec) && fs::file_size(dst, ec) > 0;
    }
}

fs::path GetSanitizerOutputDir(const fs::path& srcDir, bool english) {
    return srcDir / (english ? L"Cleaned" : L"Очищенные");
}

void ScanSanitizerFolder(AppState& state) {
    const bool eng = state.isEnglish;
    const std::wstring folderW = muzeon::HttpClient::utf8ToWide(state.sanFolderBuf);
    std::error_code ec;
    std::vector<FolderSanitizeEntry> entries;
    std::string outDirUtf8;

    if (folderW.empty() || !fs::exists(folderW, ec) || !fs::is_directory(folderW, ec)) {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.sanFiles.clear();
        state.sanOutputDirUtf8.clear();
        state.statusMessage = T(eng,
            "Укажите существующую папку с аудиофайлами",
            "Specify an existing folder with audio files");
        return;
    }

    const fs::path srcDir(folderW);
    const fs::path outDir = GetSanitizerOutputDir(srcDir, eng);
    outDirUtf8 = WideToUtf8(outDir.wstring());

    std::unordered_set<std::string> usedCleanNames;
    for (const auto& dirEntry : fs::directory_iterator(srcDir, ec)) {
        if (!dirEntry.is_regular_file(ec)) continue;
        const fs::path p = dirEntry.path();
        if (!IsAudioFilePath(p)) continue;

        FolderSanitizeEntry item;
        item.srcPath = p;
        item.originalName = WideToUtf8(p.filename().wstring());
        const auto san = muzeon::Sanitizer::cleanFilename(item.originalName, state.customRules);
        std::string candidate = san.cleaned;

        if (!usedCleanNames.insert(candidate).second) {
            const size_t dot = candidate.find_last_of('.');
            const std::string stem = (dot == std::string::npos) ? candidate : candidate.substr(0, dot);
            const std::string ext = (dot == std::string::npos) ? "" : candidate.substr(dot);
            int suffix = 2;
            while (!usedCleanNames.insert(stem + " (" + std::to_string(suffix) + ")" + ext).second) {
                ++suffix;
            }
            candidate = stem + " (" + std::to_string(suffix) + ")" + ext;
        }

        item.cleanedName = candidate;
        for (size_t k = 0; k < san.removedFragments.size(); ++k) {
            if (k > 0) item.removedSummary += ", ";
            item.removedSummary += san.removedFragments[k];
        }
        if (item.removedSummary.empty()) {
            item.removedSummary = (item.originalName != item.cleanedName)
                ? T(eng, "нормализация имени", "filename normalized")
                : T(eng, "чисто", "clean");
        }

        const std::string extLower = GetLowerExtension(p);
        item.tagInfo = muzeon::TagWriter::readTags(p.wstring(), extLower, state.customRules);
        item.hasStrangeName = IsStrangeFilename(item.cleanedName);
        item.useMetadataName = (item.hasStrangeName && item.tagInfo.hasUsableMetadata);
        entries.push_back(std::move(item));
    }

    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.originalName < b.originalName;
    });
    DeduplicateFolderTargetNames(entries, outDir);

    int tagAdCount = 0;
    int strangeCount = 0;
    for (const auto& e : entries) {
        if (e.tagInfo.tagsHadAds) ++tagAdCount;
        if (e.hasStrangeName) ++strangeCount;
    }

    std::lock_guard<std::mutex> lock(state.dataMutex);
    state.sanFiles = std::move(entries);
    state.sanOutputDirUtf8 = std::move(outDirUtf8);
    if (eng) {
        state.statusMessage = "Files found: " + std::to_string(state.sanFiles.size()) +
                              " (strange names: " + std::to_string(strangeCount) +
                              ", tag ads: " + std::to_string(tagAdCount) + ")";
    } else {
        state.statusMessage = "Найдено файлов: " + std::to_string(state.sanFiles.size()) +
                              " (странных имён: " + std::to_string(strangeCount) +
                              ", с рекламой в тегах: " + std::to_string(tagAdCount) + ")";
    }
}

void ExecuteFolderSanitizeCopy(AppState& state) {
    const bool eng = state.isEnglish;
    const std::wstring folderW = muzeon::HttpClient::utf8ToWide(state.sanFolderBuf);
    const std::string expectedOutUtf8 = folderW.empty()
        ? ""
        : WideToUtf8(GetSanitizerOutputDir(fs::path(folderW), eng).wstring());

    bool needScan = false;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        needScan = state.sanFiles.empty() || state.sanOutputDirUtf8 != expectedOutUtf8;
    }
    if (needScan) {
        ScanSanitizerFolder(state);
    }

    std::vector<FolderSanitizeEntry> filesCopy;
    std::string outDirStr;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        filesCopy = state.sanFiles;
        outDirStr = state.sanOutputDirUtf8;
    }
    if (filesCopy.empty() || outDirStr.empty()) return;

    const fs::path outDir(muzeon::HttpClient::utf8ToWide(outDirStr));
    std::error_code ec;
    fs::create_directories(outDir, ec);
    if (ec) {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.statusMessage = T(eng,
            "Не удалось создать подпапку «Очищенные»",
            "Failed to create the «Cleaned» subfolder");
        return;
    }

    DeduplicateFolderTargetNames(filesCopy, outDir);

    int copiedCount = 0;
    int healedTagsCount = 0;
    for (auto& entry : filesCopy) {
        const std::string& targetName = entry.finalTargetName.empty() ? entry.cleanedName : entry.finalTargetName;
        const fs::path dst = outDir / muzeon::HttpClient::utf8ToWide(targetName);
        if (fs::copy_file(entry.srcPath, dst, fs::copy_options::overwrite_existing, ec)) {
            entry.copied = true;
            ++copiedCount;
            if (entry.tagInfo.valid && entry.tagInfo.tagsHadAds) {
                if (muzeon::TagWriter::writeCleanedTags(dst.wstring(), entry.tagInfo)) {
                    ++healedTagsCount;
                }
            }
        }
    }

    std::lock_guard<std::mutex> lock(state.dataMutex);
    state.sanFiles = std::move(filesCopy);
    if (eng) {
        state.statusMessage = "Saved to «Cleaned»: " + std::to_string(copiedCount) +
                              " tracks (tags cleaned: " + std::to_string(healedTagsCount) + ")";
    } else {
        state.statusMessage = "Сохранено в «Очищенные»: " + std::to_string(copiedCount) +
                              " треков (очищены теги у " + std::to_string(healedTagsCount) + ")";
    }
}

muzeon::ConvertTargetFormat GetSelectedConvertFormat(int idx) {
    switch (idx) {
    case 1: return muzeon::ConvertTargetFormat::M4A;
    case 2: return muzeon::ConvertTargetFormat::WAV;
    case 3: return muzeon::ConvertTargetFormat::WMA;
    case 0:
    default: return muzeon::ConvertTargetFormat::MP3;
    }
}

int GetSelectedConvertBitrateKbps(int idx) {
    static const int kBitrates[] = { 128, 192, 256, 320 };
    return kBitrates[std::clamp(idx, 0, 3)];
}

fs::path GetConverterOutputDir(const fs::path& srcDir, muzeon::ConvertTargetFormat fmt, bool english) {
    const std::string sub = std::string(english ? "Converted (" : "Конвертированные (") +
                            muzeon::AudioConverter::formatName(fmt) + ")";
    return srcDir / muzeon::HttpClient::utf8ToWide(sub);
}

void UpdateConverterTargetNames(AppState& state) {
    const std::wstring folderW = muzeon::HttpClient::utf8ToWide(state.convFolderBuf);
    const auto targetFmt = GetSelectedConvertFormat(state.convFormatIdx);
    const std::string targetExt = muzeon::AudioConverter::formatExtension(targetFmt);
    const fs::path outDir = folderW.empty() ? fs::path() : GetConverterOutputDir(fs::path(folderW), targetFmt, state.isEnglish);
    const std::string outDirUtf8 = folderW.empty() ? "" : WideToUtf8(outDir.wstring());

    std::lock_guard<std::mutex> lock(state.dataMutex);
    state.convOutputDirUtf8 = outDirUtf8;
    std::unordered_set<std::string> usedNames;
    std::error_code ec;

    for (auto& entry : state.convFiles) {
        std::string stem = WideToUtf8(entry.srcPath.stem().wstring());
        if (stem.empty()) stem = "track";
        std::string candidate = stem + targetExt;
        if (!usedNames.insert(candidate).second) {
            int suffix = 2;
            while (!usedNames.insert(stem + " (" + std::to_string(suffix) + ")" + targetExt).second) {
                ++suffix;
            }
            candidate = stem + " (" + std::to_string(suffix) + ")" + targetExt;
        }
        entry.targetName = std::move(candidate);

        if (!outDir.empty()) {
            const fs::path dst = outDir / muzeon::HttpClient::utf8ToWide(entry.targetName);
            if (fs::exists(dst, ec) && fs::file_size(dst, ec) > 0) {
                if (entry.statusState != 1) {
                    entry.statusState = 3;
                    entry.statusText = T(state.isEnglish, "Уже готово", "Already exists");
                }
            } else if (entry.statusState == 3 || entry.statusState == 2 || entry.statusState == 0) {
                entry.statusState = 0;
                entry.statusText = T(state.isEnglish, "В очереди", "Queued");
            }
        }
    }
}

void ScanConverterFolder(AppState& state) {
    if (state.isConverting.load()) return;

    const std::wstring folderW = muzeon::HttpClient::utf8ToWide(state.convFolderBuf);
    std::error_code ec;
    if (folderW.empty() || !fs::exists(folderW, ec) || !fs::is_directory(folderW, ec)) {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.convFiles.clear();
        state.convOutputDirUtf8.clear();
        state.statusMessage = T(state.isEnglish,
            "Укажите существующую папку с аудиофайлами для конвертации",
            "Specify an existing folder with audio files to convert");
        return;
    }

    const fs::path srcDir(folderW);
    std::vector<FolderConvertEntry> entries;
    for (const auto& dirEntry : fs::directory_iterator(srcDir, ec)) {
        if (!dirEntry.is_regular_file(ec)) continue;
        const fs::path p = dirEntry.path();
        if (!IsAudioFilePath(p)) continue;

        FolderConvertEntry item;
        item.srcPath = p;
        item.originalName = WideToUtf8(p.filename().wstring());
        std::string ext = GetLowerExtension(p);
        if (!ext.empty() && ext[0] == '.') ext.erase(ext.begin());
        for (char& ch : ext) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        item.srcFormat = ext;
        item.sizeBytes = dirEntry.file_size(ec);
        item.statusText = T(state.isEnglish, "В очереди", "Queued");
        entries.push_back(std::move(item));
    }

    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.originalName < b.originalName;
    });

    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.convFiles = std::move(entries);
    }
    UpdateConverterTargetNames(state);

    std::lock_guard<std::mutex> lock(state.dataMutex);
    state.statusMessage = T(state.isEnglish, "Конвертер: найдено файлов ", "Converter: files found: ") + std::to_string(state.convFiles.size());
}

void StartFolderConvert(AppState& state) {
    if (state.isConverting.exchange(true)) return;
    state.convCancelRequested.store(false);

    auto ctrl = state.searchCtrl;
    const bool eng = state.isEnglish;
    const auto targetFmt = GetSelectedConvertFormat(state.convFormatIdx);
    muzeon::ConvertOptions opts;
    opts.format = targetFmt;
    opts.bitrateKbps = GetSelectedConvertBitrateKbps(state.convBitrateIdx);
    opts.preserveTagsAndCover = state.convPreserveTags;
    const bool skipExisting = state.convSkipExisting;

    UpdateConverterTargetNames(state);

    std::vector<size_t> queueIndices;
    std::vector<FolderConvertEntry> filesCopy;
    std::string outDirUtf8;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        outDirUtf8 = state.convOutputDirUtf8;
        filesCopy = state.convFiles;
    }

    const fs::path outDir = muzeon::HttpClient::utf8ToWide(outDirUtf8);
    if (outDirUtf8.empty() || filesCopy.empty()) {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.statusMessage = T(eng, "Нет файлов для конвертации", "No files to convert");
        state.isConverting.store(false);
        return;
    }

    std::error_code ec;
    fs::create_directories(outDir, ec);
    if (ec) {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.statusMessage = T(eng, "Не удалось создать папку результатов конвертации", "Failed to create converter output folder");
        state.isConverting.store(false);
        return;
    }

    for (size_t i = 0; i < filesCopy.size(); ++i) {
        if (!filesCopy[i].selected) continue;
        if (skipExisting) {
            const fs::path dst = outDir / muzeon::HttpClient::utf8ToWide(filesCopy[i].targetName);
            if (fs::exists(dst, ec) && fs::file_size(dst, ec) > 0) {
                continue;
            }
        }
        queueIndices.push_back(i);
    }

    if (queueIndices.empty()) {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.statusMessage = T(eng, "Все выбранные файлы уже сконвертированы", "All selected files are already converted");
        state.isConverting.store(false);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.convProgressDone = 0;
        state.convProgressTotal = static_cast<int>(queueIndices.size());
        state.statusMessage = T(eng, "Конвертация в ", "Converting to ") + muzeon::AudioConverter::formatName(opts.format) + "...";
    }

    std::thread([&state, ctrl, eng, queueIndices, filesCopy, outDir, opts]() {
        int okCount = 0;
        int errCount = 0;
        const int total = static_cast<int>(queueIndices.size());

        for (int step = 0; step < total; ++step) {
            if (ctrl->shuttingDown.load() || state.convCancelRequested.load()) break;

            const size_t idx = queueIndices[static_cast<size_t>(step)];
            const auto& entry = filesCopy[idx];
            const fs::path dst = outDir / muzeon::HttpClient::utf8ToWide(entry.targetName);

            {
                std::lock_guard<std::mutex> guardLock(ctrl->m);
                if (ctrl->destroyed || ctrl->shuttingDown.load()) break;
                std::lock_guard<std::mutex> lock(state.dataMutex);
                if (idx < state.convFiles.size()) {
                    state.convFiles[idx].statusState = 1;
                    state.convFiles[idx].statusText = T(eng, "Конвертация...", "Converting...");
                }
                state.statusMessage = T(eng, "Конвертация (", "Converting (") + std::to_string(step + 1) + "/" + std::to_string(total) + "): " + entry.originalName;
            }

            std::string err;
            const bool ok = muzeon::AudioConverter::convertFile(
                entry.srcPath.wstring(),
                dst.wstring(),
                opts,
                state.convCancelRequested,
                err
            );

            {
                std::lock_guard<std::mutex> guardLock(ctrl->m);
                if (ctrl->destroyed || ctrl->shuttingDown.load()) break;
                std::lock_guard<std::mutex> lock(state.dataMutex);
                state.convProgressDone = step + 1;
                if (idx < state.convFiles.size()) {
                    if (ok) {
                        state.convFiles[idx].statusState = 2;
                        state.convFiles[idx].statusText = T(eng, "Готово", "Done");
                        ++okCount;
                    } else if (state.convCancelRequested.load()) {
                        state.convFiles[idx].statusState = 0;
                        state.convFiles[idx].statusText = T(eng, "Отменено", "Canceled");
                    } else {
                        state.convFiles[idx].statusState = -1;
                        state.convFiles[idx].statusText = err.empty()
                            ? T(eng, "Ошибка", "Error")
                            : (std::string(T(eng, "Ошибка: ", "Error: ")) + err);
                        ++errCount;
                    }
                }
            }
        }

        {
            std::lock_guard<std::mutex> guardLock(ctrl->m);
            if (!ctrl->destroyed && !ctrl->shuttingDown.load()) {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                if (state.convCancelRequested.load()) {
                    state.statusMessage = T(eng, "Конвертация отменена (успешно: ", "Conversion canceled (done: ") + std::to_string(okCount) + ")";
                } else if (errCount > 0) {
                    state.statusMessage = T(eng, "Конвертация завершена: ", "Conversion finished: ") + std::to_string(okCount) +
                                          T(eng, " из ", " of ") + std::to_string(total) +
                                          T(eng, " (ошибок: ", " (errors: ") + std::to_string(errCount) + ")";
                } else {
                    state.statusMessage = T(eng, "Готово! Сконвертировано файлов: ", "Done! Converted files: ") + std::to_string(okCount);
                }
            }
        }
        state.isConverting.store(false);
    }).detach();
}

void TriggerSearch(AppState& state) {
    auto ctrl = state.searchCtrl;
    const uint64_t mySeq = ++ctrl->activeSeq;
    state.isBusy.store(true);

    const std::string query = state.searchBuf;
    const auto mode = state.searchMode;
    const auto entity = state.entityMode;
    const auto rules = state.customRules;
    const bool eng = state.isEnglish;
    static const char* formats[] = { "ALL", "MP3", "M4A", "FLAC", "WAV", "OGG" };
    const int safeFmtIdx = std::clamp(state.formatIdx, 0, 5);
    const std::string fmtFilter = formats[safeFmtIdx];

    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        if (entity == muzeon::EntityMode::Tracks) {
            state.tracks.clear();
        } else {
            state.albums.clear();
        }
        state.statusMessage = T(eng, "Поиск в открытых источниках...", "Searching open sources...");
    }

    std::thread([&state, ctrl, mySeq, query, mode, entity, fmtFilter, rules, eng]() {
        auto isCancelled = [ctrl, mySeq]() -> bool {
            return ctrl->shuttingDown.load() || ctrl->activeSeq.load() != mySeq;
        };

        if (entity == muzeon::EntityMode::Tracks) {
            muzeon::ParserEngine::searchTracksStreaming(
                query,
                mode,
                fmtFilter,
                rules,
                isCancelled,
                [&state, ctrl, mySeq](std::vector<muzeon::TrackMetadata>&& batch, const std::string& liveStatus, bool finished) {
                    std::lock_guard<std::mutex> guardLock(ctrl->m);
                    if (ctrl->destroyed || ctrl->shuttingDown.load() || ctrl->activeSeq.load() != mySeq) return;
                    {
                        std::lock_guard<std::mutex> lock(state.dataMutex);
                        if (!batch.empty()) {
                            state.tracks.insert(
                                state.tracks.end(),
                                std::make_move_iterator(batch.begin()),
                                std::make_move_iterator(batch.end())
                            );
                        }
                        state.statusMessage = liveStatus;
                    }
                    if (finished) {
                        state.isBusy.store(false);
                    }
                },
                eng
            );
            std::lock_guard<std::mutex> guardLock(ctrl->m);
            if (!ctrl->destroyed && !ctrl->shuttingDown.load() && ctrl->activeSeq.load() == mySeq) {
                state.isBusy.store(false);
            }
        } else {
            std::string info;
            auto res = muzeon::ParserEngine::searchAlbums(query, mode, rules, info, eng);
            std::lock_guard<std::mutex> guardLock(ctrl->m);
            if (ctrl->destroyed || ctrl->shuttingDown.load() || ctrl->activeSeq.load() != mySeq) return;
            {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                state.albums = std::move(res);
                state.statusMessage = info;
            }
            state.isBusy.store(false);
        }
    }).detach();
}

void TriggerLyricsSearch(AppState& state) {
    if (state.isLyricsBusy.exchange(true)) return;
    auto ctrl = state.searchCtrl;
    const std::string snippet = state.lyricsBuf;
    const bool eng = state.isEnglish;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.statusMessage = T(eng,
            "Поиск по Genius, LRCLib и открытым базам...",
            "Searching Genius, LRCLib and open lyrics databases...");
    }
    std::thread([&state, ctrl, snippet, eng]() {
        std::string err;
        auto cands = muzeon::ParserEngine::identifyByLyrics(snippet, err, eng);
        std::lock_guard<std::mutex> guardLock(ctrl->m);
        if (ctrl->destroyed || ctrl->shuttingDown.load()) return;
        {
            std::lock_guard<std::mutex> lock(state.dataMutex);
            state.lyricsCandidates = std::move(cands);
            state.statusMessage = err.empty()
                ? (std::string(T(eng, "Найдено совпадений по тексту: ", "Lyrics matches found: ")) +
                   std::to_string(state.lyricsCandidates.size()))
                : err;
        }
        state.isLyricsBusy.store(false);
    }).detach();
}

void OpenFolderInExplorer(const std::wstring& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void PlayTrack(AppState& state, const muzeon::TrackMetadata& track) {
    const bool eng = state.isEnglish;
    state.currentTrack = track;
    state.hasCurrentTrack = true;
    state.isSeeking = false;

    std::error_code ec;
    const std::wstring cleanW = muzeon::HttpClient::utf8ToWide(track.cleanFilename);
    const fs::path favLocal = fs::path(state.favoritesDir) / cleanW;
    const fs::path dlLocal = fs::path(state.downloadDir) / cleanW;
    fs::path localToPlay;
    if (!cleanW.empty() && fs::exists(favLocal, ec) && fs::file_size(favLocal, ec) > 0) {
        localToPlay = favLocal;
    } else if (!cleanW.empty() && fs::exists(dlLocal, ec) && fs::file_size(dlLocal, ec) > 0) {
        localToPlay = dlLocal;
    }

    if (!localToPlay.empty()) {
        state.player.playLocalFileAsync(localToPlay.wstring(), track.id, track.streamUrl);
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.statusMessage = std::string(T(eng, "Воспроизведение с диска: ", "Playing from disk: ")) +
                              track.artist + " — " + track.title;
    } else if (track.source == "soundcloud" && state.activeTab == 1 &&
               track.sourceUrl.find("soundcloud.com") != std::string::npos) {
        auto ctrl = state.searchCtrl;
        {
            std::lock_guard<std::mutex> lock(state.dataMutex);
            state.statusMessage = std::string(T(eng, "Обновление ссылки SoundCloud: ", "Refreshing SoundCloud link: ")) +
                                  track.artist + " — " + track.title;
        }
        std::thread([&state, ctrl, track]() {
            std::string playUrl = muzeon::ParserEngine::refreshSoundCloudStreamUrl(track.sourceUrl, !track.isFullTrack);
            if (playUrl.empty()) {
                playUrl = track.streamUrl;
            }
            std::lock_guard<std::mutex> guardLock(ctrl->m);
            if (ctrl->destroyed || ctrl->shuttingDown.load()) return;
            if (playUrl != track.streamUrl) {
                UpdateFavoriteStreamUrl(state, track, playUrl);
            }
            state.player.playUrlAsync(playUrl, track.id, track.sourceUrl, track.httpCookie);
        }).detach();
    } else {
        state.player.playUrlAsync(track.streamUrl, track.id, track.sourceUrl, track.httpCookie);
    }

    if (track.artworkUrl.empty()) {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.pendingCoverBytes.clear();
        state.pendingCoverUrl.clear();
        state.hasPendingCover = true;
    } else if (track.artworkUrl != state.currentCoverUrl) {
        auto ctrl = state.searchCtrl;
        const std::string artUrl = track.artworkUrl;
        const std::string refUrl = track.sourceUrl;
        std::thread([&state, ctrl, artUrl, refUrl]() {
            const auto res = muzeon::HttpClient::get(artUrl, 8000, refUrl);
            std::lock_guard<std::mutex> guardLock(ctrl->m);
            if (ctrl->destroyed || ctrl->shuttingDown.load()) return;
            if (res.ok() && !res.body.empty()) {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                state.pendingCoverBytes = res.body;
                state.pendingCoverUrl = artUrl;
                state.hasPendingCover = true;
            }
        }).detach();
    }
}

enum class WaveTrackAction {
    None = 0,
    Play = 1,
    Download = 2,
    Favorite = 3
};

void DownloadTrackToDir(AppState& state, const muzeon::TrackMetadata& track, const std::wstring& targetDir, bool isFav);

void ResolveWaveTrackAsync(AppState& state, const std::string& trackId, WaveTrackAction action) {
    auto ctrl = state.searchCtrl;
    const uint64_t myWaveSeq = state.waveGenSeq.load();
    const bool eng = state.isEnglish;
    const auto rules = state.customRules;
    muzeon::TrackMetadata targetCopy;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        for (auto& wt : state.waveTracks) {
            if (wt.id == trackId) {
                if (wt.waveResolveState == 1) {
                    return; // Already resolving on demand
                }
                wt.waveResolveState = 1;
                targetCopy = wt;
                found = true;
                state.statusMessage = std::string(T(eng,
                    "Поиск полной версии: ",
                    "Finding full version: ")) + wt.artist + " — " + wt.title + "...";
                break;
            }
        }
    }
    if (!found) return;

    std::thread([&state, ctrl, myWaveSeq, trackId, targetCopy, action, rules, eng]() mutable {
        auto isCancelled = [&state, ctrl, myWaveSeq]() -> bool {
            return ctrl->shuttingDown.load() || state.waveGenSeq.load() != myWaveSeq;
        };
        const bool ok = muzeon::ParserEngine::resolveFullVersionForTrack(targetCopy, rules, isCancelled);
        std::lock_guard<std::mutex> guardLock(ctrl->m);
        if (ctrl->destroyed || ctrl->shuttingDown.load() || state.waveGenSeq.load() != myWaveSeq) return;

        {
            std::lock_guard<std::mutex> lock(state.dataMutex);
            for (auto& wt : state.waveTracks) {
                if (wt.id == trackId) {
                    if (ok) {
                        wt = targetCopy;
                    } else {
                        wt.waveResolveState = -1;
                    }
                    break;
                }
            }
            if (!ok) {
                state.statusMessage = std::string(T(eng,
                    "Полная версия не найдена: ",
                    "Full version not found: ")) + targetCopy.artist + " — " + targetCopy.title;
            } else if (action == WaveTrackAction::Play) {
                state.statusMessage = std::string(T(eng,
                    "Полная версия готова: ",
                    "Full version ready: ")) + targetCopy.artist + " — " + targetCopy.title;
            }
        }

        if (ok) {
            if (action == WaveTrackAction::Play) {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                state.pendingWavePlayTrack = targetCopy;
                state.hasPendingWavePlay = true;
            } else if (action == WaveTrackAction::Download) {
                DownloadTrackToDir(state, targetCopy, state.downloadDir, false);
            } else if (action == WaveTrackAction::Favorite) {
                bool alreadyFav = false;
                {
                    std::lock_guard<std::mutex> lock(state.dataMutex);
                    alreadyFav = IsTrackFavorite(state.favorites, targetCopy);
                }
                if (!alreadyFav) {
                    ToggleFavorite(state, targetCopy);
                }
            }
        }
    }).detach();
}

void StartWaveBackgroundPreResolve(AppState& state, uint64_t myWaveSeq, size_t maxBatchCount) {
    if (state.isWaveBatchResolving.exchange(true)) return;
    auto ctrl = state.searchCtrl;
    const auto rules = state.customRules;
    const bool eng = state.isEnglish;

    std::vector<muzeon::TrackMetadata> queue;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        for (auto& wt : state.waveTracks) {
            if (wt.waveResolveState == 0 && wt.streamUrl.empty()) {
                wt.waveResolveState = 1;
                queue.push_back(wt);
                if (queue.size() >= maxBatchCount) break;
            }
        }
    }
    if (queue.empty()) {
        state.isWaveBatchResolving.store(false);
        return;
    }

    std::thread([&state, ctrl, myWaveSeq, queue = std::move(queue), rules, eng]() mutable {
        auto isCancelled = [&state, ctrl, myWaveSeq]() -> bool {
            return ctrl->shuttingDown.load() || state.waveGenSeq.load() != myWaveSeq;
        };

        std::atomic<size_t> cursor{ 0 };
        const size_t workerCount = std::min<size_t>(3, queue.size());
        std::vector<std::future<void>> workers;
        workers.reserve(workerCount);
        for (size_t w = 0; w < workerCount; ++w) {
            workers.push_back(std::async(std::launch::async, [&]() {
                while (!isCancelled()) {
                    const size_t idx = cursor.fetch_add(1);
                    if (idx >= queue.size()) break;

                    muzeon::TrackMetadata copy = queue[idx];
                    const bool ok = muzeon::ParserEngine::resolveFullVersionForTrack(copy, rules, isCancelled);
                    if (isCancelled()) break;

                    std::lock_guard<std::mutex> guardLock(ctrl->m);
                    if (ctrl->destroyed || isCancelled()) break;
                    std::lock_guard<std::mutex> lock(state.dataMutex);
                    for (auto& wt : state.waveTracks) {
                        if (wt.id == copy.id) {
                            if (ok) {
                                wt = copy;
                            } else if (wt.waveResolveState == 1) {
                                wt.waveResolveState = -1;
                            }
                            break;
                        }
                    }
                }
            }));
        }
        for (auto& wf : workers) wf.get();

        std::lock_guard<std::mutex> guardLock(ctrl->m);
        if (!ctrl->destroyed && !ctrl->shuttingDown.load() && state.waveGenSeq.load() == myWaveSeq) {
            state.isWaveBatchResolving.store(false);
            int readyCount = 0;
            size_t totalCount = 0;
            {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                totalCount = state.waveTracks.size();
                for (const auto& wt : state.waveTracks) {
                    if (!wt.streamUrl.empty()) ++readyCount;
                }
                if (totalCount > 0 && state.activeTab == 2) {
                    state.statusMessage = eng
                        ? ("Wave: full versions ready " + std::to_string(readyCount) + " / " + std::to_string(totalCount))
                        : ("Волна: полных версий готово " + std::to_string(readyCount) + " / " + std::to_string(totalCount));
                }
            }
        } else {
            state.isWaveBatchResolving.store(false);
        }
    }).detach();
}

void TriggerWaveLoad(AppState& state) {
    auto ctrl = state.searchCtrl;
    const uint64_t myWaveSeq = ++state.waveGenSeq;
    state.isWaveBusy.store(true);
    state.isWaveBatchResolving.store(false);

    const bool eng = state.isEnglish;
    const auto rules = state.customRules;
    const int regIdx = std::clamp(state.waveRegionIdx, 0, 2);
    const std::string region = (regIdx == 1) ? "ru" : ((regIdx == 2) ? "us" : "world");

    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        state.waveTracks.clear();
        state.statusMessage = T(eng,
            "Загрузка чарта Shazam Top 200...",
            "Loading Shazam Top 200 chart...");
    }

    std::thread([&state, ctrl, myWaveSeq, region, rules, eng]() {
        std::string info;
        auto chartTracks = muzeon::ParserEngine::fetchWaveChart(region, rules, info, eng);

        std::lock_guard<std::mutex> guardLock(ctrl->m);
        if (ctrl->destroyed || ctrl->shuttingDown.load() || state.waveGenSeq.load() != myWaveSeq) {
            return;
        }
        const bool hasTracks = !chartTracks.empty();
        {
            std::lock_guard<std::mutex> lock(state.dataMutex);
            state.waveTracks = std::move(chartTracks);
            state.statusMessage = info;
        }
        state.isWaveBusy.store(false);

        if (hasTracks) {
            StartWaveBackgroundPreResolve(state, myWaveSeq, 15);
        }
    }).detach();
}

void PlayRelativeTrack(AppState& state, int delta) {
    std::vector<muzeon::TrackMetadata> snapshot;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        if (state.activeTab == 1 && !state.favorites.empty()) {
            snapshot = state.favorites;
        } else if (state.activeTab == 2 && !state.waveTracks.empty()) {
            snapshot = state.waveTracks;
        } else if (state.activeTab == 5 && !state.detectedBrowserTracks.empty()) {
            snapshot = state.detectedBrowserTracks;
        } else {
            snapshot = state.tracks;
        }
    }
    if (snapshot.empty()) return;

    const std::vector<std::string> tokens = state.showTableFilter
        ? SplitFilterTokens(state.tableFilterBuf)
        : std::vector<std::string>{};
    const int sortMode = state.showTableFilter ? state.tableSortMode : 0;
    const auto visibleIdx = BuildFilteredSortedTrackIndices(snapshot, tokens, sortMode, state.activeTab == 1);
    if (visibleIdx.empty()) return;

    int foundPos = -1;
    for (size_t k = 0; k < visibleIdx.size(); ++k) {
        const auto& t = snapshot[visibleIdx[k]];
        if (t.id == state.currentTrack.id &&
            (t.streamUrl == state.currentTrack.streamUrl ||
             (!t.id.empty() && t.source == "soundcloud" && state.currentTrack.source == "soundcloud") ||
             (!t.id.empty() && t.source == "wave" && state.currentTrack.source == "wave"))) {
            foundPos = static_cast<int>(k);
            break;
        }
    }
    const int count = static_cast<int>(visibleIdx.size());
    const int nextPos = (foundPos < 0)
        ? 0
        : ((foundPos + delta) % count + count) % count;
    const auto& nextTrack = snapshot[visibleIdx[static_cast<size_t>(nextPos)]];
    if (nextTrack.source == "wave" && nextTrack.streamUrl.empty()) {
        ResolveWaveTrackAsync(state, nextTrack.id, WaveTrackAction::Play);
    } else {
        PlayTrack(state, nextTrack);
    }
}

void DownloadTrackToDir(AppState& state, const muzeon::TrackMetadata& track, const std::wstring& targetDir, bool isFav) {
    auto ctrl = state.searchCtrl;
    const bool eng = state.isEnglish;
    std::thread([&state, ctrl, track, targetDir, isFav, eng]() {
        std::error_code ec;
        fs::create_directories(targetDir, ec);
        const fs::path target = fs::path(targetDir) / muzeon::HttpClient::utf8ToWide(track.cleanFilename);
        std::string err;
        std::string activeUrl = track.streamUrl;
        bool ok = muzeon::HttpClient::downloadToFile(
            activeUrl,
            target.wstring(),
            err,
            track.sourceUrl,
            track.httpCookie
        );
        if (!ok && track.source == "soundcloud" && track.sourceUrl.find("soundcloud.com") != std::string::npos) {
            const std::string refreshedUrl = muzeon::ParserEngine::refreshSoundCloudStreamUrl(track.sourceUrl, !track.isFullTrack);
            if (!refreshedUrl.empty() && refreshedUrl != activeUrl) {
                activeUrl = refreshedUrl;
                err.clear();
                ok = muzeon::HttpClient::downloadToFile(
                    activeUrl,
                    target.wstring(),
                    err,
                    track.sourceUrl,
                    track.httpCookie
                );
                if (isFav) {
                    std::lock_guard<std::mutex> guardLock(ctrl->m);
                    if (!ctrl->destroyed && !ctrl->shuttingDown.load()) {
                        UpdateFavoriteStreamUrl(state, track, activeUrl);
                    }
                }
            }
        }
        std::vector<uint8_t> coverBytes;
        if (ok && !track.artworkUrl.empty()) {
            const auto img = muzeon::HttpClient::get(track.artworkUrl, 8000, track.sourceUrl);
            if (img.ok()) coverBytes = img.body;
        }
        if (ok) {
            muzeon::TagWriter::embedMetadataAndCover(target.wstring(), track, coverBytes);
        }

        std::lock_guard<std::mutex> guardLock(ctrl->m);
        if (ctrl->destroyed || ctrl->shuttingDown.load()) return;

        if (ok) {
            if (isFav) {
                MarkFavoriteDownloaded(state, track);
            }
            std::lock_guard<std::mutex> lock(state.dataMutex);
            state.statusMessage = std::string(isFav
                ? T(eng, "Сохранено в Избранное: ", "Saved to Favorites: ")
                : T(eng, "Сохранено с тегами: ", "Saved with tags: ")) + track.cleanFilename;
        } else {
            std::lock_guard<std::mutex> lock(state.dataMutex);
            state.statusMessage = std::string(T(eng, "Ошибка скачивания: ", "Download error: ")) + err;
        }
    }).detach();
}

void DownloadSelectedFavorites(AppState& state) {
    if (state.isDownloadingFavorites.exchange(true)) return;
    auto ctrl = state.searchCtrl;
    const bool eng = state.isEnglish;
    std::vector<muzeon::TrackMetadata> toDownload;
    const bool skipExisting = state.skipDownloadedFavorites;
    {
        std::lock_guard<std::mutex> lock(state.dataMutex);
        std::error_code ec;
        for (const auto& t : state.favorites) {
            if (!t.selected) continue;
            if (skipExisting) {
                const fs::path target = fs::path(state.favoritesDir) / muzeon::HttpClient::utf8ToWide(t.cleanFilename);
                if (t.isDownloaded || (fs::exists(target, ec) && fs::file_size(target, ec) > 0)) {
                    continue;
                }
            }
            toDownload.push_back(t);
        }
    }

    if (toDownload.empty()) {
        {
            std::lock_guard<std::mutex> lock(state.dataMutex);
            state.statusMessage = T(eng,
                "Нет выбранных нескачанных треков для загрузки",
                "No selected pending tracks to download");
        }
        state.isDownloadingFavorites.store(false);
        return;
    }

    const std::wstring destDir = state.favoritesDir;
    std::thread([&state, ctrl, toDownload, destDir, eng]() {
        std::error_code ec;
        fs::create_directories(destDir, ec);
        int okCount = 0;
        const int total = static_cast<int>(toDownload.size());
        for (int i = 0; i < total; ++i) {
            if (ctrl->shuttingDown.load()) break;
            const auto& track = toDownload[static_cast<size_t>(i)];
            {
                std::lock_guard<std::mutex> guardLock(ctrl->m);
                if (ctrl->destroyed || ctrl->shuttingDown.load()) break;
                std::lock_guard<std::mutex> lock(state.dataMutex);
                state.statusMessage = std::string(T(eng, "Скачивание избранного (", "Downloading Favorites (")) +
                                      std::to_string(i + 1) + "/" + std::to_string(total) + "): " + track.cleanFilename;
            }
            const fs::path target = fs::path(destDir) / muzeon::HttpClient::utf8ToWide(track.cleanFilename);
            std::string err;
            std::string activeUrl = track.streamUrl;
            bool ok = muzeon::HttpClient::downloadToFile(activeUrl, target.wstring(), err, track.sourceUrl, track.httpCookie);
            if (!ok && track.source == "soundcloud" && track.sourceUrl.find("soundcloud.com") != std::string::npos) {
                const std::string refreshedUrl = muzeon::ParserEngine::refreshSoundCloudStreamUrl(track.sourceUrl, !track.isFullTrack);
                if (!refreshedUrl.empty() && refreshedUrl != activeUrl) {
                    activeUrl = refreshedUrl;
                    err.clear();
                    ok = muzeon::HttpClient::downloadToFile(activeUrl, target.wstring(), err, track.sourceUrl, track.httpCookie);
                    if (ok) {
                        std::lock_guard<std::mutex> guardLock(ctrl->m);
                        if (!ctrl->destroyed && !ctrl->shuttingDown.load()) {
                            UpdateFavoriteStreamUrl(state, track, activeUrl);
                        }
                    }
                }
            }
            if (ok) {
                std::vector<uint8_t> coverBytes;
                if (!track.artworkUrl.empty()) {
                    const auto img = muzeon::HttpClient::get(track.artworkUrl, 8000, track.sourceUrl);
                    if (img.ok()) coverBytes = img.body;
                }
                muzeon::TagWriter::embedMetadataAndCover(target.wstring(), track, coverBytes);
                std::lock_guard<std::mutex> guardLock(ctrl->m);
                if (!ctrl->destroyed && !ctrl->shuttingDown.load()) {
                    MarkFavoriteDownloaded(state, track);
                }
                ++okCount;
            }
        }
        {
            std::lock_guard<std::mutex> guardLock(ctrl->m);
            if (!ctrl->destroyed && !ctrl->shuttingDown.load()) {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                state.statusMessage = T(eng, "Скачано в Избранное: ", "Downloaded to Favorites: ") +
                                      std::to_string(okCount) + T(eng, " из ", " of ") + std::to_string(total);
            }
        }
        state.isDownloadingFavorites.store(false);
    }).detach();
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ImGui_ImplWin32_EnableDpiAwareness();

    HICON bigIcon = static_cast<HICON>(LoadImageW(
        hInstance,
        MAKEINTRESOURCEW(IDI_MUZEON_ICON),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXICON),
        GetSystemMetrics(SM_CYICON),
        LR_DEFAULTCOLOR
    ));
    HICON smallIcon = static_cast<HICON>(LoadImageW(
        hInstance,
        MAKEINTRESOURCEW(IDI_MUZEON_ICON),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR
    ));

    bool ownBigIcon = false;
    bool ownSmallIcon = false;
    if (!bigIcon) {
        bigIcon = CreateHIconFromPngBytes(muzeon::kMuzeonIconPng, sizeof(muzeon::kMuzeonIconPng), GetSystemMetrics(SM_CXICON));
        ownBigIcon = (bigIcon != nullptr);
    }
    if (!smallIcon) {
        smallIcon = CreateHIconFromPngBytes(muzeon::kMuzeonIconPng, sizeof(muzeon::kMuzeonIconPng), GetSystemMetrics(SM_CXSMICON));
        ownSmallIcon = (smallIcon != nullptr);
    }

    WNDCLASSEXW wc{
        sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, hInstance,
        bigIcon, nullptr, nullptr, nullptr, L"MuzeonWndClass", smallIcon
    };
    RegisterClassExW(&wc);

    const std::wstring localAppMuzeon = GetLocalAppDataFolder() + L"\\Muzeon";
    const std::wstring startupSettingsPath = localAppMuzeon + L"\\settings.json";
    int startupThemeMode = 0;
    int startupLangMode = 0;
    std::wstring startupDownloadDir;
    LoadStartupSettings(startupSettingsPath, startupThemeMode, startupLangMode, startupDownloadDir);

    HWND hwnd = CreateWindowW(
        wc.lpszClassName,
        L"Muzeon — Парсер треков, поиск по тексту, нормалайзер и плеер",
        WS_OVERLAPPEDWINDOW,
        100, 100, 1380, 860,
        nullptr, nullptr, wc.hInstance, nullptr
    );
    if (bigIcon) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
    if (smallIcon) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));

    const BOOL darkTitle = ResolveDarkTheme(startupThemeMode) ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, 20, &darkTitle, sizeof(darkTitle));
    if (ResolveEnglishLanguage(startupLangMode)) {
        UpdateMainWindowTitle(hwnd, true);
    }

    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        if (ownBigIcon && bigIcon) DestroyIcon(bigIcon);
        if (ownSmallIcon && smallIcon) DestroyIcon(smallIcon);
        return 1;
    }

    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImFontConfig mainFontCfg;
    ImFont* mainFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 18.0f, &mainFontCfg, io.Fonts->GetGlyphRangesCyrillic());
    ImFontConfig headingFontCfg;
    ImFont* headingFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", 23.0f, &headingFontCfg, io.Fonts->GetGlyphRangesCyrillic());
    if (!headingFont) {
        headingFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 23.0f, &headingFontCfg, io.Fonts->GetGlyphRangesCyrillic());
    }
    if (!headingFont) headingFont = mainFont;
    ImFontConfig brandFontCfg;
    ImFont* brandFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", 30.0f, &brandFontCfg, io.Fonts->GetGlyphRangesCyrillic());
    if (!brandFont) {
        brandFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 30.0f, &brandFontCfg, io.Fonts->GetGlyphRangesCyrillic());
    }
    if (!brandFont) brandFont = mainFont;

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    AppState state;
    state.themeMode = startupThemeMode;
    state.langMode = startupLangMode;
    state.defaultDownloadDir = GetDownloadsFolder() + L"\\Muzeon";
    state.settingsJsonPath = startupSettingsPath;
    state.favoritesJsonPath = localAppMuzeon + L"\\favorites.json";
    ApplyAppearanceSettings(state, hwnd);
    if (state.isEnglish) {
        state.statusMessage = "Ready to search (MP3 · Full Track)";
    }
    state.appLogoTex = CreateTextureFromMemory(muzeon::kMuzeonIconPng, sizeof(muzeon::kMuzeonIconPng));
    if (startupDownloadDir.empty() || !ApplySaveDirectory(state, startupDownloadDir, false)) {
        ApplySaveDirectory(state, state.defaultDownloadDir, false);
    }
    snprintf(state.sanFolderBuf, sizeof(state.sanFolderBuf), "%s", WideToUtf8(state.downloadDir).c_str());
    snprintf(state.convFolderBuf, sizeof(state.convFolderBuf), "%s", WideToUtf8(state.downloadDir).c_str());
    LoadFavorites(state);
    ScanSanitizerFolder(state);
    ScanConverterFolder(state);

    RECT browserBounds{ 24, 140, 1320, 720 };
    state.browser.initialize(hwnd, browserBounds, [&state](const std::string& audioUrl, const std::string&) {
        muzeon::TrackMetadata t;
        t.id = "web-" + std::to_string(std::hash<std::string>{}(audioUrl));
        t.source = "web";
        t.sourceLabel = T(state.isEnglish, "WebView2 перехват", "WebView2 Capture");
        t.sourceUrl = audioUrl;
        t.streamUrl = audioUrl;
        const size_t slash = audioUrl.find_last_of('/');
        const std::string raw = slash != std::string::npos ? audioUrl.substr(slash + 1) : "track.mp3";
        t.rawFilename = raw;
        const auto san = muzeon::Sanitizer::cleanFilename(raw, state.customRules);
        t.cleanFilename = san.cleaned;
        t.removedAds = san.removedFragments;
        t.title = san.cleaned;
        t.artist = "Web Source";
        t.format = "MP3";
        t.isFullTrack = true;

        std::lock_guard<std::mutex> lock(state.dataMutex);
        if (std::none_of(state.detectedBrowserTracks.begin(), state.detectedBrowserTracks.end(),
                         [&](const auto& x) { return x.streamUrl == audioUrl; })) {
            state.detectedBrowserTracks.push_back(std::move(t));
        }
    });

    TriggerSearch(state);

    uint64_t frameCounter = 0;
    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        if (state.pendingApplyAppearance) {
            state.pendingApplyAppearance = false;
            ApplyAppearanceSettings(state, hwnd);
        } else if (state.themeMode == 0 && (++frameCounter % 90 == 0)) {
            const bool sysDark = DetectSystemDarkTheme();
            if (sysDark != state.isDarkTheme) {
                ApplyAppearanceSettings(state, hwnd);
            }
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->Pos);
        ImGui::SetNextWindowSize(vp->Size);
        ImGui::Begin(
            "MuzeonMain",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoBringToFrontOnFocus |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
        );

        std::vector<muzeon::TrackMetadata> favoritesSnapshot;
        std::string statusCopy;
        {
            std::lock_guard<std::mutex> lock(state.dataMutex);
            favoritesSnapshot = state.favorites;
            statusCopy = state.statusMessage;
            if (state.hasPendingCover) {
                if (state.currentCoverTex) {
                    state.currentCoverTex->Release();
                    state.currentCoverTex = nullptr;
                }
                if (!state.pendingCoverBytes.empty()) {
                    state.currentCoverTex = CreateTextureFromMemory(state.pendingCoverBytes.data(), state.pendingCoverBytes.size());
                }
                state.currentCoverUrl = std::move(state.pendingCoverUrl);
                state.pendingCoverBytes.clear();
                state.pendingCoverUrl.clear();
                state.hasPendingCover = false;
            }
        }

        muzeon::TrackMetadata waveToPlay;
        bool runWavePlay = false;
        {
            std::lock_guard<std::mutex> lock(state.dataMutex);
            if (state.hasPendingWavePlay) {
                waveToPlay = std::move(state.pendingWavePlayTrack);
                state.hasPendingWavePlay = false;
                runWavePlay = true;
            }
        }
        if (runWavePlay) {
            PlayTrack(state, waveToPlay);
        }

        // Top Navigation Bar
        const float headerStartY = ImGui::GetCursorPosY();
        float headerCurX = ImGui::GetCursorPosX();

        if (state.appLogoTex) {
            const ImVec2 winPos = ImGui::GetWindowPos();
            const ImVec2 iconMin(winPos.x + headerCurX, winPos.y + headerStartY + 5.0f);
            const ImVec2 iconMax(iconMin.x + 28.0f, iconMin.y + 28.0f);
            ImGui::GetWindowDrawList()->AddImageRounded(
                reinterpret_cast<ImTextureID>(state.appLogoTex),
                iconMin, iconMax, ImVec2(0, 0), ImVec2(1, 1),
                IM_COL32(255, 255, 255, 255), 6.0f
            );
            headerCurX += 36.0f;
        }

        if (brandFont) ImGui::PushFont(brandFont);
        const ImVec2 logoSize = ImGui::CalcTextSize("MUZEON");
        const float logoMidOffset = GetCapGlyphMidOffset('M');
        const float logoOffsetY = std::floor(19.0f - logoMidOffset + 0.5f);
        ImGui::SetCursorPos(ImVec2(headerCurX, headerStartY + logoOffsetY));
        const ImVec4 logoColor = state.isDarkTheme
            ? ImVec4(0.95f, 0.98f, 0.96f, 1.0f)
            : ImVec4(0.067f, 0.094f, 0.153f, 1.0f);
        ImGui::TextColored(logoColor, "MUZEON");
        if (brandFont) ImGui::PopFont();
        headerCurX += logoSize.x + 20.0f;

        const bool en = state.isEnglish;
        std::string favTabLabel = T(en, "Избранное", "Favorites");
        if (!favoritesSnapshot.empty()) {
            favTabLabel += " (" + std::to_string(favoritesSnapshot.size()) + ")";
        }
        favTabLabel += "##tab_fav";
        const char* tabLabels[7] = {
            T(en, "Поиск музыки##tab_search", "Music Search##tab_search"),
            favTabLabel.c_str(),
            T(en, "Волна##tab_wave", "Wave##tab_wave"),
            T(en, "Поиск по тексту##tab_lyrics", "Lyrics Search##tab_lyrics"),
            T(en, "Нормалайзер##tab_norm", "Normalizer##tab_norm"),
            T(en, "Парсер по ссылке##tab_url", "URL Parser##tab_url"),
            T(en, "Конвертер##tab_conv", "Converter##tab_conv")
        };
        for (int i = 0; i < 7; ++i) {
            ImGui::SetCursorPos(ImVec2(headerCurX, headerStartY));
            const bool active = (state.activeTab == i);
            if (active) {
                PushAccentButtonColors();
            } else {
                PushSecondaryButtonColors(state.isDarkTheme);
            }
            if (CenteredButton(tabLabels[i], ImVec2(0, 38.0f))) {
                state.activeTab = i;
                state.browser.setVisible(i == 5);
                if (i == 1) SyncFavoritesDiskStatus(state);
                if (i == 2 && state.waveTracks.empty() && !state.isWaveBusy.load()) TriggerWaveLoad(state);
                if (i == 4) ScanSanitizerFolder(state);
                if (i == 6 && !state.isConverting.load()) ScanConverterFolder(state);
            }
            ImGui::PopStyleColor(4);
            headerCurX += ImGui::GetItemRectSize().x + 8.0f;
        }

        const float settingsBtnW = 38.0f;
        const float rightEdgeX = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - settingsBtnW;
        const float statusX = headerCurX + 6.0f;
        const float maxStatusW = rightEdgeX - statusX - 14.0f;
        if (maxStatusW > 45.0f) {
            const std::string singleStatus = "| " + EllipsizeUtf8ToWidth(statusCopy, std::max(20.0f, maxStatusW - 14.0f));
            const float statusMidOffset = GetCapGlyphMidOffset(0x041F);
            ImGui::SetCursorPos(ImVec2(statusX, headerStartY + std::floor(19.0f - statusMidOffset + 0.5f)));
            ImGui::TextDisabled("%s", singleStatus.c_str());
        }

        ImGui::SetCursorPos(ImVec2(rightEdgeX, headerStartY));
        PushSecondaryButtonColors(state.isDarkTheme);
        if (CenteredButton("##open_settings", ImVec2(settingsBtnW, 38.0f))) {
            snprintf(state.settingsDirBuf, sizeof(state.settingsDirBuf), "%s", WideToUtf8(state.downloadDir).c_str());
            state.settingsThemeDraft = state.themeMode;
            state.settingsLangDraft = state.langMode;
            state.settingsErrorText.clear();
            state.openSettingsPopup = true;
        }
        const bool gearHovered = ImGui::IsItemHovered();
        const bool gearActive = ImGui::IsItemActive();
        const ImVec2 gearMin = ImGui::GetItemRectMin();
        const ImVec2 gearMax = ImGui::GetItemRectMax();
        const ImVec2 gearCenter((gearMin.x + gearMax.x) * 0.5f, (gearMin.y + gearMax.y) * 0.5f);
        const ImU32 gearColor = state.isDarkTheme ? IM_COL32(236, 242, 245, 255) : IM_COL32(24, 34, 48, 255);
        const ImU32 gearHoleColor = state.isDarkTheme
            ? (gearActive ? IM_COL32(51, 65, 70, 255) : (gearHovered ? IM_COL32(42, 54, 58, 255) : IM_COL32(29, 38, 41, 255)))
            : (gearActive ? IM_COL32(194, 210, 200, 255) : (gearHovered ? IM_COL32(210, 222, 215, 255) : IM_COL32(228, 236, 231, 255)));
        DrawGearIcon(ImGui::GetWindowDrawList(), gearCenter, 9.2f, gearColor, gearHoleColor);
        if (gearHovered) {
            ImGui::SetTooltip("%s", T(en, "Настройки", "Settings"));
        }
        ImGui::PopStyleColor(4);

        ImGui::SetCursorPosY(headerStartY + 46.0f);
        ImGui::Separator();

        if (state.hasCurrentTrack && !state.player.isLoading() && state.player.hasEnded()) {
            PlayRelativeTrack(state, 1);
        }

        const float playerReserve = state.hasCurrentTrack ? 104.0f : 0.0f;
        const std::string activePlayingId = state.player.getCurrentTrackId();
        const std::string activeStreamUrl = state.player.getCurrentStreamUrl();
        const bool playerPlaying = state.player.isPlaying();
        const std::vector<std::string> activeFilterTokens = state.showTableFilter
            ? SplitFilterTokens(state.tableFilterBuf)
            : std::vector<std::string>{};
        const int activeSortMode = state.showTableFilter ? state.tableSortMode : 0;

        if (state.activeTab == 0) {
            // Search & Mode Controls
            ImGui::SetNextItemWidth(270.0f);
            if (ImGui::InputText("##search", state.searchBuf, sizeof(state.searchBuf), ImGuiInputTextFlags_EnterReturnsTrue)) {
                TriggerSearch(state);
            }
            ImGui::SameLine();
            PushAccentButtonColors();
            if (CenteredButton(T(en, "Найти##btn_search", "Search##btn_search"), ImVec2(86.0f, 38.0f))) TriggerSearch(state);
            ImGui::PopStyleColor(4);
            ImGui::SameLine();

            const bool isFull = (state.searchMode == muzeon::SearchMode::FullTrack);
            if (isFull) PushAccentButtonColors();
            else PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Полный трек##mode_full", "Full Track##mode_full"), ImVec2(126.0f, 38.0f))) {
                state.searchMode = muzeon::SearchMode::FullTrack;
                if (state.formatIdx == 0) state.formatIdx = 1;
                TriggerSearch(state);
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine();
            if (!isFull) PushAccentButtonColors();
            else PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Превью (30 сек)##mode_prev", "Preview (30s)##mode_prev"), ImVec2(142.0f, 38.0f))) {
                state.searchMode = muzeon::SearchMode::Preview;
                state.formatIdx = 0;
                TriggerSearch(state);
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine();
            bool isAlbumsMode = (state.entityMode == muzeon::EntityMode::Albums);
            if (DrawTracksAlbumsToggle(state, isAlbumsMode)) {
                state.entityMode = isAlbumsMode ? muzeon::EntityMode::Albums : muzeon::EntityMode::Tracks;
                TriggerSearch(state);
            }

            if (state.entityMode == muzeon::EntityMode::Tracks) {
                ImGui::SameLine();
                const char* fmtItemsRu[] = { "Все", "MP3", "M4A", "FLAC", "WAV", "OGG" };
                const char* fmtItemsEn[] = { "All", "MP3", "M4A", "FLAC", "WAV", "OGG" };
                if (CenteredComboBox("##fmt", &state.formatIdx, en ? fmtItemsEn : fmtItemsRu, 6, ImVec2(94.0f, 38.0f), state.isDarkTheme)) {
                    TriggerSearch(state);
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", T(en, "Фильтр формата аудиофайлов", "Audio file format filter"));
                }
            }
            ImGui::SameLine();
            PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Открыть папку##open_dl", "Open Folder##open_dl"), ImVec2(132.0f, 38.0f))) {
                OpenFolderInExplorer(state.downloadDir);
            }
            ImGui::PopStyleColor(4);
            ImGui::SameLine();
            DrawSortToggleButton(state);

            std::vector<muzeon::TrackMetadata> tracksSnapshot;
            std::vector<muzeon::AlbumMetadata> albumsSnapshot;
            {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                tracksSnapshot = state.tracks;
                albumsSnapshot = state.albums;
            }

            if (state.entityMode == muzeon::EntityMode::Tracks) {
                const auto visibleIdx = BuildFilteredSortedTrackIndices(tracksSnapshot, activeFilterTokens, activeSortMode);
                DrawSortFilterBar(state, visibleIdx.size(), tracksSnapshot.size(), true);

                const float resultsH = std::max(140.0f, ImGui::GetContentRegionAvail().y - playerReserve);
                ImGui::BeginChild("ResultsPane", ImVec2(0, resultsH), true);
                if (ImGui::BeginTable("TracksTable", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
                    ImGui::TableSetupColumn(T(en, "Трек и метаданные", "Track & Metadata"), ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn(T(en, "Формат", "Format"), ImGuiTableColumnFlags_WidthFixed, 76.0f);
                    ImGui::TableSetupColumn(T(en, "Время", "Duration"), ImGuiTableColumnFlags_WidthFixed, 72.0f);
                    ImGui::TableSetupColumn(T(en, "Источник", "Source"), ImGuiTableColumnFlags_WidthFixed, 126.0f);
                    ImGui::TableSetupColumn(T(en, "Действия", "Actions"), ImGuiTableColumnFlags_WidthFixed, 276.0f);
                    ImGui::TableHeadersRow();

                    for (size_t rowPos = 0; rowPos < visibleIdx.size(); ++rowPos) {
                        const size_t i = visibleIdx[rowPos];
                        const auto& t = tracksSnapshot[i];
                        const bool isThisTrack = state.hasCurrentTrack &&
                                                 (activePlayingId == t.id) &&
                                                 (activeStreamUrl == t.streamUrl);
                        const bool isCurrentPlaying = isThisTrack && playerPlaying;
                        const bool isFav = IsTrackFavorite(favoritesSnapshot, t);
                        ImGui::TableNextRow(ImGuiTableRowFlags_None, 52.0f);
                        ImGui::PushID(static_cast<int>(i));

                        const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);

                        ImGui::TableNextColumn();
                        SelectableCellText("##trk", t.artist + " — " + t.title);

                        ImGui::TableNextColumn();
                        SelectableCellText("##fmt", t.format);

                        ImGui::TableNextColumn();
                        SelectableCellText("##dur", FormatDurationCol(t.durationSec), &mutedCol);

                        ImGui::TableNextColumn();
                        SelectableCellText("##src", t.sourceLabel);

                        ImGui::TableNextColumn();
                        {
                            const ImVec2 hPos = ImGui::GetCursorScreenPos();
                            PushSecondaryButtonColors(state.isDarkTheme);
                            if (CenteredButton("##fav", ImVec2(38.0f, 34.0f))) {
                                ToggleFavorite(state, t);
                            }
                            ImGui::PopStyleColor(4);
                            if (ImGui::IsItemHovered()) {
                                ImGui::SetTooltip("%s", isFav
                                    ? T(en, "Убрать из избранного", "Remove from Favorites")
                                    : T(en, "Добавить в избранное", "Add to Favorites"));
                            }
                            const ImU32 heartCol = isFav
                                ? IM_COL32(18, 212, 0, 255)
                                : (state.isDarkTheme ? IM_COL32(158, 172, 178, 255) : IM_COL32(95, 108, 118, 255));
                            DrawHeartIcon(ImGui::GetWindowDrawList(), ImVec2(hPos.x + 19.0f, hPos.y + 16.0f), 8.2f, isFav, heartCol);
                        }
                        ImGui::SameLine();

                        if (isCurrentPlaying) PushAccentButtonColors();
                        else PushSecondaryButtonColors(state.isDarkTheme);
                        if (CenteredButton(isCurrentPlaying ? T(en, "Пауза##play", "Pause##play") : T(en, "Слушать##play", "Play##play"), ImVec2(98.0f, 34.0f))) {
                            if (isThisTrack) {
                                state.player.togglePlayPause();
                            } else {
                                PlayTrack(state, t);
                            }
                        }
                        ImGui::PopStyleColor(4);
                        ImGui::SameLine();
                        PushAccentButtonColors();
                        if (CenteredButton(T(en, "Скачать##dl", "Download##dl"), ImVec2(104.0f, 34.0f))) {
                            DownloadTrackToDir(state, t, state.downloadDir, false);
                        }
                        ImGui::PopStyleColor(4);

                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
            } else {
                std::vector<size_t> visibleAlbumIdx;
                visibleAlbumIdx.reserve(albumsSnapshot.size());
                for (size_t i = 0; i < albumsSnapshot.size(); ++i) {
                    if (MatchesAlbumFilter(albumsSnapshot[i], activeFilterTokens)) {
                        visibleAlbumIdx.push_back(i);
                    }
                }
                if (activeSortMode != 0 && visibleAlbumIdx.size() > 1) {
                    auto cmpAlbFold = [](const std::string& a, const std::string& b) {
                        return FoldUtf8ForFilter(a) < FoldUtf8ForFilter(b);
                    };
                    std::stable_sort(visibleAlbumIdx.begin(), visibleAlbumIdx.end(), [&](size_t ia, size_t ib) {
                        const auto& a = albumsSnapshot[ia];
                        const auto& b = albumsSnapshot[ib];
                        switch (activeSortMode) {
                        case 1: return cmpAlbFold(a.title, b.title);
                        case 2: return cmpAlbFold(a.artist, b.artist);
                        case 3: return a.trackCount < b.trackCount;
                        case 4: return a.trackCount > b.trackCount;
                        case 5: return cmpAlbFold(a.formatsSummary, b.formatsSummary);
                        case 6: return cmpAlbFold(a.sourceLabel, b.sourceLabel);
                        default: return ia < ib;
                        }
                    });
                }

                DrawSortFilterBar(state, visibleAlbumIdx.size(), albumsSnapshot.size(), true);

                const float resultsH = std::max(140.0f, ImGui::GetContentRegionAvail().y - playerReserve);
                ImGui::BeginChild("ResultsPane", ImVec2(0, resultsH), true);
                if (ImGui::BeginTable("AlbumsTable", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
                    ImGui::TableSetupColumn(T(en, "Альбом и исполнитель", "Album & Artist"), ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn(T(en, "Треков", "Tracks"), ImGuiTableColumnFlags_WidthFixed, 76.0f);
                    ImGui::TableSetupColumn(T(en, "Формат", "Format"), ImGuiTableColumnFlags_WidthFixed, 96.0f);
                    ImGui::TableSetupColumn(T(en, "Источник", "Source"), ImGuiTableColumnFlags_WidthFixed, 196.0f);
                    ImGui::TableSetupColumn(T(en, "Действия", "Actions"), ImGuiTableColumnFlags_WidthFixed, 354.0f);
                    ImGui::TableHeadersRow();

                    for (size_t rowPos = 0; rowPos < visibleAlbumIdx.size(); ++rowPos) {
                        const size_t i = visibleAlbumIdx[rowPos];
                        const auto& alb = albumsSnapshot[i];
                        ImGui::TableNextRow(ImGuiTableRowFlags_None, 52.0f);
                        ImGui::PushID(static_cast<int>(i));

                        ImGui::TableNextColumn();
                        SelectableCellText("##alb", alb.artist + " — " + alb.title);

                        ImGui::TableNextColumn();
                        SelectableCellText("##acnt", std::to_string(alb.trackCount));

                        ImGui::TableNextColumn();
                        SelectableCellText("##afmt", alb.formatsSummary);

                        ImGui::TableNextColumn();
                        SelectableCellText("##asrc", alb.sourceLabel);

                        ImGui::TableNextColumn();
                        PushAccentButtonColors();
                        if (CenteredButton(T(en, "Скачать альбом + ZIP##alb_zip", "Download Album + ZIP##alb_zip"), ImVec2(195.0f, 34.0f))) {
                            auto ctrl = state.searchCtrl;
                            const std::wstring dlDir = state.downloadDir;
                            const bool engAlb = state.isEnglish;
                            std::thread([&state, ctrl, alb, dlDir, engAlb]() {
                                std::string msg;
                                muzeon::TagWriter::downloadAlbumToFolderAndZip(alb, dlDir, true, msg, engAlb);
                                std::lock_guard<std::mutex> guardLock(ctrl->m);
                                if (ctrl->destroyed || ctrl->shuttingDown.load()) return;
                                std::lock_guard<std::mutex> l(state.dataMutex);
                                state.statusMessage = msg;
                            }).detach();
                        }
                        ImGui::PopStyleColor(4);
                        ImGui::SameLine();
                        PushSecondaryButtonColors(state.isDarkTheme);
                        if (CenteredButton(alb.expanded ? T(en, "Скрыть треки##alb_exp", "Hide Tracks##alb_exp") : T(en, "Открыть треки##alb_exp", "Show Tracks##alb_exp"), ImVec2(145.0f, 34.0f))) {
                            std::lock_guard<std::mutex> l(state.dataMutex);
                            if (i < state.albums.size()) state.albums[i].expanded = !state.albums[i].expanded;
                        }
                        ImGui::PopStyleColor(4);

                        if (alb.expanded) {
                            const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
                            for (size_t j = 0; j < alb.tracks.size(); ++j) {
                                const auto& t = alb.tracks[j];
                                const bool isThisTrack = state.hasCurrentTrack &&
                                                         (activePlayingId == t.id) &&
                                                         (activeStreamUrl == t.streamUrl);
                                const bool isCurrentPlaying = isThisTrack && playerPlaying;
                                const bool isFav = IsTrackFavorite(favoritesSnapshot, t);

                                ImGui::TableNextRow(ImGuiTableRowFlags_None, 44.0f);
                                ImGui::PushID(static_cast<int>(j));

                                ImGui::TableNextColumn();
                                ImGui::Indent(16.0f);
                                char idxBuf[16]{};
                                snprintf(idxBuf, sizeof(idxBuf), "%02d. ", static_cast<int>(j + 1));
                                SelectableCellText("##subtrk", std::string(idxBuf) + t.artist + " — " + t.title, &mutedCol);
                                ImGui::Unindent(16.0f);

                                ImGui::TableNextColumn();
                                ImGui::TextDisabled("—");

                                ImGui::TableNextColumn();
                                SelectableCellText("##subfmt", t.format);

                                ImGui::TableNextColumn();
                                SelectableCellText("##subdur", FormatDurationCol(t.durationSec), &mutedCol);

                                ImGui::TableNextColumn();
                                {
                                    const ImVec2 hPos = ImGui::GetCursorScreenPos();
                                    PushSecondaryButtonColors(state.isDarkTheme);
                                    if (CenteredButton("##albfav", ImVec2(36.0f, 30.0f))) ToggleFavorite(state, t);
                                    ImGui::PopStyleColor(4);
                                    const ImU32 heartCol = isFav
                                        ? IM_COL32(18, 212, 0, 255)
                                        : (state.isDarkTheme ? IM_COL32(158, 172, 178, 255) : IM_COL32(95, 108, 118, 255));
                                    DrawHeartIcon(ImGui::GetWindowDrawList(), ImVec2(hPos.x + 18.0f, hPos.y + 14.5f), 7.2f, isFav, heartCol);
                                }
                                ImGui::SameLine();
                                if (isCurrentPlaying) PushAccentButtonColors();
                                else PushSecondaryButtonColors(state.isDarkTheme);
                                if (CenteredButton(isCurrentPlaying ? T(en, "Пауза##aplay", "Pause##aplay") : T(en, "Слушать##aplay", "Play##aplay"), ImVec2(96.0f, 30.0f))) {
                                    if (isThisTrack) state.player.togglePlayPause();
                                    else PlayTrack(state, t);
                                }
                                ImGui::PopStyleColor(4);
                                ImGui::SameLine();
                                PushAccentButtonColors();
                                if (CenteredButton(T(en, "Скачать##adl", "Download##adl"), ImVec2(102.0f, 30.0f))) {
                                    DownloadTrackToDir(state, t, state.downloadDir, false);
                                }
                                ImGui::PopStyleColor(4);

                                ImGui::PopID();
                            }
                        }

                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
            }
        } else if (state.activeTab == 1) {
            // Favorites Tab
            int selectedCount = 0;
            int downloadableSelectedCount = 0;
            for (const auto& f : favoritesSnapshot) {
                if (f.selected) {
                    ++selectedCount;
                    if (!state.skipDownloadedFavorites || !f.isDownloaded) ++downloadableSelectedCount;
                }
            }

            PushAccentButtonColors();
            const bool dlBusy = state.isDownloadingFavorites.load();
            const std::string dlBtnText = dlBusy
                ? T(en, "Скачивание...##fav_dl", "Downloading...##fav_dl")
                : (T(en, "Скачать выбранные (", "Download Selected (") + std::to_string(downloadableSelectedCount) + ")##fav_dl");
            if (CenteredButton(dlBtnText.c_str(), ImVec2(212.0f, 38.0f)) && !dlBusy) {
                DownloadSelectedFavorites(state);
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine();
            ImGui::Checkbox(T(en, "Пропускать скачанные##skip_fav", "Skip downloaded##skip_fav"), &state.skipDownloadedFavorites);

            ImGui::SameLine();
            PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Выбрать нескачанные##sel_pend", "Select Pending##sel_pend"), ImVec2(168.0f, 38.0f))) {
                {
                    std::lock_guard<std::mutex> lock(state.dataMutex);
                    for (auto& f : state.favorites) f.selected = !f.isDownloaded;
                }
                SaveFavorites(state);
            }
            ImGui::SameLine();
            if (CenteredButton(T(en, "Выбрать все##fav_all", "Select All##fav_all"), ImVec2(108.0f, 38.0f))) {
                {
                    std::lock_guard<std::mutex> lock(state.dataMutex);
                    for (auto& f : state.favorites) f.selected = true;
                }
                SaveFavorites(state);
            }
            ImGui::SameLine();
            if (CenteredButton(T(en, "Снять все##fav_none", "Deselect All##fav_none"), ImVec2(106.0f, 38.0f))) {
                {
                    std::lock_guard<std::mutex> lock(state.dataMutex);
                    for (auto& f : state.favorites) f.selected = false;
                }
                SaveFavorites(state);
            }
            ImGui::SameLine();
            if (CenteredButton(T(en, "Открыть Избранное##open_fav", "Open Favorites##open_fav"), ImVec2(166.0f, 38.0f))) {
                OpenFolderInExplorer(state.favoritesDir);
            }
            ImGui::SameLine();
            if (CenteredButton(T(en, "Очистить##clr_fav", "Clear##clr_fav"), ImVec2(90.0f, 38.0f))) {
                {
                    std::lock_guard<std::mutex> lock(state.dataMutex);
                    state.favorites.clear();
                    state.statusMessage = T(en, "Список избранного очищен", "Favorites list cleared");
                }
                SaveFavorites(state);
                favoritesSnapshot.clear();
            }
            ImGui::PopStyleColor(4);
            ImGui::SameLine();
            DrawSortToggleButton(state);

            const auto visibleFavIdx = BuildFilteredSortedTrackIndices(favoritesSnapshot, activeFilterTokens, activeSortMode, true);
            DrawSortFilterBar(state, visibleFavIdx.size(), favoritesSnapshot.size(), true);

            const std::string favDirDisplay = WideToUtf8(state.favoritesDir);
            ImGui::TextDisabled(
                T(en, "Папка загрузки: %s · Всего в избранном: %zu · Отмечено: %d",
                      "Save folder: %s · Total in Favorites: %zu · Selected: %d"),
                favDirDisplay.c_str(), favoritesSnapshot.size(), selectedCount
            );

            const float favPaneH = std::max(140.0f, ImGui::GetContentRegionAvail().y - playerReserve);
            ImGui::BeginChild("FavoritesPane", ImVec2(0, favPaneH), true);
            if (favoritesSnapshot.empty()) {
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 24.0f);
                ImGui::TextDisabled("%s", T(en,
                    "В избранном пока нет треков. Нажмите на иконку сердца рядом с любым треком, чтобы быстро скачать их позже в папку Избранное.",
                    "No favorite tracks yet. Click the heart icon next to any track to queue and download them later into the Favorites folder."));
            } else if (ImGui::BeginTable("FavoritesTable", 7, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupColumn(T(en, "Выбор", "Sel"), ImGuiTableColumnFlags_WidthFixed, 54.0f);
                ImGui::TableSetupColumn(T(en, "Трек и метаданные", "Track & Metadata"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Очищенное имя файла", "Clean Filename"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Формат", "Format"), ImGuiTableColumnFlags_WidthFixed, 72.0f);
                ImGui::TableSetupColumn(T(en, "Статус", "Status"), ImGuiTableColumnFlags_WidthFixed, 122.0f);
                ImGui::TableSetupColumn(T(en, "Источник", "Source"), ImGuiTableColumnFlags_WidthFixed, 110.0f);
                ImGui::TableSetupColumn(T(en, "Действия", "Actions"), ImGuiTableColumnFlags_WidthFixed, 302.0f);
                ImGui::TableHeadersRow();

                for (size_t rowPos = 0; rowPos < visibleFavIdx.size(); ++rowPos) {
                    const size_t i = visibleFavIdx[rowPos];
                    const auto& t = favoritesSnapshot[i];
                    const bool isThisTrack = state.hasCurrentTrack &&
                                             (activePlayingId == t.id) &&
                                             (activeStreamUrl == t.streamUrl);
                    const bool isCurrentPlaying = isThisTrack && playerPlaying;
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, 52.0f);
                    ImGui::PushID(static_cast<int>(i));

                    ImGui::TableNextColumn();
                    bool sel = t.selected;
                    if (ImGui::Checkbox("##sel", &sel)) {
                        {
                            std::lock_guard<std::mutex> lock(state.dataMutex);
                            if (i < state.favorites.size()) state.favorites[i].selected = sel;
                        }
                        SaveFavorites(state);
                    }

                    const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
                    const ImVec4 okCol = state.isDarkTheme
                        ? ImVec4(0.071f, 0.780f, 0.000f, 1.0f)
                        : ImVec4(0.039f, 0.560f, 0.000f, 1.0f);

                    ImGui::TableNextColumn();
                    SelectableCellText("##ftrk", t.artist + " — " + t.title);

                    ImGui::TableNextColumn();
                    SelectableCellText("##ffile", t.cleanFilename);

                    ImGui::TableNextColumn();
                    SelectableCellText("##ffmt", t.format);

                    ImGui::TableNextColumn();
                    SelectableCellText("##fst", t.isDownloaded ? T(en, "Скачано", "Downloaded") : T(en, "Не скачано", "Not downloaded"), t.isDownloaded ? &okCol : &mutedCol);

                    ImGui::TableNextColumn();
                    SelectableCellText("##fsrc", t.sourceLabel);

                    ImGui::TableNextColumn();
                    if (isCurrentPlaying) PushAccentButtonColors();
                    else PushSecondaryButtonColors(state.isDarkTheme);
                    if (CenteredButton(isCurrentPlaying ? T(en, "Пауза##fplay", "Pause##fplay") : T(en, "Слушать##fplay", "Play##fplay"), ImVec2(90.0f, 34.0f))) {
                        if (isThisTrack) {
                            state.player.togglePlayPause();
                        } else {
                            PlayTrack(state, t);
                        }
                    }
                    ImGui::PopStyleColor(4);
                    ImGui::SameLine();

                    if (t.isDownloaded) {
                        PushSecondaryButtonColors(state.isDarkTheme);
                    } else {
                        PushAccentButtonColors();
                    }
                    if (CenteredButton(t.isDownloaded ? T(en, "Повторно##fdl", "Re-download##fdl") : T(en, "Скачать##fdl", "Download##fdl"), ImVec2(110.0f, 34.0f))) {
                        DownloadTrackToDir(state, t, state.favoritesDir, true);
                    }
                    ImGui::PopStyleColor(4);
                    ImGui::SameLine();

                    PushSecondaryButtonColors(state.isDarkTheme);
                    if (CenteredButton(T(en, "Убрать##frem", "Remove##frem"), ImVec2(76.0f, 34.0f))) {
                        ToggleFavorite(state, t);
                    }
                    ImGui::PopStyleColor(4);

                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndChild();
        } else if (state.activeTab == 2) {
            // Wave Tab (Shazam Top 200 + Auto Full-Track Resolution)
            std::vector<muzeon::TrackMetadata> waveSnapshot;
            {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                waveSnapshot = state.waveTracks;
            }
            int resolvedWaveCount = 0;
            for (const auto& wt : waveSnapshot) {
                if (!wt.streamUrl.empty()) ++resolvedWaveCount;
            }

            const char* waveRegionsRu[] = {
                "Shazam Мир (Top 200)",
                "Shazam Россия (Top 200)",
                "Shazam США (Top 200)"
            };
            const char* waveRegionsEn[] = {
                "Shazam World (Top 200)",
                "Shazam Russia (Top 200)",
                "Shazam USA (Top 200)"
            };
            if (CenteredComboBox("##wave_region", &state.waveRegionIdx, en ? waveRegionsEn : waveRegionsRu, 3, ImVec2(228.0f, 38.0f), state.isDarkTheme)) {
                TriggerWaveLoad(state);
            }

            ImGui::SameLine();
            PushAccentButtonColors();
            const bool waveBusy = state.isWaveBusy.load();
            if (CenteredButton(waveBusy ? T(en, "Загрузка...##wave_ref", "Loading...##wave_ref") : T(en, "Обновить волну##wave_ref", "Refresh Wave##wave_ref"), ImVec2(158.0f, 38.0f)) && !waveBusy) {
                TriggerWaveLoad(state);
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine();
            PushSecondaryButtonColors(state.isDarkTheme);
            const bool waveBatchBusy = state.isWaveBatchResolving.load();
            if (CenteredButton(waveBatchBusy ? T(en, "Поиск полных...##wave_batch", "Resolving...##wave_batch") : T(en, "Найти полные (+20)##wave_batch", "Find Full (+20)##wave_batch"), ImVec2(174.0f, 38.0f)) && !waveBusy && !waveBatchBusy) {
                StartWaveBackgroundPreResolve(state, state.waveGenSeq.load(), 20);
            }
            ImGui::SameLine();
            if (CenteredButton(T(en, "Открыть папку##wave_open", "Open Folder##wave_open"), ImVec2(138.0f, 38.0f))) {
                OpenFolderInExplorer(state.downloadDir);
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine();
            DrawSortToggleButton(state);

            const auto visibleWaveIdx = BuildFilteredSortedTrackIndices(waveSnapshot, activeFilterTokens, activeSortMode, false);
            DrawSortFilterBar(state, visibleWaveIdx.size(), waveSnapshot.size(), true);

            ImGui::TextDisabled(
                T(en, "Чарт Shazam Top 200 · Автопоиск полных версий без 30-сек тизеров (готово %d из %zu)",
                      "Shazam Top 200 Chart · Auto matching full tracks (no 30s teasers) · Ready %d of %zu"),
                resolvedWaveCount, waveSnapshot.size()
            );

            const float wavePaneH = std::max(140.0f, ImGui::GetContentRegionAvail().y - playerReserve);
            ImGui::BeginChild("WavePane", ImVec2(0, wavePaneH), true);
            if (waveSnapshot.empty()) {
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 24.0f);
                ImGui::TextDisabled("%s", waveBusy
                    ? T(en, "Загрузка чарта Shazam Top 200...", "Loading Shazam Top 200 chart...")
                    : T(en, "Нажмите «Обновить волну», чтобы загрузить актуальный чарт треков и подобрать полные версии.",
                            "Click «Refresh Wave» to load the live chart and match full tracks."));
            } else if (ImGui::BeginTable("WaveTable", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 46.0f);
                ImGui::TableSetupColumn(T(en, "Трек и метаданные", "Track & Metadata"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Время", "Duration"), ImGuiTableColumnFlags_WidthFixed, 70.0f);
                ImGui::TableSetupColumn(T(en, "Полная версия", "Full Version"), ImGuiTableColumnFlags_WidthFixed, 186.0f);
                ImGui::TableSetupColumn(T(en, "Действия", "Actions"), ImGuiTableColumnFlags_WidthFixed, 276.0f);
                ImGui::TableHeadersRow();

                for (size_t rowPos = 0; rowPos < visibleWaveIdx.size(); ++rowPos) {
                    const size_t i = visibleWaveIdx[rowPos];
                    const auto& t = waveSnapshot[i];
                    const bool isResolved = !t.streamUrl.empty();
                    const bool isResolving = (t.waveResolveState == 1);
                    const bool isNotFound = (t.waveResolveState == -1 && !isResolved);

                    const bool isThisTrack = state.hasCurrentTrack &&
                                             (activePlayingId == t.id) &&
                                             (!t.streamUrl.empty() && activeStreamUrl == t.streamUrl);
                    const bool isCurrentPlaying = isThisTrack && playerPlaying;
                    const bool isFav = isResolved && IsTrackFavorite(favoritesSnapshot, t);

                    ImGui::TableNextRow(ImGuiTableRowFlags_None, 52.0f);
                    ImGui::PushID(static_cast<int>(i));

                    const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
                    const ImVec4 okCol = state.isDarkTheme
                        ? ImVec4(0.18f, 0.86f, 0.28f, 1.0f)
                        : ImVec4(0.04f, 0.55f, 0.08f, 1.0f);
                    const ImVec4 warnCol = state.isDarkTheme
                        ? ImVec4(0.95f, 0.72f, 0.22f, 1.0f)
                        : ImVec4(0.75f, 0.45f, 0.04f, 1.0f);

                    ImGui::TableNextColumn();
                    SelectableCellText("##rank", std::to_string(t.chartRank > 0 ? t.chartRank : static_cast<int>(i + 1)), &mutedCol);

                    ImGui::TableNextColumn();
                    SelectableCellText("##wtrk", t.artist + " — " + t.title);

                    ImGui::TableNextColumn();
                    SelectableCellText("##wdur", FormatDurationCol(t.durationSec), &mutedCol);

                    ImGui::TableNextColumn();
                    if (isResolved) {
                        SelectableCellText("##wsrc", t.sourceLabel, &okCol);
                    } else if (isResolving) {
                        SelectableCellText("##wsrc", T(en, "Поиск полной...", "Finding full..."), &warnCol);
                    } else if (isNotFound) {
                        SelectableCellText("##wsrc", T(en, "Не найдена (повтор)", "Not found (retry)"), &mutedCol);
                    } else {
                        SelectableCellText("##wsrc", T(en, "Нажмите для поиска", "Click to resolve"), &mutedCol);
                    }

                    ImGui::TableNextColumn();
                    {
                        const ImVec2 hPos = ImGui::GetCursorScreenPos();
                        PushSecondaryButtonColors(state.isDarkTheme);
                        if (CenteredButton("##wfav", ImVec2(38.0f, 34.0f))) {
                            if (isResolved) {
                                ToggleFavorite(state, t);
                            } else if (!isResolving) {
                                ResolveWaveTrackAsync(state, t.id, WaveTrackAction::Favorite);
                            }
                        }
                        ImGui::PopStyleColor(4);
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s", isFav
                                ? T(en, "Убрать из избранного", "Remove from Favorites")
                                : T(en, "Найти полную версию и добавить в избранное", "Resolve full track and add to Favorites"));
                        }
                        const ImU32 heartCol = isFav
                            ? IM_COL32(18, 212, 0, 255)
                            : (state.isDarkTheme ? IM_COL32(158, 172, 178, 255) : IM_COL32(95, 108, 118, 255));
                        DrawHeartIcon(ImGui::GetWindowDrawList(), ImVec2(hPos.x + 19.0f, hPos.y + 16.0f), 8.2f, isFav, heartCol);
                    }
                    ImGui::SameLine();

                    if (isCurrentPlaying) PushAccentButtonColors();
                    else PushSecondaryButtonColors(state.isDarkTheme);
                    const char* playBtnText = isResolving
                        ? T(en, "Поиск...##wplay", "Finding...##wplay")
                        : (isCurrentPlaying ? T(en, "Пауза##wplay", "Pause##wplay") : T(en, "Слушать##wplay", "Play##wplay"));
                    if (CenteredButton(playBtnText, ImVec2(98.0f, 34.0f)) && !isResolving) {
                        if (isThisTrack) {
                            state.player.togglePlayPause();
                        } else if (isResolved) {
                            PlayTrack(state, t);
                        } else {
                            ResolveWaveTrackAsync(state, t.id, WaveTrackAction::Play);
                        }
                    }
                    ImGui::PopStyleColor(4);

                    ImGui::SameLine();
                    PushAccentButtonColors();
                    if (CenteredButton(T(en, "Скачать##wdl", "Download##wdl"), ImVec2(104.0f, 34.0f)) && !isResolving) {
                        if (isResolved) {
                            DownloadTrackToDir(state, t, state.downloadDir, false);
                        } else {
                            ResolveWaveTrackAsync(state, t.id, WaveTrackAction::Download);
                        }
                    }
                    ImGui::PopStyleColor(4);

                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndChild();
        } else if (state.activeTab == 3) {
            // Lyrics Search Tab
            ImGui::BeginChild("LyricsInputCard", ImVec2(0, 196.0f), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::TextUnformatted(T(en,
                "Поиск трека по тексту песни (Genius, LRCLib и открытые базы текстов):",
                "Find song by lyrics (Genius, LRCLib and open lyrics databases):"));
            ImGui::InputTextMultiline(
                "##lyrics",
                state.lyricsBuf,
                sizeof(state.lyricsBuf),
                ImVec2(-1.0f, 76.0f)
            );

            const bool lyrBusy = state.isLyricsBusy.load();
            PushAccentButtonColors();
            if (CenteredButton(lyrBusy ? T(en, "Идёт поиск...##lyr_go", "Searching...##lyr_go") : T(en, "Найти песню по тексту##lyr_go", "Find Song by Lyrics##lyr_go"), ImVec2(230.0f, 36.0f)) && !lyrBusy) {
                TriggerLyricsSearch(state);
            }
            ImGui::PopStyleColor(4);
            ImGui::SameLine();
            PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Очистить##lyr_clr", "Clear##lyr_clr"), ImVec2(110.0f, 36.0f))) {
                state.lyricsBuf[0] = '\0';
                std::lock_guard<std::mutex> lock(state.dataMutex);
                state.lyricsCandidates.clear();
            }
            ImGui::PopStyleColor(4);
            ImGui::SameLine();
            ImGui::TextDisabled("%s", T(en,
                "Подсказка: вставьте 1-2 строчки из куплета или припева на русском или английском",
                "Tip: paste 1-2 lines from the verse or chorus in any language"));
            ImGui::EndChild();

            std::vector<muzeon::LyricsCandidate> candsCopy;
            {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                candsCopy = state.lyricsCandidates;
            }
            const float lyricsPaneH = std::max(140.0f, ImGui::GetContentRegionAvail().y - playerReserve);
            ImGui::BeginChild("LyricsResults", ImVec2(0, lyricsPaneH), true);
            if (candsCopy.empty()) {
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 20.0f);
                ImGui::TextDisabled("%s", T(en,
                    "Здесь появятся найденные композиции. Нажмите «Найти полный трек», чтобы сразу загрузить аудиофайлы.",
                    "Matched songs will appear here. Click \"Find Full Track\" to search and download audio."));
            } else if (ImGui::BeginTable("LyricsTable", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupColumn(T(en, "Исполнитель и название", "Artist & Title"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Альбом", "Album"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Время", "Duration"), ImGuiTableColumnFlags_WidthFixed, 72.0f);
                ImGui::TableSetupColumn(T(en, "Источник", "Source"), ImGuiTableColumnFlags_WidthFixed, 120.0f);
                ImGui::TableSetupColumn(T(en, "Действия", "Actions"), ImGuiTableColumnFlags_WidthFixed, 296.0f);
                ImGui::TableHeadersRow();

                for (size_t i = 0; i < candsCopy.size(); ++i) {
                    const auto& c = candsCopy[i];
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, 50.0f);
                    ImGui::PushID(static_cast<int>(i));

                    const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);

                    ImGui::TableNextColumn();
                    SelectableCellText("##ltrk", c.artist + " — " + c.title);

                    ImGui::TableNextColumn();
                    SelectableCellText("##lalb", c.album, &mutedCol);

                    ImGui::TableNextColumn();
                    SelectableCellText("##ldur", FormatDurationCol(c.durationSec), &mutedCol);

                    ImGui::TableNextColumn();
                    SelectableCellText("##lnote", c.note);

                    ImGui::TableNextColumn();
                    PushAccentButtonColors();
                    if (CenteredButton(T(en, "Найти полный трек##lfull", "Find Full Track##lfull"), ImVec2(174.0f, 34.0f))) {
                        snprintf(state.searchBuf, sizeof(state.searchBuf), "%s", c.searchQuery.c_str());
                        state.searchMode = muzeon::SearchMode::FullTrack;
                        state.entityMode = muzeon::EntityMode::Tracks;
                        if (state.formatIdx == 0) state.formatIdx = 1;
                        state.activeTab = 0;
                        TriggerSearch(state);
                    }
                    ImGui::PopStyleColor(4);
                    ImGui::SameLine();
                    PushSecondaryButtonColors(state.isDarkTheme);
                    if (CenteredButton(T(en, "Превью##lprev", "Preview##lprev"), ImVec2(102.0f, 34.0f))) {
                        snprintf(state.searchBuf, sizeof(state.searchBuf), "%s", c.searchQuery.c_str());
                        state.searchMode = muzeon::SearchMode::Preview;
                        state.entityMode = muzeon::EntityMode::Tracks;
                        state.formatIdx = 0;
                        state.activeTab = 0;
                        TriggerSearch(state);
                    }
                    ImGui::PopStyleColor(4);

                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndChild();
        } else if (state.activeTab == 4) {
            // Normalizer Tab
            ImGui::BeginChild("SanitizeTopCard", ImVec2(0, 142.0f), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::TextUnformatted(T(en,
                "Укажите папку с аудиофайлами — нормалайзер удалит рекламные ссылки из имён и тегов и сохранит копии в подпапку «Очищенные»:",
                "Choose an audio folder — Normalizer removes ad links from filenames and tags and saves clean copies to the «Cleaned» subfolder:"));

            ImGui::SetNextItemWidth(430.0f);
            if (ImGui::InputText("##sanFolder", state.sanFolderBuf, sizeof(state.sanFolderBuf), ImGuiInputTextFlags_EnterReturnsTrue)) {
                ScanSanitizerFolder(state);
            }
            ImGui::SameLine();
            PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Выбрать папку...##san_pick", "Browse...##san_pick"), ImVec2(154.0f, 38.0f))) {
                const std::wstring picked = PickFolderDialog(hwnd, en ? L"Select music folder" : L"Выберите папку с музыкой");
                if (!picked.empty()) {
                    snprintf(state.sanFolderBuf, sizeof(state.sanFolderBuf), "%s", WideToUtf8(picked).c_str());
                    ScanSanitizerFolder(state);
                }
            }
            ImGui::SameLine();
            if (CenteredButton(T(en, "Сканировать##san_scan", "Scan##san_scan"), ImVec2(122.0f, 38.0f))) {
                ScanSanitizerFolder(state);
            }
            ImGui::PopStyleColor(4);
            ImGui::SameLine();
            PushAccentButtonColors();
            if (CenteredButton(T(en, "Очистить и сохранить в «Очищенные»##san_run", "Clean & Save to «Cleaned»##san_run"), ImVec2(288.0f, 38.0f))) {
                ExecuteFolderSanitizeCopy(state);
            }
            ImGui::PopStyleColor(4);
            ImGui::SameLine();
            PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Открыть «Очищенные»##san_open", "Open «Cleaned»##san_open"), ImVec2(182.0f, 38.0f))) {
                const std::wstring baseDir = muzeon::HttpClient::utf8ToWide(state.sanFolderBuf);
                if (!baseDir.empty()) {
                    OpenFolderInExplorer(GetSanitizerOutputDir(fs::path(baseDir), state.isEnglish).wstring());
                }
            }
            ImGui::PopStyleColor(4);
            if (!state.sanOutputDirUtf8.empty()) {
                ImGui::TextDisabled(T(en, "Целевая подпапка: %s", "Output subfolder: %s"), state.sanOutputDirUtf8.c_str());
            }
            ImGui::EndChild();

            std::vector<FolderSanitizeEntry> sanCopy;
            std::string sanOutDirCopy;
            {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                sanCopy = state.sanFiles;
                sanOutDirCopy = state.sanOutputDirUtf8;
            }

            const float availH = std::max(240.0f, ImGui::GetContentRegionAvail().y - playerReserve);
            const float topPaneH = std::floor((availH - 8.0f) * 0.50f);
            const float botPaneH = std::max(120.0f, availH - topPaneH - 8.0f);

            ImGui::BeginChild("SanitizePane", ImVec2(0, topPaneH), true);
            if (sanCopy.empty()) {
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 16.0f);
                ImGui::TextDisabled("%s", T(en,
                    "В выбранной папке пока не найдено аудиофайлов (.mp3, .flac, .wav, .ogg, .m4a, .wma). Выберите папку сверху и нажмите «Сканировать».",
                    "No audio files found in the selected folder (.mp3, .flac, .wav, .ogg, .m4a, .wma). Choose a folder above and click Scan."));
            } else if (ImGui::BeginTable("SanitizeFolderTable", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupColumn(T(en, "Исходное имя файла", "Original Filename"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Очищенное имя (по файлу)", "Cleaned Filename"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Удалённая реклама / метки", "Removed Ads / Tags"), ImGuiTableColumnFlags_WidthFixed, 240.0f);
                ImGui::TableSetupColumn(T(en, "Статус", "Status"), ImGuiTableColumnFlags_WidthFixed, 128.0f);
                ImGui::TableHeadersRow();

                for (size_t i = 0; i < sanCopy.size(); ++i) {
                    const auto& item = sanCopy[i];
                    const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
                    const ImVec4 okCol(0.071f, 0.720f, 0.000f, 1.0f);
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, 38.0f);
                    ImGui::PushID(static_cast<int>(i));

                    ImGui::TableNextColumn();
                    SelectableCellText("##sorig", item.originalName);

                    ImGui::TableNextColumn();
                    SelectableCellText("##scln", item.cleanedName, &okCol);

                    ImGui::TableNextColumn();
                    SelectableCellText("##srem", item.removedSummary, &mutedCol);

                    ImGui::TableNextColumn();
                    if (item.copied) {
                        SelectableCellText("##sst", T(en, "Сохранено", "Saved"), &okCol);
                    } else {
                        SelectableCellText("##sst", item.willChange ? T(en, "Будет очищено", "Will Clean") : T(en, "Готово к копии", "Ready to Copy"), &mutedCol);
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndChild();

            ImGui::BeginChild("SanitizeMetaPane", ImVec2(0, botPaneH), true);
            int withTagsCount = 0;
            int adTagsCount = 0;
            int strangeCount = 0;
            for (const auto& item : sanCopy) {
                if (item.tagInfo.hasUsableMetadata) ++withTagsCount;
                if (item.tagInfo.tagsHadAds) ++adTagsCount;
                if (item.hasStrangeName) ++strangeCount;
            }

            ImGui::TextUnformatted(T(en, "Лечение метаданных (реклама в тегах удаляется всегда)", "Metadata Healing (tag ads are always stripped)"));
            ImGui::SameLine();
            ImGui::TextDisabled(T(en, "· Теги: %d · Реклама: %d · Странные: %d", "· Tags: %d · Ads: %d · Strange: %d"), withTagsCount, adTagsCount, strangeCount);

            int batchMode = -1;
            if (!sanCopy.empty()) {
                const float btnW1 = 152.0f;
                const float btnW2 = 114.0f;
                const float btnW3 = 136.0f;
                const float totalBtnsW = btnW1 + btnW2 + btnW3 + 16.0f;
                const float availW = ImGui::GetContentRegionAvail().x;
                if (availW > totalBtnsW + 8.0f) {
                    ImGui::SameLine(ImGui::GetCursorPosX() + availW - totalBtnsW);
                }
                PushSecondaryButtonColors(state.isDarkTheme);
                if (CenteredButton(T(en, "Теги для странных##sb0", "Tags for Strange##sb0"), ImVec2(btnW1, 28.0f))) batchMode = 0;
                ImGui::SameLine();
                if (CenteredButton(T(en, "Все по тегам##sb1", "All from Tags##sb1"), ImVec2(btnW2, 28.0f))) batchMode = 1;
                ImGui::SameLine();
                if (CenteredButton(T(en, "По имени файла##sb2", "By Filename##sb2"), ImVec2(btnW3, 28.0f))) batchMode = 2;
                ImGui::PopStyleColor(4);
            }

            int toggleRowIdx = -1;
            bool toggleUseTags = false;

            if (sanCopy.empty()) {
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10.0f);
                ImGui::TextDisabled("%s", T(en,
                    "Здесь отобразятся теги аудиофайлов (Исполнитель / Название / Альбом) и возможность переименовать файлы со странными именами по метаданным.",
                    "Audio tags (Artist / Title / Album) and options to rename poorly named files using metadata will appear here."));
            } else if (ImGui::BeginTable("MetadataHealTable", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupColumn(T(en, "Файл", "File"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Метаданные (очищенные от рекламы)", "Cleaned Metadata"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Итоговое имя при сохранении", "Target Output Filename"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Источник имени", "Name Source"), ImGuiTableColumnFlags_WidthFixed, 224.0f);
                ImGui::TableHeadersRow();

                for (size_t i = 0; i < sanCopy.size(); ++i) {
                    const auto& item = sanCopy[i];
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, 38.0f);
                    ImGui::PushID(static_cast<int>(i));

                    const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
                    const ImVec4 okCol = state.isDarkTheme
                        ? ImVec4(0.071f, 0.780f, 0.000f, 1.0f)
                        : ImVec4(0.039f, 0.560f, 0.000f, 1.0f);
                    const ImVec4 warnCol = state.isDarkTheme
                        ? ImVec4(0.95f, 0.65f, 0.20f, 1.0f)
                        : ImVec4(0.72f, 0.43f, 0.02f, 1.0f);

                    ImGui::TableNextColumn();
                    SelectableCellText(
                        "##morig",
                        item.originalName,
                        item.hasStrangeName ? &warnCol : nullptr,
                        item.hasStrangeName ? T(en, "Обнаружено странное/нечитаемое имя файла", "Suspicious or unreadable filename detected") : nullptr
                    );

                    ImGui::TableNextColumn();
                    if (item.tagInfo.hasUsableMetadata) {
                        std::string metaDisp = item.tagInfo.cleanArtist.empty()
                            ? item.tagInfo.cleanTitle
                            : (item.tagInfo.cleanArtist + " — " + item.tagInfo.cleanTitle);
                        if (item.tagInfo.tagsHadAds) {
                            metaDisp += T(en, "  [реклама удалена]", "  [ads removed]");
                        }
                        std::string tip;
                        if (item.tagInfo.tagsHadAds && !item.tagInfo.removedTagAds.empty()) {
                            tip = T(en, "Удалено из тегов:\n", "Removed from tags:\n");
                            for (const auto& r : item.tagInfo.removedTagAds) {
                                tip += "• " + r + "\n";
                            }
                        }
                        SelectableCellText("##mmeta", metaDisp, nullptr, tip.empty() ? nullptr : tip.c_str());
                    } else if (item.tagInfo.tagsHadAds) {
                        SelectableCellText("##mmeta", T(en, "Реклама в тегах будет удалена", "Tag ads will be stripped"), &okCol);
                    } else {
                        SelectableCellText("##mmeta", T(en, "Метаданные не найдены", "No metadata found"), &mutedCol);
                    }

                    ImGui::TableNextColumn();
                    const std::string& targetDisp = item.finalTargetName.empty() ? item.cleanedName : item.finalTargetName;
                    SelectableCellText("##mtgt", targetDisp, &okCol);

                    ImGui::TableNextColumn();
                    if (item.tagInfo.hasUsableMetadata) {
                        if (!item.useMetadataName) PushAccentButtonColors();
                        else PushSecondaryButtonColors(state.isDarkTheme);
                        if (CenteredButton(T(en, "Имя файла##mfn", "Filename##mfn"), ImVec2(102.0f, 28.0f))) {
                            toggleRowIdx = static_cast<int>(i);
                            toggleUseTags = false;
                        }
                        ImGui::PopStyleColor(4);

                        ImGui::SameLine();
                        if (item.useMetadataName) PushAccentButtonColors();
                        else PushSecondaryButtonColors(state.isDarkTheme);
                        if (CenteredButton(T(en, "Из тегов##mtg", "From Tags##mtg"), ImVec2(102.0f, 28.0f))) {
                            toggleRowIdx = static_cast<int>(i);
                            toggleUseTags = true;
                        }
                        ImGui::PopStyleColor(4);
                    } else {
                        ImGui::TextDisabled("%s", item.tagInfo.tagsHadAds ? T(en, "Очистка тегов", "Clean tags") : "—");
                    }

                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndChild();

            if (batchMode >= 0 || toggleRowIdx >= 0) {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                if (batchMode == 0) {
                    for (auto& e : state.sanFiles) {
                        e.useMetadataName = (e.hasStrangeName && e.tagInfo.hasUsableMetadata);
                    }
                } else if (batchMode == 1) {
                    for (auto& e : state.sanFiles) {
                        e.useMetadataName = e.tagInfo.hasUsableMetadata;
                    }
                } else if (batchMode == 2) {
                    for (auto& e : state.sanFiles) {
                        e.useMetadataName = false;
                    }
                } else if (toggleRowIdx >= 0 && static_cast<size_t>(toggleRowIdx) < state.sanFiles.size()) {
                    state.sanFiles[static_cast<size_t>(toggleRowIdx)].useMetadataName = toggleUseTags;
                }
                if (!sanOutDirCopy.empty()) {
                    DeduplicateFolderTargetNames(state.sanFiles, fs::path(muzeon::HttpClient::utf8ToWide(sanOutDirCopy)));
                }
            }
        } else if (state.activeTab == 5) {
            ImGui::TextDisabled("%s", T(en,
                "Утилита: вставьте ссылку на трек/плейлист SoundCloud, zaycev.net, muzritm.top, archive.org/details/... или музыкальную страницу, чтобы извлечь аудио.",
                "Paste a SoundCloud, zaycev.net, muzritm.top, archive.org/details/... link, or any music page URL to extract audio."));
            auto runBrowserOpen = [&]() {
                auto ctrl = state.searchCtrl;
                const std::string targetUrl = state.browserUrlBuf;
                const bool eng = state.isEnglish;
                state.browser.navigate(targetUrl);
                {
                    std::lock_guard<std::mutex> l(state.dataMutex);
                    state.statusMessage = T(eng, "Разбор страницы...", "Parsing page...");
                }
                const auto rules = state.customRules;
                std::thread([&state, ctrl, targetUrl, rules, eng]() {
                    std::string pageTitle, err;
                    auto found = muzeon::WebBrowserHost::parsePageAudioLinks(targetUrl, rules, pageTitle, err);
                    std::lock_guard<std::mutex> guardLock(ctrl->m);
                    if (ctrl->destroyed || ctrl->shuttingDown.load()) return;
                    std::lock_guard<std::mutex> l(state.dataMutex);
                    if (!found.empty()) {
                        state.detectedBrowserTracks = std::move(found);
                        state.statusMessage = T(eng, "Найдено аудиоссылок на странице: ", "Audio links found: ") + std::to_string(state.detectedBrowserTracks.size());
                    } else if (!err.empty()) {
                        state.statusMessage = T(eng, "Ошибка страницы: ", "Page error: ") + err;
                    } else {
                        state.statusMessage = T(eng, "На странице не найдено прямых аудиофайлов: ", "No direct audio files found: ") + pageTitle;
                    }
                }).detach();
            };

            ImGui::SetNextItemWidth(560.0f);
            if (ImGui::InputText("##url", state.browserUrlBuf, sizeof(state.browserUrlBuf), ImGuiInputTextFlags_EnterReturnsTrue)) {
                runBrowserOpen();
            }
            ImGui::SameLine();
            PushAccentButtonColors();
            if (CenteredButton(T(en, "Извлечь аудио со страницы##url_go", "Extract Audio from URL##url_go"), ImVec2(230.0f, 38.0f))) runBrowserOpen();
            ImGui::PopStyleColor(4);
            ImGui::SameLine();
            DrawSortToggleButton(state);

            std::vector<muzeon::TrackMetadata> browserCopy;
            {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                browserCopy = state.detectedBrowserTracks;
            }
            const auto visibleBrowserIdx = BuildFilteredSortedTrackIndices(browserCopy, activeFilterTokens, activeSortMode);
            DrawSortFilterBar(state, visibleBrowserIdx.size(), browserCopy.size(), true);

            const float browserPaneH = std::max(140.0f, ImGui::GetContentRegionAvail().y - playerReserve);
            RECT clientRect{};
            GetClientRect(hwnd, &clientRect);
            if (state.browser.hasNativeWebView()) {
                const int webTop = state.showTableFilter ? 188 : 142;
                RECT webRect{
                    16,
                    webTop,
                    clientRect.right - 360,
                    clientRect.bottom - (state.hasCurrentTrack ? 114 : 20)
                };
                state.browser.setBounds(webRect);
                ImGui::SetCursorPos(ImVec2(static_cast<float>(clientRect.right - 348), static_cast<float>(webTop)));
                ImGui::BeginChild("BrowserSniffer", ImVec2(332.0f, browserPaneH), true);

                for (size_t rowPos = 0; rowPos < visibleBrowserIdx.size(); ++rowPos) {
                    const size_t i = visibleBrowserIdx[rowPos];
                    const auto& t = browserCopy[i];
                    const bool isFav = IsTrackFavorite(favoritesSnapshot, t);
                    ImGui::PushID(static_cast<int>(i));
                    const std::string displayTitle = (!t.artist.empty() && !t.title.empty())
                        ? (t.artist + " — " + t.title)
                        : t.cleanFilename;
                    const std::string titleLine = (t.durationSec > 0)
                        ? (displayTitle + "  [" + t.format + " · " + FormatDurationCol(t.durationSec) + "]")
                        : (displayTitle + "  [" + t.format + "]");
                    const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
                    SelectableCellText("##btitle", titleLine, nullptr, titleLine.c_str());
                    if (displayTitle != t.cleanFilename) {
                        SelectableCellText("##bfile", t.cleanFilename, &mutedCol, t.cleanFilename.c_str());
                    }
                    {
                        const ImVec2 hPos = ImGui::GetCursorScreenPos();
                        PushSecondaryButtonColors(state.isDarkTheme);
                        if (CenteredButton("##webfav", ImVec2(36.0f, 32.0f))) ToggleFavorite(state, t);
                        ImGui::PopStyleColor(4);
                        const ImU32 heartCol = isFav
                            ? IM_COL32(18, 212, 0, 255)
                            : (state.isDarkTheme ? IM_COL32(158, 172, 178, 255) : IM_COL32(95, 108, 118, 255));
                        DrawHeartIcon(ImGui::GetWindowDrawList(), ImVec2(hPos.x + 18.0f, hPos.y + 15.0f), 7.6f, isFav, heartCol);
                    }
                    ImGui::SameLine();
                    PushSecondaryButtonColors(state.isDarkTheme);
                    if (CenteredButton(T(en, "Слушать##wplay", "Play##wplay"), ImVec2(92.0f, 32.0f))) PlayTrack(state, t);
                    ImGui::PopStyleColor(4);
                    ImGui::SameLine();
                    PushAccentButtonColors();
                    if (CenteredButton(T(en, "Скачать##wdl", "Download##wdl"), ImVec2(98.0f, 32.0f))) DownloadTrackToDir(state, t, state.downloadDir, false);
                    ImGui::PopStyleColor(4);
                    ImGui::Separator();
                    ImGui::PopID();
                }
                ImGui::EndChild();
            } else {
                ImGui::BeginChild("BrowserSniffer", ImVec2(0, browserPaneH), true);
                if (browserCopy.empty()) {
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 20.0f);
                    ImGui::TextDisabled("%s", T(en,
                        "Вставьте ссылку на страницу с музыкой и нажмите «Извлечь аудио со страницы».",
                        "Paste a link to a music page and click \"Extract Audio from URL\"."));
                } else if (ImGui::BeginTable("BrowserTracksTable", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
                    ImGui::TableSetupColumn(T(en, "Трек и метаданные", "Track & Metadata"), ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn(T(en, "Имя файла", "Filename"), ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn(T(en, "Формат", "Format"), ImGuiTableColumnFlags_WidthFixed, 76.0f);
                    ImGui::TableSetupColumn(T(en, "Время", "Duration"), ImGuiTableColumnFlags_WidthFixed, 72.0f);
                    ImGui::TableSetupColumn(T(en, "Действия", "Actions"), ImGuiTableColumnFlags_WidthFixed, 276.0f);
                    ImGui::TableHeadersRow();

                    for (size_t rowPos = 0; rowPos < visibleBrowserIdx.size(); ++rowPos) {
                        const size_t i = visibleBrowserIdx[rowPos];
                        const auto& t = browserCopy[i];
                        const bool isThisTrack = state.hasCurrentTrack &&
                                                 (activePlayingId == t.id) &&
                                                 (activeStreamUrl == t.streamUrl);
                        const bool isCurrentPlaying = isThisTrack && playerPlaying;
                        const bool isFav = IsTrackFavorite(favoritesSnapshot, t);
                        const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);

                        ImGui::TableNextRow(ImGuiTableRowFlags_None, 52.0f);
                        ImGui::PushID(static_cast<int>(i));

                        const std::string displayTitle = (!t.artist.empty() && !t.title.empty())
                            ? (t.artist + " — " + t.title)
                            : t.cleanFilename;

                        ImGui::TableNextColumn();
                        SelectableCellText("##btitle", displayTitle);

                        ImGui::TableNextColumn();
                        SelectableCellText("##bfile", t.cleanFilename, &mutedCol);

                        ImGui::TableNextColumn();
                        SelectableCellText("##bfmt", t.format);

                        ImGui::TableNextColumn();
                        SelectableCellText("##bdur", FormatDurationCol(t.durationSec), &mutedCol);

                        ImGui::TableNextColumn();
                        {
                            const ImVec2 hPos = ImGui::GetCursorScreenPos();
                            PushSecondaryButtonColors(state.isDarkTheme);
                            if (CenteredButton("##webfav", ImVec2(38.0f, 34.0f))) ToggleFavorite(state, t);
                            ImGui::PopStyleColor(4);
                            const ImU32 heartCol = isFav
                                ? IM_COL32(18, 212, 0, 255)
                                : (state.isDarkTheme ? IM_COL32(158, 172, 178, 255) : IM_COL32(95, 108, 118, 255));
                            DrawHeartIcon(ImGui::GetWindowDrawList(), ImVec2(hPos.x + 19.0f, hPos.y + 16.0f), 8.2f, isFav, heartCol);
                        }
                        ImGui::SameLine();
                        if (isCurrentPlaying) PushAccentButtonColors();
                        else PushSecondaryButtonColors(state.isDarkTheme);
                        if (CenteredButton(isCurrentPlaying ? T(en, "Пауза##btplay", "Pause##btplay") : T(en, "Слушать##btplay", "Play##btplay"), ImVec2(98.0f, 34.0f))) {
                            if (isThisTrack) state.player.togglePlayPause();
                            else PlayTrack(state, t);
                        }
                        ImGui::PopStyleColor(4);
                        ImGui::SameLine();
                        PushAccentButtonColors();
                        if (CenteredButton(T(en, "Скачать##btdl", "Download##btdl"), ImVec2(104.0f, 34.0f))) {
                            DownloadTrackToDir(state, t, state.downloadDir, false);
                        }
                        ImGui::PopStyleColor(4);

                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
            }
        } else if (state.activeTab == 6) {
            // Audio Converter Tab
            const bool convBusy = state.isConverting.load();

            ImGui::BeginChild("ConvertTopCard", ImVec2(0, 210.0f), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::TextUnformatted(T(en,
                "Конвертер аудиофайлов: выберите папку и формат — готовые треки будут сохранены в отдельную подпапку внутри выбранной папки.",
                "Audio Converter: select a source folder and target format — converted tracks will be saved in a subfolder inside it."));

            ImGui::SetNextItemWidth(470.0f);
            if (ImGui::InputText("##convFolder", state.convFolderBuf, sizeof(state.convFolderBuf), ImGuiInputTextFlags_EnterReturnsTrue)) {
                ScanConverterFolder(state);
            }
            ImGui::SameLine();
            PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Выбрать папку...##conv_pick", "Browse...##conv_pick"), ImVec2(154.0f, 38.0f)) && !convBusy) {
                const std::wstring picked = PickFolderDialog(hwnd, en ? L"Select folder with music to convert" : L"Выберите папку с музыкой для конвертации");
                if (!picked.empty()) {
                    snprintf(state.convFolderBuf, sizeof(state.convFolderBuf), "%s", WideToUtf8(picked).c_str());
                    ScanConverterFolder(state);
                }
            }
            ImGui::SameLine();
            if (CenteredButton(T(en, "Сканировать##conv_scan", "Scan##conv_scan"), ImVec2(122.0f, 38.0f)) && !convBusy) {
                ScanConverterFolder(state);
            }
            ImGui::SameLine();
            if (CenteredButton(T(en, "Открыть папку вывода##conv_open", "Open Output Folder##conv_open"), ImVec2(182.0f, 38.0f))) {
                std::string outUtf8;
                {
                    std::lock_guard<std::mutex> lock(state.dataMutex);
                    outUtf8 = state.convOutputDirUtf8;
                }
                if (!outUtf8.empty()) {
                    OpenFolderInExplorer(muzeon::HttpClient::utf8ToWide(outUtf8));
                }
            }
            ImGui::PopStyleColor(4);

            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(T(en, "Формат:", "Format:"));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(132.0f);
            const char* convFormats[] = { "MP3", "M4A (AAC)", "WAV (PCM)", "WMA" };
            ImGui::BeginDisabled(convBusy);
            if (StyledCombo("##convFmt", &state.convFormatIdx, convFormats, 4, state.isDarkTheme)) {
                UpdateConverterTargetNames(state);
            }
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(T(en, "Битрейт:", "Bitrate:"));
            ImGui::SameLine();
            if (state.convFormatIdx == 2) {
                ImGui::BeginDisabled(true);
                ImGui::SetNextItemWidth(136.0f);
                const char* wavLabel[] = { T(en, "16-бит PCM", "16-bit PCM") };
                int zeroIdx = 0;
                StyledCombo("##convBrWav", &zeroIdx, wavLabel, 1, state.isDarkTheme);
                ImGui::EndDisabled();
            } else {
                ImGui::SetNextItemWidth(122.0f);
                const char* convBitrates[] = { "128 kbps", "192 kbps", "256 kbps", "320 kbps" };
                StyledCombo("##convBr", &state.convBitrateIdx, convBitrates, 4, state.isDarkTheme);
            }
            ImGui::SameLine();
            ImGui::Checkbox(T(en, "Переносить теги и обложку##conv_tags", "Preserve tags & cover##conv_tags"), &state.convPreserveTags);
            ImGui::SameLine();
            ImGui::Checkbox(T(en, "Пропускать уже готовые##conv_skip", "Skip existing##conv_skip"), &state.convSkipExisting);
            ImGui::EndDisabled();

            int convSelCount = 0;
            std::vector<FolderConvertEntry> convCopy;
            std::string convOutDirCopy;
            int doneCopy = 0;
            int totalCopy = 0;
            {
                std::lock_guard<std::mutex> lock(state.dataMutex);
                convCopy = state.convFiles;
                convOutDirCopy = state.convOutputDirUtf8;
                doneCopy = state.convProgressDone;
                totalCopy = state.convProgressTotal;
            }
            for (const auto& cf : convCopy) {
                if (cf.selected) ++convSelCount;
            }

            PushAccentButtonColors();
            const std::string convBtnText = convBusy
                ? (T(en, "Конвертация (", "Converting (") + std::to_string(doneCopy) + "/" + std::to_string(totalCopy) + ")...##conv_go")
                : (T(en, "Конвертировать выбранные (", "Convert Selected (") + std::to_string(convSelCount) + ")##conv_go");
            if (CenteredButton(convBtnText.c_str(), ImVec2(268.0f, 36.0f)) && !convBusy) {
                StartFolderConvert(state);
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine();
            PushSecondaryButtonColors(state.isDarkTheme);
            if (convBusy) {
                if (CenteredButton(T(en, "Отменить##conv_cancel", "Cancel##conv_cancel"), ImVec2(106.0f, 36.0f))) {
                    state.convCancelRequested.store(true);
                }
                ImGui::SameLine();
            } else {
                if (CenteredButton(T(en, "Выбрать все##conv_all", "Select All##conv_all"), ImVec2(114.0f, 36.0f))) {
                    std::lock_guard<std::mutex> lock(state.dataMutex);
                    for (auto& cf : state.convFiles) cf.selected = true;
                }
                ImGui::SameLine();
                if (CenteredButton(T(en, "Снять все##conv_none", "Deselect All##conv_none"), ImVec2(108.0f, 36.0f))) {
                    std::lock_guard<std::mutex> lock(state.dataMutex);
                    for (auto& cf : state.convFiles) cf.selected = false;
                }
                ImGui::SameLine();
            }
            ImGui::PopStyleColor(4);

            if (!convOutDirCopy.empty()) {
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled(T(en, "Папка результатов: %s", "Output folder: %s"), convOutDirCopy.c_str());
            }
            ImGui::EndChild();

            const float convPaneH = std::max(140.0f, ImGui::GetContentRegionAvail().y - playerReserve);
            ImGui::BeginChild("ConvertPane", ImVec2(0, convPaneH), true);
            if (convCopy.empty()) {
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 20.0f);
                ImGui::TextDisabled("%s", T(en,
                    "В выбранной папке не найдено аудиофайлов (.mp3, .m4a, .flac, .wav, .ogg, .wma). Выберите папку сверху и нажмите «Сканировать».",
                    "No audio files found in the selected folder (.mp3, .m4a, .flac, .wav, .ogg, .wma). Choose a folder above and click Scan."));
            } else if (ImGui::BeginTable("ConvertTable", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupColumn(T(en, "Выбор", "Sel"), ImGuiTableColumnFlags_WidthFixed, 54.0f);
                ImGui::TableSetupColumn(T(en, "Исходный файл", "Source File"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Исх. формат", "Src Format"), ImGuiTableColumnFlags_WidthFixed, 102.0f);
                ImGui::TableSetupColumn(T(en, "Размер", "Size"), ImGuiTableColumnFlags_WidthFixed, 88.0f);
                ImGui::TableSetupColumn(T(en, "Итоговый файл", "Output File"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T(en, "Статус", "Status"), ImGuiTableColumnFlags_WidthFixed, 178.0f);
                ImGui::TableHeadersRow();

                for (size_t i = 0; i < convCopy.size(); ++i) {
                    const auto& item = convCopy[i];
                    const ImVec4 mutedCol = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
                    const ImVec4 okCol = state.isDarkTheme
                        ? ImVec4(0.071f, 0.780f, 0.000f, 1.0f)
                        : ImVec4(0.039f, 0.560f, 0.000f, 1.0f);
                    const ImVec4 runCol = state.isDarkTheme
                        ? ImVec4(0.95f, 0.65f, 0.20f, 1.0f)
                        : ImVec4(0.72f, 0.43f, 0.02f, 1.0f);
                    const ImVec4 errCol = state.isDarkTheme
                        ? ImVec4(0.94f, 0.27f, 0.27f, 1.0f)
                        : ImVec4(0.78f, 0.16f, 0.16f, 1.0f);

                    ImGui::TableNextRow(ImGuiTableRowFlags_None, 42.0f);
                    ImGui::PushID(static_cast<int>(i));

                    ImGui::TableNextColumn();
                    bool sel = item.selected;
                    ImGui::BeginDisabled(convBusy);
                    if (ImGui::Checkbox("##csel", &sel)) {
                        std::lock_guard<std::mutex> lock(state.dataMutex);
                        if (i < state.convFiles.size()) state.convFiles[i].selected = sel;
                    }
                    ImGui::EndDisabled();

                    ImGui::TableNextColumn();
                    SelectableCellText("##csrc", item.originalName);

                    ImGui::TableNextColumn();
                    SelectableCellText("##cfmt", item.srcFormat, &mutedCol);

                    ImGui::TableNextColumn();
                    SelectableCellText("##csz", FormatFileSize(item.sizeBytes, en), &mutedCol);

                    ImGui::TableNextColumn();
                    SelectableCellText("##ctgt", item.targetName, &okCol);

                    ImGui::TableNextColumn();
                    const ImVec4* stCol = &mutedCol;
                    if (item.statusState == 1) stCol = &runCol;
                    else if (item.statusState == 2 || item.statusState == 3) stCol = &okCol;
                    else if (item.statusState < 0) stCol = &errCol;
                    SelectableCellText("##cst", item.statusText, stCol, item.statusText.c_str());

                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndChild();
        }

        // Bottom Integrated Audio Player
        if (state.hasCurrentTrack) {
            ImGui::BeginChild("PlayerBar", ImVec2(0, 96.0f), false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 pMin = ImGui::GetWindowPos();
            const ImVec2 pSize = ImGui::GetWindowSize();
            const ImVec2 pMax(pMin.x + pSize.x, pMin.y + pSize.y);

            const bool dark = state.isDarkTheme;
            const ImU32 cardBg = dark ? IM_COL32(20, 26, 28, 252) : IM_COL32(255, 255, 255, 252);
            const ImU32 cardBorder = dark ? IM_COL32(38, 50, 54, 255) : IM_COL32(201, 213, 206, 255);
            const ImU32 railCol = dark ? IM_COL32(52, 65, 69, 255) : IM_COL32(215, 226, 220, 255);
            const ImU32 titleCol = dark ? IM_COL32(248, 250, 252, 255) : IM_COL32(17, 24, 39, 255);
            const ImU32 mutedCol = dark ? IM_COL32(156, 170, 174, 255) : IM_COL32(91, 104, 117, 255);
            const ImU32 iconCol = dark ? IM_COL32(218, 226, 232, 255) : IM_COL32(30, 41, 59, 255);
            const ImU32 hoverCircleCol = dark ? IM_COL32(255, 255, 255, 22) : IM_COL32(17, 24, 39, 16);
            const ImU32 accentCol = IM_COL32(18, 212, 0, 255);
            const ImU32 accentHoverCol = IM_COL32(26, 235, 6, 255);
            const ImU32 darkOnAccent = IM_COL32(7, 18, 4, 255);

            dl->AddRectFilled(pMin, pMax, cardBg, 14.0f);
            dl->AddRect(pMin, pMax, cardBorder, 14.0f, 0, 1.0f);

            const float actualDur = state.player.getDurationSeconds();
            const float dur = (actualDur > 0.5f)
                ? actualDur
                : std::max(1.0f, static_cast<float>(state.currentTrack.durationSec));
            float pos = state.isSeeking ? state.seekPreviewSec : state.player.getPositionSeconds();
            if (pos > dur) pos = dur;

            const std::string curTimeStr = FormatTime(pos);
            const std::string durTimeStr = FormatTime(dur);
            const float padX = 16.0f;
            const float seekY = pMin.y + 15.0f;
            const float leftTimeW = 42.0f;
            const float rightTimeW = 42.0f;
            const ImVec2 trackMin(pMin.x + padX + leftTimeW + 8.0f, seekY - 2.0f);
            const ImVec2 trackMax(pMax.x - padX - rightTimeW - 8.0f, seekY + 2.0f);
            const float trackW = std::max(40.0f, trackMax.x - trackMin.x);

            dl->AddText(ImVec2(pMin.x + padX, seekY - 8.0f), mutedCol, curTimeStr.c_str());
            dl->AddText(ImVec2(pMax.x - padX - rightTimeW + 4.0f, seekY - 8.0f), mutedCol, durTimeStr.c_str());

            ImGui::SetCursorScreenPos(ImVec2(trackMin.x, seekY - 9.0f));
            ImGui::InvisibleButton("##seek_scrubber", ImVec2(trackW, 18.0f));
            const bool seekHovered = ImGui::IsItemHovered();
            const bool seekActive = ImGui::IsItemActive();

            if (seekActive) {
                const float mouseFrac = std::clamp((ImGui::GetIO().MousePos.x - trackMin.x) / trackW, 0.0f, 1.0f);
                state.isSeeking = true;
                state.seekPreviewSec = mouseFrac * dur;
                pos = state.seekPreviewSec;
            } else if (state.isSeeking) {
                state.player.seekSeconds(state.seekPreviewSec);
                state.isSeeking = false;
            }

            const float frac = std::clamp(pos / dur, 0.0f, 1.0f);
            const float thumbX = trackMin.x + trackW * frac;
            const float barHalfH = (seekHovered || seekActive) ? 3.0f : 2.0f;
            dl->AddRectFilled(ImVec2(trackMin.x, seekY - barHalfH), ImVec2(trackMax.x, seekY + barHalfH), railCol, 3.0f);
            dl->AddRectFilled(ImVec2(trackMin.x, seekY - barHalfH), ImVec2(thumbX, seekY + barHalfH), accentCol, 3.0f);
            if (seekHovered || seekActive || frac > 0.0f) {
                const float knobR = (seekHovered || seekActive) ? 6.5f : 4.5f;
                dl->AddCircleFilled(ImVec2(thumbX, seekY), knobR, accentCol);
            }

            const float rowCenterY = pMin.y + 60.0f;
            const ImVec2 artMin(pMin.x + padX, rowCenterY - 24.0f);
            const ImVec2 artMax(artMin.x + 48.0f, artMin.y + 48.0f);
            if (state.currentCoverTex) {
                dl->AddImageRounded(
                    reinterpret_cast<ImTextureID>(state.currentCoverTex),
                    artMin, artMax, ImVec2(0, 0), ImVec2(1, 1),
                    IM_COL32(255, 255, 255, 255), 8.0f
                );
            } else {
                dl->AddRectFilled(artMin, artMax, dark ? IM_COL32(34, 45, 48, 255) : IM_COL32(232, 240, 235, 255), 8.0f);
                dl->AddCircle(ImVec2(artMin.x + 24.0f, artMin.y + 24.0f), 11.0f, mutedCol, 20, 2.0f);
                dl->AddCircleFilled(ImVec2(artMin.x + 24.0f, artMin.y + 24.0f), 3.5f, accentCol);
            }

            const float centerBlockX = (pMin.x + pMax.x) * 0.5f;
            const float textStartX = artMax.x + 12.0f;
            const float textMaxX = std::max(textStartX + 80.0f, centerBlockX - 130.0f);
            dl->PushClipRect(ImVec2(textStartX, pMin.y + 28.0f), ImVec2(textMaxX, pMax.y - 6.0f), true);
            const std::string titleLine = state.currentTrack.title + " · " + state.currentTrack.format;
            dl->AddText(ImVec2(textStartX, rowCenterY - 19.0f), titleCol, titleLine.c_str());

            std::string subLine = state.currentTrack.artist;
            if (state.player.isLoading()) {
                subLine += T(en, "  ·  Загрузка потока...", "  ·  Loading stream...");
            } else {
                const std::string pErr = state.player.getLastError();
                if (!pErr.empty()) subLine = pErr;
            }
            const ImU32 subColor = (!state.player.isLoading() && !state.player.getLastError().empty())
                ? IM_COL32(239, 68, 68, 255)
                : mutedCol;
            dl->AddText(ImVec2(textStartX, rowCenterY + 2.0f), subColor, subLine.c_str());
            dl->PopClipRect();

            const float btnGap = 44.0f;
            const float playBtnX = centerBlockX;
            const float prevBtnX = playBtnX - btnGap;
            const float nextBtnX = playBtnX + btnGap;
            const float loopBtnX = nextBtnX + btnGap;

            ImGui::SetCursorScreenPos(ImVec2(prevBtnX - 17.0f, rowCenterY - 17.0f));
            if (ImGui::InvisibleButton("##player_prev", ImVec2(34.0f, 34.0f))) {
                PlayRelativeTrack(state, -1);
            }
            if (ImGui::IsItemHovered()) {
                dl->AddCircleFilled(ImVec2(prevBtnX, rowCenterY), 16.0f, hoverCircleCol);
            }
            dl->AddRectFilled(ImVec2(prevBtnX - 7.0f, rowCenterY - 6.5f), ImVec2(prevBtnX - 4.5f, rowCenterY + 6.5f), iconCol);
            dl->AddTriangleFilled(
                ImVec2(prevBtnX - 3.5f, rowCenterY),
                ImVec2(prevBtnX + 6.5f, rowCenterY - 6.5f),
                ImVec2(prevBtnX + 6.5f, rowCenterY + 6.5f),
                iconCol
            );

            ImGui::SetCursorScreenPos(ImVec2(playBtnX - 21.0f, rowCenterY - 21.0f));
            if (ImGui::InvisibleButton("##player_play_pause", ImVec2(42.0f, 42.0f))) {
                state.player.togglePlayPause();
            }
            dl->AddCircleFilled(ImVec2(playBtnX, rowCenterY), 21.0f, ImGui::IsItemHovered() ? accentHoverCol : accentCol, 32);
            if (state.player.isPlaying()) {
                dl->AddRectFilled(ImVec2(playBtnX - 5.5f, rowCenterY - 7.0f), ImVec2(playBtnX - 1.5f, rowCenterY + 7.0f), darkOnAccent, 1.0f);
                dl->AddRectFilled(ImVec2(playBtnX + 1.5f, rowCenterY - 7.0f), ImVec2(playBtnX + 5.5f, rowCenterY + 7.0f), darkOnAccent, 1.0f);
            } else {
                dl->AddTriangleFilled(
                    ImVec2(playBtnX - 4.5f, rowCenterY - 7.5f),
                    ImVec2(playBtnX - 4.5f, rowCenterY + 7.5f),
                    ImVec2(playBtnX + 8.5f, rowCenterY),
                    darkOnAccent
                );
            }

            ImGui::SetCursorScreenPos(ImVec2(nextBtnX - 17.0f, rowCenterY - 17.0f));
            if (ImGui::InvisibleButton("##player_next", ImVec2(34.0f, 34.0f))) {
                PlayRelativeTrack(state, 1);
            }
            if (ImGui::IsItemHovered()) {
                dl->AddCircleFilled(ImVec2(nextBtnX, rowCenterY), 16.0f, hoverCircleCol);
            }
            dl->AddTriangleFilled(
                ImVec2(nextBtnX - 6.5f, rowCenterY - 6.5f),
                ImVec2(nextBtnX - 6.5f, rowCenterY + 6.5f),
                ImVec2(nextBtnX + 3.5f, rowCenterY),
                iconCol
            );
            dl->AddRectFilled(ImVec2(nextBtnX + 4.5f, rowCenterY - 6.5f), ImVec2(nextBtnX + 7.0f, rowCenterY + 6.5f), iconCol);

            const bool looping = state.player.isLooping();
            ImGui::SetCursorScreenPos(ImVec2(loopBtnX - 17.0f, rowCenterY - 17.0f));
            if (ImGui::InvisibleButton("##player_loop", ImVec2(34.0f, 34.0f))) {
                state.player.setLooping(!looping);
            }
            if (ImGui::IsItemHovered()) {
                dl->AddCircleFilled(ImVec2(loopBtnX, rowCenterY), 16.0f, hoverCircleCol);
                ImGui::SetTooltip("%s", looping
                    ? T(en, "Повтор трека: вкл", "Repeat track: on")
                    : T(en, "Повтор трека: выкл", "Repeat track: off"));
            }
            DrawRepeatIcon(dl, ImVec2(loopBtnX, rowCenterY), looping ? accentCol : mutedCol);
            if (looping) {
                dl->AddCircleFilled(ImVec2(loopBtnX, rowCenterY + 11.5f), 2.0f, accentCol);
            }

            const float volW = 98.0f;
            const float volMaxX = pMax.x - padX;
            const float volMinX = volMaxX - volW;
            const float muteBtnX = volMinX - 22.0f;
            const float playerFavX = muteBtnX - 38.0f;

            const bool curIsFav = IsTrackFavorite(favoritesSnapshot, state.currentTrack);
            ImGui::SetCursorScreenPos(ImVec2(playerFavX - 16.0f, rowCenterY - 16.0f));
            if (ImGui::InvisibleButton("##player_fav", ImVec2(32.0f, 32.0f))) {
                ToggleFavorite(state, state.currentTrack);
            }
            if (ImGui::IsItemHovered()) {
                dl->AddCircleFilled(ImVec2(playerFavX, rowCenterY), 15.0f, hoverCircleCol);
                ImGui::SetTooltip("%s", curIsFav
                    ? T(en, "Убрать из избранного", "Remove from Favorites")
                    : T(en, "Добавить в избранное", "Add to Favorites"));
            }
            DrawHeartIcon(dl, ImVec2(playerFavX, rowCenterY - 1.0f), 8.2f, curIsFav, curIsFav ? accentCol : mutedCol);

            const bool muted = state.player.isMuted();
            ImGui::SetCursorScreenPos(ImVec2(muteBtnX - 14.0f, rowCenterY - 14.0f));
            if (ImGui::InvisibleButton("##player_mute", ImVec2(28.0f, 28.0f))) {
                state.player.setMuted(!muted);
            }
            if (ImGui::IsItemHovered()) {
                dl->AddCircleFilled(ImVec2(muteBtnX, rowCenterY), 14.0f, hoverCircleCol);
            }
            const ImU32 spkCol = muted ? IM_COL32(239, 68, 68, 255) : iconCol;
            dl->AddRectFilled(ImVec2(muteBtnX - 7.0f, rowCenterY - 3.5f), ImVec2(muteBtnX - 3.0f, rowCenterY + 3.5f), spkCol);
            dl->AddTriangleFilled(
                ImVec2(muteBtnX - 3.5f, rowCenterY - 3.5f),
                ImVec2(muteBtnX + 2.5f, rowCenterY - 7.5f),
                ImVec2(muteBtnX + 2.5f, rowCenterY + 7.5f),
                spkCol
            );
            dl->AddTriangleFilled(
                ImVec2(muteBtnX - 3.5f, rowCenterY + 3.5f),
                ImVec2(muteBtnX - 3.5f, rowCenterY - 3.5f),
                ImVec2(muteBtnX + 2.5f, rowCenterY + 7.5f),
                spkCol
            );
            if (muted) {
                dl->AddLine(ImVec2(muteBtnX + 4.5f, rowCenterY - 4.0f), ImVec2(muteBtnX + 9.5f, rowCenterY + 4.0f), spkCol, 1.8f);
                dl->AddLine(ImVec2(muteBtnX + 9.5f, rowCenterY - 4.0f), ImVec2(muteBtnX + 4.5f, rowCenterY + 4.0f), spkCol, 1.8f);
            }

            ImGui::SetCursorScreenPos(ImVec2(volMinX, rowCenterY - 9.0f));
            ImGui::InvisibleButton("##player_vol", ImVec2(volW, 18.0f));
            const bool volHovered = ImGui::IsItemHovered();
            const bool volActive = ImGui::IsItemActive();
            float vol = muted ? 0.0f : state.player.getVolume();
            if (volActive) {
                const float vFrac = std::clamp((ImGui::GetIO().MousePos.x - volMinX) / volW, 0.0f, 1.0f);
                if (muted && vFrac > 0.01f) state.player.setMuted(false);
                state.player.setVolume(vFrac);
                vol = vFrac;
            }
            const float volThumbX = volMinX + volW * std::clamp(vol, 0.0f, 1.0f);
            dl->AddRectFilled(ImVec2(volMinX, rowCenterY - 2.0f), ImVec2(volMaxX, rowCenterY + 2.0f), railCol, 2.0f);
            dl->AddRectFilled(ImVec2(volMinX, rowCenterY - 2.0f), ImVec2(volThumbX, rowCenterY + 2.0f), accentCol, 2.0f);
            dl->AddCircleFilled(ImVec2(volThumbX, rowCenterY), (volHovered || volActive) ? 6.0f : 4.5f, accentCol);

            ImGui::EndChild();
        }

        // Settings Modal Dialog
        const char* settingsModalLabel = T(en, "Настройки — Muzeon###muzeon_settings_modal", "Settings — Muzeon###muzeon_settings_modal");
        if (state.openSettingsPopup) {
            ImGui::OpenPopup(settingsModalLabel);
            state.openSettingsPopup = false;
        }
        ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(548.0f, 0.0f), ImGuiCond_Appearing);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 20.0f));
        if (ImGui::BeginPopupModal(
                settingsModalLabel,
                nullptr,
                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove)) {
            if (headingFont) ImGui::PushFont(headingFont);
            ImGui::TextUnformatted(T(en, "Настройки приложения", "Application Settings"));
            if (headingFont) ImGui::PopFont();

            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 500.0f);
            ImGui::TextDisabled("%s", T(en,
                "Выберите папку сохранения, тему оформления и язык интерфейса. По умолчанию используются параметры Windows.",
                "Choose the save folder, appearance theme, and interface language. Windows system defaults are used automatically."));
            ImGui::PopTextWrapPos();

            ImGui::Spacing();
            ImGui::Spacing();

            ImGui::TextUnformatted(T(en, "Папка для сохранения", "Save folder"));
            ImGui::SetNextItemWidth(274.0f);
            ImGui::InputText("##settings_dir", state.settingsDirBuf, sizeof(state.settingsDirBuf));
            ImGui::SameLine();
            PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Обзор...##set_browse", "Browse...##set_browse"), ImVec2(98.0f, 38.0f))) {
                const std::wstring picked = PickFolderDialog(
                    hwnd,
                    en ? L"Choose folder for saving tracks" : L"Выберите папку для сохранения треков"
                );
                if (!picked.empty()) {
                    snprintf(state.settingsDirBuf, sizeof(state.settingsDirBuf), "%s", WideToUtf8(picked).c_str());
                    state.settingsErrorText.clear();
                }
            }
            ImGui::SameLine();
            if (CenteredButton(T(en, "По умолч.##set_def", "Default##set_def"), ImVec2(108.0f, 38.0f))) {
                snprintf(state.settingsDirBuf, sizeof(state.settingsDirBuf), "%s", WideToUtf8(state.defaultDownloadDir).c_str());
                state.settingsErrorText.clear();
            }
            ImGui::PopStyleColor(4);
            ImGui::TextDisabled("%s", T(en,
                "Избранное сохраняется в подпапку «Избранное» внутри этой папки.",
                "Favorites are stored in the «Favorites» subfolder inside this folder."));

            ImGui::Spacing();
            ImGui::Spacing();

            ImGui::TextUnformatted(T(en, "Тема оформления", "Appearance theme"));
            ImGui::SetNextItemWidth(-1.0f);
            const char* themeItemsRu[] = {
                "Тема устройства (авто)",
                "Тёмная",
                "Светлая"
            };
            const char* themeItemsEn[] = {
                "System theme (auto)",
                "Dark",
                "Light"
            };
            StyledCombo("##settings_theme_combo", &state.settingsThemeDraft, en ? themeItemsEn : themeItemsRu, 3, state.isDarkTheme);

            ImGui::Spacing();
            ImGui::Spacing();

            ImGui::TextUnformatted(T(en, "Язык интерфейса", "Interface language"));
            ImGui::SetNextItemWidth(-1.0f);
            const char* langItemsRu[] = {
                "Язык устройства (авто)",
                "Русский",
                "English"
            };
            const char* langItemsEn[] = {
                "System language (auto)",
                "Russian (Русский)",
                "English"
            };
            StyledCombo("##settings_lang_combo", &state.settingsLangDraft, en ? langItemsEn : langItemsRu, 3, state.isDarkTheme);

            if (!state.settingsErrorText.empty()) {
                ImGui::Spacing();
                ImGui::TextColored(ImVec4(0.94f, 0.27f, 0.27f, 1.0f), "%s", state.settingsErrorText.c_str());
            }

            ImGui::Spacing();
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Открыть папку##set_open", "Open Folder##set_open"), ImVec2(150.0f, 38.0f))) {
                OpenFolderInExplorer(state.downloadDir);
            }
            ImGui::PopStyleColor(4);

            const float rightBtnsW = 112.0f + 10.0f + 132.0f;
            ImGui::SameLine(std::max(184.0f, ImGui::GetWindowWidth() - 24.0f - rightBtnsW));

            PushSecondaryButtonColors(state.isDarkTheme);
            if (CenteredButton(T(en, "Отмена##set_cancel", "Cancel##set_cancel"), ImVec2(112.0f, 38.0f))) {
                state.settingsErrorText.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine();
            PushAccentButtonColors();
            if (CenteredButton(T(en, "Сохранить##set_save", "Save##set_save"), ImVec2(132.0f, 38.0f))) {
                const std::wstring prevDownloadDir = state.downloadDir;
                const bool prevEnglish = state.isEnglish;
                const bool nextEnglish = ResolveEnglishLanguage(state.settingsLangDraft);
                const std::wstring newDirW = muzeon::HttpClient::utf8ToWide(state.settingsDirBuf);

                state.isEnglish = nextEnglish;
                g_uiEnglish = nextEnglish;
                if (!ApplySaveDirectory(state, newDirW, true)) {
                    state.isEnglish = prevEnglish;
                    g_uiEnglish = prevEnglish;
                    state.settingsErrorText = T(en,
                        "Не удалось открыть или создать указанную папку сохранения.",
                        "Failed to open or create the specified save folder.");
                } else {
                    state.themeMode = state.settingsThemeDraft;
                    state.langMode = state.settingsLangDraft;
                    // Apply theme style on the next frame before NewFrame so PopStyleColor cannot revert ImGuiCol_Text.
                    state.pendingApplyAppearance = true;

                    const std::string prevDirUtf8 = WideToUtf8(prevDownloadDir);
                    const std::string newDirUtf8 = WideToUtf8(state.downloadDir);
                    const bool langChanged = (nextEnglish != prevEnglish);
                    if (std::string(state.sanFolderBuf) == prevDirUtf8) {
                        snprintf(state.sanFolderBuf, sizeof(state.sanFolderBuf), "%s", newDirUtf8.c_str());
                        ScanSanitizerFolder(state);
                    } else if (langChanged && state.sanFolderBuf[0] != '\0') {
                        ScanSanitizerFolder(state);
                    }
                    if (!state.isConverting.load() && std::string(state.convFolderBuf) == prevDirUtf8) {
                        snprintf(state.convFolderBuf, sizeof(state.convFolderBuf), "%s", newDirUtf8.c_str());
                        ScanConverterFolder(state);
                    } else if (!state.isConverting.load()) {
                        UpdateConverterTargetNames(state);
                    }
                    SaveSettings(state);
                    {
                        std::lock_guard<std::mutex> lock(state.dataMutex);
                        state.statusMessage = T(state.isEnglish, "Настройки сохранены", "Settings saved");
                    }
                    state.settingsErrorText.clear();
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::PopStyleColor(4);

            ImGui::EndPopup();
        }
        ImGui::PopStyleVar(1);

        ImGui::End();
        ImGui::Render();

        const float clearColor[4] = {
            state.isDarkTheme ? 0.039f : 0.953f,
            state.isDarkTheme ? 0.051f : 0.965f,
            state.isDarkTheme ? 0.055f : 0.957f,
            1.0f
        };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_pSwapChain->Present(1, 0);
    }

    state.convCancelRequested.store(true);
    ++state.waveGenSeq;
    state.searchCtrl->shuttingDown.store(true);
    ++state.searchCtrl->activeSeq;
    {
        std::lock_guard<std::mutex> guardLock(state.searchCtrl->m);
        state.searchCtrl->destroyed = true;
    }

    if (state.currentCoverTex) {
        state.currentCoverTex->Release();
        state.currentCoverTex = nullptr;
    }
    if (state.appLogoTex) {
        state.appLogoTex->Release();
        state.appLogoTex = nullptr;
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    if (ownBigIcon && bigIcon) DestroyIcon(bigIcon);
    if (ownSmallIcon && smallIcon) DestroyIcon(smallIcon);
    CoUninitialize();
    return 0;
}
