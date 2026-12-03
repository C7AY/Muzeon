#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "AudioPlayer.hpp"
#include "HttpClient.hpp"

#if __has_include(<stb_vorbis.c>)
#define STB_VORBIS_HEADER_ONLY
#pragma warning(push, 0)
#include <stb_vorbis.c>
#pragma warning(pop)
#endif

#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>

namespace muzeon {

namespace {

bool looksLikeMp4Container(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    char hdr[12]{};
    in.read(hdr, sizeof(hdr));
    if (in.gcount() < 12) return false;
    return hdr[4] == 'f' && hdr[5] == 't' && hdr[6] == 'y' && hdr[7] == 'p';
}

bool decodeWithMediaFoundationToWav(
    const std::wstring& srcPath,
    const std::wstring& dstWavPath,
    std::stop_token st
) {
    using Microsoft::WRL::ComPtr;

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool ownCo = SUCCEEDED(coHr);
    struct CoGuard {
        bool active;
        ~CoGuard() {
            if (active) CoUninitialize();
        }
    } coGuard{ ownCo };

    const HRESULT mfHr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(mfHr)) return false;
    struct MfGuard {
        ~MfGuard() { MFShutdown(); }
    } mfGuard;

    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(srcPath.c_str(), nullptr, &reader)) || !reader) {
        return false;
    }

    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE))) {
        return false;
    }

    ComPtr<IMFMediaType> partialType;
    if (FAILED(MFCreateMediaType(&partialType)) || !partialType) return false;
    partialType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    partialType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    partialType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (FAILED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, partialType.Get()))) {
        return false;
    }

    ComPtr<IMFMediaType> actualType;
    if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &actualType)) || !actualType) {
        return false;
    }

    UINT32 channels = 2;
    UINT32 sampleRate = 44100;
    UINT32 bitsPerSample = 16;
    actualType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
    actualType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sampleRate);
    actualType->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bitsPerSample);
    if (channels == 0 || sampleRate == 0 || bitsPerSample == 0) return false;

    std::ofstream wav(dstWavPath, std::ios::binary | std::ios::trunc);
    if (!wav) return false;

    uint8_t header[44]{};
    wav.write(reinterpret_cast<const char*>(header), sizeof(header));

    uint64_t totalDataBytes = 0;
    while (!st.stop_requested()) {
        DWORD streamFlags = 0;
        ComPtr<IMFSample> sample;
        const HRESULT hr = reader->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
            0,
            nullptr,
            &streamFlags,
            nullptr,
            &sample
        );
        if (FAILED(hr)) {
            return false;
        }
        if (sample) {
            ComPtr<IMFMediaBuffer> buffer;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)) && buffer) {
                BYTE* audioPtr = nullptr;
                DWORD cbBytes = 0;
                if (SUCCEEDED(buffer->Lock(&audioPtr, nullptr, &cbBytes)) && audioPtr && cbBytes > 0) {
                    wav.write(reinterpret_cast<const char*>(audioPtr), static_cast<std::streamsize>(cbBytes));
                    totalDataBytes += cbBytes;
                    buffer->Unlock();
                }
            }
        }
        if ((streamFlags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
            break;
        }
    }

    if (st.stop_requested() || totalDataBytes == 0 || totalDataBytes > 0xFFFFFF00ULL) {
        return false;
    }

    const uint32_t dataSize32 = static_cast<uint32_t>(totalDataBytes);
    const uint32_t riffSize32 = dataSize32 + 36u;
    const uint16_t audioFmt = 1u;
    const uint16_t ch16 = static_cast<uint16_t>(channels);
    const uint32_t sr32 = sampleRate;
    const uint16_t bps16 = static_cast<uint16_t>(bitsPerSample);
    const uint16_t blockAlign = static_cast<uint16_t>(ch16 * (bps16 / 8u));
    const uint32_t byteRate = sr32 * blockAlign;

    std::memcpy(header + 0, "RIFF", 4);
    std::memcpy(header + 4, &riffSize32, 4);
    std::memcpy(header + 8, "WAVE", 4);
    std::memcpy(header + 12, "fmt ", 4);
    const uint32_t fmtChunkSize = 16u;
    std::memcpy(header + 16, &fmtChunkSize, 4);
    std::memcpy(header + 20, &audioFmt, 2);
    std::memcpy(header + 22, &ch16, 2);
    std::memcpy(header + 24, &sr32, 4);
    std::memcpy(header + 28, &byteRate, 4);
    std::memcpy(header + 32, &blockAlign, 2);
    std::memcpy(header + 34, &bps16, 2);
    std::memcpy(header + 36, "data", 4);
    std::memcpy(header + 40, &dataSize32, 4);

    wav.seekp(0, std::ios::beg);
    wav.write(reinterpret_cast<const char*>(header), sizeof(header));
    wav.flush();
    return wav.good();
}

} // namespace

