# Harvest Moon: Back to Nature — PS4 Dynamic PE64 Launcher (`HMBT00003` v01.08)

Launcher PS4 standalone yang memiliki **Auto-OTA Downloader bawaan di dalam PKG** (memakai `libSceHttp`/`libSceSsl`/`libSceNet`) untuk mengecek & mengunduh pembaruan `hmgame.dll`, `patch_id.hmp`, dan `patch_en.hmp` langsung ke `/data/HMBTN_Launcher/` tiap kali dibuka (otomatis melewati jika PS4 offline atau tekan **O** untuk skip), lalu memuat biner Windows x86-64 Penyu (v2.0+ maupun v1.x) bersama disc PS1 USA original secara dinamis saat runtime.

## Fitur Utama (`v01.08`)
- **GitHub Releases Self-Updater (`libSceHttp` + `libSceBgft`)**: otomatis mengecek rilis PKG terbaru dari GitHub saat boot (saat Auto-Cek Update nyala), mengunduh PKG terverifikasi (`\x7fCNT` + ukuran + SHA-256) ke `/data/pkg/`, lalu mencoba trigger auto-install langsung via `libSceBgft` + `libSceAppInstUtil` (dengan fallback aman 1-klik lewat GoldHEN Package Installer bila BGFT tidak diizinkan).
- **Save State & Load State (5 Slot)**: simpan & muat posisi game secara instan langsung dari menu in-game **L3 + R3** (`SIMPAN / MUAT STATE`, tersimpan atomik dengan verifikasi CRC-32 & `guest_sp` di `/data/HMBTN_Launcher/states/slot1..5.hst`).
- **Built-in Auto-OTA Downloader di PS4**: otomatis cek `hmbtn-loader.json` dengan cache SHA-256 lokal (`ota_cache.txt` berbasis ukuran eksak `fseeko/ftello` + fingerprint 12 KB agar kebal mismatch `struct stat` OpenOrbis dan instan saat boot ulang), menampilkan progress bar hanya saat benar-benar mengunduh update atau membangun cache patch, unduh aman ke file sementara `.part` dengan verifikasi SHA-256 penuh, bebas kill-switch remote, aman offline, dan dapat dinyalakan/dimatikan langsung dari menu in-game **L3 + R3** (`AUTO-CEK UPDATE: NYALA/MATI`, tersimpan sebagai `ota=1/0` di `settings.cfg`).
- **Dynamic PE64 Loader + `ms_abi` Bridge**: mendukung `hmgame.dll` v2.0+ (resolver `.pdata`/AOB/xref otomatis) dan fallback `HarvestMoonBTN.exe` v1.x.
- **Native `HMBTNHP1` / `HMBTNHPS` Patcher + Smart Cache**: otomatis membangun ulang `/data/HMBTN_Launcher/cache/` hanya saat `.hmp`/`.exe` berubah.

## Struktur Folder di PS4 (`/data/HMBTN_Launcher/`)

### Mode v2.0+ (Otomatis diprioritaskan jika `hmgame.dll` ada)
```text
/data/HMBTN_Launcher/
├── hmgame.dll             <-- Diambil dari %APPDATA%\Penyu\HarvestMoonBTN\code\hmgame.dll
├── patch_id.hmp           <-- Diambil dari %APPDATA%\Penyu\HarvestMoonBTN\code\patch_id.hmp
├── patch_en.hmp           <-- Opsional (untuk mode variant=en)
├── disc/
│   └── disc.bin           <-- Disc PS1 USA original (atau file hasil ekstrak)
├── cache/                 <-- Otomatis di-patch ulang tiap .hmp berubah
├── slot1.mcr / slot2.mcr  <-- Memory Card (131,072 byte, auto-create)
├── settings.cfg           <-- Pengaturan layar, FPS, volume, bahasa, variant=id/en
└── launcher.log           <-- Log diagnostik lengkap
```

### Mode v1.x (Fallback otomatis jika `hmgame.dll` tidak ada)
```text
/data/HMBTN_Launcher/
├── HarvestMoonBTN.exe     <-- Build v1.x monolith dengan container HMBTNHPS
└── disc/disc.bin
```

## Cara Update v2.0+ di Masa Depan (1-Klik OTA Downloader)

Jalankan **`HMBTN_Updater.bat`** (GUI Windows, tanpa perlu install library tambahan) atau lewat CLI:

```powershell
python E:\PS4\hmbtn-launcher\tools\hmbtn_updater.py --check
python E:\PS4\hmbtn-launcher\tools\hmbtn_updater.py --download
python E:\PS4\hmbtn-launcher\tools\hmbtn_updater.py --download --push-ps4 --ps4-ip 10.0.0.90
```

Alat ini otomatis membaca manifest `hmbtn-loader.json`, membandingkan SHA-256 lokal untuk `hmgame.dll`, `patch_id.hmp`, dan `patch_en.hmp`, hanya mengunduh file yang berubah dengan verifikasi SHA-256, lalu dapat langsung mengirimnya ke `/data/HMBTN_Launcher/` di PS4 lewat FTP.

## Memilih Versi Bahasa Game (`ID` / `EN`) & Kontrol

- Default: **Indonesia (`gameid`, `variant=id`)**. Bisa langsung diganti ke **English (`gameen`, `variant=en`)** dari menu in-game **L3 + R3 → BAHASA GAME** (berlaku setelah buka ulang game).
- Menu in-game: tekan **L3 + R3** atau **L1 + R1 + Touchpad** (tampilan dikunci widescreen 16:9; opsi **Simpan/Muat State 5 slot**, FPS, volume, 8 cheat sesuai `hmgame.dll`, bahasa menu, **bahasa game ID/EN**, dan toggle **Auto-Cek Update: Nyala/Mati**).

## Build PS4 PKG

```powershell
python E:\PS4\hmbtn-launcher\build_ps4.py
```

Output PKG: `E:\PS4\hmbtn-launcher\build\UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg`.
