#include "TagWriter.hpp"
#include "HttpClient.hpp"
#include "Sanitizer.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#if __has_include(<miniz/miniz.h>)
#include <miniz/miniz.h>
#else
#include <miniz.h>
#endif
#include <taglib/attachedpictureframe.h>
#include <taglib/fileref.h>
#include <taglib/flacfile.h>
#include <taglib/flacpicture.h>
#include <taglib/id3v2frame.h>
#include <taglib/id3v2tag.h>
#include <taglib/mpegfile.h>
#include <taglib/oggfile.h>
#include <taglib/vorbisfile.h>
#include <taglib/wavfile.h>
#include <taglib/xiphcomment.h>

namespace fs = std::filesystem;

namespace muzeon {

namespace {

std::string toLowerAsciiCopy(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool isGenericTagValue(const std::string& s) {
    const std::string lower = toLowerAsciiCopy(s);
    if (lower.empty()) return true;
    static const char* const kGeneric[] = {
        "unknown", "unknown artist", "unknown track", "unknown title",
        "untitled", "track", "audio", "audio_track", "audiotrack",
        "song", "music", "various", "various artists", "va", "none",
        "без названия", "неизвестный исполнитель", "неизвестен", "трек", "аудио"
    };
    for (const char* g : kGeneric) {
        if (lower == g) return true;
    }
    bool hasLetter = false;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 0x80) {
            hasLetter = true;
            break;
        }
    }
    return !hasLetter;
}

bool containsPromoUrlOrDomain(const std::string& raw, const std::vector<std::string>& customRules) {
    if (raw.empty()) return false;
    const auto san = Sanitizer::cleanText(raw, customRules, false);
    if (!san.removedFragments.empty()) return true;
    const std::string lower = toLowerAsciiCopy(raw);
    return lower.find("http://") != std::string::npos ||
           lower.find("https://") != std::string::npos ||
           lower.find("www.") != std::string::npos ||
           lower.find("t.me/") != std::string::npos ||
           lower.find("vk.com/") != std::string::npos;
}

void fillBasicTag(TagLib::Tag* tag, const TrackMetadata& meta) {
    if (!tag) return;
    tag->setTitle(TagLib::String(meta.title, TagLib::String::UTF8));
    tag->setArtist(TagLib::String(meta.artist, TagLib::String::UTF8));
    tag->setAlbum(TagLib::String(meta.album, TagLib::String::UTF8));
    tag->setGenre(TagLib::String(meta.genre, TagLib::String::UTF8));
    if (!meta.year.empty() && meta.year != "—") {
        try {
            tag->setYear(static_cast<unsigned int>(std::stoul(meta.year)));
        } catch (...) {
        }
    }
}

void attachId3Cover(TagLib::ID3v2::Tag* id3, const std::vector<uint8_t>& coverBytes) {
    if (!id3 || coverBytes.empty()) return;
    auto* frame = new TagLib::ID3v2::AttachedPictureFrame();
    frame->setMimeType("image/jpeg");
    frame->setType(TagLib::ID3v2::AttachedPictureFrame::FrontCover);
    frame->setPicture(TagLib::ByteVector(
        reinterpret_cast<const char*>(coverBytes.data()),
        static_cast<unsigned int>(coverBytes.size())
    ));
    id3->removeFrames("APIC");
    id3->addFrame(frame);
}

} // namespace

