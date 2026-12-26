#include "dsd_decoder.h"

#include <android/log.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
constexpr const char* kTag = "HiResDsdDecoder";
constexpr int64_t kMaxDsfChunkPayload = 64ll * 1024 * 1024;
constexpr size_t kBatchFrames = 4096;
constexpr size_t kDffBlockPairs = 4096;
constexpr uint32_t kMaxDsdRate = 64u * 1000u * 1000u;
constexpr uint32_t kMaxDsfBlockSize = 1u << 20;

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t le64(const uint8_t* p) {
    return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}

uint16_t be16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t be64(const uint8_t* p) {
    return (static_cast<uint64_t>(be32(p)) << 32) | static_cast<uint64_t>(be32(p + 4));
}

bool readExact(FILE* f, void* dst, size_t n) {
    return std::fread(dst, 1, n, f) == n;
}

uint8_t reverseBits8(uint8_t x) {
    x = static_cast<uint8_t>(((x & 0xF0u) >> 4) | ((x & 0x0Fu) << 4));
    x = static_cast<uint8_t>(((x & 0xCCu) >> 2) | ((x & 0x33u) << 2));
    x = static_cast<uint8_t>(((x & 0xAAu) >> 1) | ((x & 0x55u) << 1));
    return x;
}

} // namespace

