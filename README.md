# Hi-Res Android Music Player

Khung dự án Android nghe nhạc Hi-Res sử dụng:
- **Kotlin + Jetpack Compose (Material 3)**
- **C++20 NDK + Oboe 1.11.2 (AAudio)** — xuất âm thanh bit-perfect tới DAC qua Exclusive Mode, không resample/chuyển đổi định dạng; hỗ trợ **PCM 32-bit (`PCM_I32`)**, **float 32-bit (`P_FLOAT`)** và tần số lấy mẫu **8 kHz..768 kHz** (kể cả 384 kHz / 768 kHz)
- **USB Audio Host trực tiếp qua Android UsbManager (USB Host API) + usbfs isochronous** — xuất **Native DSD (DSD64 / DSD128 / DSD256)** thẳng tới DAC UAC2 RAW_DATA, song song với chế độ **DoP qua AAudio**
- **Bộ giải mã gốc C++**:
  - **WAV** — PCM 8/16/24/32-bit và IEEE Float 32/64-bit, kể cả `WAVE_FORMAT_EXTENSIBLE`
  - **FLAC** — 8..32-bit, tới 8 kênh (dùng `dr_flac`, public domain/MIT-0)
  - **ALAC (M4A/MP4)** — tự viết demuxer MP4 (`moov`/`stbl`/`stsd`/`stsz`/`stsc`/`stco`/`co64`) + decoder tham chiếu của Apple (Apache-2.0)
  - **DSD (DSF & DFF)** — đọc DSF/DSDIFF stereo rồi đóng gói **DoP 1.0** (DSD over PCM, 24-bit) cho đường AAudio, hoặc tách raw DSD cho đường USB Native DSD
  - **SACD ISO (Scarlet Book)** — đọc Master TOC, Text TOC, Area TOC (2 kênh) và các sector audio DSD không nén, tách từng track rồi phát trực tiếp qua DoP / Native DSD; xuất từng track stereo ra file **`.dsf`** chuẩn kèm tag ID3v2.4
- **DSP: 10-band Parametric EQ** chạy trực tiếp trên audio thread C++ (RBJ biquad, double-buffer lock-free)
- **Bộ đọc metadata + ảnh bìa** cho WAV (LIST/INFO + ID3), FLAC (Vorbis Comment + PICTURE), ALAC/MP4 (`ilst` + `covr`), DSF/DFF (ID3v2) và SACD ISO (Text TOC)
- **Ring buffer lock-free SPSC + producer thread** giải mã tách khỏi audio thread (ring float và ring int32 riêng cho PCM 25..32-bit)
- **PlaybackService** (foreground service `mediaPlayback` + notification điều khiển Play/Pause/Stop)
- **Quét thư viện Hi-Res qua MediaStore** (FLAC, WAV, AIFF, DSD, ALAC, APE, WavPack) + **SAF OpenDocument** để mở file bất kỳ và SACD `.iso`
- **UsbDacProbe** — nhận diện USB DAC, đọc descriptor UAC1/UAC2, truy vấn dải sample rate UAC2 qua Clock Source, phát hiện Native DSD (RAW_DATA), xin quyền USB và mở `UsbDeviceConnection` + claim interface
- **Gradle Kotlin DSL + Version Catalog**, **GitHub Actions** build APK debug

