"""HMBTN PS4 Launcher — OTA Downloader & PS4 FTP Sync Tool (GUI + CLI).

Checks https://sipenyu.attractively.site/files/hmbtn-loader.json, compares
local SHA-256 hashes for hmgame.dll, patch_id.hmp, and patch_en.hmp, downloads
only updated/missing files with strict SHA-256 verification, and optionally
uploads them straight to PS4 /data/HMBTN_Launcher/ via FTP.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import ftplib
import hashlib
import json
import os
from pathlib import Path
import sys
import threading
import urllib.error
import urllib.parse
import urllib.request

DEFAULT_MANIFEST_URL = "https://sipenyu.attractively.site/files/hmbtn-loader.json"
USER_AGENT = "HarvestMoonBTN-Loader"
ROOT_DIR = Path(__file__).resolve().parent.parent
DEFAULT_TARGET_DIR = ROOT_DIR / "HMBTN_Launcher"
DEFAULT_PKG_PATH = ROOT_DIR / "releases" / "UP0000-HMBT00003_00-HMBTNLAUNCHER001.pkg"
CONFIG_PATH = ROOT_DIR / "tools" / "updater_config.json"

CHUNK_BYTES = 262144


@dataclass
class TrackedItem:
    key: str
    local_name: str
    label: str
    remote_version: int = 0
    remote_file: str = ""
    remote_url: str = ""
    remote_sha256: str = ""
    local_sha256: str = ""
    local_size: int = 0
    status: str = "BELUM DICEK"


@dataclass
class ManifestInfo:
    version_name: str
    version_code: int
    changelog: str
    server_status: str
    items: list[TrackedItem]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest().lower()


def load_config() -> dict[str, object]:
    defaults: dict[str, object] = {
        "manifest_url": DEFAULT_MANIFEST_URL,
        "target_dir": str(DEFAULT_TARGET_DIR),
        "ps4_ip": "10.0.0.90",
        "ps4_port": 2121,
        "include_en": True,
        "include_disc": False,
        "include_pkg": False,
    }
    if CONFIG_PATH.is_file():
        try:
            saved = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
            if isinstance(saved, dict):
                defaults.update(saved)
        except Exception:
            pass
    return defaults


def save_config(cfg: dict[str, object]) -> None:
    try:
        CONFIG_PATH.parent.mkdir(parents=True, exist_ok=True)
        CONFIG_PATH.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    except Exception:
        pass


def fetch_manifest(manifest_url: str, target_dir: Path) -> ManifestInfo:
    req = urllib.request.Request(
        manifest_url,
        headers={
            "User-Agent": USER_AGENT,
            "Cache-Control": "no-cache",
            "Pragma": "no-cache",
        },
    )
    with urllib.request.urlopen(req, timeout=20) as resp:
        raw = resp.read().decode("utf-8")
    data = json.loads(raw)

    base_url = manifest_url.rsplit("/", 1)[0] + "/"
    code_win = (data.get("code") or {}).get("windows-x64") or {}
    patch_map = data.get("patch") or {}
    patch_id = patch_map.get("id") or {}
    patch_en = patch_map.get("en") or {}

    specs = [
        ("hmgame", "hmgame.dll", "Engine Game (hmgame.dll)", code_win),
        ("patch_id", "patch_id.hmp", "Patch Indonesia (patch_id.hmp)", patch_id),
        ("patch_en", "patch_en.hmp", "Patch English (patch_en.hmp)", patch_en),
    ]

    items: list[TrackedItem] = []
    for key, local_name, label, entry in specs:
        rfile = str(entry.get("file", "")).strip()
        rsha = str(entry.get("sha256", "")).strip().lower()
        rver = int(entry.get("version", 0) or 0)
        rurl = urllib.parse.urljoin(base_url, rfile) if rfile else ""
        item = TrackedItem(
            key=key,
            local_name=local_name,
            label=label,
            remote_version=rver,
            remote_file=rfile,
            remote_url=rurl,
            remote_sha256=rsha,
        )
        local_path = target_dir / local_name
        if local_path.is_file():
            item.local_size = local_path.stat().st_size
            item.local_sha256 = sha256_file(local_path)
            if rsha and item.local_sha256 == rsha:
                item.status = "UP TO DATE"
            elif rfile:
                item.status = "UPDATE TERSEDIA"
            else:
                item.status = "TIDAK ADA DI SERVER"
        else:
            item.status = "BELUM ADA" if rfile else "TIDAK ADA DI SERVER"
        items.append(item)

    return ManifestInfo(
        version_name=str(data.get("versionName", "?")),
        version_code=int(data.get("versionCode", 0) or 0),
        changelog=str(data.get("changelog", "")),
        server_status=str(data.get("status", "unknown")),
        items=items,
    )


def download_item(
    item: TrackedItem,
    target_dir: Path,
    progress_cb=None,
) -> Path:
    if not item.remote_url:
        raise ValueError(f"URL unduhan kosong untuk {item.local_name}")
    target_dir.mkdir(parents=True, exist_ok=True)
    dst = target_dir / item.local_name
    part = target_dir / f".{item.local_name}.part"

    req = urllib.request.Request(
        item.remote_url,
        headers={"User-Agent": USER_AGENT, "Cache-Control": "no-cache"},
    )
    digest = hashlib.sha256()
    downloaded = 0
    try:
        with urllib.request.urlopen(req, timeout=60) as resp:
            total = int(resp.headers.get("Content-Length", "0") or 0)
            with part.open("wb") as out:
                while True:
                    chunk = resp.read(CHUNK_BYTES)
                    if not chunk:
                        break
                    out.write(chunk)
                    digest.update(chunk)
                    downloaded += len(chunk)
                    if progress_cb:
                        progress_cb(item.local_name, downloaded, total)
        actual_sha = digest.hexdigest().lower()
        if item.remote_sha256 and actual_sha != item.remote_sha256:
            raise ValueError(
                f"SHA-256 tidak cocok untuk {item.local_name} "
                f"(dapat {actual_sha[:12]}..., seharusnya {item.remote_sha256[:12]}...)"
            )
        os.replace(part, dst)
        item.local_size = dst.stat().st_size
        item.local_sha256 = actual_sha
        item.status = "UP TO DATE"
        return dst
    except Exception:
        if part.exists():
            try:
                part.unlink()
            except OSError:
                pass
        raise


def push_to_ps4_ftp(
    target_dir: Path,
    ps4_ip: str,
    ps4_port: int,
    *,
    include_en: bool = True,
    include_disc: bool = False,
    include_pkg: bool = False,
    log_cb=None,
    progress_cb=None,
) -> None:
    def log(msg: str) -> None:
        if log_cb:
            log_cb(msg)

    ftp = ftplib.FTP()
    log(f"Menghubungkan ke FTP PS4 {ps4_ip}:{ps4_port}...")
    ftp.connect(ps4_ip, ps4_port, timeout=10)
    ftp.login("anonymous", "")

    def ensure_dir(path: str) -> None:
        try:
            ftp.mkd(path)
        except ftplib.error_perm:
            pass

    def upload_file(local: Path, remote: str, force: bool = True) -> None:
        sz = local.stat().st_size
        if not force:
            try:
                if ftp.size(remote) == sz:
                    log(f"Lewati {remote} (ukuran sudah cocok: {sz:,} byte)")
                    return
            except ftplib.all_errors:
                pass
        log(f"Mengirim {local.name} ({sz:,} byte) -> {remote} ...")
        sent = 0

        def on_block(block: bytes) -> None:
            nonlocal sent
            sent += len(block)
            if progress_cb:
                progress_cb(local.name, sent, sz)

        with local.open("rb") as f:
            ftp.storbinary(f"STOR {remote}", f, blocksize=CHUNK_BYTES, callback=on_block)
        vsz = ftp.size(remote)
        if vsz != sz:
            raise RuntimeError(f"Ukuran di PS4 tidak cocok untuk {remote}: {vsz} != {sz}")
        log(f"Selesai: {remote} ({vsz:,} byte)")

    try:
        ensure_dir("/data/HMBTN_Launcher")
        ensure_dir("/data/HMBTN_Launcher/disc")
        ensure_dir("/data/HMBTN_Launcher/cache")

        files = ["hmgame.dll", "patch_id.hmp"]
        if include_en:
            files.append("patch_en.hmp")
        for fname in files:
            p = target_dir / fname
            if p.is_file():
                upload_file(p, f"/data/HMBTN_Launcher/{fname}", force=True)
            else:
                log(f"Peringatan: {p} tidak ditemukan, dilewati.")

        if include_disc:
            disc_path = target_dir / "disc" / "disc.bin"
            if disc_path.is_file():
                upload_file(disc_path, "/data/HMBTN_Launcher/disc/disc.bin", force=False)
            else:
                log(f"Peringatan: {disc_path} tidak ditemukan, dilewati.")

        if include_pkg:
            pkg = DEFAULT_PKG_PATH if DEFAULT_PKG_PATH.is_file() else (ROOT_DIR / "build" / DEFAULT_PKG_PATH.name)
            if pkg.is_file():
                ensure_dir("/data/pkg")
                ftp.cwd("/data/pkg")
                for name in ftp.nlst():
                    if name.lower().endswith(".pkg"):
                        log(f"Menghapus PKG lama di /data/pkg/: {name}")
                        ftp.delete(name)
                upload_file(pkg, f"/data/pkg/{pkg.name}", force=True)
            else:
                log(f"Peringatan: PKG tidak ditemukan di {pkg}.")
    finally:
        try:
            ftp.quit()
        except Exception:
            pass
    log("Sinkronisasi FTP ke PS4 selesai!")


def run_cli(args: argparse.Namespace) -> int:
    target_dir = Path(args.dir).resolve()
    print(f"Manifest : {args.manifest}")
    print(f"Folder   : {target_dir}")

    info = fetch_manifest(args.manifest, target_dir)
    print(f"Versi    : v{info.version_name} (code {info.version_code}) — {info.changelog}")
    print(f"Status   : server={info.server_status}")
    print("-" * 76)
    print(f"{'FILE':16s} {'BUILD':8s} {'STATUS':18s} {'SHA-256 (SERVER)':16s}")
    print("-" * 76)
    for it in info.items:
        print(f"{it.local_name:16s} b{it.remote_version:<7d} {it.status:18s} {it.remote_sha256[:16]}...")
    print("-" * 76)

    if args.download:
        selected = [it for it in info.items if it.key != "patch_en" or not args.skip_en]
        need = [it for it in selected if it.status != "UP TO DATE" or args.force]
        if not need:
            print("Semua file sudah UP TO DATE. Tidak perlu unduh ulang.")
        for it in need:
            print(f"Mengunduh {it.remote_file} -> {target_dir / it.local_name} ...")

            def cli_prog(name: str, done: int, total: int) -> None:
                if total > 0:
                    pct = done * 100.0 / total
                    print(f"\r  {name}: {done/1048576:.2f} / {total/1048576:.2f} MB ({pct:5.1f}%)", end="", flush=True)
                else:
                    print(f"\r  {name}: {done/1048576:.2f} MB", end="", flush=True)

            download_item(it, target_dir, progress_cb=cli_prog)
            print("  [SHA-256 OK]")

    if args.push_ps4:
        push_to_ps4_ftp(
            target_dir,
            args.ps4_ip,
            args.ps4_port,
            include_en=not args.skip_en,
            include_disc=args.include_disc,
            include_pkg=args.include_pkg,
            log_cb=print,
        )
    return 0


def launch_gui() -> int:
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    cfg = load_config()
    root = tk.Tk()
    root.title("HMBTN PS4 — Downloader & OTA Updater")
    root.geometry("760x540")
    root.minsize(700, 480)

    style = ttk.Style()
    try:
        style.theme_use("vista")
    except Exception:
        pass

    state: dict[str, object] = {"manifest": None, "busy": False}

    # --- Top Config Frame ---
    top = ttk.LabelFrame(root, text="Pengaturan Folder & PS4 FTP", padding=10)
    top.pack(fill="x", padx=12, pady=(10, 6))

    dir_var = tk.StringVar(value=str(cfg["target_dir"]))
    ip_var = tk.StringVar(value=str(cfg["ps4_ip"]))
    port_var = tk.StringVar(value=str(cfg["ps4_port"]))
    en_var = tk.BooleanVar(value=bool(cfg["include_en"]))
    disc_var = tk.BooleanVar(value=bool(cfg["include_disc"]))
    pkg_var = tk.BooleanVar(value=bool(cfg["include_pkg"]))

    row0 = ttk.Frame(top)
    row0.pack(fill="x", pady=2)
    ttk.Label(row0, text="Folder Tujuan:", width=14).pack(side="left")
    ttk.Entry(row0, textvariable=dir_var).pack(side="left", fill="x", expand=True, padx=(0, 6))

    def browse_dir() -> None:
        chosen = filedialog.askdirectory(initialdir=dir_var.get() or str(ROOT_DIR))
        if chosen:
            dir_var.set(chosen)

    ttk.Button(row0, text="Pilih...", command=browse_dir, width=10).pack(side="left")

    row1 = ttk.Frame(top)
    row1.pack(fill="x", pady=(6, 2))
    ttk.Label(row1, text="IP PS4 (FTP):", width=14).pack(side="left")
    ttk.Entry(row1, textvariable=ip_var, width=18).pack(side="left", padx=(0, 8))
    ttk.Label(row1, text="Port:").pack(side="left")
    ttk.Entry(row1, textvariable=port_var, width=8).pack(side="left", padx=(4, 14))
    ttk.Checkbutton(row1, text="Ikutkan patch_en.hmp", variable=en_var).pack(side="left", padx=4)
    ttk.Checkbutton(row1, text="Kirim disc.bin", variable=disc_var).pack(side="left", padx=4)
    ttk.Checkbutton(row1, text="Kirim PKG", variable=pkg_var).pack(side="left", padx=4)

    # --- Info Banner ---
    info_var = tk.StringVar(value="Klik 'Cek Update' untuk memeriksa versi terbaru hmgame.dll & .hmp.")
    ttk.Label(root, textvariable=info_var, font=("Segoe UI", 9, "bold")).pack(
        anchor="w", padx=14, pady=(4, 4)
    )

    # --- File Status Table ---
    cols = ("file", "build", "size", "status", "sha")
    tree = ttk.Treeview(root, columns=cols, show="headings", height=5)
    tree.heading("file", text="File")
    tree.heading("build", text="Build Server")
    tree.heading("size", text="Ukuran Lokal")
    tree.heading("status", text="Status")
    tree.heading("sha", text="SHA-256 Server")
    tree.column("file", width=130)
    tree.column("build", width=90, anchor="center")
    tree.column("size", width=110, anchor="e")
    tree.column("status", width=140, anchor="center")
    tree.column("sha", width=230)
    tree.pack(fill="x", padx=12, pady=4)

    # --- Action Buttons ---
    btns = ttk.Frame(root)
    btns.pack(fill="x", padx=12, pady=6)
    btn_check = ttk.Button(btns, text="1. Cek Update", width=18)
    btn_dl = ttk.Button(btns, text="2. Download Update", width=20)
    btn_ftp = ttk.Button(btns, text="3. Kirim ke PS4 (FTP)", width=22)
    btn_open = ttk.Button(btns, text="Buka Folder", width=14)
    btn_check.pack(side="left", padx=(0, 8))
    btn_dl.pack(side="left", padx=(0, 8))
    btn_ftp.pack(side="left", padx=(0, 8))
    btn_open.pack(side="right")

    # --- Progress Bar & Log ---
    prog_var = tk.DoubleVar(value=0.0)
    prog_label_var = tk.StringVar(value="Siap.")
    ttk.Label(root, textvariable=prog_label_var).pack(anchor="w", padx=14)
    prog = ttk.Progressbar(root, variable=prog_var, maximum=100.0)
    prog.pack(fill="x", padx=12, pady=(2, 6))

    log_box = tk.Text(root, height=9, state="disabled", font=("Consolas", 9))
    log_box.pack(fill="both", expand=True, padx=12, pady=(0, 12))

    def persist_ui_cfg() -> None:
        try:
            port_val = int(port_var.get().strip())
        except ValueError:
            port_val = 2121
        save_config({
            "manifest_url": str(cfg["manifest_url"]),
            "target_dir": dir_var.get().strip(),
            "ps4_ip": ip_var.get().strip(),
            "ps4_port": port_val,
            "include_en": en_var.get(),
            "include_disc": disc_var.get(),
            "include_pkg": pkg_var.get(),
        })

    def append_log(msg: str) -> None:
        def _do() -> None:
            log_box.configure(state="normal")
            log_box.insert("end", msg + "\n")
            log_box.see("end")
            log_box.configure(state="disabled")
        root.after(0, _do)

    def set_busy(busy: bool) -> None:
        state["busy"] = busy
        st = "disabled" if busy else "normal"
        def _do() -> None:
            btn_check.configure(state=st)
            btn_dl.configure(state=st)
            btn_ftp.configure(state=st)
        root.after(0, _do)

    def refresh_table(info: ManifestInfo) -> None:
        def _do() -> None:
            for row in tree.get_children():
                tree.delete(row)
            for it in info.items:
                sz_txt = f"{it.local_size / 1048576:.2f} MB" if it.local_size else "-"
                tree.insert(
                    "", "end",
                    values=(it.local_name, f"b{it.remote_version}", sz_txt, it.status, it.remote_sha256[:24] + "..."),
                )
            info_var.set(
                f"Server: v{info.version_name} (code {info.version_code}) | Changelog: {info.changelog}"
            )
        root.after(0, _do)

    def set_progress(label: str, done: int, total: int) -> None:
        pct = (done * 100.0 / total) if total > 0 else 0.0
        txt = (
            f"{label}: {done / 1048576:.2f} / {total / 1048576:.2f} MB ({pct:.1f}%)"
            if total > 0
            else f"{label}: {done / 1048576:.2f} MB"
        )
        root.after(0, lambda: (prog_var.set(pct), prog_label_var.set(txt)))

    def do_check() -> None:
        if state["busy"]:
            return
        persist_ui_cfg()
        set_busy(True)
        target_dir = Path(dir_var.get().strip())
        append_log(f"Mengecek manifest di {cfg['manifest_url']} ...")

        def worker() -> None:
            try:
                info = fetch_manifest(str(cfg["manifest_url"]), target_dir)
                state["manifest"] = info
                refresh_table(info)
                updates = sum(1 for it in info.items if it.status != "UP TO DATE")
                append_log(
                    f"Manifest OK: v{info.version_name} ({info.changelog}). "
                    f"{updates} file perlu diunduh/diperbarui."
                )
                root.after(0, lambda: (prog_var.set(100.0), prog_label_var.set("Pengecekan selesai.")))
            except Exception as e:
                append_log(f"ERROR cek update: {e}")
                root.after(0, lambda err=str(e): messagebox.showerror("Cek Update Gagal", err))
            finally:
                set_busy(False)

        threading.Thread(target=worker, daemon=True).start()

    def do_download() -> None:
        if state["busy"]:
            return
        persist_ui_cfg()
        set_busy(True)
        target_dir = Path(dir_var.get().strip())

        def worker() -> None:
            try:
                info = state["manifest"]
                if info is None:
                    append_log("Mengecek manifest terlebih dahulu...")
                    info = fetch_manifest(str(cfg["manifest_url"]), target_dir)
                    state["manifest"] = info
                    refresh_table(info)
                assert isinstance(info, ManifestInfo)
                selected = [it for it in info.items if it.key != "patch_en" or en_var.get()]
                need = [it for it in selected if it.status != "UP TO DATE"]
                if not need:
                    append_log("Semua file terpilih sudah UP TO DATE (SHA-256 cocok).")
                    root.after(0, lambda: (prog_var.set(100.0), prog_label_var.set("Sudah versi terbaru.")))
                    return
                for it in need:
                    append_log(f"Mengunduh {it.remote_file} -> {target_dir / it.local_name} ...")
                    download_item(it, target_dir, progress_cb=set_progress)
                    append_log(f"OK (SHA-256 cocok): {it.local_name} ({it.local_size:,} byte)")
                    refresh_table(info)
                root.after(0, lambda: (prog_var.set(100.0), prog_label_var.set("Semua update selesai & terverifikasi!")))
            except Exception as e:
                append_log(f"ERROR download: {e}")
                root.after(0, lambda err=str(e): messagebox.showerror("Download Gagal", err))
            finally:
                set_busy(False)

        threading.Thread(target=worker, daemon=True).start()

    def do_ftp() -> None:
        if state["busy"]:
            return
        persist_ui_cfg()
        target_dir = Path(dir_var.get().strip())
        ps4_ip = ip_var.get().strip()
        try:
            ps4_port = int(port_var.get().strip())
        except ValueError:
            messagebox.showerror("Port Invalid", "Port FTP harus berupa angka (misal 2121).")
            return
        set_busy(True)

        def worker() -> None:
            try:
                push_to_ps4_ftp(
                    target_dir,
                    ps4_ip,
                    ps4_port,
                    include_en=en_var.get(),
                    include_disc=disc_var.get(),
                    include_pkg=pkg_var.get(),
                    log_cb=append_log,
                    progress_cb=set_progress,
                )
                root.after(0, lambda: (prog_var.set(100.0), prog_label_var.set("Upload FTP ke PS4 selesai!")))
            except Exception as e:
                append_log(f"ERROR FTP PS4: {e}")
                root.after(0, lambda err=str(e): messagebox.showerror("FTP PS4 Gagal", err))
            finally:
                set_busy(False)

        threading.Thread(target=worker, daemon=True).start()

    def do_open_dir() -> None:
        p = Path(dir_var.get().strip())
        p.mkdir(parents=True, exist_ok=True)
        os.startfile(str(p))

    btn_check.configure(command=do_check)
    btn_dl.configure(command=do_download)
    btn_ftp.configure(command=do_ftp)
    btn_open.configure(command=do_open_dir)

    # Auto-check on startup so the user immediately sees current status
    root.after(200, do_check)
    root.mainloop()
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="HMBTN PS4 OTA Downloader & FTP Sync")
    parser.add_argument("--manifest", default=DEFAULT_MANIFEST_URL, help="URL manifest hmbtn-loader.json")
    parser.add_argument("--dir", default=str(DEFAULT_TARGET_DIR), help="Folder tujuan lokal")
    parser.add_argument("--check", action="store_true", help="Cek update via CLI (tanpa GUI)")
    parser.add_argument("--download", action="store_true", help="Unduh file yang belum up-to-date via CLI")
    parser.add_argument("--force", action="store_true", help="Paksa unduh ulang meski SHA-256 cocok")
    parser.add_argument("--skip-en", action="store_true", help="Lewati patch_en.hmp")
    parser.add_argument("--push-ps4", action="store_true", help="Upload ke PS4 via FTP")
    parser.add_argument("--ps4-ip", default="10.0.0.90", help="IP PS4 FTP")
    parser.add_argument("--ps4-port", type=int, default=2121, help="Port PS4 FTP")
    parser.add_argument("--include-disc", action="store_true", help="Ikut kirim disc/disc.bin ke PS4")
    parser.add_argument("--include-pkg", action="store_true", help="Ikut kirim PKG launcher ke /data/pkg/")
    args = parser.parse_args()

    if args.check or args.download or args.push_ps4:
        return run_cli(args)
    return launch_gui()


if __name__ == "__main__":
    sys.exit(main())
