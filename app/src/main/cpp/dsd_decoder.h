#ifndef HIRES_PLAYER_DSD_DECODER_H
#define HIRES_PLAYER_DSD_DECODER_H

#include "decoder.h"

#include <vector>

namespace hires {

/// Reads DSD sources (DSF and DSDIFF / DFF) and packs them into DoP
/// (DSD over PCM) 24-bit frames so they can travel through the PCM output
/// path. Only stereo DSD is supported. The output "PCM" rate is dsdRate / 16
/// (DSD64 -> 176.4 kHz, DSD128 -> 352.8 kHz, DSD256 -> 705.6 kHz).
class DsdDecoder final : public AudioDecoder {
public:
    DsdDecoder() = default;
    ~DsdDecoder() override { close(); }

    bool openFd(int fd) override;
    const SourceInfo& info() const override { return info_; }
    int64_t readFrames(float* out, int64_t maxFrames) override;
    bool seekStart() override;
    void close() override;

private:
    bool parseDsf();
    bool parseDff();
    bool fillBlock();
    bool fillPending();
    void packFrame(float* dst, uint8_t a0, uint8_t a1, uint8_t b0, uint8_t b1);

    FdFile file_;
    SourceInfo info_{};
    bool isDsf_ = false;
    bool reverseBits_ = false;   // DSF 1-bit order is LSB first
    int64_t dataOffset_ = 0;
    int64_t totalBytes_ = 0;     // DSD bytes per channel in the data chunk
    int64_t bytesRemaining_ = 0; // DSD bytes per channel not yet read from disk
    uint32_t blockSize_ = 0;     // DSF block size per channel, in bytes
    // Current block of DSD bytes per channel: blockLen_ real bytes, blockPos_
    // bytes already consumed. A short final DSF block is padded on disk to
    // blockSize_ (zeros that must be skipped, not emitted).
    size_t blockLen_ = 0;
    size_t blockPos_ = 0;
    std::vector<uint8_t> blockA_;
    std::vector<uint8_t> blockB_;
    // DoP frames carry 2 DSD bytes per channel; an odd byte count leaves one
    // pending byte carried over until the next DSD byte (or zero padding).
    bool hasCarry_ = false;
    uint8_t carryA_ = 0;
    uint8_t carryB_ = 0;
    uint32_t markerCounter_ = 0;
    std::vector<uint8_t> raw_;
    std::vector<float> pending_;
    size_t pendingPos_ = 0;
    size_t pendingCount_ = 0;
};

} // namespace hires

#endif // HIRES_PLAYER_DSD_DECODER_H