## Cấu trúc chính
- `app/src/main/cpp/`:
  - `audio_format.h`, `decoder.h`, `decoder_factory.cpp` — mô tả nguồn (`SourceInfo` gồm rate, bit depth, floatSource, isDsd, dsdRate…), interface `readFrames` (float) và `supportsInt32()`/`readFramesI32()` (int32 left-aligned) cho PCM 25..32-bit; tự nhận dạng codec theo magic bytes (`RIFF` → WAV, `fLaC` → FLAC, `ftyp` → ALAC, `DSD `/`FRM8` → DSF/DFF, `SACDMTOC` @ LSN 510 → SACD ISO)
  - `wav_decoder.*`, `flac_decoder.*`, `alac_decoder.*` — PCM 8..32-bit (WAV/FLAC/ALAC) và float 32/64-bit (WAV); PCM 25..32-bit đi đường int32 bit-exact, còn lại đi float32 interleaved. `dsd_decoder.*` xuất từng frame DoP 24-bit ở tốc độ sóng mang `DSD rate / 16` (DSF/DFF)
  - `sacd_iso.*` — parser Scarlet Book: Master TOC (LSN 510), SACDText (LSN 511), Area TOC stereo/multichannel, `SACDTTxt`, `SACDTRL1`/`SACDTRL2`
  - `sacd_decoder.*` — `SacdIsoDecoder(trackIndex)`: đọc headered audio sector (2048 byte), ghép packet thành frame DSD 9408 byte (4704 byte/kênh = 2352 DoP frame), đóng gói DoP 1.0 chuẩn; từ chối ảnh chỉ có area multichannel và frame nén DST
  - `sacd_extract.*` — `extractSacdTrackToDsf(...)`: xuất track stereo ra DSF chuẩn (block 4096 byte/kênh, DSD LSB-first, header DSD/fmt/data, ID3v2.4 từ TOC đĩa/area), báo tiến độ 0..100; từ chối track DST
  - `metadata_reader.*` — `readMetadataFd(fd)`: tags, thông số kỹ thuật, ảnh bìa nhúng, danh sách track SACD
  - `dsp/peq.h`, `dsp/peq.cpp` — 10-band Parametric EQ (31.25 Hz..16 kHz mặc định; Peaking / Low Shelf / High Shelf; preamp; per-band enable; Q 0.05..30; gain ±24 dB; clamp tần số theo `0.45 * sampleRate`; state float, hệ số double, flush denormal)
  - `ring_buffer.h` — `FloatRingBuffer` + `Int32RingBuffer` SPSC lock-free
  - `audio_engine.*` — engine Oboe/AAudio + USB Native DSD:
    - chọn format bit-perfect theo nguồn: I16 / I24 / **PCM_I32** / **P_FLOAT**; fallback Float khi I24/I32 không mở được (PCM, `bitPerfect=false`); DoP không fallback
    - render PCM 32-bit int theo đường int32 riêng (copy nguyên mẫu khi unity gain + PEQ bypass; chỉ chuyển float khi gain ≠ 1 hoặc PEQ active), render float cho float source
    - `startUsbNativeDsd(...)`, `pullUsbFrames(...)`: tách raw DSD từ stream DoP (`b0=(word>>8)&0xFF`, `b1=word&0xFF`), FIFO DSD byte theo kênh, packing USB, silence `0x69` khi pause/underrun, đồng bộ reset an toàn qua cờ atomic `usbResetPending_`
    - thống kê trạng thái (`EngineInfo`) gồm PCM_I32, USB Native DSD, packing, DoP, bit-perfect, XRun (lỗi ISO cho USB)
  - `usb_audio_host.h/.cpp` — module **USB Audio Host / Native DSD**:
    - parser descriptor UAC1/UAC2 (AS_GENERAL 16 byte, FORMAT_TYPE_I UAC2 6 byte, bmFormats bit 31 = RAW_DATA hoặc quirk `0x1F`, UAC1 FORMAT_TYPE_I + class-specific endpoint `0x25` cho `SAMPLING_FREQ_CONTROL`)
    - `selectUsbNativeDsdAlt(...)`: chọn alt setting RAW_DATA stereo cho DSD64/128/256, kiểm tra `wMaxPacketSize` đủ băng thông
    - `packDsdBytesToUsb(...)`: `DSD_U32_BE`, `DSD_U32_LE`, `DSD_U16_BE`, `DSD_U16_LE`, `DSD_U8`; USB sample rate = `dsdRate / (8 * wordBytes)` (DSD_U32 → 88.2 / 176.4 / 352.8 kHz cho DSD64/128/256)
    - `UsbfsTransport` trên fd của `UsbDeviceConnection` (đã `dup`): `USBDEVFS_SETINTERFACE`, `USBDEVFS_CONTROL` (UAC2 Clock Source `SET_CUR` `0x21/0x01` data LE32, `wIndex=(clockId<<8)|controlIface`; UAC1 endpoint `SET_CUR` `0x22/0x01` data LE24), `USBDEVFS_SUBMITURB`/`REAPURB`/`DISCARDURB`, `USBDEVFS_GET_SPEED` để biết full-speed (1000 packet/s) hay high-speed (8000 packet/s)
    - vòng URB isochronous OUT 8 URB × 8 packet, accumulator packet pacing, thread dừng an toàn khi lỗi/unplug; transport giả lập được inject qua `setTransportForTesting` để test
  - `native_bridge.cpp` — JNI: `nativeGetEngineStats` trả `LongArray(21)` (`[18] isInt32Pcm`, `[19] isUsbNativeDsd`, `[20] usbDsdPacking`), `nativeStartUsbNativeDsd(IntArray(13))`, `nativeGetLastError`, `nativeReadMetadata`, `nativeExtractSacdTrack` + `nativeGetExtractProgress`, các hàm PEQ
  - `CMakeLists.txt` — thêm `usb_audio_host.cpp`
  - `third_party/oboe/` — subset Oboe 1.11.2 (Apache-2.0), build offline qua `add_subdirectory`
  - `third_party/dr_libs/dr_flac.h` — FLAC decoder (public domain / MIT-0)
  - `third_party/alac/` — Apple ALAC reference decoder (Apache-2.0); bản vá nhỏ trong `EndianPortable.c` để nhận đúng ARM/ARM64 là little-endian
