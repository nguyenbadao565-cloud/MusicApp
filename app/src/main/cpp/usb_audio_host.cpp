#include "usb_audio_host.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>

#if defined(__linux__) || defined(__ANDROID__)
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>
#include <unistd.h>
#define HIRES_HAVE_USBFS 1
#else
#define HIRES_HAVE_USBFS 0
#endif

namespace hires {

int32_t dsdWordBytes(UsbDsdPacking packing) {
    switch (packing) {
        case UsbDsdPacking::DsdU32Be:
        case UsbDsdPacking::DsdU32Le: return 4;
        case UsbDsdPacking::DsdU16Be:
        case UsbDsdPacking::DsdU16Le: return 2;
        case UsbDsdPacking::DsdU8: return 1;
    }
    return 4;
}

int32_t dsdBitsPerWord(UsbDsdPacking packing) {
    return dsdWordBytes(packing) * 8;
}

int32_t dsdUsbSampleRate(int32_t dsdRate, UsbDsdPacking packing) {
    const int32_t bits = dsdBitsPerWord(packing);
    if (dsdRate <= 0 || bits <= 0) return 0;
    return dsdRate / bits;
}

const char* usbDsdPackingName(UsbDsdPacking packing) {
    switch (packing) {
        case UsbDsdPacking::DsdU32Be: return "DSD_U32_BE";
        case UsbDsdPacking::DsdU32Le: return "DSD_U32_LE";
        case UsbDsdPacking::DsdU16Be: return "DSD_U16_BE";
        case UsbDsdPacking::DsdU16Le: return "DSD_U16_LE";
        case UsbDsdPacking::DsdU8: return "DSD_U8";
    }
    return "DSD_U32_BE";
}

bool UsbAltSettingInfo::supportsRate(int32_t rate) const {
    if (rate <= 0) return false;
    if (!rates.empty()) {
        return std::find(rates.begin(), rates.end(), rate) != rates.end();
    }
    if (minRate > 0 && maxRate > 0) return rate >= minRate && rate <= maxRate;
    // UAC2 sample rates live in the Clock Source control ranges, not in the
    // descriptors; an empty list means "query/assume at open time".
    return true;
}

bool UsbAudioDescriptorInfo::hasNativeDsd() const {
    return std::any_of(altSettings.begin(), altSettings.end(), [](const UsbAltSettingInfo& a) {
        return a.isRawData && a.endpointAddress != 0 && a.channels == 2;
    });
}

namespace {

uint16_t le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t le24(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16);
}

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void putLe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

} // namespace

// ---------------------------------------------------------------------------
// UAC1 / UAC2 descriptor parsing
// ---------------------------------------------------------------------------

