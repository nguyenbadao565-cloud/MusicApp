#include "decoder.h"

#include "alac_decoder.h"
#include "dsd_decoder.h"
#include "flac_decoder.h"
#include "sacd_decoder.h"
#include "sacd_iso.h"
#include "wav_decoder.h"

#include <android/log.h>
#include <cstring>
#include <memory>

namespace hires {

std::unique_ptr<AudioDecoder> openDecoder(int fd, int32_t sacdTrackIndex, std::string* error) {
    FdFile probe;
    if (!probe.openFromFd(fd)) {
        if (error) *error = "cannot open file descriptor";
        return nullptr;
    }

    uint8_t magic[12] = {0};
    const size_t n = std::fread(magic, 1, sizeof(magic), probe.get());
    if (n < 4) {
        probe.close();
        if (error) *error = "file is too small";
        return nullptr;
    }

    std::unique_ptr<AudioDecoder> decoder;
    if (std::memcmp(magic, "RIFF", 4) == 0) {
        decoder = std::make_unique<WavDecoder>();
    } else if (std::memcmp(magic, "fLaC", 4) == 0) {
        decoder = std::make_unique<FlacDecoder>();
    } else if (std::memcmp(magic, "DSD ", 4) == 0 || std::memcmp(magic, "FRM8", 4) == 0) {
        decoder = std::make_unique<DsdDecoder>();
    } else if (n >= 8 && std::memcmp(magic + 4, "ftyp", 4) == 0) {
        decoder = std::make_unique<AlacDecoder>();
    } else if (isSacdIso(probe.get())) {
        // SACD ISO carries its "SACDMTOC" signature at LSN 510, not at byte 0.
        decoder = std::make_unique<SacdIsoDecoder>(sacdTrackIndex);
    }
    probe.close();

    if (!decoder) {
        if (error) *error = "unsupported audio format";
        return nullptr;
    }

    if (!decoder->openFd(fd)) {
        __android_log_print(
            ANDROID_LOG_WARN,
            "HiResDecoder",
            "Failed to open source, magic=%02x %02x %02x %02x %02x %02x %02x %02x",
            magic[0], magic[1], magic[2], magic[3],
            magic[4], magic[5], magic[6], magic[7]
        );
        if (error) {
            auto* sacd = dynamic_cast<SacdIsoDecoder*>(decoder.get());
            *error = sacd != nullptr && !sacd->lastError().empty()
                         ? sacd->lastError()
                         : "unsupported or corrupted file";
        }
        return nullptr;
    }
    return decoder;
}

} // namespace hires