- `app/src/main/java/com/hires/player/audio/`:
  - `NativeAudioEngine.kt` — cầu nối JNI, `AudioEngineStats` (21 trường, thêm `isInt32Pcm`, `isUsbNativeDsd`, `usbDsdPacking`, `usbDsdPackingName`), `startUsbNativeDsd(fd, plan)`, hằng `USB_DSD_*`, API PEQ, `readMetadata`, `extractSacdTrack`/`getExtractProgress`
  - `UsbDacProbe.kt` — `UsbDacInfo`, `UsbAudioAltSetting`, `UsbNativeDsdPlan`, `UsbNativeDsdSession`; parser descriptor UAC1/UAC2 đồng bộ với C++; `queryUac2SampleRates` (Clock Source `RANGE` control); `requestAccess`; `openNativeDsdSession(context, dsdRate, preferredDeviceId)` (quyền → `openDevice` → `claimInterface(force=true)` → giữ session mở trong lúc stream)
  - `Peq.kt`, `TrackMetadata.kt`, `AudioTrackModel.kt`, `AudioLibraryScanner.kt` — model, metadata, model track (`isPlayableFile`), quét MediaStore (đọc rate thật của WAV/DSF/DFF từ header)
- `app/src/main/java/com/hires/player/playback/PlaybackService.kt` — foreground service phát nhạc nền
- `app/src/main/java/com/hires/player/ui/` — `PlayerScreen.kt` (thêm chip **384k / 768k**, hiển thị `PCM_I32` / `P_FLOAT` / `USB Native DSD`, Switch **Direct USB Native DSD**, danh sách DAC + cấp quyền/chọn DAC, chẩn đoán DoP/USB), `PlayerViewModel.kt` (quản lý `UsbNativeDsdSession`, thử USB Native DSD trước rồi fallback AAudio DoP kèm lý do), `Theme.kt`
- `app/src/main/AndroidManifest.xml` — quyền đọc audio, foreground media playback, `uses-feature android.hardware.usb.host required=false`
- `.github/workflows/build.yml` — CI build `assembleDebug` với JDK 17, Android SDK 35, NDK `27.2.12479018`, CMake `3.22.1`, Gradle `8.9`

