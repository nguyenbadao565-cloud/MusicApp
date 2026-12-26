#include "alac_decoder.h"

#include "ALACBitUtilities.h"
#include "ALACDecoder.h"

#include <android/log.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
constexpr const char* kTag = "HiResAlacDecoder";
constexpr int64_t kMaxMoovBytes = 64ll * 1024 * 1024;
constexpr uint64_t kMaxSampleCount = 30ull * 1000 * 1000;
constexpr uint32_t kMaxPacketBytes = 16u * 1024 * 1024;
constexpr uint32_t kMaxFrameLength = 65536;

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t be64(const uint8_t* p) {
    return (static_cast<uint64_t>(be32(p)) << 32) | static_cast<uint64_t>(be32(p + 4));
}

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

struct MemBox {
    uint32_t type = 0;
    const uint8_t* payload = nullptr;
    size_t size = 0;

    bool next(const uint8_t*& cursor, const uint8_t* end) {
        if (end - cursor < 8) return false;
        uint64_t boxSize = be32(cursor);
        const uint32_t boxType = be32(cursor + 4);
        size_t header = 8;
        if (boxSize == 1) {
            if (end - cursor < 16) return false;
            boxSize = be64(cursor + 8);
            header = 16;
        } else if (boxSize == 0) {
            boxSize = static_cast<uint64_t>(end - cursor);
        }
        if (boxSize < header || boxSize > static_cast<uint64_t>(end - cursor)) return false;
        type = boxType;
        payload = cursor + header;
        size = static_cast<size_t>(boxSize - header);
        cursor += static_cast<size_t>(boxSize);
        return true;
    }
};

bool findBox(const uint8_t* data, size_t size, uint32_t wanted, MemBox& out) {
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    MemBox box;
    while (box.next(cursor, end)) {
        if (box.type == wanted) {
            out = box;
            return true;
        }
    }
    return false;
}

struct ParsedTrack {
    std::vector<uint8_t> cookie;
    std::vector<uint32_t> sampleSizes;
    std::vector<uint64_t> sampleOffsets;
    uint32_t frameLength = 0;
    uint32_t channels = 0;
    uint32_t bitDepth = 0;
    uint32_t sampleRate = 0;
};

// Looks for an 'alac' configuration box among the child boxes in
// [start, size). QuickTime/iTunes files wrap it in a 'wave' box inside an
// 'mp4a' sample entry; ffmpeg writes an 'alac' sample entry that directly
// contains the 'alac' configuration box.
bool findAlacCookie(const uint8_t* data, uint64_t size, uint64_t start,
                    std::vector<uint8_t>& cookie, int depth) {
    if (depth > 3) return false;
    uint64_t off = start;
    while (off + 8 <= size) {
        const uint64_t boxSize = be32(data + off);
        const uint32_t boxType = be32(data + off + 4);
        if (boxSize < 8 || off + boxSize > size) return false;
        if (boxType == fourcc('a', 'l', 'a', 'c') && boxSize >= 12) {
            // The whole box (size + 'alac' + version/flags + 24-byte config)
            // is directly accepted by ALACDecoder::Init as a magic cookie.
            cookie.assign(data + off, data + off + boxSize);
            return true;
        }
        if (boxType == fourcc('w', 'a', 'v', 'e') &&
            findAlacCookie(data + off + 8, boxSize - 8, 0, cookie, depth + 1)) {
            return true;
        }
        off += boxSize;
    }
    return false;
}

