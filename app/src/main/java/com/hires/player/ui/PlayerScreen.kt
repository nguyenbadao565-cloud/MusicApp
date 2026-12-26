package com.hires.player.ui

import android.Manifest
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.graphics.BitmapFactory
import android.hardware.usb.UsbManager
import android.os.Build
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.GraphicEq
import androidx.compose.material.icons.rounded.Pause
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.SkipNext
import androidx.compose.material.icons.rounded.SkipPrevious
import androidx.compose.material.icons.rounded.VolumeUp
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.FilledIconButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.core.content.ContextCompat
import com.hires.player.audio.AudioLibraryScanner
import com.hires.player.audio.AudioTrackItem
import com.hires.player.audio.PeqBandType
import com.hires.player.audio.TrackMetadata
import com.hires.player.audio.UsbDacInfo
import com.hires.player.audio.UsbDacProbe
import com.hires.player.audio.formatPeqFrequency
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.util.Locale

private val SupportedSampleRates = listOf(
    44_100, 48_000, 96_000, 192_000, 384_000, 768_000
)

@Composable
fun PlayerScreen(viewModel: PlayerViewModel) {
    val state by viewModel.uiState.collectAsState()
    val context = LocalContext.current
    var hasAudioPermission by remember {
        mutableStateOf(AudioLibraryScanner.hasAudioPermission(context))
    }

    val permissionLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.RequestMultiplePermissions()
    ) {
        val granted = AudioLibraryScanner.hasAudioPermission(context)
        hasAudioPermission = granted
        if (granted) {
            viewModel.scanLibrary(context, force = true)
        } else {
            viewModel.onAudioPermissionDenied()
        }
    }

    // System document picker (SAF): the only reliable way to open .iso files
    // and other Hi-Res files stored in folders MediaStore does not index.
    val openDocumentLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument()
    ) { uri ->
        if (uri != null) {
            viewModel.importDocument(context, uri)
        }
    }

    // Creates the destination .dsf file when the user extracts an SACD track.
    val createDsfLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.CreateDocument("audio/dsf")
    ) { uri ->
        if (uri != null) {
            viewModel.extractCurrentSacdTrack(context, uri)
        }
    }

    var usbDacs by remember { mutableStateOf<List<UsbDacInfo>>(emptyList()) }
    DisposableEffect(context) {
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(c: Context?, intent: Intent?) {
                usbDacs = UsbDacProbe.probe(context)
            }
        }
        val filter = IntentFilter().apply {
            addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
            addAction(UsbDacProbe.ACTION_USB_PERMISSION)
        }
        ContextCompat.registerReceiver(context, receiver, filter, ContextCompat.RECEIVER_EXPORTED)
        usbDacs = UsbDacProbe.probe(context)
        onDispose {
            try {
                context.unregisterReceiver(receiver)
            } catch (_: Exception) {
            }
        }
    }

    fun requestPermissionsAndScan() {
        if (AudioLibraryScanner.hasAudioPermission(context)) {
            hasAudioPermission = true
            viewModel.scanLibrary(context, force = true)
        } else {
            val permissions = buildList {
                add(AudioLibraryScanner.audioPermission())
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    add(Manifest.permission.POST_NOTIFICATIONS)
                }
            }.toTypedArray()
            permissionLauncher.launch(permissions)
        }
    }

    LaunchedEffect(hasAudioPermission) {
        if (hasAudioPermission) {
            viewModel.scanLibrary(context)
        }
    }

    // Decode the embedded cover art off the main thread (tags can hold large
    // pictures; decoding is skipped whenever the bytes are absent/unchanged).
    val coverBytes = state.coverArt
    var coverBitmap by remember { mutableStateOf<ImageBitmap?>(null) }
    LaunchedEffect(coverBytes) {
        coverBitmap = if (coverBytes == null) {
            null
        } else {
            withContext(Dispatchers.Default) {
                try {
                    BitmapFactory.decodeByteArray(coverBytes, 0, coverBytes.size)?.asImageBitmap()
                } catch (_: Exception) {
                    null
                } catch (_: OutOfMemoryError) {
                    null
                }
            }
        }
    }

    val currentTrack = state.currentTrack
    val metadata = state.metadata

    Scaffold(
        containerColor = MaterialTheme.colorScheme.background
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding)
                .verticalScroll(rememberScrollState())
                .padding(horizontal = 20.dp, vertical = 16.dp),
            verticalArrangement = Arrangement.spacedBy(16.dp)
        ) {
            // Header
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = "Hi-Res Player",
                        style = MaterialTheme.typography.headlineSmall,
                        fontWeight = FontWeight.Bold,
                        color = MaterialTheme.colorScheme.onBackground
                    )
                    Text(
                        text = state.statusMessage,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis
                    )
                }

                Surface(
                    shape = RoundedCornerShape(999.dp),
                    color = MaterialTheme.colorScheme.primaryContainer
                ) {
                    Text(
                        text = when {
                            state.engineStats.isUsbNativeDsd -> "USB NATIVE DSD"
                            state.engineStats.bitPerfect -> "BIT-PERFECT"
                            state.engineStats.eqActive && state.engineStats.sampleRate > 0 ->
                                "PEQ ACTIVE"
                            state.engineStats.dopActive && state.engineStats.sampleRate > 0 ->
                                "DoP ${state.engineStats.sampleRate / 1000}k"
                            state.engineStats.exclusiveMode -> "EXCLUSIVE"
                            else -> "AAUDIO"
                        },
                        modifier = Modifier.padding(horizontal = 12.dp, vertical = 6.dp),
                        style = MaterialTheme.typography.labelSmall,
                        fontWeight = FontWeight.Bold,
                        color = MaterialTheme.colorScheme.onPrimaryContainer
                    )
                }
            }

            // Artwork: embedded cover art when available, gradient placeholder otherwise.
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .aspectRatio(1.2f)
                    .clip(RoundedCornerShape(24.dp))
                    .background(
                        Brush.linearGradient(
                            colors = listOf(
                                MaterialTheme.colorScheme.surfaceVariant,
                                MaterialTheme.colorScheme.primaryContainer
                            )
                        )
                    ),
                contentAlignment = Alignment.Center
            ) {
                val bitmap = coverBitmap
                if (bitmap != null) {
                    Image(
                        bitmap = bitmap,
                        contentDescription = "Album art",
                        contentScale = ContentScale.Crop,
                        modifier = Modifier.fillMaxSize()
                    )
                } else {
                    Icon(
                        imageVector = Icons.Rounded.GraphicEq,
                        contentDescription = "Hi-Res Audio",
                        tint = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.size(96.dp)
                    )
                }
            }

            // Track info
            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Text(
                    text = currentTrack.title,
                    style = MaterialTheme.typography.titleLarge,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis
                )
                Text(
                    text = currentTrack.artist,
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis
                )
                Spacer(modifier = Modifier.height(4.dp))
                Row(
                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(8.dp)
                ) {
                    FormatBadge(text = currentTrack.codec)
                    FormatBadge(
                        text = when {
                            currentTrack.isDsd -> "1-bit DSD"
                            currentTrack.bitDepth > 0 -> "${currentTrack.bitDepth}-bit"
                            else -> "Hi-Res"
                        }
                    )
                    val badgeRate = if (currentTrack.isLocalFile && currentTrack.sampleRateHz > 0) {
                        currentTrack.sampleRateHz
                    } else {
                        state.selectedSampleRate
                    }
                    FormatBadge(text = formatTrackRate(currentTrack, badgeRate))
                    if (currentTrack.isSacdIso) {
                        FormatBadge(text = "SACD track ${currentTrack.sacdTrackIndex + 1}")
                    }
                }
            }

            // Tags and technical metadata read by the native metadata reader.
            if (metadata != null) {
                MetadataCard(metadata = metadata, track = currentTrack)
            }

            // SACD ISO: export the selected stereo track as a standalone DSF file.
            if (currentTrack.isSacdIso) {
                SacdExtractCard(
                    track = currentTrack,
                    isExtracting = state.isExtracting,
                    progress = state.extractProgress,
                    onExtract = { createDsfLauncher.launch(suggestDsfFileName(currentTrack)) }
                )
            }

            // Transport controls
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.Center,
                verticalAlignment = Alignment.CenterVertically
            ) {
                IconButton(
                    onClick = viewModel::selectPreviousTrack,
                    modifier = Modifier.size(56.dp)
                ) {
                    Icon(
                        imageVector = Icons.Rounded.SkipPrevious,
                        contentDescription = "Previous",
                        modifier = Modifier.size(34.dp)
                    )
                }

                Spacer(modifier = Modifier.size(16.dp))

                FilledIconButton(
                    onClick = viewModel::togglePlayPause,
                    modifier = Modifier.size(72.dp),
                    shape = CircleShape,
                    colors = IconButtonDefaults.filledIconButtonColors(
                        containerColor = MaterialTheme.colorScheme.primary,
                        contentColor = MaterialTheme.colorScheme.onPrimary
                    )
                ) {
                    Icon(
                        imageVector = if (state.isPlaying) Icons.Rounded.Pause else Icons.Rounded.PlayArrow,
                        contentDescription = if (state.isPlaying) "Pause" else "Play",
                        modifier = Modifier.size(40.dp)
                    )
                }

                Spacer(modifier = Modifier.size(16.dp))

                IconButton(
                    onClick = viewModel::selectNextTrack,
                    modifier = Modifier.size(56.dp)
                ) {
                    Icon(
                        imageVector = Icons.Rounded.SkipNext,
                        contentDescription = "Next",
                        modifier = Modifier.size(34.dp)
                    )
                }
            }

            // Gain slider
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(12.dp)
            ) {
                Icon(
                    imageVector = Icons.Rounded.VolumeUp,
                    contentDescription = "Gain",
                    tint = MaterialTheme.colorScheme.onSurfaceVariant
                )
                Slider(
                    value = state.gain,
                    onValueChange = viewModel::setGain,
                    modifier = Modifier.weight(1f)
                )
                Text(
                    text = "${(state.gain * 100).toInt()}%",
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }

            // Output settings card
            Card(
                colors = CardDefaults.cardColors(
                    containerColor = MaterialTheme.colorScheme.surface
                ),
                shape = RoundedCornerShape(16.dp)
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(16.dp),
                    verticalArrangement = Arrangement.spacedBy(12.dp)
                ) {
                    Text(
                        text = "Output Sample Rate",
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold
                    )
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(8.dp)
                    ) {
                        SupportedSampleRates.forEach { rate ->
                            FilterChip(
                                selected = !currentTrack.isLocalFile && state.selectedSampleRate == rate,
                                enabled = !currentTrack.isLocalFile,
                                onClick = { viewModel.setSampleRate(rate) },
                                label = {
                                    Text(
                                        text = formatShortRate(rate),
                                        style = MaterialTheme.typography.labelSmall
                                    )
                                }
                            )
                        }
                    }
                    Text(
                        text = if (currentTrack.isLocalFile) {
                            "Playing local files at their native sample rate"
                        } else {
                            "Applied to the built-in reference tone"
                        },
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )

                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text(
                                text = "Exclusive Mode",
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.Medium
                            )
                            Text(
                                text = "Bypass system mixer when supported (required for bit-perfect)",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant
                            )
                        }
                        Switch(
                            checked = state.preferExclusive,
                            onCheckedChange = viewModel::setPreferExclusive
                        )
                    }
                }
            }

            // 10-band parametric EQ card (DSP on the native audio thread)
            PeqCard(
                state = state,
                isDsdSource = currentTrack.isDsd,
                onToggle = viewModel::setEqEnabled,
                onPreamp = viewModel::setEqPreampDb,
                onBand = viewModel::updateEqBand,
                onCycleType = viewModel::cycleEqBandType,
                onReset = viewModel::resetEq
            )

            // Hi-Res library card
            Card(
                colors = CardDefaults.cardColors(
                    containerColor = MaterialTheme.colorScheme.surface
                ),
                shape = RoundedCornerShape(16.dp)
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(16.dp),
                    verticalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text(
                                text = "Hi-Res Library",
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold
                            )
                            Text(
                                text = state.libraryMessage,
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant
                            )
                        }
                        if (state.isScanning) {
                            CircularProgressIndicator(modifier = Modifier.size(24.dp))
                        } else {
                            TextButton(onClick = { requestPermissionsAndScan() }) {
                                Text(if (hasAudioPermission) "Rescan" else "Grant & Scan")
                            }
                        }
                    }

                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        TextButton(
                            onClick = { openDocumentLauncher.launch(arrayOf("*/*")) }
                        ) {
                            Text("Open file…")
                        }
                        Text(
                            text = "Pick FLAC, WAV, M4A, DSF/DFF or an SACD .iso image",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                    }

                    if (state.libraryTracks.isNotEmpty()) {
                        state.libraryTracks.forEach { track ->
                            LibraryTrackRow(
                                track = track,
                                selected = currentTrack.id == track.id,
                                onClick = { viewModel.selectTrackById(track.id) }
                            )
                        }
                    }
                }
            }

            // Native engine stats card
            Card(
                colors = CardDefaults.cardColors(
                    containerColor = MaterialTheme.colorScheme.surface
                ),
                shape = RoundedCornerShape(16.dp)
            ) {
                val stats = state.engineStats
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(16.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp)
                ) {
                    Text(
                        text = "Native Oboe / AAudio Diagnostics",
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold
                    )
                    StatRow(
                        "Source",
                        when {
                            !stats.sourceLoaded -> "Reference tone"
                            stats.isUsbNativeDsd -> "${stats.codecName} file (USB Native DSD)"
                            stats.dopActive -> "${stats.codecName} file (DoP transport)"
                            else -> "${stats.codecName} file"
                        }
                    )
                    StatRow(
                        "Bit-perfect",
                        when {
                            !stats.sourceLoaded -> "— (reference tone)"
                            stats.isUsbNativeDsd ->
                                "Yes (USB Native DSD · isochronous RAW_DATA · PEQ bypassed)"
                            stats.bitPerfect ->
                                "Yes (exclusive · native format · unity gain · PEQ bypassed)"
                            stats.eqActive -> "No — 10-band PEQ active"
                            !stats.exclusiveMode && state.preferExclusive ->
                                "No — device granted shared mode"
                            !stats.exclusiveMode -> "No — exclusive mode is off"
                            state.gain < 1f -> "No — gain ${(state.gain * 100).toInt()}% (needs 100%)"
                            stats.isFloatPcm -> "No — 32-bit/float source uses Float output"
                            else -> "No — output format fallback"
                        }
                    )
                    StatRow(
                        "10-band PEQ",
                        when {
                            stats.dopActive || stats.isUsbNativeDsd -> "Bypassed for DSD/DoP"
                            stats.eqActive -> "Active (not bit-perfect)"
                            stats.eqEnabled -> "On (flat — bypassed)"
                            else -> "Off"
                        }
                    )
                    if (stats.isUsbNativeDsd) {
                        StatRow(
                            "USB Native DSD",
                            if (stats.sampleRate > 0) {
                                "${dsdRateLabel(stats.sourceSampleRate)} → " +
                                    "${stats.usbDsdPackingName} @ ${stats.sampleRate} Hz USB"
                            } else {
                                "Not open"
                            }
                        )
                    } else if (stats.dopActive) {
                        StatRow(
                            "DoP Transport",
                            if (stats.sampleRate > 0) {
                                "${dsdRateLabel(stats.sourceSampleRate)} → 24-bit I24 @ ${stats.sampleRate} Hz"
                            } else {
                                "Not open"
                            }
                        )
                    }
                    StatRow("Output Rate", if (stats.sampleRate > 0) "${stats.sampleRate} Hz" else "Idle")
                    StatRow(
                        "Source Rate",
                        if (stats.sourceSampleRate > 0) "${stats.sourceSampleRate} Hz" else "—"
                    )
                    StatRow("Channels", if (stats.channelCount > 0) "${stats.channelCount} ch" else "—")
                    StatRow(
                        "PCM Format",
                        when {
                            stats.sampleRate <= 0 -> "—"
                            stats.isUsbNativeDsd -> "Native DSD (${stats.usbDsdPackingName})"
                            stats.dopActive -> "PCM I24 (DoP frames)"
                            stats.isInt32Pcm -> "PCM_I32 (${stats.bitDepth}-bit integer source)"
                            stats.isFloatPcm -> "P_FLOAT (Float32, from ${stats.bitDepth}-bit ${stats.codecName})"
                            stats.bitDepth <= 16 -> "PCM_I16 (${stats.bitDepth}-bit source)"
                            else -> "PCM_I24 (${stats.bitDepth}-bit source)"
                        }
                    )
                    StatRow("Burst / Buffer", "${stats.framesPerBurst} / ${stats.bufferSizeInFrames} frames")
                    StatRow("XRuns (underruns)", "${stats.xRunCount}")
                    if (stats.durationMs > 0) {
                        StatRow(
                            "Position",
                            "${formatPosition(stats.positionMs)} / ${formatPosition(stats.durationMs)}"
                        )
                    }
                }
            }

            // USB DAC card
            Card(
                colors = CardDefaults.cardColors(
                    containerColor = MaterialTheme.colorScheme.surface
                ),
                shape = RoundedCornerShape(16.dp)
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(16.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp)
                ) {
                    Text(
                        text = "USB DAC",
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold
                    )
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text(
                                text = "Direct USB Native DSD",
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.Medium
                            )
                            Text(
                                text = "DSD64/128/256 via USB Host API (UAC2 RAW_DATA); off = AAudio DoP",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant
                            )
                        }
                        Switch(
                            checked = state.preferUsbNativeDsd,
                            onCheckedChange = { viewModel.setPreferUsbNativeDsd(it) }
                        )
                    }
                    if (usbDacs.isEmpty()) {
                        Text(
                            text = "No USB audio device detected. Connect a DAC via USB-C or an OTG adapter.",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                    } else {
                        usbDacs.forEach { dac ->
                            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                    verticalAlignment = Alignment.CenterVertically
                                ) {
                                    Column(modifier = Modifier.weight(1f)) {
                                        Text(
                                            text = dac.name,
                                            style = MaterialTheme.typography.bodyMedium,
                                            fontWeight = FontWeight.Medium
                                        )
                                        Text(
                                            text = dac.descriptor,
                                            style = MaterialTheme.typography.bodySmall,
                                            color = MaterialTheme.colorScheme.onSurfaceVariant
                                        )
                                    }
                                    if (!dac.hasPermission) {
                                        TextButton(
                                            onClick = {
                                                UsbDacProbe.requestAccess(context, dac.deviceId)
                                            }
                                        ) {
                                            Text("Grant access")
                                        }
                                    } else if (dac.nativeDsdSupported) {
                                        val selected =
                                            state.usbNativeDsdDeviceId == dac.deviceId
                                        TextButton(
                                            onClick = {
                                                viewModel.setUsbNativeDsdDevice(
                                                    if (selected) null else dac.deviceId
                                                )
                                            }
                                        ) {
                                            Text(
                                                if (selected) "Native DSD selected"
                                                else "Use Native DSD"
                                            )
                                        }
                                    }
                                }
                                if (dac.hasPermission && dac.nativeDsdSupported) {
                                    Text(
                                        text = "Native DSD (UAC2 RAW_DATA) detected — enable Direct USB Native DSD above.",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant
                                    )
                                }
                                if (!dac.hasPermission) {
                                    Text(
                                        text = "Grant USB access to inspect the DAC's advertised PCM formats.",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant
                                    )
                                } else if (dac.formats.isEmpty()) {
                                    Text(
                                        text = "Audio interface found (no UAC1/UAC2 PCM format descriptor parsed).",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant
                                    )
                                } else {
                                    dac.formats.forEach { format ->
                                        Text(
                                            text = "• $format",
                                            style = MaterialTheme.typography.bodySmall,
                                            color = MaterialTheme.colorScheme.onSurfaceVariant
                                        )
                                    }
                                }
                            }
                        }
                    }
                    Text(
                        text = "AAudio output sends DSD as DoP (DSD over PCM, 24-bit) in exclusive mode. " +
                            "With Direct USB Native DSD enabled, the engine claims the UAC2 RAW_DATA " +
                            "interface through UsbManager and streams DSD_U32 words over isochronous USB " +
                            "endpoints (DSD64/128/256), bypassing AAudio entirely.",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            }
        }
    }
}

