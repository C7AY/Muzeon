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

#include "AudioConverter.hpp"
#include "TagWriter.hpp"

#include <miniaudio.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace fs = std::filesystem;

namespace muzeon {

namespace {

using Microsoft::WRL::ComPtr;

std::string toLowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::string wideToUtf8Local(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string utf8(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), len, nullptr, nullptr);
    return utf8;
}

class PcmReader {
public:
    virtual ~PcmReader() = default;
    virtual UINT32 channels() const = 0;
    virtual UINT32 sampleRate() const = 0;
    virtual bool readFrames(int16_t* dst, size_t maxFrames, size_t& outFrames, bool& outEof, std::string& outErr) = 0;
};

class MiniaudioPcmReader final : public PcmReader {
public:
    ~MiniaudioPcmReader() override {
        if (ready_) {
            ma_decoder_uninit(&decoder_);
            ready_ = false;
        }
    }

    bool open(const std::wstring& path, UINT32 targetChannels, UINT32 targetSampleRate) {
        ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, targetChannels, targetSampleRate);
        if (ma_decoder_init_file_w(path.c_str(), &cfg, &decoder_) != MA_SUCCESS) {
            return false;
        }
        ready_ = true;
        channels_ = decoder_.outputChannels;
        sampleRate_ = decoder_.outputSampleRate;
        return channels_ > 0 && sampleRate_ > 0;
    }

    UINT32 channels() const override { return channels_; }
    UINT32 sampleRate() const override { return sampleRate_; }

    bool readFrames(int16_t* dst, size_t maxFrames, size_t& outFrames, bool& outEof, std::string& outErr) override {
        outFrames = 0;
        outEof = false;
        if (!ready_) {
            outErr = "Decoder not initialized";
            return false;
        }
        ma_uint64 readCount = 0;
        const ma_result r = ma_decoder_read_pcm_frames(&decoder_, dst, static_cast<ma_uint64>(maxFrames), &readCount);
        outFrames = static_cast<size_t>(readCount);
        if (r == MA_AT_END || outFrames == 0) {
            outEof = true;
            return true;
        }
        if (r != MA_SUCCESS) {
            outErr = "Ошибка декодирования аудиопотока";
            return false;
        }
        return true;
    }

private:
    ma_decoder decoder_{};
    bool ready_ = false;
    UINT32 channels_ = 0;
    UINT32 sampleRate_ = 0;
};

