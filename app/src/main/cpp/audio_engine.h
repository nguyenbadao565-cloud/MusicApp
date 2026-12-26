#ifndef HIRES_PLAYER_AUDIO_ENGINE_H
#define HIRES_PLAYER_AUDIO_ENGINE_H

#include "decoder.h"
#include "dsp/peq.h"
#include "ring_buffer.h"
#include "usb_audio_host.h"

#include <oboe/Oboe.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hires {

struct EngineInfo {
    int32_t sampleRate = 0;
    int32_t channelCount = 0;
    int32_t framesPerBurst = 0;
    int32_t bufferSizeInFrames = 0;
    int32_t xRunCount = 0;
    bool exclusiveMode = false;
    bool isFloatPcm = false;
    bool isInt32Pcm = false;
    bool isUsbNativeDsd = false;
    int32_t usbDsdPacking = 0; // UsbDsdPacking when isUsbNativeDsd
    bool isPlaying = false;
    int32_t bitDepth = 0;
    bool sourceLoaded = false;
    int64_t positionMs = 0;
    int64_t durationMs = 0;
    int32_t codecId = 0;
    bool bitPerfect = false;
    bool dopActive = false;
    int32_t sourceSampleRate = 0;
    bool eqActive = false;   // 10-band PEQ is currently altering the output
    bool eqEnabled = false;  // user switch (may be active or flat)
};