namespace hires {

void DsdDecoder::close() {
    file_.close();
    info_ = SourceInfo{};
    isDsf_ = false;
    reverseBits_ = false;
    dataOffset_ = 0;
    totalBytes_ = 0;
    bytesRemaining_ = 0;
    blockSize_ = 0;
    blockLen_ = 0;
    blockPos_ = 0;
    blockA_.clear();
    blockB_.clear();
    hasCarry_ = false;
    carryA_ = 0;
    carryB_ = 0;
    markerCounter_ = 0;
    raw_.clear();
    pending_.clear();
    pendingPos_ = 0;
    pendingCount_ = 0;
}

bool DsdDecoder::parseDsf() {
    FILE* f = file_.get();
    if (fseeko(f, 0, SEEK_SET) != 0) return false;

    uint8_t header[28];
    if (!readExact(f, header, sizeof(header)) || std::memcmp(header, "DSD ", 4) != 0) {
        return false;
    }

    bool haveFmt = false;
    bool haveData = false;
    uint32_t channels = 0;
    uint32_t rate = 0;
    uint32_t bitsPerSample = 0;
    uint32_t blockSize = 0;
    uint64_t sampleCount = 0;
    int64_t dataOffset = 0;
    int64_t dataSize = 0;

    while (true) {
        uint8_t id[4];
        uint8_t sizeBytes[8];
        if (!readExact(f, id, 4) || !readExact(f, sizeBytes, 8)) break;
        const uint64_t chunkSize = le64(sizeBytes);
        if (chunkSize < 12) break;
        const int64_t payloadPos = static_cast<int64_t>(ftello(f));
        const int64_t payloadLen = static_cast<int64_t>(chunkSize - 12);
        if (payloadPos < 0 || payloadLen < 0) break;

        if (std::memcmp(id, "fmt ", 4) == 0) {
            if (payloadLen < 40 || payloadLen > 4096) return false;
            uint8_t fmt[40];
            if (!readExact(f, fmt, sizeof(fmt))) return false;

            const uint32_t formatVersion = le32(fmt + 0);
            const uint32_t formatId = le32(fmt + 4);
            channels = le32(fmt + 12);
            rate = le32(fmt + 16);
            bitsPerSample = le32(fmt + 20);
            sampleCount = le64(fmt + 24);
            blockSize = le32(fmt + 32);

            if (formatVersion != 1 || formatId != 0 || channels != 2 ||
                rate == 0 || rate % 16 != 0 || rate > kMaxDsdRate ||
                (bitsPerSample != 1 && bitsPerSample != 8) ||
                sampleCount == 0 || blockSize == 0 || blockSize > kMaxDsfBlockSize) {
                __android_log_print(
                    ANDROID_LOG_ERROR, kTag,
                    "Unsupported DSF fmt: ver=%u id=%u ch=%u rate=%u bits=%u block=%u",
                    formatVersion, formatId, channels, rate, bitsPerSample, blockSize
                );
                return false;
            }
            haveFmt = true;
            if (fseeko(f, payloadPos + payloadLen, SEEK_SET) != 0) return false;
        } else if (std::memcmp(id, "data", 4) == 0) {
            dataOffset = payloadPos;
            dataSize = payloadLen;
            haveData = true;
            break;
        } else {
            if (payloadLen > kMaxDsfChunkPayload) return false;
            if (fseeko(f, payloadPos + payloadLen, SEEK_SET) != 0) return false;
        }
    }

    if (!haveFmt || !haveData || dataSize <= 0) return false;

    const int64_t declaredBytes = (bitsPerSample == 1)
                                      ? static_cast<int64_t>((sampleCount + 7) / 8)
                                      : static_cast<int64_t>(sampleCount);
    const int64_t bytesPerChannel = std::min<int64_t>(declaredBytes, dataSize / 2);
    if (bytesPerChannel <= 0) return false;

    isDsf_ = true;
    reverseBits_ = (bitsPerSample == 1);
    dataOffset_ = dataOffset;
    totalBytes_ = bytesPerChannel;
    bytesRemaining_ = bytesPerChannel;
    blockSize_ = blockSize;
    blockLen_ = 0;
    blockPos_ = 0;
    hasCarry_ = false;

    info_.codec = Codec::Dsd;
    info_.channels = 2;
    info_.bitDepth = 1;
    info_.isDsd = true;
    info_.dsdRate = static_cast<int32_t>(rate);
    info_.sampleRate = static_cast<int32_t>(rate / 16);
    info_.floatSource = false;
    // One DoP frame carries 2 DSD bytes per channel.
    info_.totalFrames = (bytesPerChannel + 1) / 2;
    return true;
}

bool DsdDecoder::parseDff() {
    FILE* f = file_.get();
    if (fseeko(f, 0, SEEK_END) != 0) return false;
    const int64_t fileSize = static_cast<int64_t>(ftello(f));
    if (fileSize < 16) return false;
    if (fseeko(f, 0, SEEK_SET) != 0) return false;

    uint8_t header[12];
    if (!readExact(f, header, sizeof(header)) || std::memcmp(header, "FRM8", 4) != 0) {
        return false;
    }
    const uint64_t formSize = be64(header + 4);
    int64_t formEnd = 12 + static_cast<int64_t>(formSize);
    if (formEnd > fileSize || formEnd < 16) formEnd = fileSize;

    uint8_t formType[4];
    if (!readExact(f, formType, 4) || std::memcmp(formType, "DSD ", 4) != 0) {
        return false;
    }

    bool haveRate = false;
    bool haveChannels = false;
    bool haveData = false;
    uint32_t rate = 0;
    uint32_t channels = 0;
    int64_t dataOffset = 0;
    int64_t dataSize = 0;

    int64_t cursor = 16;
    while (cursor + 12 <= formEnd) {
        if (fseeko(f, cursor, SEEK_SET) != 0) break;
        uint8_t chunk[12];
        if (!readExact(f, chunk, sizeof(chunk))) break;
        const uint64_t chunkSize = be64(chunk + 4);
        const int64_t payloadPos = cursor + 12;
        if (chunkSize > static_cast<uint64_t>(formEnd - payloadPos)) break;
        const int64_t payloadEnd = payloadPos + static_cast<int64_t>(chunkSize);

        if (std::memcmp(chunk, "PROP", 4) == 0) {
            uint8_t propType[4];
            if (chunkSize < 4 || !readExact(f, propType, 4) ||
                std::memcmp(propType, "SND ", 4) != 0) {
                return false;
            }
            int64_t sub = payloadPos + 4;
            while (sub + 12 <= payloadEnd) {
                if (fseeko(f, sub, SEEK_SET) != 0) return false;
                uint8_t subHeader[12];
                if (!readExact(f, subHeader, sizeof(subHeader))) return false;
                const uint64_t subSize = be64(subHeader + 4);
                const int64_t subPayload = sub + 12;
                if (subSize > static_cast<uint64_t>(payloadEnd - subPayload)) break;

                if (std::memcmp(subHeader, "FS  ", 4) == 0 && subSize >= 4) {
                    uint8_t fs[4];
                    if (!readExact(f, fs, 4)) return false;
                    rate = be32(fs);
                    haveRate = true;
                } else if (std::memcmp(subHeader, "CHNL", 4) == 0 && subSize >= 2) {
                    uint8_t ch[2];
                    if (!readExact(f, ch, 2)) return false;
                    channels = be16(ch);
                    haveChannels = true;
                } else if (std::memcmp(subHeader, "CMPR", 4) == 0 && subSize >= 4) {
                    uint8_t cmpr[4];
                    if (!readExact(f, cmpr, 4)) return false;
                    if (std::memcmp(cmpr, "DSD ", 4) != 0) {
                        __android_log_print(ANDROID_LOG_ERROR, kTag,
                                            "Unsupported DFF compression (DST is not supported)");
                        return false;
                    }
                }
                // DSDIFF chunks are padded to an even number of bytes.
                sub = subPayload + static_cast<int64_t>(subSize) + static_cast<int64_t>(subSize & 1u);
            }
        } else if (std::memcmp(chunk, "DSD ", 4) == 0) {
            dataOffset = payloadPos;
            dataSize = static_cast<int64_t>(chunkSize);
            haveData = true;
            break;
        }

        cursor = payloadEnd + static_cast<int64_t>(chunkSize & 1u);
    }

    if (!haveRate || !haveChannels || !haveData || channels != 2 ||
        rate == 0 || rate % 16 != 0 || rate > kMaxDsdRate || dataSize < 4) {
        __android_log_print(
            ANDROID_LOG_ERROR, kTag,
            "Unsupported DFF stream: ch=%u rate=%u data=%lld",
            channels, rate, static_cast<long long>(dataSize)
        );
        return false;
    }

    // DFF stores interleaved stereo bytes: [A0][B0][A1][B1]...
    const int64_t bytesPerChannel = dataSize / 2;
    if (bytesPerChannel <= 0) return false;

    isDsf_ = false;
    reverseBits_ = false;
    dataOffset_ = dataOffset;
    totalBytes_ = bytesPerChannel;
    bytesRemaining_ = bytesPerChannel;
    blockSize_ = 0;
    blockLen_ = 0;
    blockPos_ = 0;
    hasCarry_ = false;

    info_.codec = Codec::Dsd;
    info_.channels = 2;
    info_.bitDepth = 1;
    info_.isDsd = true;
    info_.dsdRate = static_cast<int32_t>(rate);
    info_.sampleRate = static_cast<int32_t>(rate / 16);
    info_.floatSource = false;
    // One DoP frame carries 2 DSD bytes per channel.
    info_.totalFrames = (bytesPerChannel + 1) / 2;
    return true;
}

bool DsdDecoder::openFd(int fd) {
    close();
    if (!file_.openFromFd(fd)) return false;

    uint8_t magic[4] = {0};
    if (fseeko(file_.get(), 0, SEEK_SET) != 0 ||
        !readExact(file_.get(), magic, sizeof(magic))) {
        close();
        return false;
    }

    bool ok = false;
    if (std::memcmp(magic, "DSD ", 4) == 0) {
        ok = parseDsf();
    } else if (std::memcmp(magic, "FRM8", 4) == 0) {
        ok = parseDff();
    }
    if (!ok) {
        close();
        return false;
    }

    if (fseeko(file_.get(), static_cast<off_t>(dataOffset_), SEEK_SET) != 0) {
        close();
        return false;
    }
    markerCounter_ = 0;
    pendingPos_ = 0;
    pendingCount_ = 0;

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "Opened DSD (%s): %d Hz DSD -> DoP %d Hz, stereo, %lld frames",
        isDsf_ ? "DSF" : "DFF", info_.dsdRate, info_.sampleRate,
        static_cast<long long>(info_.totalFrames)
    );
    return true;
}

