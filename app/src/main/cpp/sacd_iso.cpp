#include "sacd_iso.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace hires {
namespace {

constexpr size_t kMaxTextLength = 512;

uint16_t be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

bool readAt(FILE* f, int64_t offset, void* dst, size_t n) {
    if (offset < 0) return false;
    if (fseeko(f, static_cast<off_t>(offset), SEEK_SET) != 0) return false;
    return std::fread(dst, 1, n, f) == n;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string latin1ToUtf8(const uint8_t* p, size_t n) {
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = p[i];
        if (c < 0x20) c = ' ';
        appendUtf8(out, c);
    }
    return out;
}

bool isValidUtf8(const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        size_t extra = 0;
        if (c < 0x80) extra = 0;
        else if ((c & 0xE0) == 0xC0) extra = 1;
        else if ((c & 0xF0) == 0xE0) extra = 2;
        else if ((c & 0xF8) == 0xF0) extra = 3;
        else return false;
        if (i + extra >= n) return false; // continuation bytes would be out of range
        for (size_t k = 1; k <= extra; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
        }
        i += extra + 1;
    }
    return true;
}

/// SACD text strings are stored in the character set announced by the TOC
/// (ISO 646 / ISO 8859-1 in practice). Anything that is not valid UTF-8 is
/// treated as ISO 8859-1 so the JNI boundary always receives UTF-8.
std::string sacdBytesToUtf8(const uint8_t* p, size_t n, uint8_t charset) {
    if ((charset == 2 || charset == 7) || !isValidUtf8(p, n)) {
        return latin1ToUtf8(p, n);
    }
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t c = p[i];
        if (c < 0x20 && c != '\t') continue;
        out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string trimText(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\0')) ++start;
    if (start > 0) s.erase(0, start);
    return s;
}

/// Reads a NUL-terminated text field at [base + pos] inside [sector].
std::string textAt(const std::vector<uint8_t>& sector, size_t limit, size_t pos, uint8_t charset) {
    if (pos == 0 || pos >= limit || pos >= sector.size()) return {};
    const size_t available = std::min(limit, sector.size()) - pos;
    const size_t maxLen = std::min(available, kMaxTextLength);
    size_t len = 0;
    while (len < maxLen && sector[pos + len] != 0) ++len;
    if (len == 0) return {};
    return trimText(sacdBytesToUtf8(sector.data() + pos, len, charset));
}

std::string cstrAt(const uint8_t* data, size_t limit, size_t pos, uint8_t charset, size_t* endPos = nullptr) {
    if (pos >= limit) {
        if (endPos) *endPos = limit;
        return {};
    }
    size_t len = 0;
    while (pos + len < limit && data[pos + len] != 0) ++len;
    if (endPos) *endPos = pos + len;
    if (len == 0) return {};
    return trimText(sacdBytesToUtf8(data + pos, len, charset));
}

const char* genreName(uint8_t genre) {
    static const char* const kGenres[] = {
        "", "Not Defined", "Adult Contemporary", "Alternative Rock", "Children's Music",
        "Classical", "Contemporary Christian", "Country", "Dance", "Easy Listening",
        "Erotic", "Folk", "Gospel", "Hip Hop", "Jazz", "Latin", "Musical", "New Age",
        "Opera", "Operetta", "Pop Music", "Rap", "Reggae", "Rock Music",
        "Rhythm and Blues", "Sound Effects", "Sound Track", "Spoken Word",
        "World Music", "Blues"
    };
    if (genre < sizeof(kGenres) / sizeof(kGenres[0])) return kGenres[genre];
    return "";
}

std::string catalogString(const uint8_t* p, size_t n) {
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        if (p[i] == 0) break;
        if (p[i] >= 0x20 && p[i] < 0x7F) s.push_back(static_cast<char>(p[i]));
    }
    return trimText(s);
}

struct AreaData {
    bool ok = false;
    bool stereo = false;
    int32_t channelCount = 0;
    uint32_t trackStart = 0;
    uint32_t trackEnd = 0;
    uint32_t trackCount = 0;
    int64_t totalFrames = 0;
    std::string description;
    std::vector<SacdTrack> tracks;
};

