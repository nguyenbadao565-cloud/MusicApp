#include "sacd_extract.h"

#include "decoder.h"
#include "sacd_iso.h"

#include <android/log.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include <unistd.h>

namespace hires {
namespace {

constexpr const char* kTag = "HiResSacdExtract";
constexpr uint32_t kPacketDataTypeAudio = 2;
constexpr uint32_t kDsfBlockSize = 4096;
constexpr uint32_t kExtractBatchSectors = 32;
constexpr size_t kDsfHeaderBytes = 28 + 52 + 12; // DSD + fmt + data chunk headers

uint8_t reverseBits8(uint8_t x) {
    x = static_cast<uint8_t>(((x & 0xF0u) >> 4) | ((x & 0x0Fu) << 4));
    x = static_cast<uint8_t>(((x & 0xCCu) >> 2) | ((x & 0x33u) << 2));
    x = static_cast<uint8_t>(((x & 0xAAu) >> 1) | ((x & 0x55u) << 1));
    return x;
}

void putLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

void putLe64(uint8_t* p, uint64_t v) {
    putLe32(p, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    putLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

void syncSafe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 21) & 0x7F);
    p[1] = static_cast<uint8_t>((v >> 14) & 0x7F);
    p[2] = static_cast<uint8_t>((v >> 7) & 0x7F);
    p[3] = static_cast<uint8_t>(v & 0x7F);
}

void appendId3TextFrame(std::vector<uint8_t>& out, const char* id, const std::string& text) {
    if (text.empty()) return;
    // ID3v2.4 text frame with UTF-8 encoding (0x03):
    // 4-byte id + 4-byte syncsafe size + 2 flag bytes + [encoding + text].
    const size_t payload = 1 + text.size();
    out.insert(out.end(), id, id + 4);
    uint8_t sizeBytes[4];
    syncSafe32(sizeBytes, static_cast<uint32_t>(payload));
    out.insert(out.end(), sizeBytes, sizeBytes + 4);
    out.push_back(0x00); // frame flags high
    out.push_back(0x00); // frame flags low
    out.push_back(0x03);
    out.insert(out.end(), text.begin(), text.end());
}

std::vector<uint8_t> buildId3Tag(const SacdDiscInfo& disc, int32_t trackIndex) {
    const SacdTrack& track = disc.tracks[static_cast<size_t>(trackIndex)];
    std::vector<uint8_t> frames;
    appendId3TextFrame(frames, "TIT2", track.title);
    appendId3TextFrame(frames, "TPE1",
                       !track.performer.empty() ? track.performer : disc.albumArtist);
    appendId3TextFrame(frames, "TALB", disc.albumTitle);
    appendId3TextFrame(frames, "TPE2", disc.albumArtist);
    appendId3TextFrame(frames, "TCON", disc.genre);
    appendId3TextFrame(frames, "TDRC", disc.date);
    appendId3TextFrame(frames, "TPUB", disc.albumPublisher);
    appendId3TextFrame(frames, "TCOP", disc.albumCopyright);
    appendId3TextFrame(frames, "TRCK",
                       std::to_string(trackIndex + 1) + "/" + std::to_string(disc.tracks.size()));

    std::vector<uint8_t> tag;
    tag.reserve(10 + frames.size());
    tag.push_back('I');
    tag.push_back('D');
    tag.push_back('3');
    tag.push_back(0x04); // ID3v2.4
    tag.push_back(0x00); // revision
    tag.push_back(0x00); // flags
    uint8_t sizeBytes[4];
    syncSafe32(sizeBytes, static_cast<uint32_t>(frames.size()));
    tag.insert(tag.end(), sizeBytes, sizeBytes + 4);
    tag.insert(tag.end(), frames.begin(), frames.end());
    return tag;
}

/// Writes interleaved SACD DSD frames as a DSF data stream (de-interleaved,
/// bit order reversed to DSF's LSB-first, 4096-byte blocks per channel).
class DsfWriter {
public:
    explicit DsfWriter(FILE* out) : out_(out) {}

