# Changelog — HMBTN PS4 Dynamic PE64 Launcher (`HMBT00003`)

## [v1.16.5] — Vectorisasi SSE2 Gouraud, *Cell-Cache* Lengkap & Fast-Path Rect CLUT8/SWAR (`hmbtn_core.elf`)
- **Percepatan 2× Jalur 3D & Sprite Tanpa Mengubah Kualitas 4-Tap**: menambahkan kombinator SSE2 2-piksel tanpa roundtrip stack (`sse2_combine4_modulate_2px`) untuk segitiga Gouraud 4-bit & 8-bit (`is_smooth`), *cell-cache* `(u0, v0)` + SWAR 64-bit (`fetch_tex_cell_swar64`) untuk segitiga *texture-window* (`t_mask != 0`), tekstur 15-bit (`depth == 2`), serta poligon semi-transparan (`is_semi`), dan *cell-cache* `prev_u0` dengan hoist parameter scanline (`rasterize_clut4_const_v_span`) pada sprite `Path 2`.
- **Fast-Path Persegi (`draw_rectangle_band`)**: pre-komputasi palet LUT 8-bit (`clut256`) untuk persegi 2D CLUT8 serta jalur SWAR 64-bit 4-piksel untuk persegi untextured semi-transparan 50/50 (`blend_mode == 0`).

## [v1.16.4] — Bilinear 4-Tap Penuh *Cell-Cached* + SWAR 64-Bit (`CLUT4` & `CLUT8`) (`hmbtn_core.elf`)
- **Kembalikan Bilinear 4-Tap 2D Penuh pada Mode `< SEMUA >` + Percepatan *Cell-Cache***: mengganti filter 2-tap `v1.16.3` (yang mengorbankan kehalusan diagonal) dengan filter **bilinear 4-tap 2D penuh** yang meng-cache 4 texel sel `(u0, v0)` (`swar_clut[n00..n11]` di CLUT 4-bit maupun `palette[i]` di CLUT 8-bit) serta kombinator SWAR 64-bit (`swar64_combine4`). Di 3× HD, ~2 dari 3 piksel horizontal melewati pembacaan VRAM & palet sepenuhnya tanpa mengurangi kehalusan 4-arah sama sekali.

## [v1.16.3] — Filter Adaptif 3D Cepat (`C0` 2-Tap + SWAR 64-Bit + CLUT 8-Bit) (`hmbtn_core.elf`)
- **Percepatan `HALUS TEKSTUR: < SEMUA >` di `3X HD`**: poligon bangunan/tanah 3D (`!is_sprite_quad`) pada mode `< SEMUA >` kini memakai filter adaptif `C0`-kontinu 2-tap dengan *cell-cache* texel dan kombinator SWAR 64-bit (`swar64_combine2`), sementara sprite karakter tetap memakai Sharp-Bilinear + SWAR 64-bit 4-tap (`swar64_combine4`).
- **Fast-Path Tekstur CLUT 8-Bit (`depth == 1`)**: menambahkan `sample_clut8_c0_2tap()` untuk mode filter `< SEMUA >` serta fast-path Gouraud 8-bit tanpa filter di `Path 3` agar poligon tanah/atap 8-bit tidak lagi jatuh ke sampler generik.

## [v1.16.2] — Optimasi GP0 3D + Direct Blit FPS HUD (`hmbtn_core.elf`)
- **Jalur 1-Pass Direct VideoOut Tetap Aktif Saat `TAMPILKAN FPS` / Toast Menyala**: `try_direct_hd_vout_present()` tidak lagi turun ke fallback 2-pass (`frame_buf` + barrier tambahan) saat HUD FPS atau toast aktif; badge FPS/toast dirender ke baris strip RAM lokal (`39` baris atas saja) lalu disalin langsung ke framebuffer (`blit` tetap ~1.8 ms).
- **Optimasi Rasterizer GP0 6-Core (`penyu_host_gp0.c`)**: mengganti hitung ulang barycentric `float` per scanline dengan stepping `int64_t` `32.32` eksak di seluruh jalur segitiga, mempromosikan segitiga Gouraud berwarna seragam ke LUT `mod_clut4`, menambah cache `RAW_CLUT4` & fast-path bilinear 4-bit `sample_clut4_filtered_2d()` (mempercepat mode `HALUS TEKSTUR: SEMUA` & Gouraud 3D), fast-path Gouraud untextured, fast-path persegi 4-bit CLUT + cache tetangga untuk sprite 2D, serta SWAR 50% semi-transparent `blend()` dan breakdown waktu sub-fase `ot` di `launcher.log`.