/// A track text block ("SACDTTxt" entry) holds: count, 3 reserved bytes, then
/// repeated [type][0x20][text\0] items.
void parseTrackText(
    const std::vector<uint8_t>& toc,
    size_t base,
    size_t limit,
    uint8_t charset,
    SacdTrack& track
) {
    if (base + 4 > limit) return;
    const uint32_t itemCount = toc[base];
    if (itemCount == 0 || itemCount > 64) return;
    size_t p = base + 4;
    for (uint32_t j = 0; j < itemCount && p + 2 <= limit; ++j) {
        const uint8_t type = toc[p];
        p += 2; // skip the type byte and the unknown 0x20 byte
        size_t end = p;
        std::string value = cstrAt(toc.data(), limit, p, charset, &end);
        if (!value.empty()) {
            if (type == 0x01 && track.title.empty()) track.title = value;
            else if (type == 0x02 && track.performer.empty()) track.performer = value;
        }
        // Move to the next non-zero byte after the (NUL-terminated) string.
        p = end;
        while (p < limit && toc[p] == 0) ++p;
    }
}

bool parseArea(
    FILE* file,
    int64_t fileSize,
    uint32_t tocStartLsn,
    uint32_t tocSizeSectors,
    bool expectStereo,
    AreaData& area
) {
    if (tocStartLsn == 0 || tocSizeSectors == 0) return false;
    tocSizeSectors = std::min(tocSizeSectors, kSacdMaxAreaTocSectors);
    const int64_t byteOffset = static_cast<int64_t>(tocStartLsn) * kSacdSectorSize;
    const size_t bytes = static_cast<size_t>(tocSizeSectors) * kSacdSectorSize;
    if (byteOffset < 0 || byteOffset + static_cast<int64_t>(bytes) > fileSize) return false;

    std::vector<uint8_t> toc(bytes);
    if (!readAt(file, byteOffset, toc.data(), bytes)) return false;

    const bool idTwoCh = std::memcmp(toc.data(), "TWOCHTOC", 8) == 0;
    const bool idMulti = std::memcmp(toc.data(), "MULCHTOC", 8) == 0;
    if (!idTwoCh && !idMulti) return false;

    const uint8_t versionMajor = toc[8];
    if (versionMajor > 1) return false;

    const uint32_t declaredSectors = be16(toc.data() + 10); // area_toc_t::size
    size_t end = bytes;
    if (declaredSectors > 0) {
        end = std::min<size_t>(bytes, static_cast<size_t>(declaredSectors) * kSacdSectorSize);
    }
    if (end < kSacdSectorSize) end = kSacdSectorSize;

    const int32_t channelCount = toc[32];
    const uint8_t extraAndSpeaker = toc[33];
    const uint8_t loudspeakerConfig = static_cast<uint8_t>((extraAndSpeaker >> 3) & 0x1F);
    const uint32_t trackCount = std::min<uint32_t>(toc[69], kSacdMaxTrackCount);
    const uint32_t trackStart = be32(toc.data() + 72);
    const uint32_t trackEnd = be32(toc.data() + 76);
    const uint8_t charset = toc[88 + 2]; // languages[0].character_set

    AreaData result;
    result.channelCount = channelCount;
    result.trackStart = trackStart;
    result.trackEnd = trackEnd;
    result.trackCount = trackCount;
    result.stereo = idTwoCh || (channelCount == 2 && loudspeakerConfig == 0);
    (void)expectStereo;

    // Total play time (if present).
    const uint32_t totalMinutes = toc[64];
    const uint32_t totalSeconds = toc[65];
    const uint32_t totalFrames75 = toc[66];
    const int64_t playFrames75 = static_cast<int64_t>(totalMinutes) * 60 * kSacdFrameRate +
                                 static_cast<int64_t>(totalSeconds) * kSacdFrameRate +
                                 totalFrames75;
    if (playFrames75 > 0) result.totalFrames = playFrames75 * kSacdDopFramesPerFrame;

    // Area description text (relative to the start of the area TOC sector).
    const uint16_t descriptionOffset = be16(toc.data() + 144);
    if (descriptionOffset != 0) {
        const size_t pos = descriptionOffset;
        if (pos < end && pos < toc.size()) {
            const size_t available = std::min(end, toc.size()) - pos;
            size_t len = 0;
            const size_t maxLen = std::min(available, kMaxTextLength);
            while (len < maxLen && toc[pos + len] != 0) ++len;
            if (len > 0) result.description = trimText(sacdBytesToUtf8(toc.data() + pos, len, charset));
        }
    }

    std::vector<SacdTrack> tracks(static_cast<size_t>(trackCount));
    for (uint32_t i = 0; i < trackCount; ++i) tracks[i].index = static_cast<int32_t>(i);

    bool hasTrl1 = false;
    bool hasTrl2 = false;
    bool gotTextSector = false;

    // List sectors following the area TOC: SACDTTxt, SACDTRL1, SACDTRL2, ...
    size_t off = kSacdSectorSize;
    while (off + 8 <= end && off + 8 <= toc.size()) {
        const uint8_t* id = toc.data() + off;
        if (std::memcmp(id, "SACDTTxt", 8) == 0) {
            if (!gotTextSector && off + 8 + static_cast<size_t>(trackCount) * 2 <= toc.size()) {
                const size_t sectorLimit = std::min(toc.size(), off + kSacdSectorSize);
                for (uint32_t i = 0; i < trackCount; ++i) {
                    const uint16_t pos = be16(toc.data() + off + 8 + static_cast<size_t>(i) * 2);
                    if (pos == 0) continue;
                    const size_t base = off + pos;
                    if (base >= sectorLimit) continue;
                    parseTrackText(toc, base, sectorLimit, charset, tracks[i]);
                }
                gotTextSector = true;
            }
            off += kSacdSectorSize;
        } else if (std::memcmp(id, "SACD_IGL", 8) == 0) {
            off += kSacdSectorSize * 2;
        } else if (std::memcmp(id, "SACD_ACC", 8) == 0) {
            off += kSacdSectorSize * 32;
        } else if (std::memcmp(id, "SACDTRL1", 8) == 0) {
            if (off + kSacdSectorSize <= toc.size()) {
                const size_t base = off + 8;
                for (uint32_t i = 0; i < trackCount && i < 255; ++i) {
                    const uint32_t start = be32(toc.data() + base + static_cast<size_t>(i) * 4);
                    const uint32_t length = be32(toc.data() + base + 255 * 4 + static_cast<size_t>(i) * 4);
                    tracks[i].startLsn = start;
                    tracks[i].lengthLsn = length;
                    tracks[i].hasLsn = (length > 0);
                }
                hasTrl1 = true;
            }
            off += kSacdSectorSize;
        } else if (std::memcmp(id, "SACDTRL2", 8) == 0) {
            if (off + kSacdSectorSize <= toc.size()) {
                const size_t base = off + 8;
                for (uint32_t i = 0; i < trackCount && i < 255; ++i) {
                    const uint8_t* dur = toc.data() + base + 255 * 4 + static_cast<size_t>(i) * 4;
                    const int64_t frames75 =
                        (static_cast<int64_t>(dur[0]) * 60 + dur[1]) * kSacdFrameRate + dur[2];
                    tracks[i].dopFrames = frames75 * kSacdDopFramesPerFrame;
                }
                hasTrl2 = true;
            }
            off += kSacdSectorSize;
        } else {
            break;
        }
    }

    // Without a SACDTRL1 list, derive each track's first sector from the
    // cumulative SACDTRL2 start time. Every SACD frame occupies 9408 payload
    // bytes = 147/32 of a 2048-byte sector, so frame N begins in sector
    // trackStart + floor(N * 147 / 32).
    if (!hasTrl1 && hasTrl2 && trackStart > 0 && trackEnd >= trackStart) {
        int64_t cumulativeFrames75 = 0;
        std::vector<uint64_t> starts(static_cast<size_t>(trackCount), 0);
        bool anyDuration = false;
        for (uint32_t i = 0; i < trackCount; ++i) {
            const uint64_t lsn = static_cast<uint64_t>(trackStart) +
                                 static_cast<uint64_t>(cumulativeFrames75) * 147u / 32u;
            starts[i] = lsn;
            cumulativeFrames75 += tracks[i].dopFrames / kSacdDopFramesPerFrame;
            if (tracks[i].dopFrames > 0) anyDuration = true;
        }
        if (anyDuration) {
            const uint64_t areaEndExclusive = static_cast<uint64_t>(trackEnd) + 1;
            for (uint32_t i = 0; i < trackCount; ++i) {
                const uint64_t start = std::max<uint64_t>(starts[i], trackStart);
                uint64_t next = (i + 1 < trackCount) ? starts[i + 1] : areaEndExclusive;
                if (next > areaEndExclusive) next = areaEndExclusive;
                if (next <= start) continue;
                tracks[i].startLsn = static_cast<uint32_t>(start);
                tracks[i].lengthLsn = static_cast<uint32_t>(next - start);
                tracks[i].hasLsn = true;
            }
        }
    }

    if (trackCount == 1 && !tracks[0].hasLsn && trackEnd >= trackStart && trackStart > 0) {
        // Fallback: the whole audio area is one track.
        tracks[0].startLsn = trackStart;
        tracks[0].lengthLsn = trackEnd - trackStart + 1;
        tracks[0].hasLsn = true;
    }

    int64_t sumFrames = 0;
    for (uint32_t i = 0; i < trackCount; ++i) {
        SacdTrack& t = tracks[i];
        if (t.hasLsn) {
            // Clamp the sector range to the audio area.
            uint64_t start = std::max<uint64_t>(t.startLsn, trackStart);
            uint64_t endLsn = static_cast<uint64_t>(t.startLsn) + t.lengthLsn;
            const uint64_t areaEndExclusive = static_cast<uint64_t>(trackEnd) + 1;
            if (endLsn > areaEndExclusive) endLsn = areaEndExclusive;
            if (endLsn <= start) {
                t.hasLsn = false;
            } else {
                t.startLsn = static_cast<uint32_t>(start);
                t.lengthLsn = static_cast<uint32_t>(endLsn - start);
            }
        }
        if (t.dopFrames <= 0 && t.hasLsn) {
            // Estimate from the sector span: one SACD frame (2352 DoP frames,
            // 4704 DSD bytes per channel) occupies 5 sectors (147/32 sectors).
            t.dopFrames = static_cast<int64_t>(t.lengthLsn) * kSacdDopFramesPerFrame / 5;
        }
        t.durationMs = t.dopFrames > 0 ? t.dopFrames * 1000 / (kSacdDsdRate / 16) : 0;
        sumFrames += t.dopFrames;
    }
    if (result.totalFrames <= 0) result.totalFrames = sumFrames;

    result.tracks = std::move(tracks);
    result.ok = true;
    area = std::move(result);
    return true;
}

