# Arsitektur Teknis — HMBTN PS4 Dynamic PE64 Launcher

Dokumen ini menjelaskan desain internal, modul utama, format data biner, serta langkah build dan verifikasi untuk proyek `E:\PS4\hmbtn-launcher`.

---

## 1. Gambaran Umum Alur Eksekusi

```text
PS4 eboot.bin (main() di src/platform/ps4/launcher_main.c)
  │
  ├── 1. Init VRAM, Wide VRAM, Memory Cards, Direct VideoOut (1280x720), Pad, AudioOut, Mixer/SPU/XA
  ├── 2. [Jika ota=1] GitHub Releases Self-Updater (src/hmbtn_ota.c)
  │        └── Cek releases/latest -> Prompt [X]/[O] -> Unduh PKG (follow 302) -> Verifikasi \x7fCNT/size/SHA-256
  │            -> Simpan ke /data/pkg/ -> Coba libSceBgft + libSceAppInstUtil -> Exit ke XMB (atau fallback GoldHEN)
  ├── 3. [Jika ota=1] Game Data Auto-OTA (src/hmbtn_ota.c)
  │        └── Cek hmbtn-loader.json -> Bandingkan via ota_cache.txt (size + 12 KB FNV-1a)
  │            -> Unduh hanya file yang berubah (.part + SHA-256)
  ├── 4. Deteksi Mode Game (v2.0 hmgame.dll + .hmp diprioritaskan; fallback v1.x HarvestMoonBTN.exe)
  ├── 5. Native Patcher + Smart Cache (src/hmbtn_patcher.c + src/tinfl.c)
  │        └── Cek cache_state.txt + ukuran eksak fseeko/ftello -> HIT (instan) atau rebuild dari disc.bin
  ├── 6. PE64 Loader + ms_abi Bridge (src/pe64_loader.c + src/msabi_bridge.c)
  │        └── mmap(RWX) -> Relokasi -> Patch IAT -> Auto-resolve 45 simbol stripped -> Pasang 37 trampoline ms_abi
  └── 7. Jalankan Guest Module (wasm2c_gameid/gameen_instantiate -> native_overlay_init -> w2c_*_main)
           └── Pada tiap checkpoint w2c_host_config(0x400): eksekusi Save/Load State tertunda + bitmask cheat
```

---

## 2. Modul Inti & Tanggung Jawab

| Modul | File | Tanggung Jawab |
|---|---|---|
| **Entrypoint PS4** | [`src/platform/ps4/launcher_main.c`](../src/platform/ps4/launcher_main.c) | Orkestrasi boot, pemilihan mode v2.0/v1.x, callback menu, save state, dan siklus cleanup |
| **Video, Input & UI Menu** | [`src/platform/ps4/penyu_launcher_video.c`](../src/platform/ps4/penyu_launcher_video.c) | Triple-buffered `sceVideoOut` 1280×720 (fallback SDL2), polling DualShock 4, HUD FPS/toast, menu **L3 + R3**, dan status screen |
| **PE64 Loader** | [`src/pe64_loader.c`](../src/pe64_loader.c) | Parser PE32+, pemetaan RWX (PS4 `mmap`), base relocation, binding IAT, serta resolver `.pdata`/AOB/xref untuk `hmgame.dll` v2.0 yang di-strip |
| **ABI Bridge** | [`src/msabi_bridge.c`](../src/msabi_bridge.c) | 37 trampoline `__attribute__((ms_abi))` ↔ System V AMD64 ABI, alokasi guest RAM 16 MB dalam reservasi guard 8 GiB, emutls shim, dan pembacaan `guest_sp` |
| **Patcher & Inflate** | [`src/hmbtn_patcher.c`](../src/hmbtn_patcher.c), [`src/tinfl.c`](../src/tinfl.c) | Dekoder kontainer `HMBTNHP1` (`.hmp`) dan `HMBTNHPS` (`.exe`), pembacaan disc Mode 2/2352, dekompresi zlib RFC 1950/1951, dan validasi cache |
| **Save / Load State** | [`src/hmbtn_savestate.c`](../src/hmbtn_savestate.c) | Serialisasi/deserialisasi atomik 5 slot (format `HMBTNPS4`), verifikasi `guest_sp` + `CRC-32` sebelum mutasi state live |
| **OTA & Self-Updater** | [`src/hmbtn_ota.c`](../src/hmbtn_ota.c) | SHA-256 FIPS 180-4 murni C, parser JSON `hmbtn-loader.json` & GitHub Releases API, cache fingerprint 12 KB, klien HTTPS `libSceHttp`/`libSceSsl`, dan installer `libSceBgft` |
| **Host Emulasi Penyu** | `src/host/penyu_*.c` | Implementasi GPU GP0/VRAM/wide VRAM, disc/CD-ROM, Memory Card 128 KB, VAB sound assets, SPU 24-voice, XA stream, PCM mixer, dan `w2c_host_config` |