## [v1.16.1] — Konfirmasi Update Game Penyu Sebelum Download (`hmbtn_core.elf`)
- **Prompt Konfirmasi Update Game Penyu (`[X] UPDATE SEKARANG` / `[O] TUNDA DULU`)**: saat `hmgame.dll` atau `.hmp` di server Penyu lebih baru dan file game lokal sudah tersedia, launcher kini memeriksa daftar update terlebih dahulu lalu menampilkan prompt konfirmasi (lengkap dengan info build `DLL` / `PATCH` baru serta pengingat *Save Diary dulu*). Memilih `[O] TUNDA DULU` langsung melanjutkan game memakai versi lokal tanpa membatalkan Save State yang sedang berjalan; pada instalasi pertama kali ketika file belum ada, unduhan tetap berjalan otomatis.
- **Perbaikan Auto-Deteksi `LLVM_BIN` di `build_ps4.py`** serta penyeragaman banner versi di seluruh layar status.

## [v1.16.0] — Full PKG `v01.16` (+ `hmbtn_core.elf`)
- **Rilis Full PKG Standalone `v01.16` (`APP_VER=01.16`, `builtin=v1.16.0`)**: seluruh peningkatan `v1.15.1–v1.15.5` kini tertanam langsung di dalam `eboot.bin` (siap pakai 100% offline tanpa perlu unduh hot-update setelah install PKG, sekaligus tetap mendukung Zero-PKG Hot-Update untuk rilis berikutnya dan tetap kompatibel 100% bagi pengguna `v01.15` lewat `hmbtn_core.elf`):
  - **Rasterizer 6-Core Strip-Binned GP0 (9× lebih cepat)** + perbaikan bug 50% core idle double-buffer + 1-pass direct HD blit `1.4–2.2 ms` (outdoor `3X HD` naik dari `12 FPS` menjadi `28–54 FPS`, indoor & Map terkunci `59.94 FPS`).
  - **Fix Crash Muat State (`CE-34878-0`)**: rebind otomatis `spu->sequence_context` ke alamat `host` aktif + sinkronisasi `hd_vram` instan (save state `slot1..5.hst` lama tetap kompatibel).
  - **Fix Aspect Ratio Layar 2D/4:3**: gameplay 3D penuh widescreen 16:9, layar 2D (*Map Mineral Town*, judul, FMV) menjaga proporsi asli 4:3 (`960×720` terpusat) dengan blit paralel 6-core 1:1 / Crisp 1.5×.
  - **Bootstrapper `eboot.bin` Bersih**: menghapus impor mati `libSceAppInstUtil.so` dan `libSceBgft.so` dari `boot_main.c` dan `build_ps4.py`.

## [v1.15.5] — Fix Aspect Ratio Layar 2D/4:3 (Map, Title, Menu) (`hmbtn_core.elf`)
- **Bebas Stretch di Layar 2D/4:3**: `choose_dest_rect()` kini hanya memenuhi layar 16:9 penuh pada frame widescreen 3D asli (`426×240` / `852×480` / `1278×720`), dan menjaga rasio asli **4:3 terpusat (`960×720` di `x=160` dengan pillarbox hitam)** untuk layar 2D seperti *Map Mineral Town*, layar judul, dan FMV agar teks/ikon tidak lagi tertarik lebar.
- **Blit 6-Core Paralel 1:1 & Crisp 1.5× untuk Layar 4:3**: menambahkan fast path 6-core langsung `960×720 → 960×720` (`3X HD`) dan Crisp 1.5× eksak `640×480 → 960×720` (`2X HD`) di `try_direct_hd_vout_present()` maupun `blit_to_vout()`, memangkas waktu blit layar Map dari `15.3 ms` menjadi ~1–2 ms.

