package com.hires.player.audio

data class AudioTrackItem(
    val id: String,
    val title: String,
    val artist: String,
    val codec: String,
    val bitDepth: Int,
    val sampleRateHz: Int,
    val referenceToneHz: Double = 0.0,
    val contentUri: String? = null,
    val durationMs: Long = 0L,
    /** Set for tracks expanded from an SACD ISO image. */
    val isSacdIso: Boolean = false,
    /** Zero-based track index inside the SACD ISO stereo area. */
    val sacdTrackIndex: Int = 0
) {
    val isLocalFile: Boolean get() = contentUri != null

    val isDsd: Boolean get() = codec.equals("DSD", ignoreCase = true)

    /**
     * Containers decoded by the native engine: WAV, FLAC, ALAC (M4A),
     * stereo DSD (DSF/DFF, transported as DoP) and stereo tracks from
     * SACD ISO images (uncompressed DSD, transported as DoP).
     * AIFF, APE and WavPack are listed by the scanner but not decodable yet.
     */
    val isPlayableFile: Boolean
        get() = isLocalFile && (codec.equals("WAV", ignoreCase = true) ||
            codec.equals("FLAC", ignoreCase = true) ||
            codec.equals("ALAC", ignoreCase = true) ||
            codec.equals("DSD", ignoreCase = true))
}
