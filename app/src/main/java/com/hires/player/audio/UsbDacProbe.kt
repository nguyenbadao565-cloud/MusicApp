package com.hires.player.audio

import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbInterface
import android.hardware.usb.UsbManager
import android.os.Build
import java.io.Closeable
import java.util.Locale

/** Native DSD wire packing, matching hires::UsbDsdPacking in usb_audio_host.h. */
object UsbDsdPacking {
    const val U32_BE = 0
    const val U32_LE = 1
    const val U16_BE = 2
    const val U16_LE = 3
    const val U8 = 4
}

/** One UAC1/UAC2 AudioStreaming alternate setting with an ISO OUT endpoint. */
data class UsbAudioAltSetting(
    val interfaceNumber: Int,
    val altSetting: Int,
    val endpointAddress: Int,
    val maxPacketSize: Int,
    val interval: Int,
    val uacVersion: Int,
    val formatType: Int,
    val formatBits: Long,
    val channels: Int,
    val subslotBytes: Int,
    val bitResolution: Int,
    val clockSourceId: Int,
    val controlInterface: Int,
    val samplingFreqControl: Boolean,
    val rates: List<Int> = emptyList(),
    val minRate: Int = 0,
    val maxRate: Int = 0,
    val isPcm: Boolean = false,
    val isFloat: Boolean = false,
    val isRawData: Boolean = false
) {
    fun supportsRate(rate: Int): Boolean {
        if (rate <= 0) return false
        if (rates.isNotEmpty()) return rates.contains(rate)
        if (minRate > 0 && maxRate > 0) return rate in minRate..maxRate
        return true // UAC2 rates are verified at runtime through the Clock Source
    }
}

/** Selected UAC2 native-DSD alternate setting for a specific DSD rate. */
data class UsbNativeDsdPlan(
    val deviceId: Int,
    val interfaceNumber: Int,
    val altSetting: Int,
    val endpointAddress: Int,
    val maxPacketSize: Int,
    val interval: Int,
    val uacVersion: Int,
    val clockSourceId: Int,
    val controlInterface: Int,
    val samplingFreqControl: Boolean,
    val packing: Int,
    val channels: Int,
    val usbSampleRate: Int,
    val dsdRate: Int
) {
    val packingName: String get() = dsdPackingName(packing)
}

/**
 * Holds the UsbManager connection + claimed AudioStreaming interface while the
 * native usbfs isochronous transport is streaming. Close after stopping audio.
 */
class UsbNativeDsdSession internal constructor(
    private val connection: UsbDeviceConnection,
    private val usbInterface: UsbInterface?,
    val plan: UsbNativeDsdPlan
) : Closeable {
    private var closed = false

    val fd: Int get() = connection.fileDescriptor

    override fun close() {
        if (closed) return
        closed = true
        if (usbInterface != null) {
            try {
                connection.releaseInterface(usbInterface)
            } catch (_: Exception) {
            }
        }
        try {
            connection.close()
        } catch (_: Exception) {
        }
    }
}

/** Informational snapshot of an attached USB audio device (DAC / dongle). */
data class UsbDacInfo(
    val deviceId: Int,
    val name: String,
    val vendorId: Int,
    val productId: Int,
    val hasPermission: Boolean,
    val formats: List<String>,
    val altSettings: List<UsbAudioAltSetting> = emptyList()
) {
    val descriptor: String
        get() = String.format(Locale.US, "%04x:%04x", vendorId, productId)

    val nativeDsdSupported: Boolean
        get() = altSettings.any {
            it.isRawData && it.endpointAddress != 0 && it.channels == 2 && it.uacVersion >= 2
        }

    fun planForDsd(dsdRate: Int): UsbNativeDsdPlan? =
        UsbDacProbe.planForDsd(deviceId, altSettings, dsdRate)
}

/**
 * Detects USB audio class devices, parses their raw UAC1 / UAC2 descriptors
 * (PCM, Float, Native DSD RAW_DATA alternate settings) and, for Native DSD,
 * opens a UsbManager connection/claim that the native USB Audio Host module
 * streams through via usbfs isochronous transfers.
 */
