#ifndef HIRES_PLAYER_USB_AUDIO_HOST_H
#define HIRES_PLAYER_USB_AUDIO_HOST_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hires {

/// Native DSD wire packing (USB Audio Data Formats 2.0 RAW_DATA / DSD format).
/// Each channel sample (word) carries 8 * wordBytes DSD bits, MSB first. The
/// USB sample rate is therefore dsdRate / (8 * wordBytes): DSD64 -> 88.2 kHz,
/// DSD128 -> 176.4 kHz and DSD256 -> 352.8 kHz for DSD_U32.
enum class UsbDsdPacking : int32_t {
    DsdU32Be = 0,
    DsdU32Le = 1,
    DsdU16Be = 2,
    DsdU16Le = 3,
    DsdU8 = 4
};

int32_t dsdWordBytes(UsbDsdPacking packing);
int32_t dsdBitsPerWord(UsbDsdPacking packing);
/// USB audio sample rate for a raw DSD bit rate (e.g. 2822400 -> 88200 for U32).
int32_t dsdUsbSampleRate(int32_t dsdRate, UsbDsdPacking packing);
const char* usbDsdPackingName(UsbDsdPacking packing);

/// One AudioStreaming alternate setting parsed from the UAC1/UAC2 configuration
/// descriptors.
struct UsbAltSettingInfo {
    int32_t interfaceNumber = 0;
    int32_t altSetting = 0;
    int32_t endpointAddress = 0; // OUT endpoint, e.g. 0x0D
    int32_t maxPacketSize = 0;   // bytes per (micro)frame
    int32_t interval = 1;        // bInterval
    int32_t channels = 0;
    int32_t subslotBytes = 0;
    int32_t bitResolution = 0;
    int32_t uacVersion = 1;
    int32_t formatType = 0;      // Type I = 1, Type IV (raw) = 4
    uint32_t formatBits = 0;     // UAC2 bmFormats (bit31 = RAW_DATA)
    int32_t clockSourceId = 0;   // UAC2 clock source entity for playback
    int32_t controlInterface = 0;// interface that owns the AudioControl entities
    bool samplingFreqControl = false; // UAC1 endpoint supports SAM_FREQ_CONTROL
    bool isPcm = false;
    bool isFloat = false;
    bool isRawData = false;      // Native DSD RAW_DATA alternate setting
    int32_t minRate = 0;
    int32_t maxRate = 0;
    std::vector<int32_t> rates;

    bool supportsRate(int32_t rate) const;
};

struct UsbAudioDescriptorInfo {
    int32_t uacVersion = 1;
    std::vector<UsbAltSettingInfo> altSettings;

    /// True when the descriptor set has any native-DSD (RAW_DATA) alt setting.
    bool hasNativeDsd() const;
};

/// Parses the raw configuration descriptors returned by
/// UsbDeviceConnection.getRawDescriptors(). Always returns a valid object with
/// an empty altSettings list when the input is malformed or contains no UAC
/// streaming interface.
UsbAudioDescriptorInfo parseUsbAudioDescriptors(const uint8_t* data, size_t size);

/// Chooses the best native-DSD alternate setting for [dsdRate] (raw DSD bit
/// rate, e.g. 2822400 / 5644800 / 11289600). Prefers a UAC2 RAW_DATA alt
/// setting with 32-bit subslots (DSD_U32_BE). Returns false with a reason in
/// [error] when the DAC exposes no suitable native DSD format.
bool selectUsbNativeDsdAlt(const UsbAudioDescriptorInfo& descriptors,
                           int32_t dsdRate,
                           UsbAltSettingInfo* altOut,
                           UsbDsdPacking* packingOut,
                           std::string* error);

/// Packs raw MSB-first DSD bytes into interleaved USB words.
/// [left] and [right] each contain [bytesPerChannel] DSD bytes (bit 7 of the
/// first byte is the oldest DSD bit). Writes bytesPerChannel / wordBytes USB
/// frames: for each frame one word for left then one for right. BE packings
/// keep DSD bytes in stream order; LE packings reverse the bytes inside each
/// word. Returns the number of bytes written into [dst] (the caller provides
/// at least (bytesPerChannel / wordBytes) * 2 * wordBytes bytes).
size_t packDsdBytesToUsb(UsbDsdPacking packing,
                         const uint8_t* left,
                         const uint8_t* right,
                         size_t bytesPerChannel,
                         uint8_t* dst);

/// Configuration for the native USB Audio Host transport. [fd] is the file
/// descriptor from UsbDeviceConnection.getFileDescriptor(); the host dup()
/// it, so the caller keeps its own connection object alive while streaming.
struct UsbNativeDsdConfig {
    int32_t fd = -1;
    int32_t interfaceNumber = 0;
    int32_t altSetting = 0;
    int32_t endpointAddress = 0;
    int32_t maxPacketSize = 0;
    int32_t interval = 1;
    int32_t uacVersion = 2;
    int32_t clockSourceId = 0;
    int32_t controlInterface = 0;
    bool uac1SamplingFreqControl = false;
    UsbDsdPacking packing = UsbDsdPacking::DsdU32Be;
    int32_t channels = 2;
    int32_t dsdRate = 0;
    /// High-speed isochronous endpoints use 125 us microframes (8000/s);
    /// full-speed endpoints use 1 ms frames (1000/s). When possible the host
    /// queries USBDEVFS_GET_SPEED and overrides this hint.
    bool highSpeed = true;
};

struct UsbIsoPacketDesc {
    int32_t length = 0;
    int32_t actualLength = 0;
    int32_t status = 0;
};

