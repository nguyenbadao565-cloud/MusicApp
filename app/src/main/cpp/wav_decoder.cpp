#include "wav_decoder.h"

#include <android/log.h>
#include <algorithm>
#include <cstring>

namespace {
constexpr const char* kTag = "HiResWavDecoder";

uint16_t readU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t readU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool readExact(FILE* f, void* dst, size_t n) {
    return std::fread(dst, 1, n, f) == n;
}
} // namespace

namespace hires {

void WavDecoder::close() {
    file_.close();
    info_ = SourceInfo{};
    formatTag_ = 0;
    channels_ = 0;
    bytesPerSample_ = 0;
    dataOffset_ = 0;
    framesRead_ = 0;
    scratch_.clear();
}

bool WavDecoder::openFd(int fd) {
    close();
    if (!file_.openFromFd(fd)) return false;
    FILE* f = file_.get();

    uint8_t header[12];
    if (fseeko(f, 0, SEEK_SET) != 0 ||
        !readExact(f, header, sizeof(header)) ||
        std::memcmp(header, "RIFF", 4) != 0 ||
        std::memcmp(header + 8, "WAVE", 4) != 0) {
        close();
        return false;
    }

    bool haveFmt = false;
    bool haveData = false;
    uint32_t dataSize = 0;
    int64_t dataOffset = 0;
    uint16_t formatTag = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;

    while (!(haveFmt && haveData)) {
        uint8_t chunkHeader[8];
        if (!readExact(f, chunkHeader, sizeof(chunkHeader))) break;

        const uint32_t chunkSize = readU32(chunkHeader + 4);
        const int64_t chunkStart = static_cast<int64_t>(ftello(f));

        if (std::memcmp(chunkHeader, "fmt ", 4) == 0) {
            uint8_t fmt[64] = {0};
            const size_t toRead = std::min<size_t>(chunkSize, sizeof(fmt));
            if (toRead < 16 || !readExact(f, fmt, toRead)) break;

            formatTag = readU16(fmt + 0);
            channels = readU16(fmt + 2);
            sampleRate = readU32(fmt + 4);
            bitsPerSample = readU16(fmt + 14);
            if (formatTag == 0xFFFE && toRead >= 40) {
                // WAVE_FORMAT_EXTENSIBLE: real format tag is the first 2 bytes of SubFormat.
                formatTag = readU16(fmt + 24);
            }
            haveFmt = true;
            const int64_t next = chunkStart + static_cast<int64_t>(chunkSize) + (chunkSize & 1u);
            if (fseeko(f, next, SEEK_SET) != 0) break;
        } else if (std::memcmp(chunkHeader, "data", 4) == 0) {
            dataOffset = chunkStart;
            dataSize = chunkSize;
            if (dataSize == 0 || dataSize == 0xFFFFFFFFu) {
                fseeko(f, 0, SEEK_END);
                const int64_t fileEnd = static_cast<int64_t>(ftello(f));
                dataSize = fileEnd > chunkStart ? static_cast<uint32_t>(fileEnd - chunkStart) : 0;
            }
            haveData = true;
            const int64_t next = chunkStart + static_cast<int64_t>(dataSize) + (dataSize & 1u);
            if (fseeko(f, next, SEEK_SET) != 0) break;
        } else {
            const int64_t next = chunkStart + static_cast<int64_t>(chunkSize) + (chunkSize & 1u);
            if (fseeko(f, next, SEEK_SET) != 0) break;
        }
    }

    const bool supportedFormat = (formatTag == 1 || formatTag == 3);
    const bool supportedBits = (formatTag == 1)
                                   ? (bitsPerSample == 8 || bitsPerSample == 16 ||
                                      bitsPerSample == 24 || bitsPerSample == 32)
                                   : (bitsPerSample == 32 || bitsPerSample == 64);
    if (!haveFmt || !haveData || !supportedFormat || !supportedBits ||
        channels == 0 || channels > 8 || sampleRate == 0 || dataSize == 0) {
        __android_log_print(
            ANDROID_LOG_ERROR, kTag,
            "Unsupported or malformed WAV (fmt=%u, ch=%u, rate=%u, bits=%u, data=%u)",
            formatTag, channels, sampleRate, bitsPerSample, dataSize
        );
        close();
        return false;
    }

    formatTag_ = formatTag;
    channels_ = channels;
    bytesPerSample_ = bitsPerSample / 8;
    dataOffset_ = dataOffset;
    framesRead_ = 0;

    info_.codec = Codec::Wav;
    info_.sampleRate = static_cast<int32_t>(sampleRate);
    info_.channels = static_cast<int32_t>(channels);
    info_.bitDepth = static_cast<int32_t>(bitsPerSample);
    info_.floatSource = (formatTag == 3);
    info_.isDsd = false;
    const int64_t bytesPerFrame = static_cast<int64_t>(channels) * bytesPerSample_;
    info_.totalFrames = static_cast<int64_t>(dataSize) / bytesPerFrame;

    if (fseeko(f, dataOffset_, SEEK_SET) != 0) {
        close();
        return false;
    }

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "Opened WAV: %d Hz, %d ch, %d-bit %s, %lld frames",
        info_.sampleRate, info_.channels, info_.bitDepth,
        formatTag == 3 ? "float" : "PCM",
        static_cast<long long>(info_.totalFrames)
    );
    return true;
}