## [v1.15.4] — Fix Crash Muat State (`hmbtn_core.elf`)
- **Fix Crash `CE-34878-0` saat Muat State (`hmbtn_savestate.c`)**: `hmbtn_savestate_load_now()` sebelumnya menimpa `host->spu->sequence_context` dengan alamat pointer `PenyuHost*` mentah dari sesi/versi lama di file `.hst`, sehingga tick audio berikutnya langsung segfault ketika `hmbtn_core.elf` dimuat di alamat `mmap` baru. Kini `sequence_context` otomatis di-rebind ke alamat `host` aktif (file `slot1..5.hst` lama di HDD tetap 100% kompatibel) dan `penyu_gpu_sync_hd_from_wide()` dipanggil langsung saat load agar tampilan HD ikut sinkron instan.

## [v1.15.3] — 9× Faster 6-Core Strip-Binned GP0 Rasterizer (`hmbtn_core.elf`)
- **Perbaikan Bug Double-Buffer 50% Core Idle + Dynamic Work-Stealing 24 Strip**: menghitung rentang vertikal HD aktif langsung dari perintah gambar di batch aktif (sebelumnya `min_top`/`max_bot` menyeret buffer frame sebelumnya sehingga 3 dari 6 core selalu menganggur), lalu membagi menjadi 24 strip horizontal dinamis (`__atomic_fetch_add`) agar seluruh 6 core CPU PS4 seimbang penuh.
- **Pre-Parse + CSR Strip Binning + Exact Span + LUT CLUT 4-bit Pra-Modulasi**: poligon di-parse & disetup sekali per batch (bukan diulang 6×/24×), rentang X setiap scanline dihitung eksak sekali per baris tanpa cabang edge di loop piksel, tekstur 4-bit CLUT datar memakai LUT 16-warna pra-modulasi (`mod_clut` + bitmask transparansi eksak), dan billboard karakter memakai jalur Sharp-Bilinear konstan-V per scanline.
- **Deteksi Billboard Karakter Sejajar Layar (`HALUS TEKSTUR: < KARAKTER >`)**: menyaring Sharp-Bilinear hanya pada quad billboard karakter/hewan/NPC yang sejajar layar sehingga ubin tanah, bangunan, atap, dan pagar 3D isometrik tidak ikut terbebani filter 4-texel (hasil benchmark 1-thread WSL: **9,21× lebih cepat** di `3X HD + KARAKTER`, **5,41× lebih cepat** di `3X HD` murni, bit-identik `diffs=0`).

## [v1.15.2] — Fix Hot-Update Core Symbol Loading (`hmbtn_core.elf`)
- **Fix Hot-Update Core di Bootstrapper `v01.15`**: menghapus kode installer PKG lama (`ps4_try_bgft_install_pkg`) beserta 9 simbol PRX internal (`sceAppInstUtil*` / `sceBgft*`) yang tidak dimuat PS4 di userland sandbox (bernilai `NULL` saat boot sehingga memicu fallback ke `v1.15.0`). Seluruh 168 simbol dinamis `hmbtn_core.elf` kini hanya berasal dari modul standar yang aktif saat boot dan langsung termuat di bootstrapper `v01.15` tanpa install PKG ulang.
- **Guard ABI Otomatis di `build_ps4.py`**: menambahkan pengecekan otomatis yang menolak build jika simbol `sceAppInstUtil*` atau `sceBgft*` masuk lagi ke `hmbtn_core.elf`.

## [v1.15.1] — Hot-Update Core `hmbtn_core.elf` (+ PKG `v01.15`)
- **Fused 1-Pass Direct HD Blit (`hd_vram → framebuffer 1280×720`)**: saat gameplay normal tanpa overlay/menu aktif, presentasi `2X HD` dan `3X HD` langsung mengonversi RGB555 dan mem-blit ke framebuffer PS4 dalam 1 pass paralel 6-core tanpa menulis buffer perantara `frame_buf` (menghilangkan ~7.4 MB lalu-lintas memori dan 1 barrier per frame).
- **Optimasi Rasterizer GP0 + Telemetri Per Fase**: memindahkan culling band-Y sebelum setup poligon (`edge()`), menggabungkan validasi & perekaman Ordering Table (OT) menjadi 1 pass, dan menambah log mikrodetik per fase (`ot=X.Xms/N blit=X.Xms thr=N res=R tex=T`) setiap 5 detik di `launcher.log`.

