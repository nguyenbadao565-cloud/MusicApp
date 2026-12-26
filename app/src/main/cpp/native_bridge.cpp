#include <jni.h>

#include "audio_engine.h"
#include "metadata_reader.h"
#include "sacd_extract.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

hires::AudioEngine gEngine;
std::atomic<int32_t> gExtractProgress{0};

/// Big-endian binary writer for the metadata payload sent to Kotlin.
class ByteWriter {
public:
    void u8(uint8_t v) { data_.push_back(v); }
    void u32(uint32_t v) {
        data_.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        data_.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        data_.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        data_.push_back(static_cast<uint8_t>(v & 0xFF));
    }
    void i32(int32_t v) { u32(static_cast<uint32_t>(v)); }
    void u64(uint64_t v) {
        u32(static_cast<uint32_t>(v >> 32));
        u32(static_cast<uint32_t>(v & 0xFFFFFFFFu));
    }
    void i64(int64_t v) { u64(static_cast<uint64_t>(v)); }
    void str(const std::string& s) {
        u32(static_cast<uint32_t>(s.size()));
        data_.insert(data_.end(), s.begin(), s.end());
    }
    void bytes(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        data_.insert(data_.end(), b, b + n);
    }
    std::vector<uint8_t>& data() { return data_; }

private:
    std::vector<uint8_t> data_;
};

jbyteArray readMetadataToJni(JNIEnv* env, jint fileDescriptor) {
    std::unique_ptr<hires::Metadata> meta = hires::readMetadataFd(static_cast<int>(fileDescriptor));
    if (!meta) return nullptr;

    ByteWriter w;
    w.u32(1); // payload version
    w.str(meta->container);
    w.str(meta->title);
    w.str(meta->artist);
    w.str(meta->album);
    w.str(meta->albumArtist);
    w.str(meta->composer);
    w.str(meta->genre);
    w.str(meta->date);
    w.str(meta->trackNumber);
    w.str(meta->discNumber);
    w.str(meta->comment);
    w.str(meta->isrc);
    w.str(meta->publisher);
    w.str(meta->copyright);
    w.i32(meta->sampleRate);
    w.i32(meta->channels);
    w.i32(meta->bitDepth);
    w.i64(meta->durationMs);
    w.u32(static_cast<uint32_t>(meta->pictures.size()));
    for (const hires::PictureInfo& pic : meta->pictures) {
        w.u32(pic.type);
        w.str(pic.mime);
        w.str(pic.description);
        w.u32(static_cast<uint32_t>(pic.data.size()));
        if (!pic.data.empty()) w.bytes(pic.data.data(), pic.data.size());
    }
    w.i32(meta->sacdTrackCount);
    w.u8(meta->sacdStereoAvailable ? 1 : 0);
    w.u8(meta->sacdMultichannelOnly ? 1 : 0);
    w.u32(static_cast<uint32_t>(meta->sacdTracks.size()));
    for (const hires::MetadataTrack& t : meta->sacdTracks) {
        w.str(t.title);
        w.str(t.performer);
        w.i64(t.durationMs);
    }

    std::vector<uint8_t>& data = w.data();
    jbyteArray result = env->NewByteArray(static_cast<jsize>(data.size()));
    if (result != nullptr && !data.empty()) {
        env->SetByteArrayRegion(
            result, 0, static_cast<jsize>(data.size()),
            reinterpret_cast<const jbyte*>(data.data())
        );
    }
    return result;
}

} // namespace