class MediaFoundationPcmReader final : public PcmReader {
public:
    bool open(const std::wstring& path, UINT32 preferredChannels, UINT32 preferredSampleRate) {
        if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader_)) || !reader_) {
            return false;
        }
        reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE))) {
            return false;
        }

        // First try requesting preferred channels / sample rate; if rejected, fall back to native rate 16-bit PCM.
        bool configured = false;
        if (preferredChannels > 0 && preferredSampleRate > 0) {
            ComPtr<IMFMediaType> prefType;
            if (SUCCEEDED(MFCreateMediaType(&prefType)) && prefType) {
                prefType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                prefType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                prefType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, preferredChannels);
                prefType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, preferredSampleRate);
                prefType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                if (SUCCEEDED(reader_->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, prefType.Get()))) {
                    configured = true;
                }
            }
        }

        if (!configured) {
            ComPtr<IMFMediaType> partialType;
            if (FAILED(MFCreateMediaType(&partialType)) || !partialType) return false;
            partialType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            partialType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            partialType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            if (FAILED(reader_->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, partialType.Get()))) {
                return false;
            }
        }

        ComPtr<IMFMediaType> actualType;
        if (FAILED(reader_->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &actualType)) || !actualType) {
            return false;
        }
        UINT32 bps = 16;
        actualType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels_);
        actualType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sampleRate_);
        actualType->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps);
        return channels_ > 0 && sampleRate_ > 0 && bps == 16;
    }

    UINT32 channels() const override { return channels_; }
    UINT32 sampleRate() const override { return sampleRate_; }

    bool readFrames(int16_t* dst, size_t maxFrames, size_t& outFrames, bool& outEof, std::string& outErr) override {
        outFrames = 0;
        outEof = false;
        const size_t maxSamples = maxFrames * channels_;

        while (pendingOffset_ < pendingSamples_.size() || !eofReached_) {
            if (pendingOffset_ < pendingSamples_.size()) {
                const size_t availSamples = pendingSamples_.size() - pendingOffset_;
                const size_t toCopy = std::min(maxSamples - outFrames * channels_, availSamples);
                const size_t alignedCopy = (toCopy / channels_) * channels_;
                if (alignedCopy > 0) {
                    std::memcpy(dst + outFrames * channels_, pendingSamples_.data() + pendingOffset_, alignedCopy * sizeof(int16_t));
                    outFrames += alignedCopy / channels_;
                    pendingOffset_ += alignedCopy;
                }
                if (pendingOffset_ >= pendingSamples_.size()) {
                    pendingSamples_.clear();
                    pendingOffset_ = 0;
                }
                if (outFrames >= maxFrames) {
                    return true;
                }
                continue;
            }

            DWORD flags = 0;
            ComPtr<IMFSample> sample;
            const HRESULT hr = reader_->ReadSample(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                0,
                nullptr,
                &flags,
                nullptr,
                &sample
            );
            if (FAILED(hr)) {
                outErr = "Media Foundation не смог прочитать аудиофайл";
                return false;
            }
            if (sample) {
                ComPtr<IMFMediaBuffer> buf;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                    BYTE* ptr = nullptr;
                    DWORD cb = 0;
                    if (SUCCEEDED(buf->Lock(&ptr, nullptr, &cb)) && ptr && cb >= sizeof(int16_t)) {
                        const size_t count = cb / sizeof(int16_t);
                        const size_t oldSize = pendingSamples_.size();
                        pendingSamples_.resize(oldSize + count);
                        std::memcpy(pendingSamples_.data() + oldSize, ptr, count * sizeof(int16_t));
                        buf->Unlock();
                    }
                }
            }
            if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
                eofReached_ = true;
            }
        }

        if (outFrames == 0 && eofReached_) {
            outEof = true;
        }
        return true;
    }

private:
    ComPtr<IMFSourceReader> reader_;
    UINT32 channels_ = 0;
    UINT32 sampleRate_ = 0;
    std::vector<int16_t> pendingSamples_;
    size_t pendingOffset_ = 0;
    bool eofReached_ = false;
};

bool probeInputProperties(const std::wstring& srcPath, UINT32& outChannels, UINT32& outSampleRate) {
    outChannels = 2;
    outSampleRate = 44100;

    {
        ma_decoder dec{};
        if (ma_decoder_init_file_w(srcPath.c_str(), nullptr, &dec) == MA_SUCCESS) {
            if (dec.outputChannels > 0) outChannels = dec.outputChannels;
            if (dec.outputSampleRate > 0) outSampleRate = dec.outputSampleRate;
            ma_decoder_uninit(&dec);
            return true;
        }
    }

    ComPtr<IMFSourceReader> reader;
    if (SUCCEEDED(MFCreateSourceReaderFromURL(srcPath.c_str(), nullptr, &reader)) && reader) {
        ComPtr<IMFMediaType> nativeType;
        if (SUCCEEDED(reader->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, &nativeType)) && nativeType) {
            UINT32 ch = 0, sr = 0;
            nativeType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
            nativeType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
            if (ch > 0) outChannels = ch;
            if (sr > 0) outSampleRate = sr;
            return true;
        }
    }
    return false;
}

