#ifndef HIRES_PLAYER_DSP_PEQ_H
#define HIRES_PLAYER_DSP_PEQ_H

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace hires {

/// 10-band parametric equaliser that runs directly on the native audio thread.
///
/// Every band is a biquad (RBJ audio-EQ-cookbook coefficients) processed in
/// transposed direct form II with double-precision coefficient computation and
/// float state. Parameters are published from control threads (JNI) to the
/// audio callback through a lock-free double buffer: the audio thread never
/// locks, allocates or frees memory.
constexpr int32_t kPeqBandCount = 10;
constexpr int32_t kPeqMaxChannels = 8;

enum class PeqBandType : int32_t {
    Peaking = 0,
    LowShelf = 1,
    HighShelf = 2
};

struct PeqBandParams {
    bool enabled = true;      // per-band bypass
    float frequencyHz = 1000.0f;
    float gainDb = 0.0f;
    float q = 1.41f;
    int32_t type = 0; // PeqBandType
};

struct PeqParams {
    bool enabled = false;
    float preampDb = 0.0f;
    std::array<PeqBandParams, kPeqBandCount> bands{};
};

/// Flat 10-band defaults: ISO octave centre frequencies, 0 dB gain, Q 1.41.
PeqParams defaultPeqParams();

class PeqProcessor {
public:
    PeqProcessor();
    PeqProcessor(const PeqProcessor&) = delete;
    PeqProcessor& operator=(const PeqProcessor&) = delete;

    /// Binds the processor to an output stream rate: recomputes all biquad
    /// coefficients for [sampleRate] and requests a state flush. Must be called
    /// while no audio callback is running (engine start / stream reopen).
    void reset(int32_t sampleRate);

    // --- Control-thread API (thread-safe) ---
    void setEnabled(bool enabled);
    void setPreampDb(float preampDb);
    void setBand(int32_t index, const PeqBandParams& band);
    void setAll(const PeqParams& params);
    PeqParams params() const;

    /// Flushes biquad history on the audio thread at the start of the next
    /// block, without changing coefficients (used after seek / replay / track
    /// change so the previous signal cannot ring into the new one).
    void requestStateReset() noexcept {
        stateResetRequested_.store(true, std::memory_order_release);
    }

    /// True when the EQ will actually alter the signal (enabled, valid rate and
    /// at least one non-zero band or a preamp != 0 dB).
    bool isActive() const;
    bool isEnabled() const;

    /// Audio-thread-safe, lock-free view of the last published "will alter"
    /// state. Used by the 32-bit integer path to bypass float conversion
    /// bit-exactly when the EQ is inactive.
    bool activeFlag() const noexcept {
        return activeFlag_.load(std::memory_order_acquire);
    }

    // --- Audio-thread API ---
    /// Processes interleaved float samples in place. Returns true when the EQ
    /// was applied (false = bypassed: disabled, flat, or sample rate unknown).
    bool process(float* interleaved, int32_t frames, int32_t channels) noexcept;

private:
    struct Biquad {
        float b0 = 1.0f;
        float b1 = 0.0f;
        float b2 = 0.0f;
        float a1 = 0.0f;
        float a2 = 0.0f;
    };
    struct BiquadState {
        float z1 = 0.0f;
        float z2 = 0.0f;
    };
    struct Snapshot {
        bool enabled = false;
        bool apply = false;       // at least one band or preamp active
        uint32_t bandMask = 0;    // bit i set => band i is active
        float preamp = 1.0f;
        std::array<Biquad, kPeqBandCount> bands{};
    };

    struct Prepared {
        Snapshot snapshot;
        bool active = false;
        bool enabled = false;
    };

    static Snapshot buildSnapshot(const PeqParams& params, int32_t sampleRate);
    void publishLocked();
    void copyPublished() noexcept;
    void clearStates() noexcept;
    static Biquad makeBand(const PeqBandParams& band, int32_t sampleRate, bool& active);

    mutable std::mutex writeMutex_;
    PeqParams params_{};
    int32_t sampleRate_ = 0;
    int32_t writeIndex_ = 0; // writer-owned index of the buffer being filled

    // Published double buffer: index of the latest complete snapshot.
    std::atomic<int32_t> publishedIndex_{0};
    std::atomic<bool> activeFlag_{false};
    // Index the audio thread is currently copying (-1 when idle).
    std::atomic<int32_t> readerBusy_{-1};
    Snapshot buffers_[2];

    std::atomic<bool> stateResetRequested_{true};

    // Audio-thread-only state.
    int32_t audioIndex_ = -1;
    Snapshot audioSnapshot_{};
    bool audioApplying_ = false;
    std::array<std::array<BiquadState, kPeqBandCount>, kPeqMaxChannels> states_{};
};

} // namespace hires

#endif // HIRES_PLAYER_DSP_PEQ_H