bool WavDecoder::seekStart() {
    if (!file_.isOpen()) return false;
    if (fseeko(file_.get(), dataOffset_, SEEK_SET) != 0) return false;
    framesRead_ = 0;
    return true;
}

int64_t WavDecoder::readFrames(float* out, int64_t maxFrames) {
    if (!file_.isOpen() || out == nullptr || maxFrames <= 0) return 0;

    const int64_t remaining = info_.totalFrames - framesRead_;
    const int64_t framesToRead = std::min(maxFrames, remaining);
    if (framesToRead <= 0) return 0;

    const int64_t bytesPerFrame = static_cast<int64_t>(channels_) * bytesPerSample_;
    const size_t bytesToRead = static_cast<size_t>(framesToRead * bytesPerFrame);
    if (scratch_.size() < bytesToRead) scratch_.resize(bytesToRead);

    const size_t bytesRead = std::fread(scratch_.data(), 1, bytesToRead, file_.get());
    const int64_t framesRead = static_cast<int64_t>(bytesRead) / bytesPerFrame;
    if (framesRead <= 0) return 0;

    const size_t sampleCount = static_cast<size_t>(framesRead) * static_cast<size_t>(channels_);
    const uint8_t* src = scratch_.data();
    float* dst = out;

    if (formatTag_ == 1) {
        switch (info_.bitDepth) {
            case 8:
                for (size_t i = 0; i < sampleCount; ++i) {
                    dst[i] = (static_cast<float>(src[i]) - 128.0f) / 128.0f;
                }
                break;
            case 16: {
                const auto* samples = reinterpret_cast<const int16_t*>(src);
                for (size_t i = 0; i < sampleCount; ++i) {
                    dst[i] = static_cast<float>(samples[i]) / 32768.0f;
                }
                break;
            }
            case 24:
                for (size_t i = 0; i < sampleCount; ++i) {
                    const uint8_t* p = src + i * 3;
                    int32_t value = static_cast<int32_t>(p[0]) |
                                    (static_cast<int32_t>(p[1]) << 8) |
                                    (static_cast<int32_t>(p[2]) << 16);
                    if (value & 0x800000) value |= ~0xFFFFFF;
                    dst[i] = static_cast<float>(value) / 8388608.0f;
                }
                break;
            case 32: {
                const auto* samples = reinterpret_cast<const int32_t*>(src);
                for (size_t i = 0; i < sampleCount; ++i) {
                    dst[i] = static_cast<float>(static_cast<double>(samples[i]) / 2147483648.0);
                }
                break;
            }
            default:
                break;
        }
    } else {
        if (info_.bitDepth == 32) {
            std::memcpy(dst, src, sampleCount * sizeof(float));
        } else if (info_.bitDepth == 64) {
            const auto* samples = reinterpret_cast<const double*>(src);
            for (size_t i = 0; i < sampleCount; ++i) {
                dst[i] = static_cast<float>(samples[i]);
            }
        }
    }

    framesRead_ += framesRead;
    return framesRead;
}

int64_t WavDecoder::readFramesI32(int32_t* out, int64_t maxFrames) {
    if (!file_.isOpen() || out == nullptr || maxFrames <= 0 || formatTag_ != 1) return 0;

    const int64_t remaining = info_.totalFrames - framesRead_;
    const int64_t framesToRead = std::min(maxFrames, remaining);
    if (framesToRead <= 0) return 0;

    const int64_t bytesPerFrame = static_cast<int64_t>(channels_) * bytesPerSample_;
    const size_t bytesToRead = static_cast<size_t>(framesToRead * bytesPerFrame);
    if (scratch_.size() < bytesToRead) scratch_.resize(bytesToRead);

    const size_t bytesRead = std::fread(scratch_.data(), 1, bytesToRead, file_.get());
    const int64_t framesRead = static_cast<int64_t>(bytesRead) / bytesPerFrame;
    if (framesRead <= 0) return 0;

    const size_t sampleCount = static_cast<size_t>(framesRead) * static_cast<size_t>(channels_);
    const uint8_t* src = scratch_.data();

    switch (info_.bitDepth) {
        case 8:
            for (size_t i = 0; i < sampleCount; ++i) {
                out[i] = (static_cast<int32_t>(src[i]) - 128) << 24;
            }
            break;
        case 16: {
            const auto* samples = reinterpret_cast<const int16_t*>(src);
            for (size_t i = 0; i < sampleCount; ++i) {
                out[i] = static_cast<int32_t>(samples[i]) << 16;
            }
            break;
        }
        case 24:
            for (size_t i = 0; i < sampleCount; ++i) {
                const uint8_t* p = src + i * 3;
                int32_t value = static_cast<int32_t>(p[0]) |
                                (static_cast<int32_t>(p[1]) << 8) |
                                (static_cast<int32_t>(p[2]) << 16);
                if (value & 0x800000) value |= ~0xFFFFFF;
                out[i] = value << 8;
            }
            break;
        case 32:
            std::memcpy(out, src, sampleCount * sizeof(int32_t));
            break;
        default:
            return 0;
    }

    framesRead_ += framesRead;
    return framesRead;
}

} // namespace hires
