package com.hires.player.audio

import android.content.Context
import android.net.Uri
import java.io.ByteArrayInputStream
import java.io.DataInputStream

data class AudioEngineStats(
    val sampleRate: Int = 0,
    val channelCount: Int = 0,
    val framesPerBurst: Int = 0,
    val bufferSizeInFrames: Int = 0,
    val xRunCount: Int = 0,
    val exclusiveMode: Boolean = false,
    val isFloatPcm: Boolean = false,
    val isInt32Pcm: Boolean = false,
    val isUsbNativeDsd: Boolean = false,
    val usbDsdPacking: Int = 0,
    val isPlaying: Boolean = false,
    val bitDepth: Int = 0,
    val sourceLoaded: Boolean = false,
    val positionMs: Long = 0L,
    val durationMs: Long = 0L,
    val codecId: Int = 0,
    val bitPerfect: Boolean = false,
    val dopActive: Boolean = false,
    val sourceSampleRate: Int = 0,
    val eqActive: Boolean = false,
    val eqEnabled: Boolean = false
) {
    val usbDsdPackingName: String
        get() = when (usbDsdPacking) {
            USB_DSD_U32_BE -> "DSD_U32_BE"
            USB_DSD_U32_LE -> "DSD_U32_LE"
            USB_DSD_U16_BE -> "DSD_U16_BE"
            USB_DSD_U16_LE -> "DSD_U16_LE"
            USB_DSD_U8 -> "DSD_U8"
            else -> "—"
        }

    val codecName: String
        get() = when (codecId) {
            CODEC_WAV -> "WAV"
            CODEC_FLAC -> "FLAC"
            CODEC_ALAC -> "ALAC"
            CODEC_DSD -> "DSD"
            CODEC_SACD -> "SACD ISO"
            else -> "None"
        }

    companion object {
        const val CODEC_WAV = 1
        const val CODEC_FLAC = 2
        const val CODEC_ALAC = 3
        const val CODEC_DSD = 4
        const val CODEC_SACD = 5

        const val USB_DSD_U32_BE = 0
        const val USB_DSD_U32_LE = 1
        const val USB_DSD_U16_BE = 2
        const val USB_DSD_U16_LE = 3
        const val USB_DSD_U8 = 4
    }
}

object NativeAudioEngine {
    init {
        System.loadLibrary("hires_audio")
    }

    /**
     * Opens a local Hi-Res audio file as the active playback source. Supported
     * containers are auto-detected from the file magic:
     *  - WAV (PCM 8/16/24/32-bit, IEEE float 32/64-bit)
     *  - FLAC (8..32-bit)
     *  - ALAC in MP4/M4A
     *  - DSF / DFF (stereo DSD, transported as DoP)
     *  - SACD ISO (Scarlet Book, stereo area, uncompressed DSD transported as DoP);
     *    [sacdTrackIndex] selects the track inside the image.
     * The native decoder duplicates the file descriptor, so the passed
     * descriptor can be closed right after this call returns.
     */
    fun loadFile(context: Context, uri: Uri, sacdTrackIndex: Int = 0): Boolean {
        val resolver = context.applicationContext.contentResolver
        val pfd = try {
            resolver.openFileDescriptor(uri, "r")
        } catch (_: Exception) {
            null
        } ?: return false

        return try {
            pfd.use { nativeLoadFile(it.fd, sacdTrackIndex) }
        } catch (_: Exception) {
            false
        }
    }

    /** Human-readable reason of the last failed [loadFile] (empty when none). */
    fun lastError(): String = try {
        nativeGetLastError() ?: ""
    } catch (_: Exception) {
        ""
    }

    /** Drops the loaded file source and returns to the built-in reference tone. */
    fun clearSource() {
        nativeClearSource()
    }

    /**
     * Opens the AAudio/Oboe output stream. With a loaded file the stream is
     * opened at the file's native sample rate / channel count and at the
     * bit-transparent format (I16 for <=16-bit, I24 for 17..24-bit and DoP,
     * PCM_I32 for 32-bit integer, Float (P_FLOAT) for 32/64-bit float sources).
     * Rates from 8 kHz up to 768 kHz (including 384 kHz and 768 kHz) are sent
     * without resampling or format conversion; returns false when the device
     * cannot match the source. The reference tone uses [sampleRate] /
     * [channelCount] instead.
     */
    fun start(
        sampleRate: Int = 96_000,
        channelCount: Int = 2,
        preferExclusive: Boolean = true
    ): Boolean = nativeStart(sampleRate, channelCount, preferExclusive)