bool parseStsd(const uint8_t* p, size_t n, ParsedTrack& out) {
    if (n < 8) return false;
    uint64_t pos = 8; // version/flags + entry_count
    while (pos + 8 <= n) {
        const uint64_t entrySize = be32(p + pos);
        const uint32_t entryType = be32(p + pos + 4);
        if (entrySize < 8 || pos + entrySize > n) return false;

        if ((entryType == fourcc('a', 'l', 'a', 'c') ||
             entryType == fourcc('m', 'p', '4', 'a')) && entrySize >= 36) {
            const uint8_t* entry = p + pos;
            // AudioSampleEntry fields: 6 reserved + 2 data ref index + 8 reserved
            // + 2 channels + 2 sample size + 2 pre_defined + 2 reserved + 4 rate.
            const uint32_t entryChannels = (static_cast<uint32_t>(entry[24]) << 8) | entry[25];
            const uint32_t entrySampleSize = (static_cast<uint32_t>(entry[26]) << 8) | entry[27];

            // Child boxes start after the 36-byte AudioSampleEntry header;
            // QuickTime sound sample description v1 adds 16 bytes, v2 adds 36.
            const uint32_t sampleEntryVersion = (static_cast<uint32_t>(entry[16]) << 8) | entry[17];
            uint64_t off = 36;
            if (sampleEntryVersion == 1) {
                off += 16;
            } else if (sampleEntryVersion == 2) {
                off += 36;
            }
            if (findAlacCookie(entry, entrySize, off, out.cookie, 0)) {
                out.channels = entryChannels;
                out.bitDepth = entrySampleSize;
                return true;
            }
        }
        pos += entrySize;
    }
    return false;
}

bool parseStsz(const uint8_t* p, size_t n, std::vector<uint32_t>& sizes, uint64_t& sampleCount) {
    if (n < 12) return false;
    const uint32_t sampleSize = be32(p + 4);
    sampleCount = be32(p + 8);
    if (sampleCount == 0 || sampleCount > kMaxSampleCount) return false;

    sizes.clear();
    sizes.reserve(static_cast<size_t>(sampleCount));
    if (sampleSize != 0) {
        sizes.assign(static_cast<size_t>(sampleCount), sampleSize);
        return true;
    }
    if (n < 12 + sampleCount * 4) return false;
    for (uint64_t i = 0; i < sampleCount; ++i) {
        sizes.push_back(be32(p + 12 + i * 4));
    }
    return true;
}

struct StscEntry {
    uint32_t firstChunk;
    uint32_t samplesPerChunk;
};

bool parseStsc(const uint8_t* p, size_t n, std::vector<StscEntry>& entries) {
    if (n < 8) return false;
    const uint32_t count = be32(p + 4);
    if (count == 0 || static_cast<uint64_t>(count) * 12 + 8 > n) return false;
    entries.clear();
    entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = p + 8 + i * 12;
        StscEntry entry;
        entry.firstChunk = be32(e);
        entry.samplesPerChunk = be32(e + 4);
        if (entry.firstChunk == 0 || entry.samplesPerChunk == 0) return false;
        if (!entries.empty() && entry.firstChunk <= entries.back().firstChunk) return false;
        entries.push_back(entry);
    }
    return entries.front().firstChunk == 1;
}

bool parseChunkOffsets(const uint8_t* p, size_t n, bool wide, std::vector<uint64_t>& offsets) {
    if (n < 8) return false;
    const uint32_t count = be32(p + 4);
    const uint64_t need = 8 + static_cast<uint64_t>(count) * (wide ? 8 : 4);
    if (need > n) return false;
    offsets.clear();
    offsets.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = p + 8 + i * (wide ? 8 : 4);
        offsets.push_back(wide ? be64(e) : static_cast<uint64_t>(be32(e)));
    }
    return count > 0;
}