    bool appendFrame(const uint8_t* frame) {
        for (int64_t i = 0; i < kSacdFrameBytesPerChannel; ++i) {
            if (blockFill_ == kDsfBlockSize) {
                if (!flushBlock(kDsfBlockSize)) return false;
            }
            blockA_[blockFill_] = reverseBits8(frame[i * 2]);
            blockB_[blockFill_] = reverseBits8(frame[i * 2 + 1]);
            ++blockFill_;
        }
        totalBytesPerChannel_ += static_cast<uint64_t>(kSacdFrameBytesPerChannel);
        return true;
    }

    /// Pads and writes the final partial block; returns the DSF data chunk
    /// payload size (including padding).
    bool finish(uint64_t* dataBytes, uint64_t* sampleCount) {
        if (blockFill_ > 0) {
            if (!flushBlock(static_cast<uint32_t>(blockFill_))) return false;
        }
        *sampleCount = totalBytesPerChannel_ * 8u;
        *dataBytes = blocksWritten_ * static_cast<uint64_t>(kDsfBlockSize) * 2u;
        return true;
    }

private:
    bool flushBlock(uint32_t actual) {
        static const uint8_t kZeros[kDsfBlockSize] = {0};
        const uint32_t pad = kDsfBlockSize - actual;
        if (actual > 0 && std::fwrite(blockA_, 1, actual, out_) != actual) return false;
        if (pad > 0 && std::fwrite(kZeros, 1, pad, out_) != pad) return false;
        if (actual > 0 && std::fwrite(blockB_, 1, actual, out_) != actual) return false;
        if (pad > 0 && std::fwrite(kZeros, 1, pad, out_) != pad) return false;
        ++blocksWritten_;
        blockFill_ = 0;
        return true;
    }

    FILE* out_;
    uint8_t blockA_[kDsfBlockSize] = {0};
    uint8_t blockB_[kDsfBlockSize] = {0};
    uint32_t blockFill_ = 0;
    uint64_t blocksWritten_ = 0;
    uint64_t totalBytesPerChannel_ = 0;
};

bool writeDsfHeader(FILE* out, uint64_t dataBytes, uint64_t sampleCount,
                    uint64_t fileSize, uint64_t metadataOffset) {
    uint8_t header[kDsfHeaderBytes];
    std::memset(header, 0, sizeof(header));

    // DSD chunk (28 bytes).
    std::memcpy(header + 0, "DSD ", 4);
    putLe64(header + 4, 28);
    putLe64(header + 12, fileSize);
    putLe64(header + 20, metadataOffset);

    // fmt chunk (52 bytes = 12 header + 40 payload).
    std::memcpy(header + 28, "fmt ", 4);
    putLe64(header + 32, 52);
    putLe32(header + 40, 1);                     // format version
    putLe32(header + 44, 0);                     // format id: DSD raw
    putLe32(header + 48, 2);                     // channel type: stereo
    putLe32(header + 52, 2);                     // channel count
    putLe32(header + 56, static_cast<uint32_t>(kSacdDsdRate));
    putLe32(header + 60, 1);                     // bits per sample
    putLe64(header + 64, sampleCount);           // sample count (bits per channel)
    putLe32(header + 72, kDsfBlockSize);         // block size per channel
    putLe32(header + 76, 0);                     // reserved

    // data chunk header (12 bytes).
    std::memcpy(header + 80, "data", 4);
    putLe64(header + 84, 12 + dataBytes);

    return fseeko(out, 0, SEEK_SET) == 0 &&
           std::fwrite(header, 1, sizeof(header), out) == sizeof(header);
}

} // namespace