    /**
     * Starts direct USB Audio Host output for the loaded DSD/SACD source.
     * [fd] is the UsbDeviceConnection file descriptor; the session keeps the
     * connection and claimed interface alive while this transport runs.
     */
    fun startUsbNativeDsd(fd: Int, plan: UsbNativeDsdPlan): Boolean {
        val config = intArrayOf(
            fd,
            plan.interfaceNumber,
            plan.altSetting,
            plan.endpointAddress,
            plan.maxPacketSize,
            plan.interval,
            plan.uacVersion,
            plan.clockSourceId,
            plan.controlInterface,
            if (plan.samplingFreqControl) 1 else 0,
            plan.packing,
            plan.channels,
            plan.dsdRate
        )
        return try {
            nativeStartUsbNativeDsd(config)
        } catch (_: Exception) {
            false
        }
    }

    fun stop() {
        nativeStop()
    }

    fun setPlaying(playing: Boolean) {
        nativeSetPlaying(playing)
    }

    /** Linear gain 0..1. Unity (1.0) is required for bit-perfect output. */
    fun setGain(gain: Float) {
        nativeSetGain(gain.coerceIn(0f, 1f))
    }

    fun setTestToneFrequency(frequencyHz: Double) {
        nativeSetTestToneFrequency(frequencyHz)
    }

    // ---------------------------------------------------------------------
    // 10-band parametric EQ (runs on the native audio thread)
    // ---------------------------------------------------------------------

    fun setEqEnabled(enabled: Boolean) = nativeSetEqEnabled(enabled)

    fun setEqPreampDb(preampDb: Float) = nativeSetEqPreampDb(preampDb)

    fun setEqBand(index: Int, band: PeqBand) {
        nativeSetEqBand(
            index,
            band.type,
            band.enabled,
            band.freqHz,
            band.gainDb,
            band.q
        )
    }

    /** Resets every band to flat (0 dB), preamp 0 dB and disables the EQ. */
    fun resetEq() = nativeResetEq()

    /** Reads the engine's current PEQ parameters (source of truth on startup). */
    fun getEqState(): PeqState {
        val raw = try {
            nativeGetEqParams()
        } catch (_: Exception) {
            null
        } ?: return defaultPeqState()
        if (raw.size < 2 + 10 * 5) return defaultPeqState()
        val bands = (0 until 10).map { i ->
            val base = 2 + i * 5
            PeqBand(
                enabled = raw[base + 1] != 0f,
                type = raw[base + 0].toInt(),
                freqHz = raw[base + 2],
                gainDb = raw[base + 3],
                q = raw[base + 4]
            )
        }
        return PeqState(
            enabled = raw[0] != 0f,
            preampDb = raw[1],
            bands = bands
        )
    }

    // ---------------------------------------------------------------------
    // Metadata / cover art / SACD track list
    // ---------------------------------------------------------------------

    /**
     * Parses tags, technical info, embedded cover art and (for SACD ISO images)
     * the stereo track list through the native metadata reader.
     */
    fun readMetadata(context: Context, uri: Uri): TrackMetadata? {
        val resolver = context.applicationContext.contentResolver
        val pfd = try {
            resolver.openFileDescriptor(uri, "r")
        } catch (_: Exception) {
            null
        } ?: return null
        return try {
            pfd.use {
                val payload = nativeReadMetadata(it.fd) ?: return null
                parseMetadataPayload(payload)
            }
        } catch (_: Exception) {
            null
        }
    }

    /**
     * Extracts one stereo track of an SACD ISO image into a standard DSF file
     * at [outUri] (4096-byte blocks, ID3v2.4 tags from the disc TOC).
     * Returns null on success or a human-readable error message.
     */
    fun extractSacdTrack(
        context: Context,
        uri: Uri,
        sacdTrackIndex: Int,
        outUri: Uri
    ): String? {
        val resolver = context.applicationContext.contentResolver
        val inPfd = try {
            resolver.openFileDescriptor(uri, "r")
        } catch (_: Exception) {
            null
        } ?: return "Cannot open SACD ISO"
        val outPfd = try {
            resolver.openFileDescriptor(outUri, "w")
        } catch (_: Exception) {
            null
        }
        if (outPfd == null) {
            try {
                inPfd.close()
            } catch (_: Exception) {
            }
            return "Cannot create destination file"
        }
        return try {
            inPfd.use { input ->
                outPfd.use { output ->
                    nativeExtractSacdTrack(input.fd, sacdTrackIndex, output.fd)
                }
            }
        } catch (_: Exception) {
            "I/O error while extracting track"
        }
    }

    /** Latest SACD extraction progress, 0..100. */
    fun getExtractProgress(): Int = try {
        nativeGetExtractProgress()
    } catch (_: Exception) {
        0
    }