bool parseTrack(const uint8_t* trak, size_t trakSize, ParsedTrack& out) {
    MemBox mdia;
    if (!findBox(trak, trakSize, fourcc('m', 'd', 'i', 'a'), mdia)) return false;

    MemBox hdlr;
    if (!findBox(mdia.payload, mdia.size, fourcc('h', 'd', 'l', 'r'), hdlr) || hdlr.size < 12) {
        return false;
    }
    if (be32(hdlr.payload + 8) != fourcc('s', 'o', 'u', 'n')) return false;

    MemBox minf;
    if (!findBox(mdia.payload, mdia.size, fourcc('m', 'i', 'n', 'f'), minf)) return false;
    MemBox stbl;
    if (!findBox(minf.payload, minf.size, fourcc('s', 't', 'b', 'l'), stbl)) return false;

    MemBox stsd;
    MemBox stsz;
    MemBox stsc;
    MemBox stco;
    MemBox co64;
    if (!findBox(stbl.payload, stbl.size, fourcc('s', 't', 's', 'd'), stsd)) return false;
    if (!findBox(stbl.payload, stbl.size, fourcc('s', 't', 's', 'z'), stsz)) return false;
    if (!findBox(stbl.payload, stbl.size, fourcc('s', 't', 's', 'c'), stsc)) return false;
    const bool hasStco = findBox(stbl.payload, stbl.size, fourcc('s', 't', 'c', 'o'), stco);
    const bool hasCo64 = findBox(stbl.payload, stbl.size, fourcc('c', 'o', '6', '4'), co64);
    if (!hasStco && !hasCo64) return false;

    if (!parseStsd(stsd.payload, stsd.size, out)) return false;

    uint64_t sampleCount = 0;
    if (!parseStsz(stsz.payload, stsz.size, out.sampleSizes, sampleCount)) return false;

    std::vector<StscEntry> stscEntries;
    if (!parseStsc(stsc.payload, stsc.size, stscEntries)) return false;

    std::vector<uint64_t> chunkOffsets;
    if (hasCo64) {
        if (!parseChunkOffsets(co64.payload, co64.size, true, chunkOffsets)) return false;
    } else {
        if (!parseChunkOffsets(stco.payload, stco.size, false, chunkOffsets)) return false;
    }

    // Expand chunk/sample tables into one file offset per sample.
    out.sampleOffsets.assign(static_cast<size_t>(sampleCount), 0);
    const uint64_t chunkCount = chunkOffsets.size();
    uint64_t sampleIndex = 0;
    for (size_t e = 0; e < stscEntries.size() && sampleIndex < sampleCount; ++e) {
        const uint64_t firstChunk = stscEntries[e].firstChunk;
        const uint64_t endChunk = (e + 1 < stscEntries.size())
                                      ? static_cast<uint64_t>(stscEntries[e + 1].firstChunk)
                                      : chunkCount + 1;
        if (firstChunk > chunkCount) break;
        for (uint64_t chunk = firstChunk; chunk < endChunk && chunk <= chunkCount; ++chunk) {
            uint64_t offset = chunkOffsets[static_cast<size_t>(chunk - 1)];
            for (uint32_t k = 0; k < stscEntries[e].samplesPerChunk && sampleIndex < sampleCount; ++k) {
                out.sampleOffsets[static_cast<size_t>(sampleIndex)] = offset;
                offset += out.sampleSizes[static_cast<size_t>(sampleIndex)];
                ++sampleIndex;
            }
        }
    }
    if (sampleIndex != sampleCount) {
        __android_log_print(ANDROID_LOG_ERROR, kTag,
                            "Sample table mismatch: mapped %llu of %llu samples",
                            static_cast<unsigned long long>(sampleIndex),
                            static_cast<unsigned long long>(sampleCount));
        return false;
    }
    return true;
}

} // namespace

