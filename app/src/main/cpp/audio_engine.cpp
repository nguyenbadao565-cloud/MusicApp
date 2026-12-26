#include "audio_engine.h"

#include <android/log.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace {
constexpr const char* kTag = "HiResAudioEngine";
constexpr double kTwoPi = 6.28318530717958647692;
constexpr int32_t kDecodeChunkFrames = 1024;
constexpr float kToneAmplitude = 0.25f;

int32_t bytesPerSampleForFormat(oboe::AudioFormat format) {
    switch (format) {
        case oboe::AudioFormat::I16: return 2;
        case oboe::AudioFormat::I24: return 3;
        case oboe::AudioFormat::I32: return 4;
        default: return 4;
    }
}
} // namespace

namespace hires {

AudioEngine::AudioEngine() = default;

AudioEngine::~AudioEngine() {
    stop();
}

// ---------------------------------------------------------------------------
// Source handling
// ---------------------------------------------------------------------------

bool AudioEngine::loadFile(int fd, int32_t sacdTrackIndex) {
    std::lock_guard<std::mutex> lock(mutex_);
    isPlaying_.store(false, std::memory_order_release);
    stopWorkerLocked();
    closeStreamLocked();
    sourceLoaded_.store(false, std::memory_order_release);
    decoder_.reset();
    ring_.reset();
    intRing_.reset();
    usbRawA_.clear();
    usbRawB_.clear();
    usbRawPos_ = 0;
    playedFrames_.store(0, std::memory_order_release);
    eof_.store(false, std::memory_order_release);
    peq_.reset(0);

    std::string error;
    std::unique_ptr<AudioDecoder> decoder = openDecoder(fd, sacdTrackIndex, &error);
    if (!decoder || !decoder->info().isValid()) {
        if (error.empty()) error = "unsupported or malformed source";
        {
            std::lock_guard<std::mutex> errorLock(errorMutex_);
            lastError_ = error;
        }
        __android_log_print(ANDROID_LOG_ERROR, kTag, "loadFile: %s", error.c_str());
        return false;
    }
    const SourceInfo& in = decoder->info();
    if (in.sampleRate > kMaxSampleRate || in.sampleRate < kMinSampleRate) {
        error = "sample rate " + std::to_string(in.sampleRate) +
                " Hz is outside the supported 8..768 kHz range";
        {
            std::lock_guard<std::mutex> errorLock(errorMutex_);
            lastError_ = error;
        }
        __android_log_print(ANDROID_LOG_ERROR, kTag, "loadFile: %s", error.c_str());
        return false;
    }
    {
        std::lock_guard<std::mutex> errorLock(errorMutex_);
        lastError_.clear();
    }

    decoder_ = std::move(decoder);
    const bool int32Path = !in.isDsd && !in.floatSource && in.bitDepth > 24 &&
                           decoder_->supportsInt32();
    sourceOutputRate_.store(in.sampleRate, std::memory_order_release);
    sourceSampleRate_.store(in.isDsd ? in.dsdRate : in.sampleRate, std::memory_order_release);
    sourceChannels_.store(in.channels, std::memory_order_release);
    sourceBitDepth_.store(in.bitDepth, std::memory_order_release);
    totalSourceFrames_.store(in.totalFrames, std::memory_order_release);
    sourceCodecId_.store(static_cast<int32_t>(in.codec), std::memory_order_release);
    sourceIsDsd_.store(in.isDsd, std::memory_order_release);
    sourceInt32Path_.store(int32Path, std::memory_order_release);
    sourceLoaded_.store(true, std::memory_order_release);

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "Loaded source: codec=%s, %d Hz%s, %d ch, %d-bit, %lld frames",
        codecName(in.codec), in.sampleRate, in.isDsd ? " (DoP carrier)" : "",
        in.channels, in.bitDepth, static_cast<long long>(in.totalFrames)
    );
    return true;
}

void AudioEngine::clearSource() {
    std::lock_guard<std::mutex> lock(mutex_);
    isPlaying_.store(false, std::memory_order_release);
    stopWorkerLocked();
    closeStreamLocked();
    decoder_.reset();
    ring_.reset();
    intRing_.reset();
    usbRawA_.clear();
    usbRawB_.clear();
    usbRawPos_ = 0;
    playedFrames_.store(0, std::memory_order_release);
    eof_.store(false, std::memory_order_release);
    peq_.reset(0);

    sourceLoaded_.store(false, std::memory_order_release);
    sourceOutputRate_.store(0, std::memory_order_release);
    sourceSampleRate_.store(0, std::memory_order_release);
    sourceChannels_.store(0, std::memory_order_release);
    sourceBitDepth_.store(0, std::memory_order_release);
    totalSourceFrames_.store(0, std::memory_order_release);
    sourceCodecId_.store(0, std::memory_order_release);
    sourceIsDsd_.store(false, std::memory_order_release);
    sourceInt32Path_.store(false, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Oboe stream lifecycle
// ---------------------------------------------------------------------------

std::shared_ptr<oboe::AudioStream> AudioEngine::openStreamLocked(
    int32_t sampleRate,
    int32_t channelCount,
    oboe::AudioFormat format,
    bool exclusive
) {
    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output)
        ->setAudioApi(oboe::AudioApi::AAudio)
        ->setSharingMode(exclusive ? oboe::SharingMode::Exclusive : oboe::SharingMode::Shared)
        ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
        ->setFormat(format)
        ->setSampleRate(sampleRate)
        ->setChannelCount(channelCount)
        ->setUsage(oboe::Usage::Media)
        ->setContentType(oboe::ContentType::Music)
        ->setPackageName("com.hires.player")
        // Bit-perfect: never let Oboe/AAudio convert format, channel count or rate.
        ->setFormatConversionAllowed(false)
        ->setChannelConversionAllowed(false)
        ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::None)
        ->setDataCallback(static_cast<oboe::AudioStreamDataCallback*>(this))
        ->setErrorCallback(static_cast<oboe::AudioStreamErrorCallback*>(this));

    std::shared_ptr<oboe::AudioStream> stream;
    const oboe::Result result = builder.openStream(stream);
    if (result != oboe::Result::OK || !stream) {
        __android_log_print(
            ANDROID_LOG_WARN, kTag,
            "openStream failed: rate=%d, ch=%d, format=%d, exclusive=%d, result=%d",
            sampleRate, channelCount, static_cast<int>(format), exclusive ? 1 : 0,
            static_cast<int>(result)
        );
        return nullptr;
    }
    return stream;
}

