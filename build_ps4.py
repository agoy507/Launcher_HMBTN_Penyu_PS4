"""Build and package Harvest Moon: BTN Dynamic Launcher for PS4 (OpenOrbis)."""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parent
SDK = Path(os.environ.get("OO_PS4_TOOLCHAIN", r"E:\PS4\OpenOrbis\OpenOrbis\PS4Toolchain")).resolve()


def find_llvm_bin() -> Path:
    env = os.environ.get("LLVM_BIN")
    if env:
        return Path(env).resolve()
    default = Path(r"C:\Program Files\LLVM\bin")
    if (default / "clang.exe").is_file():
        return default.resolve()
    clang_on_path = shutil.which("clang")
    if clang_on_path:
        return Path(clang_on_path).resolve().parent
    return default.resolve()


LLVM_BIN = find_llvm_bin()

TITLE_ID = "HMBT00003"
CONTENT_ID = f"UP0000-{TITLE_ID}_00-HMBTNLAUNCHER001"
VERSION = "01.16"
MASTER_VERSION = "01.00"
TITLE = "Harvest Moon: BTN Launcher"
TARGET_TRIPLE = "x86_64-pc-freebsd12-elf"

CORE_SOURCES = [
    "src/tinfl.c",
    "src/elf64_core_loader.c",
    "src/hmbtn_ota.c",
    "src/hmbtn_patcher.c",
    "src/hmbtn_savestate.c",
    "src/hmbtn_scaler.c",
    "src/pe64_loader.c",
    "src/msabi_bridge.c",
    "src/host/penyu_disc.c",
    "src/host/penyu_host.c",
    "src/host/penyu_host_config.c",
    "src/host/penyu_host_diag.c",
    "src/host/penyu_host_disc.c",
    "src/host/penyu_host_gp0.c",
    "src/host/penyu_host_gpu.c",
    "src/host/penyu_host_math.c",
    "src/host/penyu_host_sound_tick.c",
    "src/host/penyu_host_video.c",
    "src/host/penyu_memory_card.c",
    "src/host/penyu_pcm_mixer.c",
    "src/host/penyu_sound_assets.c",
    "src/host/penyu_spu.c",
    "src/host/penyu_xa.c",
    "src/platform/ps4/penyu_audio_ps4.c",
    "src/platform/ps4/penyu_host_video_ps4.c",
    "src/platform/ps4/penyu_launcher_video.c",
    "src/platform/ps4/launcher_main.c",
]

BOOT_ONLY_SOURCES = [
    "src/platform/ps4/boot_main.c",
]

SOURCES = CORE_SOURCES + BOOT_ONLY_SOURCES

TEMPLATE_FILES = [
    "sce_sys/icon0.png",
    "sce_sys/about/right.sprx",
    "sce_module/libc.prx",
    "sce_module/libSceFios2.prx",
]

OPTIONAL_TEMPLATE_FILES = [
    "sce_sys/pic0.png",
    "sce_sys/pic1.png",
]


