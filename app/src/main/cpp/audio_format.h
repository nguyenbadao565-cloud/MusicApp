#ifndef HIRES_PLAYER_AUDIO_FORMAT_H
#define HIRES_PLAYER_AUDIO_FORMAT_H

#include <cstdint>

namespace hires {

/// Numeric values are exposed to Kotlin through JNI stats; keep them stable.
enum class Codec : int32_t {
    None = 0,
    Wav = 1,
    Flac = 2,
    Alac = 3,
    Dsd = 4,
    Sacd = 5
};

inline const char* codecName(Codec codec) {
    switch (codec) {
        case Codec::Wav: return "WAV";
        case Codec::Flac: return "FLAC";
        case Codec::Alac: return "ALAC";
        case Codec::Dsd: return "DSD";
        case Codec::Sacd: return "SACD ISO";
        default: return "None";
    }
}

struct SourceInfo {
    Codec codec = Codec::None;
    /// PCM output rate. For DSD sources this is the DoP carrier rate (dsdRate / 16).
    int32_t sampleRate = 0;
    int32_t channels = 0;
    /// Source bit depth. 1 for DSD (1-bit), 16 / 24 / 32 for PCM.
    int32_t bitDepth = 0;
    bool floatSource = false;
    bool isDsd = false;
    /// Raw 1-bit DSD rate (e.g. 2822400 for DSD64) for DSD sources.
    int32_t dsdRate = 0;
    /// Frames at [sampleRate] (DoP frames for DSD). May be 0 when unknown.
    int64_t totalFrames = 0;

    bool isValid() const {
        return codec != Codec::None && sampleRate > 0 && channels > 0 && bitDepth > 0;
    }
};

} // namespace hires

#endif // HIRES_PLAYER_AUDIO_FORMAT_H