bool TagWriter::embedMetadataAndCover(
    const std::wstring& audioFilePath,
    const TrackMetadata& meta,
    const std::vector<uint8_t>& coverBytes
) {
    const std::string ext = fs::path(audioFilePath).extension().string();

    if (ext == ".mp3" || ext == ".MP3") {
        TagLib::MPEG::File file(audioFilePath.c_str());
        if (!file.isValid()) return false;
        fillBasicTag(file.tag(), meta);
        attachId3Cover(file.ID3v2Tag(true), coverBytes);
        return file.save();
    }

    if (ext == ".flac" || ext == ".FLAC") {
        TagLib::FLAC::File file(audioFilePath.c_str());
        if (!file.isValid()) return false;
        fillBasicTag(file.tag(), meta);
        if (!coverBytes.empty()) {
            auto* pic = new TagLib::FLAC::Picture();
            pic->setType(TagLib::FLAC::Picture::FrontCover);
            pic->setMimeType("image/jpeg");
            pic->setData(TagLib::ByteVector(
                reinterpret_cast<const char*>(coverBytes.data()),
                static_cast<unsigned int>(coverBytes.size())
            ));
            file.removePictures();
            file.addPicture(pic);
        }
        return file.save();
    }

    if (ext == ".ogg" || ext == ".OGG") {
        TagLib::Ogg::Vorbis::File file(audioFilePath.c_str());
        if (!file.isValid()) return false;
        fillBasicTag(file.tag(), meta);
        if (!coverBytes.empty() && file.tag()) {
            auto* pic = new TagLib::FLAC::Picture();
            pic->setType(TagLib::FLAC::Picture::FrontCover);
            pic->setMimeType("image/jpeg");
            pic->setData(TagLib::ByteVector(
                reinterpret_cast<const char*>(coverBytes.data()),
                static_cast<unsigned int>(coverBytes.size())
            ));
            file.tag()->removeAllPictures();
            file.tag()->addPicture(pic);
        }
        return file.save();
    }

    if (ext == ".wav" || ext == ".WAV") {
        TagLib::RIFF::WAV::File file(audioFilePath.c_str());
        if (!file.isValid()) return false;
        fillBasicTag(file.tag(), meta);
        attachId3Cover(file.ID3v2Tag(), coverBytes);
        return file.save();
    }

    TagLib::FileRef ref(audioFilePath.c_str());
    if (ref.isNull() || !ref.tag()) return false;
    fillBasicTag(ref.tag(), meta);
    return ref.save();
}

bool TagWriter::downloadAlbumToFolderAndZip(
    const AlbumMetadata& album,
    const std::wstring& outputFolder,
    bool createZipArchive,
    std::string& outStatus,
    bool english
) {
    const std::string safeFolderName = Sanitizer::makeSafePathComponent(
        album.artist + " - " + album.title
    );
    const fs::path albumDir = fs::path(outputFolder) / HttpClient::utf8ToWide(safeFolderName);
    std::error_code ec;
    fs::create_directories(albumDir, ec);

    std::vector<uint8_t> coverBytes;
    if (!album.artworkUrl.empty()) {
        const HttpResponse imgRes = HttpClient::get(album.artworkUrl, 10000);
        if (imgRes.ok()) {
            coverBytes = imgRes.body;
            std::ofstream cov(albumDir / L"cover.jpg", std::ios::binary);
            cov.write(reinterpret_cast<const char*>(coverBytes.data()), static_cast<std::streamsize>(coverBytes.size()));
        }
    }

    mz_zip_archive zip{};
    bool zipOpen = false;
    const fs::path zipPath = fs::path(outputFolder) / HttpClient::utf8ToWide(safeFolderName + ".zip");
    if (createZipArchive) {
        const std::string zipUtf8 = HttpClient::wideToUtf8(zipPath.wstring());
        zipOpen = (mz_zip_writer_init_file(&zip, zipUtf8.c_str(), 0) == MZ_TRUE);
        if (zipOpen && !coverBytes.empty()) {
            mz_zip_writer_add_mem(&zip, "cover.jpg", coverBytes.data(), coverBytes.size(), MZ_NO_COMPRESSION);
        }
    }

    int downloadedCount = 0;
    for (const auto& t : album.tracks) {
        const fs::path target = albumDir / HttpClient::utf8ToWide(t.cleanFilename);
        std::string dlErr;
        if (HttpClient::downloadToFile(t.streamUrl, target.wstring(), dlErr, t.sourceUrl, t.httpCookie)) {
            embedMetadataAndCover(target.wstring(), t, coverBytes);
            ++downloadedCount;
            if (zipOpen) {
                const std::string fileUtf8 = HttpClient::wideToUtf8(target.wstring());
                mz_zip_writer_add_file(&zip, t.cleanFilename.c_str(), fileUtf8.c_str(), nullptr, 0, MZ_NO_COMPRESSION);
            }
        }
    }

    if (zipOpen) {
        mz_zip_writer_finalize_archive(&zip);
        mz_zip_writer_end(&zip);
    }

    outStatus = (english ? "Tracks downloaded: " : "Скачано треков: ") +
                std::to_string(downloadedCount) + "/" + std::to_string(album.tracks.size());
    return downloadedCount > 0;
}