object UsbDacProbe {

    const val ACTION_USB_PERMISSION = "com.hires.player.ACTION_USB_PERMISSION"

    fun probe(context: Context): List<UsbDacInfo> {
        val usbManager = context.applicationContext
            .getSystemService(Context.USB_SERVICE) as? UsbManager ?: return emptyList()
        val devices = try {
            usbManager.deviceList.values.toList()
        } catch (_: Exception) {
            emptyList()
        }
        return devices.filter { isUsbAudioDevice(it) }.map { device ->
            val hasPermission = try {
                usbManager.hasPermission(device)
            } catch (_: Exception) {
                false
            }
            var formats: List<String> = emptyList()
            var alts: List<UsbAudioAltSetting> = emptyList()
            if (hasPermission) {
                var connection: UsbDeviceConnection? = null
                try {
                    connection = usbManager.openDevice(device)
                    val raw = connection?.rawDescriptors
                    if (raw != null) {
                        alts = parseAudioAlts(raw, connection)
                        formats = formatLabels(alts)
                    }
                } catch (_: Exception) {
                    // Descriptor parsing is best-effort only.
                } finally {
                    try {
                        connection?.close()
                    } catch (_: Exception) {
                    }
                }
            }
            UsbDacInfo(
                deviceId = device.deviceId,
                name = device.productName?.takeIf { it.isNotBlank() } ?: device.deviceName,
                vendorId = device.vendorId,
                productId = device.productId,
                hasPermission = hasPermission,
                formats = formats,
                altSettings = alts
            )
        }
    }