@Composable
private fun MetadataCard(metadata: TrackMetadata, track: AudioTrackItem) {
    val rows = buildList {
        if (metadata.container.isNotBlank()) add("Container" to metadata.container)
        if (metadata.album.isNotBlank()) add("Album" to metadata.album)
        if (metadata.albumArtist.isNotBlank()) add("Album artist" to metadata.albumArtist)
        if (metadata.composer.isNotBlank()) add("Composer" to metadata.composer)
        if (metadata.genre.isNotBlank()) add("Genre" to metadata.genre)
        if (metadata.date.isNotBlank()) add("Date" to metadata.date)
        if (metadata.trackNumber.isNotBlank()) add("Track" to metadata.trackNumber)
        if (metadata.discNumber.isNotBlank()) add("Disc" to metadata.discNumber)
        if (metadata.publisher.isNotBlank()) add("Publisher" to metadata.publisher)
        if (metadata.copyright.isNotBlank()) add("Copyright" to metadata.copyright)
        if (metadata.isrc.isNotBlank()) add("ISRC" to metadata.isrc)
        if (metadata.sampleRate > 0) {
            val rate = if (metadata.bitDepth == 1 && metadata.sampleRate > 100_000) {
                "${metadata.sampleRate} Hz (${dsdRateLabel(metadata.sampleRate)})"
            } else {
                formatSampleRate(metadata.sampleRate)
            }
            add("Audio" to rate)
        }
        if (metadata.channels > 0) add("Channels" to "${metadata.channels} ch")
        if (metadata.bitDepth > 0) add("Bit depth" to "${metadata.bitDepth}-bit")
        val durationMs = if (track.durationMs > 0) track.durationMs else metadata.durationMs
        if (durationMs > 0) add("Duration" to formatPosition(durationMs))
        if (metadata.sacdTrackCount > 0) {
            add("SACD tracks" to "${metadata.sacdTrackCount} (stereo area)")
        }
        if (metadata.comment.isNotBlank()) add("Comment" to metadata.comment)
    }
    if (rows.isEmpty()) return
    Card(
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.surface
        ),
        shape = RoundedCornerShape(16.dp)
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp)
        ) {
            Text(
                text = "Track Metadata",
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold
            )
            rows.forEach { (label, value) ->
                StatRow(label = label, value = value)
            }
        }
    }
}