extern "C" {

JNIEXPORT jboolean JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeLoadFile(
    JNIEnv* /*env*/,
    jobject /*thiz*/,
    jint fileDescriptor,
    jint sacdTrackIndex
) {
    return gEngine.loadFile(static_cast<int>(fileDescriptor), static_cast<int32_t>(sacdTrackIndex))
               ? JNI_TRUE
               : JNI_FALSE;
}

JNIEXPORT jstring JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeGetLastError(
    JNIEnv* env,
    jobject /*thiz*/
) {
    const std::string error = gEngine.lastError();
    return env->NewStringUTF(error.c_str());
}

JNIEXPORT void JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeClearSource(
    JNIEnv* /*env*/,
    jobject /*thiz*/
) {
    gEngine.clearSource();
}

JNIEXPORT jboolean JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeStart(
    JNIEnv* /*env*/,
    jobject /*thiz*/,
    jint sampleRate,
    jint channelCount,
    jboolean preferExclusive
) {
    return gEngine.start(sampleRate, channelCount, preferExclusive == JNI_TRUE)
               ? JNI_TRUE
               : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeStop(
    JNIEnv* /*env*/,
    jobject /*thiz*/
) {
    gEngine.stop();
}

JNIEXPORT void JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeSetPlaying(
    JNIEnv* /*env*/,
    jobject /*thiz*/,
    jboolean playing
) {
    gEngine.setPlaying(playing == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeSetGain(
    JNIEnv* /*env*/,
    jobject /*thiz*/,
    jfloat gain
) {
    gEngine.setGain(gain);
}

JNIEXPORT void JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeSetTestToneFrequency(
    JNIEnv* /*env*/,
    jobject /*thiz*/,
    jdouble frequencyHz
) {
    gEngine.setTestToneFrequency(frequencyHz);
}

JNIEXPORT jlongArray JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeGetEngineStats(
    JNIEnv* env,
    jobject /*thiz*/
) {
    const hires::EngineInfo info = gEngine.getInfo();
    // [0] sampleRate, [1] channelCount, [2] framesPerBurst, [3] bufferSizeInFrames,
    // [4] xRunCount, [5] exclusiveMode, [6] isFloatPcm, [7] isPlaying,
    // [8] bitDepth, [9] sourceLoaded, [10] positionMs, [11] durationMs,
    // [12] codecId, [13] bitPerfect, [14] dopActive, [15] sourceSampleRate,
    // [16] eqActive, [17] eqEnabled, [18] isInt32Pcm, [19] isUsbNativeDsd,
    // [20] usbDsdPacking
    const jlong values[21] = {
        info.sampleRate,
        info.channelCount,
        info.framesPerBurst,
        info.bufferSizeInFrames,
        info.xRunCount,
        info.exclusiveMode ? 1 : 0,
        info.isFloatPcm ? 1 : 0,
        info.isPlaying ? 1 : 0,
        info.bitDepth,
        info.sourceLoaded ? 1 : 0,
        info.positionMs,
        info.durationMs,
        info.codecId,
        info.bitPerfect ? 1 : 0,
        info.dopActive ? 1 : 0,
        info.sourceSampleRate,
        info.eqActive ? 1 : 0,
        info.eqEnabled ? 1 : 0,
        info.isInt32Pcm ? 1 : 0,
        info.isUsbNativeDsd ? 1 : 0,
        info.usbDsdPacking
    };
    jlongArray result = env->NewLongArray(21);
    if (result != nullptr) {
        env->SetLongArrayRegion(result, 0, 21, values);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Direct USB Audio Host (UAC2 Native DSD over isochronous OUT)
// ---------------------------------------------------------------------------

JNIEXPORT jboolean JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeStartUsbNativeDsd(
    JNIEnv* env,
    jobject /*thiz*/,
    jintArray configArray
) {
    if (configArray == nullptr) return JNI_FALSE;
    if (env->GetArrayLength(configArray) < 13) return JNI_FALSE;
    jint values[13] = {0};
    env->GetIntArrayRegion(configArray, 0, 13, values);

    hires::UsbNativeDsdConfig config;
    config.fd = values[0];
    config.interfaceNumber = values[1];
    config.altSetting = values[2];
    config.endpointAddress = values[3];
    config.maxPacketSize = values[4];
    config.interval = values[5];
    config.uacVersion = values[6];
    config.clockSourceId = values[7];
    config.controlInterface = values[8];
    config.uac1SamplingFreqControl = values[9] != 0;
    const int32_t packing = values[10];
    if (packing < static_cast<int32_t>(hires::UsbDsdPacking::DsdU32Be) ||
        packing > static_cast<int32_t>(hires::UsbDsdPacking::DsdU8)) {
        return JNI_FALSE;
    }
    config.packing = static_cast<hires::UsbDsdPacking>(packing);
    config.channels = values[11];
    config.dsdRate = values[12];
    config.highSpeed = true;

    return gEngine.startUsbNativeDsd(config) ? JNI_TRUE : JNI_FALSE;
}

// ---------------------------------------------------------------------------
// 10-band parametric EQ
// ---------------------------------------------------------------------------

JNIEXPORT void JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeSetEqEnabled(
    JNIEnv* /*env*/,
    jobject /*thiz*/,
    jboolean enabled
) {
    gEngine.setEqEnabled(enabled == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeSetEqPreampDb(
    JNIEnv* /*env*/,
    jobject /*thiz*/,
    jfloat preampDb
) {
    gEngine.setEqPreampDb(preampDb);
}

JNIEXPORT void JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeSetEqBand(
    JNIEnv* /*env*/,
    jobject /*thiz*/,
    jint index,
    jint type,
    jboolean enabled,
    jfloat frequencyHz,
    jfloat gainDb,
    jfloat q
) {
    hires::PeqBandParams band;
    band.enabled = enabled == JNI_TRUE;
    band.frequencyHz = frequencyHz;
    band.gainDb = gainDb;
    band.q = q;
    band.type = type;
    gEngine.setEqBand(index, band);
}

JNIEXPORT void JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeResetEq(
    JNIEnv* /*env*/,
    jobject /*thiz*/
) {
    gEngine.resetEq();
}

JNIEXPORT jfloatArray JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeGetEqParams(
    JNIEnv* env,
    jobject /*thiz*/
) {
    const hires::PeqParams params = gEngine.getEqParams();
    // [0] enabled, [1] preampDb, then 5 values per band:
    // [type, enabled, frequencyHz, gainDb, q]
    constexpr int32_t kValues = 2 + hires::kPeqBandCount * 5;
    jfloat values[kValues];
    values[0] = params.enabled ? 1.0f : 0.0f;
    values[1] = params.preampDb;
    for (int32_t i = 0; i < hires::kPeqBandCount; ++i) {
        const hires::PeqBandParams& band = params.bands[static_cast<size_t>(i)];
        const int32_t base = 2 + i * 5;
        values[base + 0] = static_cast<float>(band.type);
        values[base + 1] = band.enabled ? 1.0f : 0.0f;
        values[base + 2] = band.frequencyHz;
        values[base + 3] = band.gainDb;
        values[base + 4] = band.q;
    }
    jfloatArray result = env->NewFloatArray(kValues);
    if (result != nullptr) {
        env->SetFloatArrayRegion(result, 0, kValues, values);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Metadata / cover art / SACD track list
// ---------------------------------------------------------------------------

JNIEXPORT jbyteArray JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeReadMetadata(
    JNIEnv* env,
    jobject /*thiz*/,
    jint fileDescriptor
) {
    return readMetadataToJni(env, fileDescriptor);
}

// ---------------------------------------------------------------------------
// SACD ISO track extraction (DSF export)
// ---------------------------------------------------------------------------

JNIEXPORT jstring JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeExtractSacdTrack(
    JNIEnv* env,
    jobject /*thiz*/,
    jint inFileDescriptor,
    jint sacdTrackIndex,
    jint outFileDescriptor
) {
    gExtractProgress.store(0, std::memory_order_relaxed);
    std::string error;
    const bool ok = hires::extractSacdTrackToDsf(
        static_cast<int>(inFileDescriptor), static_cast<int32_t>(sacdTrackIndex),
        static_cast<int>(outFileDescriptor), &error, &gExtractProgress
    );
    if (ok) return nullptr;
    return env->NewStringUTF(error.empty() ? "SACD extraction failed" : error.c_str());
}

JNIEXPORT jint JNICALL
Java_com_hires_player_audio_NativeAudioEngine_nativeGetExtractProgress(
    JNIEnv* /*env*/,
    jobject /*thiz*/
) {
    return static_cast<jint>(gExtractProgress.load(std::memory_order_relaxed));
}

} // extern "C"
