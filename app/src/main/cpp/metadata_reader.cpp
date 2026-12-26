#include "metadata_reader.h"

#include "decoder.h"
#include "sacd_iso.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace hires {
namespace {

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

constexpr int64_t kMaxTagBytes = 32ll * 1024 * 1024;
constexpr size_t kMaxPictureBytes = 32u * 1024 * 1024;
constexpr int64_t kMaxMoovBytes = 128ll * 1024 * 1024;

uint16_t le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t le64(const uint8_t* p) {
    return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}

uint16_t be16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint64_t be64(const uint8_t* p) {
    return (static_cast<uint64_t>(be32(p)) << 32) | static_cast<uint64_t>(be32(p + 4));
}

uint32_t syncSafe32(const uint8_t* p) {
    return ((static_cast<uint32_t>(p[0] & 0x7F)) << 21) |
           ((static_cast<uint32_t>(p[1] & 0x7F)) << 14) |
           ((static_cast<uint32_t>(p[2] & 0x7F)) << 7) |
           static_cast<uint32_t>(p[3] & 0x7F);
}

bool readExact(FILE* f, void* dst, size_t n) {
    return n == 0 || std::fread(dst, 1, n, f) == n;
}

bool readAt(FILE* f, int64_t offset, void* dst, size_t n) {
    if (offset < 0) return false;
    if (fseeko(f, static_cast<off_t>(offset), SEEK_SET) != 0) return false;
    return readExact(f, dst, n);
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
    for (size_t i = 0; i < n; ++i) appendUtf8(out, p[i]);
    return out;
}

std::string trimNullsAndSpace(std::string s) {
    while (!s.empty() && (s.back() == '\0' || s.back() == ' ' || s.back() == '\r' || s.back() == '\n')) {
        s.pop_back();
    }
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\r' || s[start] == '\n')) ++start;
    if (start > 0) s.erase(0, start);
    return s;
}

/// Decodes one ID3 text payload (first byte = encoding) into one or more
/// strings, splitting on NUL terminators. Empty segments are dropped.
std::vector<std::string> decodeId3Strings(uint8_t enc, const uint8_t* p, size_t n) {
    std::vector<std::string> out;
    if (n == 0) return out;

    if (enc == 0 || enc == 3) {
        size_t i = 0;
        while (i < n) {
            size_t start = i;
            while (i < n && p[i] != 0) ++i;
            if (i > start) {
                std::string s = (enc == 0) ? latin1ToUtf8(p + start, i - start)
                                           : std::string(reinterpret_cast<const char*>(p + start), i - start);
                s = trimNullsAndSpace(s);
                if (!s.empty()) out.push_back(std::move(s));
            }
            if (i < n) ++i;
        }
        return out;
    }

    // UTF-16 (enc 1 = with BOM, enc 2 = big-endian without BOM).
    bool be = (enc == 2);
    size_t i = 0;
    while (i + 2 <= n) {
        std::string cur;
        // Byte-order mark at the start of each string (enc 1 only).
        if (enc == 1) {
            if (p[i] == 0xFF && p[i + 1] == 0xFE) {
                be = false;
                i += 2;
            } else if (p[i] == 0xFE && p[i + 1] == 0xFF) {
                be = true;
                i += 2;
            }
        }
        while (i + 2 <= n) {
            const uint16_t u = be ? static_cast<uint16_t>((p[i] << 8) | p[i + 1])
                                  : static_cast<uint16_t>(p[i] | (p[i + 1] << 8));
            i += 2;
            if (u == 0) break;
            if (u >= 0xD800 && u <= 0xDBFF && i + 2 <= n) {
                const uint16_t v = be ? static_cast<uint16_t>((p[i] << 8) | p[i + 1])
                                      : static_cast<uint16_t>(p[i] | (p[i + 1] << 8));
                if (v >= 0xDC00 && v <= 0xDFFF) {
                    i += 2;
                    const uint32_t cp = 0x10000u +
                                        ((static_cast<uint32_t>(u) - 0xD800u) << 10) +
                                        (static_cast<uint32_t>(v) - 0xDC00u);
                    appendUtf8(cur, cp);
                    continue;
                }
            }
            appendUtf8(cur, u);
        }
        cur = trimNullsAndSpace(cur);
        if (!cur.empty()) out.push_back(std::move(cur));
    }
    return out;
}

size_t skipEncodedTerminated(uint8_t enc, const uint8_t* p, size_t n, size_t pos) {
    if (pos >= n) return n;
    if (enc == 0 || enc == 3) {
        while (pos < n && p[pos] != 0) ++pos;
        return pos < n ? pos + 1 : n;
    }
    while (pos + 2 <= n) {
        if (p[pos] == 0 && p[pos + 1] == 0) return pos + 2;
        pos += 2;
    }
    return n;
}

std::string decodeSingleText(uint8_t enc, const uint8_t* p, size_t n) {
    const std::vector<std::string> parts = decodeId3Strings(enc, p, n);
    std::string out;
    for (const std::string& s : parts) {
        if (!out.empty()) out += " / ";
        out += s;
    }
    return out;
}

// ---------------------------------------------------------------------------
// ID3v2 (WAV id3 chunk, DSF metadata pointer, DFF ID3 chunk, FLAC prefix)
// ---------------------------------------------------------------------------

void assignTextTag(Metadata& meta, const std::string& id, const std::string& value) {
    if (value.empty()) return;
    if (id == "TIT2" || id == "TT2") meta.title = value;
    else if (id == "TPE1" || id == "TP1") meta.artist = value;
    else if (id == "TALB" || id == "TAL") meta.album = value;
    else if (id == "TPE2" || id == "TP2") meta.albumArtist = value;
    else if (id == "TCOM" || id == "TCM") meta.composer = value;
    else if (id == "TCON" || id == "TCO") meta.genre = value;
    else if (id == "TDRC" || id == "TYER" || id == "TYE") {
        if (meta.date.empty()) meta.date = value;
    } else if (id == "TRCK" || id == "TRK") meta.trackNumber = value;
    else if (id == "TPOS" || id == "TPA") meta.discNumber = value;
    else if (id == "TSRC" || id == "TRC") meta.isrc = value;
    else if (id == "TPUB" || id == "TPB") meta.publisher = value;
    else if (id == "TCOP" || id == "TCR") meta.copyright = value;
}

void parseId3Picture(uint8_t enc, const uint8_t* data, size_t n, bool v22, Metadata& meta) {
    if (n < 4) return;
    size_t pos = 1;
    std::string mime;
    if (v22) {
        if (pos + 3 > n) return;
        const std::string fmt(reinterpret_cast<const char*>(data + pos), 3);
        pos += 3;
        if (fmt == "JPG") mime = "image/jpeg";
        else if (fmt == "PNG") mime = "image/png";
        else mime = "image/" + fmt;
    } else {
        size_t start = pos;
        while (pos < n && data[pos] != 0) ++pos;
        mime.assign(reinterpret_cast<const char*>(data + start), pos - start);
        if (pos < n) ++pos;
    }
    if (pos >= n) return;
    const uint8_t picType = data[pos++];
    const size_t descStart = pos;
    pos = skipEncodedTerminated(enc, data, n, pos);
    std::string desc;
    if (pos > descStart && pos <= n) {
        size_t descEnd = pos;
        if (enc == 0 || enc == 3) {
            descEnd = pos > 0 ? pos - 1 : 0;
        } else {
            descEnd = pos >= 2 ? pos - 2 : 0;
        }
        if (descEnd > descStart) desc = decodeSingleText(enc, data + descStart, descEnd - descStart);
    }
    if (pos >= n) return;
    const size_t dataLen = n - pos;
    if (dataLen == 0 || dataLen > kMaxPictureBytes) return;
    PictureInfo pic;
    pic.type = picType;
    if (mime.empty()) {
        if (data[pos] == 0xFF && dataLen >= 2 && data[pos + 1] == 0xD8) mime = "image/jpeg";
        else if (data[pos] == 0x89 && dataLen >= 4 && data[pos + 1] == 'P' && data[pos + 2] == 'N'
                 && data[pos + 3] == 'G') mime = "image/png";
        else mime = "image/jpeg";
    }
    pic.mime = mime;
    pic.description = desc;
    pic.data.assign(data + pos, data + pos + dataLen);
    // Front cover (3) first; keep other pictures too but limit to 6.
    if (pic.type == 3) {
        meta.pictures.insert(meta.pictures.begin(), std::move(pic));
    } else if (meta.pictures.size() < 6) {
        meta.pictures.push_back(std::move(pic));
    }
}

void parseId3v2(const uint8_t* tag, size_t size, Metadata& meta) {
    if (size < 10 || std::memcmp(tag, "ID3", 3) != 0) return;
    const uint8_t ver = tag[3];
    const uint8_t flags = tag[5];
    if (ver < 2 || ver > 4) return;
    uint32_t declared = syncSafe32(tag + 6);
    size_t total = 10 + static_cast<size_t>(declared);
    if (total > size) total = size;
    if (total > static_cast<size_t>(kMaxTagBytes)) return;

    // Undo tag-level unsynchronisation if set.
    std::vector<uint8_t> buffer;
    const uint8_t* body = tag + 10;
    size_t bodySize = total - 10;
    if (flags & 0x80) {
        buffer.reserve(bodySize);
        for (size_t i = 0; i < bodySize; ++i) {
            buffer.push_back(body[i]);
            if (body[i] == 0xFF && i + 1 < bodySize && body[i + 1] == 0x00) ++i;
        }
        body = buffer.data();
        bodySize = buffer.size();
    }

    size_t pos = 0;
    if (flags & 0x40) { // extended header
        if (ver == 4) {
            if (bodySize < 4) return;
            size_t extSize = syncSafe32(body);
            if (extSize < 4 || extSize > bodySize) return;
            pos = extSize;
        } else {
            if (bodySize < 4) return;
            size_t extSize = be32(body);
            if (extSize > bodySize) return;
            pos = extSize + 4;
        }
    }

    const bool v22 = (ver == 2);
    while (pos < bodySize) {
        std::string id;
        size_t frameLen = 0;
        size_t headerLen = 0;
        if (v22) {
            if (pos + 6 > bodySize) break;
            if (body[pos] == 0) break;
            id.assign(reinterpret_cast<const char*>(body + pos), 3);
            frameLen = (static_cast<size_t>(body[pos + 3]) << 16) |
                       (static_cast<size_t>(body[pos + 4]) << 8) | body[pos + 5];
            headerLen = 6;
        } else {
            if (pos + 10 > bodySize) break;
            if (body[pos] == 0) break;
            id.assign(reinterpret_cast<const char*>(body + pos), 4);
            frameLen = (ver == 4) ? syncSafe32(body + pos + 4) : be32(body + pos + 4);
            headerLen = 10;
        }
        pos += headerLen;
        if (frameLen == 0 || pos + frameLen > bodySize) break;
        const uint8_t* data = body + pos;
        pos += frameLen;

        if (id == "APIC" || id == "PIC") {
            if (frameLen >= 4) parseId3Picture(data[0], data, frameLen, id == "PIC", meta);
        } else if (id == "COMM" || id == "COM") {
            if (frameLen >= 5) {
                const uint8_t enc = data[0];
                // language[3] then short description, then the comment text.
                const size_t textPos = skipEncodedTerminated(enc, data, frameLen, 4);
                if (textPos < frameLen) {
                    const std::string value = decodeSingleText(enc, data + textPos, frameLen - textPos);
                    if (!value.empty()) meta.comment = value;
                }
            }
        } else if (!id.empty() && id[0] == 'T') {
            if (frameLen >= 1) {
                const std::string value = decodeSingleText(data[0], data + 1, frameLen - 1);
                assignTextTag(meta, id, value);
            }
        }
    }
}

void readId3At(FILE* f, int64_t offset, int64_t fileSize, Metadata& meta) {
    if (offset < 0 || offset + 10 > fileSize) return;
    uint8_t header[10];
    if (!readAt(f, offset, header, sizeof(header))) return;
    if (std::memcmp(header, "ID3", 3) != 0) return;
    const int64_t declared = syncSafe32(header + 6);
    const int64_t total = std::min<int64_t>(10 + declared, fileSize - offset);
    if (total <= 10 || total > kMaxTagBytes) return;
    std::vector<uint8_t> tag(static_cast<size_t>(total));
    if (!readAt(f, offset, tag.data(), tag.size())) return;
    parseId3v2(tag.data(), tag.size(), meta);
}

// ---------------------------------------------------------------------------
// WAV: RIFF chunks (fmt, data, LIST/INFO, id3)
// ---------------------------------------------------------------------------

void parseRiffInfo(const uint8_t* data, size_t n, Metadata& meta) {
    size_t pos = 0;
    while (pos + 8 <= n) {
        std::string id(reinterpret_cast<const char*>(data + pos), 4);
        const uint32_t size = le32(data + pos + 4);
        pos += 8;
        if (pos > n) break;
        const size_t len = std::min<size_t>(size, n - pos);
        std::string value = trimNullsAndSpace(latin1ToUtf8(data + pos, len));
        if (!value.empty()) {
            if (id == "INAM") meta.title = value;
            else if (id == "IART") meta.artist = value;
            else if (id == "IPRD") meta.album = value;
            else if (id == "IGNR") meta.genre = value;
            else if (id == "ICRD") meta.date = value;
            else if (id == "ICMT") meta.comment = value;
            else if (id == "ITRK" || id == "IPRT") meta.trackNumber = value;
            else if (id == "ICOP") meta.copyright = value;
        }
        pos += size + (size & 1u);
    }
}

bool parseWav(FILE* f, int64_t fileSize, Metadata& meta) {
    meta.container = "WAV";
    int64_t cursor = 12;
    bool haveFmt = false;
    uint16_t formatTag = 0;
    uint16_t blockAlign = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
    uint32_t rate = 0;
    int64_t dataSize = 0;

    while (cursor + 8 <= fileSize) {
        uint8_t hdr[8];
        if (!readAt(f, cursor, hdr, sizeof(hdr))) break;
        const uint32_t chunkSize = le32(hdr + 4);
        const int64_t payload = cursor + 8;
        if (memcmp(hdr, "fmt ", 4) == 0) {
            uint8_t fmt[40] = {0};
            const size_t want = std::min<size_t>(chunkSize, sizeof(fmt));
            if (want >= 16 && payload + static_cast<int64_t>(want) <= fileSize &&
                readAt(f, payload, fmt, want)) {
                formatTag = le16(fmt);
                channels = le16(fmt + 2);
                rate = le32(fmt + 4);
                blockAlign = le16(fmt + 12);
                bits = le16(fmt + 14);
                if (formatTag == 0xFFFE && want >= 40) formatTag = le16(fmt + 24);
                haveFmt = true;
            }
        } else if (memcmp(hdr, "data", 4) == 0) {
            dataSize = chunkSize;
            if (dataSize == 0 || chunkSize == 0xFFFFFFFFu) {
                dataSize = fileSize > payload ? fileSize - payload : 0;
            }
        } else if (memcmp(hdr, "LIST", 4) == 0) {
            const size_t cap = static_cast<size_t>(std::min<uint32_t>(chunkSize, 8u * 1024u * 1024u));
            if (payload + static_cast<int64_t>(cap) <= fileSize && cap >= 4) {
                std::vector<uint8_t> list(cap);
                if (readAt(f, payload, list.data(), cap)) {
                    if (std::memcmp(list.data(), "INFO", 4) == 0) {
                        parseRiffInfo(list.data() + 4, list.size() - 4, meta);
                    }
                }
            }
        } else if (memcmp(hdr, "id3 ", 4) == 0 || memcmp(hdr, "ID3 ", 4) == 0) {
            readId3At(f, payload, std::min<int64_t>(fileSize, payload + chunkSize), meta);
        }
        const int64_t next = payload + static_cast<int64_t>(chunkSize) + static_cast<int64_t>(chunkSize & 1u);
        if (next <= cursor) break;
        cursor = next;
    }

    if (haveFmt) {
        meta.channels = channels;
        meta.sampleRate = static_cast<int32_t>(rate);
        meta.bitDepth = (formatTag == 3) ? 32 : bits;
        (void)blockAlign;
        if (blockAlign == 0 && channels > 0 && bits >= 8) blockAlign = static_cast<uint16_t>(channels * (bits / 8));
        if (rate > 0 && blockAlign > 0 && dataSize > 0) {
            const int64_t frames = dataSize / blockAlign;
            meta.durationMs = frames * 1000 / rate;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// FLAC: STREAMINFO, VORBIS_COMMENT, PICTURE
// ---------------------------------------------------------------------------

void parseVorbisComment(const uint8_t* data, size_t n, Metadata& meta) {
    if (n < 8) return;
    size_t pos = 0;
    const uint32_t vendorLen = le32(data + pos);
    pos += 4;
    if (pos + vendorLen > n) return;
    pos += vendorLen;
    if (pos + 4 > n) return;
    uint32_t count = le32(data + pos);
    pos += 4;
    if (count > 4096) count = 4096;

    for (uint32_t i = 0; i < count && pos + 4 <= n; ++i) {
        const uint32_t len = le32(data + pos);
        pos += 4;
        if (pos + len > n) break;
        std::string entry(reinterpret_cast<const char*>(data + pos), len);
        pos += len;
        const size_t eq = entry.find('=');
        if (eq == std::string::npos) continue;
        std::string key = entry.substr(0, eq);
        for (char& c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        const std::string value = trimNullsAndSpace(entry.substr(eq + 1));
        if (value.empty()) continue;
        if (key == "TITLE") meta.title = value;
        else if (key == "ARTIST") meta.artist = value;
        else if (key == "ALBUM") meta.album = value;
        else if (key == "ALBUMARTIST" || key == "ALBUM ARTIST") meta.albumArtist = value;
        else if (key == "COMPOSER") meta.composer = value;
        else if (key == "GENRE") meta.genre = value;
        else if (key == "DATE" || key == "YEAR") { if (meta.date.empty()) meta.date = value; }
        else if (key == "TRACKNUMBER") meta.trackNumber = value;
        else if (key == "DISCNUMBER") meta.discNumber = value;
        else if (key == "COMMENT" || key == "DESCRIPTION") { if (meta.comment.empty()) meta.comment = value; }
        else if (key == "ISRC") meta.isrc = value;
        else if (key == "PUBLISHER" || key == "ORGANIZATION" || key == "LABEL") meta.publisher = value;
        else if (key == "COPYRIGHT") meta.copyright = value;
    }
}

bool parseFlacPicture(const uint8_t* data, size_t n, Metadata& meta) {
    if (n < 32) return false;
    size_t pos = 0;
    const uint32_t picType = be32(data + pos);
    pos += 4;
    const uint32_t mimeLen = be32(data + pos);
    pos += 4;
    if (pos + mimeLen > n) return false;
    std::string mime(reinterpret_cast<const char*>(data + pos), mimeLen);
    pos += mimeLen;
    const uint32_t descLen = be32(data + pos);
    pos += 4;
    if (pos + descLen > n) return false;
    std::string desc(reinterpret_cast<const char*>(data + pos), descLen);
    pos += descLen;
    if (pos + 20 > n) return false;
    pos += 16; // width, height, depth, colours
    const uint32_t dataLen = be32(data + pos);
    pos += 4;
    if (dataLen == 0 || dataLen > kMaxPictureBytes || pos + dataLen > n) return false;

    PictureInfo pic;
    pic.type = static_cast<uint8_t>(picType);
    pic.mime = mime.empty() ? "image/jpeg" : mime;
    pic.description = desc;
    pic.data.assign(data + pos, data + pos + dataLen);
    if (pic.type == 3) meta.pictures.insert(meta.pictures.begin(), std::move(pic));
    else if (meta.pictures.size() < 6) meta.pictures.push_back(std::move(pic));
    return true;
}

bool parseFlac(FILE* f, int64_t fileSize, Metadata& meta) {
    meta.container = "FLAC";
    int64_t cursor = 0;
    uint8_t magic[4];
    if (!readAt(f, 0, magic, 4)) return false;

    // Optional ID3v2 prefix before "fLaC".
    if (std::memcmp(magic, "ID3", 3) == 0) {
        uint8_t hdr[10];
        if (!readAt(f, 0, hdr, sizeof(hdr))) return false;
        const int64_t tagSize = 10 + static_cast<int64_t>(syncSafe32(hdr + 6));
        readId3At(f, 0, fileSize, meta);
        cursor = tagSize;
        if (cursor + 4 > fileSize || !readAt(f, cursor, magic, 4) || std::memcmp(magic, "fLaC", 4) != 0) {
            // Tag-only result is still useful.
            return true;
        }
    }
    if (std::memcmp(magic, "fLaC", 4) != 0) return false;
    cursor += 4;

    while (cursor + 4 <= fileSize) {
        uint8_t hdr[4];
        if (!readAt(f, cursor, hdr, sizeof(hdr))) break;
        const bool last = (hdr[0] & 0x80) != 0;
        const uint8_t type = hdr[0] & 0x7F;
        const uint32_t len = (static_cast<uint32_t>(hdr[1]) << 16) |
                             (static_cast<uint32_t>(hdr[2]) << 8) | hdr[3];
        const int64_t payload = cursor + 4;
        if (payload + static_cast<int64_t>(len) > fileSize) break;
        if (len <= 16u * 1024u * 1024u) {
            if (type == 0 && len >= 34) {
                uint8_t si[34];
                if (readAt(f, payload, si, sizeof(si))) {
                    const uint64_t packed = be64(si + 10);
                    const int32_t rate = static_cast<int32_t>(packed >> 44);
                    const int32_t channels = static_cast<int32_t>(((packed >> 41) & 0x7u) + 1);
                    const int32_t bps = static_cast<int32_t>(((packed >> 36) & 0x1Fu) + 1);
                    const int64_t totalSamples = static_cast<int64_t>(packed & 0xFFFFFFFFFull);
                    if (rate > 0) {
                        meta.sampleRate = rate;
                        meta.channels = channels;
                        meta.bitDepth = bps;
                        if (totalSamples > 0) meta.durationMs = totalSamples * 1000 / rate;
                    }
                }
            } else if (type == 4 && len > 0) {
                std::vector<uint8_t> block(len);
                if (readAt(f, payload, block.data(), block.size())) {
                    parseVorbisComment(block.data(), block.size(), meta);
                }
            } else if (type == 6 && len > 0) {
                std::vector<uint8_t> block(len);
                if (readAt(f, payload, block.data(), block.size())) {
                    parseFlacPicture(block.data(), block.size(), meta);
                }
            }
        }
        cursor = payload + static_cast<int64_t>(len);
        if (last) break;
    }
    return true;
}

// ---------------------------------------------------------------------------
// MP4 / M4A (ALAC): moov/udta/meta/ilst tags + covr, mdhd/stsd technical info
// ---------------------------------------------------------------------------

struct MemBox {
    uint32_t type = 0;
    const uint8_t* payload = nullptr;
    size_t size = 0;
};

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

constexpr uint32_t fourcc1(uint8_t a, char b, char c, char d) {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

bool nextMemBox(const uint8_t*& cursor, const uint8_t* end, MemBox& out) {
    if (end - cursor < 8) return false;
    uint64_t boxSize = be32(cursor);
    const uint32_t boxType = be32(cursor + 4);
    size_t header = 8;
    if (boxSize == 1) {
        if (end - cursor < 16) return false;
        boxSize = be64(cursor + 8);
        header = 16;
    } else if (boxSize == 0) {
        boxSize = static_cast<uint64_t>(end - cursor);
    }
    if (boxSize < header || boxSize > static_cast<uint64_t>(end - cursor)) return false;
    out.type = boxType;
    out.payload = cursor + header;
    out.size = static_cast<size_t>(boxSize - header);
    cursor += static_cast<size_t>(boxSize);
    return true;
}

bool findMemBox(const uint8_t* data, size_t size, uint32_t wanted, MemBox& out) {
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    MemBox box;
    while (nextMemBox(cursor, end, box)) {
        if (box.type == wanted) {
            out = box;
            return true;
        }
    }
    return false;
}

const char* const kId3Genres[] = {
    "Blues", "Classic Rock", "Country", "Dance", "Disco", "Funk", "Grunge", "Hip-Hop",
    "Jazz", "Metal", "New Age", "Oldies", "Other", "Pop", "Rhythm & Blues", "Rap", "Reggae",
    "Rock", "Techno", "Industrial", "Alternative", "Ska", "Death Metal", "Pranks", "Soundtrack",
    "Euro-Techno", "Ambient", "Trip-Hop", "Vocal", "Jazz & Funk", "Fusion", "Trance",
    "Classical", "Instrumental", "Acid", "House", "Game", "Sound Clip", "Gospel", "Noise",
    "Alt. Rock", "Bass", "Soul", "Punk", "Space", "Meditative", "Instrumental Pop",
    "Instrumental Rock", "Ethnic", "Gothic", "Darkwave", "Techno-Industrial", "Electronic",
    "Pop-Folk", "Eurodance", "Dream", "Southern Rock", "Comedy", "Cult", "Gangsta", "Top 40",
    "Christian Rap", "Pop/Funk", "Jungle", "Native American", "Cabaret", "New Wave",
    "Psychedelic", "Rave", "Showtunes", "Trailer", "Lo-Fi", "Tribal", "Acid Punk", "Acid Jazz",
    "Polka", "Retro", "Musical", "Rock & Roll", "Hard Rock"
};

std::string mp4TextValue(const uint8_t* data, size_t n) {
    while (n > 0 && (data[n - 1] == 0 || data[n - 1] == ' ')) --n;
    return std::string(reinterpret_cast<const char*>(data), n);
}

void parseIlst(const uint8_t* data, size_t size, Metadata& meta) {
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    MemBox item;
    while (nextMemBox(cursor, end, item)) {
        MemBox dataBox;
        if (!findMemBox(item.payload, item.size, fourcc('d', 'a', 't', 'a'), dataBox)) continue;
        if (dataBox.size < 8) continue;
        const uint32_t dataType = be32(dataBox.payload);
        const uint8_t* val = dataBox.payload + 8;
        const size_t vn = dataBox.size - 8;
        if (vn == 0) continue;

        if (item.type == fourcc1(0xA9, 'n', 'a', 'm')) meta.title = mp4TextValue(val, vn);
        else if (item.type == fourcc1(0xA9, 'A', 'R', 'T')) meta.artist = mp4TextValue(val, vn);
        else if (item.type == fourcc1(0xA9, 'a', 'l', 'b')) meta.album = mp4TextValue(val, vn);
        else if (item.type == fourcc('a', 'A', 'R', 'T')) meta.albumArtist = mp4TextValue(val, vn);
        else if (item.type == fourcc1(0xA9, 'w', 'r', 't')) meta.composer = mp4TextValue(val, vn);
        else if (item.type == fourcc1(0xA9, 'g', 'e', 'n')) meta.genre = mp4TextValue(val, vn);
        else if (item.type == fourcc1(0xA9, 'd', 'a', 'y')) meta.date = mp4TextValue(val, vn);
        else if (item.type == fourcc1(0xA9, 'c', 'm', 't')) meta.comment = mp4TextValue(val, vn);
        else if (item.type == fourcc('c', 'p', 'r', 't')) meta.copyright = mp4TextValue(val, vn);
        else if (item.type == fourcc('g', 'n', 'r', 'e') && vn >= 2) {
            const uint16_t index = be16(val);
            if (index >= 1 && index - 1 < sizeof(kId3Genres) / sizeof(kId3Genres[0])) {
                meta.genre = kId3Genres[index - 1];
            }
        } else if (item.type == fourcc('t', 'r', 'k', 'n') && vn >= 4) {
            const uint16_t number = be16(val + 2);
            const uint16_t total = vn >= 6 ? be16(val + 4) : 0;
            if (number > 0) {
                meta.trackNumber = total > 0 ? std::to_string(number) + "/" + std::to_string(total)
                                             : std::to_string(number);
            }
        } else if (item.type == fourcc('d', 'i', 's', 'k') && vn >= 4) {
            const uint16_t number = be16(val + 2);
            const uint16_t total = vn >= 6 ? be16(val + 4) : 0;
            if (number > 0) {
                meta.discNumber = total > 0 ? std::to_string(number) + "/" + std::to_string(total)
                                            : std::to_string(number);
            }
        } else if (item.type == fourcc('c', 'o', 'v', 'r')) {
            if (vn > kMaxPictureBytes) continue;
            PictureInfo pic;
            pic.type = 3;
            if (dataType == 13 || (val[0] == 0xFF && vn >= 2 && val[1] == 0xD8)) pic.mime = "image/jpeg";
            else if (dataType == 14 || (val[0] == 0x89 && vn >= 4 && val[1] == 'P' && val[2] == 'N' &&
                                        val[3] == 'G')) pic.mime = "image/png";
            else pic.mime = "image/jpeg";
            pic.data.assign(val, val + vn);
            if (meta.pictures.size() < 6) meta.pictures.push_back(std::move(pic));
        }
    }
}

/// Finds the ALAC magic-cookie box among the children of an audio sample
/// entry, descending into a QuickTime 'wave' box when present.
bool findAlacConfig(const uint8_t* data, size_t size, MemBox& out, int depth = 0) {
    if (depth > 2) return false;
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    MemBox box;
    while (nextMemBox(cursor, end, box)) {
        if (box.type == fourcc('a', 'l', 'a', 'c') && box.size >= 28) {
            out = box;
            return true;
        }
        if (box.type == fourcc('w', 'a', 'v', 'e') &&
            findAlacConfig(box.payload, box.size, out, depth + 1)) {
            return true;
        }
    }
    return false;
}

void parseStsd(const uint8_t* data, size_t size, Metadata& meta, bool& foundAudio) {
    if (size < 8) return;
    size_t pos = 8; // version/flags + entry count
    while (pos + 36 <= size) {
        const uint32_t entrySize = be32(data + pos);
        const uint32_t entryType = be32(data + pos + 4);
        if (entrySize < 36 || pos + entrySize > size) break;
        const uint8_t* entry = data + pos + 8;
        const size_t entryPayload = entrySize - 8;
        if (entryType == fourcc('a', 'l', 'a', 'c') || entryType == fourcc('m', 'p', '4', 'a')) {
            if (entryPayload >= 28) {
                meta.channels = be16(entry + 16);
                meta.bitDepth = be16(entry + 18);
                meta.sampleRate = static_cast<int32_t>(be32(entry + 24) >> 16);
            }
            MemBox cfgBox;
            bool isAlac = (entryType == fourcc('a', 'l', 'a', 'c'));
            if (entryPayload > 28 && findAlacConfig(entry + 28, entryPayload - 28, cfgBox)) {
                const uint8_t* cfg = cfgBox.payload + 4; // skip version/flags
                isAlac = true;
                const int32_t bd = cfg[5];
                const int32_t ch = cfg[9];
                const int32_t rate = static_cast<int32_t>(be32(cfg + 20));
                if (bd > 0) meta.bitDepth = bd;
                if (ch > 0) meta.channels = ch;
                if (rate > 0) meta.sampleRate = rate;
            }
            if (isAlac) {
                foundAudio = true;
                return;
            }
        }
        pos += entrySize;
    }
}

void parseTrak(const uint8_t* data, size_t size, Metadata& meta, bool& foundAudio) {
    MemBox mdia, mdhd, minf, stbl, stsd;
    if (!findMemBox(data, size, fourcc('m', 'd', 'i', 'a'), mdia)) return;
    if (!findMemBox(mdia.payload, mdia.size, fourcc('m', 'd', 'h', 'd'), mdhd)) return;
    int64_t timescale = 0;
    int64_t duration = 0;
    if (mdhd.size >= 20) {
        const uint8_t version = mdhd.payload[0];
        if (version == 1 && mdhd.size >= 32) {
            timescale = be32(mdhd.payload + 20);
            duration = static_cast<int64_t>(be64(mdhd.payload + 24));
        } else {
            timescale = be32(mdhd.payload + 12);
            duration = be32(mdhd.payload + 16);
        }
    }
    if (!findMemBox(mdia.payload, mdia.size, fourcc('m', 'i', 'n', 'f'), minf)) return;
    if (!findMemBox(minf.payload, minf.size, fourcc('s', 't', 'b', 'l'), stbl)) return;
    if (!findMemBox(stbl.payload, stbl.size, fourcc('s', 't', 's', 'd'), stsd)) return;

    bool isAlac = false;
    parseStsd(stsd.payload, stsd.size, meta, isAlac);
    if (isAlac) foundAudio = true;
    if (timescale > 0 && duration > 0) {
        // Only trust duration from a track that actually carries ALAC audio.
        if (isAlac) meta.durationMs = duration * 1000 / timescale;
    }
}

bool parseMp4(FILE* f, int64_t fileSize, Metadata& meta) {
    meta.container = "ALAC";
    int64_t cursor = 0;
    std::vector<uint8_t> moov;
    while (cursor + 8 <= fileSize) {
        uint8_t hdr[16];
        if (!readAt(f, cursor, hdr, 8)) break;
        uint64_t boxSize = be32(hdr);
        const uint32_t boxType = be32(hdr + 4);
        size_t headerSize = 8;
        if (boxSize == 1) {
            if (!readAt(f, cursor + 8, hdr + 8, 8)) break;
            boxSize = be64(hdr + 8);
            headerSize = 16;
        } else if (boxSize == 0) {
            boxSize = static_cast<uint64_t>(fileSize - cursor);
        }
        if (boxSize < headerSize || cursor + static_cast<int64_t>(boxSize) > fileSize) break;
        if (boxType == fourcc('m', 'o', 'o', 'v')) {
            const int64_t payloadLen = static_cast<int64_t>(boxSize) - static_cast<int64_t>(headerSize);
            if (payloadLen <= 0 || payloadLen > kMaxMoovBytes) break;
            moov.resize(static_cast<size_t>(payloadLen));
            if (!readAt(f, cursor + static_cast<int64_t>(headerSize), moov.data(), moov.size())) break;
            break;
        }
        cursor += static_cast<int64_t>(boxSize);
    }
    if (moov.empty()) return false;

    // Track information (first ALAC / MP4 audio track).
    const uint8_t* mcur = moov.data();
    const uint8_t* mend = moov.data() + moov.size();
    MemBox trak;
    bool foundAudio = false;
    while (nextMemBox(mcur, mend, trak)) {
        if (trak.type == fourcc('t', 'r', 'a', 'k')) {
            parseTrak(trak.payload, trak.size, meta, foundAudio);
            if (foundAudio) break;
        }
    }

    // iTunes tags: moov/udta/meta/ilst (meta is a full box: 4 bytes version/flags).
    MemBox udta;
    if (findMemBox(moov.data(), moov.size(), fourcc('u', 'd', 't', 'a'), udta)) {
        MemBox metaBox;
        if (findMemBox(udta.payload, udta.size, fourcc('m', 'e', 't', 'a'), metaBox)) {
            MemBox ilst;
            bool found = false;
            if (metaBox.size >= 4) {
                found = findMemBox(metaBox.payload + 4, metaBox.size - 4, fourcc('i', 'l', 's', 't'), ilst);
            }
            if (!found) found = findMemBox(metaBox.payload, metaBox.size, fourcc('i', 'l', 's', 't'), ilst);
            if (found) parseIlst(ilst.payload, ilst.size, meta);
        }
        // Some writers place ilst directly under udta.
        MemBox directIlst;
        if (meta.pictures.empty() && meta.title.empty() &&
            findMemBox(udta.payload, udta.size, fourcc('i', 'l', 's', 't'), directIlst)) {
            parseIlst(directIlst.payload, directIlst.size, meta);
        }
    }
    return foundAudio || !meta.title.empty() || !meta.album.empty();
}

// ---------------------------------------------------------------------------
// DSF / DFF (ID3v2 metadata)
// ---------------------------------------------------------------------------

bool parseDsf(FILE* f, int64_t fileSize, Metadata& meta) {
    meta.container = "DSF";
    meta.bitDepth = 1;
    uint8_t head[28];
    if (!readAt(f, 0, head, sizeof(head)) || std::memcmp(head, "DSD ", 4) != 0) return false;
    const uint64_t metaPtr = le64(head + 20);

    int64_t cursor = 28;
    while (cursor + 12 <= fileSize) {
        uint8_t chunk[12];
        if (!readAt(f, cursor, chunk, 12)) break;
        const uint64_t chunkSize = le64(chunk + 4);
        const int64_t payload = cursor + 12;
        if (chunkSize < 12 || payload + static_cast<int64_t>(chunkSize - 12) > fileSize) break;
        const int64_t payloadLen = static_cast<int64_t>(chunkSize - 12);
        if (std::memcmp(chunk, "fmt ", 4) == 0 && payloadLen >= 40) {
            uint8_t fmt[40];
            if (readAt(f, payload, fmt, sizeof(fmt))) {
                const uint32_t channels = le32(fmt + 12);
                const uint32_t rate = le32(fmt + 16);
                const uint32_t bits = le32(fmt + 20);
                const uint64_t sampleCount = le64(fmt + 24);
                meta.channels = static_cast<int32_t>(channels);
                meta.sampleRate = static_cast<int32_t>(rate);
                if (rate > 0) {
                    const uint64_t oneBitSamples = (bits == 1) ? sampleCount : sampleCount * 8;
                    meta.durationMs = static_cast<int64_t>(oneBitSamples * 1000 / rate);
                }
            }
            break;
        }
        cursor = payload + payloadLen;
    }

    if (metaPtr > 0 && static_cast<int64_t>(metaPtr) < fileSize) {
        readId3At(f, static_cast<int64_t>(metaPtr), fileSize, meta);
    }
    return true;
}

bool parseDff(FILE* f, int64_t fileSize, Metadata& meta) {
    meta.container = "DFF";
    meta.bitDepth = 1;
    uint8_t head[16];
    if (!readAt(f, 0, head, sizeof(head)) || std::memcmp(head, "FRM8", 4) != 0) return false;
    const uint64_t formSize = be64(head + 4);
    int64_t formEnd = 12 + static_cast<int64_t>(formSize);
    if (formEnd > fileSize || formEnd < 16) formEnd = fileSize;

    uint32_t rate = 0;
    uint32_t channels = 0;
    int64_t dataBytes = 0;

    int64_t cursor = 16;
    while (cursor + 12 <= formEnd) {
        uint8_t chunk[12];
        if (!readAt(f, cursor, chunk, 12)) break;
        const uint64_t chunkSize = be64(chunk + 4);
        const int64_t payload = cursor + 12;
        if (chunkSize > static_cast<uint64_t>(formEnd - payload)) break;

        if (std::memcmp(chunk, "PROP", 4) == 0 && chunkSize >= 4) {
            int64_t sub = payload + 4;
            const int64_t payloadEnd = payload + static_cast<int64_t>(chunkSize);
            while (sub + 12 <= payloadEnd) {
                uint8_t sh[12];
                if (!readAt(f, sub, sh, 12)) break;
                const uint64_t subSize = be64(sh + 4);
                const int64_t subPayload = sub + 12;
                if (subSize > static_cast<uint64_t>(payloadEnd - subPayload)) break;
                if (std::memcmp(sh, "FS  ", 4) == 0 && subSize >= 4) {
                    uint8_t b[4];
                    if (readAt(f, subPayload, b, 4)) rate = be32(b);
                } else if (std::memcmp(sh, "CHNL", 4) == 0 && subSize >= 2) {
                    uint8_t b[2];
                    if (readAt(f, subPayload, b, 2)) channels = be16(b);
                }
                sub = subPayload + static_cast<int64_t>(subSize) + static_cast<int64_t>(subSize & 1u);
            }
        } else if (std::memcmp(chunk, "DSD ", 4) == 0) {
            dataBytes = static_cast<int64_t>(chunkSize);
        } else if (std::memcmp(chunk, "ID3 ", 4) == 0) {
            readId3At(f, payload, payload + static_cast<int64_t>(chunkSize), meta);
        }
        cursor = payload + static_cast<int64_t>(chunkSize) + static_cast<int64_t>(chunkSize & 1u);
    }

    meta.sampleRate = static_cast<int32_t>(rate);
    meta.channels = static_cast<int32_t>(channels);
    if (rate > 0 && channels > 0 && dataBytes > 0) {
        const int64_t bytesPerChannel = dataBytes / channels;
        meta.durationMs = bytesPerChannel * 8 * 1000 / rate;
    }
    return true;
}

// ---------------------------------------------------------------------------
// SACD ISO (Scarlet Book text + track list)
// ---------------------------------------------------------------------------

bool parseSacdInfo(FILE* f, int64_t fileSize, Metadata& meta) {
    SacdDiscInfo disc;
    if (!readSacdDiscInfo(f, fileSize, &disc) || !disc.valid) return false;
    meta.container = "SACD ISO";
    meta.title = disc.albumTitle;
    meta.album = disc.albumTitle;
    meta.artist = disc.albumArtist;
    meta.albumArtist = disc.albumArtist;
    meta.publisher = disc.albumPublisher;
    meta.copyright = disc.albumCopyright;
    meta.genre = disc.genre;
    meta.date = disc.date;
    meta.sampleRate = disc.sampleRate;
    meta.channels = disc.channelCount;
    meta.bitDepth = 1;
    meta.sacdTrackCount = static_cast<int32_t>(disc.tracks.size());
    meta.sacdStereoAvailable = disc.hasTwoChannelArea;
    meta.sacdMultichannelOnly = disc.multichannelOnly;
    if (disc.totalFrames > 0) {
        meta.durationMs = disc.totalFrames * 1000 / (kSacdDsdRate / 16);
    }
    for (const SacdTrack& t : disc.tracks) {
        MetadataTrack out;
        out.title = t.title;
        out.performer = t.performer.empty() ? disc.albumArtist : t.performer;
        out.durationMs = t.durationMs;
        meta.sacdTracks.push_back(std::move(out));
    }
    return true;
}

} // namespace

std::unique_ptr<Metadata> readMetadataFd(int fd) {
    FdFile file;
    if (!file.openFromFd(fd)) return nullptr;
    FILE* f = file.get();
    if (fseeko(f, 0, SEEK_END) != 0) return nullptr;
    const int64_t fileSize = static_cast<int64_t>(ftello(f));
    if (fileSize < 4) return nullptr;

    uint8_t head[12] = {0};
    const size_t n = static_cast<size_t>(std::min<int64_t>(fileSize, 12));
    if (!readAt(f, 0, head, n)) return nullptr;

    auto meta = std::make_unique<Metadata>();
    if (n >= 12 && std::memcmp(head, "RIFF", 4) == 0 && std::memcmp(head + 8, "WAVE", 4) == 0) {
        if (parseWav(f, fileSize, *meta)) return meta;
        return nullptr;
    }
    if (std::memcmp(head, "fLaC", 4) == 0 || std::memcmp(head, "ID3", 3) == 0) {
        // "ID3" may prefix FLAC; other ID3-carrying containers are handled above
        // by their own signatures, so probe for fLaC when needed.
        bool flac = std::memcmp(head, "fLaC", 4) == 0;
        if (!flac && std::memcmp(head, "ID3", 3) == 0) {
            uint8_t hdr[10];
            if (readAt(f, 0, hdr, sizeof(hdr))) {
                const int64_t next = 10 + static_cast<int64_t>(syncSafe32(hdr + 6));
                uint8_t probe[4];
                if (next + 4 <= fileSize && readAt(f, next, probe, 4) &&
                    std::memcmp(probe, "fLaC", 4) == 0) {
                    flac = true;
                }
            }
        }
        if (flac && parseFlac(f, fileSize, *meta)) return meta;
        if (!flac) {
            // Bare ID3 with no recognised container: still return its tags.
            readId3At(f, 0, fileSize, *meta);
            if (!meta->title.empty() || !meta->artist.empty() || !meta->pictures.empty()) {
                meta->container = "ID3";
                return meta;
            }
        }
        return nullptr;
    }
    if (std::memcmp(head, "DSD ", 4) == 0) {
        if (parseDsf(f, fileSize, *meta)) return meta;
        return nullptr;
    }
    if (std::memcmp(head, "FRM8", 4) == 0) {
        if (parseDff(f, fileSize, *meta)) return meta;
        return nullptr;
    }
    if (n >= 8 && std::memcmp(head + 4, "ftyp", 4) == 0) {
        if (parseMp4(f, fileSize, *meta)) return meta;
        return nullptr;
    }
    if (isSacdIso(f) && parseSacdInfo(f, fileSize, *meta)) return meta;
    return nullptr;
}

} // namespace hires