class AudioEngine : public oboe::AudioStreamDataCallback,
                    public oboe::AudioStreamErrorCallback,
                    public UsbAudioPullSource {
public:
    AudioEngine();
    ~AudioEngine() override;

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    /// Opens a source file from a file descriptor (the decoder duplicates the
    /// descriptor). The container/codec is detected from the file magic:
    /// WAV, FLAC, ALAC (MP4/M4A), DSF, DSDIFF (DFF) and SACD ISO.
    /// For SACD ISO images [sacdTrackIndex] selects the stereo track to play.
    bool loadFile(int fd, int32_t sacdTrackIndex = 0);
    /// Drops the loaded file and returns to the built-in reference tone.
    void clearSource();

    /// Human-readable description of the last load failure (empty if none).
    std::string lastError() const;

    // --- 10-band parametric EQ (runs on the native audio thread) ---
    void setEqEnabled(bool enabled) { peq_.setEnabled(enabled); }
    void setEqPreampDb(float db) { peq_.setPreampDb(db); }
    void setEqBand(int32_t index, const PeqBandParams& band) { peq_.setBand(index, band); }
    void setEqAll(const PeqParams& params) { peq_.setAll(params); }
    void resetEq() { peq_.setAll(defaultPeqParams()); }
    PeqParams getEqParams() const { return peq_.params(); }

    /// Opens the output stream. With a loaded source the stream is opened at the
    /// source's native rate/channels and the best bit-perfect format. Returns
    /// false if no matching stream can be opened (no resampling is performed).
    bool start(int32_t requestedSampleRate, int32_t channelCount, bool preferExclusive);
    /// Opens the direct USB Audio Host transport for a loaded DSD/SACD source.
    /// The source's DoP stream is unpacked to raw DSD bits and sent as native
    /// DSD64/128/256 words (UAC2 RAW_DATA isochronous OUT) through the
    /// UsbManager file descriptor in [config]. No AAudio stream is used.
    bool startUsbNativeDsd(const UsbNativeDsdConfig& config);
    void stop();

    /// Test hook: transport handed to the next UsbAudioHost created by
    /// startUsbNativeDsd() (mirrors UsbAudioHost::setTransportForTesting).
    void setUsbTransportForTesting(std::unique_ptr<UsbHostTransport> transport);

    // UsbAudioPullSource (called on the USB isochronous output thread).
    int32_t pullUsbFrames(uint8_t* dst, int32_t frames) override;

    void setPlaying(bool playing);
    void setGain(float gain);
    void setTestToneFrequency(double frequencyHz);

    EngineInfo getInfo() const;

    // Oboe callbacks.
    oboe::DataCallbackResult onAudioReady(
        oboe::AudioStream* audioStream, void* audioData, int32_t numFrames
    ) override;
    void onErrorAfterClose(oboe::AudioStream* audioStream, oboe::Result error) override;

private:
    std::shared_ptr<oboe::AudioStream> openStreamLocked(
        int32_t sampleRate,
        int32_t channelCount,
        oboe::AudioFormat format,
        bool exclusive
    );

    void renderFrames(void* audioData, int32_t numFrames);
    void renderFramesInt32(void* audioData, int32_t numFrames);
    void renderTone(float* output, int32_t numFrames);
    void renderFromSource(float* output, size_t sampleCount);
    void renderInt32FromSource(int32_t* output, size_t sampleCount);
    /// Pops interleaved float frames from the ring, zero-padding underruns,
    /// updating position/EOF. Returns the number of real frames copied.
    size_t popFrames(float* output, size_t frames, int32_t channels);
    void convertAndStore(uint8_t* dst, const float* src, size_t sampleCount) const;
    static void convertInt32ToFloat(const int32_t* src, float* dst, size_t sampleCount);
    static void convertFloatToInt32(int32_t* dst, const float* src, size_t sampleCount);

    void producerLoop();
    void stopWorkerLocked();
    void closeStreamLocked();

    static constexpr size_t kRingSamples = 1u << 19; // 524,288 samples (~2 MB)
    static constexpr int32_t kScratchFrames = 1024;
    static constexpr int32_t kMaxChannels = 8;
    static constexpr int32_t kMaxSampleRate = 768000;
    static constexpr int32_t kMinSampleRate = 8000;

    mutable std::mutex mutex_;
    std::shared_ptr<oboe::AudioStream> stream_;
    std::unique_ptr<UsbAudioHost> usbHost_;
    std::unique_ptr<UsbHostTransport> usbTestTransport_;
    std::thread producer_;

    std::unique_ptr<AudioDecoder> decoder_; // guarded by mutex_ for open/seek/close
    FloatRingBuffer ring_{kRingSamples};
    Int32RingBuffer intRing_{kRingSamples};
    std::atomic<int64_t> playedFrames_{0};

    std::atomic<bool> producerStop_{false};
    std::atomic<bool> eof_{false};

    std::atomic<bool> sourceLoaded_{false};
    std::atomic<int32_t> sourceOutputRate_{0}; // rate of the decoded frames (DoP rate for DSD)
    std::atomic<int32_t> sourceSampleRate_{0}; // raw DSD rate for DSD sources, else same as above
    std::atomic<int32_t> sourceChannels_{0};
    std::atomic<int32_t> sourceBitDepth_{0};
    std::atomic<int64_t> totalSourceFrames_{0};
    std::atomic<int32_t> sourceCodecId_{0};
    std::atomic<bool> sourceIsDsd_{false};
    // 25..32-bit integer PCM is decoded into exact int32 samples instead of
    // float32 (which only has a 24-bit significand and would drop the LSBs).
    std::atomic<bool> sourceInt32Path_{false};

    std::atomic<bool> isPlaying_{false};
    std::atomic<float> gain_{1.0f};
    std::atomic<double> toneFrequencyHz_{440.0};
    std::atomic<bool> disconnected_{false};

    // Lock-free 10-band PEQ: parameters are set from JNI threads, processed in
    // renderFrames() on the audio thread. Never applied to DSD/DoP streams.
    PeqProcessor peq_;
    mutable std::mutex errorMutex_;
    std::string lastError_;

    std::atomic<int32_t> activeSampleRate_{0};
    std::atomic<int32_t> activeChannelCount_{0};
    std::atomic<bool> activeExclusive_{false};
    std::atomic<int32_t> activeFormat_{0};
    std::atomic<bool> activeUsbNativeDsd_{false};
    std::atomic<int32_t> activeUsbPacking_{0};
    std::atomic<int32_t> activeUsbWordBytes_{0};
    std::atomic<bool> usbResetPending_{false};
    std::atomic<bool> bitPerfectTransport_{false};

    // Audio-thread only state.
    std::vector<float> scratch_;
    std::vector<int32_t> intScratch_;
    bool intPathPeqWasActive_ = false;
    double phase_ = 0.0;

    // USB output thread only state: decoded raw DSD bytes waiting to be
    // packed into USB words (at most one odd byte per channel is carried).
    std::vector<float> usbDopScratch_;
    std::vector<uint8_t> usbRawA_;
    std::vector<uint8_t> usbRawB_;
    size_t usbRawPos_ = 0;
};

} // namespace hires

#endif // HIRES_PLAYER_AUDIO_ENGINE_H