ComPtr<IMFMediaType> selectOutputMediaType(
    const GUID& subType,
    UINT32 inChannels,
    UINT32 inSampleRate,
    int targetBitrateKbps
) {
    const UINT32 desiredCh = (inChannels == 1) ? 1u : 2u;
    const UINT32 desiredRate = (inSampleRate == 48000 || inSampleRate == 44100 || inSampleRate == 32000)
        ? inSampleRate
        : 44100u;
    const int desiredBps = std::clamp(targetBitrateKbps, 64, 320) * 1000;

    ComPtr<IMFCollection> availableTypes;
    if (FAILED(MFTranscodeGetAudioOutputAvailableTypes(subType, MFT_ENUM_FLAG_ALL, nullptr, &availableTypes)) || !availableTypes) {
        return nullptr;
    }

    DWORD count = 0;
    if (FAILED(availableTypes->GetElementCount(&count)) || count == 0) {
        return nullptr;
    }

    ComPtr<IMFMediaType> bestType;
    long long bestScore = -1000000000LL;

    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IUnknown> unk;
        if (FAILED(availableTypes->GetElement(i, &unk)) || !unk) continue;
        ComPtr<IMFMediaType> candidate;
        if (FAILED(unk.As(&candidate)) || !candidate) continue;

        UINT32 tCh = 0, tRate = 0, tAvgBytes = 0;
        candidate->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &tCh);
        candidate->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &tRate);
        candidate->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &tAvgBytes);
        if (tCh == 0 || tRate == 0) continue;

        long long score = 0;
        if (tCh == desiredCh) score += 10000000LL;
        else if (tCh <= 2) score += 2000000LL;

        if (tRate == desiredRate) score += 1000000LL;
        else if (tRate == 44100 || tRate == 48000) score += 500000LL;

        const int candBps = static_cast<int>(tAvgBytes) * 8;
        score -= std::llabs(static_cast<long long>(candBps) - static_cast<long long>(desiredBps));

        if (score > bestScore) {
            bestScore = score;
            bestType = candidate;
        }
    }

    return bestType;
}

bool writeWavStream(
    PcmReader& reader,
    const std::wstring& tmpPath,
    const std::atomic<bool>& cancelFlag,
    std::string& outErr
) {
    const UINT32 ch = reader.channels();
    const UINT32 sr = reader.sampleRate();
    if (ch == 0 || sr == 0) {
        outErr = "Некорректные параметры входного аудиопотока";
        return false;
    }

    std::ofstream wav(tmpPath, std::ios::binary | std::ios::trunc);
    if (!wav) {
        outErr = "Не удалось создать выходной WAV-файл";
        return false;
    }

    uint8_t header[44]{};
    wav.write(reinterpret_cast<const char*>(header), sizeof(header));

    constexpr size_t kChunkFrames = 8192;
    std::vector<int16_t> buf(kChunkFrames * ch);
    uint64_t totalBytes = 0;

    while (!cancelFlag.load()) {
        size_t framesRead = 0;
        bool eof = false;
        if (!reader.readFrames(buf.data(), kChunkFrames, framesRead, eof, outErr)) {
            return false;
        }
        if (framesRead > 0) {
            const size_t byteCount = framesRead * ch * sizeof(int16_t);
            wav.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(byteCount));
            if (!wav.good()) {
                outErr = "Ошибка записи WAV-файла";
                return false;
            }
            totalBytes += byteCount;
        }
        if (eof) break;
    }

    if (cancelFlag.load()) {
        outErr = "Конвертация отменена";
        return false;
    }
    if (totalBytes == 0 || totalBytes > 0xFFFFFF00ULL) {
        outErr = "Пустой или слишком большой аудиопоток для WAV";
        return false;
    }

    const uint32_t dataSize32 = static_cast<uint32_t>(totalBytes);
    const uint32_t riffSize32 = dataSize32 + 36u;
    const uint16_t audioFmt = 1u;
    const uint16_t ch16 = static_cast<uint16_t>(ch);
    const uint32_t sr32 = sr;
    const uint16_t bps16 = 16u;
    const uint16_t blockAlign = static_cast<uint16_t>(ch16 * 2u);
    const uint32_t byteRate = sr32 * blockAlign;
    const uint32_t fmtSize = 16u;

    std::memcpy(header + 0, "RIFF", 4);
    std::memcpy(header + 4, &riffSize32, 4);
    std::memcpy(header + 8, "WAVE", 4);
    std::memcpy(header + 12, "fmt ", 4);
    std::memcpy(header + 16, &fmtSize, 4);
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