struct AudioPlayer::Impl {
    ma_engine engine{};
    ma_sound sound{};
    bool engineReady = false;
    bool soundLoaded = false;
};

AudioPlayer::AudioPlayer() : impl_(new Impl()) {
    ma_engine_config cfg = ma_engine_config_init();
    if (ma_engine_init(&cfg, &impl_->engine) == MA_SUCCESS) {
        impl_->engineReady = true;
        ma_engine_set_volume(&impl_->engine, volume_.load());
    }

    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempDir);
    tempAudioPath_ = std::wstring(tempDir) + L"muzeon_stream_buffer.audio";
    tempM4aPath_ = std::wstring(tempDir) + L"muzeon_stream_buffer.m4a";
    tempDecodedWavPath_ = std::wstring(tempDir) + L"muzeon_stream_decoded.wav";
}

AudioPlayer::~AudioPlayer() {
    stop();
    if (impl_->engineReady) {
        ma_engine_uninit(&impl_->engine);
    }
    delete impl_;
}

bool AudioPlayer::playUrlAsync(const std::string& url, const std::string& trackId, const std::string& referer, const std::string& cookie) {
    stop();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        currentTrackId_ = trackId;
        currentStreamUrl_ = url;
        lastError_.clear();
    }
    loading_.store(true);

    loaderThread_ = std::jthread([this, url, trackId, referer, cookie](std::stop_token st) {
        std::string err;
        const bool downloaded = HttpClient::downloadToFile(url, tempAudioPath_, err, referer, cookie);
        if (st.stop_requested()) {
            loading_.store(false);
            return;
        }

        if (!downloaded) {
            std::lock_guard<std::mutex> lock(mutex_);
            lastError_ = err;
            loading_.store(false);
            return;
        }

        std::unique_lock<std::mutex> lock(mutex_);
        if (!impl_->engineReady || st.stop_requested()) {
            loading_.store(false);
            return;
        }

        if (impl_->soundLoaded) {
            ma_sound_uninit(&impl_->sound);
            impl_->soundLoaded = false;
        }

        ma_result r = ma_sound_init_from_file_w(
            &impl_->engine,
            tempAudioPath_.c_str(),
            MA_SOUND_FLAG_STREAM,
            nullptr,
            nullptr,
            &impl_->sound
        );

        if (r != MA_SUCCESS && !st.stop_requested()) {
            lock.unlock();
            std::wstring mfSrc = tempAudioPath_;
            if (looksLikeMp4Container(tempAudioPath_)) {
                if (MoveFileExW(tempAudioPath_.c_str(), tempM4aPath_.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    mfSrc = tempM4aPath_;
                }
            }
            const bool decoded = decodeWithMediaFoundationToWav(mfSrc, tempDecodedWavPath_, st);
            lock.lock();
            if (!impl_->engineReady || st.stop_requested()) {
                loading_.store(false);
                return;
            }
            if (decoded) {
                r = ma_sound_init_from_file_w(
                    &impl_->engine,
                    tempDecodedWavPath_.c_str(),
                    MA_SOUND_FLAG_STREAM,
                    nullptr,
                    nullptr,
                    &impl_->sound
                );
            }
        }

        if (r != MA_SUCCESS) {
            lastError_ = "Unsupported or corrupted audio stream";
            loading_.store(false);
            return;
        }

        impl_->soundLoaded = true;
        ma_sound_set_looping(&impl_->sound, looping_.load() ? MA_TRUE : MA_FALSE);
        ma_sound_set_volume(&impl_->sound, muted_.load() ? 0.0f : volume_.load());
        ma_sound_start(&impl_->sound);
        playing_.store(true);
        loading_.store(false);
    });

    return true;
}

bool AudioPlayer::playLocalFileAsync(const std::wstring& localPath, const std::string& trackId, const std::string& streamUrl) {
    stop();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        currentTrackId_ = trackId;
        currentStreamUrl_ = streamUrl;
        lastError_.clear();
    }
    loading_.store(true);

    loaderThread_ = std::jthread([this, localPath](std::stop_token st) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!impl_->engineReady || st.stop_requested()) {
            loading_.store(false);
            return;
        }

        if (impl_->soundLoaded) {
            ma_sound_uninit(&impl_->sound);
            impl_->soundLoaded = false;
        }

        ma_result r = ma_sound_init_from_file_w(
            &impl_->engine,
            localPath.c_str(),
            MA_SOUND_FLAG_STREAM,
            nullptr,
            nullptr,
            &impl_->sound
        );

        if (r != MA_SUCCESS && !st.stop_requested()) {
            lock.unlock();
            const bool decoded = decodeWithMediaFoundationToWav(localPath, tempDecodedWavPath_, st);
            lock.lock();
            if (!impl_->engineReady || st.stop_requested()) {
                loading_.store(false);
                return;
            }
            if (decoded) {
                r = ma_sound_init_from_file_w(
                    &impl_->engine,
                    tempDecodedWavPath_.c_str(),
                    MA_SOUND_FLAG_STREAM,
                    nullptr,
                    nullptr,
                    &impl_->sound
                );
            }
        }

        if (r != MA_SUCCESS) {
            lastError_ = "Failed to open local audio file";
            loading_.store(false);
            return;
        }

        impl_->soundLoaded = true;
        ma_sound_set_looping(&impl_->sound, looping_.load() ? MA_TRUE : MA_FALSE);
        ma_sound_set_volume(&impl_->sound, muted_.load() ? 0.0f : volume_.load());
        ma_sound_start(&impl_->sound);
        playing_.store(true);
        loading_.store(false);
    });

    return true;
}