namespace hires {

AlacDecoder::AlacDecoder() = default;

AlacDecoder::~AlacDecoder() {
    close();
}

void AlacDecoder::close() {
    decoder_.reset();
    file_.close();
    info_ = SourceInfo{};
    channels_ = 0;
    bitDepth_ = 0;
    bytesPerSample_ = 0;
    frameLength_ = 0;
    totalPackets_ = 0;
    nextPacket_ = 0;
    sampleSizes_.clear();
    sampleOffsets_.clear();
    packetBuf_.clear();
    decodeBuf_.clear();
    pending_.clear();
    pendingI32_.clear();
    pendingPos_ = 0;
    pendingCount_ = 0;
}

bool AlacDecoder::parseMoov(const uint8_t* data, size_t size) {
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    MemBox box;
    ParsedTrack parsed;
    bool found = false;
    while (box.next(cursor, end)) {
        if (box.type == fourcc('t', 'r', 'a', 'k')) {
            ParsedTrack candidate;
            if (parseTrack(box.payload, box.size, candidate)) {
                parsed = std::move(candidate);
                found = true;
                break;
            }
        }
    }
    if (!found) return false;

    decoder_ = std::make_unique<ALACDecoder>();
    int32_t status = decoder_->Init(parsed.cookie.data(), static_cast<uint32_t>(parsed.cookie.size()));
    if (status != ALAC_noErr && parsed.cookie.size() > 12) {
        // Some encoders store the bare 24-byte ALACSpecificConfig.
        status = decoder_->Init(parsed.cookie.data() + 12,
                                static_cast<uint32_t>(parsed.cookie.size() - 12));
    }
    if (status != ALAC_noErr) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "ALACDecoder::Init failed: %d", status);
        decoder_.reset();
        return false;
    }

    const ALACSpecificConfig& config = decoder_->mConfig;
    if (config.frameLength == 0 || config.frameLength > kMaxFrameLength ||
        config.numChannels == 0 || config.numChannels > 8 ||
        config.sampleRate == 0 ||
        (config.bitDepth != 16 && config.bitDepth != 20 &&
         config.bitDepth != 24 && config.bitDepth != 32)) {
        __android_log_print(
            ANDROID_LOG_ERROR, kTag,
            "Unsupported ALAC config: frameLength=%u, ch=%u, bits=%u, rate=%u",
            config.frameLength, config.numChannels, config.bitDepth, config.sampleRate
        );
        decoder_.reset();
        return false;
    }

    channels_ = static_cast<int32_t>(config.numChannels);
    bitDepth_ = static_cast<int32_t>(config.bitDepth);
    bytesPerSample_ = (bitDepth_ + 7) / 8;
    frameLength_ = config.frameLength;
    sampleSizes_ = std::move(parsed.sampleSizes);
    sampleOffsets_ = std::move(parsed.sampleOffsets);
    totalPackets_ = static_cast<int64_t>(sampleSizes_.size());
    return totalPackets_ > 0;
}

bool AlacDecoder::openFd(int fd) {
    close();
    if (!file_.openFromFd(fd)) return false;
    FILE* f = file_.get();

    if (fseeko(f, 0, SEEK_END) != 0) {
        close();
        return false;
    }
    const int64_t fileSize = static_cast<int64_t>(ftello(f));
    if (fileSize < 16) {
        close();
        return false;
    }

    bool parsed = false;
    int64_t pos = 0;
    while (pos + 8 <= fileSize) {
        if (fseeko(f, pos, SEEK_SET) != 0) break;
        uint8_t hdr[8];
        if (std::fread(hdr, 1, 8, f) != 8) break;
        uint64_t boxSize = be32(hdr);
        const uint32_t boxType = be32(hdr + 4);
        int64_t headerSize = 8;
        if (boxSize == 1) {
            uint8_t ext[8];
            if (std::fread(ext, 1, 8, f) != 8) break;
            boxSize = be64(ext);
            headerSize = 16;
        } else if (boxSize == 0) {
            boxSize = static_cast<uint64_t>(fileSize - pos);
        }
        if (boxSize < static_cast<uint64_t>(headerSize)) break;
        const int64_t payloadPos = pos + headerSize;
        int64_t payloadSize = static_cast<int64_t>(boxSize) - headerSize;
        if (payloadPos + payloadSize > fileSize) payloadSize = fileSize - payloadPos;
        if (payloadSize < 0) break;

        if (boxType == fourcc('m', 'o', 'o', 'v')) {
            if (payloadSize > kMaxMoovBytes) {
                __android_log_print(ANDROID_LOG_ERROR, kTag, "moov box too large: %lld",
                                    static_cast<long long>(payloadSize));
                break;
            }
            std::vector<uint8_t> moov(static_cast<size_t>(payloadSize));
            if (fseeko(f, payloadPos, SEEK_SET) != 0 ||
                std::fread(moov.data(), 1, moov.size(), f) != moov.size()) {
                break;
            }
            parsed = parseMoov(moov.data(), moov.size());
            break;
        }
        pos = payloadPos + payloadSize;
    }

    if (!parsed) {
        close();
        return false;
    }

    // Every packet must lie inside the file.
    for (int64_t i = 0; i < totalPackets_; ++i) {
        const uint64_t off = sampleOffsets_[static_cast<size_t>(i)];
        const uint64_t sz = sampleSizes_[static_cast<size_t>(i)];
        if (off + sz > static_cast<uint64_t>(fileSize) || sz > kMaxPacketBytes) {
            __android_log_print(ANDROID_LOG_ERROR, kTag,
                                "Packet %lld out of range (offset=%llu, size=%llu)",
                                static_cast<long long>(i),
                                static_cast<unsigned long long>(off),
                                static_cast<unsigned long long>(sz));
            close();
            return false;
        }
    }

    // Decode the final packet once to learn the exact number of frames when the
    // last packet is a partial frame.
    const size_t decodeBytes = static_cast<size_t>(frameLength_) *
                               static_cast<size_t>(channels_) *
                               static_cast<size_t>(bytesPerSample_);
    decodeBuf_.assign(decodeBytes, 0);
    pending_.reserve(decodeBytes / static_cast<size_t>(bytesPerSample_));

    uint32_t lastFrames = frameLength_;
    {
        uint32_t probeFrames = 0;
        if (decodePacket(totalPackets_ - 1, probeFrames) && probeFrames > 0) {
            lastFrames = probeFrames;
        }
    }
    nextPacket_ = 0;
    pendingCount_ = 0;
    pendingPos_ = 0;

    info_.codec = Codec::Alac;
    info_.sampleRate = static_cast<int32_t>(decoder_->mConfig.sampleRate);
    info_.channels = channels_;
    info_.bitDepth = bitDepth_;
    info_.floatSource = false;
    info_.isDsd = false;
    info_.totalFrames = (totalPackets_ - 1) * static_cast<int64_t>(frameLength_) +
                        static_cast<int64_t>(lastFrames);

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "Opened ALAC: %d Hz, %d ch, %d-bit, %lld packets, %lld frames",
        info_.sampleRate, info_.channels, info_.bitDepth,
        static_cast<long long>(totalPackets_),
        static_cast<long long>(info_.totalFrames)
    );
    return true;
}