bool encodeViaMediaFoundation(
    PcmReader& reader,
    const std::wstring& tmpPath,
    const ComPtr<IMFMediaType>& outType,
    const std::atomic<bool>& cancelFlag,
    std::string& outErr
) {
    ComPtr<IMFSinkWriter> writer;
    HRESULT hr = MFCreateSinkWriterFromURL(tmpPath.c_str(), nullptr, nullptr, &writer);
    if (FAILED(hr) || !writer) {
        outErr = "Не удалось инициализировать кодер Media Foundation (SinkWriter)";
        return false;
    }

    DWORD streamIndex = 0;
    hr = writer->AddStream(outType.Get(), &streamIndex);
    if (FAILED(hr)) {
        outErr = "Выбранный формат не поддерживается системным кодером Windows";
        return false;
    }

    const UINT32 ch = reader.channels();
    const UINT32 sr = reader.sampleRate();
    const UINT32 blockAlign = ch * 2u;
    const UINT32 byteRate = sr * blockAlign;

    ComPtr<IMFMediaType> inType;
    if (FAILED(MFCreateMediaType(&inType)) || !inType) {
        outErr = "Не удалось создать входной PCM-профиль";
        return false;
    }
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    inType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
    inType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sr);
    inType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    inType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, blockAlign);
    inType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, byteRate);
    inType->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);

    hr = writer->SetInputMediaType(streamIndex, inType.Get(), nullptr);
    if (FAILED(hr)) {
        outErr = "Не удалось настроить ресемплер/вход кодера";
        return false;
    }

    hr = writer->BeginWriting();
    if (FAILED(hr)) {
        outErr = "Ошибка запуска записи кодированного потока";
        return false;
    }

    constexpr size_t kChunkFrames = 4096;
    std::vector<int16_t> pcmBuf(kChunkFrames * ch);
    uint64_t totalFrames = 0;

    while (!cancelFlag.load()) {
        size_t framesRead = 0;
        bool eof = false;
        if (!reader.readFrames(pcmBuf.data(), kChunkFrames, framesRead, eof, outErr)) {
            return false;
        }
        if (framesRead > 0) {
            const DWORD cbBytes = static_cast<DWORD>(framesRead * ch * sizeof(int16_t));
            ComPtr<IMFMediaBuffer> mfBuf;
            if (FAILED(MFCreateMemoryBuffer(cbBytes, &mfBuf)) || !mfBuf) {
                outErr = "Не удалось выделить буфер Media Foundation";
                return false;
            }
            BYTE* dstPtr = nullptr;
            if (FAILED(mfBuf->Lock(&dstPtr, nullptr, nullptr)) || !dstPtr) {
                outErr = "Не удалось заблокировать буфер Media Foundation";
                return false;
            }
            std::memcpy(dstPtr, pcmBuf.data(), cbBytes);
            mfBuf->Unlock();
            mfBuf->SetCurrentLength(cbBytes);

            ComPtr<IMFSample> sample;
            if (FAILED(MFCreateSample(&sample)) || !sample) {
                outErr = "Не удалось создать сэмпл Media Foundation";
                return false;
            }
            sample->AddBuffer(mfBuf.Get());

            const LONGLONG pts = static_cast<LONGLONG>((totalFrames * 10000000ULL) / sr);
            const LONGLONG nextPts = static_cast<LONGLONG>(((totalFrames + framesRead) * 10000000ULL) / sr);
            sample->SetSampleTime(pts);
            sample->SetSampleDuration(std::max<LONGLONG>(1, nextPts - pts));

            hr = writer->WriteSample(streamIndex, sample.Get());
            if (FAILED(hr)) {
                outErr = "Ошибка кодирования аудиосэмпла";
                return false;
            }
            totalFrames += framesRead;
        }
        if (eof) break;
    }

    if (cancelFlag.load()) {
        outErr = "Конвертация отменена";
        return false;
    }
    if (totalFrames == 0) {
        outErr = "Исходный файл не содержит аудиоданных";
        return false;
    }

    hr = writer->Finalize();
    if (FAILED(hr)) {
        outErr = "Ошибка финализации выходного аудиофайла";
        return false;
    }
    return true;
}

} // namespace

std::string AudioConverter::formatName(ConvertTargetFormat fmt) {
    switch (fmt) {
    case ConvertTargetFormat::MP3: return "MP3";
    case ConvertTargetFormat::M4A: return "M4A";
    case ConvertTargetFormat::WAV: return "WAV";
    case ConvertTargetFormat::WMA: return "WMA";
    default: return "MP3";
    }
}

std::string AudioConverter::formatExtension(ConvertTargetFormat fmt) {
    switch (fmt) {
    case ConvertTargetFormat::MP3: return ".mp3";
    case ConvertTargetFormat::M4A: return ".m4a";
    case ConvertTargetFormat::WAV: return ".wav";
    case ConvertTargetFormat::WMA: return ".wma";
    default: return ".mp3";
    }
}