AudioFileTagInfo TagWriter::readTags(
    const std::wstring& audioFilePath,
    const std::string& extLower,
    const std::vector<std::string>& customRules
) {
    AudioFileTagInfo info;
    TagLib::FileRef ref(audioFilePath.c_str());
    if (ref.isNull() || !ref.tag()) {
        return info;
    }

    info.valid = true;
    info.rawTitle = ref.tag()->title().to8Bit(true);
    info.rawArtist = ref.tag()->artist().to8Bit(true);
    info.rawAlbum = ref.tag()->album().to8Bit(true);
    info.rawComment = ref.tag()->comment().to8Bit(true);

    std::unordered_set<std::string> seenRemoved;
    auto cleanField = [&](const std::string& raw, std::string& outClean) {
        const auto res = Sanitizer::cleanText(raw, customRules, true);
        outClean = res.cleaned;
        for (const auto& frag : res.removedFragments) {
            if (!frag.empty() && seenRemoved.insert(frag).second) {
                info.removedTagAds.push_back(frag);
            }
        }
        if (outClean != res.original) {
            info.tagsHadAds = true;
        }
    };

    cleanField(info.rawTitle, info.cleanTitle);
    cleanField(info.rawArtist, info.cleanArtist);
    cleanField(info.rawAlbum, info.cleanAlbum);
    cleanField(info.rawComment, info.cleanComment);

    if (toLowerAsciiCopy(extLower) == ".mp3") {
        TagLib::MPEG::File mpeg(audioFilePath.c_str());
        if (mpeg.isValid() && mpeg.hasID3v2Tag()) {
            const auto* id3 = mpeg.ID3v2Tag();
            static const char* const kUrlFrames[] = {
                "WXXX", "WOAF", "WOAR", "WOAS", "WCOM", "WCOP", "WPUB"
            };
            for (const char* fid : kUrlFrames) {
                const auto& frames = id3->frameList(fid);
                for (const TagLib::ID3v2::Frame* f : frames) {
                    if (!f) continue;
                    const std::string val = f->toString().to8Bit(true);
                    if (containsPromoUrlOrDomain(val, customRules)) {
                        info.tagsHadAds = true;
                        const std::string label = std::string(fid) + ": " + val;
                        if (seenRemoved.insert(label).second) {
                            info.removedTagAds.push_back(label);
                        }
                    }
                }
            }
        }
    }

    const bool usableTitle = !isGenericTagValue(info.cleanTitle);
    const bool usableArtist = !isGenericTagValue(info.cleanArtist);
    if (usableTitle) {
        std::string stem = usableArtist
            ? (info.cleanArtist + " - " + info.cleanTitle)
            : info.cleanTitle;
        stem = Sanitizer::makeSafePathComponent(stem);
        if (!stem.empty()) {
            info.hasUsableMetadata = true;
            info.metadataSuggestedFilename = stem + toLowerAsciiCopy(extLower);
        }
    }

    return info;
}