def run_cmd(cmd: list[str | Path], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    printable = " ".join(str(c) for c in cmd)
    print(f"> {printable}", flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, check=True)


def main() -> int:
    build_dir = ROOT / "build"
    obj_dir = build_dir / "obj"
    stage_dir = build_dir / "pkg_stage"
    obj_dir.mkdir(parents=True, exist_ok=True)
    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    stage_dir.mkdir(parents=True, exist_ok=True)

    clang = LLVM_BIN / "clang.exe"
    lld = LLVM_BIN / "ld.lld.exe"
    sdk_tools = SDK / "bin" / "windows"
    sdk_inc = SDK / "include"
    sdk_lib = SDK / "lib"

    for required in (clang, lld, sdk_tools / "create-fself.exe", sdk_tools / "PkgTool.Core.exe", sdk_tools / "create-gp4.exe"):
        if not required.is_file():
            raise FileNotFoundError(f"Required toolchain binary missing: {required}")

    core_objects: list[Path] = []
    boot_objects: list[Path] = []
    common_cflags = [
        f"--target={TARGET_TRIPLE}",
        "-std=gnu17",
        "-O3",
        "-march=btver2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fPIC",
        "-ffunction-sections",
        "-fdata-sections",
        "-DHMBTN_PS4=1",
        "-D_GNU_SOURCE",
        "-isystem", sdk_inc,
        "-I", ROOT / "include",
        "-I", ROOT / "src" / "host",
        "-I", ROOT / "src" / "platform" / "ps4",
    ]

    for rel in CORE_SOURCES:
        src = ROOT / rel
        obj = obj_dir / (rel.replace("/", "_").replace(".c", ".o"))
        run_cmd([clang, *common_cflags, "-c", src, "-o", obj])
        core_objects.append(obj)

    for rel in BOOT_ONLY_SOURCES:
        src = ROOT / rel
        obj = obj_dir / (rel.replace("/", "_").replace(".c", ".o"))
        run_cmd([clang, *common_cflags, "-c", src, "-o", obj])
        boot_objects.append(obj)

    objects = core_objects + boot_objects

    # Link hot-updatable dynamic ELF64 core (hmbtn_core.elf)
    core_elf_path = build_dir / "hmbtn_core.elf"
    run_cmd([
        lld,
        "-m", "elf_x86_64",
        "-shared",
        "-Bsymbolic",
        "--gc-sections",
        "--export-dynamic",
        "-o", core_elf_path,
        *core_objects,
        "-L", sdk_lib,
        "-l:libclang_rt.builtins-x86_64.a",
    ])

    # Verify every single undefined symbol in hmbtn_core.elf exists in boot_main.c!
    llvm_nm = LLVM_BIN / "llvm-nm.exe"
    nm_out = subprocess.check_output([str(llvm_nm), "-u", str(core_elf_path)], text=True)
    undef_syms = sorted({
        line.split()[-1].strip()
        for line in nm_out.splitlines()
        if line.strip().startswith("U ")
    })
    boot_src = (ROOT / "src" / "platform" / "ps4" / "boot_main.c").read_text(encoding="utf-8")
    missing_syms = [
        s for s in undef_syms
        if f"SYM_FN({s})" not in boot_src
        and f"SYM_DATA({s})" not in boot_src
        and f'"{s}"' not in boot_src
    ]
    if missing_syms:
        raise RuntimeError(f"hmbtn_core.elf imports symbols missing from boot_main.c: {missing_syms}")
    forbidden_prefixes = ("sceAppInstUtil", "sceBgft")
    forbidden_syms = [s for s in undef_syms if s.startswith(forbidden_prefixes)]
    if forbidden_syms:
        raise RuntimeError(
            f"hmbtn_core.elf imports unloaded internal PRX symbols (resolve to NULL on PS4): {forbidden_syms}"
        )
    core_sha = hashlib.sha256(core_elf_path.read_bytes()).hexdigest()
    print(f"CORE_ELF_OK: {core_elf_path} ({core_elf_path.stat().st_size:,} bytes, {len(undef_syms)} host syms verified, SHA-256: {core_sha})")

    elf_path = build_dir / "hmbtn_launcher.elf"
    libraries = [
        f"-l:{lib}" for lib in (
            "libclang_rt.builtins-x86_64.a",
            "libSDL2.a",
            "libc.a",
            "libkernel.so",
            "libSceSystemService.so",
            "libSceUserService.so",
            "libSceVideoOut.so",
            "libSceAudioOut.so",
            "libScePad.so",
            "libSceSysmodule.so",
            "libSceNet.so",
            "libSceSsl.so",
            "libSceHttp.so",
        )
    ]
    run_cmd([
        lld,
        "-m", "elf_x86_64",
        "-pie",
        "--script", SDK / "link.x",
        "--eh-frame-hdr",
        "--gc-sections",
        "--no-undefined",
        "--error-limit=0",
        "-o", elf_path,
        sdk_lib / "crt1.o",
        *objects,
        "-L", sdk_lib,
        "--as-needed",
        "--start-group",
        *libraries,
        "--end-group",
    ])

    env = {**os.environ, "OO_PS4_TOOLCHAIN": str(SDK)}
    env.setdefault("DOTNET_ROLL_FORWARD", "Major")

    included_assets = list(TEMPLATE_FILES)
    for rel in OPTIONAL_TEMPLATE_FILES:
        if (ROOT / "assets" / rel).is_file():
            included_assets.append(rel)

    for rel in included_assets:
        dst = stage_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / "assets" / rel, dst)

    run_cmd([
        sdk_tools / "create-fself.exe",
        "-in", elf_path,
        "--out", "launcher.oelf",
        "--eboot", "eboot.bin",
        "--paid", "0x3800000000000011",
    ], cwd=stage_dir, env=env)

    run_cmd([sdk_tools / "PkgTool.Core.exe", "sfo_new", "sce_sys/param.sfo"], cwd=stage_dir, env=env)
    sfo_entries = [
        ("APP_TYPE", "Integer", 4, 1),
        ("APP_VER", "Utf8", 8, VERSION),
        ("ATTRIBUTE", "Integer", 18, 0),
        ("CATEGORY", "Utf8", 4, "gde"),
        ("FORMAT", "Utf8", 4, "obs"),
        ("CONTENT_ID", "Utf8", 48, CONTENT_ID),
        ("DOWNLOAD_DATA_SIZE", "Integer", 4, 0),
        ("SYSTEM_VER", "Integer", 4, 1020),
        ("TITLE", "Utf8", 128, TITLE),
        ("TITLE_ID", "Utf8", 12, TITLE_ID),
        ("VERSION", "Utf8", 8, MASTER_VERSION),
    ]
    for key, kind, maxsize, value in sfo_entries:
        run_cmd([
            sdk_tools / "PkgTool.Core.exe", "sfo_setentry", "sce_sys/param.sfo", key,
            "--type", kind, "--maxsize", str(maxsize), "--value", str(value),
        ], cwd=stage_dir, env=env)

    pkg_files = ["eboot.bin", "sce_sys/param.sfo", *included_assets]
    run_cmd([
        sdk_tools / "create-gp4.exe",
        "-out", "launcher.gp4",
        f"--content-id={CONTENT_ID}",
        "--files", " ".join(pkg_files),
    ], cwd=stage_dir, env=env)

    gp4_path = stage_dir / "launcher.gp4"
    gp4 = ET.parse(gp4_path)
    rootdir = gp4.getroot().find("rootdir")
    assert rootdir is not None
    for rel in pkg_files:
        cur = rootdir
        for part in rel.split("/")[:-1]:
            child = cur.find(f"dir[@targ_name='{part}']")
            if child is None:
                child = ET.SubElement(cur, "dir", {"targ_name": part})
            cur = child
    ET.indent(gp4)
    gp4.write(gp4_path, encoding="utf-8", xml_declaration=True)

    run_cmd([sdk_tools / "PkgTool.Core.exe", "pkg_build", "launcher.gp4", "."], cwd=stage_dir, env=env)

    pkg_src = stage_dir / f"{CONTENT_ID}.pkg"
    with pkg_src.open("rb") as f:
        if f.read(4) != b"\x7fCNT":
            raise ValueError(f"Invalid PKG magic in {pkg_src}")
    run_cmd([sdk_tools / "PkgTool.Core.exe", "pkg_validate", pkg_src.name], cwd=stage_dir, env=env)

    pkg_out = build_dir / f"{CONTENT_ID}.pkg"
    shutil.copyfile(pkg_src, pkg_out)
    sha256 = hashlib.sha256(pkg_out.read_bytes()).hexdigest()
    print(f"\nSUCCESS: {pkg_out} ({pkg_out.stat().st_size:,} bytes, SHA-256: {sha256})", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