bool AudioConverter::convertFile(
    const std::wstring& srcPath,
    const std::wstring& dstPath,
    const ConvertOptions& options,
    const std::atomic<bool>& cancelFlag,
    std::string& outError
) {
    outError.clear();
    if (cancelFlag.load()) {
        outError = "Конвертация отменена";
        return false;
    }

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool ownCo = SUCCEEDED(coHr);
    struct CoGuard {
        bool active;
        ~CoGuard() {
            if (active) CoUninitialize();
        }
    } coGuard{ ownCo };

    const HRESULT mfHr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(mfHr)) {
        outError = "Не удалось запустить Windows Media Foundation";
        return false;
    }
    struct MfGuard {
        ~MfGuard() { MFShutdown(); }
    } mfGuard;

    UINT32 nativeCh = 2;
    UINT32 nativeRate = 44100;
    probeInputProperties(srcPath, nativeCh, nativeRate);

    ComPtr<IMFMediaType> mfOutType;
    UINT32 targetCh = (nativeCh == 1) ? 1u : 2u;
    UINT32 targetRate = nativeRate;

    if (options.format != ConvertTargetFormat::WAV) {
        GUID subType = MFAudioFormat_MP3;
        if (options.format == ConvertTargetFormat::M4A) subType = MFAudioFormat_AAC;
        else if (options.format == ConvertTargetFormat::WMA) subType = MFAudioFormat_WMAudioV8;

        mfOutType = selectOutputMediaType(subType, nativeCh, nativeRate, options.bitrateKbps);
        if (!mfOutType && options.format == ConvertTargetFormat::WMA) {
            mfOutType = selectOutputMediaType(MFAudioFormat_WMAudioV9, nativeCh, nativeRate, options.bitrateKbps);
        }
        if (!mfOutType) {
            outError = "В системе не найден кодер для формата " + formatName(options.format);
            return false;
        }
        UINT32 outCh = 0, outRate = 0;
        mfOutType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &outCh);
        mfOutType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &outRate);
        if (outCh > 0) targetCh = outCh;
        if (outRate > 0) targetRate = outRate;
    }

    const std::string extLower = toLowerAscii(wideToUtf8Local(fs::path(srcPath).extension().wstring()));
    const bool preferMiniaudio = (extLower == ".ogg" || extLower == ".flac" || extLower == ".wav");

    MiniaudioPcmReader maReader;
    MediaFoundationPcmReader mfReader;
    PcmReader* activeReader = nullptr;

    if (preferMiniaudio) {
        if (maReader.open(srcPath, targetCh, targetRate)) {
            activeReader = &maReader;
        } else if (mfReader.open(srcPath, targetCh, targetRate)) {
            activeReader = &mfReader;
        }
    } else {
        if (mfReader.open(srcPath, targetCh, targetRate)) {
            activeReader = &mfReader;
        } else if (maReader.open(srcPath, targetCh, targetRate)) {
            activeReader = &maReader;
        }
    }

    if (!activeReader) {
        outError = "Неподдерживаемый или повреждённый входной файл";
        return false;
    }

    const fs::path dstFs(dstPath);
    const fs::path tmpPath = dstFs.parent_path() / (dstFs.stem().wstring() + L".~muzeon_conv" + dstFs.extension().wstring());

    bool ok = false;
    if (options.format == ConvertTargetFormat::WAV) {
        ok = writeWavStream(*activeReader, tmpPath.wstring(), cancelFlag, outError);
    } else {
        ok = encodeViaMediaFoundation(*activeReader, tmpPath.wstring(), mfOutType, cancelFlag, outError);
    }

    if (!ok) {
        std::error_code ec;
        fs::remove(tmpPath, ec);
        return false;
    }

    std::error_code szEc;
    if (!fs::exists(tmpPath, szEc) || fs::file_size(tmpPath, szEc) < 256) {
        fs::remove(tmpPath, szEc);
        outError = "Конвертированный файл получился пустым";
        return false;
    }

    if (!MoveFileExW(tmpPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        outError = "Не удалось сохранить итоговый файл в целевую папку";
        return false;
    }

    if (options.preserveTagsAndCover) {
        TagWriter::copyMetadataAndCover(srcPath, dstPath);
    }

    return true;
}

} // namespace muzeon
