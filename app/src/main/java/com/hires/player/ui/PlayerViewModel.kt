package com.hires.player.ui

import android.content.ContentUris
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.provider.MediaStore
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.hires.player.audio.AudioEngineStats
import com.hires.player.audio.AudioLibraryScanner
import com.hires.player.audio.AudioTrackItem
import com.hires.player.audio.NativeAudioEngine
import com.hires.player.audio.PeqBand
import com.hires.player.audio.PeqBandType
import com.hires.player.audio.PeqState
import com.hires.player.audio.TrackMetadata
import com.hires.player.audio.UsbDacProbe
import com.hires.player.audio.UsbNativeDsdSession
import com.hires.player.audio.defaultPeqState
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.util.Locale

data class PlayerUiState(
    val tracks: List<AudioTrackItem> = defaultSampleTracks(),
    val currentTrackIndex: Int = 0,
    val isPlaying: Boolean = false,
    val selectedSampleRate: Int = 96_000,
    val preferExclusive: Boolean = true,
    val preferUsbNativeDsd: Boolean = false,
    val usbNativeDsdDeviceId: Int? = null,
    val gain: Float = 1.0f,
    val engineStarted: Boolean = false,
    val engineStats: AudioEngineStats = AudioEngineStats(),
    val statusMessage: String = "Ready",
    val isScanning: Boolean = false,
    val hasScanned: Boolean = false,
    val libraryMessage: String = "Tap Scan to find Hi-Res files on this device",
    val metadata: TrackMetadata? = null,
    val coverArt: ByteArray? = null,
    val eq: PeqState = defaultPeqState(),
    val isExtracting: Boolean = false,
    val extractProgress: Int = 0
) {
    val currentTrack: AudioTrackItem
        get() = tracks[currentTrackIndex]

    val libraryTracks: List<AudioTrackItem>
        get() = tracks.filter { it.isLocalFile }
}

private fun defaultSampleTracks(): List<AudioTrackItem> = listOf(
    AudioTrackItem(
        id = "demo-1",
        title = "Reference Sine 440 Hz",
        artist = "AAudio Engine Test",
        codec = "PCM Float32",
        bitDepth = 32,
        sampleRateHz = 96_000,
        referenceToneHz = 440.0
    ),
    AudioTrackItem(
        id = "demo-2",
        title = "Reference Sine 528 Hz",
        artist = "AAudio Engine Test",
        codec = "PCM Float32",
        bitDepth = 32,
        sampleRateHz = 192_000,
        referenceToneHz = 528.0
    ),
    AudioTrackItem(
        id = "demo-3",
        title = "Reference Sine 1000 Hz",
        artist = "AAudio Engine Test",
        codec = "PCM Float32",
        bitDepth = 32,
        sampleRateHz = 48_000,
        referenceToneHz = 1000.0
    )
)

class PlayerViewModel : ViewModel() {

    private val _uiState = MutableStateFlow(PlayerUiState())
    val uiState: StateFlow<PlayerUiState> = _uiState.asStateFlow()

    private var appContext: Context? = null
    private var metadataJob: Job? = null
    private var usbSession: UsbNativeDsdSession? = null

    init {
        // Sync the PEQ UI with parameters already held by the native engine
        // (e.g. after an Activity recreation while playback kept running).
        _uiState.value = PlayerUiState(eq = NativeAudioEngine.getEqState())
        startStatsPolling()
    }

    private fun startStatsPolling() {
        viewModelScope.launch {
            while (isActive) {
                val stats = NativeAudioEngine.getStats()
                _uiState.update { state ->
                    var next = state.copy(engineStats = stats)
                    // Activity re-opened while PlaybackService kept the stream running.
                    if (!state.isPlaying && stats.sampleRate > 0 && stats.isPlaying) {
                        next = next.copy(
                            isPlaying = true,
                            engineStarted = true,
                            statusMessage = "Playing (background session)"
                        )
                    }
                    // Engine reached EOF, was paused from the notification, or
                    // was stopped by PlaybackService (sampleRate returns to 0).
                    if (state.isPlaying && state.engineStarted && !stats.isPlaying) {
                        val streamOpen = stats.sampleRate > 0
                        val finished = streamOpen && stats.sourceLoaded &&
                            stats.durationMs > 0 &&
                            stats.positionMs >= stats.durationMs - 100
                        next = next.copy(
                            isPlaying = false,
                            engineStarted = streamOpen,
                            statusMessage = when {
                                finished -> "Playback finished"
                                !streamOpen -> "Stopped"
                                else -> "Paused"
                            }
                        )
                    }
                    next
                }
                delay(250L)
            }
        }
    }