## Đường tín hiệu & bit-perfect
Engine **không resample**; nếu thiết bị trả sample rate / số kênh / format khác yêu cầu, stream bị đóng và báo lỗi. Sample rate hợp lệ **8.000..768.000 Hz**.

| Nguồn | Format đầu ra Oboe/AAudio | Ghi chú |
|---|---|---|
| WAV/FLAC/ALAC ≤ 16-bit | PCM I16 (API 26+) | bit-perfect khi exclusive |
| WAV/FLAC/ALAC 17..24-bit (kể cả 20-bit) | PCM I24 packed (API 31+) | nếu máy không mở được I24 → fallback Float32, `bitPerfect=false` |
| WAV/FLAC/ALAC 25..32-bit integer | **PCM_I32** (AAudio `PCM_I32`/Oboe `I32`, API 31+) | đi đường int32 riêng, **bit-exact** khi exclusive + unity gain + PEQ bypass; nếu I32 không mở được → fallback Float, `bitPerfect=false` |
| WAV float 32-bit | **P_FLOAT** (Float32) | **bit-exact** khi exclusive + unity gain + PEQ bypass; float 64-bit cũng ra P_FLOAT nhưng `bitPerfect=false` |
| DSF/DFF stereo (DSD64/128/256) | AAudio: PCM I24 @ DSD/16 (176.4 / 352.8 / 705.6 kHz) | **DoP 1.0** chuẩn, yêu cầu stream exclusive I24; không mở được thì báo lỗi, không fallback |
| SACD ISO stereo (DSD64 2.8224 MHz) | AAudio: PCM I24 @ 176.4 kHz | **DoP 1.0** từ frame DSD 9408 byte không nén (2352 DoP frame/frame SACD) |
| DSF/DFF/SACD ISO stereo | **USB Native DSD** (DSD64/128/256) | **RAW_DATA** thẳng tới DAC qua usbfs isochronous, USB rate 88.2 / 176.4 / 352.8 kHz với `DSD_U32`; không đi qua AAudio; luôn `bitPerfect=true` (PEQ/gain bị bỏ qua) |

Điều kiện `bitPerfect = true` (hiển thị trong UI/Diagnostics):
1. Nguồn PCM/float/DSD được xuất đúng **sample rate, số kênh, format** (không resample/chuyển đổi), hoặc DSD đi đường USB Native DSD.
2. **Exclusive Mode** (`AAudio`/Oboe) với nguồn PCM/DoP; yêu cầu exclusive thất bại sẽ thử lại shared để vẫn phát nhưng `bitPerfect=false` (DoP từ chối shared). USB Native DSD không dùng AAudio.
3. **Gain = 100%** với nguồn PCM/float. Kéo gain khác 100% làm mất bit-perfect (tính trong miền float). Với DSD/DoP và USB Native DSD, gain bị bỏ qua hoàn toàn.
4. **PEQ đang bypass** (tắt, hoặc bật nhưng mọi band tắt/flat và preamp 0 dB). Khi PEQ thực sự tác động (`eqActive=true`), PCM bị xử lý float nên không còn bit-perfect; DSD/DoP/USB Native DSD không bao giờ áp PEQ.
5. File PCM 8-bit WAV không được tính bit-perfect (được dịch lên I16). Float 64-bit WAV xuống Float32 nên không bit-perfect.

