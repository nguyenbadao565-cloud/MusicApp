#ifndef HIRES_PLAYER_SACD_ISO_H
#define HIRES_PLAYER_SACD_ISO_H

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace hires {

/// Scarlet Book (SACD) constants.
constexpr int32_t kSacdSectorSize = 2048;
constexpr uint32_t kSacdMasterTocLsn = 510;
constexpr uint32_t kSacdMasterTextLsn = 511;
constexpr int32_t kSacdDsdRate = 2822400;      // 64 * 44.1 kHz
constexpr int32_t kSacdFrameRate = 75;         // SACD frames per second
constexpr int64_t kSacdFrameBytes = 9408;      // 2 channels * 4704 bytes (588 samples/75s = 4704 bytes)
constexpr int64_t kSacdFrameBytesPerChannel = kSacdFrameBytes / 2; // 4704 DSD bytes per channel
// DoP 1.0 carries 2 DSD bytes per channel in each 24-bit PCM frame, so one
// SACD frame (1/75 s) becomes 2352 DoP frames at DSD rate / 16 = 176.4 kHz.
constexpr int64_t kSacdDopFramesPerFrame = kSacdFrameBytesPerChannel / 2;
constexpr uint32_t kSacdMaxTrackCount = 255;
constexpr uint32_t kSacdMaxAreaTocSectors = 96;

/// Shortest byte distance from the start of a .iso file to the master TOC.
constexpr int64_t kSacdMasterTocOffset = static_cast<int64_t>(kSacdMasterTocLsn) * kSacdSectorSize;

/// One track of a SACD area (stereo area preferred, see SacdDiscInfo).
struct SacdTrack {
    int32_t index = 0;             // 0-based index inside the selected area
    std::string title;
    std::string performer;
    int64_t durationMs = 0;
    /// Number of DoP frames (24-bit @ dsdRate/16 = 176.4 kHz) in this track.
    int64_t dopFrames = 0;
    uint32_t startLsn = 0;         // first audio sector (LSN) when hasLsn == true
    uint32_t lengthLsn = 0;        // number of audio sectors
    bool hasLsn = false;
};

/// Metadata and layout of an SACD disc image (ISO with 2048-byte sectors).
struct SacdDiscInfo {
    bool valid = false;

    bool hasTwoChannelArea = false;
    bool hasMultichannelArea = false;
    bool multichannelOnly = false;
    int32_t channelCount = 0;      // channels of the selected area (2 for stereo)
    int32_t sampleRate = kSacdDsdRate;

    uint32_t areaTrackStart = 0;
    uint32_t areaTrackEnd = 0;

    int64_t totalFrames = 0;       // DoP frames of the whole selected area

    std::string albumTitle;
    std::string albumArtist;
    std::string albumPublisher;
    std::string albumCopyright;
    std::string discTitle;
    std::string discArtist;
    std::string catalogNumber;
    std::string genre;
    std::string date;              // "YYYY-MM-DD"

    /// Tracks of the selected area (stereo area when present, otherwise the
    /// multichannel area so the UI can still list them).
    std::vector<SacdTrack> tracks;
};

/// Parses the master TOC, master text and area TOC(s) from an SACD ISO file.
/// [file] is repositioned freely. Returns false when the file is not a valid
/// Scarlet Book image.
bool readSacdDiscInfo(FILE* file, int64_t fileSize, SacdDiscInfo* out);

/// True when [file] carries the "SACDMTOC" signature at LSN 510.
bool isSacdIso(FILE* file);

} // namespace hires

#endif // HIRES_PLAYER_SACD_ISO_H
