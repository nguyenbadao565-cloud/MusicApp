#include "sacd_decoder.h"

#include <android/log.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
constexpr const char* kTag = "HiResSacdDecoder";

// Coded data type of an audio packet inside an SACD audio sector.
constexpr uint32_t kPacketDataTypeAudio = 2;

bool readAt(FILE* f, int64_t offset, void* dst, size_t n) {
    if (offset < 0 || fseeko(f, static_cast<off_t>(offset), SEEK_SET) != 0) return false;
    return std::fread(dst, 1, n, f) == n;
}
} // namespace

namespace hires {

SacdIsoDecoder::SacdIsoDecoder(int32_t trackIndex) : trackIndex_(trackIndex) {}

void SacdIsoDecoder::close() {
    file_.close();
    info_ = SourceInfo{};
    disc_ = SacdDiscInfo{};
    fileSize_ = 0;
    dstEncountered_ = false;
    error_.clear();
    trackLengthLsn_ = 0;
    nextLsn_ = 0;
    sectorsRemaining_ = 0;
    sectorBuf_.clear();
    frameBuf_.clear();
    frameSize_ = 0;
    frameStarted_ = false;
    markerCounter_ = 0;
    pending_.clear();
    pendingPos_ = 0;
    pendingCount_ = 0;
}

bool SacdIsoDecoder::openFd(int fd) {
    close();
    auto fail = [this](std::string message) -> bool {
        close();
        error_ = std::move(message);
        return false;
    };
    if (!file_.openFromFd(fd)) {
        return fail("cannot open SACD ISO file descriptor");
    }
    FILE* f = file_.get();
    if (fseeko(f, 0, SEEK_END) != 0) {
        return fail("cannot determine SACD ISO size");
    }
    fileSize_ = static_cast<int64_t>(ftello(f));
    if (fileSize_ < kSacdMasterTocOffset + kSacdSectorSize) {
        return fail("not an SACD ISO image");
    }

    if (!readSacdDiscInfo(f, fileSize_, &disc_) || !disc_.valid) {
        return fail("invalid SACD ISO (Scarlet Book master/area TOC not found)");
    }
    if (!disc_.hasTwoChannelArea || disc_.multichannelOnly) {
        return fail("SACD ISO has no stereo (2-channel) area; only stereo areas are supported");
    }
    if (disc_.tracks.empty()) {
        return fail("SACD stereo area contains no tracks");
    }
    if (trackIndex_ < 0 || trackIndex_ >= static_cast<int32_t>(disc_.tracks.size())) {
        return fail("SACD track index out of range");
    }

    const SacdTrack& track = disc_.tracks[static_cast<size_t>(trackIndex_)];
    if (!track.hasLsn || track.lengthLsn == 0) {
        return fail("SACD track has no audio sector range");
    }

    info_.codec = Codec::Sacd;
    info_.sampleRate = kSacdDsdRate / 16; // 176400 Hz DoP carrier for DSD64
    info_.channels = 2;
    info_.bitDepth = 1;
    info_.floatSource = false;
    info_.isDsd = true;
    info_.dsdRate = kSacdDsdRate;
    info_.totalFrames = track.dopFrames > 0
                            ? track.dopFrames
                            : static_cast<int64_t>(track.lengthLsn) * kSacdDopFramesPerFrame / 5;

    trackLengthLsn_ = track.lengthLsn;
    sectorBuf_.resize(static_cast<size_t>(kSectorsPerBatch) * kSacdSectorSize);
    frameBuf_.resize(static_cast<size_t>(kSacdFrameBytes));

    if (!beginTrack()) {
        return fail("cannot seek to SACD track start");
    }

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "Opened SACD ISO track %d/%zu ('%s'): %d Hz DSD -> DoP %d Hz, LSN %u + %u sectors, ~%lld DoP frames",
        trackIndex_ + 1, disc_.tracks.size(), track.title.c_str(),
        info_.dsdRate, info_.sampleRate, track.startLsn, track.lengthLsn,
        static_cast<long long>(info_.totalFrames)
    );
    return true;
}