UsbAudioDescriptorInfo parseUsbAudioDescriptors(const uint8_t* data, size_t size) {
    UsbAudioDescriptorInfo result;
    if (data == nullptr || size < 2) return result;

    struct PendingAlt {
        UsbAltSettingInfo info;
        bool hasEndpoint = false;
        bool uac2Hint = false;
    };

    int32_t uacVersion = 0; // 2 when an AC header / protocol says UAC2
    int32_t controlInterface = -1;
    int32_t clockSourceId = 0;
    int32_t clockSourceControlInterface = -1;
    int32_t clockSourceRateControlId = 0;
    int32_t clockSourceRateControlInterface = -1;

    bool inAc = false;
    bool inAs = false;
    int32_t currentInterface = -1;
    int32_t currentAlt = 0;
    int32_t currentProtocol = 0;
    PendingAlt pending;

    auto flushPending = [&]() {
        if (inAs && pending.hasEndpoint) {
            UsbAltSettingInfo info = pending.info;
            if (uacVersion == 2) info.uacVersion = 2;
            else if (info.uacVersion <= 0) info.uacVersion = 1;
            if (info.controlInterface <= 0) info.controlInterface = controlInterface;
            if (info.uacVersion == 2) {
                if (info.clockSourceId <= 0) {
                    info.clockSourceId = clockSourceRateControlId > 0
                        ? clockSourceRateControlId : clockSourceId;
                }
                if (info.controlInterface <= 0) {
                    info.controlInterface = clockSourceRateControlInterface > 0
                        ? clockSourceRateControlInterface : clockSourceControlInterface;
                }
                if (info.clockSourceId <= 0) info.clockSourceId = 0;
            }
            if (info.controlInterface < 0) info.controlInterface = 0;
            if (info.channels > 0 && info.subslotBytes > 0) {
                if (info.isRawData) {
                    if (info.bitResolution <= 0) info.bitResolution = info.subslotBytes * 8;
                    info.isPcm = false;
                } else if (info.uacVersion == 1) {
                    info.formatType = 1;
                    info.formatBits = 1;
                    info.isPcm = true;
                } else {
                    if (info.formatBits == 0) info.formatBits = 1;
                    info.isPcm = (info.formatBits & 0x1u) != 0;
                    info.isFloat = (info.formatBits & 0x4u) != 0;
                }
            }
            result.altSettings.push_back(info);
        }
        pending = PendingAlt{};
    };

    size_t i = 0;
    while (i + 2 <= size) {
        const uint8_t len = data[i];
        if (len < 2 || i + len > size) break;
        const uint8_t type = data[i + 1];

        if (type == 0x04 && len >= 9) {
            flushPending();
            currentAlt = data[i + 3];
            currentProtocol = data[i + 7];
            currentInterface = data[i + 2];
            const uint8_t ifClass = data[i + 5];
            const uint8_t ifSub = data[i + 6];
            inAc = ifClass == 0x01 && ifSub == 0x01;
            inAs = ifClass == 0x01 && ifSub == 0x02 && currentAlt > 0;
            if (inAc) controlInterface = currentInterface;
            if (inAs) {
                pending.info = UsbAltSettingInfo{};
                pending.info.interfaceNumber = currentInterface;
                pending.info.altSetting = currentAlt;
                if (currentProtocol == 0x20) {
                    pending.info.uacVersion = 2;
                    pending.uac2Hint = true;
                    uacVersion = 2;
                } else if (currentProtocol == 0x00) {
                    pending.info.uacVersion = 1;
                }
            }
        } else if (type == 0x24 && len >= 4) {
            const uint8_t subtype = data[i + 2];
            if (inAc) {
                if (subtype == 0x01 && len >= 5) {
                    const uint16_t bcd = le16(data + i + 3);
                    if (bcd >= 0x0200) uacVersion = 2;
                    else if (uacVersion == 0) uacVersion = 1;
                    controlInterface = currentInterface;
                } else if (subtype == 0x0A && len >= 8) {
                    // UAC2 Clock Source: bClockID at +3, bmControls at +5.
                    const int32_t id = data[i + 3];
                    const uint8_t controls = data[i + 5];
                    if (id > 0) {
                        if (clockSourceId == 0) {
                            clockSourceId = id;
                            clockSourceControlInterface = currentInterface;
                        }
                        if ((controls & 0x01u) != 0 && clockSourceRateControlId == 0) {
                            clockSourceRateControlId = id;
                            clockSourceRateControlInterface = currentInterface;
                        }
                    }
                }
            } else if (inAs) {
                const bool uac2 = currentProtocol == 0x20 || pending.uac2Hint;
                if (subtype == 0x01) { // AS_GENERAL
                    if (uac2) {
                        if (len >= 11) {
                            const int32_t formatType = data[i + 5];
                            const uint32_t formats = le32(data + i + 6);
                            const int32_t channels = data[i + 10];
                            if (formatType > 0) pending.info.formatType = formatType;
                            if (formats != 0) pending.info.formatBits |= formats;
                            if (channels > 0) pending.info.channels = channels;
                        }
                    } else if (len >= 7) {
                        const uint16_t tag = le16(data + i + 5);
                        if (tag == 1) {
                            pending.info.formatType = 1;
                            pending.info.formatBits = 1;
                            pending.info.isPcm = true;
                        }
                    }
                } else if (subtype == 0x02) { // FORMAT_TYPE
                    const int32_t formatType = data[i + 3];
                    if (uac2) {
                        // UAC2 Format Type I: bLength=6, bFormatType +3,
                        // bSubslotSize +4, bBitResolution +5. The format
                        // bitmap (bmFormats) and channel count live in
                        // AS_GENERAL above.
                        if (formatType == 1 && len >= 6) {
                            const int32_t subslot = data[i + 4];
                            const int32_t bits = data[i + 5];
                            if (subslot >= 1 && subslot <= 4) pending.info.subslotBytes = subslot;
                            if (bits >= 1 && bits <= 32) pending.info.bitResolution = bits;
                            pending.info.formatType = 1;
                        } else if (formatType == 4 && len >= 4) {
                            // Format Type IV: raw bitstream (IEC 61937 / DSD).
                            pending.info.formatType = 4;
                            pending.info.isRawData = true;
                            if (pending.info.subslotBytes <= 0) pending.info.subslotBytes = 4;
                            if (pending.info.bitResolution <= 0) pending.info.bitResolution = 32;
                        }
                    } else if (formatType == 1 && len >= 8) {
                        const int32_t channels = data[i + 4];
                        const int32_t subslot = data[i + 5];
                        const int32_t bits = data[i + 6];
                        const int32_t freqType = data[i + 7];
                        if (channels >= 1 && channels <= 8 && subslot >= 1 && subslot <= 4 &&
                            bits >= 1 && bits <= 32) {
                            pending.info.formatType = 1;
                            pending.info.formatBits = 1;
                            pending.info.isPcm = true;
                            pending.info.channels = channels;
                            pending.info.subslotBytes = subslot;
                            pending.info.bitResolution = bits;
                            if (freqType == 0 && len >= 14) {
                                pending.info.minRate = static_cast<int32_t>(le24(data + i + 8));
                                pending.info.maxRate = static_cast<int32_t>(le24(data + i + 11));
                            } else if (freqType >= 1 && freqType <= 16 &&
                                       len >= static_cast<uint8_t>(8 + freqType * 3)) {
                                for (int32_t k = 0; k < freqType; ++k) {
                                    const int32_t rate = static_cast<int32_t>(
                                        le24(data + i + 8 + k * 3));
                                    if (rate > 0) pending.info.rates.push_back(rate);
                                }
                            }
                        }
                    }
                }
            }
        } else if (type == 0x05 && len >= 7) {
            if (inAs && pending.info.altSetting > 0) {
                const int32_t addr = data[i + 2];
                const uint8_t attrs = data[i + 3];
                const int32_t maxPacket = le16(data + i + 4) & 0x07FF;
                const int32_t interval = data[i + 6];
                const bool isOut = (addr & 0x80) == 0;
                const bool isIso = (attrs & 0x03u) == 0x01u;
                if (isOut && isIso && maxPacket > 0) {
                    pending.info.endpointAddress = addr;
                    pending.info.maxPacketSize = maxPacket;
                    pending.info.interval = interval > 0 ? interval : 1;
                    pending.hasEndpoint = true;
                }
            }
        } else if (type == 0x25 && len >= 4) {
            // Class-specific AS isochronous audio data endpoint descriptor:
            // UAC1 bmAttributes bit 0 = SAMPLING_FREQ_CONTROL.
            if (inAs && pending.info.altSetting > 0 && data[i + 2] == 0x01 &&
                currentProtocol != 0x20 && !pending.uac2Hint) {
                pending.info.samplingFreqControl = (data[i + 3] & 0x01u) != 0;
            }
        }
        i += len;
    }
    flushPending();

    result.uacVersion = uacVersion >= 2 ? 2 : 1;
    for (UsbAltSettingInfo& alt : result.altSettings) {
        if (result.uacVersion >= 2) alt.uacVersion = 2;
        if (alt.uacVersion <= 0) alt.uacVersion = result.uacVersion;
        if (alt.controlInterface <= 0) alt.controlInterface = controlInterface;
        if (alt.uacVersion >= 2) {
            if (alt.clockSourceId <= 0) {
                alt.clockSourceId = clockSourceRateControlId > 0
                    ? clockSourceRateControlId : clockSourceId;
            }
            if (alt.controlInterface <= 0) {
                alt.controlInterface = clockSourceRateControlInterface > 0
                    ? clockSourceRateControlInterface : clockSourceControlInterface;
            }
            if (alt.controlInterface < 0) alt.controlInterface = 0;
            if (alt.formatType == 1) {
                const uint32_t bits = alt.formatBits;
                if (bits == 0x1Fu && alt.subslotBytes == 4 && alt.bitResolution == 32) {
                    // Non-conformant DACs that put the raw-data bitmap in the
                    // low bits instead of bit 31.
                    alt.isRawData = true;
                } else if ((bits & 0x80000000u) != 0) {
                    alt.isRawData = true;
                }
                if (alt.isRawData) {
                    alt.isPcm = false;
                    alt.isFloat = false;
                }
            } else if (alt.formatType == 4) {
                alt.isRawData = true;
                alt.isPcm = false;
            }
            if (alt.isRawData && alt.subslotBytes <= 0) alt.subslotBytes = 4;
            if (alt.isRawData && alt.bitResolution <= 0) {
                alt.bitResolution = alt.subslotBytes * 8;
            }
        }
    }
    return result;
}

