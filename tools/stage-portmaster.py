#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage OSRT for PortMaster-New's checker and archive builder."""

import argparse
import json
import shutil
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PORT = ROOT / "packaging" / "odinsphere"
DCRT = ROOT / "reference-dcrt"
LICENSES = {
    "LICENSE.osrt.txt": ROOT / "LICENSE",
    "LICENSE.dcrt.txt": DCRT / "LICENSE",
    "LICENSE.vita3k.txt": DCRT / "licenses/Vita3K-GPL-2.txt",
    "LICENSE.vita-headers.txt": DCRT / "licenses/vita-headers-MIT.txt",
    "LICENSE.libatrac9.txt": DCRT / "licenses/LibAtrac9-MIT.txt",
    "LICENSE.glslang.txt": DCRT / "third_party/glslang/LICENSE.txt",
    "LICENSE.spirv-cross.txt": DCRT / "third_party/SPIRV-Cross/LICENSE",
    "LICENSE.fmt.txt": DCRT / "third_party/fmt/LICENSE",
}


def is_armhf(path):
    if not path.is_file():
        return False
    with path.open("rb") as file:
        elf = file.read(52)
    return (len(elf) == 52 and elf[:6] == b"\x7fELF\x01\x01" and
            int.from_bytes(elf[18:20], "little") == 40 and
            bool(int.from_bytes(elf[36:40], "little") & 0x400))


def elf_kind(path):
    if not path.is_file():
        return None
    with path.open("rb") as file:
        elf = file.read(20)
    if len(elf) < 20 or elf[:4] != b"\x7fELF":
        return None
    return elf[4], int.from_bytes(elf[18:20], "little")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("portmaster_new", type=Path, help="PortMaster-New checkout")
    parser.add_argument("runtime", type=Path,
                        help="armhf osrt-audit from a build with the ETC2 encoder enabled")
    parser.add_argument("screenshot", type=Path, help="640x480 PNG gameplay capture")
    parser.add_argument("--glibc228", type=Path, metavar="DIR",
                        help="build directory of tools/build-glibc228.sh (ETC2=1): adds the "
                             "glibc 2.28 fallback binaries the launcher picks on older firmware")
    parser.add_argument("--dcgl", type=Path, metavar="DIR",
                        help="output of tools/dcgl/build.sh: adds the 64-bit GL helper the "
                             "launcher uses on muOS PowerVR devices (odinsphere/dcgl/)")
    args = parser.parse_args()

    root = args.portmaster_new.resolve()
    if not (root / "tools/build_release.py").is_file():
        parser.error("PortMaster-New checkout has no tools/build_release.py")
    dest = root / "ports/odinsphere"
    if dest.exists():
        parser.error(f"choose a checkout without an existing port at {dest}")

    if not is_armhf(args.runtime):
        parser.error("runtime must be a little-endian ARM hard-float ELF")
    encoder = args.runtime.with_name("osrt-etc2-build")
    if not is_armhf(encoder):
        parser.error(f"missing or invalid armhf ETC2 encoder: {encoder}")
    with args.screenshot.open("rb") as file:
        png = file.read(24)
    if (png[:16] != b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR" or
            int.from_bytes(png[16:20], "big") != 640 or
            int.from_bytes(png[20:24], "big") != 480):
        parser.error("screenshot must be a 640x480 PNG")
    licenses = {**LICENSES, "LICENSE.etc2comp.txt": args.runtime.with_name("etc2comp-LICENSE.txt"),
                "LICENSE.etcpak.txt": args.runtime.with_name("etcpak-LICENSE.txt")}
    compat = {}
    if args.glibc228:
        for name in ("osrt-audit-glibc2.28", "osrt-etc2-build-glibc2.28"):
            path = args.glibc228 / name
            if not is_armhf(path):
                parser.error(f"missing or invalid armhf binary: {path}")
            compat[name] = path
        for name in ("libcxx", "libcxxabi", "libunwind", "zlib"):
            licenses[f"LICENSE.{name}.txt"] = args.glibc228 / f"{name}-LICENSE.txt"
    dcgl = {}
    if args.dcgl:
        server = args.dcgl / "dcgl-server"
        client = args.dcgl / "libSDL2-2.0.so.0"
        if elf_kind(server) != (2, 183):
            parser.error(f"missing or invalid aarch64 dcgl-server: {server}")
        if not is_armhf(client):
            parser.error(f"missing or invalid armhf dcgl client: {client}")
        dcgl = {"dcgl-server": server, "libSDL2-2.0.so.0": client}
    for source in licenses.values():
        if not source.is_file():
            parser.error(f"license file missing: {source}")

    payload = dest / "odinsphere"
    (payload / "gamedata").mkdir(parents=True)
    (payload / "licenses").mkdir()
    for name in ("Odin Sphere Leifthrasir.sh", "port.json", "gameinfo.xml", "README.md"):
        data = (PORT / name).read_bytes().replace(b"\r\n", b"\n")
        (dest / name).write_bytes(data)
    if not compat:
        # Without the fallback the package needs the normal build's glibc.
        port = json.loads((dest / "port.json").read_text())
        port["attr"]["min_glibc"] = "2.38"
        (dest / "port.json").write_text(json.dumps(port, indent=2) + "\n")
    shutil.copyfile(PORT / "odinsphere/gamedata/README.txt", payload / "gamedata/README.txt")
    shutil.copyfile(args.runtime, payload / "osrt-audit")
    shutil.copyfile(encoder, payload / "osrt-etc2-build")
    for name, source in compat.items():
        shutil.copyfile(source, payload / name)
    if dcgl:
        (payload / "dcgl").mkdir()
        for name, source in dcgl.items():
            shutil.copyfile(source, payload / "dcgl" / name)
    shutil.copyfile(args.screenshot, dest / "screenshot.png")
    shutil.copyfile(PORT / "cover.png", dest / "cover.png")
    for name, source in licenses.items():
        shutil.copyfile(source, payload / "licenses" / name)
    print(dest)


if __name__ == "__main__":
    main()