bool AlacDecoder::decodePacket(int64_t index, uint32_t& outFrames) {
    outFrames = 0;
    if (!decoder_ || index < 0 || index >= totalPackets_) return false;

    const uint32_t packetSize = sampleSizes_[static_cast<size_t>(index)];
    const uint64_t packetOffset = sampleOffsets_[static_cast<size_t>(index)];
    if (packetSize < 4 || packetSize > kMaxPacketBytes) return false;

    // Pad with zeros so the bit reader can never walk past the allocation on
    // slightly malformed packets.
    constexpr size_t kPadding = 64;
    packetBuf_.assign(static_cast<size_t>(packetSize) + kPadding, 0);
    if (fseeko(file_.get(), static_cast<off_t>(packetOffset), SEEK_SET) != 0) return false;
    if (std::fread(packetBuf_.data(), 1, packetSize, file_.get()) != packetSize) return false;

    const size_t decodeBytes = static_cast<size_t>(frameLength_) *
                               static_cast<size_t>(channels_) *
                               static_cast<size_t>(bytesPerSample_);
    if (decodeBuf_.size() < decodeBytes) decodeBuf_.assign(decodeBytes, 0);

    BitBuffer bits{};
    BitBufferInit(&bits, packetBuf_.data(), packetSize);
    uint32_t numSamples = 0;
    const int32_t status = decoder_->Decode(
        &bits, decodeBuf_.data(), frameLength_,
        static_cast<uint32_t>(channels_), &numSamples
    );
    if (status != ALAC_noErr || numSamples == 0 || numSamples > frameLength_) {
        __android_log_print(ANDROID_LOG_ERROR, kTag,
                            "Decode failed at packet %lld (status=%d, samples=%u)",
                            static_cast<long long>(index), status, numSamples);
        return false;
    }

    const size_t sampleCount = static_cast<size_t>(numSamples) * static_cast<size_t>(channels_);
    pending_.resize(sampleCount);
    pendingI32_.resize(sampleCount);
    const uint8_t* src = decodeBuf_.data();

    switch (bitDepth_) {
        case 16: {
            for (size_t i = 0; i < sampleCount; ++i) {
                const int16_t v = static_cast<int16_t>(
                    static_cast<uint16_t>(src[i * 2]) |
                    (static_cast<uint16_t>(src[i * 2 + 1]) << 8)
                );
                pending_[i] = static_cast<float>(v) * (1.0f / 32768.0f);
                pendingI32_[i] = static_cast<int32_t>(v) << 16;
            }
            break;
        }
        case 20:
        case 24: {
            // Apple's decoder writes 24-bit samples low-byte first; 20-bit
            // samples are left-aligned in the same 3-byte slot.
            for (size_t i = 0; i < sampleCount; ++i) {
                const uint8_t* p = src + i * 3;
                int32_t v = static_cast<int32_t>(p[0]) |
                            (static_cast<int32_t>(p[1]) << 8) |
                            (static_cast<int32_t>(p[2]) << 16);
                if (v & 0x800000) v |= ~0xFFFFFF;
                pending_[i] = static_cast<float>(v) * (1.0f / 8388608.0f);
                pendingI32_[i] = v << 8;
            }
            break;
        }
        case 32: {
            for (size_t i = 0; i < sampleCount; ++i) {
                const uint8_t* p = src + i * 4;
                const int32_t v = static_cast<int32_t>(
                    static_cast<uint32_t>(p[0]) |
                    (static_cast<uint32_t>(p[1]) << 8) |
                    (static_cast<uint32_t>(p[2]) << 16) |
                    (static_cast<uint32_t>(p[3]) << 24)
                );
                pending_[i] = static_cast<float>(static_cast<double>(v) / 2147483648.0);
                pendingI32_[i] = v;
            }
            break;
        }
        default:
            return false;
    }

    outFrames = numSamples;
    return true;
}

