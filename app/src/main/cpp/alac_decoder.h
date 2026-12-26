#ifndef HIRES_PLAYER_ALAC_DECODER_H
#define HIRES_PLAYER_ALAC_DECODER_H

#include "decoder.h"

#include <memory>
#include <vector>

class ALACDecoder; // Apple reference decoder, defined in third_party/alac

namespace hires {

/// Apple Lossless (ALAC) decoder for MP4/M4A containers. The MP4 sample
/// tables (stsd/stsz/stsc/stco) are demuxed manually and each packet is
/// decoded with Apple's reference decoder.
class AlacDecoder final : public AudioDecoder {
public:
    AlacDecoder();
    ~AlacDecoder() override;

    bool openFd(int fd) override;
    const SourceInfo& info() const override { return info_; }
    int64_t readFrames(float* out, int64_t maxFrames) override;
    bool supportsInt32() const override { return true; }
    int64_t readFramesI32(int32_t* out, int64_t maxFrames) override;
    bool seekStart() override;
    void close() override;

private:
    bool parseMoov(const uint8_t* data, size_t size);
    bool decodePacket(int64_t index, uint32_t& outFrames);
    bool decodeNextPacket();

    FdFile file_;
    SourceInfo info_{};
    std::unique_ptr<ALACDecoder> decoder_;
    int32_t channels_ = 0;
    int32_t bitDepth_ = 0;
    int32_t bytesPerSample_ = 0;
    uint32_t frameLength_ = 0;
    int64_t totalPackets_ = 0;
    int64_t nextPacket_ = 0;

    std::vector<uint32_t> sampleSizes_;
    std::vector<uint64_t> sampleOffsets_;
    std::vector<uint8_t> packetBuf_;
    std::vector<uint8_t> decodeBuf_;
    std::vector<float> pending_;
    std::vector<int32_t> pendingI32_;
    size_t pendingPos_ = 0;
    size_t pendingCount_ = 0;
};

} // namespace hires

#endif // HIRES_PLAYER_ALAC_DECODER_H
