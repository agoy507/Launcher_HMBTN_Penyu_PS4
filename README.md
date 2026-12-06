# Harvest Moon: Back to Nature — PS4 Dynamic PE64 Launcher (`HMBT00003` v01.01)

Launcher PS4 standalone yang memuat biner Windows x86-64 Penyu (baik **v2.0+ `hmgame.dll` + `patch_id.hmp`/`patch_en.hmp`** maupun **v1.x `HarvestMoonBTN.exe`**) dan disc PS1 USA original langsung dari `/data/HMBTN_Launcher/` secara dinamis saat runtime, sehingga update game di masa depan tidak perlu rebuild PKG.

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

- Default: **Indonesia (`gameid`, `variant=1`)**. Untuk English (`gameen`), tambahkan `variant=en` di `/data/HMBTN_Launcher/settings.cfg`.
- Menu in-game: tekan **L3 + R3** atau **L1 + R1 + Touchpad**.

## Build PS4 PKG

```powershell
python E:\PS4\hmbtn-launcher\build_ps4.py
```

Output PKG: `E:\PS4\hmbtn-launcher\build\UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg`.