    fun getStats(): AudioEngineStats {
        val raw = nativeGetEngineStats() ?: return AudioEngineStats()
        if (raw.size < 16) return AudioEngineStats()
        return AudioEngineStats(
            sampleRate = raw[0].toInt(),
            channelCount = raw[1].toInt(),
            framesPerBurst = raw[2].toInt(),
            bufferSizeInFrames = raw[3].toInt(),
            xRunCount = raw[4].toInt(),
            exclusiveMode = raw[5] == 1L,
            isFloatPcm = raw[6] == 1L,
            isInt32Pcm = raw.size > 18 && raw[18] == 1L,
            isUsbNativeDsd = raw.size > 19 && raw[19] == 1L,
            usbDsdPacking = if (raw.size > 20) raw[20].toInt() else 0,
            isPlaying = raw[7] == 1L,
            bitDepth = raw[8].toInt(),
            sourceLoaded = raw[9] == 1L,
            positionMs = raw[10],
            durationMs = raw[11],
            codecId = raw[12].toInt(),
            bitPerfect = raw[13] == 1L,
            dopActive = raw[14] == 1L,
            sourceSampleRate = raw[15].toInt(),
            eqActive = raw.size > 16 && raw[16] == 1L,
            eqEnabled = raw.size > 17 && raw[17] == 1L
        )
    }

    /** Decodes the big-endian binary payload produced by nativeReadMetadata(). */
    private fun parseMetadataPayload(payload: ByteArray): TrackMetadata? {
        val input = DataInputStream(ByteArrayInputStream(payload))
        fun readString(): String {
            val len = input.readInt()
            if (len <= 0) return ""
            if (len > 64 * 1024 * 1024) throw IllegalArgumentException("metadata string too long")
            val bytes = ByteArray(len)
            input.readFully(bytes)
            return String(bytes, Charsets.UTF_8)
        }
        val version = input.readInt()
        if (version != 1) return null
        val container = readString()
        val title = readString()
        val artist = readString()
        val album = readString()
        val albumArtist = readString()
        val composer = readString()
        val genre = readString()
        val date = readString()
        val trackNumber = readString()
        val discNumber = readString()
        val comment = readString()
        val isrc = readString()
        val publisher = readString()
        val copyright = readString()
        val sampleRate = input.readInt()
        val channels = input.readInt()
        val bitDepth = input.readInt()
        val durationMs = input.readLong()
        val pictureCount = input.readInt().coerceIn(0, 64)
        val pictures = (0 until pictureCount).map {
            val type = input.readInt()
            val mime = readString()
            val description = readString()
            val dataLen = input.readInt()
            if (dataLen < 0 || dataLen > 64 * 1024 * 1024) {
                throw IllegalArgumentException("picture too large")
            }
            val data = ByteArray(dataLen)
            if (dataLen > 0) input.readFully(data)
            PictureData(type = type, mime = mime, description = description, data = data)
        }
        val sacdTrackCount = input.readInt()
        val sacdStereoAvailable = input.readUnsignedByte() != 0
        val sacdMultichannelOnly = input.readUnsignedByte() != 0
        val sacdTracksCount = input.readInt().coerceIn(0, 1024)
        val sacdTracks = (0 until sacdTracksCount).map {
            SacdTrackInfo(
                title = readString(),
                performer = readString(),
                durationMs = input.readLong()
            )
        }
        return TrackMetadata(
            container = container,
            title = title,
            artist = artist,
            album = album,
            albumArtist = albumArtist,
            composer = composer,
            genre = genre,
            date = date,
            trackNumber = trackNumber,
            discNumber = discNumber,
            comment = comment,
            isrc = isrc,
            publisher = publisher,
            copyright = copyright,
            sampleRate = sampleRate,
            channels = channels,
            bitDepth = bitDepth,
            durationMs = durationMs,
            pictures = pictures,
            sacdTrackCount = sacdTrackCount,
            sacdStereoAvailable = sacdStereoAvailable,
            sacdMultichannelOnly = sacdMultichannelOnly,
            sacdTracks = sacdTracks
        )
    }

    private external fun nativeLoadFile(fileDescriptor: Int, sacdTrackIndex: Int): Boolean

    private external fun nativeGetLastError(): String?

    private external fun nativeClearSource()

    private external fun nativeStart(
        sampleRate: Int,
        channelCount: Int,
        preferExclusive: Boolean
    ): Boolean

    private external fun nativeStop()

    private external fun nativeStartUsbNativeDsd(config: IntArray): Boolean

    private external fun nativeSetPlaying(playing: Boolean)

    private external fun nativeSetGain(gain: Float)

    private external fun nativeSetTestToneFrequency(frequencyHz: Double)

    private external fun nativeGetEngineStats(): LongArray?

    private external fun nativeSetEqEnabled(enabled: Boolean)

    private external fun nativeSetEqPreampDb(preampDb: Float)

    private external fun nativeSetEqBand(
        index: Int,
        type: Int,
        enabled: Boolean,
        frequencyHz: Float,
        gainDb: Float,
        q: Float
    )

    private external fun nativeResetEq()

    private external fun nativeGetEqParams(): FloatArray?

    private external fun nativeReadMetadata(fileDescriptor: Int): ByteArray?

    private external fun nativeExtractSacdTrack(
        inFileDescriptor: Int,
        sacdTrackIndex: Int,
        outFileDescriptor: Int
    ): String?

    private external fun nativeGetExtractProgress(): Int
}
