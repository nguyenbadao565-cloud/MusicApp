#ifndef HIRES_PLAYER_WAV_DECODER_H
#define HIRES_PLAYER_WAV_DECODER_H

#include "decoder.h"

#include <vector>

namespace hires {

/// Streaming decoder for RIFF/WAVE PCM (8/16/24/32-bit) and IEEE float
/// (32/64-bit) files, including WAVE_FORMAT_EXTENSIBLE.
class WavDecoder final : public AudioDecoder {
public:
    WavDecoder() = default;
    ~WavDecoder() override { close(); }

    bool openFd(int fd) override;
    const SourceInfo& info() const override { return info_; }
    int64_t readFrames(float* out, int64_t maxFrames) override;
    bool supportsInt32() const override { return formatTag_ == 1; }
    int64_t readFramesI32(int32_t* out, int64_t maxFrames) override;
    bool seekStart() override;
    void close() override;

private:
    FdFile file_;
    SourceInfo info_{};
    int32_t formatTag_ = 0; // 1 = PCM integer, 3 = IEEE float
    int32_t channels_ = 0;
    int32_t bytesPerSample_ = 0;
    int64_t dataOffset_ = 0;
    int64_t framesRead_ = 0;
    std::vector<uint8_t> scratch_;
};

} // namespace hires

#endif // HIRES_PLAYER_WAV_DECODER_H
