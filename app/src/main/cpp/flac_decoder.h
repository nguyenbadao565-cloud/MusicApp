#ifndef HIRES_PLAYER_FLAC_DECODER_H
#define HIRES_PLAYER_FLAC_DECODER_H

#include "decoder.h"
#include "dr_flac.h"

namespace hires {

/// FLAC decoder built on dr_flac (single-header, public domain / MIT-0).
/// Supports native FLAC containers with 8..32-bit depth and up to 8 channels.
class FlacDecoder final : public AudioDecoder {
public:
    FlacDecoder() = default;
    ~FlacDecoder() override { close(); }

    bool openFd(int fd) override;
    const SourceInfo& info() const override { return info_; }
    int64_t readFrames(float* out, int64_t maxFrames) override;
    bool supportsInt32() const override { return true; }
    int64_t readFramesI32(int32_t* out, int64_t maxFrames) override;
    bool seekStart() override;
    void close() override;

private:
    static size_t readProc(void* userData, void* bufferOut, size_t bytesToRead);
    static drflac_bool32 seekProc(void* userData, int offset, drflac_seek_origin origin);
    static drflac_bool32 tellProc(void* userData, drflac_int64* cursor);

    FdFile file_;
    drflac* flac_ = nullptr;
    SourceInfo info_{};
};

} // namespace hires

#endif // HIRES_PLAYER_FLAC_DECODER_H
