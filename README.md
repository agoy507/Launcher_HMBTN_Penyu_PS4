# Harvest Moon: Back to Nature — PS4 Dynamic PE64 Launcher (`HMBT00003` v01.16)

Launcher PS4 standalone untuk menjalankan port **Harvest Moon: Back to Nature (Si Penyu)** versi Windows x86-64 (**v2.0+ `hmgame.dll` + `.hmp`** maupun **v1.x `HarvestMoonBTN.exe`**) secara dinamis langsung di PS4 GoldHEN, tanpa perlu mengemas ulang PKG tiap kali ada update game dari Penyu.

- **Title ID**: `HMBT00003`
- **Content ID**: `UP0000-HMBT00003_00-HMBTNLAUNCHER001`
- **Versi PKG Terbaru**: `v01.16` (GitHub Release `v1.16.0`, Full PKG standalone + mendukung **Zero-PKG Hot-Update Core `hmbtn_core.elf`**)
- **Target Hardware**: PS4 / PS4 Pro dengan GoldHEN

---

## Daftar Isi

1. [Fitur Utama](#fitur-utama)
2. [Instalasi Pertama Kali di PS4](#instalasi-pertama-kali-di-ps4)
3. [Struktur Folder Data di PS4](#struktur-folder-data-di-ps4)
4. [Kontrol & Menu In-Game (L3 + R3)](#kontrol--menu-in-game-l3--r3)
5. [Save State & Load State (5 Slot)](#save-state--load-state-5-slot)
6. [Daftar Cheat](#daftar-cheat)
7. [Auto-Update di PS4 & PC Updater](#auto-update-di-ps4--pc-updater)
8. [Konfigurasi `settings.cfg`](#konfigurasi-settingscfg)
9. [Build dari Source](#build-dari-source)
10. [Dokumentasi Lanjutan](#dokumentasi-lanjutan)

---

## Fitur Utama

- **Dynamic PE64 Loader + `ms_abi` Bridge**: memuat langsung `hmgame.dll` (v2.0+ stripped PE64 via auto-resolver `.pdata`/AOB/xref) atau `HarvestMoonBTN.exe` (v1.x monolith) pada PS4 dengan triple-buffered 1280×720 direct `sceVideoOut`, **widescreen 16:9 penuh** pada gameplay 3D, serta **rasio asli 4:3 terpusat (`960×720`)** pada layar 2D (*Map Mineral Town*, judul, dan FMV) tanpa stretch.
- **Rasterizer Strip-Binned 6-Core HD 2×/3× + Filter Tekstur Karakter**: merender dunia 3D di resolusi internal **2× (`852×480`)** atau **3× (`1278×720`)** secara paralel di **6 core CPU PS4 (`scePthread` dynamic work-stealing)** lengkap dengan 1-pass direct HD blit ke VideoOut. Dilengkapi kontrol terpisah di menu **L3 + R3**: **`RESOLUSI 3D`** (`2X HD (480P)` / `3X HD (720P)` / `1X ASLI`) dan **`HALUS TEKSTUR`** (`KARAKTER` Sharp-Bilinear khusus quad billboard karakter/sprite sejajar layar / `SEMUA` / `MATI (ASLI)`).
- **Save State & Load State (5 Slot)**: simpan dan muat kondisi permainan di tengah gameplay langsung dari menu **L3 + R3** (`SIMPAN / MUAT STATE`), dieksekusi di checkpoint aman `w2c_host_config(0x400)` dengan verifikasi `guest_sp`, `CRC-32`, rebind pointer SPU otomatis, serta sinkronisasi `hd_vram` instan.
- **Built-in Game Data Auto-OTA (`libSceHttp` + `libSceSsl`)**: otomatis mengecek `hmbtn-loader.json` saat boot, mengunduh hanya file yang berubah (`hmgame.dll`, `patch_id.hmp`, `patch_en.hmp`) dengan verifikasi SHA-256 penuh dan cache fingerprint lokal (`ota_cache.txt`). Bebas kill-switch remote, aman offline, dan bisa dimatikan dari menu **L3 + R3**.
- **Zero-PKG Hot-Update Core (`hmbtn_core.elf`, ~345 KB)**: cukup instal PKG `v01.16` sekali saja (`eboot.bin` sudah tertanam core `v1.16.0` lengkap untuk pemakaian offline); setiap rilis launcher berikutnya otomatis mengunduh `hmbtn_core.elf` dari GitHub Releases (terverifikasi header ELF64 + ukuran + SHA-256) ke `/data/HMBTN_Launcher/hmbtn_core.elf` dan **langsung aktif pada boot yang sama** tanpa keluar ke XMB, tanpa Package Installer, dan tanpa menghapus ikon (dengan fallback otomatis ke core bawaan `eboot.bin` jika file rusak). Auto-update game dari server Penyu (`hmgame.dll` + `.hmp`) tetap berjalan penuh seperti biasa.
- **Native Patcher + Smart Cache**: mendukung `HMBTNHP1` (`.hmp` v2.0+) dan `HMBTNHPS` (`.exe` v1.x) menggunakan disc PS1 USA original (`SLUS-01115`, `disc.bin`) dan membangun ulang `/data/HMBTN_Launcher/cache/` hanya ketika file patch berubah.
- **Ganti Bahasa Game (`ID` / `EN`) & Bahasa Menu langsung dari Stik**: tanpa perlu edit file manual.

---

## Instalasi Pertama Kali di PS4

### Prasyarat
- PS4 dengan **GoldHEN** aktif.
- File Full PKG launcher: `UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg` (`v01.16`, unduh dari halaman [GitHub Releases](https://github.com/agoy507/Launcher_HMBTN_Penyu_PS4/releases) atau folder `releases/`).
- Image disc PS1 original **Harvest Moon: Back to Nature (USA / SLUS-01115)** berformat `.bin` raw Mode 2 (`2352` byte per sektor — **bukan `.iso`**), diberi nama `disc.bin` *(atau isi ekstraknya berupa `A_FILE.BIN` + folder `STR/`)*.

### Langkah Instalasi

1. **Install PKG Launcher di PS4**
   - Salin `UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg` ke root flashdisk USB (format **exFAT**) atau kirim lewat FTP ke `/data/pkg/`.
   - Di PS4, buka **GoldHEN → Package Installer** lalu pilih PKG tersebut untuk di-install.

2. **Siapkan Folder Data `/data/HMBTN_Launcher/` di PS4**
   File lain (`cache/`, `states/`, `slot1.mcr`, `slot2.mcr`, `settings.cfg`, `ota_cache.txt`, `launcher.log`) akan dibuat otomatis oleh launcher saat pertama kali dijalankan.

   - **Jika PS4 terhubung ke internet (Minimal — paling simpel):**
     ```text
     /data/HMBTN_Launcher/
     └── disc/
         └── disc.bin        <-- Wajib siapkan sendiri (PS1 USA SLUS-01115; atau A_FILE.BIN + STR/)
     ```
     *(Saat launcher dibuka, `hmgame.dll` dan `patch_id.hmp` otomatis diunduh dari server Penyu serta diverifikasi SHA-256.)*

   - **Jika PS4 offline (Tanpa internet di PS4):**
     Jalankan `HMBTN_Updater.bat` (atau `python tools/hmbtn_updater.py --download`) di PC Windows untuk mengunduh `hmgame.dll`, `patch_id.hmp`, dan (opsional) `patch_en.hmp`, lalu susun menjadi:
     ```text
     /data/HMBTN_Launcher/
     ├── hmgame.dll          <-- Hasil unduhan HMBTN_Updater.bat
     ├── patch_id.hmp        <-- Hasil unduhan HMBTN_Updater.bat (Bahasa Indonesia)
     ├── patch_en.hmp        <-- Opsional (Bahasa Inggris)
     └── disc/
         └── disc.bin        <-- Disc PS1 USA original (SLUS-01115)
     ```

   Pilih salah satu cara menyalin folder `HMBTN_Launcher` ke `/data/` di PS4:

   - **Cara A — Lewat FTP (FileZilla + GoldHEN FTP)**
     1. Di PS4, buka **GoldHEN → Server Settings → Enable FTP Server** (catat IP PS4 yang tampil, misal `10.0.0.90` port `2121`).
     2. Di PC, buka **FileZilla**: isi **Host** = IP PS4, **Port** = `2121` (Username & Password biarkan kosong), lalu klik **Quickconnect**.
     3. Di panel kanan (PS4), masuk ke folder `/data/`.
     4. Drag-and-drop folder `HMBTN_Launcher` dari PC ke dalam `/data/` sehingga hasilnya menjadi `/data/HMBTN_Launcher/disc/disc.bin` (dan file `.dll`/`.hmp` di `/data/HMBTN_Launcher/` jika offline).
     5. *(Alternatif cepat untuk file v2.0)*: cukup pakai `HMBTN_Updater.bat` → masukkan IP PS4 → klik kirim ke PS4 lewat FTP.

   - **Cara B — Lewat Flashdisk USB (exFAT) + PS4-Xplorer**
     1. Di PC, siapkan folder `HMBTN_Launcher` beserta isinya di root flashdisk USB (format **exFAT**).
     2. Colok flashdisk ke PS4, lalu buka aplikasi **PS4-Xplorer**.
     3. Tekan **R1** (atau masuk ke `/mnt/usb0/`) → arahkan ke folder `HMBTN_Launcher` → tekan **Segitiga** → pilih **Copy**.
     4. Masuk ke `/data/` → tekan **Segitiga** → pilih **Paste** dan tunggu hingga selesai.
     5. Pastikan path akhirnya persis `/data/HMBTN_Launcher/disc/disc.bin` (perhatikan huruf besar/kecil: `HMBTN_Launcher`, `disc`, `disc.bin`).

3. **Jalankan Game**
   - Buka **Harvest Moon: BTN Launcher** dari XMB PS4.
   - Pada boot pertama (atau setiap kali `.hmp` berubah), launcher akan membangun cache aset di `/data/HMBTN_Launcher/cache/` (muncul progress bar `0%–100%` sekali saja).
   - Mulai boot ke-2 dan seterusnya, cache langsung `HIT` dan game langsung terbuka tanpa progress bar.

---

## Struktur Folder Data di PS4

Semua data pengguna, save game, state, cache, dan log tersimpan di `/data/HMBTN_Launcher/` (terpisah dari PKG, sehingga update PKG **tidak menghapus save data**):

```text
/data/HMBTN_Launcher/
├── hmgame.dll               # Biner game v2.0+ (otomatis diprioritaskan jika ada)
├── patch_id.hmp             # Patch bahasa Indonesia v2.0+ (HMBTNHP1)
├── patch_en.hmp             # Patch bahasa Inggris v2.0+ (opsional / otomatis saat variant=en)
├── HarvestMoonBTN.exe       # Opsional: fallback mode v1.x monolith (jika hmgame.dll tidak ada)
├── hmbtn_core.elf           # Core hot-update dinamis (otomatis dibuat saat ada rilis launcher baru)
├── hmbtn_core.ver           # Penanda versi hmbtn_core.elf aktif
├── disc/
│   └── disc.bin             # Disc PS1 USA original (SLUS-01115, 2352 byte/sektor; atau A_FILE.BIN + STR/)
├── cache/
│   ├── A_FILE.BIN           # Aset hasil patch otomatis
│   ├── A_FILE.HDT
│   ├── STR/
│   └── cache_state.txt      # Penanda CRC/ukuran patch aktif agar tidak patch ulang tiap boot
├── states/
│   └── slot1.hst .. slot5.hst  # File Save State (format HMBTNPS4 + CRC-32)
├── slot1.mcr                # Memory Card PS1 Slot 1 (131,072 byte, auto-create)
├── slot2.mcr                # Memory Card PS1 Slot 2 (131,072 byte, auto-create)
├── settings.cfg             # Pengaturan menu, volume, bahasa game, dan toggle OTA
├── ota_cache.txt            # Cache fingerprint 12 KB + SHA-256 lokal agar cek OTA instan
└── launcher.log             # Log diagnostik lengkap setiap sesi
```

---

## Kontrol & Menu In-Game (L3 + R3)

### Membuka & Navigasi Menu
- **Buka / Tutup Menu**: tekan **`L3 + R3`** bersamaan (atau **`L1 + R1 + Touchpad`**).
- **Navigasi**: **D-Pad Atas/Bawah** pilih baris, **D-Pad Kiri/Kanan** geser opsi, **`X`** konfirmasi/aktifkan, **`O`** kembali/tutup.
- **Skip OTA saat Boot**: tekan **`O`** saat layar cek update/download tampil.

### Daftar Opsi Menu Utama (`MENU HMBTN - PS4`)

| No | Opsi (ID) | Opsi (EN) | Fungsi |
|---|---|---|---|
| 1 | `SIMPAN / MUAT STATE` | `SAVE / LOAD STATE` | Membuka sub-menu Save/Load State (5 slot) |
| 2 | `RESOLUSI 3D` | `3D RESOLUTION` | Mengatur resolusi internal render (`2X HD (480P)` / `3X HD (720P)` / `1X ASLI`) |
| 3 | `HALUS TEKSTUR` | `SMOOTH TEXTURE` | Mengatur filter tekstur (`KARAKTER` / `SEMUA` / `MATI (ASLI)`) |
| 4 | `TAMPILKAN FPS` | `SHOW FPS` | Menampilkan/menyembunyikan HUD FPS di pojok kiri atas |
| 5 | `VOLUME` | `VOLUME` | Mengatur volume audio (`SENYAP` / `20%`–`100%`) |
| 6 | `CHEAT` | `CHEATS` | Membuka sub-menu 8 cheat bawaan `hmgame.dll` |
| 7 | `BAHASA MENU` | `MENU LANGUAGE` | Mengubah bahasa antarmuka menu L3+R3 (`INDONESIA` / `ENGLISH`) |
| 8 | `BAHASA GAME` | `GAME LANGUAGE` | Mengubah varian game (`INDONESIA` / `ENGLISH`, berlaku setelah buka ulang game) |
| 9 | `AUTO-CEK UPDATE` | `AUTO UPDATE` | Menyalakan/mematikan cek OTA & Hot-Update saat boot (`NYALA` / `MATI`) |
| 10 | `LANJUTKAN GAME` | `RESUME GAME` | Menutup menu dan kembali bermain |
| 11 | `KELUAR GAME` | `QUIT GAME` | Menyimpan pengaturan lalu keluar rapi ke XMB PS4 |

> Output VideoOut berjalan di **1280×720** dengan **Widescreen 16:9 penuh** pada gameplay 3D dan **4:3 asli terpusat (`960×720`)** pada layar 2D seperti *Map Mineral Town*, layar judul, dan FMV.

---

## Save State & Load State (5 Slot)

Masuk ke **`L3 + R3` → `SIMPAN / MUAT STATE`**:
- **SLOT**: tekan Kiri/Kanan atau `X` untuk memilih **Slot 1 sampai 5** (status `[ADA]`/`[KOSONG]` dan ringkasan `SLOTS: 1:OK 2:-- ...` tampil langsung).
- **SIMPAN STATE**: tekan **`X`** — menu menutup, state disimpan tepat pada frame checkpoint aman (`w2c_host_config(0x400)`), dan muncul notifikasi hijau `STATE N TERSIMPAN!` di pojok kanan atas.
- **MUAT STATE**: tekan **`X`** — memverifikasi `variant_id`, `pack_crc32`, `guest_sp`, dan `CRC-32` seluruh payload (~21 MB) sebelum menyentuh memori game aktif, lalu memulihkan RAM guest, VRAM, GPU, dan seluruh state audio/SPU/XA.

> Catatan: jika diaktifkan pada adegan yang belum memanggil checkpoint `0x400` (misal beberapa transisi/FMV), permintaan otomatis dibatalkan setelah ~1,5 detik dengan notifikasi `TIDAK BISA DI SCENE INI`. File state dari versi `.hmp` atau bahasa game berbeda otomatis ditolak dengan notifikasi `STATE N TIDAK COCOK` agar tidak merusak permainan.

---

## Daftar Cheat

Masuk ke **`L3 + R3` → `CHEAT`**. Seluruh 8 bitmask diverifikasi langsung terhadap tabel cheat internal `hmgame.dll` (`0x736200`):

| Bitmask | Tipe | Nama (ID) | Nama (EN) |
|---|---|---|---|
| `0x0001` | Toggle (`NYALA`/`MATI`) | `STAMINA ANTI LELAH` | `NO TIREDNESS` |
| `0x0002` | Toggle (`NYALA`/`MATI`) | `EXP ALAT PENUH (100%)` | `MAX TOOL EXP (100%)` |
| `0x0100` | Sekali pakai (`PAKAI`) | `+50.000 G` | `+50.000 G` |
| `0x0200` | Sekali pakai (`PAKAI`) | `+100 KAYU` | `+100 LUMBER` |
| `0x0400` | Sekali pakai (`PAKAI`) | `HATI BACHELORETTE PENUH` | `MAX BACHELORETTE HEARTS` |
| `0x0800` | Sekali pakai (`PAKAI`) | `+100 PAKAN TERNAK` | `+100 ANIMAL FEED` |
| `0x1000` | Sekali pakai (`PAKAI`) | `HATI KURCACI PENUH` | `MAX SPRITE HEARTS` |
| `0x2000` | Sekali pakai (`PAKAI`) | `HATI HEWAN PENUH` | `MAX ANIMAL HEARTS` |

---

## Auto-Update di PS4 & PC Updater

### 1. Auto-Update Langsung di PS4 (Built-in)
Selama **AUTO-CEK UPDATE** dalam posisi **NYALA** (`ota=1`), setiap kali launcher dibuka:
1. **Zero-PKG Hot-Update Core (GitHub Releases)**: bootstrapper mengecek `releases/latest` di repo GitHub ini. Jika rilis baru menyertakan `hmbtn_core.elf` (~345 KB), core baru otomatis diunduh ke `/data/HMBTN_Launcher/hmbtn_core.elf`, diverifikasi ukuran + SHA-256 + header ELF64, lalu **langsung dijalankan di boot yang sama tanpa install PKG**. Jika suatu rilis hanya menyediakan PKG tanpa `hmbtn_core.elf`, launcher menawarkan unduh `.pkg` terverifikasi ke `/data/pkg/` untuk di-install lewat **GoldHEN → Package Installer**.
2. **Game Data Auto-OTA**: mengecek `https://sipenyu.attractively.site/files/hmbtn-loader.json` dan membandingkan SHA-256 lokal lewat cache cepat `ota_cache.txt`. Jika semua sudah terbaru, tidak ada progress bar yang muncul dan game langsung jalan.

### 2. PC OTA Updater & FTP Sync (Alternatif dari Windows)
Jika PS4 tidak dihubungkan ke internet, gunakan aplikasi pendamping Windows tanpa dependensi tambahan (`HMBTN_Updater.bat` untuk GUI, atau CLI):

```powershell
# Cek versi terbaru di server vs lokal
python E:\PS4\hmbtn-launcher\tools\hmbtn_updater.py --check

# Unduh file yang berubah saja ke folder HMBTN_Launcher/
python E:\PS4\hmbtn-launcher\tools\hmbtn_updater.py --download

# Unduh lalu langsung kirim ke PS4 lewat GoldHEN FTP
python E:\PS4\hmbtn-launcher\tools\hmbtn_updater.py --download --push-ps4 --ps4-ip 10.0.0.90
```

---

## Konfigurasi `settings.cfg`

Tersimpan otomatis di `/data/HMBTN_Launcher/settings.cfg`:

```ini
screen=0
res=0
tex=0
fps=0
volume=100
lang=0
ota=1
variant=id
```

- `screen`: selalu dikunci `0` (Widescreen 16:9 pada gameplay 3D, auto 4:3 pada layar 2D).
- `res`: resolusi internal (`0` = `2X HD (480P)`, `1` = `3X HD (720P)`, `2` = `1X ASLI`).
- `tex`: filter tekstur (`0` = `KARAKTER`, `1` = `SEMUA`, `2` = `MATI (ASLI)`).
- `fps`: `0` = mati, `1` = tampilkan HUD FPS.
- `volume`: `0`, `20`, `40`, `60`, `80`, atau `100`.
- `lang`: bahasa menu L3+R3 (`0` = Indonesia, `1` = English).
- `ota`: auto-cek update saat boot (`1` = nyala, `0` = mati).
- `variant`: bahasa game (`id` = Indonesia/`gameid`, `en` = English/`gameen`).

---

## Build dari Source

### Prasyarat Build (Windows 10/11 x64)
- **OpenOrbis PS4 Toolchain** (default path: `E:\PS4\OpenOrbis\OpenOrbis\PS4Toolchain`, atau atur env `OO_PS4_TOOLCHAIN`).
- **LLVM Clang + `ld.lld`** (default path: `C:\Program Files\LLVM\bin`, atau atur env `LLVM_BIN`).
- **Python 3.10+**.

### Perintah Build & Validasi PKG

```powershell
python E:\PS4\hmbtn-launcher\build_ps4.py
```

Skrip ini otomatis mengompilasi `hmbtn_core.elf` (dan memverifikasi ABI simbolnya terhadap `boot_main.c`), membangun `eboot.bin` dengan `-std=gnu17 -O3 -march=btver2 -Wall -Wextra -Werror`, menautkan ELF x86-64 FreeBSD12/PS4 dengan `ld.lld --no-undefined`, membungkus `param.sfo` & `launcher.gp4`, mem-build PKG, dan menjalankan 30/30 pemeriksaan `PkgTool.Core.exe pkg_validate`.

Output build: `E:\PS4\hmbtn-launcher\build\hmbtn_core.elf` dan `E:\PS4\hmbtn-launcher\build\UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg`.

---

## Dokumentasi Lanjutan

- [Arsitektur Teknis & Internals (`docs/ARCHITECTURE.md`)](docs/ARCHITECTURE.md) — detail PE64 loader, `ms_abi` bridge, format patcher, format save state, OTA, dan pengujian WSL.
- [Panduan Troubleshooting (`docs/TROUBLESHOOTING.md`)](docs/TROUBLESHOOTING.md) — solusi error umum, baca log, izin folder PS4, dan reset cache.
- [Riwayat Perubahan (`CHANGELOG.md`)](CHANGELOG.md) — catatan lengkap setiap rilis dari `v1.0.0` hingga `v1.16.0`.
