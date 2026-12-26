# Hi-Res Audio Player (Android NDK / Oboe / USB DAC)

Trình phát nhạc Hi-Res mã nguồn mở trên Android hướng tới khả năng xuất âm thanh bit-perfect tương tự HiBy Music / UAPP. Dự án sử dụng engine C++ (Google Oboe / AAudio) kết hợp giao tiếp trực tiếp USB Audio Class 2.0 (UAC2) cho DAC rời.

## ✨ Tính năng hiện có
* **Audio Engine:** Native C++ sử dụng Oboe / AAudio, hỗ trợ **Exclusive Mode** bỏ qua Android Mixer.
* **USB DAC & DSD:** Hỗ trợ xuất **Native DSD (DSD64/128/256)** trực tiếp qua USB Host API (`UAC2 RAW_DATA`) và **DoP** qua AAudio.
* **Định dạng đã chạy tốt:** Phát mượt các file **FLAC**, **WAV**, **ALAC** lên tới 24-bit/32-bit 192kHz+, đọc đầy đủ Metadata (ISRC, Composer, Album Art...).
* **DSP & Diagnostics:** Tích hợp **10-band Parametric EQ (PEQ)** xử lý trực tiếp trên audio thread kèm bảng theo dõi thông số thời gian thực (XRuns, Burst/Buffer, Sample Rate).

## 🛠️ Các phần đang cần hỗ trợ (Help Wanted)
Dự án đang cần sự chung tay của cộng đồng lập trình Android / C++ để hoàn thiện các hạng mục sau (và hoan nghênh mọi ý tưởng tính năng mới từ anh em):

### 1. Bộ giải mã, Định dạng & Chế độ xuất DSD
* **Mở rộng bộ giải mã & quét định dạng:** Bổ sung decoder và nhận diện quét thư viện cho nhiều định dạng nhạc hơn như **`.mp3`**, **`.m4a`** (AAC/ALAC), **`.ogg`**, **`.opus`**, **`.ape`**, **`.wv`** (WavPack), **`.aiff`**... (qua `MediaExtractor`/`MediaCodec` hoặc thư viện C++).
* **Tách riêng 3 chế độ xuất DSD (giống HiBy Music):** Thay công tắc gạt hiện tại thành 3 lựa chọn độc lập trên giao diện và C++ engine:
  * `PCM` (DSD-to-PCM decimation để nghe qua loa máy / DAC thường).
  * `DoP` (DSD over PCM 24-bit qua AAudio Exclusive Mode).
  * `Native` (Direct USB UAC2 RAW_DATA).
* **Hoàn thiện giải mã SACD ISO:** Bổ sung phần đọc mục lục track (TOC) và giải nén luồng DST (Direct Stream Transfer) bên trong file `.iso`.

### 2. Quản lý DAC & Tần số lấy mẫu
* **Hỗ trợ DAC tích hợp trên máy nghe nhạc (Built-in DAP DAC):** Bổ sung đường xuất trực tiếp (Direct/Offload path) cho chip DAC rời tích hợp bên trong các dòng máy nghe nhạc Android (DAP).
* **Tự động chuyển Sample Rate (Auto Sample Rate Switching):** Tự động đổi tần số lấy mẫu đầu ra theo đúng tần số gốc của bài hát (44.1kHz – 384kHz) thay vì chọn thủ công.

### 3. Điều khiển phát nhạc, Thư viện & Giao diện (UI/UX)
* **Điều khiển phát nhạc cơ bản:** Thêm **thanh tiến trình bài hát (Seekbar)** cho phép tua thời gian thực, **tự động chuyển bài kế tiếp (Auto-next)** khi hết bài và chế độ **trộn bài (Shuffle) / lặp lại (Repeat)**.
* **Quét thẻ nhớ SD & Thu gọn danh sách:** Hỗ trợ quét thư mục nhạc trên **thẻ nhớ ngoài (External SD Card)** và thêm **nút thu gọn / mở rộng danh sách nhạc** trên màn hình chính cho gọn gàng.

### 4. Tính năng mở rộng & Đóng góp tự do
* **Lời bài hát đồng bộ (Synced Lyrics):** Đọc và chạy chữ theo thời gian thực từ file `.lrc` hoặc tag lyric nhúng sẵn trong file.
* **Hệ thống Addon mở (Open Addon System):** Xây dựng kiến trúc plugin/addon mở để cài thêm các gói giải mã định dạng hiếm hoặc hiệu ứng DSP bên ngoài mà không cần sửa lõi app.
* **Ý tưởng từ cộng đồng:** Rất hoan nghênh anh em đề xuất và PR thêm các tính năng hữu ích khác cho trải nghiệm nghe nhạc Hi-Res!

## 🚀 Hướng dẫn Build
* Mở dự án bằng Android Studio (yêu cầu NDK & CMake) hoặc fork/push lên GitHub để tự động build APK thông qua **GitHub Actions** có sẵn trong repo.
