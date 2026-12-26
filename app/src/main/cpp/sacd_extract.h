#ifndef HIRES_PLAYER_SACD_EXTRACT_H
#define HIRES_PLAYER_SACD_EXTRACT_H

#include <atomic>
#include <cstdint>
#include <string>

namespace hires {

/// Extracts one stereo track from an SACD ISO image and writes it as a
/// standard DSF (DSD Stream File) so it can be played or archived outside the
/// ISO image.
///
/// [inFd]  readable file descriptor of the SACD ISO (may be positioned anywhere)
/// [outFd] writable, seekable file descriptor of the destination .dsf
/// [progress] optional atomic receiving 0..100 while the track is extracted
///
/// The DSF file uses 4096-byte blocks per channel, LSB-first DSD bytes and
/// carries an ID3v2.4 tag (title, performer, album, album artist, track number,
/// genre, date, publisher, copyright) taken from the disc and area TOC.
/// Returns true on success; on failure [error] holds a human-readable reason.
bool extractSacdTrackToDsf(int inFd, int32_t trackIndex, int outFd,
                           std::string* error,
                           std::atomic<int32_t>* progress = nullptr);

} // namespace hires

#endif // HIRES_PLAYER_SACD_EXTRACT_H