bool extractSacdTrackToDsf(int inFd, int32_t trackIndex, int outFd,
                           std::string* error,
                           std::atomic<int32_t>* progress) {
    auto fail = [error](const std::string& message) -> bool {
        if (error) *error = message;
        return false;
    };
    if (error) error->clear();

    FdFile input;
    if (!input.openFromFd(inFd)) {
        return fail("cannot open SACD ISO file descriptor");
    }
    FILE* in = input.get();
    if (fseeko(in, 0, SEEK_END) != 0) {
        return fail("cannot determine SACD ISO size");
    }
    const int64_t fileSize = static_cast<int64_t>(ftello(in));
    if (fileSize < kSacdMasterTocOffset + kSacdSectorSize) {
        return fail("not an SACD ISO image");
    }

    SacdDiscInfo disc;
    if (!readSacdDiscInfo(in, fileSize, &disc) || !disc.valid) {
        return fail("invalid SACD ISO (Scarlet Book master/area TOC not found)");
    }
    if (!disc.hasTwoChannelArea || disc.multichannelOnly) {
        return fail("SACD ISO has no stereo (2-channel) area; only stereo areas are supported");
    }
    if (trackIndex < 0 || trackIndex >= static_cast<int32_t>(disc.tracks.size())) {
        return fail("SACD track index out of range");
    }
    const SacdTrack& track = disc.tracks[static_cast<size_t>(trackIndex)];
    if (!track.hasLsn || track.lengthLsn == 0) {
        return fail("SACD track has no audio sector range");
    }

    const int64_t trackOffset = static_cast<int64_t>(track.startLsn) * kSacdSectorSize;
    if (trackOffset < 0 || trackOffset >= fileSize) {
        return fail("SACD track starts outside the image");
    }
    const int64_t availableSectors = (fileSize - trackOffset) / kSacdSectorSize;
    const uint32_t totalSectors = static_cast<uint32_t>(
        std::min<int64_t>(track.lengthLsn, availableSectors)
    );
    if (totalSectors == 0) {
        return fail("SACD track has no readable audio sectors");
    }
    if (fseeko(in, static_cast<off_t>(trackOffset), SEEK_SET) != 0) {
        return fail("cannot seek to SACD track start");
    }

    const int dupOut = ::dup(outFd);
    if (dupOut < 0) {
        return fail("cannot open output file descriptor");
    }
    FILE* out = ::fdopen(dupOut, "wb");
    if (out == nullptr) {
        ::close(dupOut);
        return fail("cannot open output DSF stream");
    }

    // Overwrite any previous content and reserve the header.
    bool wrote = ::ftruncate(::fileno(out), 0) == 0 &&
                 fseeko(out, 0, SEEK_SET) == 0;
    static const uint8_t kPlaceholder[kDsfHeaderBytes] = {0};
    if (wrote) {
        wrote = std::fwrite(kPlaceholder, 1, sizeof(kPlaceholder), out) == sizeof(kPlaceholder);
    }
    if (!wrote) {
        std::fclose(out);
        return fail("cannot write DSF header");
    }

    auto abortOutput = [&](const std::string& message) -> bool {
        std::fflush(out);
        ::ftruncate(::fileno(out), 0);
        std::fclose(out);
        return fail(message);
    };

    if (progress) progress->store(0, std::memory_order_relaxed);

    std::vector<uint8_t> batch(static_cast<size_t>(kExtractBatchSectors) * kSacdSectorSize);
    DsfWriter writer(out);
    uint8_t frameBuf[kSacdFrameBytes];
    size_t frameSize = 0;
    bool frameStarted = false;
    uint64_t framesWritten = 0;
    uint32_t sectorsDone = 0;
    bool dstFound = false;
    bool writeFailed = false;
    bool readFailed = false;

    auto emitFrame = [&]() {
        if (!writer.appendFrame(frameBuf)) {
            writeFailed = true;
            return;
        }
        ++framesWritten;
    };

    while (sectorsDone < totalSectors && !dstFound && !writeFailed && !readFailed) {
        const uint32_t count = std::min<uint32_t>(totalSectors - sectorsDone, kExtractBatchSectors);
        const size_t bytes = static_cast<size_t>(count) * kSacdSectorSize;
        if (std::fread(batch.data(), 1, bytes, in) != bytes) {
            readFailed = true;
            break;
        }
        for (uint32_t s = 0; s < count && !dstFound && !writeFailed; ++s) {
            const uint8_t* sector = batch.data() + static_cast<size_t>(s) * kSacdSectorSize;
            const uint8_t header = sector[0];
            if (header & 1u) {
                dstFound = true;
                break;
            }
            const uint32_t packetCount = (header >> 5) & 7u;
            const uint32_t frameInfoCount = (header >> 2) & 7u;
            size_t pos = 1u + packetCount * 2u + frameInfoCount * 3u;
            if (pos > static_cast<size_t>(kSacdSectorSize)) continue;
            for (uint32_t p = 0; p < packetCount && !writeFailed; ++p) {
                const uint8_t b0 = sector[1u + p * 2u];
                const uint8_t b1 = sector[2u + p * 2u];
                const bool frameStart = (b0 & 0x80u) != 0;
                const uint32_t dataType = (b0 >> 3) & 7u;
                const size_t length = (static_cast<size_t>(b0 & 7u) << 8) | b1;
                if (pos + length > static_cast<size_t>(kSacdSectorSize)) break;
                if (dataType == kPacketDataTypeAudio) {
                    if (frameStart) {
                        if (frameStarted && frameSize == sizeof(frameBuf)) emitFrame();
                        frameSize = 0;
                        frameStarted = true;
                    }
                    if (frameStarted) {
                        if (frameSize + length <= sizeof(frameBuf)) {
                            if (length > 0) {
                                std::memcpy(frameBuf + frameSize, sector + pos, length);
                                frameSize += length;
                            }
                        } else {
                            frameStarted = false;
                            frameSize = 0;
                        }
                    }
                }
                pos += length;
            }
        }
        sectorsDone += count;
        if (progress && !dstFound) {
            const int32_t pct = static_cast<int32_t>(
                static_cast<int64_t>(sectorsDone) * 100 / static_cast<int64_t>(totalSectors)
            );
            progress->store(std::min<int32_t>(pct, 99), std::memory_order_relaxed);
        }
    }

    if (writeFailed) {
        return abortOutput("failed to write DSF data (storage full?)");
    }
    if (readFailed) {
        return abortOutput("failed to read SACD audio data");
    }
    if (dstFound) {
        return abortOutput("SACD track contains DST-compressed frames; DST extraction is not supported");
    }
    if (frameStarted && frameSize == sizeof(frameBuf)) {
        emitFrame();
    }
    if (writeFailed) {
        return abortOutput("failed to write DSF data (storage full?)");
    }
    if (framesWritten == 0) {
        return abortOutput("SACD track contains no complete DSD frames");
    }

    uint64_t dataBytes = 0;
    uint64_t sampleCount = 0;
    if (!writer.finish(&dataBytes, &sampleCount)) {
        return abortOutput("failed to write DSF data (storage full?)");
    }

    const std::vector<uint8_t> tag = buildId3Tag(disc, trackIndex);
    const uint64_t dataEnd = kDsfHeaderBytes + dataBytes;
    const uint64_t fileTotal = dataEnd + tag.size();
    const uint64_t metadataOffset = tag.size() > 8 ? dataEnd : 0;

    // Append the ID3 tag after the data chunk.
    bool ok = fseeko(out, static_cast<off_t>(dataEnd), SEEK_SET) == 0 &&
              std::fwrite(tag.data(), 1, tag.size(), out) == tag.size() &&
              writeDsfHeader(out, dataBytes, sampleCount, fileTotal, metadataOffset) &&
              std::fflush(out) == 0 && !std::ferror(out);
    if (std::fclose(out) != 0) ok = false;
    if (!ok) {
        return fail("failed to finalize DSF file");
    }

    if (progress) progress->store(100, std::memory_order_relaxed);
    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "Extracted SACD ISO track %d/%zu ('%s') to DSF: %llu DSD bytes/channel, %llu-byte file",
        trackIndex + 1, disc.tracks.size(), track.title.c_str(),
        static_cast<unsigned long long>(sampleCount / 8u),
        static_cast<unsigned long long>(fileTotal)
    );
    return true;
}

} // namespace hires