bool AlacDecoder::decodeNextPacket() {
    if (nextPacket_ >= totalPackets_) return false;
    pendingPos_ = 0;
    pendingCount_ = 0;
    uint32_t frames = 0;
    if (!decodePacket(nextPacket_, frames)) {
        nextPacket_ = totalPackets_; // stop on corrupt packet
        return false;
    }
    ++nextPacket_;
    pendingCount_ = pending_.size();
    return pendingCount_ > 0;
}

int64_t AlacDecoder::readFrames(float* out, int64_t maxFrames) {
    if (!decoder_ || out == nullptr || maxFrames <= 0) return 0;

    int64_t framesWritten = 0;
    const size_t channels = static_cast<size_t>(channels_);
    while (framesWritten < maxFrames) {
        if (pendingPos_ >= pendingCount_) {
            if (!decodeNextPacket()) break;
        }
        const size_t framesAvailable = (pendingCount_ - pendingPos_) / channels;
        const int64_t framesToCopy = std::min<int64_t>(
            maxFrames - framesWritten, static_cast<int64_t>(framesAvailable)
        );
        if (framesToCopy <= 0) break;
        const size_t samples = static_cast<size_t>(framesToCopy) * channels;
        std::memcpy(out + static_cast<size_t>(framesWritten) * channels,
                    pending_.data() + pendingPos_, samples * sizeof(float));
        pendingPos_ += samples;
        framesWritten += framesToCopy;
    }
    return framesWritten;
}

int64_t AlacDecoder::readFramesI32(int32_t* out, int64_t maxFrames) {
    if (!decoder_ || out == nullptr || maxFrames <= 0) return 0;

    int64_t framesWritten = 0;
    const size_t channels = static_cast<size_t>(channels_);
    while (framesWritten < maxFrames) {
        if (pendingPos_ >= pendingCount_) {
            if (!decodeNextPacket()) break;
        }
        const size_t framesAvailable = (pendingCount_ - pendingPos_) / channels;
        const int64_t framesToCopy = std::min<int64_t>(
            maxFrames - framesWritten, static_cast<int64_t>(framesAvailable)
        );
        if (framesToCopy <= 0) break;
        const size_t samples = static_cast<size_t>(framesToCopy) * channels;
        std::memcpy(out + static_cast<size_t>(framesWritten) * channels,
                    pendingI32_.data() + pendingPos_, samples * sizeof(int32_t));
        pendingPos_ += samples;
        framesWritten += framesToCopy;
    }
    return framesWritten;
}

bool AlacDecoder::seekStart() {
    if (!file_.isOpen() || !decoder_) return false;
    nextPacket_ = 0;
    pendingPos_ = 0;
    pendingCount_ = 0;
    return true;
}

} // namespace hires