    private fun closeUsbSession() {
        val session = usbSession
        usbSession = null
        try {
            session?.close()
        } catch (_: Exception) {
        }
    }

    private fun isDsdTrack(track: AudioTrackItem): Boolean =
        track.isLocalFile && track.isDsd

    private fun ensureEngineStarted(
        sampleRate: Int = _uiState.value.selectedSampleRate,
        preferExclusive: Boolean = _uiState.value.preferExclusive
    ): Boolean {
        val state = _uiState.value
        val track = state.currentTrack
        // The native engine stops any previous AAudio stream / USB host when
        // a new transport is started; close the old UsbManager claim first.
        NativeAudioEngine.stop()
        closeUsbSession()

        var usbNote: String? = null
        var opened = false
        if (state.preferUsbNativeDsd && isDsdTrack(track)) {
            val context = appContext
            if (context != null) {
                // The loaded decoder knows the authoritative DSD rate; the
                // scanner/library value is only a fallback.
                val decodedRate = NativeAudioEngine.getStats().sourceSampleRate
                val dsdRate = if (decodedRate > 0) decodedRate else track.sampleRateHz
                val session = UsbDacProbe.openNativeDsdSession(
                    context,
                    dsdRate,
                    state.usbNativeDsdDeviceId
                )
                if (session != null) {
                    if (NativeAudioEngine.startUsbNativeDsd(session.fd, session.plan)) {
                        usbSession = session
                        opened = true
                    } else {
                        val error = NativeAudioEngine.lastError()
                        session.close()
                        usbNote = "USB Native DSD unavailable (${error.ifBlank { "open failed" }}); using AAudio DoP"
                    }
                } else {
                    usbNote = "No permitted DAC with Native DSD @ $dsdRate Hz; using AAudio DoP"
                }
            } else {
                usbNote = "USB context unavailable; using AAudio DoP"
            }
        }

        if (!opened) {
            NativeAudioEngine.stop()
            closeUsbSession()
            opened = NativeAudioEngine.start(
                sampleRate = sampleRate,
                channelCount = 2,
                preferExclusive = preferExclusive
            )
        }
        NativeAudioEngine.setGain(state.gain)
        if (!track.isLocalFile) {
            NativeAudioEngine.setTestToneFrequency(track.referenceToneHz)
        }

        val stats = NativeAudioEngine.getStats()
        val statusMessage = if (opened) {
            if (stats.isUsbNativeDsd) {
                "USB Native DSD active @ ${stats.sampleRate} Hz " +
                    "(${stats.usbDsdPackingName}) · bit-perfect"
            } else {
                val source = if (track.isLocalFile) track.codec else "reference tone"
                val quality = when {
                    !track.isLocalFile -> ""
                    stats.bitPerfect -> " · bit-perfect"
                    stats.eqActive -> " · PEQ active (not bit-perfect)"
                    else -> " · not bit-perfect"
                }
                val formatNote = when {
                    stats.isInt32Pcm -> " [PCM_I32]"
                    stats.isFloatPcm -> " [P_FLOAT]"
                    else -> ""
                }
                val base = "AAudio active @ ${stats.sampleRate} Hz$formatNote ($source$quality)"
                if (usbNote != null) "$usbNote · $base" else base
            }
        } else {
            val failure = when {
                !track.isLocalFile -> "Failed to start AAudio stream"
                stats.dopActive -> {
                    val carrier = if (stats.sourceSampleRate > 0) {
                        stats.sourceSampleRate / 16
                    } else {
                        track.sampleRateHz / 16
                    }
                    "Cannot open DoP output — DAC must accept exclusive 24-bit PCM @ $carrier Hz"
                }
                else -> "Cannot start native-format stream — device rejects " +
                    "${track.sampleRateHz} Hz / ${track.bitDepth}-bit"
            }
            if (usbNote != null) "$usbNote · $failure" else failure
        }
        _uiState.update {
            it.copy(
                engineStarted = opened,
                engineStats = stats,
                isPlaying = if (opened) it.isPlaying else false,
                statusMessage = statusMessage
            )
        }
        return opened
    }

