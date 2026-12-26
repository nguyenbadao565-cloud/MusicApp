#include "dsp/peq.h"

#include <algorithm>
#include <cmath>
#include <thread>

namespace hires {
namespace {

constexpr double kTwoPi = 6.28318530717958647692;
constexpr float kMinGainDb = 1e-3f;

constexpr float kDefaultFrequencies[kPeqBandCount] = {
    31.25f, 62.5f, 125.0f, 250.0f, 500.0f, 1000.0f, 2000.0f, 4000.0f, 8000.0f, 16000.0f
};

inline double dBToLinear(double db) {
    return std::pow(10.0, db / 20.0);
}

} // namespace

PeqParams defaultPeqParams() {
    PeqParams params;
    params.enabled = false;
    params.preampDb = 0.0f;
    for (int32_t i = 0; i < kPeqBandCount; ++i) {
        params.bands[static_cast<size_t>(i)] = PeqBandParams{
            true, kDefaultFrequencies[i], 0.0f, 1.41f,
            static_cast<int32_t>(PeqBandType::Peaking)
        };
    }
    return params;
}

PeqProcessor::PeqProcessor() : params_(defaultPeqParams()) {
    buffers_[0] = Snapshot{};
    buffers_[1] = Snapshot{};
    publishedIndex_.store(0, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Coefficients (RBJ audio-EQ-cookbook, computed in double precision)
// ---------------------------------------------------------------------------

PeqProcessor::Biquad PeqProcessor::makeBand(
    const PeqBandParams& band, int32_t sampleRate, bool& active
) {
    active = false;
    Biquad out;
    if (!band.enabled || sampleRate <= 0) return out;
    if (std::fabs(band.gainDb) <= kMinGainDb || !std::isfinite(band.gainDb)) return out;

    const double rate = static_cast<double>(sampleRate);
    const double nyquistLimit = 0.45 * rate;
    if (nyquistLimit < 10.0) return out;
    double f0 = static_cast<double>(band.frequencyHz);
    if (!std::isfinite(f0)) return out;
    f0 = std::clamp(f0, 10.0, nyquistLimit);
    const double gainDb = std::clamp(static_cast<double>(band.gainDb), -24.0, 24.0);
    const double q = std::clamp(static_cast<double>(band.q), 0.05, 30.0);

    const double A = std::pow(10.0, gainDb / 40.0);
    const double w0 = kTwoPi * f0 / rate;
    const double cosW = std::cos(w0);
    const double sinW = std::sin(w0);

    double b0, b1, b2, a0, a1, a2;
    const int32_t type = band.type;
    if (type == static_cast<int32_t>(PeqBandType::LowShelf) ||
        type == static_cast<int32_t>(PeqBandType::HighShelf)) {
        // Fixed shelf slope S = 0.8; Q only applies to peaking bands.
        constexpr double kShelfSlope = 0.8;
        const double alpha =
            sinW * 0.5 * std::sqrt((A + 1.0 / A) * (1.0 / kShelfSlope - 1.0) + 2.0);
        const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;
        const double ap1 = A + 1.0;
        const double am1 = A - 1.0;
        if (type == static_cast<int32_t>(PeqBandType::LowShelf)) {
            b0 = A * (ap1 - am1 * cosW + twoSqrtAAlpha);
            b1 = 2.0 * A * (am1 - ap1 * cosW);
            b2 = A * (ap1 - am1 * cosW - twoSqrtAAlpha);
            a0 = ap1 + am1 * cosW + twoSqrtAAlpha;
            a1 = -2.0 * (am1 + ap1 * cosW);
            a2 = ap1 + am1 * cosW - twoSqrtAAlpha;
        } else {
            b0 = A * (ap1 + am1 * cosW + twoSqrtAAlpha);
            b1 = -2.0 * A * (am1 + ap1 * cosW);
            b2 = A * (ap1 + am1 * cosW - twoSqrtAAlpha);
            a0 = ap1 - am1 * cosW + twoSqrtAAlpha;
            a1 = 2.0 * (am1 - ap1 * cosW);
            a2 = ap1 - am1 * cosW - twoSqrtAAlpha;
        }
    } else {
        // Peaking EQ.
        const double alpha = sinW / (2.0 * q);
        b0 = 1.0 + alpha * A;
        b1 = -2.0 * cosW;
        b2 = 1.0 - alpha * A;
        a0 = 1.0 + alpha / A;
        a1 = -2.0 * cosW;
        a2 = 1.0 - alpha / A;
    }

    if (!(a0 != 0.0) || !std::isfinite(a0)) return out;
    const double nb0 = b0 / a0, nb1 = b1 / a0, nb2 = b2 / a0;
    const double na1 = a1 / a0, na2 = a2 / a0;
    if (!std::isfinite(nb0) || !std::isfinite(nb1) || !std::isfinite(nb2) ||
        !std::isfinite(na1) || !std::isfinite(na2)) {
        return out;
    }
    out.b0 = static_cast<float>(nb0);
    out.b1 = static_cast<float>(nb1);
    out.b2 = static_cast<float>(nb2);
    out.a1 = static_cast<float>(na1);
    out.a2 = static_cast<float>(na2);
    active = true;
    return out;
}

PeqProcessor::Snapshot PeqProcessor::buildSnapshot(const PeqParams& params, int32_t sampleRate) {
    Snapshot snap;
    snap.enabled = params.enabled;
    if (sampleRate <= 0) return snap;

    const double preampDb = std::clamp(static_cast<double>(params.preampDb), -36.0, 24.0);
    snap.preamp = static_cast<float>(dBToLinear(preampDb));
    const bool preampActive = std::fabs(preampDb) > static_cast<double>(kMinGainDb);

    uint32_t mask = 0;
    for (int32_t i = 0; i < kPeqBandCount; ++i) {
        bool active = false;
        const Biquad coeffs = makeBand(params.bands[static_cast<size_t>(i)], sampleRate, active);
        if (active) {
            snap.bands[static_cast<size_t>(i)] = coeffs;
            mask |= (1u << i);
        }
    }
    snap.bandMask = mask;
    snap.apply = params.enabled && (mask != 0 || preampActive);
    return snap;
}

// ---------------------------------------------------------------------------
// Publishing (control threads)
// ---------------------------------------------------------------------------

void PeqProcessor::publishLocked() {
    const Snapshot snap = buildSnapshot(params_, sampleRate_);
    // Always write to the buffer that is not currently published. The audio
    // thread marks the buffer it is copying via readerBusy_, so wait (control
    // thread only) if it is still finishing a copy of that buffer.
    const int32_t published = publishedIndex_.load(std::memory_order_acquire);
    const int32_t target = 1 - published;
    int32_t spins = 0;
    while (readerBusy_.load(std::memory_order_seq_cst) == target) {
        std::this_thread::yield();
        if (++spins > 200000) break; // audio thread is never blocked; this is belt-and-braces
    }
    buffers_[target] = snap;
    activeFlag_.store(snap.apply, std::memory_order_release);
    publishedIndex_.store(target, std::memory_order_seq_cst);
    writeIndex_ = published;
}

void PeqProcessor::reset(int32_t sampleRate) {
    std::lock_guard<std::mutex> lock(writeMutex_);
    sampleRate_ = sampleRate > 0 ? sampleRate : 0;
    stateResetRequested_.store(true, std::memory_order_release);
    publishLocked();
}

void PeqProcessor::setEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(writeMutex_);
    if (params_.enabled == enabled) return;
    params_.enabled = enabled;
    publishLocked();
}

void PeqProcessor::setPreampDb(float preampDb) {
    std::lock_guard<std::mutex> lock(writeMutex_);
    const float clamped = std::clamp(preampDb, -36.0f, 24.0f);
    if (params_.preampDb == clamped) return;
    params_.preampDb = clamped;
    publishLocked();
}

void PeqProcessor::setBand(int32_t index, const PeqBandParams& band) {
    if (index < 0 || index >= kPeqBandCount) return;
    std::lock_guard<std::mutex> lock(writeMutex_);
    PeqBandParams sanitized = band;
    sanitized.enabled = band.enabled;
    sanitized.frequencyHz = std::clamp(
        std::isfinite(band.frequencyHz) ? band.frequencyHz : 1000.0f, 10.0f, 40000.0f
    );
    sanitized.gainDb = std::clamp(
        std::isfinite(band.gainDb) ? band.gainDb : 0.0f, -24.0f, 24.0f
    );
    sanitized.q = std::clamp(std::isfinite(band.q) ? band.q : 1.41f, 0.05f, 30.0f);
    if (sanitized.type != static_cast<int32_t>(PeqBandType::LowShelf) &&
        sanitized.type != static_cast<int32_t>(PeqBandType::HighShelf)) {
        sanitized.type = static_cast<int32_t>(PeqBandType::Peaking);
    }
    params_.bands[static_cast<size_t>(index)] = sanitized;
    publishLocked();
}

void PeqProcessor::setAll(const PeqParams& params) {
    // Copy first so setAll(peq.params()) style aliasing can never read state
    // that was already reset below.
    const PeqParams input = params;
    std::lock_guard<std::mutex> lock(writeMutex_);
    params_ = defaultPeqParams();
    params_.enabled = input.enabled;
    params_.preampDb = std::clamp(
        std::isfinite(input.preampDb) ? input.preampDb : 0.0f, -36.0f, 24.0f
    );
    for (int32_t i = 0; i < kPeqBandCount; ++i) {
        const PeqBandParams& band = input.bands[static_cast<size_t>(i)];
        PeqBandParams& dst = params_.bands[static_cast<size_t>(i)];
        dst.enabled = band.enabled;
        dst.frequencyHz = std::clamp(
            std::isfinite(band.frequencyHz) ? band.frequencyHz : 1000.0f, 10.0f, 40000.0f
        );
        dst.gainDb = std::clamp(std::isfinite(band.gainDb) ? band.gainDb : 0.0f, -24.0f, 24.0f);
        dst.q = std::clamp(std::isfinite(band.q) ? band.q : 1.41f, 0.05f, 30.0f);
        dst.type = (band.type == static_cast<int32_t>(PeqBandType::LowShelf) ||
                    band.type == static_cast<int32_t>(PeqBandType::HighShelf))
                       ? band.type
                       : static_cast<int32_t>(PeqBandType::Peaking);
    }
    publishLocked();
}

PeqParams PeqProcessor::params() const {
    std::lock_guard<std::mutex> lock(writeMutex_);
    return params_;
}

bool PeqProcessor::isActive() const {
    std::lock_guard<std::mutex> lock(writeMutex_);
    return buildSnapshot(params_, sampleRate_).apply;
}

bool PeqProcessor::isEnabled() const {
    std::lock_guard<std::mutex> lock(writeMutex_);
    return params_.enabled;
}

// ---------------------------------------------------------------------------
// Audio thread
// ---------------------------------------------------------------------------

void PeqProcessor::copyPublished() noexcept {
    // Reader/writer handshake: announce the buffer we are about to copy, then
    // confirm it is still the published one. The writer never overwrites a
    // buffer announced by readerBusy_, so a confirmed copy cannot tear.
    for (int attempt = 0; attempt < 8; ++attempt) {
        const int32_t idx = publishedIndex_.load(std::memory_order_acquire);
        readerBusy_.store(idx, std::memory_order_seq_cst);
        if (publishedIndex_.load(std::memory_order_acquire) == idx) {
            audioSnapshot_ = buffers_[idx];
            audioIndex_ = idx;
            readerBusy_.store(-1, std::memory_order_release);
            return;
        }
        readerBusy_.store(-1, std::memory_order_release);
    }
    // No consistent snapshot this callback (writer was mid-update): keep the
    // previous coefficients for this block; the next callback will retry.
}

void PeqProcessor::clearStates() noexcept {
    for (auto& channel : states_) {
        for (auto& s : channel) {
            s.z1 = 0.0f;
            s.z2 = 0.0f;
        }
    }
}

bool PeqProcessor::process(float* interleaved, int32_t frames, int32_t channels) noexcept {
    if (interleaved == nullptr || frames <= 0 || channels <= 0) return false;

    copyPublished();
    if (stateResetRequested_.exchange(false, std::memory_order_acq_rel)) {
        clearStates();
        audioApplying_ = false;
    }

    const Snapshot& snap = audioSnapshot_;
    if (!snap.apply || channels > kPeqMaxChannels) {
        audioApplying_ = false;
        return false;
    }
    if (!audioApplying_) {
        // First block after being bypassed/disabled: start from clean state so
        // stale biquad history cannot produce a click.
        clearStates();
        audioApplying_ = true;
    }

    const uint32_t mask = snap.bandMask;
    const float preamp = snap.preamp;
    if (mask == 0) {
        if (preamp != 1.0f) {
            const size_t count = static_cast<size_t>(frames) * static_cast<size_t>(channels);
            for (size_t i = 0; i < count; ++i) interleaved[i] *= preamp;
        }
        return true;
    }

    for (int32_t ch = 0; ch < channels; ++ch) {
        BiquadState* st = states_[static_cast<size_t>(ch)].data();
        float* p = interleaved + ch;
        for (int32_t f = 0; f < frames; ++f, p += channels) {
            float x = *p * preamp;
            for (int32_t b = 0; b < kPeqBandCount; ++b) {
                if (!(mask & (1u << b))) continue;
                const Biquad& c = snap.bands[static_cast<size_t>(b)];
                // Transposed direct form II.
                const float y = c.b0 * x + st[b].z1;
                float z1 = c.b1 * x - c.a1 * y + st[b].z2;
                float z2 = c.b2 * x - c.a2 * y;
                if (std::fabs(z1) < 1e-25f) z1 = 0.0f; // flush denormals
                if (std::fabs(z2) < 1e-25f) z2 = 0.0f;
                st[b].z1 = z1;
                st[b].z2 = z2;
                x = y;
            }
            *p = x;
        }
    }
    return true;
}

} // namespace hires