@Composable
private fun SacdExtractCard(
    track: AudioTrackItem,
    isExtracting: Boolean,
    progress: Int,
    onExtract: () -> Unit
) {
    Card(
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.surface
        ),
        shape = RoundedCornerShape(16.dp)
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp)
        ) {
            Text(
                text = "SACD ISO",
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold
            )
            Text(
                text = "Export track ${track.sacdTrackIndex + 1} as a standard .dsf file " +
                    "(2.8 MHz 1-bit stereo, ID3v2.4 tags from the disc).",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                if (isExtracting) {
                    CircularProgressIndicator(
                        modifier = Modifier.size(18.dp),
                        strokeWidth = 2.dp
                    )
                    Text(
                        text = "Extracting… $progress%",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                } else {
                    TextButton(onClick = onExtract) {
                        Text("Extract track to DSF…")
                    }
                }
            }
        }
    }
}

private fun suggestDsfFileName(track: AudioTrackItem): String {
    val safe = track.title
        .map { ch -> if (ch.code < 32 || ch in "\\/:*?\"<>|") '_' else ch }
        .joinToString("")
        .trim()
        .trim('.')
        .take(80)
        .ifBlank { "track-${track.sacdTrackIndex + 1}" }
    return "$safe.dsf"
}

@Composable
private fun PeqCard(
    state: PlayerUiState,
    isDsdSource: Boolean,
    onToggle: (Boolean) -> Unit,
    onPreamp: (Float) -> Unit,
    onBand: (Int, (com.hires.player.audio.PeqBand) -> com.hires.player.audio.PeqBand) -> Unit,
    onCycleType: (Int) -> Unit,
    onReset: () -> Unit
) {
    val eq = state.eq
    Card(
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.surface
        ),
        shape = RoundedCornerShape(16.dp)
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp)
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = "10-band Parametric EQ",
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold
                    )
                    Text(
                        text = "Native DSP on the audio thread · any active band or preamp disables bit-perfect",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
                Switch(checked = eq.enabled, onCheckedChange = onToggle)
            }

            if (isDsdSource) {
                Text(
                    text = "DSD/DoP is bypassed: the PEQ never modifies DSD sample words.",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                Text(
                    text = "Preamp",
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
                Slider(
                    value = eq.preampDb.coerceIn(-12f, 12f),
                    onValueChange = onPreamp,
                    valueRange = -12f..12f,
                    enabled = eq.enabled,
                    modifier = Modifier.weight(1f)
                )
                Text(
                    text = String.format(Locale.US, "%+.1f dB", eq.preampDb),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }

            eq.bands.forEachIndexed { index, band ->
                Column(verticalArrangement = Arrangement.spacedBy(0.dp)) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp)
                    ) {
                        Text(
                            text = formatPeqFrequency(band.freqHz),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.Medium,
                            modifier = Modifier.weight(0.9f)
                        )
                        TextButton(
                            onClick = { onCycleType(index) },
                            enabled = eq.enabled
                        ) {
                            Text(
                                text = PeqBandType.label(band.type),
                                style = MaterialTheme.typography.labelSmall
                            )
                        }
                        Box(
                            modifier = Modifier.weight(0.7f),
                            contentAlignment = Alignment.CenterStart
                        ) {
                            Switch(
                                checked = band.enabled,
                                onCheckedChange = { enabled ->
                                    onBand(index) { it.copy(enabled = enabled) }
                                },
                                enabled = eq.enabled
                            )
                        }
                        Text(
                            text = String.format(Locale.US, "%+.1f dB", band.gainDb),
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                    }
                    Slider(
                        value = band.gainDb.coerceIn(-12f, 12f),
                        onValueChange = { gain ->
                            onBand(index) { it.copy(gainDb = gain) }
                        },
                        valueRange = -12f..12f,
                        enabled = eq.enabled && band.enabled
                    )
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.End
            ) {
                TextButton(onClick = onReset) {
                    Text("Reset EQ")
                }
            }
        }
    }
}

