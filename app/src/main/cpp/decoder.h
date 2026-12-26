#ifndef HIRES_PLAYER_DECODER_H
#define HIRES_PLAYER_DECODER_H

#include "audio_format.h"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <unistd.h>

namespace hires {

/// Owns a FILE* created from a file descriptor. The descriptor is duplicated
/// with dup(), so callers may close their own descriptor right after openFromFd().
class FdFile {
public:
    FdFile() = default;
    ~FdFile() { close(); }
    FdFile(const FdFile&) = delete;
    FdFile& operator=(const FdFile&) = delete;

    bool openFromFd(int fd) {
        close();
        if (fd < 0) return false;
        const int dupFd = ::dup(fd);
        if (dupFd < 0) return false;
        file_ = ::fdopen(dupFd, "rb");
        if (file_ == nullptr) {
            ::close(dupFd);
            return false;
        }
        // dup() shares the open file description (and therefore its offset)
        // with the caller's descriptor, which may already be past the magic
        // bytes used for sniffing. Every decoder expects to start at byte 0.
        if (fseeko(file_, 0, SEEK_SET) != 0) {
            close();
            return false;
        }
        return true;
    }

    void close() {
        if (file_ != nullptr) {
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    bool isOpen() const { return file_ != nullptr; }
    FILE* get() const { return file_; }

private:
    FILE* file_ = nullptr;
};

/// Common interface for every native decoder. Decoders emit interleaved
/// float32 frames in [-1.0, 1.0] at SourceInfo::sampleRate / channels.
/// For 16-bit and 24-bit integer sources this mapping is lossless, so the
/// output stage can rebuild the exact original integer samples.
class AudioDecoder {
public:
    virtual ~AudioDecoder() = default;

    /// Opens the container. The implementation duplicates the descriptor.
    virtual bool openFd(int fd) = 0;
    virtual const SourceInfo& info() const = 0;

    /// Reads up to maxFrames interleaved float frames. Returns frames read; 0 at EOF.
    virtual int64_t readFrames(float* out, int64_t maxFrames) = 0;

    /// True when the decoder can emit bit-exact 32-bit signed integer PCM via
    /// readFramesI32(). Samples are left-aligned to full 32-bit scale
    /// (16-bit samples occupy the upper 16 bits, 24-bit the upper 24 bits), so
    /// they can be sent untouched as AAudio PCM_I32.
    virtual bool supportsInt32() const { return false; }

    /// Reads up to maxFrames interleaved int32 frames (left-aligned full scale).
    /// Only valid when supportsInt32() is true. Returns frames read; 0 at EOF.
    virtual int64_t readFramesI32(int32_t* /*out*/, int64_t /*maxFrames*/) { return 0; }

    /// Rewinds to the first frame so playback can restart.
    virtual bool seekStart() = 0;

    /// Releases all resources and resets info().
    virtual void close() = 0;
};

/// Sniffs container magic and opens the matching decoder.
/// For SACD ISO images [sacdTrackIndex] selects the stereo track to stream.
/// When [error] is non-null it receives a human-readable reason on failure.
/// Returns nullptr when the format is unsupported or the file is malformed.
std::unique_ptr<AudioDecoder> openDecoder(int fd, int32_t sacdTrackIndex = 0,
                                          std::string* error = nullptr);

} // namespace hires

#endif // HIRES_PLAYER_DECODER_H