bool SacdIsoDecoder::beginTrack() {
    if (disc_.tracks.empty()) return false;
    const SacdTrack& track = disc_.tracks[static_cast<size_t>(trackIndex_)];
    const int64_t offset = static_cast<int64_t>(track.startLsn) * kSacdSectorSize;
    if (offset < 0 || offset >= fileSize_) return false;
    if (fseeko(file_.get(), static_cast<off_t>(offset), SEEK_SET) != 0) return false;

    const int64_t availableSectors = (fileSize_ - offset) / kSacdSectorSize;
    sectorsRemaining_ = static_cast<uint32_t>(
        std::min<int64_t>(trackLengthLsn_, availableSectors)
    );
    nextLsn_ = track.startLsn;
    frameSize_ = 0;
    frameStarted_ = false;
    markerCounter_ = 0;
    dstEncountered_ = false;
    pending_.clear();
    pendingPos_ = 0;
    pendingCount_ = 0;
    return true;
}

bool SacdIsoDecoder::seekStart() {
    if (!file_.isOpen() || !info_.isValid()) return false;
    error_.clear();
    return beginTrack();
}

void SacdIsoDecoder::convertFrame(const uint8_t* frame) {
    // A stereo SACD frame holds 4704 bytes per channel, interleaved on disk as
    // [ch A byte][ch B byte] pairs. DSD bits are MSB-first (already DoP order).
    // DoP 1.0 carries 16 DSD bits (2 bytes) per channel in every 24-bit word:
    //   L word = [marker 0x05/0xFA][A0][A1], R word = [marker][B0][B1].
    // 4704 bytes / 2 = 2352 DoP frames per SACD frame (1/75 s at 176.4 kHz).
    const int64_t dopFrames = kSacdDopFramesPerFrame;
    pending_.reserve(pending_.size() + static_cast<size_t>(dopFrames) * 2);
    auto toFloat = [](uint32_t word) -> float {
        int32_t signedWord = static_cast<int32_t>(word);
        if (signedWord & 0x800000) signedWord |= ~0xFFFFFF;
        return static_cast<float>(signedWord) * (1.0f / 8388608.0f);
    };
    for (int64_t i = 0; i < dopFrames; ++i) {
        const uint8_t* p = frame + static_cast<size_t>(i) * 4; // A0 B0 A1 B1
        const uint32_t marker = (markerCounter_++ & 1u) ? 0xFAu : 0x05u;
        const uint32_t left = (marker << 16) |
                              (static_cast<uint32_t>(p[0]) << 8) |
                              static_cast<uint32_t>(p[2]);
        const uint32_t right = (marker << 16) |
                               (static_cast<uint32_t>(p[1]) << 8) |
                               static_cast<uint32_t>(p[3]);
        pending_.push_back(toFloat(left));
        pending_.push_back(toFloat(right));
    }
}

