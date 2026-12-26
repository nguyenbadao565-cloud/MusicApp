#ifndef HIRES_PLAYER_METADATA_READER_H
#define HIRES_PLAYER_METADATA_READER_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace hires {

/// An embedded picture (ID3 APIC, FLAC PICTURE, MP4 covr).
struct PictureInfo {
    uint8_t type = 0; // 3 = front cover; FLAC / ID3 / MP4 types
    std::string mime;
    std::string description;
    std::vector<uint8_t> data;
};

/// One track of a SACD ISO image (see Metadata::sacdTracks).
struct MetadataTrack {
    std::string title;
    std::string performer;
    int64_t durationMs = 0;
};

/// Tags, technical information and embedded artwork for library files.
struct Metadata {
    std::string container; // "WAV", "FLAC", "ALAC", "DSF", "DFF", "SACD ISO"
    std::string title, artist, album, albumArtist, composer, genre, date;
    std::string trackNumber, discNumber, comment, isrc, publisher, copyright;
    int32_t sampleRate = 0;
    int32_t channels = 0;
    int32_t bitDepth = 0;
    int64_t durationMs = 0;
    std::vector<PictureInfo> pictures;

    // SACD ISO extras.
    int32_t sacdTrackCount = 0;
    bool sacdStereoAvailable = false;
    bool sacdMultichannelOnly = false;
    std::vector<MetadataTrack> sacdTracks;
};

/// Parses the container from a file descriptor (duplicated internally; the
/// caller's descriptor is left untouched). Supported containers: WAV (+ LIST
/// INFO and id3 chunks), FLAC (Vorbis comments + PICTURE), ALAC in MP4/M4A
/// (iTunes ilst + covr), DSF and DSDIFF/DFF (ID3v2), SACD ISO (Scarlet Book
/// text + track list). Returns nullptr when nothing could be recognised.
std::unique_ptr<Metadata> readMetadataFd(int fd);

} // namespace hires

#endif // HIRES_PLAYER_METADATA_READER_H