bool selectUsbNativeDsdAlt(const UsbAudioDescriptorInfo& descriptors,
                           int32_t dsdRate,
                           UsbAltSettingInfo* altOut,
                           UsbDsdPacking* packingOut,
                           std::string* error) {
    if (altOut) *altOut = UsbAltSettingInfo{};
    if (packingOut) *packingOut = UsbDsdPacking::DsdU32Be;
    if (dsdRate <= 0) {
        if (error) *error = "invalid DSD rate";
        return false;
    }

    bool found = false;
    int32_t bestScore = -1;
    UsbAltSettingInfo bestAlt;
    UsbDsdPacking bestPacking = UsbDsdPacking::DsdU32Be;

    for (const UsbAltSettingInfo& alt : descriptors.altSettings) {
        if (!alt.isRawData || alt.endpointAddress == 0 || alt.channels != 2) continue;
        if (alt.uacVersion < 2) continue;

        UsbDsdPacking packing;
        switch (alt.subslotBytes) {
            case 4: packing = UsbDsdPacking::DsdU32Be; break;
            case 2: packing = UsbDsdPacking::DsdU16Be; break;
            case 1: packing = UsbDsdPacking::DsdU8; break;
            default: continue;
        }
        const int32_t bits = dsdBitsPerWord(packing);
        if (dsdRate % bits != 0) continue;
        const int32_t usbRate = dsdUsbSampleRate(dsdRate, packing);
        if (!alt.supportsRate(usbRate)) continue;
        // High-speed isochronous endpoint: one packet per 125 us microframe.
        const int32_t frameBytes = 2 * alt.subslotBytes;
        const int32_t requiredPacket =
            static_cast<int32_t>((static_cast<int64_t>(usbRate) * frameBytes + 7999) / 8000);
        if (alt.maxPacketSize > 0 && alt.maxPacketSize < requiredPacket) continue;

        // Prefer 32-bit words, then the smallest endpoint that fits the rate.
        const int32_t wordScore = alt.subslotBytes * 100;
        const int32_t packetScore = alt.maxPacketSize > 0
            ? std::max(0, 5000 - alt.maxPacketSize) / 16 : 0;
        const int32_t score = wordScore + packetScore;
        if (!found || score > bestScore) {
            found = true;
            bestScore = score;
            bestAlt = alt;
            bestPacking = packing;
        }
    }

    if (!found) {
        if (error) {
            *error = "no USB native DSD (RAW_DATA) alternate setting for " +
                     std::to_string(dsdRate) + " Hz DSD";
        }
        return false;
    }
    if (altOut) *altOut = bestAlt;
    if (packingOut) *packingOut = bestPacking;
    return true;
}

