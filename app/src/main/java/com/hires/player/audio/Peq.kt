package com.hires.player.audio

/** Filter shapes supported by every band of the 10-band PEQ (kept in sync with C++ PeqBandType). */
object PeqBandType {
    const val PEAKING = 0
    const val LOW_SHELF = 1
    const val HIGH_SHELF = 2

    fun label(type: Int): String = when (type) {
        LOW_SHELF -> "Low Shelf"
        HIGH_SHELF -> "High Shelf"
        else -> "Peaking"
    }

    fun next(type: Int): Int = (type + 1) % 3
}

/** One parametric EQ band. Frequencies default to the ten ISO octave centres. */
data class PeqBand(
    val enabled: Boolean = true,
    val type: Int = PeqBandType.PEAKING,
    val freqHz: Float = 1000f,
    val gainDb: Float = 0f,
    val q: Float = 1.41f
)

data class PeqState(
    val enabled: Boolean = false,
    val preampDb: Float = 0f,
    val bands: List<PeqBand> = defaultPeqBands()
)

/** 31 / 62 / 125 / 250 / 500 / 1k / 2k / 4k / 8k / 16k Hz, flat, peaking Q 1.41. */
fun defaultPeqBands(): List<PeqBand> = listOf(
    31.25f, 62.5f, 125f, 250f, 500f, 1000f, 2000f, 4000f, 8000f, 16000f
).map { PeqBand(freqHz = it) }

fun defaultPeqState(): PeqState = PeqState(enabled = false, preampDb = 0f, bands = defaultPeqBands())

/** Formats a band centre frequency for the UI ("31 Hz", "1 kHz", "1.5 kHz"...). */
fun formatPeqFrequency(hz: Float): String = when {
    hz >= 1000f && hz % 1000f == 0f -> "${(hz / 1000f).toInt()} kHz"
    hz >= 1000f -> String.format(java.util.Locale.US, "%.1f kHz", hz / 1000f)
    hz == hz.toInt().toFloat() -> "${hz.toInt()} Hz"
    else -> String.format(java.util.Locale.US, "%.1f Hz", hz)
}
