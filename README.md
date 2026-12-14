# Harvest Moon: Back to Nature — PS4 Launcher (`HMBT00003` v1.17.0)

Launcher PS4 untuk menjalankan **Harvest Moon: Back to Nature (Si Penyu)** versi Windows x86-64 (**v2.0+ `hmgame.dll` + `.hmp`** maupun **v1.x `HarvestMoonBTN.exe`**) di PS4 GoldHEN, lengkap dengan dukungan **Auto-OTA** dan **Hot-Update Core** tanpa perlu mengemas ulang PKG saat game atau core diperbarui.

- **Title ID**: `HMBT00003`
- **Content ID**: `UP0000-HMBT00003_00-HMBTNLAUNCHER001`
- **Versi Terbaru**: `v1.17.0` ([GitHub Releases](https://github.com/agoy507/Launcher_HMBTN_Penyu_PS4/releases/latest))
- **Target Hardware**: PS4 / PS4 Pro dengan GoldHEN

---

## Daftar Isi

1. [Fitur Utama](#fitur-utama)
2. [Instalasi Pertama Kali di PS4](#instalasi-pertama-kali-di-ps4)
3. [Struktur Folder Data di PS4](#struktur-folder-data-di-ps4)
4. [Kontrol & Menu In-Game (L3 + R3)](#kontrol--menu-in-game-l3--r3)
5. [Save State & Load State (5 Slot)](#save-state--load-state-5-slot)
6. [Daftar Cheat](#daftar-cheat)
7. [Auto-Update OTA di PS4](#auto-update-ota-di-ps4)
8. [Konfigurasi `settings.cfg`](#konfigurasi-settingscfg)

---

## Fitur Utama

- **Tampilan Widescreen 16:9 & Rasio 4:3 Otomatis**: layar 1280×720 penuh 16:9 pada gameplay 3D, serta rasio asli 4:3 terpusat (`960×720`) pada layar 2D (*Map Mineral Town*, judul, dan FMV) agar tidak melebar.
- **Render HD Native RGBA8888 (2× / 3×) & Halus Tekstur**: mendukung resolusi internal `2X HD (480P)`, `3X HD (720P)`, dan `1X ASLI`, serta pilihan filter tekstur `KARAKTER`, `SEMUA`, atau `MATI (ASLI)` langsung dari menu **L3 + R3**.
- **Save State & Load State (5 Slot)**: simpan dan muat kondisi permainan kapan saja di tengah gameplay lewat menu **L3 + R3** (`SIMPAN / MUAT STATE`).
- **Auto-OTA Data Game Penyu**: otomatis mengecek update `hmgame.dll` dan file patch `.hmp` dari server Penyu saat boot (bisa dikonfirmasi/ditunda atau dimatikan dari menu **L3 + R3**).
- **Hot-Update Core Launcher (`hmbtn_core.elf`)**: cukup install Full PKG sekali; update launcher berikutnya otomatis diunduh sebagai `hmbtn_core.elf` ke `/data/HMBTN_Launcher/hmbtn_core.elf` dan langsung aktif pada boot yang sama tanpa install ulang PKG lewat Package Installer.
- **Ganti Bahasa Game (`ID` / `EN`) & Bahasa Menu langsung dari Stik**: tanpa perlu edit file manual.

---

## Instalasi Pertama Kali di PS4

### Prasyarat
- PS4 dengan **GoldHEN** aktif.
- File Full PKG launcher: `UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg` (unduh dari halaman [GitHub Releases](https://github.com/agoy507/Launcher_HMBTN_Penyu_PS4/releases/latest) atau folder `releases/`).
- Image disc PS1 original **Harvest Moon: Back to Nature (USA / SLUS-01115)** berformat `.bin` raw Mode 2 (`2352` byte per sektor — **bukan `.iso`**), diberi nama `disc.bin` *(atau isi ekstraknya berupa `A_FILE.BIN` + folder `STR/`)*.

### Langkah Instalasi

1. **Install PKG Launcher di PS4**
   - Salin `UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg` ke root flashdisk USB (format **exFAT**) atau kirim lewat FTP ke `/data/pkg/`.
   - Di PS4, buka **GoldHEN → Package Installer** lalu pilih PKG tersebut untuk di-install.

2. **Siapkan Folder Data `/data/HMBTN_Launcher/` di PS4**
   File pendukung (`cache/`, `states/`, `slot1.mcr`, `slot2.mcr`, `settings.cfg`, `ota_cache.txt`, `launcher.log`) akan dibuat otomatis oleh launcher saat pertama kali dijalankan.

   - **Jika PS4 terhubung ke internet (Minimal):**
     ```text
     /data/HMBTN_Launcher/
     └── disc/
         └── disc.bin        <-- Wajib siapkan sendiri (PS1 USA SLUS-01115; atau A_FILE.BIN + STR/)
     ```
     *(Saat launcher dibuka, `hmgame.dll`, `patch_id.hmp`, dan `hmbtn_core.elf` terbaru otomatis diunduh dan diverifikasi.)*

   - **Jika PS4 offline (Tanpa internet di PS4):**
     Salin manual file game Penyu (`hmgame.dll`, `patch_id.hmp`, dan opsional `patch_en.hmp`) serta `releases/hmbtn_core.elf` ke `/data/HMBTN_Launcher/`:
     ```text
     /data/HMBTN_Launcher/
     ├── hmbtn_core.elf      <-- Opsional: core launcher terbaru dari folder releases/
     ├── hmgame.dll          <-- Biner game v2.0+ Penyu
     ├── patch_id.hmp        <-- Patch bahasa Indonesia v2.0+
     ├── patch_en.hmp        <-- Opsional (Bahasa Inggris)
     └── disc/
         └── disc.bin        <-- Disc PS1 USA original (SLUS-01115)
     ```

   Pilih salah satu cara menyalin ke `/data/` di PS4:

   - **Cara A — Lewat FTP (FileZilla + GoldHEN FTP)**
     1. Di PS4, buka **GoldHEN → Server Settings → Enable FTP Server** (catat IP PS4 yang tampil, misal `10.0.0.90` port `2121`).
     2. Di PC, buka **FileZilla**: isi **Host** = IP PS4, **Port** = `2121` (Username & Password kosong), lalu klik **Quickconnect**.
     3. Di panel kanan (PS4), masuk ke `/data/` lalu salin folder `HMBTN_Launcher` ke dalamnya hingga terbentuk `/data/HMBTN_Launcher/disc/disc.bin`.

   - **Cara B — Lewat Flashdisk USB (exFAT) + PS4-Xplorer**
     1. Siapkan folder `HMBTN_Launcher` beserta isinya di root flashdisk USB (format **exFAT**).
     2. Colok flashdisk ke PS4, buka **PS4-Xplorer**, masuk ke `/mnt/usb0/`, salin folder `HMBTN_Launcher` lalu tempel ke `/data/`.
     3. Pastikan path akhirnya persis `/data/HMBTN_Launcher/disc/disc.bin` (perhatikan huruf besar/kecil).

3. **Jalankan Game**
   - Buka **Harvest Moon: BTN Launcher** dari XMB PS4.
   - Pada boot pertama (atau saat `.hmp` berubah), launcher membangun cache aset di `/data/HMBTN_Launcher/cache/` (0%–100% sekali saja).
   - Boot berikutnya langsung membuka game tanpa menunggu proses patch ulang.

---

## Struktur Folder Data di PS4

Semua save data, state, pengaturan, dan log berada di `/data/HMBTN_Launcher/` (terpisah dari PKG, sehingga update PKG **tidak menghapus save data**):

```text
/data/HMBTN_Launcher/
├── hmgame.dll               # Biner game v2.0+ Penyu
├── patch_id.hmp             # Patch bahasa Indonesia v2.0+
├── patch_en.hmp             # Patch bahasa Inggris v2.0+ (opsional saat variant=en)
├── HarvestMoonBTN.exe       # Opsional: mode v1.x (jika hmgame.dll tidak dipakai)
├── hmbtn_core.elf           # Core hot-update dinamis terbaru
├── hmbtn_core.ver           # Penanda versi hmbtn_core.elf aktif
├── disc/
│   └── disc.bin             # Disc PS1 USA original (SLUS-01115, 2352 byte/sektor)
├── cache/                   # Cache aset hasil patch otomatis
├── states/
│   └── slot1.hst .. slot5.hst  # File Save State (5 slot)
├── slot1.mcr                # Memory Card PS1 Slot 1 (auto-create)
├── slot2.mcr                # Memory Card PS1 Slot 2 (auto-create)
├── settings.cfg             # Pengaturan menu, volume, bahasa game, dan toggle OTA
├── ota_cache.txt            # Cache hash OTA lokal
└── launcher.log             # Log sesi launcher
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
| 6 | `CHEAT` | `CHEATS` | Membuka sub-menu 8 cheat bawaan game |
| 7 | `BAHASA MENU` | `MENU LANGUAGE` | Mengubah bahasa antarmuka menu L3+R3 (`INDONESIA` / `ENGLISH`) |
| 8 | `BAHASA GAME` | `GAME LANGUAGE` | Mengubah varian game (`INDONESIA` / `ENGLISH`, berlaku setelah buka ulang game) |
| 9 | `AUTO-CEK UPDATE` | `AUTO UPDATE` | Menyalakan/mematikan cek OTA & Hot-Update saat boot (`NYALA` / `MATI`) |
| 10 | `LANJUTKAN GAME` | `RESUME GAME` | Menutup menu dan kembali bermain |
| 11 | `KELUAR GAME` | `QUIT GAME` | Menyimpan pengaturan lalu keluar rapi ke XMB PS4 |

---

## Save State & Load State (5 Slot)

Masuk ke **`L3 + R3` → `SIMPAN / MUAT STATE`**:
- **SLOT**: tekan Kiri/Kanan atau `X` untuk memilih **Slot 1 sampai 5** (status `[ADA]`/`[KOSONG]` tampil langsung).
- **SIMPAN STATE**: tekan **`X`** untuk menyimpan state permainan berjalan ke slot yang dipilih.
- **MUAT STATE**: tekan **`X`** untuk memuat ulang state dari slot yang dipilih (state dari versi `.hmp` atau bahasa game berbeda otomatis ditolak agar tidak merusak permainan).

---

## Daftar Cheat

Masuk ke **`L3 + R3` → `CHEAT`**:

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

## Auto-Update OTA di PS4

Selama **AUTO-CEK UPDATE** dalam posisi **NYALA** (`ota=1`), setiap kali launcher dibuka:
1. **Hot-Update Core (GitHub Releases)**: bootstrapper mengecek `releases/latest` di repo GitHub ini. Jika rilis baru menyertakan `hmbtn_core.elf`, core baru otomatis diunduh ke `/data/HMBTN_Launcher/hmbtn_core.elf`, diverifikasi ukuran + SHA-256 + header ELF64, lalu **langsung aktif pada boot yang sama tanpa perlu install PKG baru**.
2. **Game Data Auto-OTA (Penyu)**: mengecek `hmbtn-loader.json` dari server Penyu dan menawarkan/mengunduh file yang berubah (`hmgame.dll`, `patch_id.hmp`, `patch_en.hmp`) dengan verifikasi SHA-256 penuh.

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

- `screen`: `0` (Widescreen 16:9 pada gameplay 3D, auto 4:3 pada layar 2D).
- `res`: resolusi internal (`0` = `2X HD (480P)`, `1` = `3X HD (720P)`, `2` = `1X ASLI`).
- `tex`: filter tekstur (`0` = `KARAKTER`, `1` = `SEMUA`, `2` = `MATI (ASLI)`).
- `fps`: `0` = mati, `1` = tampilkan HUD FPS.
- `volume`: `0`, `20`, `40`, `60`, `80`, atau `100`.
- `lang`: bahasa menu L3+R3 (`0` = Indonesia, `1` = English).
- `ota`: auto-cek update saat boot (`1` = nyala, `0` = mati).
- `variant`: bahasa game (`id` = Indonesia, `en` = English).