// ---------------------------------------------------------------------------
// DSD word packing
// ---------------------------------------------------------------------------

size_t packDsdBytesToUsb(UsbDsdPacking packing,
                         const uint8_t* left,
                         const uint8_t* right,
                         size_t bytesPerChannel,
                         uint8_t* dst) {
    if (left == nullptr || right == nullptr || dst == nullptr) return 0;
    const size_t word = static_cast<size_t>(dsdWordBytes(packing));
    if (word == 0 || bytesPerChannel % word != 0) return 0;
    const size_t frames = bytesPerChannel / word;
    uint8_t* out = dst;
    for (size_t f = 0; f < frames; ++f) {
        const uint8_t* l = left + f * word;
        const uint8_t* r = right + f * word;
        if (packing == UsbDsdPacking::DsdU32Be || packing == UsbDsdPacking::DsdU16Be ||
            packing == UsbDsdPacking::DsdU8) {
            std::memcpy(out, l, word);
            out += word;
            std::memcpy(out, r, word);
            out += word;
        } else {
            for (size_t b = 0; b < word; ++b) out[b] = l[word - 1 - b];
            out += word;
            for (size_t b = 0; b < word; ++b) out[b] = r[word - 1 - b];
            out += word;
        }
    }
    return static_cast<size_t>(frames) * 2 * word;
}

// ---------------------------------------------------------------------------
// Android usbfs transport
// ---------------------------------------------------------------------------

#if HIRES_HAVE_USBFS

