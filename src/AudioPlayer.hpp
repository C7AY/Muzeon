#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace muzeon {

class AudioPlayer {
public:
    AudioPlayer();
    ~AudioPlayer();

    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    bool playUrlAsync(const std::string& url, const std::string& trackId, const std::string& referer = "", const std::string& cookie = "");
    bool playLocalFileAsync(const std::wstring& localPath, const std::string& trackId, const std::string& streamUrl = "");
    void togglePlayPause();
    void stop();
    void seekSeconds(float seconds);
    void setVolume(float vol01);
    void setMuted(bool muted);
    void setLooping(bool looping);

    bool isPlaying() const;
    bool isLoading() const { return loading_.load(); }
    bool isMuted() const { return muted_.load(); }
    bool isLooping() const { return looping_.load(); }
    bool hasEnded() const;
    float getVolume() const { return volume_.load(); }
    float getPositionSeconds() const;
    float getDurationSeconds() const;
    std::string getCurrentTrackId() const;
    std::string getCurrentStreamUrl() const;
    std::string getLastError() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
    std::atomic<bool> playing_{ false };
    std::atomic<bool> loading_{ false };
    std::atomic<bool> muted_{ false };
    std::atomic<bool> looping_{ false };
    std::atomic<float> volume_{ 0.85f };
    mutable std::mutex mutex_;
    std::string currentTrackId_;
    std::string currentStreamUrl_;
    std::string lastError_;
    std::wstring tempAudioPath_;
    std::wstring tempM4aPath_;
    std::wstring tempDecodedWavPath_;
    std::jthread loaderThread_;
};

} // namespace muzeon