    private fun applySource(track: AudioTrackItem): Boolean {
        return if (track.isLocalFile) {
            val uri = track.contentUri?.let(Uri::parse) ?: return false
            val context = appContext ?: return false
            NativeAudioEngine.loadFile(context, uri, track.sacdTrackIndex)
        } else {
            NativeAudioEngine.clearSource()
            NativeAudioEngine.setTestToneFrequency(track.referenceToneHz)
            true
        }
    }

    /**
     * Loads tags, embedded artwork and (for SACD) album metadata for the
     * selected track on a background thread. Falls back to MediaStore album
     * art for library files that carry no embedded picture.
     */
    private fun loadMetadataFor(track: AudioTrackItem) {
        metadataJob?.cancel()
        val context = appContext
        val uriString = track.contentUri
        if (!track.isLocalFile || context == null || uriString == null) {
            _uiState.update { it.copy(metadata = null, coverArt = null) }
            return
        }
        val uri = Uri.parse(uriString)
        val trackId = track.id
        metadataJob = viewModelScope.launch {
            val result = withContext(Dispatchers.IO) {
                val meta = NativeAudioEngine.readMetadata(context, uri)
                var cover: ByteArray? = meta?.coverBytes
                if (cover == null && meta != null && !track.isSacdIso) {
                    cover = readMediaStoreAlbumArt(context, trackId)
                }
                meta to cover
            }
            if (_uiState.value.currentTrack.id != trackId) return@launch
            val loaded = result.first
            val cover = result.second
            // For SACD, file-level tags describe the album/disc; show the
            // selected track's own title and performer while keeping albums.
            val meta = if (loaded != null && loaded.container == "SACD ISO") {
                loaded.copy(
                    title = track.title,
                    artist = track.artist.ifBlank { loaded.artist }
                )
            } else {
                loaded
            }
            _uiState.update { it.copy(metadata = meta, coverArt = cover) }
        }
    }

    private fun readMediaStoreAlbumArt(context: Context, trackId: String): ByteArray? {
        if (!trackId.startsWith("file-")) return null
        val mediaId = trackId.removePrefix("file-").toLongOrNull() ?: return null
        return try {
            val resolver = context.contentResolver
            var albumId = -1L
            resolver.query(
                MediaStore.Audio.Media.EXTERNAL_CONTENT_URI,
                arrayOf("album_id"),
                "${MediaStore.Audio.Media._ID} = ?",
                arrayOf(mediaId.toString()),
                null
            )?.use { cursor ->
                if (cursor.moveToFirst() && !cursor.isNull(0)) albumId = cursor.getLong(0)
            }
            if (albumId <= 0) return null
            val artUri = ContentUris.withAppendedId(
                Uri.parse("content://media/external/audio/albumart"),
                albumId
            )
            resolver.openInputStream(artUri)?.use { it.readBytes() }
        } catch (_: Exception) {
            null
        }
    }

    fun togglePlayPause() {
        val state = _uiState.value
        val nextPlaying = !state.isPlaying
        val streamInactive = state.engineStats.sampleRate <= 0
        if (nextPlaying && (!state.engineStarted || streamInactive)) {
            val started = ensureEngineStarted()
            if (!started) return
        }
        NativeAudioEngine.setPlaying(nextPlaying)
        _uiState.update {
            it.copy(
                isPlaying = nextPlaying,
                statusMessage = if (nextPlaying) "Playing" else "Paused"
            )
        }
    }

    fun selectNextTrack() {
        val state = _uiState.value
        val nextIndex = (state.currentTrackIndex + 1) % state.tracks.size
        selectTrack(nextIndex)
    }

    fun selectPreviousTrack() {
        val state = _uiState.value
        val prevIndex = if (state.currentTrackIndex == 0) {
            state.tracks.lastIndex
        } else {
            state.currentTrackIndex - 1
        }
        selectTrack(prevIndex)
    }

    fun selectTrackById(trackId: String) {
        val state = _uiState.value
        if (state.currentTrack.id == trackId) return
        val index = state.tracks.indexOfFirst { it.id == trackId }
        if (index >= 0) selectTrack(index)
    }