void DsdDecoder::packFrame(float* dst, uint8_t a0, uint8_t a1, uint8_t b0, uint8_t b1) {
    if (reverseBits_) {
        a0 = reverseBits8(a0);
        a1 = reverseBits8(a1);
        b0 = reverseBits8(b0);
        b1 = reverseBits8(b1);
    }
    // DoP 1.0 (24-bit): the upper 8 bits of each channel's word carry a marker
    // alternating 0x05 / 0xFA every frame; the lower 16 bits carry 16 DSD bits
    // for that same channel, oldest byte first (MSB first within each byte).
    //   left  word = [marker][A0][A1]
    //   right word = [marker][B0][B1]
    // A 24-bit word is exact in float32 (word / 2^23) and is sent untouched.
    const uint32_t marker = (markerCounter_++ & 1u) ? 0xFAu : 0x05u;
    auto toFloat = [](uint32_t word) -> float {
        int32_t signedWord = static_cast<int32_t>(word);
        if (signedWord & 0x800000) signedWord |= ~0xFFFFFF;
        return static_cast<float>(signedWord) * (1.0f / 8388608.0f);
    };
    const uint32_t left = (marker << 16) | (static_cast<uint32_t>(a0) << 8) | a1;
    const uint32_t right = (marker << 16) | (static_cast<uint32_t>(b0) << 8) | b1;
    dst[0] = toFloat(left);
    dst[1] = toFloat(right);
}