@Composable
private fun LibraryTrackRow(
    track: AudioTrackItem,
    selected: Boolean,
    onClick: () -> Unit
) {
    val container = if (selected) {
        MaterialTheme.colorScheme.primaryContainer
    } else {
        MaterialTheme.colorScheme.surfaceVariant
    }
    val titleColor = if (selected) {
        MaterialTheme.colorScheme.onPrimaryContainer
    } else {
        MaterialTheme.colorScheme.onSurface
    }

    Surface(
        shape = RoundedCornerShape(12.dp),
        color = container,
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(12.dp))
            .clickable(onClick = onClick)
    ) {
        Column(
            modifier = Modifier.padding(horizontal = 12.dp, vertical = 10.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp)
        ) {
            Text(
                text = track.title,
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.Medium,
                color = titleColor,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp)
            ) {
                Text(
                    text = track.artist,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f)
                )
                FormatBadge(text = track.codec)
                if (track.isDsd) {
                    FormatBadge(text = "1-bit DSD")
                } else if (track.bitDepth > 0) {
                    FormatBadge(text = "${track.bitDepth}-bit")
                }
                if (track.sampleRateHz > 0) {
                    FormatBadge(text = formatTrackRate(track, track.sampleRateHz))
                }
            }
            if (!track.isPlayableFile) {
                Text(
                    text = "Not playable yet — supported: WAV, FLAC, ALAC, stereo DSF/DFF and SACD ISO (DoP)",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
        }
    }
}

