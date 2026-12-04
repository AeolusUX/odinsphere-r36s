# PortMaster package

This folder holds the PortMaster packaging files for the US release of
*Odin Sphere Leifthrasir* (`PCSE00899`, v01.00). The package uses the
device's SDL2, EGL/GLES, audio, and C++ runtime libraries. The normal ARM
build requires glibc 2.38 or later and `GLIBCXX_3.4.32`; the optional glibc
2.28 build links its C++ runtime statically.

## Build the ZIP

Build OSRT with the [ARM Docker setup](../README.md#build). Add
`-DOSRT_STATIC_CXX_RUNTIME=OFF -DOSRT_ETC2_ENCODER=ON` to the CMake
configure command and build both targets with
`cmake --build . --target osrt-audit osrt-etc2-build -j4`.
The encoder uses the pinned Apache-2.0 Etc2Comp dependency from dcrt's
encoder build, and the BSD-3-Clause etcpak in `third_party/etcpak` for the
pre-launch build from the game archives (`osrt-etc2-build --from-game`). The staging tool takes the encoder and its license from
the runtime's build directory. Use a clean
[PortMaster-New](https://github.com/PortsMaster/PortMaster-New) checkout
and a 640×480 PNG gameplay capture. Run from the OSRT repository:

```sh
python3 tools/stage-portmaster.py /path/to/PortMaster-New \
  build-armhf/dcrt/osrt-audit /path/to/screenshot.png
cd /path/to/PortMaster-New
mkdir -p releases
python3 tools/build_release.py --do-check
python3 tools/build_release.py --quick-build odinsphere
```

To include the glibc 2.28 fallback for older firmware, build it with
`ETC2=1 sh tools/build-glibc228.sh build-glibc228` (see the
[main README](../README.md#build)) and add
`--glibc228 build-glibc228` to the `stage-portmaster.py` command. The
launcher runs it when the normal `osrt-audit` cannot start, and
`port.json` then declares `min_glibc` 2.28.

The archive is `releases/odinsphere.zip`. See the [installation steps](../README.md#installing-with-portmaster)
for copying your game files and launching. Follow PortMaster's
[packaging guide](https://portmaster.games/contribute/porting/packaging/)
when preparing a catalogue submission.
