# PortMaster package

This folder holds the PortMaster packaging files for the US release of
*Odin Sphere Leifthrasir* (`PCSE00899`, v01.00). The package uses the
device's SDL2, EGL/GLES, audio, and C++ runtime libraries. The ARM build
requires glibc 2.38 or later and `GLIBCXX_3.4.32`.

## Build the ZIP

Build OSRT with the [ARM Docker setup](../README.md#build), adding
`-DOSRT_STATIC_CXX_RUNTIME=OFF` to the CMake configure command. Use a clean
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

The archive is `releases/odinsphere.zip`. See the [installation steps](../README.md#installing-with-portmaster)
for copying your game files and launching. Follow PortMaster's
[packaging guide](https://portmaster.games/contribute/porting/packaging/)
when preparing a catalogue submission.