## [v1.15.0] — PKG `v01.15` + `hmbtn_core.elf`
- **Zero-PKG Hot-Update Core (`hmbtn_core.elf`)**: memisahkan `eboot.bin` menjadi bootstrapper permanen (`boot_main.c` + `elf64_core_loader.c` + fallback core bawaan anti-brick) yang memuat engine launcher dinamis `/data/HMBTN_Launcher/hmbtn_core.elf` lewat `mmap(RWX)` + dynamic ELF64 relocation linker. Mulai setelah `v01.15`, semua update launcher dari GitHub cukup unduh `hmbtn_core.elf` (~300 KB) dan **langsung aktif di boot yang sama** tanpa keluar ke XMB, tanpa Package Installer, dan tanpa menghapus ikon. Auto-update game dari server Penyu (`hmgame.dll` + `.hmp`) tetap berjalan utuh.
- **Verifikasi SHA-256 Asset GitHub Native + Drain VideoOut**: parser `hmbtn_ota.c` kini membaca field `"digest": "sha256:..."` langsung dari GitHub Releases API untuk `hmbtn_core.elf` maupun `.pkg`, dan `close_direct_vout()` menunggu flip terakhir selesai sebelum menutup VideoOut agar transisi bootstrapper → core berlangsung mulus.

## [v1.14.0] — PKG `v01.14`
- **Optimasi Performa 6-Core Penuh PS4**: menaikkan worker pool GP0 dari 4 → **6 core CPU PS4** (`scePthreadAttrSetaffinity` core 1–5 + main thread), sekaligus memparalelkan konversi RGB555 `hd_vram → frame_buf` dan blit `720p` (`HD 2X` Crisp 1.5× & `HD 3X` 1:1) di ke-6 core.
- **Mode Default `HALUS TEKSTUR: < KARAKTER >`**: menyaring Sharp-Bilinear **hanya pada quad karakter/hewan/sprite & sprite 2D** (dengan fast path 2-texel 1D untuk garis horizontal/vertikal) tanpa membebani bangunan/tanah 3D yang sudah mulus, memangkas beban CPU filter secara drastis sambil tetap menjaga karakter & dunia sama-sama halus.

## [v1.13.0] — PKG `v01.13`
- **Rasterizer GP0 Paralel 4-Core CPU PS4 (`scePthread`)**: membagi daftar Ordering Table (OT) ke 4 horizontal band sejajar yang dipin ke core CPU berbeda (`scePthreadAttrSetaffinity`) dengan fast path opaque bebas cabang, melesatkan FPS **`2X HD`** dan **`3X HD`** drastis di PS4.
- **Perhalus Karakter & Sprite (`HALUS TEKSTUR: < HALUS TAJAM >`)**: menambahkan filter **Sharp-Bilinear** bebas pembagian (98% kasus opaque) pada poligon 3D/billboard karakter maupun sprite 2D (`draw_rectangle`) yang menjaga bagian tengah texel tetap tajam asli sambil memperhalus tepi transisi antar-piksel (bebas blur, bebas halo hitam, bebas bleed atlas).
- **Kontrol Terpisah ala DuckStation di Menu `L3 + R3`**: **`RESOLUSI 3D`** (`2X HD` / `3X HD` / `1X ASLI`) dan **`HALUS TEKSTUR`** (`HALUS TAJAM` / `BILINEAR` / `MATI`), tersimpan di `settings.cfg` (`res=` & `tex=`).
- **Fix Exit Bersih ke XMB**: mengganti `_Exit(0)` mentah dengan `penyu_gpu_shutdown_workers()` + `sceSystemServiceLoadExec("exit", NULL)` untuk mencegah crash `CE-34878-0` saat keluar ke XMB.