    /** Asks the system to show the standard USB permission dialog for [deviceId]. */
    fun requestAccess(context: Context, deviceId: Int): Boolean {
        val appContext = context.applicationContext
        val usbManager = appContext.getSystemService(Context.USB_SERVICE) as? UsbManager ?: return false
        val device = try {
            usbManager.deviceList.values.firstOrNull { it.deviceId == deviceId }
        } catch (_: Exception) {
            null
        } ?: return false

        val intent = Intent(ACTION_USB_PERMISSION).setPackage(appContext.packageName)
        val mutableFlag = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            PendingIntent.FLAG_MUTABLE
        } else {
            0
        }
        val flags = PendingIntent.FLAG_UPDATE_CURRENT or mutableFlag
        return try {
            val pendingIntent = PendingIntent.getBroadcast(appContext, deviceId, intent, flags)
            usbManager.requestPermission(device, pendingIntent)
            true
        } catch (_: Exception) {
            false
        }
    }

    /**
     * Opens the first permitted USB DAC that exposes a UAC2 native-DSD
     * alternate setting for [dsdRate] (raw DSD bit rate, e.g. 2822400 /
     * 5644800 / 11289600). Prefers [preferredDeviceId] when given. The caller
     * owns the returned session and must close it after stopping the engine.
     */
    fun openNativeDsdSession(
        context: Context,
        dsdRate: Int,
        preferredDeviceId: Int? = null
    ): UsbNativeDsdSession? {
        val appContext = context.applicationContext
        val usbManager = appContext.getSystemService(Context.USB_SERVICE) as? UsbManager ?: return null
        val audioDevices = try {
            usbManager.deviceList.values.filter { isUsbAudioDevice(it) }
        } catch (_: Exception) {
            return null
        }
        val ordered = if (preferredDeviceId != null) {
            audioDevices.sortedBy { if (it.deviceId == preferredDeviceId) 0 else 1 }
        } else {
            audioDevices
        }
        for (device in ordered) {
            val granted = try {
                usbManager.hasPermission(device)
            } catch (_: Exception) {
                false
            }
            if (!granted) continue
            val connection = try {
                usbManager.openDevice(device)
            } catch (_: Exception) {
                null
            } ?: continue
            var claimedInterface: UsbInterface? = null
            try {
                val raw = connection.rawDescriptors ?: continue
                val alts = parseAudioAlts(raw, connection)
                val plan = selectNativeDsdPlan(device.deviceId, alts, dsdRate) ?: continue
                val usbInterface = (0 until device.interfaceCount)
                    .map { device.getInterface(it) }
                    .firstOrNull {
                        it.interfaceClass == UsbConstants.USB_CLASS_AUDIO &&
                            it.interfaceSubClass == USB_SUBCLASS_AUDIOSTREAMING &&
                            it.id == plan.interfaceNumber
                    } ?: continue
                if (!connection.claimInterface(usbInterface, true)) continue
                claimedInterface = usbInterface
                return UsbNativeDsdSession(connection, usbInterface, plan)
            } catch (_: Exception) {
                // Try the next attached DAC.
            } finally {
                if (claimedInterface == null) {
                    try {
                        connection.close()
                    } catch (_: Exception) {
                    }
                }
            }
        }
        return null
    }

    private fun isUsbAudioDevice(device: UsbDevice): Boolean {
        if (device.deviceClass == UsbConstants.USB_CLASS_AUDIO) return true
        return try {
            (0 until device.interfaceCount).any { i ->
                device.getInterface(i).interfaceClass == UsbConstants.USB_CLASS_AUDIO
            }
        } catch (_: Exception) {
            false
        }
    }

    // ---------------------------------------------------------------------
    // Descriptor parsing (mirrors hires::parseUsbAudioDescriptors in C++)
    // ---------------------------------------------------------------------

    private class AltBuilder {
        var interfaceNumber = 0
        var altSetting = 0
        var uac2Hint = false
        var formatType = 0
        var formatBits = 0L
        var channels = 0
        var subslot = 0
        var bitRes = 0
        var endpoint = 0
        var maxPacket = 0
        var interval = 1
        var samplingFreq = false
        val rates = mutableListOf<Int>()
        var minRate = 0
        var maxRate = 0
    }

    private fun parseAudioAlts(
        raw: ByteArray,
        connection: UsbDeviceConnection?
    ): List<UsbAudioAltSetting> {
        val parsed = parseAudioAlts(raw)
        if (connection == null) return parsed
        val keys = parsed.asSequence()
            .filter { it.uacVersion >= 2 && it.clockSourceId > 0 }
            .map { it.controlInterface to it.clockSourceId }
            .distinct()
            .toList()
        if (keys.isEmpty()) return parsed
        val queried = mutableMapOf<Pair<Int, Int>, Uac2RateInfo>()
        for ((iface, clockId) in keys) {
            val info = queryUac2SampleRates(connection, iface, clockId) ?: continue
            queried[iface to clockId] = info
        }
        if (queried.isEmpty()) return parsed
        return parsed.map { alt ->
            val info = queried[alt.controlInterface to alt.clockSourceId] ?: return@map alt
            alt.copy(
                rates = if (alt.rates.isEmpty()) info.rates else alt.rates,
                minRate = if (alt.minRate == 0) info.minRate else alt.minRate,
                maxRate = if (alt.maxRate == 0) info.maxRate else alt.maxRate
            )
        }
    }

    private fun parseAudioAlts(raw: ByteArray): List<UsbAudioAltSetting> {
        var uacVersion = 0
        var controlInterface = -1
        var clockId = 0
        var clockRateId = 0
        var clockControlInterface = -1
        var currentInterface = -1
        var currentProtocol = 0
        var inAc = false
        var inAs = false
        var pending: AltBuilder? = null
        val builders = mutableListOf<AltBuilder>()

        fun flush() {
            val p = pending
            if (inAs && p != null && p.endpoint != 0) builders.add(p)
            pending = null
        }

        var i = 0
        while (i + 2 <= raw.size) {
            val len = u8(raw, i)
            if (len < 2 || i + len > raw.size) break
            val type = u8(raw, i + 1)
            when (type) {
                0x04 -> { // Interface descriptor
                    if (len >= 9) {
                        flush()
                        currentInterface = u8(raw, i + 2)
                        val alt = u8(raw, i + 3)
                        val ifaceClass = u8(raw, i + 5)
                        val ifaceSub = u8(raw, i + 6)
                        currentProtocol = u8(raw, i + 7)
                        inAc = ifaceClass == UsbConstants.USB_CLASS_AUDIO && ifaceSub == 0x01
                        inAs = ifaceClass == UsbConstants.USB_CLASS_AUDIO &&
                            ifaceSub == USB_SUBCLASS_AUDIOSTREAMING && alt > 0
                        if (inAc) controlInterface = currentInterface
                        if (inAs) {
                            val p = AltBuilder()
                            p.interfaceNumber = currentInterface
                            p.altSetting = alt
                            if (currentProtocol == 0x20) {
                                p.uac2Hint = true
                                uacVersion = 2
                            }
                            pending = p
                        }
                    }
                }

                0x24 -> { // Class-specific AC / AS interface descriptor
                    if (len >= 4) {
                        val subtype = u8(raw, i + 2)
                        if (inAc) {
                            if (subtype == 0x01 && len >= 5) {
                                val bcd = le16(raw, i + 3)
                                if (bcd >= 0x0200) uacVersion = 2
                                else if (uacVersion == 0) uacVersion = 1
                                controlInterface = currentInterface
                            } else if (subtype == 0x0A && len >= 8) {
                                // UAC2 Clock Source: bClockID +3, bmControls +5.
                                val id = u8(raw, i + 3)
                                val controls = u8(raw, i + 5)
                                if (id > 0) {
                                    if (clockId == 0) {
                                        clockId = id
                                        clockControlInterface = currentInterface
                                    }
                                    if ((controls and 0x01) != 0 && clockRateId == 0) {
                                        clockRateId = id
                                        clockControlInterface = currentInterface
                                    }
                                }
                            }
                        } else if (inAs) {
                            val p = pending
                            if (p != null) {
                                val uac2 = currentProtocol == 0x20 || p.uac2Hint
                                if (subtype == 0x01) { // AS_GENERAL
                                    if (uac2 && len >= 11) {
                                        val formatType = u8(raw, i + 5)
                                        val formats = le32(raw, i + 6)
                                        val channels = u8(raw, i + 10)
                                        if (formatType > 0) p.formatType = formatType
                                        p.formatBits = p.formatBits or formats
                                        if (channels > 0) p.channels = channels
                                    } else if (!uac2 && len >= 7) {
                                        val tag = le16(raw, i + 5)
                                        if (tag == 1) {
                                            p.formatType = 1
                                            p.formatBits = 1L
                                        }
                                    }
                                } else if (subtype == 0x02) { // FORMAT_TYPE
                                    val formatType = u8(raw, i + 3)
                                    if (uac2) {
                                        // UAC2 Format Type I: bLength=6,
                                        // bFormatType +3, bSubslotSize +4,
                                        // bBitResolution +5. bmFormats and
                                        // channel count live in AS_GENERAL.
                                        if (formatType == 1 && len >= 6) {
                                            val subslot = u8(raw, i + 4)
                                            val bits = u8(raw, i + 5)
                                            if (subslot in 1..4) p.subslot = subslot
                                            if (bits in 1..32) p.bitRes = bits
                                            p.formatType = 1
                                        } else if (formatType == 4 && len >= 4) {
                                            p.formatType = 4
                                            if (p.subslot <= 0) p.subslot = 4
                                            if (p.bitRes <= 0) p.bitRes = 32
                                        }
                                    } else if (formatType == 1 && len >= 8) {
                                        val channels = u8(raw, i + 4)
                                        val subslot = u8(raw, i + 5)
                                        val bits = u8(raw, i + 6)
                                        val freqType = u8(raw, i + 7)
                                        if (channels in 1..8 && subslot in 1..4 && bits in 1..32) {
                                            p.formatType = 1
                                            p.formatBits = 1L
                                            p.channels = channels
                                            p.subslot = subslot
                                            p.bitRes = bits
                                            if (freqType == 0 && len >= 14) {
                                                p.minRate = le24(raw, i + 8)
                                                p.maxRate = le24(raw, i + 11)
                                            } else if (freqType in 1..16 && len >= 8 + freqType * 3) {
                                                for (k in 0 until freqType) {
                                                    val rate = le24(raw, i + 8 + k * 3)
                                                    if (rate > 0) p.rates.add(rate)
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                0x05 -> { // Endpoint descriptor
                    val p = pending
                    if (inAs && p != null && len >= 7) {
                        val addr = u8(raw, i + 2)
                        val attrs = u8(raw, i + 3)
                        val maxPacket = le16(raw, i + 4) and 0x07FF
                        val interval = u8(raw, i + 6)
                        val isOut = (addr and 0x80) == 0
                        val isIso = (attrs and 0x03) == 0x01
                        if (isOut && isIso && maxPacket > 0) {
                            p.endpoint = addr
                            p.maxPacket = maxPacket
                            p.interval = if (interval > 0) interval else 1
                        }
                    }
                }

                0x25 -> { // Class-specific AS isochronous audio data endpoint
                    val p = pending
                    if (inAs && p != null && len >= 4 && u8(raw, i + 2) == 0x01 &&
                        currentProtocol != 0x20 && !p.uac2Hint
                    ) {
                        // UAC1 bmAttributes bit 0 = SAMPLING_FREQ_CONTROL.
                        p.samplingFreq = (u8(raw, i + 3) and 0x01) != 0
                    }
                }
            }
            i += len
        }
        flush()

        val version = if (uacVersion >= 2) 2 else 1
        val out = mutableListOf<UsbAudioAltSetting>()
        for (p in builders) {
            var isRaw = false
            var isPcm = false
            var isFloat = false
            var formatType = p.formatType
            var bits = p.formatBits
            if (version >= 2) {
                if (formatType == 1) {
                    if (bits == 0x1FL && p.subslot == 4 && p.bitRes == 32) {
                        isRaw = true // non-conformant RAW_DATA bitmap quirk
                    } else if ((bits and 0x80000000L) != 0L) {
                        isRaw = true
                    }
                }
                if (formatType == 4) isRaw = true
                if (!isRaw) {
                    if (bits == 0L) bits = 1L
                    isPcm = (bits and 0x01L) != 0L
                    isFloat = (bits and 0x04L) != 0L
                }
            } else {
                formatType = 1
                bits = 1L
                isPcm = true
            }
            var subslot = p.subslot
            var bitRes = p.bitRes
            if (isRaw) {
                if (subslot <= 0) subslot = 4
                if (bitRes <= 0) bitRes = subslot * 8
            }
            if (p.channels !in 1..8 || subslot !in 1..4) continue
            val clockSourceId = if (version >= 2) {
                if (clockRateId > 0) clockRateId else clockId
            } else {
                0
            }
            val controlIface = if (version >= 2) {
                when {
                    clockControlInterface >= 0 -> clockControlInterface
                    controlInterface >= 0 -> controlInterface
                    else -> 0
                }
            } else {
                controlInterface.coerceAtLeast(0)
            }
            out.add(
                UsbAudioAltSetting(
                    interfaceNumber = p.interfaceNumber,
                    altSetting = p.altSetting,
                    endpointAddress = p.endpoint,
                    maxPacketSize = p.maxPacket,
                    interval = p.interval,
                    uacVersion = version,
                    formatType = formatType,
                    formatBits = bits,
                    channels = p.channels,
                    subslotBytes = subslot,
                    bitResolution = bitRes,
                    clockSourceId = clockSourceId,
                    controlInterface = controlIface,
                    samplingFreqControl = p.samplingFreq,
                    rates = p.rates.toList(),
                    minRate = p.minRate,
                    maxRate = p.maxRate,
                    isPcm = isPcm,
                    isFloat = isFloat,
                    isRawData = isRaw
                )
            )
        }
        return out
    }

    private data class Uac2RateInfo(
        val rates: List<Int>,
        val minRate: Int,
        val maxRate: Int
    )

    /**
     * UAC2 sample-rate ranges are not stored in descriptors: query the Clock
     * Source SAM_FREQ RANGE control. Best-effort; failures leave rates empty
     * and the native Clock Source SET_CUR still programs the rate at open.
     */
    private fun queryUac2SampleRates(
        connection: UsbDeviceConnection,
        controlInterface: Int,
        clockSourceId: Int
    ): Uac2RateInfo? {
        return try {
            val maxSubRanges = 16
            val buffer = ByteArray(2 + maxSubRanges * 12)
            val wIndex = ((clockSourceId and 0xFF) shl 8) or (controlInterface and 0xFF)
            val transferred = connection.controlTransfer(
                0xA1, // device-to-host, class, interface
                0x02, // RANGE
                0x0100, // CS_SAM_FREQ_CONTROL
                wIndex,
                buffer,
                buffer.size,
                250
            )
            if (transferred < 2) return null
            val count = le16(buffer, 0)
            if (count !in 1..maxSubRanges || transferred < 2 + count * 12) return null
            val rates = mutableListOf<Int>()
            var minRate = 0
            var maxRate = 0
            for (k in 0 until count) {
                val off = 2 + k * 12
                val min = le32(buffer, off).toInt()
                val max = le32(buffer, off + 4).toInt()
                if (min <= 0 || max < min) continue
                if (min in MIN_RATE..MAX_RATE) {
                    if (minRate == 0 || min < minRate) minRate = min
                }
                if (max in MIN_RATE..MAX_RATE) {
                    if (max > maxRate) maxRate = max
                }
                if (min == max && min in MIN_RATE..MAX_RATE) rates.add(min)
            }
            if (rates.isEmpty() && minRate == 0 && maxRate == 0) return null
            Uac2RateInfo(
                rates = rates.distinct().sorted(),
                minRate = if (minRate > 0 && maxRate >= minRate) minRate else 0,
                maxRate = if (minRate > 0 && maxRate >= minRate) maxRate else 0
            )
        } catch (_: Exception) {
            null
        }
    }

    // ---------------------------------------------------------------------
    // Native DSD plan selection and formatting
    // ---------------------------------------------------------------------

    fun planForDsd(
        deviceId: Int,
        alts: List<UsbAudioAltSetting>,
        dsdRate: Int
    ): UsbNativeDsdPlan? = selectNativeDsdPlan(deviceId, alts, dsdRate)

    private fun selectNativeDsdPlan(
        deviceId: Int,
        alts: List<UsbAudioAltSetting>,
        dsdRate: Int
    ): UsbNativeDsdPlan? {
        if (dsdRate <= 0) return null
        var best: UsbAudioAltSetting? = null
        var bestPacking = UsbDsdPacking.U32_BE
        var bestScore = -1
        for (alt in alts) {
            if (!alt.isRawData || alt.endpointAddress == 0 || alt.channels != 2) continue
            if (alt.uacVersion < 2) continue
            val packing = when (alt.subslotBytes) {
                4 -> UsbDsdPacking.U32_BE
                2 -> UsbDsdPacking.U16_BE
                1 -> UsbDsdPacking.U8
                else -> continue
            }
            val bits = dsdBitsPerWord(packing)
            if (dsdRate % bits != 0) continue
            val usbRate = dsdRate / bits
            if (!alt.supportsRate(usbRate)) continue
            val frameBytes = 2 * alt.subslotBytes
            val requiredPacket = ((usbRate.toLong() * frameBytes + 7999) / 8000).toInt()
            if (alt.maxPacketSize > 0 && alt.maxPacketSize < requiredPacket) continue
            val score = alt.subslotBytes * 100 +
                if (alt.maxPacketSize > 0) maxOf(0, 5000 - alt.maxPacketSize) / 16 else 0
            if (best == null || score > bestScore) {
                best = alt
                bestPacking = packing
                bestScore = score
            }
        }
        val chosen = best ?: return null
        val bits = dsdBitsPerWord(bestPacking)
        return UsbNativeDsdPlan(
            deviceId = deviceId,
            interfaceNumber = chosen.interfaceNumber,
            altSetting = chosen.altSetting,
            endpointAddress = chosen.endpointAddress,
            maxPacketSize = chosen.maxPacketSize,
            interval = chosen.interval,
            uacVersion = chosen.uacVersion,
            clockSourceId = chosen.clockSourceId,
            controlInterface = chosen.controlInterface,
            samplingFreqControl = chosen.samplingFreqControl,
            packing = bestPacking,
            channels = chosen.channels,
            usbSampleRate = dsdRate / bits,
            dsdRate = dsdRate
        )
    }

    private fun formatLabels(alts: List<UsbAudioAltSetting>): List<String> {
        val labels = linkedSetOf<String>()
        for (alt in alts) {
            val kind = when {
                alt.isRawData -> "Native DSD"
                alt.isFloat -> "Float"
                alt.isPcm -> "PCM"
                else -> continue
            }
            val rateText = when {
                alt.rates.isNotEmpty() ->
                    alt.rates.sorted().joinToString("/") { kHz(it) }
                alt.minRate > 0 && alt.maxRate > 0 ->
                    "${kHz(alt.minRate)}–${kHz(alt.maxRate)}"
                else -> ""
            }
            val base = if (alt.isRawData) {
                val packing = when (alt.subslotBytes) {
                    4 -> UsbDsdPacking.U32_BE
                    2 -> UsbDsdPacking.U16_BE
                    else -> UsbDsdPacking.U8
                }
                "UAC${alt.uacVersion} $kind · ${alt.channels} ch · " +
                    "${alt.bitResolution}-bit (${dsdPackingName(packing)})"
            } else {
                "UAC${alt.uacVersion} $kind · ${alt.channels} ch · ${alt.bitResolution}-bit"
            }
            labels += if (rateText.isBlank()) base else "$base · $rateText"
        }
        return labels.toList()
    }

    private fun dsdWordBytes(packing: Int): Int = when (packing) {
        UsbDsdPacking.U32_BE, UsbDsdPacking.U32_LE -> 4
        UsbDsdPacking.U16_BE, UsbDsdPacking.U16_LE -> 2
        else -> 1
    }

    private fun dsdBitsPerWord(packing: Int): Int = dsdWordBytes(packing) * 8

    private fun dsdPackingName(packing: Int): String = when (packing) {
        UsbDsdPacking.U32_BE -> "DSD_U32_BE"
        UsbDsdPacking.U32_LE -> "DSD_U32_LE"
        UsbDsdPacking.U16_BE -> "DSD_U16_BE"
        UsbDsdPacking.U16_LE -> "DSD_U16_LE"
        else -> "DSD_U8"
    }

    private fun u8(bytes: ByteArray, offset: Int): Int = bytes[offset].toInt() and 0xFF

    private fun le16(bytes: ByteArray, offset: Int): Int =
        u8(bytes, offset) or (u8(bytes, offset + 1) shl 8)

    private fun le24(bytes: ByteArray, offset: Int): Int =
        u8(bytes, offset) or
            (u8(bytes, offset + 1) shl 8) or
            (u8(bytes, offset + 2) shl 16)

    private fun le32(bytes: ByteArray, offset: Int): Long =
        (bytes[offset].toLong() and 0xFF) or
            ((bytes[offset + 1].toLong() and 0xFF) shl 8) or
            ((bytes[offset + 2].toLong() and 0xFF) shl 16) or
            ((bytes[offset + 3].toLong() and 0xFF) shl 24)

    private fun kHz(rate: Int): String =
        if (rate % 1000 == 0) "${rate / 1000}k" else String.format(Locale.US, "%.1fk", rate / 1000.0)

    private const val USB_SUBCLASS_AUDIOSTREAMING = 0x02
    private const val MIN_RATE = 8_000
    private const val MAX_RATE = 1_536_000
}