    private fun selectTrack(index: Int) {
        val state = _uiState.value
        val track = state.tracks.getOrNull(index) ?: return

        if (track.isLocalFile && !track.isPlayableFile) {
            _uiState.update {
                it.copy(
                    statusMessage = "${track.codec} decoder is not implemented yet — playable: " +
                        "WAV, FLAC, ALAC, stereo DSF/DFF (DoP) and SACD ISO (stereo DoP)"
                )
            }
            return
        }

        // Stop the stream before swapping the native source.
        NativeAudioEngine.setPlaying(false)
        NativeAudioEngine.stop()
        closeUsbSession()
        if (!applySource(track)) {
            val error = NativeAudioEngine.lastError()
            val message = if (error.isNotBlank()) {
                "Cannot open ${track.title} — $error"
            } else {
                "Cannot open ${track.title} — unsupported or corrupted file"
            }
            _uiState.update {
                it.copy(
                    isPlaying = false,
                    engineStarted = false,
                    engineStats = NativeAudioEngine.getStats(),
                    statusMessage = message
                )
            }
            return
        }

        val nextSampleRate = if (track.isLocalFile && track.sampleRateHz > 0) {
            track.sampleRateHz
        } else {
            state.selectedSampleRate
        }
        _uiState.update {
            it.copy(
                currentTrackIndex = index,
                selectedSampleRate = nextSampleRate,
                metadata = null,
                coverArt = null,
                statusMessage = "Loaded: ${track.title}"
            )
        }
        loadMetadataFor(track)

        if (state.engineStarted || state.isPlaying) {
            val ok = ensureEngineStarted(
                sampleRate = nextSampleRate,
                preferExclusive = state.preferExclusive
            )
            if (ok && state.isPlaying) {
                NativeAudioEngine.setPlaying(true)
            }
        }
    }

    /**
     * Opens a file chosen through the system document picker (SAF). Regular
     * Hi-Res files become one library entry; SACD ISO images are expanded into
     * one virtual track per stereo-area track. This is also the only way to
     * reach `.iso` files, which MediaStore does not index as audio.
     */
    fun importDocument(context: Context, uri: Uri) {
        appContext = context.applicationContext
        try {
            context.contentResolver.takePersistableUriPermission(
                uri,
                Intent.FLAG_GRANT_READ_URI_PERMISSION
            )
        } catch (_: Exception) {
            // The picker may not offer persistable permissions; the grant still
            // lasts for this process lifetime.
        }
        _uiState.update { it.copy(statusMessage = "Reading file…") }

        viewModelScope.launch {
            val meta = withContext(Dispatchers.IO) {
                NativeAudioEngine.readMetadata(context, uri)
            }
            if (meta == null) {
                _uiState.update {
                    it.copy(statusMessage = "Unsupported file or unreadable metadata")
                }
                return@launch
            }
            val uriString = uri.toString()
            val fallbackName = uri.lastPathSegment
                ?.substringAfterLast(':')
                ?.substringAfterLast('/')
                ?.takeIf { it.isNotBlank() }
                ?: "Audio file"

            val newTracks: List<AudioTrackItem>
            if (meta.container == "SACD ISO") {
                if (meta.sacdTracks.isEmpty()) {
                    _uiState.update {
                        it.copy(statusMessage = "SACD ISO contains no playable tracks")
                    }
                    return@launch
                }
                if (meta.sacdMultichannelOnly) {
                    _uiState.update {
                        it.copy(
                            statusMessage = "SACD ISO has no stereo area — " +
                                "multichannel-only images are not supported"
                        )
                    }
                    return@launch
                }
                val stamp = System.nanoTime()
                newTracks = meta.sacdTracks.mapIndexed { trackIndex, sacdTrack ->
                    AudioTrackItem(
                        id = "sacd-$stamp-$trackIndex",
                        title = sacdTrack.title,
                        artist = sacdTrack.performer.ifBlank {
                            meta.albumArtist.ifBlank { "Unknown artist" }
                        },
                        codec = "DSD",
                        bitDepth = 1,
                        sampleRateHz = 2_822_400,
                        contentUri = uriString,
                        durationMs = sacdTrack.durationMs,
                        isSacdIso = true,
                        sacdTrackIndex = trackIndex
                    )
                }
            } else {
                val codec = when (meta.container.uppercase(Locale.US)) {
                    "WAV" -> "WAV"
                    "FLAC" -> "FLAC"
                    "ALAC" -> "ALAC"
                    "DSF", "DFF" -> "DSD"
                    else -> meta.container.uppercase(Locale.US).ifBlank { "Audio" }
                }
                newTracks = listOf(
                    AudioTrackItem(
                        id = "doc-${System.nanoTime()}",
                        title = meta.title.ifBlank { fallbackName },
                        artist = meta.artist.ifBlank { "Unknown artist" },
                        codec = codec,
                        bitDepth = meta.bitDepth,
                        sampleRateHz = meta.sampleRate,
                        contentUri = uriString,
                        durationMs = meta.durationMs
                    )
                )
            }
            if (newTracks.isEmpty()) return@launch

            var firstIndex = -1
            _uiState.update { state ->
                // Re-opening the same URI replaces its previous entries.
                val kept = state.tracks.filterNot { it.contentUri == uriString }
                val merged = kept + newTracks
                firstIndex = merged.indexOfFirst { it.id == newTracks.first().id }
                state.copy(tracks = merged)
            }
            if (firstIndex >= 0) selectTrack(firstIndex)
        }
    }