bool DsdDecoder::fillBlock() {
    blockLen_ = 0;
    blockPos_ = 0;
    if (bytesRemaining_ <= 0) return false;
    FILE* f = file_.get();

    if (isDsf_) {
        // DSF stores DSD data in blocks of [blockSize_] bytes per channel:
        // channel A block, then channel B block. A short final block is padded
        // with zeros up to the full block size on disk; the padding must be
        // skipped so channel B stays aligned with channel A.
        const size_t actual = static_cast<size_t>(
            std::min<int64_t>(bytesRemaining_, static_cast<int64_t>(blockSize_))
        );
        const size_t pad = static_cast<size_t>(blockSize_) - actual;
        blockA_.resize(actual);
        blockB_.resize(actual);
        bool ok = readExact(f, blockA_.data(), actual);
        if (ok && pad > 0) {
            ok = fseeko(f, static_cast<off_t>(pad), SEEK_CUR) == 0;
        }
        ok = ok && readExact(f, blockB_.data(), actual);
        if (ok && pad > 0) {
            ok = fseeko(f, static_cast<off_t>(pad), SEEK_CUR) == 0;
        }
        if (!ok) {
            // Truncated file: stop cleanly at the last complete data.
            bytesRemaining_ = 0;
            blockLen_ = 0;
            return false;
        }
        bytesRemaining_ -= static_cast<int64_t>(actual);
        blockLen_ = actual;
        return actual > 0;
    }

    // DFF: DSD bytes are interleaved per channel (A0 B0 A1 B1 ...).
    const size_t pairs = static_cast<size_t>(
        std::min<int64_t>(bytesRemaining_, static_cast<int64_t>(kDffBlockPairs))
    );
    raw_.resize(pairs * 2);
    const size_t got = std::fread(raw_.data(), 1, pairs * 2, f);
    const size_t gotPairs = got / 2;
    if (gotPairs == 0) {
        bytesRemaining_ = 0;
        blockLen_ = 0;
        return false;
    }
    blockA_.resize(gotPairs);
    blockB_.resize(gotPairs);
    for (size_t i = 0; i < gotPairs; ++i) {
        blockA_[i] = raw_[i * 2];
        blockB_[i] = raw_[i * 2 + 1];
    }
    bytesRemaining_ -= static_cast<int64_t>(gotPairs);
    blockLen_ = gotPairs;
    return true;
}

bool DsdDecoder::fillPending() {
    pendingPos_ = 0;
    pendingCount_ = 0;
    const int64_t buffered = static_cast<int64_t>(blockLen_ - blockPos_);
    const int64_t totalBytes = bytesRemaining_ + buffered + (hasCarry_ ? 1 : 0);
    if (totalBytes <= 0) return false;

    // Number of DoP frames left: 2 DSD bytes per channel per frame.
    const size_t n = static_cast<size_t>(
        std::min<int64_t>((totalBytes + 1) / 2, static_cast<int64_t>(kBatchFrames))
    );
    pending_.resize(n * 2);
    size_t produced = 0;

    while (produced < n) {
        if (!hasCarry_) {
            if (blockPos_ >= blockLen_ && !fillBlock()) break;
            if (blockPos_ >= blockLen_) break;
            carryA_ = blockA_[blockPos_];
            carryB_ = blockB_[blockPos_];
            ++blockPos_;
            hasCarry_ = true;
        }
        uint8_t a1 = 0;
        uint8_t b1 = 0;
        if (blockPos_ >= blockLen_) {
            // Load the next block (also handles a DSF pad edge); zero-pad only
            // if the file has no more DSD bytes (odd byte count).
            if (fillBlock() && blockPos_ < blockLen_) {
                a1 = blockA_[blockPos_];
                b1 = blockB_[blockPos_];
                ++blockPos_;
            }
        } else {
            a1 = blockA_[blockPos_];
            b1 = blockB_[blockPos_];
            ++blockPos_;
        }
        packFrame(pending_.data() + produced * 2, carryA_, a1, carryB_, b1);
        hasCarry_ = false;
        ++produced;
    }

    pendingCount_ = produced * 2;
    return produced > 0;
}

int64_t DsdDecoder::readFrames(float* out, int64_t maxFrames) {
    if (!file_.isOpen() || out == nullptr || maxFrames <= 0) return 0;

    int64_t written = 0;
    while (written < maxFrames) {
        if (pendingPos_ >= pendingCount_) {
            if (!fillPending()) break;
        }
        const size_t framesAvailable = (pendingCount_ - pendingPos_) / 2;
        const int64_t take = std::min<int64_t>(
            maxFrames - written, static_cast<int64_t>(framesAvailable)
        );
        if (take <= 0) break;
        std::memcpy(out + static_cast<size_t>(written) * 2,
                    pending_.data() + pendingPos_,
                    static_cast<size_t>(take) * 2 * sizeof(float));
        pendingPos_ += static_cast<size_t>(take) * 2;
        written += take;
    }
    return written;
}

bool DsdDecoder::seekStart() {
    if (!file_.isOpen()) return false;
    if (fseeko(file_.get(), static_cast<off_t>(dataOffset_), SEEK_SET) != 0) return false;
    bytesRemaining_ = totalBytes_;
    blockLen_ = 0;
    blockPos_ = 0;
    hasCarry_ = false;
    carryA_ = 0;
    carryB_ = 0;
    markerCounter_ = 0;
    pendingPos_ = 0;
    pendingCount_ = 0;
    return true;
}

} // namespace hires
