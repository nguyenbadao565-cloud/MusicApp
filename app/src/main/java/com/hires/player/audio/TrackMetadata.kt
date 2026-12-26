package com.hires.player.audio

/** Embedded artwork (ID3 APIC, FLAC PICTURE, MP4 covr). */
data class PictureData(
    val type: Int,
    val mime: String,
    val description: String,
    val data: ByteArray
)

/** One track inside an SACD ISO image (parsed from the Scarlet Book area TOC). */
data class SacdTrackInfo(
    val title: String,
    val performer: String,
    val durationMs: Long
)

/**
 * Tags, technical data and artwork parsed by the native metadata reader
 * (`metadata_reader.cpp`) for WAV, FLAC, ALAC/M4A, DSF, DFF and SACD ISO.
 */
data class TrackMetadata(
    val container: String = "",
    val title: String = "",
    val artist: String = "",
    val album: String = "",
    val albumArtist: String = "",
    val composer: String = "",
    val genre: String = "",
    val date: String = "",
    val trackNumber: String = "",
    val discNumber: String = "",
    val comment: String = "",
    val isrc: String = "",
    val publisher: String = "",
    val copyright: String = "",
    val sampleRate: Int = 0,
    val channels: Int = 0,
    val bitDepth: Int = 0,
    val durationMs: Long = 0L,
    val pictures: List<PictureData> = emptyList(),
    val sacdTrackCount: Int = 0,
    val sacdStereoAvailable: Boolean = false,
    val sacdMultichannelOnly: Boolean = false,
    val sacdTracks: List<SacdTrackInfo> = emptyList()
) {
    /** Front cover (APIC/PICTURE type 3) when present, otherwise the first embedded picture. */
    val coverPicture: PictureData?
        get() = pictures.firstOrNull { it.type == 3 } ?: pictures.firstOrNull()

    val coverBytes: ByteArray?
        get() = coverPicture?.data
}