/// Reads the first "SACDText" sector (LSN 511) and fills album/disc text.
void parseMasterText(
    FILE* file,
    int64_t fileSize,
    uint8_t charset,
    SacdDiscInfo& info
) {
    const int64_t offset = static_cast<int64_t>(kSacdMasterTextLsn) * kSacdSectorSize;
    if (offset + kSacdSectorSize > fileSize) return;
    std::vector<uint8_t> text(kSacdSectorSize);
    if (!readAt(file, offset, text.data(), text.size())) return;
    if (std::memcmp(text.data(), "SACDText", 8) != 0) return;

    auto field = [&](size_t index) -> std::string {
        const uint16_t pos = be16(text.data() + 16 + index * 2);
        return textAt(text, text.size(), pos, charset);
    };
    info.albumTitle = field(0);   // album_title_position
    info.albumArtist = field(1);  // album_artist_position
    info.albumPublisher = field(2);
    info.albumCopyright = field(3);
    info.discTitle = field(8);
    info.discArtist = field(9);
}

} // namespace

bool isSacdIso(FILE* file) {
    if (file == nullptr) return false;
    uint8_t magic[8] = {0};
    if (!readAt(file, kSacdMasterTocOffset, magic, sizeof(magic))) return false;
    return std::memcmp(magic, "SACDMTOC", 8) == 0;
}