void AudioPlayer::togglePlayPause() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_->soundLoaded) return;

    if (playing_.load() && !ma_sound_at_end(&impl_->sound)) {
        ma_sound_stop(&impl_->sound);
        playing_.store(false);
    } else {
        if (ma_sound_at_end(&impl_->sound)) {
            ma_sound_seek_to_pcm_frame(&impl_->sound, 0);
        }
        ma_sound_start(&impl_->sound);
        playing_.store(true);
    }
}

void AudioPlayer::stop() {
    if (loaderThread_.joinable()) {
        loaderThread_.request_stop();
        loaderThread_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_->soundLoaded) {
        ma_sound_stop(&impl_->sound);
        ma_sound_uninit(&impl_->sound);
        impl_->soundLoaded = false;
    }
    playing_.store(false);
    loading_.store(false);
}

void AudioPlayer::seekSeconds(float seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_->soundLoaded) return;
    if (seconds < 0.0f) seconds = 0.0f;
    ma_uint32 sampleRate = 44100;
    ma_sound_get_data_format(&impl_->sound, nullptr, nullptr, &sampleRate, nullptr, 0);
    const ma_uint64 frameIndex = static_cast<ma_uint64>(seconds * static_cast<float>(sampleRate));
    ma_sound_seek_to_pcm_frame(&impl_->sound, frameIndex);
}

void AudioPlayer::setVolume(float vol01) {
    if (vol01 < 0.0f) vol01 = 0.0f;
    if (vol01 > 1.0f) vol01 = 1.0f;
    volume_.store(vol01);
    const float effective = muted_.load() ? 0.0f : vol01;
    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_->engineReady) {
        ma_engine_set_volume(&impl_->engine, effective);
    }
    if (impl_->soundLoaded) {
        ma_sound_set_volume(&impl_->sound, effective);
    }
}

void AudioPlayer::setMuted(bool muted) {
    muted_.store(muted);
    const float effective = muted ? 0.0f : volume_.load();
    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_->engineReady) {
        ma_engine_set_volume(&impl_->engine, effective);
    }
    if (impl_->soundLoaded) {
        ma_sound_set_volume(&impl_->sound, effective);
    }
}

void AudioPlayer::setLooping(bool looping) {
    looping_.store(looping);
    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_->soundLoaded) {
        ma_sound_set_looping(&impl_->sound, looping ? MA_TRUE : MA_FALSE);
    }
}

bool AudioPlayer::isPlaying() const {
    if (!playing_.load()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_->soundLoaded && !looping_.load() && ma_sound_at_end(&impl_->sound)) {
        return false;
    }
    return true;
}

bool AudioPlayer::hasEnded() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return impl_->soundLoaded && !looping_.load() && (ma_sound_at_end(&impl_->sound) == MA_TRUE);
}

float AudioPlayer::getPositionSeconds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_->soundLoaded) return 0.0f;
    float cursor = 0.0f;
    ma_sound_get_cursor_in_seconds(&impl_->sound, &cursor);
    return cursor;
}

float AudioPlayer::getDurationSeconds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_->soundLoaded) return 0.0f;
    float len = 0.0f;
    ma_sound_get_length_in_seconds(&impl_->sound, &len);
    return len;
}

std::string AudioPlayer::getCurrentTrackId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return currentTrackId_;
}

std::string AudioPlayer::getCurrentStreamUrl() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return currentStreamUrl_;
}

std::string AudioPlayer::getLastError() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastError_;
}

} // namespace muzeon

#if __has_include(<stb_vorbis.c>)
#undef STB_VORBIS_HEADER_ONLY
#ifdef small
#undef small
#endif
#ifdef hyper
#undef hyper
#endif
#ifdef interface
#undef interface
#endif
#ifdef near
#undef near
#endif
#ifdef far
#undef far
#endif
#pragma warning(push, 0)
#include <stb_vorbis.c>
#pragma warning(pop)
#endif
