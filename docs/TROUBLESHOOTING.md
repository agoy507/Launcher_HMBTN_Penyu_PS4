# Panduan Troubleshooting — HMBTN PS4 Launcher

Panduan pemecahan masalah berdasarkan kasus nyata yang pernah diuji pada perangkat keras PS4.

---

## 1. Cara Memeriksa Log Diagnostik

Setiap kali launcher dijalankan, seluruh aktivitas (display, self-update GitHub, OTA game data, patcher/cache, PE64 loader, bridge, FPS, dan save state) ditulis ke:

```text
/data/HMBTN_Launcher/launcher.log
```

Tarik file tersebut lewat FTP (misal FileZilla ke `IP_PS4:2121`) untuk melihat pesan error atau kode status `0x%08x` yang tepat.

Contoh log boot normal `v2.0` (cache HIT + OTA up to date):
```text
HMBTN Launcher: starting up
HMBTN PS4 display 1280x720 via direct VideoOut (triple-buffer wide=53)
HMBTN OTA: manifest v2.0 (dll=b522 id=b514 en=b514)
HMBTN OTA: hmgame.dll is UP TO DATE (b522, cached hash)
HMBTN OTA: patch_id.hmp is UP TO DATE (b514, cached hash)
HMBTN Launcher: MODE: V2.0 (hmgame.dll + .hmp)
HMBTN patcher: cache HIT (variant=1, crc=5eafea2d, 6 targets)
HMBTN pe64: resolved 45 symbols from stripped PE64 via .pdata/AOB/xref
HMBTN bridge: entering w2c_gameid_main (module=gameid)
```

---

## 2. Folder Buatan Aplikasi PS4 Tidak Bisa Dihapus

**Gejala**: Folder di `/data/` yang dibuat oleh aplikasi PS4 (seperti folder lama atau `cache/`) gagal dihapus lewat PS4-Xplorer / FTP dengan error `550` atau permission denied.

**Penyebab**: Proses aplikasi PS4 membuat folder dengan pemilik `UID 1` dan mode `0755` (`drwxr-xr-x`), sehingga penghapusan file di dalamnya ditolak sebelum izin tulis dibuka.

**Solusi**:
1. Tutup dulu aplikasi game/launcher yang bersangkutan.
2. Lewat FTP (FileZilla / klien FTP), ubah permission folder ke `777` (`SITE CHMOD 777 /data/NAMA_FOLDER`), atau ubah izin lewat PS4-Xplorer.
3. Hapus semua file di dalam folder terlebih dahulu, lalu hapus foldernya.

---

## 3. Layar `VERIFYING RETAIL DISC... 25%` Muncul Terus Setiap Boot

**Penyebab**: Bug ABI `struct stat` OpenOrbis pada build lama (`v01.00`–`v01.03`) yang membuat `check_cache_valid()` salah membaca ukuran file.

**Solusi**:
- Perbarui ke **`v01.04` atau lebih baru** (direkomendasikan `v01.08`).
- Jika masih muncul setelah ganti `.hmp`, biarkan selesai 1 kali (`0%–100%`) agar `/data/HMBTN_Launcher/cache/cache_state.txt` diperbarui; mulai boot ke-2 harus langsung `cache HIT`.

---

## 4. Ingin Bermain 100% Offline Tanpa Cek Update

Ada 2 cara:
1. **Dari dalam game**: tekan **`L3 + R3`** → ubah **`AUTO-CEK UPDATE`** menjadi **`< MATI >`**.
2. **Manual lewat FTP**: edit `/data/HMBTN_Launcher/settings.cfg` dan ubah/tambahkan baris:
   ```ini
   ota=0
   ```
3. **Lewati sekali saja saat boot**: tekan tombol **`O`** saat layar cek update tampil.

---

## 5. GitHub Self-Updater Menampilkan `PKG BARU SUDAH DISIMPAN DI /data/pkg/`

**Artinya**: Pengunduhan & verifikasi PKG (`\x7fCNT` + ukuran + SHA-256) **berhasil 100%**, tetapi panggilan internal `libSceBgft` tidak memulai instalasi otomatis pada firmware/privilege PS4 tersebut.

**Solusi**:
1. Tekan **`O`** untuk keluar ke XMB PS4.
2. Buka **GoldHEN → Package Installer**.
3. Pilih `UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg` untuk menginstall (tanpa perlu PC/FTP/USB).
4. Cek baris `HMBTN UPD:` pada `/data/HMBTN_Launcher/launcher.log` jika ingin melihat kode balik exact dari `libSceBgft`.

---

## 6. Pesan Notifikasi Save / Load State

| Pesan Toast | Penyebab & Solusi |
|---|---|
| `TIDAK BISA DI SCENE INI` | Kamu menekan Simpan/Muat State saat scene/FMV yang tidak memanggil checkpoint `0x400`. Tunggu masuk ke gameplay normal lalu coba lagi. |
| `SLOT N KOSONG` | Slot belum pernah diisi save state (atau berisi file dari versi/bahasa game lain). |
| `STATE N TIDAK COCOK` | File state berasal dari versi `.hmp` atau bahasa game (`ID`/`EN`) yang berbeda, atau posisi stack `guest_sp` berbeda. |
| `STATE N GAGAL` | File state terpotong/korup (gagal cek `CRC-32`) atau storage penuh. State aktif di RAM tidak disentuh; simpan ulang pada slot tersebut. |

---

## 7. Ganti Bahasa Game (`ID` ↔ `EN`) Tidak Langsung Berubah

**Penyebab**: Pemilihan `patch_id.hmp` vs `patch_en.hmp` dan modul `gameid` vs `gameen` dilakukan saat launcher boot.

**Solusi**:
1. Di menu **`L3 + R3`**, ubah **`BAHASA GAME`** ke `< ENGLISH >` atau `< INDONESIA >`.
2. Pastikan `patch_en.hmp` (untuk English) atau `patch_id.hmp` (untuk Indonesia) tersedia di `/data/HMBTN_Launcher/` (jika Auto-Cek Update nyala dan PS4 online, file `.hmp` yang belum ada akan diunduh otomatis saat boot berikutnya).
3. Pilih **`KELUAR GAME`** lalu buka ulang launcher. Cache akan otomatis dibangun ulang sekali untuk bahasa yang baru.

---

## 8. Error Patch / Mount Disc (`PATCH PREPARATION FAILED` / `DISC ERROR`)

- Pastikan `/data/HMBTN_Launcher/disc/disc.bin` adalah image **Harvest Moon: Back to Nature USA (`SLUS-01115`)** format `.bin` (sekitar 213 MB, 2352 byte/sektor), **bukan `.iso`** dan bukan versi Europe/Japan.
- Jika cache rusak karena mati lampu saat patching, hapus `/data/HMBTN_Launcher/cache/cache_state.txt` (atau seluruh isi folder `cache/`) lalu buka ulang launcher agar cache dibangun ulang bersih.

---

## 9. Backup / Pindah Save Memory Card

Save resmi dari Diary di dalam game tersimpan pada file Memory Card PS1 standar (128 KB):
- `/data/HMBTN_Launcher/slot1.mcr`
- `/data/HMBTN_Launcher/slot2.mcr`

Kedua file ini kompatibel dengan format Memory Card PS1 mentah (`.mcr`/`.mcd` 131,072 byte). Anda bisa menyalinnya lewat FTP ke PC sebagai cadangan kapan saja tanpa memengaruhi instalasi PKG.