## [v1.12.0] — PKG `v01.12`
- **True Internal Resolution 2× & 3× HD (ala DuckStation)**: mengganti xBRZ/Bilinear yang mengubah/memburamkan tekstur dengan rasterizer resolusi internal asli di `penyu_host_gp0.c` (`hd_vram`, stepper inkremental cepat):
  - **`< HD 2X (480P) >` (default)**: render 3D internal `852×480` dengan tekstur 100% asli tajam + upscale **Crisp 1.5×** (`[A, avg(A,B), B]`, bebas blur) ke `1280×720` + de-dither.
  - **`< HD 3X (720P) >`**: render 3D internal `1278×720` native 1:1 ke `1280×720` (ketajaman tepi poligon 3D maksimal tanpa blur).
  - **`< SHARP 1X >`** & **`< ASLI (PS1) >`**: tetap tersedia di menu **L3 + R3 → `FILTER GAMBAR`**, dengan UI/HUD otomatis tajam di semua skala (`ui_scale`).
- **Fix Overwrite PKG di PS4**: mengunci `VERSION` (`param.sfo` master version) pada `"01.00"` dan hanya menaikkan `APP_VER` (`"01.12"`) agar update PKG berikutnya dapat langsung menimpa di GoldHEN Package Installer tanpa perlu menghapus aplikasi lama.

## [v1.11.0] — PKG `v01.11`
- **Engine Perhalus Gambar & Tekstur HD (ala DuckStation)**: menambahkan modul `hmbtn_scaler.c` dengan **xBRZ 3× multithread** (4 thread `scePthread` di CPU Jaguar PS4, skala eksak `426×240 → 1278×720` + de-dither), **Bilinear 3D** pada `draw_triangle()` di `penyu_host_gp0.c` (dengan clamp batas UV segitiga untuk mencegah bleed atlas & alpha-safe), **Bilinear 720p** separable, serta mode **Asli (Nearest)**.
- **Pilihan `FILTER GAMBAR` di Menu L3 + R3**: dapat diganti instan saat bermain (`< XBRZ 3X HD >`, `< BILINEAR 3D >`, `< BILINEAR >`, `< ASLI >`) dan tersimpan otomatis di `settings.cfg` (`filter=0..3`, default `XBRZ 3X HD`).

## [v1.10.0] — PKG `v01.10`
- **Fix Download PKG GitHub Self-Updater di PS4**: beralih ke endpoint API asset (`api.github.com/repos/.../releases/assets/<id>` dengan header `Accept: application/octet-stream`, header respons hanya ~2 KB vs 5,7 KB pada URL web `github.com` yang melampaui batas header default `libSceHttp`), menaikkan `sceHttpSetResponseHeaderMaxSize` ke 32 KB + pool HTTP ke 256 KB + timeout baca 15 detik, dan menambah `fflush(log)` di semua jalur error `HMBTN UPD:`.

## [v1.9.0] — PKG `v01.09`
- **Fix Crash `TRAP=5` (`Unsupported GP0 opcode 0xa0`)**: mengimplementasikan GP0 `0xa0..0xbf` (Copy Rectangle CPU → VRAM) dan `0xc0..0xdf` di `penyu_host_gp0.c`, serta menyamakan penanganan opcode tak dikenal dengan host Penyu asli (log sekali & lewati 1 word, tidak lagi mematikan guest).
- **Optimasi Performa / FPS**: mendeduplikasi log `bridge_w2c_note_mismatch` per index agar tidak melakukan ratusan kali `fflush()` ke HDD PS4 saat gameplay.

## [v1.8.0] — PKG `v01.08`
- **Perbaikan Label Cheat**: mencocokkan seluruh 8 label cheat di menu **L3 + R3** dengan tabel bitmask asli `hmgame.dll` (`0x736200`), memperbaiki `0x0002` (*Exp Alat Penuh 100%*), `0x0400` (*Hati Bachelorette Penuh*), dan `0x1000` (*Hati Kurcaci Penuh*).
- **Ganti Bahasa Game (`ID` / `EN`) di Menu L3 + R3**: menambahkan opsi `BAHASA GAME` (`< INDONESIA >` / `< ENGLISH >`) yang langsung menulis `variant=id/en` ke `settings.cfg` dan menampilkan notifikasi toast restart.