    /**
     * Extracts the currently selected SACD ISO track to a DSF file chosen by
     * the user (SAF CreateDocument). Runs on a background thread and polls the
     * native extraction progress for the UI.
     */
    fun extractCurrentSacdTrack(context: Context, outUri: Uri) {
        val state = _uiState.value
        val track = state.currentTrack
        if (!track.isSacdIso || state.isExtracting) return
        val uriString = track.contentUri ?: return
        val trackIndex = track.sacdTrackIndex
        val title = track.title
        _uiState.update {
            it.copy(
                isExtracting = true,
                extractProgress = 0,
                statusMessage = "Extracting \"$title\" to DSF…"
            )
        }
        viewModelScope.launch {
            val progressJob = launch {
                while (isActive) {
                    val progress = NativeAudioEngine.getExtractProgress().coerceIn(0, 100)
                    _uiState.update { s ->
                        if (s.extractProgress != progress) s.copy(extractProgress = progress) else s
                    }
                    delay(120L)
                }
            }
            val error = withContext(Dispatchers.IO) {
                val appContext = context.applicationContext
                val result = NativeAudioEngine.extractSacdTrack(
                    appContext,
                    Uri.parse(uriString),
                    trackIndex,
                    outUri
                )
                if (result != null) {
                    // Do not leave a truncated/empty .dsf behind when extraction fails.
                    try {
                        appContext.contentResolver.delete(outUri, null, null)
                    } catch (_: Exception) {
                    }
                }
                result
            }
            progressJob.cancel()
            _uiState.update {
                it.copy(
                    isExtracting = false,
                    extractProgress = if (error == null) 100 else it.extractProgress,
                    statusMessage = if (error == null) {
                        "Extracted \"$title\" to DSF"
                    } else {
                        "Extract failed — $error"
                    }
                )
            }
        }
    }

    fun setSampleRate(sampleRateHz: Int) {
        val state = _uiState.value
        // Local files always play at their native sample rate.
        if (state.currentTrack.isLocalFile) return

        val wasPlaying = state.isPlaying
        _uiState.update { it.copy(selectedSampleRate = sampleRateHz) }
        if (state.engineStarted || wasPlaying) {
            val ok = ensureEngineStarted(
                sampleRate = sampleRateHz,
                preferExclusive = state.preferExclusive
            )
            if (ok && wasPlaying) {
                NativeAudioEngine.setPlaying(true)
            }
        }
    }

    fun setPreferExclusive(exclusive: Boolean) {
        val state = _uiState.value
        val wasPlaying = state.isPlaying
        _uiState.update { it.copy(preferExclusive = exclusive) }
        if (state.engineStarted || wasPlaying) {
            val ok = ensureEngineStarted(
                sampleRate = state.selectedSampleRate,
                preferExclusive = exclusive
            )
            if (ok && wasPlaying) {
                NativeAudioEngine.setPlaying(true)
            }
        }
    }

    fun setPreferUsbNativeDsd(enabled: Boolean) {
        val state = _uiState.value
        if (state.preferUsbNativeDsd == enabled) return
        val wasPlaying = state.isPlaying
        val wasStarted = state.engineStarted || wasPlaying
        _uiState.update { it.copy(preferUsbNativeDsd = enabled) }
        if (wasStarted) {
            val ok = ensureEngineStarted()
            if (ok && wasPlaying) {
                NativeAudioEngine.setPlaying(true)
            }
        }
    }