/// Opaque handle passed to the transport for one isochronous URB. [backend] is
/// owned by the concrete transport.
struct UsbIsoTransfer {
    uint8_t endpoint = 0;
    uint8_t* buffer = nullptr;
    int32_t bufferLength = 0;
    UsbIsoPacketDesc* packets = nullptr;
    int32_t packetCount = 0;
    void* backend = nullptr;
};

/// Low-level USB transport used by UsbAudioHost. The Android implementation
/// uses usbfs ioctls directly on the UsbManager file descriptor (isochronous
/// URBs are not exposed by the Java UsbDeviceConnection API); unit tests inject
/// a fake transport.
class UsbHostTransport {
public:
    virtual ~UsbHostTransport() = default;
    virtual bool control(uint8_t requestType,
                         uint8_t request,
                         uint16_t value,
                         uint16_t index,
                         void* data,
                         uint16_t length,
                         int timeoutMs,
                         std::string* error) = 0;
    /// Selects an alternate setting for an audio streaming interface. The
    /// default implementation sends the standard SET_INTERFACE request through
    /// control(); the usbfs transport overrides it with USBDEVFS_SETINTERFACE
    /// so the kernel also tracks the active endpoints/bandwidth.
    virtual bool setInterface(int interfaceNumber,
                              int altSetting,
                              std::string* error) {
        return control(0x01, 0x0B, static_cast<uint16_t>(altSetting),
                       static_cast<uint16_t>(interfaceNumber), nullptr, 0,
                       1000, error);
    }
    virtual bool submitIso(UsbIsoTransfer* transfer, std::string* error) = 0;
    virtual UsbIsoTransfer* reapIso(std::string* error) = 0;
    virtual void discardIso(UsbIsoTransfer* transfer) = 0;
};

/// Pull source for USB audio frames (one USB frame = channels * wordBytes).
/// Implementations must always fill [frames] USB frames in [dst] (padding
/// silence when paused/underrun) and return the number of source frames used.
class UsbAudioPullSource {
public:
    virtual ~UsbAudioPullSource() = default;
    virtual int32_t pullUsbFrames(uint8_t* dst, int32_t frames) = 0;
};

/// Streams native DSD to a USB DAC over isochronous OUT transfers.
class UsbAudioHost {
public:
    UsbAudioHost();
    ~UsbAudioHost();

    UsbAudioHost(const UsbAudioHost&) = delete;
    UsbAudioHost& operator=(const UsbAudioHost&) = delete;

    /// Duplicates [config.fd], selects the alternate setting (SET_INTERFACE)
    /// and programs the USB sample rate. Does not submit audio yet.
    bool open(const UsbNativeDsdConfig& config, std::string* error);

    /// Starts the isochronous output thread pulling from [source]. Must be
    /// called after open(). Returns false with [error] if URBs cannot be set up.
    bool start(UsbAudioPullSource* source, std::string* error);

    /// Stops the output thread and releases the USB file descriptor.
    void stop();

    bool isOpen() const { return transport_ != nullptr; }
    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    int32_t usbSampleRate() const { return usbSampleRate_; }
    int32_t channels() const { return channels_; }
    int32_t wordBytes() const { return wordBytes_; }
    UsbDsdPacking packing() const { return packing_; }
    const UsbNativeDsdConfig& config() const { return config_; }

    int64_t submittedUrbs() const { return submittedUrbs_.load(std::memory_order_relaxed); }
    int64_t completedUrbs() const { return completedUrbs_.load(std::memory_order_relaxed); }
    int64_t isoErrors() const { return isoErrors_.load(std::memory_order_relaxed); }
    std::string lastError() const;

    /// Test hook: replace the usbfs transport with a fake implementation. Must
    /// be called before open().
    void setTransportForTesting(std::unique_ptr<UsbHostTransport> transport);

private:
    struct Slot {
        UsbIsoTransfer transfer;
        std::vector<uint8_t> buffer;
        std::vector<UsbIsoPacketDesc> packets;
        int32_t packetFrames[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        int32_t totalFrames = 0;
        std::atomic<bool> inFlight{false};
    };

    void threadLoop();
    bool fillSlotLocked(Slot& slot);
    int32_t nextPacketFramesLocked();
    void failOpen(std::string* error, const std::string& message);
    void setError(const std::string& error);
    void stopThread();

    UsbNativeDsdConfig config_{};
    std::unique_ptr<UsbHostTransport> transport_;
    bool transportInjected_ = false;
    UsbAudioPullSource* source_ = nullptr;

    int32_t usbSampleRate_ = 0;
    int32_t channels_ = 0;
    int32_t wordBytes_ = 0;
    UsbDsdPacking packing_ = UsbDsdPacking::DsdU32Be;
    int32_t frameBytes_ = 0;
    int32_t packetsPerSecond_ = 0;

    // unique_ptr keeps Slot addresses stable even if the vector is resized
    // (UsbIsoTransfer::backend points back to the owning Slot).
    std::vector<std::unique_ptr<Slot>> slots_;
    static constexpr int32_t kUrbCount = 8;
    static constexpr int32_t kPacketsPerUrb = 8;
    int32_t frameAccumulator_ = 0;

    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<int64_t> submittedUrbs_{0};
    std::atomic<int64_t> completedUrbs_{0};
    std::atomic<int64_t> isoErrors_{0};

    mutable std::mutex errorMutex_;
    std::string lastError_;
};

} // namespace hires

#endif // HIRES_PLAYER_USB_AUDIO_HOST_H