void SacdIsoDecoder::processSector(const uint8_t* sector) {
    // Audio sector header (bit fields as laid out on little-endian targets):
    //   bit 0     dst_encoded
    //   bits 1..0 reserved
    //   bits 4..2 frame_info_count
    //   bits 7..5 packet_info_count
    const uint8_t header = sector[0];
    if (header & 1u) {
        // DST (lossless DSD compression) is not implemented.
        dstEncountered_ = true;
        return;
    }
    const uint32_t packetCount = (header >> 5) & 7u;
    const uint32_t frameInfoCount = (header >> 2) & 7u;

    // 1-byte header, 2 bytes per packet info, 3 bytes per frame info.
    size_t pos = 1u + packetCount * 2u + frameInfoCount * 3u;
    if (pos > static_cast<size_t>(kSacdSectorSize)) return;

    for (uint32_t p = 0; p < packetCount; ++p) {
        const uint8_t b0 = sector[1u + p * 2u];
        const uint8_t b1 = sector[2u + p * 2u];
        const bool frameStart = (b0 & 0x80u) != 0;
        const uint32_t dataType = (b0 >> 3) & 7u;
        const size_t length = (static_cast<size_t>(b0 & 7u) << 8) | b1;
        if (pos + length > static_cast<size_t>(kSacdSectorSize)) break;

        if (dataType == kPacketDataTypeAudio) {
            if (frameStart) {
                // A complete previous frame is emitted when the next one starts.
                if (frameStarted_ && frameSize_ == frameBuf_.size()) {
                    convertFrame(frameBuf_.data());
                }
                frameSize_ = 0;
                frameStarted_ = true;
            }
            if (frameStarted_) {
                if (frameSize_ + length <= frameBuf_.size()) {
                    if (length > 0) {
                        std::memcpy(frameBuf_.data() + frameSize_, sector + pos, length);
                        frameSize_ += length;
                    }
                } else {
                    // Oversized frame: discard it and wait for the next start.
                    frameStarted_ = false;
                    frameSize_ = 0;
                }
            }
        }
        // Supplementary (3) and padding (7) packets are skipped.
        pos += length;
    }
}

bool SacdIsoDecoder::fillPending() {
    pending_.clear();
    pendingPos_ = 0;
    pendingCount_ = 0;

    while (pending_.empty()) {
        if (sectorsRemaining_ > 0 && !dstEncountered_) {
            const uint32_t batch = std::min<uint32_t>(sectorsRemaining_, kSectorsPerBatch);
            const size_t bytes = static_cast<size_t>(batch) * kSacdSectorSize;
            if (!readAt(file_.get(), static_cast<int64_t>(nextLsn_) * kSacdSectorSize,
                        sectorBuf_.data(), bytes)) {
                sectorsRemaining_ = 0;
                continue;
            }
            nextLsn_ += batch;
            sectorsRemaining_ -= batch;
            for (uint32_t i = 0; i < batch; ++i) {
                processSector(sectorBuf_.data() + static_cast<size_t>(i) * kSacdSectorSize);
                if (dstEncountered_) break;
            }
            if (dstEncountered_) {
                __android_log_print(
                    ANDROID_LOG_WARN, kTag,
                    "DST-compressed SACD frame encountered (LSN ~%u); stopping playback (DST is not supported)",
                    nextLsn_
                );
                sectorsRemaining_ = 0;
                frameStarted_ = false;
                frameSize_ = 0;
            }
            continue;
        }

        // End of the track sector range: emit a complete last frame if present.
        if (frameStarted_ && frameSize_ == frameBuf_.size()) {
            convertFrame(frameBuf_.data());
        }
        frameStarted_ = false;
        frameSize_ = 0;
        sectorsRemaining_ = 0;
        break;
    }

    pendingCount_ = pending_.size();
    return pendingCount_ > 0;
}

int64_t SacdIsoDecoder::readFrames(float* out, int64_t maxFrames) {
    if (!file_.isOpen() || out == nullptr || maxFrames <= 0) return 0;

    int64_t written = 0;
    while (written < maxFrames) {
        if (pendingPos_ >= pendingCount_) {
            if (!fillPending()) break;
        }
        const int64_t framesAvailable = static_cast<int64_t>((pendingCount_ - pendingPos_) / 2);
        if (framesAvailable <= 0) break;
        const int64_t take = std::min<int64_t>(maxFrames - written, framesAvailable);
        std::memcpy(
            out + static_cast<size_t>(written) * 2,
            pending_.data() + pendingPos_,
            static_cast<size_t>(take) * 2 * sizeof(float)
        );
        pendingPos_ += static_cast<size_t>(take) * 2;
        written += take;
    }
    return written;
}

} // namespace hires