bool AudioEngine::start(int32_t requestedSampleRate, int32_t channelCount, bool preferExclusive) {
    std::lock_guard<std::mutex> lock(mutex_);
    isPlaying_.store(false, std::memory_order_release);
    stopWorkerLocked();
    closeStreamLocked();
    // NOTE: the ring is intentionally NOT reset here. When the stream is
    // reopened for the same source (e.g. toggling Exclusive Mode) the unplayed
    // frames stay buffered and the producer resumes where it left off. The ring
    // is only cleared by loadFile()/clearSource() when the decoder changes.
    const bool wasAtEof = eof_.load(std::memory_order_acquire);
    eof_.store(false, std::memory_order_release);

    const bool hasSource = sourceLoaded_.load(std::memory_order_acquire) && decoder_ != nullptr;
    SourceInfo info{};
    if (hasSource) info = decoder_->info();
    if (hasSource && wasAtEof) {
        // A new stream after the previous one finished starts the source over.
        decoder_->seekStart();
        playedFrames_.store(0, std::memory_order_release);
    }

    const int32_t targetRate = hasSource ? info.sampleRate : requestedSampleRate;
    const int32_t targetChannels = hasSource ? info.channels : channelCount;
    if (targetRate < kMinSampleRate || targetRate > kMaxSampleRate ||
        targetChannels <= 0 || targetChannels > kMaxChannels) {
        __android_log_print(ANDROID_LOG_ERROR, kTag,
                            "Invalid stream parameters: rate=%d (supported %d..%d), ch=%d",
                            targetRate, kMinSampleRate, kMaxSampleRate, targetChannels);
        return false;
    }

    const bool int32Path = hasSource && sourceInt32Path_.load(std::memory_order_acquire);

    // Choose the format so that every source sample reaches the HAL untouched:
    // <= 16-bit -> I16, 17..24-bit and DoP -> I24, 32-bit integer -> PCM_I32,
    // 32-bit float -> P_FLOAT (float64 is converted to float32).
    oboe::AudioFormat wanted = oboe::AudioFormat::Float;
    if (hasSource) {
        if (info.isDsd) {
            wanted = oboe::AudioFormat::I24;
        } else if (info.floatSource) {
            wanted = oboe::AudioFormat::Float;
        } else if (info.bitDepth <= 16) {
            wanted = oboe::AudioFormat::I16;
        } else if (info.bitDepth <= 24) {
            wanted = oboe::AudioFormat::I24;
        } else if (int32Path) {
            wanted = oboe::AudioFormat::I32;
        } else {
            wanted = oboe::AudioFormat::Float;
        }
    }

    auto tryOpen = [&](oboe::AudioFormat format) -> std::shared_ptr<oboe::AudioStream> {
        auto opened = openStreamLocked(targetRate, targetChannels, format, preferExclusive);
        if (!opened && preferExclusive) {
            __android_log_print(ANDROID_LOG_WARN, kTag,
                                "Exclusive stream unavailable, retrying shared (not bit-perfect)");
            opened = openStreamLocked(targetRate, targetChannels, format, false);
        }
        return opened;
    };

    bool formatFallback = false;
    std::shared_ptr<oboe::AudioStream> stream = tryOpen(wanted);
    if (!stream && hasSource && !info.isDsd &&
        (wanted == oboe::AudioFormat::I24 || wanted == oboe::AudioFormat::I32)) {
        // I24/I32 output needs API 31+ / compatible hardware. PCM can still
        // play in float, but it is no longer bit-perfect. DoP cannot use this
        // fallback.
        __android_log_print(ANDROID_LOG_WARN, kTag,
                            "Format %d output unavailable, falling back to float PCM (not bit-perfect)",
                            static_cast<int>(wanted));
        wanted = oboe::AudioFormat::Float;
        formatFallback = true;
        stream = tryOpen(wanted);
    }
    if (!stream) {
        __android_log_print(
            ANDROID_LOG_ERROR, kTag,
            "Unable to open AAudio stream: rate=%d, ch=%d, format=%d, exclusive=%d, codec=%s",
            targetRate, targetChannels, static_cast<int>(wanted), preferExclusive ? 1 : 0,
            codecName(info.codec)
        );
        return false;
    }

    const int32_t actualRate = stream->getSampleRate();
    const int32_t actualChannels = stream->getChannelCount();
    const oboe::AudioFormat actualFormat = stream->getFormat();
    const bool actualExclusive = (stream->getSharingMode() == oboe::SharingMode::Exclusive);

    if (actualRate != targetRate || actualChannels != targetChannels) {
        __android_log_print(
            ANDROID_LOG_ERROR, kTag,
            "Stream mismatch: wanted %d Hz / %d ch, device offered %d Hz / %d ch; refusing to resample",
            targetRate, targetChannels, actualRate, actualChannels
        );
        stream->close();
        return false;
    }
    if (hasSource && info.isDsd && !actualExclusive) {
        // DoP is only bit-transparent when it bypasses the system mixer; a
        // shared stream would rescale/mix the 24-bit DoP words into noise.
        __android_log_print(ANDROID_LOG_ERROR, kTag,
                            "DoP requires an exclusive output stream; device granted shared mode");
        stream->close();
        return false;
    }
    if (actualFormat != wanted) {
        if (hasSource && !info.isDsd &&
            (wanted == oboe::AudioFormat::I24 || wanted == oboe::AudioFormat::I32) &&
            actualFormat == oboe::AudioFormat::Float) {
            wanted = oboe::AudioFormat::Float;
            formatFallback = true;
        } else {
            __android_log_print(ANDROID_LOG_ERROR, kTag,
                                "Format mismatch: requested %d, got %d",
                                static_cast<int>(wanted), static_cast<int>(actualFormat));
            stream->close();
            return false;
        }
    }

    const int32_t framesPerBurst = stream->getFramesPerBurst();
    if (framesPerBurst > 0) {
        (void)stream->setBufferSizeInFrames(framesPerBurst * 2);
    }

    const size_t scratchSamples = static_cast<size_t>(kScratchFrames) *
                                  static_cast<size_t>(actualChannels);
    scratch_.assign(scratchSamples, 0.0f);
    intScratch_.assign(scratchSamples, 0);

    // Bind the PEQ to the real output rate and flush its filter history. This
    // happens before the stream is started, so no audio callback is running.
    peq_.reset(actualRate);
    intPathPeqWasActive_ = false;

    activeSampleRate_.store(actualRate, std::memory_order_release);
    activeChannelCount_.store(actualChannels, std::memory_order_release);
    activeExclusive_.store(actualExclusive, std::memory_order_release);
    activeFormat_.store(static_cast<int32_t>(actualFormat), std::memory_order_release);

    bool transportBitPerfect = false;
    if (hasSource && actualRate == targetRate && actualChannels == targetChannels &&
        !formatFallback) {
        if (info.isDsd) {
            // DoP over exclusive 24-bit PCM is a bit-transparent DSD transport.
            transportBitPerfect = actualExclusive && actualFormat == oboe::AudioFormat::I24;
        } else if (info.floatSource) {
            // A float32 source bypasses every conversion only when the output
            // is float32 as well (float64 WAV is down-converted).
            transportBitPerfect = actualExclusive && info.bitDepth == 32 &&
                                  actualFormat == oboe::AudioFormat::Float;
        } else if (info.bitDepth == 16 || info.bitDepth == 20 || info.bitDepth == 24) {
            transportBitPerfect = actualExclusive &&
                                  ((info.bitDepth == 16 && actualFormat == oboe::AudioFormat::I16) ||
                                   (info.bitDepth > 16 && actualFormat == oboe::AudioFormat::I24));
        } else if (info.bitDepth > 24) {
            // 32-bit integer PCM is bit-exact only through the int32 path and
            // an exclusive PCM_I32 stream.
            transportBitPerfect = actualExclusive && int32Path &&
                                  actualFormat == oboe::AudioFormat::I32;
        }
    }
    bitPerfectTransport_.store(transportBitPerfect, std::memory_order_release);
    disconnected_.store(false, std::memory_order_release);
    phase_ = 0.0;

    stream_ = stream;
    const oboe::Result startResult = stream_->requestStart();
    if (startResult != oboe::Result::OK) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "requestStart failed: %d",
                            static_cast<int>(startResult));
        closeStreamLocked();
        return false;
    }

    if (hasSource) {
        producerStop_.store(false, std::memory_order_release);
        producer_ = std::thread(&AudioEngine::producerLoop, this);
    }

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "Stream started: %d Hz, %d ch, format=%d (%d-bit %s), exclusive=%d, bitPerfect=%d, burst=%d, source=%s",
        actualRate, actualChannels, static_cast<int>(actualFormat),
        info.bitDepth, info.isDsd ? "DoP" : (info.floatSource ? "float" : "PCM"),
        actualExclusive ? 1 : 0, transportBitPerfect ? 1 : 0, framesPerBurst,
        hasSource ? codecName(info.codec) : "tone"
    );
    return true;
}