namespace {

int queryUsbSpeed(int fd) {
#ifdef USBDEVFS_GET_SPEED
    if (fd >= 0) {
        const int speed = ::ioctl(fd, USBDEVFS_GET_SPEED, 0);
        if (speed > 0) return speed;
    }
#else
    (void)fd;
#endif
    return 0;
}

class UsbfsTransport final : public UsbHostTransport {
public:
    explicit UsbfsTransport(int fd) : fd_(fd) {}
    ~UsbfsTransport() override {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    bool control(uint8_t requestType,
                 uint8_t request,
                 uint16_t value,
                 uint16_t index,
                 void* data,
                 uint16_t length,
                 int timeoutMs,
                 std::string* error) override {
        struct usbdevfs_ctrltransfer ctrl{};
        ctrl.bRequestType = requestType;
        ctrl.bRequest = request;
        ctrl.wValue = value;
        ctrl.wIndex = index;
        ctrl.wLength = length;
        ctrl.timeout = timeoutMs > 0 ? timeoutMs : 1000;
        ctrl.data = data;
        int ret;
        do {
            ret = ::ioctl(fd_, USBDEVFS_CONTROL, &ctrl);
        } while (ret < 0 && errno == EINTR);
        if (ret < 0) {
            if (error) {
                *error = std::string("USB control request failed: ") + std::strerror(errno);
            }
            return false;
        }
        return true;
    }

    bool setInterface(int interfaceNumber,
                      int altSetting,
                      std::string* error) override {
#ifdef USBDEVFS_SETINTERFACE
        struct usbdevfs_setinterface setintf{};
        setintf.interface = static_cast<unsigned int>(interfaceNumber);
        setintf.altsetting = static_cast<unsigned int>(altSetting);
        int ret;
        do {
            ret = ::ioctl(fd_, USBDEVFS_SETINTERFACE, &setintf);
        } while (ret < 0 && errno == EINTR);
        if (ret < 0) {
            if (error) {
                *error = std::string("USBDEVFS_SETINTERFACE failed: ") + std::strerror(errno);
            }
            return false;
        }
        return true;
#else
        return UsbHostTransport::setInterface(interfaceNumber, altSetting, error);
#endif
    }

    bool submitIso(UsbIsoTransfer* transfer, std::string* error) override {
        if (transfer == nullptr || transfer->packetCount <= 0) {
            if (error) *error = "invalid isochronous transfer";
            return false;
        }
        auto urb = std::make_unique<RealUrb>();
        const size_t packets = static_cast<size_t>(transfer->packetCount);
        urb->storage.assign(sizeof(struct usbdevfs_urb) +
                                packets * sizeof(struct usbdevfs_iso_packet_desc), 0);
        auto* u = reinterpret_cast<struct usbdevfs_urb*>(urb->storage.data());
        u->type = USBDEVFS_URB_TYPE_ISO;
        u->endpoint = transfer->endpoint;
        u->status = 0;
        u->flags = USBDEVFS_URB_ISO_ASAP;
        u->buffer = transfer->buffer;
        u->buffer_length = transfer->bufferLength;
        u->actual_length = 0;
        u->start_frame = 0;
        u->number_of_packets = transfer->packetCount;
        u->error_count = 0;
        u->signr = 0;
        u->usercontext = transfer;
        for (int32_t i = 0; i < transfer->packetCount; ++i) {
            u->iso_frame_desc[i].length = static_cast<unsigned int>(
                transfer->packets ? transfer->packets[i].length : 0);
            u->iso_frame_desc[i].actual_length = 0;
            u->iso_frame_desc[i].status = 0;
        }

        int ret;
        do {
            ret = ::ioctl(fd_, USBDEVFS_SUBMITURB, u);
        } while (ret < 0 && errno == EINTR);
        if (ret < 0) {
            if (error) {
                *error = std::string("USBDEVFS_SUBMITURB failed: ") + std::strerror(errno);
            }
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(urbMutex_);
            urbs_[transfer] = std::move(urb);
        }
        return true;
    }

    UsbIsoTransfer* reapIso(std::string* error) override {
        void* urbPtr = nullptr;
        int ret;
        do {
            ret = ::ioctl(fd_, USBDEVFS_REAPURB, &urbPtr);
        } while (ret < 0 && errno == EINTR);
        if (ret < 0 || urbPtr == nullptr) {
            if (error) {
                *error = std::string("USBDEVFS_REAPURB failed: ") + std::strerror(errno);
            }
            return nullptr;
        }
        auto* u = static_cast<struct usbdevfs_urb*>(urbPtr);
        auto* transfer = static_cast<UsbIsoTransfer*>(u->usercontext);
        if (transfer == nullptr) return nullptr;

        transfer->bufferLength = u->buffer_length;
        if (transfer->packets != nullptr) {
            for (int32_t i = 0; i < transfer->packetCount; ++i) {
                transfer->packets[i].actualLength =
                    static_cast<int32_t>(u->iso_frame_desc[i].actual_length);
                transfer->packets[i].status =
                    static_cast<int32_t>(u->iso_frame_desc[i].status);
            }
        }
        // Complete status is reported through packet status codes; synthesize
        // one for the whole URB if the host controller rejected it outright.
        if (transfer->packets != nullptr && transfer->packetCount > 0) {
            if (u->status != 0 && transfer->packets[0].status == 0) {
                transfer->packets[0].status = u->status;
            }
        }
        {
            std::lock_guard<std::mutex> lock(urbMutex_);
            urbs_.erase(transfer);
        }
        return transfer;
    }

    void discardIso(UsbIsoTransfer* transfer) override {
        // Safe to call from the stop path while the output thread is blocked
        // inside reapIso(): REAPURB does not take urbMutex_ while blocking.
        std::lock_guard<std::mutex> lock(urbMutex_);
        auto it = urbs_.find(transfer);
        if (it == urbs_.end() || it->second->storage.empty()) return;
        auto* u = reinterpret_cast<struct usbdevfs_urb*>(it->second->storage.data());
        (void)::ioctl(fd_, USBDEVFS_DISCARDURB, u);
    }

private:
    struct RealUrb {
        std::vector<uint8_t> storage;
    };
    int fd_ = -1;
    std::mutex urbMutex_;
    std::unordered_map<UsbIsoTransfer*, std::unique_ptr<RealUrb>> urbs_;
};

} // namespace

#endif // HIRES_HAVE_USBFS

// ---------------------------------------------------------------------------
// UsbAudioHost
// ---------------------------------------------------------------------------

UsbAudioHost::UsbAudioHost() = default;

UsbAudioHost::~UsbAudioHost() {
    stop();
}

void UsbAudioHost::setTransportForTesting(std::unique_ptr<UsbHostTransport> transport) {
    if (running_.load(std::memory_order_acquire)) return;
    transport_ = std::move(transport);
    transportInjected_ = transport_ != nullptr;
}

bool UsbAudioHost::open(const UsbNativeDsdConfig& config, std::string* error) {
    stopThread();
    // Close the old usbfs fd (which makes the kernel cancel any leftover URBs)
    // before freeing the URB buffers owned by slots_.
    if (!transportInjected_) transport_.reset();
    slots_.clear();
    config_ = config;
    usbSampleRate_ = 0;
    channels_ = 0;
    wordBytes_ = 0;
    packetsPerSecond_ = 0;
    lastError_.clear();

    if (config.channels != 2) {
        if (error) *error = "native DSD output supports stereo (2 channels) only";
        return false;
    }
    if (config.interfaceNumber < 0 || config.endpointAddress <= 0 ||
        (config.endpointAddress & 0x80) != 0) {
        if (error) *error = "invalid USB audio streaming interface or OUT endpoint";
        return false;
    }
    wordBytes_ = dsdWordBytes(config.packing);
    const int32_t bits = dsdBitsPerWord(config.packing);
    if (config.dsdRate <= 0 || bits <= 0 || config.dsdRate % bits != 0) {
        if (error) *error = "DSD rate is not a multiple of the USB word size";
        return false;
    }
    usbSampleRate_ = dsdUsbSampleRate(config.dsdRate, config.packing);
    if (usbSampleRate_ <= 0) {
        if (error) *error = "invalid USB native DSD sample rate";
        return false;
    }
    channels_ = config.channels;
    packing_ = config.packing;
    frameBytes_ = channels_ * wordBytes_;

    bool highSpeed = config.highSpeed;
    if (!transportInjected_) {
#if HIRES_HAVE_USBFS
        if (config.fd < 0) {
            if (error) *error = "invalid USB device file descriptor";
            return false;
        }
        const int dupFd = ::dup(config.fd);
        if (dupFd < 0) {
            if (error) *error = "cannot duplicate USB device file descriptor";
            return false;
        }
        const int speed = queryUsbSpeed(dupFd);
        if (speed == 2) highSpeed = false; // USB_SPEED_FULL
        else if (speed >= 3) highSpeed = true; // HIGH / SUPER
        transport_ = std::make_unique<UsbfsTransport>(dupFd);
#else
        if (error) *error = "usbfs transport is not available on this platform";
        return false;
#endif
    }
    if (!transport_) {
        if (error) *error = "no USB transport available";
        return false;
    }
    packetsPerSecond_ = highSpeed ? 8000 : 1000;

    const int32_t maxFramesPerPacket =
        config.maxPacketSize > 0 ? config.maxPacketSize / frameBytes_ : 0;
    if (config.maxPacketSize > 0 && maxFramesPerPacket <= 0) {
        failOpen(error, "USB endpoint max packet size is smaller than one DSD word");
        return false;
    }
    const int32_t requiredMaxFrames =
        (usbSampleRate_ + packetsPerSecond_ - 1) / packetsPerSecond_;
    if (maxFramesPerPacket > 0 && maxFramesPerPacket < requiredMaxFrames) {
        failOpen(error, "USB endpoint max packet size cannot carry the DSD rate");
        return false;
    }
    if (config_.maxPacketSize <= 0) {
        // No descriptor limit supplied: use the exact worst-case packet size.
        config_.maxPacketSize = requiredMaxFrames * frameBytes_;
    }

    // Select the alternate setting that carries the native-DSD endpoint.
    std::string controlError;
    if (!transport_->setInterface(config.interfaceNumber, config.altSetting,
                                  &controlError)) {
        failOpen(error, controlError.empty() ? "SET_INTERFACE failed" : controlError);
        return false;
    }

    // Program the USB audio sample rate (DSD bit rate / word bits).
    if (config.uacVersion >= 2) {
        if (config.clockSourceId > 0) {
            std::vector<uint8_t> rate;
            putLe32(rate, static_cast<uint32_t>(usbSampleRate_));
            const int32_t controlIface = config.controlInterface >= 0
                ? config.controlInterface : 0;
            const uint16_t index = static_cast<uint16_t>(
                (static_cast<uint16_t>(config.clockSourceId) << 8) |
                static_cast<uint16_t>(controlIface & 0xFF));
            std::string controlError;
            if (!transport_->control(0x21, 0x01, 0x0100, index, rate.data(),
                                     static_cast<uint16_t>(rate.size()), 1000, &controlError)) {
                failOpen(error, "UAC2 clock sample-rate request failed: " + controlError);
                return false;
            }
        }
    } else if (config.uac1SamplingFreqControl) {
        std::vector<uint8_t> rate;
        rate.push_back(static_cast<uint8_t>(usbSampleRate_ & 0xFF));
        rate.push_back(static_cast<uint8_t>((usbSampleRate_ >> 8) & 0xFF));
        rate.push_back(static_cast<uint8_t>((usbSampleRate_ >> 16) & 0xFF));
        std::string controlError;
        if (!transport_->control(0x22, 0x01, 0x0100,
                                 static_cast<uint16_t>(config.endpointAddress),
                                 rate.data(), static_cast<uint16_t>(rate.size()),
                                 1000, &controlError)) {
            failOpen(error, "UAC1 endpoint sample-rate request failed: " + controlError);
            return false;
        }
    }

    frameAccumulator_ = 0;
    return true;
}

void UsbAudioHost::failOpen(std::string* error, const std::string& message) {
    if (error) *error = message;
    setError(message);
    transport_.reset();
    config_ = UsbNativeDsdConfig{};
    usbSampleRate_ = 0;
    channels_ = 0;
    wordBytes_ = 0;
    transportInjected_ = false;
}

bool UsbAudioHost::start(UsbAudioPullSource* source, std::string* error) {
    if (!transport_ || source == nullptr) {
        if (error) *error = "USB host is not open";
        return false;
    }
    if (running_.load(std::memory_order_acquire)) return true;
    source_ = source;
    slots_.clear();
    slots_.reserve(static_cast<size_t>(kUrbCount));
    const int32_t slotCapacity = std::max<int32_t>(config_.maxPacketSize, frameBytes_) *
                                 kPacketsPerUrb;
    for (int32_t i = 0; i < kUrbCount; ++i) {
        auto holder = std::make_unique<Slot>();
        Slot& slot = *holder;
        slot.buffer.assign(static_cast<size_t>(slotCapacity), 0);
        slot.packets.assign(static_cast<size_t>(kPacketsPerUrb), UsbIsoPacketDesc{});
        slot.transfer = UsbIsoTransfer{};
        slot.transfer.endpoint = static_cast<uint8_t>(config_.endpointAddress);
        slot.transfer.buffer = slot.buffer.data();
        slot.transfer.packets = slot.packets.data();
        slot.transfer.packetCount = kPacketsPerUrb;
        slot.transfer.backend = &slot;
        slot.inFlight.store(false, std::memory_order_relaxed);
        slots_.push_back(std::move(holder));
    }

    int32_t submitted = 0;
    for (auto& holder : slots_) {
        Slot& slot = *holder;
        fillSlotLocked(slot);
        std::string submitError;
        if (!transport_->submitIso(&slot.transfer, &submitError)) {
            // Cancel any URBs already in flight with this transport; stop()
            // closes a real usbfs fd (waiting for the kernel to release the
            // URBs) before freeing the buffers owned by slots_.
            for (int32_t i = 0; i < submitted; ++i) {
                slots_[static_cast<size_t>(i)]->inFlight.store(false, std::memory_order_seq_cst);
                transport_->discardIso(&slots_[static_cast<size_t>(i)]->transfer);
            }
            const std::string message =
                submitError.empty() ? "USB isochronous submit failed" : submitError;
            if (error) *error = message;
            setError(message);
            stop();
            return false;
        }
        slot.inFlight.store(true, std::memory_order_seq_cst);
        ++submitted;
        submittedUrbs_.fetch_add(1, std::memory_order_relaxed);
    }

    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    thread_ = std::thread(&UsbAudioHost::threadLoop, this);
    return true;
}

void UsbAudioHost::stopThread() {
    stopRequested_.store(true, std::memory_order_seq_cst);
    if (transport_) {
        for (auto& holder : slots_) {
            if (holder->inFlight.exchange(false, std::memory_order_seq_cst)) {
                transport_->discardIso(&holder->transfer);
            }
        }
    }
    if (thread_.joinable()) thread_.join();
    running_.store(false, std::memory_order_release);
    source_ = nullptr;
    // NOTE: slots_ are intentionally kept alive until the transport is reset
    // by open()/stop(): a closed usbfs fd guarantees the kernel no longer
    // references URB buffers before those buffers are freed.
}

void UsbAudioHost::stop() {
    stopThread();
    transport_.reset();
    slots_.clear();
    transportInjected_ = false;
    config_ = UsbNativeDsdConfig{};
    usbSampleRate_ = 0;
    channels_ = 0;
    wordBytes_ = 0;
    frameBytes_ = 0;
    packetsPerSecond_ = 0;
    frameAccumulator_ = 0;
}

int32_t UsbAudioHost::nextPacketFramesLocked() {
    if (packetsPerSecond_ <= 0) return 0;
    frameAccumulator_ += usbSampleRate_;
    int32_t frames = frameAccumulator_ / packetsPerSecond_;
    frameAccumulator_ %= packetsPerSecond_;
    if (config_.maxPacketSize > 0) {
        const int32_t maxFrames = config_.maxPacketSize / frameBytes_;
        if (frames > maxFrames) frames = maxFrames;
    }
    if (frames < 0) frames = 0;
    return frames;
}

bool UsbAudioHost::fillSlotLocked(Slot& slot) {
    int32_t offset = 0;
    int32_t totalFrames = 0;
    const int32_t capacity = static_cast<int32_t>(slot.buffer.size());
    for (int32_t i = 0; i < kPacketsPerUrb; ++i) {
        int32_t frames = nextPacketFramesLocked();
        int32_t bytes = frames * frameBytes_;
        if (bytes > 0 && offset + bytes > capacity) {
            // Defensive: never describe more bytes than the URB buffer holds.
            frames = 0;
            bytes = 0;
        }
        slot.packetFrames[i] = frames;
        slot.packets[static_cast<size_t>(i)] = UsbIsoPacketDesc{bytes, 0, 0};
        if (bytes > 0) {
            if (source_ != nullptr) {
                source_->pullUsbFrames(slot.buffer.data() + offset, frames);
            } else {
                std::memset(slot.buffer.data() + offset, 0x69, static_cast<size_t>(bytes));
            }
        }
        offset += bytes;
        totalFrames += frames;
    }
    slot.totalFrames = totalFrames;
    slot.transfer.buffer = slot.buffer.data();
    slot.transfer.bufferLength = offset;
    slot.transfer.packetCount = kPacketsPerUrb;
    slot.transfer.packets = slot.packets.data();
    slot.transfer.backend = &slot;
    return true;
}

void UsbAudioHost::threadLoop() {
    while (!stopRequested_.load(std::memory_order_acquire)) {
        std::string reapError;
        UsbIsoTransfer* done = transport_->reapIso(&reapError);
        if (done == nullptr) {
            if (!stopRequested_.load(std::memory_order_acquire)) {
                setError(reapError.empty() ? "USB isochronous reap failed" : reapError);
            }
            break;
        }
        completedUrbs_.fetch_add(1, std::memory_order_relaxed);
        auto* slot = static_cast<Slot*>(done->backend);
        if (slot == nullptr) continue;

        for (int32_t i = 0; i < done->packetCount; ++i) {
            const UsbIsoPacketDesc& pkt = done->packets[i];
            if (pkt.status != 0 || pkt.actualLength != pkt.length) {
                isoErrors_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        slot->inFlight.store(false, std::memory_order_seq_cst);

        if (stopRequested_.load(std::memory_order_seq_cst)) break;

        fillSlotLocked(*slot);
        std::string submitError;
        if (!transport_->submitIso(&slot->transfer, &submitError)) {
            setError(submitError.empty() ? "USB isochronous resubmit failed" : submitError);
            break;
        }
        slot->inFlight.store(true, std::memory_order_seq_cst);
        submittedUrbs_.fetch_add(1, std::memory_order_relaxed);
        if (stopRequested_.load(std::memory_order_seq_cst)) {
            // stopThread() may have checked this slot just before we submitted;
            // cancel it ourselves so REAPURB cannot block forever.
            if (slot->inFlight.exchange(false, std::memory_order_seq_cst)) {
                transport_->discardIso(&slot->transfer);
            }
            break;
        }
    }
    if (transport_) {
        // Cancel any URBs still in flight (e.g. after an ISO error) so no
        // buffers stay referenced by the kernel once the host is released.
        for (auto& holder : slots_) {
            if (holder->inFlight.exchange(false, std::memory_order_seq_cst)) {
                transport_->discardIso(&holder->transfer);
            }
        }
    }
    running_.store(false, std::memory_order_release);
}

void UsbAudioHost::setError(const std::string& error) {
    std::lock_guard<std::mutex> lock(errorMutex_);
    lastError_ = error;
}

std::string UsbAudioHost::lastError() const {
    std::lock_guard<std::mutex> lock(errorMutex_);
    return lastError_;
}

} // namespace hires
