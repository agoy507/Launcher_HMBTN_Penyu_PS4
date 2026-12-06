# Harvest Moon: Back to Nature — PS4 Dynamic PE64 Launcher (`HMBT00003`)

Launcher PS4 standalone yang memuat `HarvestMoonBTN.exe` (build Windows x86-64 dari Penyu) dan disc PS1 original langsung dari `/data/HMBTN_Launcher/` secara dinamis saat runtime, sehingga update `.exe` di masa depan cukup dengan mengganti file `HarvestMoonBTN.exe` tanpa rebuild PKG.

## Struktur Folder di PS4 (`/data/HMBTN_Launcher/`)

```text
/data/HMBTN_Launcher/
├── HarvestMoonBTN.exe     <-- Ganti file ini kapan saja ada update dari Penyu
├── disc/                  <-- Simpan disc PS1 USA original di sini (TIDAK perlu diubah)
│   └── disc.bin           (atau file hasil ekstrak: A_FILE.BIN, A_FILE.HDT, STR/01.XA..04.XA)
├── cache/                 <-- Otomatis dibuat & di-cache ulang tiap EXE berubah
├── slot1.mcr              <-- Memory Card Slot 1 (131,072 byte, auto-create)
├── slot2.mcr              <-- Memory Card Slot 2 (131,072 byte, auto-create)
├── settings.cfg           <-- Pengaturan tampilan, FPS, volume, bahasa, dan variant=id/en
└── launcher.log           <-- Log diagnostik lengkap (patcher, backend PE64, runtime)
```

## Cara Update EXE di Masa Depan

1. Kirim file `HarvestMoonBTN.exe` terbaru via FTP ke `/data/HMBTN_Launcher/HarvestMoonBTN.exe`.
2. Jalankan aplikasi **Harvest Moon: BTN Launcher** di PS4.
3. Launcher otomatis mendeteksi perubahan `HarvestMoonBTN.exe`, menerapkan container patch `HMBTNHPS` terhadap `/data/HMBTN_Launcher/disc/` ke `/data/HMBTN_Launcher/cache/`, lalu menjalankan kode x86-64 terbaru langsung via bridge `ms_abi`.

## Memilih Versi Bahasa Game (`ID` / `EN`)

- Default: **Indonesia (`gameid`, `variant=1`)**.
- Untuk menjalankan versi **English (`gameen`)**, tambahkan baris `variant=en` di `/data/HMBTN_Launcher/settings.cfg`.
- Menu in-game tetap dapat dibuka kapan saja dengan **L3 + R3** atau **L1 + R1 + Touchpad**.

## Build PS4 PKG

```powershell
python E:\PS4\hmbtn-launcher\build_ps4.py
```

Output PKG: `E:\PS4\hmbtn-launcher\build\UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg`.