void AudioEngine::setUsbTransportForTesting(std::unique_ptr<UsbHostTransport> transport) {
    std::lock_guard<std::mutex> lock(mutex_);
    usbTestTransport_ = std::move(transport);
}

bool AudioEngine::startUsbNativeDsd(const UsbNativeDsdConfig& requestedConfig) {
    std::lock_guard<std::mutex> lock(mutex_);
    isPlaying_.store(false, std::memory_order_release);
    stopWorkerLocked();
    closeStreamLocked();

    auto fail = [&](const std::string& message) -> bool {
        {
            std::lock_guard<std::mutex> errorLock(errorMutex_);
            lastError_ = message;
        }
        __android_log_print(ANDROID_LOG_ERROR, kTag, "startUsbNativeDsd: %s", message.c_str());
        return false;
    };

    const bool hasSource = sourceLoaded_.load(std::memory_order_acquire) && decoder_ != nullptr;
    if (!hasSource) return fail("no audio source loaded");
    const SourceInfo info = decoder_->info();
    if (!info.isDsd || info.channels != 2) {
        return fail("USB Native DSD requires a stereo DSD/SACD source");
    }
    UsbNativeDsdConfig config = requestedConfig;
    if (config.dsdRate <= 0) config.dsdRate = info.dsdRate;
    if (config.dsdRate != info.dsdRate) {
        return fail("source is " + std::to_string(info.dsdRate) +
                    " Hz DSD but the USB stream was configured for " +
                    std::to_string(config.dsdRate) + " Hz");
    }
    if (static_cast<int32_t>(config.packing) < 0 ||
        static_cast<int32_t>(config.packing) > static_cast<int32_t>(UsbDsdPacking::DsdU8)) {
        return fail("unknown USB DSD packing format");
    }
    if (config.channels != 2) config.channels = 2;
    if (config.controlInterface < 0) config.controlInterface = 0;

    const bool wasAtEof = eof_.load(std::memory_order_acquire);
    eof_.store(false, std::memory_order_release);
    if (wasAtEof) {
        decoder_->seekStart();
        playedFrames_.store(0, std::memory_order_release);
    }
    usbRawA_.clear();
    usbRawB_.clear();
    usbRawPos_ = 0;
    usbDopScratch_.clear();
    usbResetPending_.store(false, std::memory_order_release);

    auto host = std::make_unique<UsbAudioHost>();
    if (usbTestTransport_) {
        host->setTransportForTesting(std::move(usbTestTransport_));
    }
    std::string error;
    if (!host->open(config, &error)) {
        return fail(error.empty() ? "cannot open USB Audio Host" : error);
    }
    const int32_t usbRate = host->usbSampleRate();
    const int32_t wordBytes = host->wordBytes();
    if (usbRate <= 0 || wordBytes <= 0) {
        host->stop();
        return fail("invalid USB native DSD stream parameters");
    }

    activeSampleRate_.store(usbRate, std::memory_order_release);
    activeChannelCount_.store(info.channels, std::memory_order_release);
    activeExclusive_.store(true, std::memory_order_release);
    activeFormat_.store(0, std::memory_order_release);
    activeUsbNativeDsd_.store(true, std::memory_order_release);
    activeUsbPacking_.store(static_cast<int32_t>(config.packing), std::memory_order_release);
    activeUsbWordBytes_.store(wordBytes, std::memory_order_release);
    bitPerfectTransport_.store(true, std::memory_order_release);
    disconnected_.store(false, std::memory_order_release);
    phase_ = 0.0;
    intPathPeqWasActive_ = false;
    peq_.reset(0);
    usbHost_ = std::move(host);

    producerStop_.store(false, std::memory_order_release);
    producer_ = std::thread(&AudioEngine::producerLoop, this);
    if (!usbHost_->start(this, &error)) {
        producerStop_.store(true, std::memory_order_release);
        if (producer_.joinable()) producer_.join();
        producerStop_.store(false, std::memory_order_release);
        usbHost_.reset();
        activeSampleRate_.store(0, std::memory_order_release);
        activeChannelCount_.store(0, std::memory_order_release);
        activeExclusive_.store(false, std::memory_order_release);
        activeUsbNativeDsd_.store(false, std::memory_order_release);
        activeUsbPacking_.store(0, std::memory_order_release);
        activeUsbWordBytes_.store(0, std::memory_order_release);
        bitPerfectTransport_.store(false, std::memory_order_release);
        return fail(error.empty() ? "cannot start USB isochronous output" : error);
    }

    {
        std::lock_guard<std::mutex> errorLock(errorMutex_);
        lastError_.clear();
    }
    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "USB Native DSD started: %d Hz DSD (%d Hz USB, %d ch, %s), usbRate=%d, bitPerfect=1, source=%s",
        info.dsdRate, info.sampleRate, info.channels, usbDsdPackingName(config.packing),
        usbRate, codecName(info.codec)
    );
    return true;
}

