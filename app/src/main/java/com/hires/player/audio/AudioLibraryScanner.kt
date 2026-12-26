package com.hires.player.audio

import android.Manifest
import android.content.ContentResolver
import android.content.ContentUris
import android.content.Context
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.provider.MediaStore
import androidx.core.content.ContextCompat
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.InputStream
import java.util.Locale

/**
 * Scans device audio through MediaStore and keeps only Hi-Res capable formats:
 * FLAC, WAV, AIFF, DSD (DSF/DFF), ALAC/M4A, APE and WavPack.
 */
object AudioLibraryScanner {

    private const val MAX_TRACKS = 200

    private val hiresExtensions = setOf(
        "flac", "wav", "wave", "aif", "aiff", "aifc",
        "dsf", "dff", "m4a", "alac", "ape", "wv"
    )

    fun audioPermission(): String =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            Manifest.permission.READ_MEDIA_AUDIO
        } else {
            Manifest.permission.READ_EXTERNAL_STORAGE
        }

    fun hasAudioPermission(context: Context): Boolean =
        ContextCompat.checkSelfPermission(context, audioPermission()) == PackageManager.PERMISSION_GRANTED

    suspend fun scan(context: Context): List<AudioTrackItem> = withContext(Dispatchers.IO) {
        val resolver = context.applicationContext.contentResolver
        val api31 = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S
        if (api31) {
            try {
                return@withContext scanInternal(resolver, includeFormatColumns = true)
            } catch (_: Exception) {
                // Fall through to the basic projection below.
            }
        }
        scanInternal(resolver, includeFormatColumns = false)
    }

    private fun scanInternal(
        resolver: ContentResolver,
        includeFormatColumns: Boolean
    ): List<AudioTrackItem> {
        val collection = MediaStore.Audio.Media.EXTERNAL_CONTENT_URI
        val projection = buildList {
            add(MediaStore.Audio.Media._ID)
            add(MediaStore.Audio.Media.TITLE)
            add(MediaStore.Audio.Media.ARTIST)
            add(MediaStore.Audio.Media.DISPLAY_NAME)
            add(MediaStore.Audio.Media.DURATION)
            if (includeFormatColumns) {
                add(COL_SAMPLE_RATE)
                add(COL_BITS_PER_SAMPLE)
            }
        }.toTypedArray()
        val sortOrder = "${MediaStore.Audio.Media.DATE_ADDED} DESC"

        val tracks = mutableListOf<AudioTrackItem>()
        resolver.query(collection, projection, null, null, sortOrder)?.use { cursor ->
            val idCol = cursor.getColumnIndexOrThrow(MediaStore.Audio.Media._ID)
            val titleCol = cursor.getColumnIndexOrThrow(MediaStore.Audio.Media.TITLE)
            val artistCol = cursor.getColumnIndexOrThrow(MediaStore.Audio.Media.ARTIST)
            val nameCol = cursor.getColumnIndexOrThrow(MediaStore.Audio.Media.DISPLAY_NAME)
            val durationCol = cursor.getColumnIndexOrThrow(MediaStore.Audio.Media.DURATION)
            val sampleRateCol = cursor.getColumnIndex(COL_SAMPLE_RATE)
            val bitsCol = cursor.getColumnIndex(COL_BITS_PER_SAMPLE)

            while (cursor.moveToNext() && tracks.size < MAX_TRACKS) {
                val displayName = cursor.getString(nameCol) ?: continue
                val ext = displayName.substringAfterLast('.', "").lowercase(Locale.US)
                if (ext !in hiresExtensions) continue

                val id = cursor.getLong(idCol)
                val uri = ContentUris.withAppendedId(collection, id)

                var sampleRate = if (sampleRateCol >= 0 && !cursor.isNull(sampleRateCol)) {
                    cursor.getInt(sampleRateCol)
                } else {
                    0
                }
                var bitDepth = if (bitsCol >= 0 && !cursor.isNull(bitsCol)) {
                    cursor.getInt(bitsCol)
                } else {
                    0
                }

                // Prefer the real RIFF header for WAV files (exact rate & bit depth).
                if (ext == "wav" || ext == "wave") {
                    readWavHeader(resolver, uri)?.let { header ->
                        sampleRate = header.sampleRate
                        bitDepth = header.bitDepth
                    }
                }

                // DSD: MediaStore often reports nothing useful, so read the raw
                // DSD rate (e.g. 2,822,400 Hz for DSD64) from the container header.
                if (ext == "dsf" || ext == "dff") {
                    val dsdRate = readDsdRate(resolver, uri)
                    if (dsdRate > 0) sampleRate = dsdRate
                    bitDepth = 1
                }

                val rawTitle = cursor.getString(titleCol)
                val rawArtist = cursor.getString(artistCol)
                tracks += AudioTrackItem(
                    id = "file-$id",
                    title = rawTitle?.takeIf { it.isNotBlank() }
                        ?: displayName.substringBeforeLast('.'),
                    artist = rawArtist?.takeIf {
                        it.isNotBlank() && it != MediaStore.UNKNOWN_STRING
                    } ?: "Unknown artist",
                    codec = codecLabel(ext),
                    bitDepth = bitDepth,
                    sampleRateHz = sampleRate,
                    contentUri = uri.toString(),
                    durationMs = cursor.getLong(durationCol)
                )
            }
        }
        return tracks
    }

    private data class WavHeader(val sampleRate: Int, val bitDepth: Int)

    private fun readWavHeader(resolver: ContentResolver, uri: Uri): WavHeader? {
        val buffer = ByteArray(1024)
        val read = try {
            resolver.openInputStream(uri)?.use { input -> readUpTo(input, buffer) }
        } catch (_: Exception) {
            null
        } ?: return null

        if (read < 12) return null
        if (!matches(buffer, 0, "RIFF") || !matches(buffer, 8, "WAVE")) return null

        var offset = 12
        while (offset + 8 <= read) {
            val chunkSize = le32(buffer, offset + 4)
            if (matches(buffer, offset, "fmt ") && offset + 24 <= read) {
                val sampleRate = le32(buffer, offset + 12).toInt()
                val bitsPerSample = le16(buffer, offset + 22)
                return if (sampleRate in 8_000..768_000 && bitsPerSample in 8..64) {
                    WavHeader(sampleRate, bitsPerSample)
                } else {
                    null
                }
            }
            if (chunkSize > 4096) return null
            offset += 8 + chunkSize.toInt() + (chunkSize.toInt() and 1)
        }
        return null
    }

    /** Returns the raw DSD sample rate in Hz, or 0 if the header is not recognised. */
    private fun readDsdRate(resolver: ContentResolver, uri: Uri): Int {
        val buffer = ByteArray(1024)
        val read = try {
            resolver.openInputStream(uri)?.use { input -> readUpTo(input, buffer) }
        } catch (_: Exception) {
            null
        } ?: return 0

        // DSF: 'DSD ' chunk (28 bytes) followed by 'fmt ' chunk; the sampling
        // frequency is a little-endian uint32 at offset 56.
        if (read >= 64 && matches(buffer, 0, "DSD ") && matches(buffer, 28, "fmt ")) {
            val rate = le32(buffer, 56).toInt()
            if (isValidDsdRate(rate)) return rate
        }

        // DFF: 'FRM8' form; locate the 'FS  ' chunk inside PROP. Its 4-byte
        // big-endian rate follows the 8-byte chunk size.
        if (read >= 16 && matches(buffer, 0, "FRM8")) {
            for (i in 12 until read - 16) {
                if (matches(buffer, i, "FS  ")) {
                    val rate = be32(buffer, i + 12).toInt()
                    if (isValidDsdRate(rate)) return rate
                }
            }
        }
        return 0
    }

    private fun isValidDsdRate(rate: Int): Boolean =
        rate in 2_000_000..50_000_000 && (rate % 44_100 == 0 || rate % 48_000 == 0)

    private fun be32(bytes: ByteArray, offset: Int): Long =
        ((bytes[offset].toLong() and 0xFF) shl 24) or
            ((bytes[offset + 1].toLong() and 0xFF) shl 16) or
            ((bytes[offset + 2].toLong() and 0xFF) shl 8) or
            (bytes[offset + 3].toLong() and 0xFF)

    private fun readUpTo(input: InputStream, buffer: ByteArray): Int {
        var total = 0
        while (total < buffer.size) {
            val n = input.read(buffer, total, buffer.size - total)
            if (n <= 0) break
            total += n
        }
        return total
    }

    private fun matches(bytes: ByteArray, offset: Int, expected: String): Boolean {
        if (offset + expected.length > bytes.size) return false
        for (i in expected.indices) {
            if (bytes[offset + i] != expected[i].code.toByte()) return false
        }
        return true
    }

    private fun le16(bytes: ByteArray, offset: Int): Int =
        (bytes[offset].toInt() and 0xFF) or ((bytes[offset + 1].toInt() and 0xFF) shl 8)

    private fun le32(bytes: ByteArray, offset: Int): Long =
        (bytes[offset].toLong() and 0xFF) or
            ((bytes[offset + 1].toLong() and 0xFF) shl 8) or
            ((bytes[offset + 2].toLong() and 0xFF) shl 16) or
            ((bytes[offset + 3].toLong() and 0xFF) shl 24)

    private fun codecLabel(ext: String): String = when (ext) {
        "flac" -> "FLAC"
        "wav", "wave" -> "WAV"
        "aif", "aiff", "aifc" -> "AIFF"
        "dsf", "dff" -> "DSD"
        "m4a", "alac" -> "ALAC"
        "ape" -> "APE"
        "wv" -> "WavPack"
        else -> ext.uppercase(Locale.US)
    }

    private const val COL_SAMPLE_RATE = "samplerate"
    private const val COL_BITS_PER_SAMPLE = "bits_per_sample"
}