## PCM 32-bit & 384/768 kHz
- `WAV/FLAC` 25..32-bit được giải mã qua `readFramesI32()` (mẫu 32-bit left-aligned) vào `Int32RingBuffer`; audio callback copy nguyên byte vào `PCM_I32` khi unity gain + PEQ off, đảm bảo bit-exact (đã so khớp từng mẫu với data chunk WAV `pcm_s32le` 384 kHz qua `PCM_I32`).
- `WAV float32` đi đường float riêng và xuất `P_FLOAT` bit-exact ở 768 kHz.
- Khi người dùng bật PEQ hoặc gain ≠ 1, đường int32 chuyển sang xử lý float rồi trả lại int32 (`bitPerfect=false`).
- UI thêm nút chọn **384k / 768k** cho sóng sin tham chiếu; file local luôn phát đúng rate gốc.

## 10-band Parametric EQ (DSP C++)
- Chạy trực tiếp trong audio callback C++ (`AudioEngine::renderFrames` / `renderFramesInt32`), sau khi lấy mẫu PCM từ nguồn/gain và trước khi chuyển sang PCM I16/I24/I32/Float.
- 10 band mặc định tại 31.25 / 62.5 / 125 / 250 / 500 / 1k / 2k / 4k / 8k / 16 kHz; mỗi band có `enabled`, kiểu **Peaking** / **Low Shelf** / **High Shelf**, gain ±24 dB (UI ±12 dB), Q 0.05..30 (mặc định 1.41). Preamp ±36 dB (UI ±12 dB).
- Hệ số biquad RBJ tính bằng `double`; xử lý transposed direct form II với state `float` theo từng kênh (tối đa 8 kênh); flush denormal.
- Tham số publish từ JNI thread sang audio thread qua **double-buffer lock-free**; audio thread không lock, không cấp phát bộ nhớ. Audio thread tự xoá state khi bắt đầu tác động trở lại, khi đổi sample rate và khi replay sau EOF/seek.
- Bypass bit-exact khi EQ tắt, flat, hoặc sample rate chưa rõ; **không bao giờ áp dụng cho DSD/DoP/USB Native DSD** — UI và Diagnostics hiển thị rõ điều này.

## Metadata, ảnh bìa & SACD ISO
- **WAV**: chunk `fmt ` (kể cả `0xFFFE` extensible), `data`, `LIST/INFO`, chunk `id3 `/`ID3 ` → ID3v2.
- **FLAC**: prefix ID3v2, `STREAMINFO`, `VORBIS_COMMENT`, `PICTURE`.
- **ALAC/MP4**: `moov` → `mdhd`, `stsd`, `udta/meta/ilst` (tags + `covr`).
- **DSF/DFF**: con trỏ metadata ID3v2 (DSF) hoặc chunk `ID3 ` (DFF); đọc `fmt `/`PROP` cho rate/kênh/thời lượng.
- **ID3v2**: v2.2/2.3/2.4, unsync, extended header, text frames, COMM, APIC/PIC.
- **SACD ISO**: tags album/đĩa/nhà xuất bản/bản quyền/thể loại/năm từ `SACDText`, tên và nghệ sĩ từng track từ `SACDTTxt`, thời lượng từ `SACDTRL2`/LSN từ `SACDTRL1`.
- UI: thẻ **Track Metadata**, ảnh bìa nhúng decode ngoài main thread, fallback album art MediaStore.
- **Open file…** (SAF): thêm file bất kỳ; với **SACD ISO**, mỗi track stereo trở thành một mục thư viện ảo (DSD64 2.8224 MHz) phát trực tiếp từ đúng LSN của track đó.
- **Extract track to DSF…**: xuất track stereo đang chọn ra file `.dsf` độc lập kèm ID3v2.4 và thanh tiến độ 0..100.
- **Giới hạn SACD ISO**: chỉ area **stereo (2 kênh)**; ảnh chỉ có area multichannel bị từ chối; frame nén **DST chưa được giải mã**; chưa hỗ trợ text đa ngôn ngữ ngoài bảng mã đầu tiên.