bool readSacdDiscInfo(FILE* file, int64_t fileSize, SacdDiscInfo* out) {
    if (file == nullptr || out == nullptr) return false;
    *out = SacdDiscInfo{};
    if (fileSize < kSacdMasterTocOffset + static_cast<int64_t>(kSacdSectorSize)) return false;

    std::vector<uint8_t> master(kSacdSectorSize);
    if (!readAt(file, kSacdMasterTocOffset, master.data(), master.size())) return false;
    if (std::memcmp(master.data(), "SACDMTOC", 8) != 0) return false;
    if (master[8] > 1) return false; // unsupported Scarlet Book major version

    SacdDiscInfo info;
    const uint8_t charset = master[136 + 2]; // locales[0].character_set

    info.catalogNumber = catalogString(master.data() + 24, 16);
    if (info.catalogNumber.empty()) info.catalogNumber = catalogString(master.data() + 88, 16);

    // Genre: first used album genre, otherwise first used disc genre.
    for (int i = 0; i < 4; ++i) {
        const uint8_t genre = master[40 + i * 4 + 3];
        if (genre != 0) {
            info.genre = genreName(genre);
            if (!info.genre.empty()) break;
        }
    }
    if (info.genre.empty()) {
        for (int i = 0; i < 4; ++i) {
            const uint8_t genre = master[104 + i * 4 + 3];
            if (genre != 0) {
                info.genre = genreName(genre);
                if (!info.genre.empty()) break;
            }
        }
    }

    const uint16_t year = be16(master.data() + 120);
    const uint8_t month = master[122];
    const uint8_t day = master[123];
    char dateBuf[32];
    if (year > 0 && month > 0 && day > 0) {
        std::snprintf(dateBuf, sizeof(dateBuf), "%04u-%02u-%02u", year, month, day);
        info.date = dateBuf;
    } else if (year > 0) {
        std::snprintf(dateBuf, sizeof(dateBuf), "%04u", year);
        info.date = dateBuf;
    }

    parseMasterText(file, fileSize, charset, info);

    const uint32_t area1Start = be32(master.data() + 64); // area_1_toc_1_start (2-channel)
    const uint32_t area1Size = be16(master.data() + 84);  // area_1_toc_size
    const uint32_t area2Start = be32(master.data() + 72); // area_2_toc_1_start (multichannel)
    const uint32_t area2Size = be16(master.data() + 86);  // area_2_toc_size

    AreaData twoCh;
    AreaData multi;
    const bool twoChOk = (area1Start != 0 && area1Size != 0) &&
                         parseArea(file, fileSize, area1Start, area1Size, true, twoCh) && twoCh.ok;
    const bool multiOk = (area2Start != 0 && area2Size != 0) &&
                         parseArea(file, fileSize, area2Start, area2Size, false, multi) && multi.ok;

    info.hasTwoChannelArea = twoChOk;
    info.hasMultichannelArea = multiOk;
    if (!twoChOk && !multiOk) return false;

    const AreaData& selected = twoChOk ? twoCh : multi;
    info.multichannelOnly = !twoChOk;
    info.channelCount = selected.channelCount;
    info.sampleRate = kSacdDsdRate;
    info.areaTrackStart = selected.trackStart;
    info.areaTrackEnd = selected.trackEnd;
    info.totalFrames = selected.totalFrames;
    info.tracks = selected.tracks;

    // Track title fallback.
    for (size_t i = 0; i < info.tracks.size(); ++i) {
        if (info.tracks[i].title.empty()) {
            info.tracks[i].title = "Track " + std::to_string(i + 1);
        }
    }

    if (info.albumTitle.empty()) info.albumTitle = info.discTitle;
    if (info.albumTitle.empty()) info.albumTitle = selected.description;
    if (info.albumArtist.empty()) info.albumArtist = info.discArtist;

    info.valid = true;
    *out = std::move(info);
    return true;
}

} // namespace hires