@Composable
private fun FormatBadge(text: String) {
    Surface(
        shape = RoundedCornerShape(6.dp),
        color = MaterialTheme.colorScheme.surfaceVariant
    ) {
        Text(
            text = text,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant
        )
    }
}

@Composable
private fun StatRow(label: String, value: String) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.SpaceBetween
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant
        )
        Text(
            text = value,
            style = MaterialTheme.typography.bodySmall,
            fontWeight = FontWeight.Medium,
            color = MaterialTheme.colorScheme.onSurface,
            maxLines = 2,
            overflow = TextOverflow.Ellipsis
        )
    }
}

private fun formatSampleRate(hz: Int): String =
    String.format(Locale.US, "%.1f kHz", hz / 1000.0)

private fun formatTrackRate(track: AudioTrackItem, fallbackRate: Int): String {
    if (track.isLocalFile) {
        if (track.isDsd) {
            val label = dsdRateLabel(track.sampleRateHz)
            return if (track.sampleRateHz > 0) {
                String.format(Locale.US, "%s · %.1f MHz", label, track.sampleRateHz / 1_000_000.0)
            } else {
                label
            }
        }
        return if (track.sampleRateHz > 0) formatSampleRate(track.sampleRateHz) else "—"
    }
    return formatSampleRate(fallbackRate)
}

private fun dsdRateLabel(hz: Int): String = when (hz) {
    2_822_400 -> "DSD64"
    5_644_800 -> "DSD128"
    11_289_600 -> "DSD256"
    22_579_200 -> "DSD512"
    else -> "DSD"
}

private fun formatShortRate(hz: Int): String = when (hz) {
    44_100 -> "44.1k"
    48_000 -> "48k"
    96_000 -> "96k"
    192_000 -> "192k"
    384_000 -> "384k"
    768_000 -> "768k"
    else -> "${hz / 1000}k"
}

private fun formatPosition(ms: Long): String {
    val totalSeconds = (ms / 1000).coerceAtLeast(0)
    val minutes = totalSeconds / 60
    val seconds = totalSeconds % 60
    return String.format(Locale.US, "%d:%02d", minutes, seconds)
}
