#!/usr/bin/env python3
"""Set up pinned FFmpeg, SDL2, and u-config (pkg-config) MSVC x64 dependencies.

Downloads official prebuilt FFmpeg shared-dev (GyanD/codexffmpeg) and SDL2 VC-devel
(libsdl-org/SDL), builds u-config (skeeto/u-config) as pkg-config.exe with MSVC cl.exe,
and generates matching pkg-config (.pc) files under <prefix>/lib/pkgconfig.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.request
import zipfile

FFMPEG_URLS = {
    "5.0.1": (
        "https://github.com/GyanD/codexffmpeg/releases/download/5.0.1/"
        "ffmpeg-5.0.1-full_build-shared.7z"
    ),
    "7.1.1": (
        "https://github.com/GyanD/codexffmpeg/releases/download/7.1.1/"
        "ffmpeg-7.1.1-full_build-shared.7z"
    ),
}

SDL2_URL_TEMPLATE = (
    "https://github.com/libsdl-org/SDL/releases/download/release-{ver}/"
    "SDL2-devel-{ver}-VC.zip"
)

UCONFIG_URL_TEMPLATE = (
    "https://github.com/skeeto/u-config/releases/download/{ver}/pkg-config.c"
)


def download(url: str, dest: str, retries: int = 3) -> None:
    if os.path.exists(dest) and os.path.getsize(dest) > 0:
        print(f"[skip] already downloaded: {dest}")
        return
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    tmp = dest + ".part"
    for attempt in range(1, retries + 1):
        try:
            print(f"[download] ({attempt}/{retries}) {url}")
            req = urllib.request.Request(url, headers={"User-Agent": "ffmpeg_core-ci/1.0"})
            with urllib.request.urlopen(req, timeout=120) as resp, open(tmp, "wb") as out:
                shutil.copyfileobj(resp, out, length=1024 * 256)
            os.replace(tmp, dest)
            print(f"[ok] {dest} ({os.path.getsize(dest)} bytes)")
            return
        except Exception as exc:
            if os.path.exists(tmp):
                os.remove(tmp)
            if attempt == retries:
                raise
            print(f"[retry] download failed: {exc}")
            time.sleep(3 * attempt)


def extract_7z(archive: str, out_dir: str) -> None:
    os.makedirs(out_dir, exist_ok=True)
    seven_z = shutil.which("7z") or r"C:\Program Files\7-Zip\7z.exe"
    subprocess.run([seven_z, "x", "-y", f"-o{out_dir}", archive], check=True)


def find_single_subdir(parent: str) -> str:
    entries = [
        os.path.join(parent, name)
        for name in os.listdir(parent)
        if os.path.isdir(os.path.join(parent, name))
    ]
    if len(entries) != 1:
        raise RuntimeError(f"Expected 1 extracted dir under {parent}, found: {entries}")
    return entries[0]


def build_pkg_config(src_c: str, work_dir: str, out_exe: str) -> None:
    with open(src_c, "r", encoding="utf-8") as f:
        code = f.read()

    # Patch the 3 GCC-specific annotations in u-config for MSVC cl.exe.
    code = code.replace(
        "#define assert(c)     while (!(c)) __builtin_unreachable()",
        "#define assert(c)     while (!(c)) __assume(0)",
    )
    code = code.replace("__attribute((noreturn))", "")
    code = code.replace("__attribute((force_align_arg_pointer))", "")

    patched_c = os.path.join(work_dir, "pkg-config-msvc.c")
    obj_file = os.path.join(work_dir, "pkg-config.obj")
    with open(patched_c, "w", encoding="utf-8", newline="\n") as f:
        f.write(code)

    cmd = [
        "cl.exe",
        "/nologo",
        "/O2",
        "/GS-",
        f"/Fe:{out_exe}",
        f"/Fo:{obj_file}",
        patched_c,
        "/link",
        "/SUBSYSTEM:CONSOLE",
        "/ENTRY:mainCRTStartup",
        "kernel32.lib",
        "libvcruntime.lib",
        "libucrt.lib",
    ]
    print("[build] compiling u-config pkg-config.exe with MSVC...")
    subprocess.run(cmd, check=True)


def write_ffmpeg_pc_files(prefix: str) -> None:
    inc = os.path.join(prefix, "include")
    pc_dir = os.path.join(prefix, "lib", "pkgconfig")
    os.makedirs(pc_dir, exist_ok=True)

    libs_meta = [
        ("libavformat", "avformat", "libavformat/version_major.h", "libavformat/version.h", "LIBAVFORMAT"),
        ("libavcodec", "avcodec", "libavcodec/version_major.h", "libavcodec/version.h", "LIBAVCODEC"),
        ("libavdevice", "avdevice", "libavdevice/version_major.h", "libavdevice/version.h", "LIBAVDEVICE"),
        ("libavutil", "avutil", "libavutil/version.h", "libavutil/version.h", "LIBAVUTIL"),
        ("libavfilter", "avfilter", "libavfilter/version_major.h", "libavfilter/version.h", "LIBAVFILTER"),
        ("libswresample", "swresample", "libswresample/version_major.h", "libswresample/version.h", "LIBSWRESAMPLE"),
    ]
    for pc_name, lib_name, h_maj, h_ver, macro in libs_meta:
        txt = ""
        h_maj_path = os.path.join(inc, h_maj)
        h_ver_path = os.path.join(inc, h_ver)
        if os.path.exists(h_maj_path):
            with open(h_maj_path, "r", encoding="utf-8") as f:
                txt += f.read() + "\n"
        with open(h_ver_path, "r", encoding="utf-8") as f:
            txt += f.read() + "\n"
        maj = re.search(rf"#define\s+{macro}_VERSION_MAJOR\s+(\d+)", txt)
        mn = re.search(rf"#define\s+{macro}_VERSION_MINOR\s+(\d+)", txt)
        mic = re.search(rf"#define\s+{macro}_VERSION_MICRO\s+(\d+)", txt)
        if not (maj and mn and mic):
            raise RuntimeError(f"Failed to parse {macro} version from {h_ver_path}")
        ver = f"{maj.group(1)}.{mn.group(1)}.{mic.group(1)}"
        content = (
            "prefix=${pcfiledir}/../..\n"
            "libdir=${prefix}/lib\n"
            "includedir=${prefix}/include\n\n"
            f"Name: {pc_name}\n"
            f"Description: FFmpeg {pc_name}\n"
            f"Version: {ver}\n"
            f"Libs: -L${{libdir}} -l{lib_name}\n"
            "Cflags: -I${includedir}\n"
        )
        with open(os.path.join(pc_dir, f"{pc_name}.pc"), "w", encoding="utf-8", newline="\n") as f:
            f.write(content)
        print(f"[pc] {pc_name}.pc -> {ver}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Prepare Windows x64 dev dependencies for ffmpeg_core.")
    parser.add_argument("--toolchain", choices=["msvc", "mingw"], default="msvc")
    parser.add_argument("--ffmpeg-version", choices=sorted(FFMPEG_URLS.keys()), default="5.0.1")
    parser.add_argument("--sdl2-version", default="2.28.5")
    parser.add_argument("--uconfig-version", default="v0.35.0")
    parser.add_argument("--prefix", default="clib")
    parser.add_argument("--work-dir", default="cbuild")
    args = parser.parse_args()

    prefix = os.path.abspath(args.prefix)
    work_dir = os.path.abspath(args.work_dir)
    dl_dir = os.path.join(work_dir, "downloads")
    inc_dir = os.path.join(prefix, "include")
    lib_dir = os.path.join(prefix, "lib")
    bin_dir = os.path.join(prefix, "bin")
    for d in (dl_dir, inc_dir, lib_dir, bin_dir):
        os.makedirs(d, exist_ok=True)

    ff_archive = os.path.join(dl_dir, f"ffmpeg-{args.ffmpeg_version}-full_build-shared.7z")
    download(FFMPEG_URLS[args.ffmpeg_version], ff_archive)

    ff_extract = os.path.join(work_dir, f"ffmpeg-{args.ffmpeg_version}")
    if os.path.exists(ff_extract):
        shutil.rmtree(ff_extract)
    extract_7z(ff_archive, ff_extract)
    ff_root = find_single_subdir(ff_extract)

    # Install FFmpeg headers, toolchain import libs, and runtime DLLs
    shutil.copytree(os.path.join(ff_root, "include"), inc_dir, dirs_exist_ok=True)
    lib_ext = ".lib" if args.toolchain == "msvc" else ".dll.a"
    for fn in os.listdir(os.path.join(ff_root, "lib")):
        if fn.endswith(lib_ext):
            shutil.copy2(os.path.join(ff_root, "lib", fn), os.path.join(lib_dir, fn))
    for fn in os.listdir(os.path.join(ff_root, "bin")):
        if fn.endswith(".dll"):
            shutil.copy2(os.path.join(ff_root, "bin", fn), os.path.join(bin_dir, fn))

    write_ffmpeg_pc_files(prefix)

    if args.toolchain == "msvc":
        sdl_archive = os.path.join(dl_dir, f"SDL2-devel-{args.sdl2_version}-VC.zip")
        uconfig_c = os.path.join(dl_dir, f"pkg-config-{args.uconfig_version}.c")
        download(SDL2_URL_TEMPLATE.format(ver=args.sdl2_version), sdl_archive)
        download(UCONFIG_URL_TEMPLATE.format(ver=args.uconfig_version), uconfig_c)

        sdl_extract = os.path.join(work_dir, f"sdl2-{args.sdl2_version}")
        if os.path.exists(sdl_extract):
            shutil.rmtree(sdl_extract)
        with zipfile.ZipFile(sdl_archive, "r") as zf:
            zf.extractall(sdl_extract)
        sdl_root = find_single_subdir(sdl_extract)

        # Install SDL2 headers under include/SDL2 (for #include "SDL2/SDL.h"), x64 libs & DLL
        shutil.copytree(os.path.join(sdl_root, "include"), os.path.join(inc_dir, "SDL2"), dirs_exist_ok=True)
        for fn in ("SDL2.lib", "SDL2main.lib"):
            shutil.copy2(os.path.join(sdl_root, "lib", "x64", fn), os.path.join(lib_dir, fn))
        shutil.copy2(os.path.join(sdl_root, "lib", "x64", "SDL2.dll"), os.path.join(bin_dir, "SDL2.dll"))

        pkg_config_exe = os.path.join(bin_dir, "pkg-config.exe")
        build_pkg_config(uconfig_c, work_dir, pkg_config_exe)

        env = os.environ.copy()
        env["PKG_CONFIG_PATH"] = os.path.join(lib_dir, "pkgconfig")
        out = subprocess.check_output(
            [pkg_config_exe, "--modversion", "libavformat", "libavcodec", "libavutil", "libswresample"],
            env=env,
            text=True,
        )
        print("[ok] pkg-config verified:\n" + out.strip())
    return 0


if __name__ == "__main__":
    sys.exit(main())