void AudioEngine::stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    isPlaying_.store(false, std::memory_order_release);
    stopWorkerLocked();
    closeStreamLocked();
}

void AudioEngine::stopWorkerLocked() {
    producerStop_.store(true, std::memory_order_release);
    if (producer_.joinable()) {
        producer_.join();
    }
    producerStop_.store(false, std::memory_order_release);
}

void AudioEngine::closeStreamLocked() {
    if (stream_) {
        stream_->requestStop();
        stream_->close();
        stream_.reset();
    }
    if (usbHost_) {
        usbHost_->stop();
        usbHost_.reset();
    }
    activeSampleRate_.store(0, std::memory_order_release);
    activeChannelCount_.store(0, std::memory_order_release);
    activeExclusive_.store(false, std::memory_order_release);
    activeFormat_.store(0, std::memory_order_release);
    activeUsbNativeDsd_.store(false, std::memory_order_release);
    activeUsbPacking_.store(0, std::memory_order_release);
    activeUsbWordBytes_.store(0, std::memory_order_release);
    bitPerfectTransport_.store(false, std::memory_order_release);
    usbRawA_.clear();
    usbRawB_.clear();
    usbRawPos_ = 0;
    usbDopScratch_.clear();
}

void AudioEngine::onErrorAfterClose(oboe::AudioStream* /*audioStream*/, oboe::Result error) {
    disconnected_.store(true, std::memory_order_release);
    isPlaying_.store(false, std::memory_order_release);
    __android_log_print(ANDROID_LOG_WARN, kTag, "Audio stream error after close: %d",
                        static_cast<int>(error));
}

// ---------------------------------------------------------------------------
// Transport controls
// ---------------------------------------------------------------------------

void AudioEngine::setPlaying(bool playing) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool hasSource = sourceLoaded_.load(std::memory_order_acquire) && decoder_ != nullptr;

    if (playing && hasSource && eof_.load(std::memory_order_acquire)) {
        // Replay from the beginning after reaching EOF. The ring is already
        // drained here (the callback only flags EOF once it has popped every
        // frame), so it must NOT be reset while the audio callback is running.
        stopWorkerLocked();
        if (!decoder_->seekStart()) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to seek to start for replay");
            return;
        }
        playedFrames_.store(0, std::memory_order_release);
        eof_.store(false, std::memory_order_release);
        peq_.requestStateReset();
        if (activeUsbNativeDsd_.load(std::memory_order_acquire)) {
            // Never touch the USB-thread-only DSD buffers from here; the USB
            // output thread consumes this flag on its next pull.
            usbResetPending_.store(true, std::memory_order_release);
        }
        if (stream_ || usbHost_) {
            producerStop_.store(false, std::memory_order_release);
            producer_ = std::thread(&AudioEngine::producerLoop, this);
        }
    }
    isPlaying_.store(playing, std::memory_order_release);
}