    fun setUsbNativeDsdDevice(deviceId: Int?) {
        val state = _uiState.value
        if (state.usbNativeDsdDeviceId == deviceId) return
        val wasPlaying = state.isPlaying
        val wasStarted = state.engineStarted || wasPlaying
        _uiState.update { it.copy(usbNativeDsdDeviceId = deviceId) }
        if (wasStarted && state.preferUsbNativeDsd) {
            val ok = ensureEngineStarted()
            if (ok && wasPlaying) {
                NativeAudioEngine.setPlaying(true)
            }
        }
    }

    fun setGain(gain: Float) {
        val clamped = gain.coerceIn(0f, 1f)
        NativeAudioEngine.setGain(clamped)
        _uiState.update { it.copy(gain = clamped) }
    }

    // ---------------------------------------------------------------------
    // 10-band parametric EQ (applied on the native audio thread)
    // ---------------------------------------------------------------------

    fun setEqEnabled(enabled: Boolean) {
        NativeAudioEngine.setEqEnabled(enabled)
        _uiState.update { it.copy(eq = it.eq.copy(enabled = enabled)) }
    }

    fun setEqPreampDb(db: Float) {
        val clamped = db.coerceIn(-12f, 12f)
        NativeAudioEngine.setEqPreampDb(clamped)
        _uiState.update { it.copy(eq = it.eq.copy(preampDb = clamped)) }
    }

    fun updateEqBand(index: Int, transform: (PeqBand) -> PeqBand) {
        val current = _uiState.value.eq.bands.getOrNull(index) ?: return
        val updated = transform(current)
        NativeAudioEngine.setEqBand(index, updated)
        _uiState.update { state ->
            val bands = state.eq.bands.toMutableList()
            if (index < bands.size) bands[index] = updated
            state.copy(eq = state.eq.copy(bands = bands))
        }
    }

    fun cycleEqBandType(index: Int) {
        updateEqBand(index) { it.copy(type = PeqBandType.next(it.type)) }
    }

    fun resetEq() {
        NativeAudioEngine.resetEq()
        _uiState.update { it.copy(eq = defaultPeqState()) }
    }

    fun scanLibrary(context: Context, force: Boolean = false) {
        appContext = context.applicationContext
        val state = _uiState.value
        if (state.isScanning) return
        if (!force && state.hasScanned) return

        if (!AudioLibraryScanner.hasAudioPermission(context)) {
            _uiState.update {
                it.copy(
                    libraryMessage = "Audio permission is required to scan device files"
                )
            }
            return
        }

        viewModelScope.launch {
            _uiState.update { it.copy(isScanning = true, libraryMessage = "Scanning device audio…") }
            val scanned = try {
                AudioLibraryScanner.scan(context)
            } catch (_: Exception) {
                emptyList()
            }

            // Keep files opened through SAF (SACD ISO tracks and picked files);
            // MediaStore does not index them, so a rescan must not drop them.
            val previous = _uiState.value.tracks
            val imported = previous.filter {
                it.id.startsWith("sacd-") || it.id.startsWith("doc-")
            }
            val merged = defaultSampleTracks() + imported + scanned
            val currentId = _uiState.value.currentTrack.id
            val newIndex = merged.indexOfFirst { it.id == currentId }.coerceAtLeast(0)

            _uiState.update {
                it.copy(
                    tracks = merged,
                    currentTrackIndex = newIndex,
                    isScanning = false,
                    hasScanned = true,
                    libraryMessage = if (scanned.isEmpty()) {
                        "No Hi-Res files found (FLAC, WAV, AIFF, DSD, ALAC, APE) · use Open file for SACD ISO"
                    } else {
                        "${scanned.size} Hi-Res file(s) found · WAV, FLAC, ALAC, DSF/DFF and SACD ISO playable"
                    }
                )
            }
        }
    }

    fun onAudioPermissionDenied() {
        _uiState.update {
            it.copy(libraryMessage = "Audio permission denied — cannot scan device files")
        }
    }

    override fun onCleared() {
        // Playback lifecycle is owned by PlaybackService; it stops the native
        // engine when the user stops playback or dismisses the task.
        super.onCleared()
    }
}