bool TagWriter::writeCleanedTags(
    const std::wstring& audioFilePath,
    const AudioFileTagInfo& info
) {
    if (!info.valid) return false;

    const std::string extLower = toLowerAsciiCopy(fs::path(audioFilePath).extension().string());
    bool saved = false;

    {
        TagLib::FileRef ref(audioFilePath.c_str());
        if (!ref.isNull() && ref.tag()) {
            ref.tag()->setTitle(TagLib::String(info.cleanTitle, TagLib::String::UTF8));
            ref.tag()->setArtist(TagLib::String(info.cleanArtist, TagLib::String::UTF8));
            ref.tag()->setAlbum(TagLib::String(info.cleanAlbum, TagLib::String::UTF8));
            ref.tag()->setComment(TagLib::String(info.cleanComment, TagLib::String::UTF8));
            saved = ref.save();
        }
    }

    if (extLower == ".mp3") {
        TagLib::MPEG::File mpeg(audioFilePath.c_str());
        if (mpeg.isValid() && mpeg.hasID3v2Tag()) {
            if (auto* id3 = mpeg.ID3v2Tag()) {
                bool removedUrlFrame = false;
                static const char* const kUrlFrames[] = {
                    "WXXX", "WOAF", "WOAR", "WOAS", "WCOM", "WCOP", "WPUB"
                };
                for (const char* fid : kUrlFrames) {
                    if (!id3->frameList(fid).isEmpty()) {
                        id3->removeFrames(fid);
                        removedUrlFrame = true;
                    }
                }
                if (removedUrlFrame) {
                    saved = mpeg.save() || saved;
                }
            }
        }
    }

    return saved;
}

bool TagWriter::copyMetadataAndCover(
    const std::wstring& srcAudioPath,
    const std::wstring& dstAudioPath
) {
    TrackMetadata meta;
    {
        TagLib::FileRef srcRef(srcAudioPath.c_str());
        if (srcRef.isNull() || !srcRef.tag()) {
            return false;
        }
        meta.title = srcRef.tag()->title().to8Bit(true);
        meta.artist = srcRef.tag()->artist().to8Bit(true);
        meta.album = srcRef.tag()->album().to8Bit(true);
        meta.genre = srcRef.tag()->genre().to8Bit(true);
        if (srcRef.tag()->year() > 0) {
            meta.year = std::to_string(srcRef.tag()->year());
        } else {
            meta.year = "—";
        }
    }

    std::vector<uint8_t> coverBytes;
    const std::string srcExt = toLowerAsciiCopy(fs::path(srcAudioPath).extension().string());

    auto extractId3Cover = [&](TagLib::ID3v2::Tag* id3) {
        if (!id3) return;
        const auto& frames = id3->frameList("APIC");
        if (!frames.isEmpty()) {
            if (auto* pic = dynamic_cast<TagLib::ID3v2::AttachedPictureFrame*>(frames.front())) {
                const auto data = pic->picture();
                coverBytes.assign(
                    reinterpret_cast<const uint8_t*>(data.data()),
                    reinterpret_cast<const uint8_t*>(data.data()) + data.size()
                );
            }
        }
    };

    if (srcExt == ".mp3") {
        TagLib::MPEG::File file(srcAudioPath.c_str());
        if (file.isValid() && file.hasID3v2Tag()) {
            extractId3Cover(file.ID3v2Tag());
        }
    } else if (srcExt == ".flac") {
        TagLib::FLAC::File file(srcAudioPath.c_str());
        if (file.isValid() && !file.pictureList().isEmpty()) {
            const auto data = file.pictureList().front()->data();
            coverBytes.assign(
                reinterpret_cast<const uint8_t*>(data.data()),
                reinterpret_cast<const uint8_t*>(data.data()) + data.size()
            );
        }
    } else if (srcExt == ".ogg") {
        TagLib::Ogg::Vorbis::File file(srcAudioPath.c_str());
        if (file.isValid() && file.tag() && !file.tag()->pictureList().isEmpty()) {
            const auto data = file.tag()->pictureList().front()->data();
            coverBytes.assign(
                reinterpret_cast<const uint8_t*>(data.data()),
                reinterpret_cast<const uint8_t*>(data.data()) + data.size()
            );
        }
    } else if (srcExt == ".wav") {
        TagLib::RIFF::WAV::File file(srcAudioPath.c_str());
        if (file.isValid() && file.hasID3v2Tag()) {
            extractId3Cover(file.ID3v2Tag());
        }
    }

    return embedMetadataAndCover(dstAudioPath, meta, coverBytes);
}

} // namespace muzeon