void AudioEngine::setGain(float gain) {
    const float clamped = std::clamp(gain, 0.0f, 1.0f);
    gain_.store(clamped, std::memory_order_release);
}

void AudioEngine::setTestToneFrequency(double frequencyHz) {
    const double clamped = std::clamp(frequencyHz, 20.0, 20000.0);
    toneFrequencyHz_.store(clamped, std::memory_order_release);
}

EngineInfo AudioEngine::getInfo() const {
    std::lock_guard<std::mutex> lock(mutex_);
    EngineInfo info;
    info.sampleRate = activeSampleRate_.load(std::memory_order_acquire);
    info.channelCount = activeChannelCount_.load(std::memory_order_acquire);
    info.exclusiveMode = activeExclusive_.load(std::memory_order_acquire);
    const auto format = static_cast<oboe::AudioFormat>(activeFormat_.load(std::memory_order_acquire));
    info.isFloatPcm = (format == oboe::AudioFormat::Float);
    info.isInt32Pcm = (format == oboe::AudioFormat::I32);
    info.isUsbNativeDsd = activeUsbNativeDsd_.load(std::memory_order_acquire);
    info.usbDsdPacking = activeUsbPacking_.load(std::memory_order_acquire);

    const bool hasSource = sourceLoaded_.load(std::memory_order_acquire);
    const bool disconnected = disconnected_.load(std::memory_order_acquire);
    const bool aaudioAlive = stream_ != nullptr;
    const bool usbAlive = info.isUsbNativeDsd && usbHost_ && usbHost_->isRunning();
    if (info.isUsbNativeDsd && !usbAlive) {
        // The USB output thread stopped (isochronous error / unplug): report
        // no active stream so UI/engine callers can reopen the transport.
        info.sampleRate = 0;
        info.exclusiveMode = false;
    }
    info.isPlaying = isPlaying_.load(std::memory_order_acquire) &&
                     (aaudioAlive || usbAlive) && !disconnected;
    info.sourceLoaded = hasSource;
    info.bitDepth = sourceBitDepth_.load(std::memory_order_acquire);
    info.codecId = sourceCodecId_.load(std::memory_order_acquire);
    // DoP is the AAudio transport; direct USB native DSD is reported separately.
    info.dopActive = sourceIsDsd_.load(std::memory_order_acquire) && !info.isUsbNativeDsd;
    info.sourceSampleRate = sourceSampleRate_.load(std::memory_order_acquire);

    if (stream_) {
        info.framesPerBurst = stream_->getFramesPerBurst();
        info.bufferSizeInFrames = stream_->getBufferSizeInFrames();
        const auto xRun = stream_->getXRunCount();
        info.xRunCount = xRun ? xRun.value() : 0;
    } else if (usbHost_) {
        info.xRunCount = static_cast<int32_t>(
            std::min<int64_t>(usbHost_->isoErrors(), 0x7FFFFFFF));
    }

    if (hasSource) {
        const int32_t rate = sourceOutputRate_.load(std::memory_order_acquire);
        if (rate > 0) {
            info.positionMs = playedFrames_.load(std::memory_order_acquire) * 1000 / rate;
            info.durationMs = totalSourceFrames_.load(std::memory_order_acquire) * 1000 / rate;
        }
    }

    // The PEQ never touches DSD/DoP words (they are packed sample data, not
    // PCM): for DSD sources it is bypassed entirely.
    const bool isDsdSource = hasSource && sourceIsDsd_.load(std::memory_order_acquire);
    info.eqEnabled = peq_.isEnabled();
    info.eqActive = info.sampleRate > 0 && !isDsdSource && peq_.isActive();

    // Bit-perfect requires the bit-transparent transport, unity gain for PCM
    // (any scaling in float would introduce rounding; DSD/DoP ignores gain by
    // design), bypassed EQ and a valid stream.
    const bool gainUnity =
        isDsdSource || (gain_.load(std::memory_order_acquire) == 1.0f);
    info.bitPerfect = hasSource && !disconnected && (aaudioAlive || usbAlive) &&
                      info.sampleRate > 0 &&
                      bitPerfectTransport_.load(std::memory_order_acquire) && gainUnity &&
                      !info.eqActive;
    return info;
}

std::string AudioEngine::lastError() const {
    std::lock_guard<std::mutex> lock(errorMutex_);
    return lastError_;
}

// ---------------------------------------------------------------------------
// Producer thread: decoder -> lock-free SPSC ring buffer
// ---------------------------------------------------------------------------