## DoP qua AAudio & USB Native DSD trực tiếp
### DoP 1.0 qua AAudio (mặc định / fallback)
- **DoP64/128/256** cho DSF/DFF stereo và SACD ISO stereo (DSD64): mỗi kênh PCM có từ 24-bit `(marker << 16) | (byte DSD cũ << 8) | byte DSD mới`. 8 bit cao là marker xen kẽ `0x05`/`0xFA` mỗi frame; 16 bit thấp là 16 mẫu DSD của chính kênh đó, bit cũ/byte cũ ở phía MSB. Tần số sóng mang = `DSD rate / 16` (DSD64 → 176.4 kHz, DSD128 → 352.8 kHz, DSD256 → 705.6 kHz).
- Byte DSD của DSF (LSB-first) được đảo bit về MSB-first; DFF và SACD vốn đã MSB-first. Từ 24-bit được mã hoá chính xác bằng `word / 2^23` trong float32 và **không bị gain/PEQ chạm vào**.
- DoP chỉ được phát khi có stream **exclusive I24** đúng tần số sóng mang; không có fallback.

### Direct USB Native DSD (UsbManager + usbfs isochronous)
Bật Switch **Direct USB Native DSD** trong thẻ USB DAC; với track DSD/SACD stereo, luồng thực hiện:
1. `UsbDacProbe.openNativeDsdSession(context, dsdRate, preferredDeviceId)`:
   - kiểm tra quyền USB (`UsbManager.hasPermission`), mở `UsbDeviceConnection`, đọc `rawDescriptors`;
   - parse descriptor UAC1/UAC2 (giống hệt bản C++), query dải rate UAC2 qua Clock Source `RANGE` (best-effort);
   - chọn alt setting **UAC2 RAW_DATA stereo** phù hợp DSD rate (ưu tiên subslot 32-bit, kiểm tra `wMaxPacketSize` đủ băng thông);
   - `claimInterface(usbInterface, force = true)` (detach kernel driver khỏi audio interface) và giữ session sống trong lúc stream.
2. JNI `nativeStartUsbNativeDsd(IntArray(13))` → `AudioEngine::startUsbNativeDsd`: kiểm tra nguồn là DSD stereo đúng `dsdRate`, reset trạng thái; engine mở `UsbAudioHost`.
3. `UsbAudioHost::open`: `dup()` fd của `UsbDeviceConnection`, hỏi tốc độ USB (`USBDEVFS_GET_SPEED` → high-speed 125 µs/8000 packet/s hoặc full-speed 1 ms/1000 packet/s), kiểm tra `wMaxPacketSize`, chọn alt setting bằng `USBDEVFS_SETINTERFACE`, lập trình tần số USB:
   - UAC2: Clock Source `SET_CUR` sampling frequency (`bmRequestType=0x21`, `bRequest=0x01`, `wValue=0x0100`, `wIndex=(clockId<<8)|controlIface`, data LE32);
   - UAC1: endpoint sampling frequency (`0x22`, `0x01`, `wIndex=endpoint`, data LE24) nếu class-specific endpoint bật `SAMPLING_FREQ_CONTROL`.
4. `UsbAudioHost::start`: gửi vòng 8 URB isochronous OUT (mỗi URB 8 packet) qua `USBDEVFS_SUBMITURB`; thread riêng `REAPURB` → lỗi packet cộng vào `xRunCount` → nạp đầy packet kế tiếp theo accumulator (`usbSampleRate / packetsPerSecond`) → `SUBMITURB` lại.
5. `AudioEngine::pullUsbFrames` (gọi từ thread USB): giải mã DoP từ decoder → tách 2 byte raw DSD/kênh (`b0=(word>>8)&0xFF`, `b1=word&0xFF`) vào FIFO; packing thành USB word (`DSD_U32_BE` mặc định: mỗi frame left word rồi right word); pause/underrun phát silence DSD `0x69`; EOF phát tiếp silence cho tới khi dừng; log/lỗi ISO đưa vào thống kê.
6. UI/Diagnostics hiển thị `Source = … (USB Native DSD)`, `USB Native DSD: DSD64 → DSD_U32_BE @ 88200 Hz USB`, `Bit-perfect = Yes`; khi pause, USB vẫn giữ stream và gửi silence `0x69`.
7. Nếu mở USB hoặc stream thất bại (không có DAC phù hợp, lỗi descriptor/quyền/SELinux, lỗi ISO), ViewModel tự đóng session và **fallback sang AAudio DoP**, hiển thị lý do trong thanh trạng thái.

