#ifndef HIRES_PLAYER_SACD_DECODER_H
#define HIRES_PLAYER_SACD_DECODER_H

#include "decoder.h"
#include "sacd_iso.h"

#include <string>
#include <vector>

namespace hires {

/// Streams one stereo track of an SACD ISO image (Scarlet Book, 2048-byte
/// sectors) as DoP frames: uncompressed DSD frames are reassembled from the
/// audio sectors (audio packets, channel-interleaved DSD bytes, MSB first) and
/// packed into 24-bit DoP words carried at 176.4 kHz (DSD64 / 16).
///
/// DST-compressed audio sectors (header bit 0 set) are detected and reported
/// as unsupported; the decoder performs no DST decompression.
class SacdIsoDecoder final : public AudioDecoder {
public:
    explicit SacdIsoDecoder(int32_t trackIndex = 0);
    ~SacdIsoDecoder() override { close(); }

    bool openFd(int fd) override;
    const SourceInfo& info() const override { return info_; }
    int64_t readFrames(float* out, int64_t maxFrames) override;
    bool seekStart() override;
    void close() override;

    /// Human-readable reason of the last open/playback failure (empty if none).
    const std::string& lastError() const { return error_; }

private:
    static constexpr int32_t kSectorsPerBatch = 32;

    bool beginTrack();
    bool fillPending();
    void processSector(const uint8_t* sector);
    void convertFrame(const uint8_t* frame);

    FdFile file_;
    SourceInfo info_{};
    int32_t trackIndex_ = 0;
    SacdDiscInfo disc_;
    int64_t fileSize_ = 0;
    bool dstEncountered_ = false;
    std::string error_;

    uint32_t trackLengthLsn_ = 0;
    uint32_t nextLsn_ = 0;
    uint32_t sectorsRemaining_ = 0;

    std::vector<uint8_t> sectorBuf_;
    std::vector<uint8_t> frameBuf_;
    size_t frameSize_ = 0;
    bool frameStarted_ = false;
    uint32_t markerCounter_ = 0;

    std::vector<float> pending_;
    size_t pendingPos_ = 0;
    size_t pendingCount_ = 0;
};

} // namespace hires

#endif // HIRES_PLAYER_SACD_DECODER_H
