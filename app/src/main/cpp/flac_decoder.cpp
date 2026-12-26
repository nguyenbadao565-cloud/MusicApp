// dr_flac must be included with these macros before any other include of
// dr_flac.h in this translation unit so the implementation is emitted here.
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_OGG
#include "flac_decoder.h"

#include <android/log.h>
#include <algorithm>
#include <cstdio>

namespace {
constexpr const char* kTag = "HiResFlacDecoder";
}

namespace hires {

size_t FlacDecoder::readProc(void* userData, void* bufferOut, size_t bytesToRead) {
    auto* self = static_cast<FlacDecoder*>(userData);
    if (self == nullptr || self->file_.get() == nullptr) return 0;
    return std::fread(bufferOut, 1, bytesToRead, self->file_.get());
}

drflac_bool32 FlacDecoder::seekProc(void* userData, int offset, drflac_seek_origin origin) {
    auto* self = static_cast<FlacDecoder*>(userData);
    if (self == nullptr || self->file_.get() == nullptr) return DRFLAC_FALSE;

    int whence = SEEK_SET;
    switch (origin) {
        case DRFLAC_SEEK_SET: whence = SEEK_SET; break;
        case DRFLAC_SEEK_CUR: whence = SEEK_CUR; break;
        case DRFLAC_SEEK_END: whence = SEEK_END; break;
    }
    if (fseeko(self->file_.get(), static_cast<off_t>(offset), whence) != 0) {
        return DRFLAC_FALSE;
    }
    // dr_flac requires seeks beyond EOF to be reported as failures.
    if (origin == DRFLAC_SEEK_SET) {
        fseeko(self->file_.get(), 0, SEEK_END);
        const off_t size = ftello(self->file_.get());
        fseeko(self->file_.get(), static_cast<off_t>(offset), SEEK_SET);
        if (size >= 0 && offset > size) return DRFLAC_FALSE;
    }
    return DRFLAC_TRUE;
}

drflac_bool32 FlacDecoder::tellProc(void* userData, drflac_int64* cursor) {
    auto* self = static_cast<FlacDecoder*>(userData);
    if (self == nullptr || cursor == nullptr || self->file_.get() == nullptr) return DRFLAC_FALSE;
    const off_t pos = ftello(self->file_.get());
    if (pos < 0) return DRFLAC_FALSE;
    *cursor = static_cast<drflac_int64>(pos);
    return DRFLAC_TRUE;
}

bool FlacDecoder::openFd(int fd) {
    close();
    if (!file_.openFromFd(fd)) return false;

    flac_ = drflac_open(&FlacDecoder::readProc, &FlacDecoder::seekProc, &FlacDecoder::tellProc, this, nullptr);
    if (flac_ == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "drflac_open failed");
        file_.close();
        return false;
    }

    if (flac_->channels == 0 || flac_->channels > 8 || flac_->sampleRate == 0 ||
        flac_->bitsPerSample == 0 || flac_->bitsPerSample > 32) {
        __android_log_print(
            ANDROID_LOG_ERROR, kTag,
            "Unsupported FLAC stream (rate=%u, ch=%u, bits=%u)",
            flac_->sampleRate, flac_->channels, flac_->bitsPerSample
        );
        close();
        return false;
    }

    info_.codec = Codec::Flac;
    info_.sampleRate = static_cast<int32_t>(flac_->sampleRate);
    info_.channels = static_cast<int32_t>(flac_->channels);
    info_.bitDepth = static_cast<int32_t>(flac_->bitsPerSample);
    info_.floatSource = false;
    info_.isDsd = false;
    info_.totalFrames = static_cast<int64_t>(flac_->totalPCMFrameCount);

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "Opened FLAC: %d Hz, %d ch, %d-bit, %lld frames",
        info_.sampleRate, info_.channels, info_.bitDepth,
        static_cast<long long>(info_.totalFrames)
    );
    return true;
}

int64_t FlacDecoder::readFrames(float* out, int64_t maxFrames) {
    if (flac_ == nullptr || out == nullptr || maxFrames <= 0) return 0;
    const drflac_uint64 got = drflac_read_pcm_frames_f32(
        flac_, static_cast<drflac_uint64>(maxFrames), out
    );
    return static_cast<int64_t>(got);
}

int64_t FlacDecoder::readFramesI32(int32_t* out, int64_t maxFrames) {
    if (flac_ == nullptr || out == nullptr || maxFrames <= 0) return 0;
    // dr_flac returns signed 32-bit samples left-aligned to full scale, which
    // is bit-exact for every FLAC bit depth up to 32 bits.
    const drflac_uint64 got = drflac_read_pcm_frames_s32(
        flac_, static_cast<drflac_uint64>(maxFrames), out
    );
    return static_cast<int64_t>(got);
}

bool FlacDecoder::seekStart() {
    if (flac_ == nullptr) return false;
    return drflac_seek_to_pcm_frame(flac_, 0) != 0;
}

void FlacDecoder::close() {
    if (flac_ != nullptr) {
        drflac_close(flac_);
        flac_ = nullptr;
    }
    file_.close();
    info_ = SourceInfo{};
}

} // namespace hires