void AudioEngine::producerLoop() {
    const int32_t channels = sourceChannels_.load(std::memory_order_acquire);
    if (channels <= 0 || decoder_ == nullptr) return;

    const bool int32Path = sourceInt32Path_.load(std::memory_order_acquire);
    const size_t chunkSamples = static_cast<size_t>(kDecodeChunkFrames) *
                                static_cast<size_t>(channels);
    std::vector<float> floatChunk;
    std::vector<int32_t> intChunk;
    if (int32Path) {
        intChunk.resize(chunkSamples);
    } else {
        floatChunk.resize(chunkSamples);
    }

    while (!producerStop_.load(std::memory_order_acquire)) {
        if (!isPlaying_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        const size_t freeSamples = int32Path ? intRing_.freeSpace() : ring_.freeSpace();
        const int64_t maxFrames = std::min<int64_t>(
            kDecodeChunkFrames,
            static_cast<int64_t>(freeSamples / static_cast<size_t>(channels))
        );
        if (maxFrames <= 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        const int64_t got = int32Path
            ? decoder_->readFramesI32(intChunk.data(), maxFrames)
            : decoder_->readFrames(floatChunk.data(), maxFrames);
        if (got <= 0) {
            // Producer is done; the consumer keeps draining the ring before the
            // transport is marked as finished.
            eof_.store(true, std::memory_order_release);
            break;
        }

        const size_t samples = static_cast<size_t>(got) * static_cast<size_t>(channels);
        size_t offset = 0;
        while (offset < samples && !producerStop_.load(std::memory_order_acquire)) {
            const size_t wrote = int32Path
                ? intRing_.push(intChunk.data() + offset, samples - offset)
                : ring_.push(floatChunk.data() + offset, samples - offset);
            offset += wrote;
            if (wrote == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (offset < samples) break;
    }
}

// ---------------------------------------------------------------------------
// Oboe data callback / rendering
// ---------------------------------------------------------------------------

oboe::DataCallbackResult AudioEngine::onAudioReady(
    oboe::AudioStream* /*audioStream*/,
    void* audioData,
    int32_t numFrames
) {
    if (audioData == nullptr || numFrames <= 0) {
        return oboe::DataCallbackResult::Continue;
    }
    renderFrames(audioData, numFrames);
    return oboe::DataCallbackResult::Continue;
}

void AudioEngine::renderFrames(void* audioData, int32_t numFrames) {
    if (sourceInt32Path_.load(std::memory_order_acquire)) {
        renderFramesInt32(audioData, numFrames);
        return;
    }
    auto* out = static_cast<uint8_t*>(audioData);
    const int32_t channels = activeChannelCount_.load(std::memory_order_acquire);
    const auto format = static_cast<oboe::AudioFormat>(activeFormat_.load(std::memory_order_acquire));
    const size_t scratchNeeded = static_cast<size_t>(kScratchFrames) * static_cast<size_t>(std::max(channels, 1));

    if (channels <= 0 || numFrames <= 0 || scratch_.size() < scratchNeeded) {
        const size_t bytes = static_cast<size_t>(std::max(numFrames, 0)) *
                             static_cast<size_t>(std::max(channels, 1)) *
                             static_cast<size_t>(bytesPerSampleForFormat(format));
        if (bytes > 0) std::memset(audioData, 0, bytes);
        return;
    }

    const size_t bytesPerFrame = static_cast<size_t>(channels) *
                                 static_cast<size_t>(bytesPerSampleForFormat(format));
    const bool playing = isPlaying_.load(std::memory_order_acquire) &&
                         !disconnected_.load(std::memory_order_acquire) &&
                         activeSampleRate_.load(std::memory_order_acquire) > 0;
    const bool hasSource = sourceLoaded_.load(std::memory_order_acquire);
    const bool isDsdSource = hasSource && sourceIsDsd_.load(std::memory_order_acquire);
    const float gain = gain_.load(std::memory_order_acquire);

    int32_t done = 0;
    while (done < numFrames) {
        const int32_t chunk = std::min(numFrames - done, kScratchFrames);
        const size_t samples = static_cast<size_t>(chunk) * static_cast<size_t>(channels);
        if (!playing) {
            std::fill(scratch_.begin(), scratch_.begin() + samples, 0.0f);
        } else if (hasSource) {
            renderFromSource(scratch_.data(), samples);
            // Volume scaling only applies to PCM. DoP words are packed DSD
            // bits (marker + data), so any scaling would corrupt the stream;
            // DSD/DoP is always transported at unity gain.
            if (gain != 1.0f && !isDsdSource) {
                for (size_t i = 0; i < samples; ++i) {
                    scratch_[i] *= gain;
                }
            }
        } else {
            renderTone(scratch_.data(), chunk);
        }
        // 10-band PEQ on the native audio thread, after source/gain and before
        // the float -> PCM/DoP conversion. Bypassed for DSD/DoP sources.
        if (playing && !isDsdSource) {
            peq_.process(scratch_.data(), chunk, channels);
        }
        convertAndStore(out + static_cast<size_t>(done) * bytesPerFrame, scratch_.data(), samples);
        done += chunk;
    }
}

void AudioEngine::renderFramesInt32(void* audioData, int32_t numFrames) {
    auto* out = static_cast<uint8_t*>(audioData);
    const int32_t channels = activeChannelCount_.load(std::memory_order_acquire);
    const auto format = static_cast<oboe::AudioFormat>(activeFormat_.load(std::memory_order_acquire));
    const size_t scratchNeeded = static_cast<size_t>(kScratchFrames) *
                                 static_cast<size_t>(std::max(channels, 1));

    if (channels <= 0 || numFrames <= 0 || scratch_.size() < scratchNeeded ||
        intScratch_.size() < scratchNeeded) {
        const size_t bytes = static_cast<size_t>(std::max(numFrames, 0)) *
                             static_cast<size_t>(std::max(channels, 1)) *
                             static_cast<size_t>(bytesPerSampleForFormat(format));
        if (bytes > 0) std::memset(audioData, 0, bytes);
        return;
    }

    const size_t bytesPerFrame = static_cast<size_t>(channels) *
                                 static_cast<size_t>(bytesPerSampleForFormat(format));
    const bool playing = isPlaying_.load(std::memory_order_acquire) &&
                         !disconnected_.load(std::memory_order_acquire) &&
                         activeSampleRate_.load(std::memory_order_acquire) > 0;
    const float gain = gain_.load(std::memory_order_acquire);

    int32_t done = 0;
    while (done < numFrames) {
        const int32_t chunk = std::min(numFrames - done, kScratchFrames);
        const size_t samples = static_cast<size_t>(chunk) * static_cast<size_t>(channels);
        if (!playing) {
            std::fill(intScratch_.begin(), intScratch_.begin() + samples, 0);
        } else {
            renderInt32FromSource(intScratch_.data(), samples);
        }

        // PEQ state bookkeeping: keep the processor informed when it stops
        // applying so the next activation starts from clean filter history,
        // without forcing the audio through float while bypassed.
        const bool peqActive = peq_.activeFlag();
        if (!peqActive && intPathPeqWasActive_) {
            std::fill(scratch_.begin(), scratch_.begin() + samples, 0.0f);
            peq_.process(scratch_.data(), chunk, channels);
        }
        intPathPeqWasActive_ = peqActive;
        const bool processInFloat = playing && (gain != 1.0f || peqActive);

        if (format == oboe::AudioFormat::I32 && !processInFloat) {
            // Unity gain + bypassed PEQ: copy the exact int32 samples untouched.
            std::memcpy(out + static_cast<size_t>(done) * bytesPerFrame,
                        intScratch_.data(), samples * sizeof(int32_t));
        } else {
            convertInt32ToFloat(intScratch_.data(), scratch_.data(), samples);
            if (playing) {
                if (gain != 1.0f) {
                    for (size_t i = 0; i < samples; ++i) scratch_[i] *= gain;
                }
                if (peqActive) {
                    peq_.process(scratch_.data(), chunk, channels);
                }
            }
            if (format == oboe::AudioFormat::I32) {
                convertFloatToInt32(
                    reinterpret_cast<int32_t*>(out + static_cast<size_t>(done) * bytesPerFrame),
                    scratch_.data(), samples
                );
            } else {
                std::memcpy(out + static_cast<size_t>(done) * bytesPerFrame,
                            scratch_.data(), samples * sizeof(float));
            }
        }
        done += chunk;
    }
}

void AudioEngine::renderTone(float* output, int32_t numFrames) {
    const int32_t channels = activeChannelCount_.load(std::memory_order_acquire);
    const int32_t rate = activeSampleRate_.load(std::memory_order_acquire);
    const float gain = gain_.load(std::memory_order_acquire) * kToneAmplitude;
    const double freq = toneFrequencyHz_.load(std::memory_order_acquire);
    const double phaseIncrement = (kTwoPi * freq) / static_cast<double>(rate);

    for (int32_t frame = 0; frame < numFrames; ++frame) {
        const float sample = static_cast<float>(std::sin(phase_)) * gain;
        phase_ += phaseIncrement;
        if (phase_ >= kTwoPi) {
            phase_ -= kTwoPi;
        }
        float* row = output + static_cast<size_t>(frame) * static_cast<size_t>(channels);
        for (int32_t ch = 0; ch < channels; ++ch) {
            row[ch] = sample;
        }
    }
}

size_t AudioEngine::popFrames(float* output, size_t frames, int32_t channels) {
    if (output == nullptr || channels <= 0) return 0;
    const size_t sampleCount = frames * static_cast<size_t>(channels);
    const size_t copied = ring_.pop(output, sampleCount);
    if (copied < sampleCount) {
        std::memset(output + copied, 0, (sampleCount - copied) * sizeof(float));
    }
    const size_t ch = static_cast<size_t>(channels);
    if (copied > 0) {
        playedFrames_.fetch_add(static_cast<int64_t>(copied / ch), std::memory_order_relaxed);
    }
    const int64_t total = totalSourceFrames_.load(std::memory_order_acquire);
    if (total > 0) {
        const int64_t played = playedFrames_.load(std::memory_order_relaxed);
        if (played > total) playedFrames_.store(total, std::memory_order_relaxed);
    }
    if (eof_.load(std::memory_order_acquire) && copied < sampleCount) {
        // Producer finished and the ring is fully drained: playback reached EOF.
        isPlaying_.store(false, std::memory_order_release);
    }
    return copied / ch;
}

void AudioEngine::renderFromSource(float* output, size_t sampleCount) {
    const int32_t channels = activeChannelCount_.load(std::memory_order_acquire);
    if (channels <= 0) return;
    popFrames(output, sampleCount / static_cast<size_t>(channels), channels);
}

int32_t AudioEngine::pullUsbFrames(uint8_t* dst, int32_t frames) {
    if (dst == nullptr || frames <= 0) return 0;
    const int32_t wordBytes = activeUsbWordBytes_.load(std::memory_order_acquire);
    const auto packing = static_cast<UsbDsdPacking>(
        activeUsbPacking_.load(std::memory_order_acquire));
    const size_t frameBytes = static_cast<size_t>(std::max(wordBytes, 1)) * 2u;
    auto fillSilence = [&]() {
        std::memset(dst, 0x69, static_cast<size_t>(frames) * frameBytes);
    };

    if (!activeUsbNativeDsd_.load(std::memory_order_acquire) || wordBytes <= 0) {
        fillSilence();
        return 0;
    }
    if (usbResetPending_.exchange(false, std::memory_order_acquire)) {
        usbRawA_.clear();
        usbRawB_.clear();
        usbRawPos_ = 0;
    }
    if (!isPlaying_.load(std::memory_order_acquire) ||
        disconnected_.load(std::memory_order_acquire)) {
        // Paused / stopped: send valid DSD silence (0x69 pattern), never
        // all-zero words which would be a full-scale negative DSD level.
        usbRawA_.clear();
        usbRawB_.clear();
        usbRawPos_ = 0;
        fillSilence();
        return 0;
    }

    const size_t bytesPerChannel = static_cast<size_t>(frames) * static_cast<size_t>(wordBytes);
    size_t available = usbRawA_.size() - usbRawPos_;
    if (available < bytesPerChannel) {
        const size_t missing = bytesPerChannel - available;
        const size_t dopFrames = (missing + 1) / 2;
        if (usbDopScratch_.size() < dopFrames * 2) usbDopScratch_.resize(dopFrames * 2);
        const size_t actual = popFrames(usbDopScratch_.data(), dopFrames, 2);
        usbRawA_.reserve(usbRawA_.size() + dopFrames * 2);
        usbRawB_.reserve(usbRawB_.size() + dopFrames * 2);
        for (size_t i = 0; i < dopFrames; ++i) {
            if (i < actual) {
                for (int32_t ch = 0; ch < 2; ++ch) {
                    const float f = usbDopScratch_[i * 2 + static_cast<size_t>(ch)];
                    const int32_t word = static_cast<int32_t>(std::lrintf(f * 8388608.0f));
                    const uint8_t b0 = static_cast<uint8_t>((word >> 8) & 0xFF);
                    const uint8_t b1 = static_cast<uint8_t>(word & 0xFF);
                    if (ch == 0) {
                        usbRawA_.push_back(b0);
                        usbRawA_.push_back(b1);
                    } else {
                        usbRawB_.push_back(b0);
                        usbRawB_.push_back(b1);
                    }
                }
            } else {
                usbRawA_.push_back(0x69);
                usbRawA_.push_back(0x69);
                usbRawB_.push_back(0x69);
                usbRawB_.push_back(0x69);
            }
        }
    }

    const size_t written = packDsdBytesToUsb(
        packing,
        usbRawA_.data() + usbRawPos_,
        usbRawB_.data() + usbRawPos_,
        bytesPerChannel,
        dst
    );
    if (written != bytesPerChannel * 2) {
        fillSilence();
        usbRawA_.clear();
        usbRawB_.clear();
        usbRawPos_ = 0;
        return 0;
    }
    usbRawPos_ += bytesPerChannel;
    if (usbRawPos_ >= usbRawA_.size()) {
        usbRawA_.clear();
        usbRawB_.clear();
        usbRawPos_ = 0;
    }
    return frames;
}

void AudioEngine::renderInt32FromSource(int32_t* output, size_t sampleCount) {
    const size_t copied = intRing_.pop(output, sampleCount);
    if (copied < sampleCount) {
        std::memset(output + copied, 0, (sampleCount - copied) * sizeof(int32_t));
    }

    const size_t channels = static_cast<size_t>(activeChannelCount_.load(std::memory_order_acquire));
    if (copied > 0 && channels > 0) {
        playedFrames_.fetch_add(static_cast<int64_t>(copied / channels), std::memory_order_relaxed);
    }
    const int64_t total = totalSourceFrames_.load(std::memory_order_acquire);
    if (total > 0) {
        const int64_t played = playedFrames_.load(std::memory_order_relaxed);
        if (played > total) playedFrames_.store(total, std::memory_order_relaxed);
    }

    if (eof_.load(std::memory_order_acquire) && copied < sampleCount) {
        isPlaying_.store(false, std::memory_order_release);
    }
}

void AudioEngine::convertInt32ToFloat(const int32_t* src, float* dst, size_t sampleCount) {
    // Divide in double so the full 32-bit integer range maps exactly to
    // [-1.0, 1.0) before rounding to the float32 DSP/gain path.
    for (size_t i = 0; i < sampleCount; ++i) {
        dst[i] = static_cast<float>(static_cast<double>(src[i]) / 2147483648.0);
    }
}

void AudioEngine::convertFloatToInt32(int32_t* dst, const float* src, size_t sampleCount) {
    for (size_t i = 0; i < sampleCount; ++i) {
        const double s = std::clamp(static_cast<double>(src[i]), -1.0, 1.0);
        long long v = std::llrint(s * 2147483648.0);
        if (v > 2147483647LL) v = 2147483647LL;
        if (v < -2147483648LL) v = -2147483648LL;
        dst[i] = static_cast<int32_t>(v);
    }
}

void AudioEngine::convertAndStore(uint8_t* dst, const float* src, size_t sampleCount) const {
    const auto format = static_cast<oboe::AudioFormat>(activeFormat_.load(std::memory_order_relaxed));
    switch (format) {
        case oboe::AudioFormat::I16: {
            auto* out = reinterpret_cast<int16_t*>(dst);
            for (size_t i = 0; i < sampleCount; ++i) {
                const float s = std::clamp(src[i], -1.0f, 1.0f);
                long v = std::lrintf(s * 32768.0f);
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                out[i] = static_cast<int16_t>(v);
            }
            break;
        }
        case oboe::AudioFormat::I24: {
            uint8_t* out = dst;
            for (size_t i = 0; i < sampleCount; ++i) {
                const float s = std::clamp(src[i], -1.0f, 1.0f);
                long v = std::lrintf(s * 8388608.0f);
                if (v > 8388607) v = 8388607;
                if (v < -8388608) v = -8388608;
                const uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(v));
                out[i * 3 + 0] = static_cast<uint8_t>(u & 0xFFu);
                out[i * 3 + 1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
                out[i * 3 + 2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
            }
            break;
        }
        case oboe::AudioFormat::I32: {
            auto* out = reinterpret_cast<int32_t*>(dst);
            convertFloatToInt32(out, src, sampleCount);
            break;
        }
        default: {
            std::memcpy(dst, src, sampleCount * sizeof(float));
            break;
        }
    }
}

} // namespace hires