Khi DAC bị rút hoặc thread USB dừng do lỗi, `getInfo()` báo `sampleRate = 0` / `isPlaying = false` để UI biết stream đã chết; lần phát sau sẽ đóng session cũ và mở lại transport.

**Giới hạn Native DSD cần lưu ý trên thiết bị thật:**
- Chỉ hỗ trợ **stereo (2 kênh)** UAC2 RAW_DATA; alt setting/Clock Source được suy ra từ descriptor (chọn Clock Source đầu tiên có frequency control) — DAC có topology clock phức tạp có thể cần tinh chỉnh parser.
- Bộ chọn tự động dùng `DSD_U32_BE` (subslot 4), `DSD_U16_BE` (subslot 2), `DSD_U8` (subslot 1); core có sẵn `DSD_U32_LE`/`DSD_U16_LE` nhưng không tự chọn vì phải biết quirk của từng DAC.
- Việc gọi trực tiếp ioctl usbfs (`USBDEVFS_*`) trên fd lấy từ `UsbDeviceConnection` phụ thuộc SELinux/seccomp và driver USB của từng OEM/Android; chưa được kiểm chứng trên DAC thật trong môi trường soạn code. Nếu thiết bị chặn, app sẽ báo lỗi và fallback DoP.
- Byte order thực tế của DSD word (`DSD_U32_BE` vs LE), hỗ trợ full-speed/high-speed và clock control UAC2/UAC1 cần kiểm tra với DAC cụ thể.

## Chức năng hiện có
- **Thư viện**: **Grant & Scan** để cấp quyền đọc audio + `POST_NOTIFICATIONS`, quét file Hi-Res; **Open file…** qua SAF (kể cả SACD ISO).
- **Phát file**: WAV / FLAC / ALAC (m4a) / DSD (dsf, dff) / SACD ISO; engine tự nhận codec, phát đúng rate/kênh/format gốc (tới 768 kHz, PCM_I32, P_FLOAT) hoặc Native DSD qua USB.
- **Xuất SACD ISO ra DSF**: với track SACD ISO đang chọn, nhấn **Extract track to DSF…**.
- **Sóng sin tham chiếu**: 3 track demo 440 / 528 / 1000 Hz (Float32), chọn sample rate 44.1k / 48k / 96k / 192k / **384k / 768k** và Exclusive Mode.
- **PEQ 10 band**: bật/tắt, preamp, từng band, kiểu lọc, gain ±12 dB, reset; hiển thị Active / On (flat) / Off / Bypassed for DSD.
- **Phát nền**: `PlaybackService` foreground với thông báo Play/Pause/Stop; vuốt bỏ task sẽ dừng phát.
- **USB DAC**: hiển thị thiết bị, mở quyền USB, chọn DAC ưu tiên, bật/tắt **Direct USB Native DSD**, liệt kê format PCM/Float/Native DSD (kèm packing) và dải rate UAC2 đọc được.
- **Chẩn đoán**: nguồn & codec, Bit-perfect (kèm lý do), PEQ, DoP transport / USB Native DSD / packing, Output Rate, Source Rate, PCM Format (I16/I24/PCM_I32/P_FLOAT/Native DSD), Burst/Buffer, XRun, vị trí.
- **Thư viện chưa phát được**: AIFF, APE, WavPack (vẫn hiện trong danh sách kèm nhãn "Not playable yet").