---

## 3. Detail Penting Khusus PS4 / OpenOrbis

### 3.1 Bug ABI `struct stat` pada OpenOrbis SDK
Header musl `<bits/stat.h>` di OpenOrbis SDK menggunakan tipe 64-bit (`dev_t`, `ino_t`, `nlink_t`) yang berbeda dari layout kernel FreeBSD 9 PS4, sehingga `st.st_size` membaca `st_blocks` (kelipatan 512 byte) dan `st.st_mtime` terbaca `0`.

**Mitigasi di proyek ini**:
- [`src/hmbtn_patcher.c`](../src/hmbtn_patcher.c) (`check_cache_valid` & loose source) memakai `fseeko(f, 0, SEEK_END)` + `ftello(f)` alih-alih `stat().st_size`.
- [`src/hmbtn_ota.c`](../src/hmbtn_ota.c) (`ota_file_fingerprint`) memakai `fseeko`/`ftello` + FNV-1a 64-bit dari sampel 12 KB (4 KB awal + 4 KB tengah + 4 KB akhir file) sehingga 100% independen dari `struct stat` maupun reset `mtime` FTP.

### 3.2 Reservasi Memori Guest 8 GiB
Kode hasil `wasm2c` mengandalkan guard region 8 GiB untuk akses memori linear 32-bit tanpa cek batas tambahan:
- Di PS4: `sceKernelReserveVirtualRange(..., 0x200000000, ...)` diikuti `sceKernelMapNamedFlexibleMemory` untuk meng-commit 16 MB RAM guest aktif (`PROT_READ | PROT_WRITE`).
- Di Linux/WSL (untuk pengujian): `mmap(..., PROT_NONE)` diikuti `mprotect(..., PROT_READ | PROT_WRITE)`.

### 3.3 Mekanisme Save State pada Biner Native `wasm2c`
Berbeda dengan emulator MIPS, `hmgame.dll` adalah kode mesin x86-64 native. Save/Load State aman dilakukan karena loop utama game memanggil `w2c_host_config(ctx, 0x400)` pada kedalaman stack yang deterministik:
- Layout instance `w2c_gameid`/`w2c_gameen` (terverifikasi pada `HarvestMoonBTN.exe` v1.4.2.1 dan `hmgame.dll` v2.0):
  - `+0x00`: `PenyuHost *`
  - `+0x08`: `uint32_t w2c_g0` (`guest_sp`)
  - `+0x10`: `BridgeWasmMemory` (`data`, `pages`, `max_pages`, `size`, `is64`)