## [v1.7.0] — PKG `v01.07`
- **Save State & Load State (5 Slot)**: menambahkan sub-menu `SIMPAN / MUAT STATE` di menu **L3 + R3**, dieksekusi aman pada checkpoint `w2c_host_config(0x400)` dengan verifikasi `guest_sp`, `variant_id`, `pack_crc32`, dan `CRC-32` payload atomik ke `/data/HMBTN_Launcher/states/slot1..5.hst`, lengkap dengan notifikasi toast HUD.
- **GitHub Releases Self-Updater**: menambahkan pengecekan otomatis `releases/latest` GitHub saat boot, pengunduhan PKG dengan redirect follower `302` (`Location:`) dan verifikasi `\x7fCNT` + ukuran + SHA-256 ke `/data/pkg/`, serta auto-install lewat `libSceBgft` + `libSceAppInstUtil` dengan fallback 1-klik ke GoldHEN Package Installer.

## [v1.5.0] — PKG `v01.05`
- Menghapus opsi `LAYAR` dari menu **L3 + R3** dan mengunci tampilan secara permanen pada widescreen native **16:9** (`SCREEN_WIDE_16_9`).

## [v1.4.0] — PKG `v01.04`
- **Perbaikan Bug Cache Rebuild Setiap Boot di PS4**: mengganti seluruh pembacaan `stat().st_size` / `fstat().st_size` yang bermasalah akibat mismatch ABI `<bits/stat.h>` OpenOrbis dengan `fseeko(SEEK_END)` + `ftello()` di `hmbtn_patcher.c`.
- Mengganti cache OTA `ota_cache.txt` dari `(st_size, st_mtime)` ke ukuran eksak + fingerprint FNV-1a 64-bit dari sampel 12 KB agar 100% bebas ketergantungan `struct stat`.

## [v1.3.0] — PKG `v01.03`
- Menyembunyikan progress bar (`percent = -1`) pada fase status cepat (`CHECKING ONLINE UPDATES...`, `CHECKING GAME FILES...`, `LOADING PE64 MODULE...`) dan cache hit patcher sehingga progress bar hanya tampil saat benar-benar mengunduh atau melakukan patching.
- Menambahkan cache SHA-256 lokal (`ota_cache.txt`) agar boot ulang tidak menghitung ulang SHA-256 29 MB setiap kali.

## [v1.2.0] — PKG `v01.02`
- **Built-in Game Data Auto-OTA di PS4**: mengintegrasikan `libSceHttp` + `libSceSsl` + `libSceNet` untuk cek `hmbtn-loader.json` dan unduh atomik terverifikasi SHA-256 langsung dari PS4 (aman offline, tombol `O` untuk skip, mengabaikan kill-switch remote).
- Menambahkan toggle **`AUTO-CEK UPDATE: NYALA/MATI`** di menu **L3 + R3** (`ota=1/0` di `settings.cfg`) sambil mempertahankan `variant=`.

## [v1.1.0] — PKG `v01.01`
- **Dukungan Penyu v2.0+**: auto-resolver 45 simbol dari `hmgame.dll` yang di-strip (`.pdata`/AOB/xref), dukungan patch standalone `HMBTNHP1` (`.hmp`), opcode PRNG `0x2e03xxxx` di `w2c_host_config`, dan auto-deteksi dual mode v2.0 / v1.x.
- Menambahkan aplikasi pendamping Windows **PC OTA Downloader & FTP Sync** (`tools/hmbtn_updater.py` + `HMBTN_Updater.bat`).

## [v1.0.0] — PKG `v01.00`
- Rilis perdana PS4 Dynamic PE64 Launcher (`HMBT00003`): loader Win64 PE64 + `ms_abi` bridge + patcher `HMBTNHPS` murni C + dekompresor RFC 1950/1951 `tinfl.c` + direct `sceVideoOut` 1280×720 + menu in-game **L3 + R3** (terverifikasi berjalan normal di PS4 asli).