## Kiểm thử harness đã chạy
Trong Termux (không có JDK/Gradle/NDK/kotlinc) đã biên dịch và chạy các harness C++ với Oboe/stub giả lập; tất cả đều pass:
- **`test_real`** (`REAL TEST PASS`): file thật do ffmpeg tạo — WAV `pcm_s32le` 384 kHz bit-exact qua `PCM_I32`, WAV `pcm_f32le` 768 kHz bit-exact qua `P_FLOAT`, FLAC 24-bit 384 kHz I24 bit-perfect, ALAC 24-bit 96 kHz I24 bit-perfect, stop xoá trạng thái.
- **`test_engine`** (`ENGINE TEST PASS`): PCM 32-bit @384k `PCM_I32` bit-exact, gain path, fallback Float, float32 @768k `P_FLOAT` bit-perfect, từ chối >768 kHz và rate mismatch, DSD256 DoP @705600.
- **`test_engine_usb`** (`ENGINE USB TEST PASS`): từ chối nguồn PCM/rate mismatch; DSF thật → USB Native DSD: `setInterface`/UAC2 clock `88200`, stream đúng DSD_U32_BE bit-exact so với DoP nguồn, silence `0x69` khi pause, resume, stop; thống kê `isUsbNativeDsd`/`usbDsdPacking`/`bitPerfect`/`positionMs`.
- **`test_usb`** (`USB TEST PASS`): parser UAC2 RAW_DATA, parser UAC1 + class-specific endpoint `0x25` (`SAMPLING_FREQ_CONTROL`), chọn alt DSD64/128/256, mapping USB rate, packing BE/LE/U16/U8, host controls, streaming packet size đa dạng, stop, từ chối oversize.
- Các test trước đó vẫn giữ: DoP 1.0, PEQ, metadata, SACD ISO/extract DSF, WAV/FLAC/ALAC bit-exact.
- Đã syntax-check `audio_engine.cpp`, `usb_audio_host.cpp`, `native_bridge.cpp` bằng `clang++ -std=c++20 -Wall -Wextra -fsyntax-only`. **Chưa build được Kotlin/APK/JNI thật tại chỗ** — cần chạy GitHub Actions hoặc Android Studio.

## Chưa có / bước tiếp theo
- Build APK qua GitHub Actions và kiểm chứng trên **DAC USB thật**: quyền/SELinux với ioctl usbfs, `DSD_U32_BE`/LE, UAC2 clock control, full-speed/high-speed, cắm/rút DAC giữa chừng.
- Giải mã **DST** cho SACD ISO nén và area multichannel; đọc text SACD đa ngôn ngữ.
- Giải mã AIFF / APE / WavPack; hàng đợi phát, MediaSession & điều khiển tai nghe Bluetooth; seek/kéo tiến trình.
- Tự động chọn packing LE theo quirk DAC; map Clock Source theo topology Output Terminal thay vì heuristic; xử lý cắm/rút USB tự động mở lại stream.
- Bổ sung UI chọn byte order/endpoint và log chi tiết lỗi USB cho từng DAC.

## Giấy phép third-party
- **Oboe 1.11.2** — Apache License 2.0 (`app/src/main/cpp/third_party/oboe/LICENSE`)
- **dr_flac** (`dr_libs`) — public domain hoặc MIT-0
- **Apple ALAC reference decoder** — Apache License 2.0 (`app/src/main/cpp/third_party/alac/APPLE_LICENSE.txt`)

## Ghi chú build
- Toàn bộ phụ thuộc native nằm trong repo (không tải mạng khi build).
- Trong môi trường soạn code chỉ có compiler Termux (không có NDK/Gradle/JDK/kotlinc), nên các file C++ đã được kiểm tra cú pháp và test harness cho decoder/PEQ/metadata/SACD/PCM32/USB; **bản build đầy đủ (Oboe + JNI + Kotlin)** cần chạy qua GitHub Actions hoặc Android Studio.