- `hmbtn_pe64_get_guest_sp()` memverifikasi invariant runtime `(uintptr_t)g_active_memory == (uintptr_t)instance + 0x10` sebelum membaca `guest_sp`.
- Format file `slot1..5.hst`:
  - Header `HmbtnSaveStateHeader` (`magic="HMBTNPS4"`, `version=1`, `variant_id`, `pack_crc32`, `guest_ram_size`, `guest_sp`, `frame_no`, `world_frame`, `guest_skip`, `flags`, `vram_bytes`, `wide_vram_bytes`, `payload_bytes`, `payload_crc32`).
  - Payload: Guest RAM (16 MB) + VRAM (4 MB) + Wide VRAM (~436 KB) + `PenyuDisplayEnv` + `PenyuDrawEnv` + 16 VAB bank + 32 sequence + `PenyuSpu` + `PenyuXaStream` + `PenyuPcmMixer` scalar.
  - Saat Load State: seluruh file dibaca, CRC-32 diverifikasi, dan seluruh buffer VAB baru dialokasi dulu ke staging sebelum satu byte pun dari memori live diubah.

### 3.4 Opcode `w2c_host_config`
Ringkasan opcode yang ditangani di [`src/host/penyu_host_config.c`](../src/host/penyu_host_config.c):
- `0x000`: mengembalikan `widescreen_margin` (`53` untuk 16:9).
- `0x101`: menyinkronkan `world_frame = frame_no`.
- `0x200..0x20b`: opsi test/debug.
- `0x300` / `0x301`: `guest_skip` off/on.
- `0x400`: memanggil `service_requests` (checkpoint Save/Load State) dan mengembalikan `(enabled_cheats & 3) | pending_cheats`.
- `0x402`: membersihkan `pending_cheats` setelah dieksekusi guest.
- `0x600..0x60f`: kontrol mute musik.
- `0x2e03xxxx`: SplitMix64 PRNG yang dibutuhkan `hmgame.dll` v2.0+.

### 3.5 Sysmodule PS4 yang Dimuat
- Boot normal: `libkernel`, `libSceSystemService`, `libSceUserService`, `libSceVideoOut`, `libSceAudioOut`, `libScePad`, `libSceSysmodule`.
- Saat OTA aktif: `ORBIS_SYSMODULE_INTERNAL_NET`, `ORBIS_SYSMODULE_INTERNAL_HTTP`, `ORBIS_SYSMODULE_INTERNAL_SSL`.
- Saat auto-install PKG GitHub: `ORBIS_SYSMODULE_INTERNAL_APP_INST_UTIL`, `ORBIS_SYSMODULE_INTERNAL_BGFT`.

---

## 4. Build & Pengujian

### Build PS4 PKG
```powershell
python E:\PS4\hmbtn-launcher\build_ps4.py
```

### Pengujian Headless End-to-End di WSL (Linux x86-64)
File [`tests/wsl_e2e_test.c`](../tests/wsl_e2e_test.c) memungkinkan pengujian penuh PE64 loader, `ms_abi` bridge, patcher, dan eksekusi frame `hmgame.dll` / `HarvestMoonBTN.exe` secara headless di WSL tanpa memerlukan hardware PS4:

```bash
gcc -std=gnu17 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE \
    -Iinclude -Isrc/host \
    tests/wsl_e2e_test.c \
    src/tinfl.c src/hmbtn_ota.c src/hmbtn_patcher.c src/hmbtn_savestate.c \
    src/pe64_loader.c src/msabi_bridge.c src/host/*.c \
    -lm -o /tmp/wsl_e2e_test
```

### Checklist Sebelum Rilis Baru
1. Perbarui `VERSION` di [`build_ps4.py`](../build_ps4.py), `LAUNCHER_VERSION_TAG` & label banner di [`src/platform/ps4/launcher_main.c`](../src/platform/ps4/launcher_main.c), serta [`README.md`](../README.md) & [`CHANGELOG.md`](../CHANGELOG.md).
2. Jalankan `python build_ps4.py` dan pastikan exit code `0` serta 30/30 `pkg_validate [OK]`.
3. Salin hasil PKG ke `releases/UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg`.
4. Sertakan hash `SHA-256` 64-karakter heksadesimal pada body GitHub Release agar PS4 Self-Updater otomatis memverifikasi integritas PKG hasil unduhan.
