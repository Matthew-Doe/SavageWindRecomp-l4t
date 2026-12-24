<p align="center"><img src="docs/media/banner.png" alt="Savage Wind Recomp" width="580"></p>

# Savage Wind Recomp for Switch OLED

This experimental fork runs *Breath of the Wild* 1.9.0 on the Nintendo Switch OLED with Switchroot L4T. Savage Wind recompiles the CPU code to AArch64. The game SDK runs its own NVN renderer, with [Landfall](https://github.com/Matthew-Doe/landfall-l4t) handling the GPU and display.

**To play, you don't need this repository:** [Landfall](https://github.com/Matthew-Doe/landfall-l4t#play) has the two downloads and the steps. This page is for building it yourself.

[Build for L4T](#build-for-l4t) · [Run on the OLED](#run-on-the-oled) · [Upstream Savage Wind](https://github.com/Revivedx/SavageWindRecomp)

Great Plateau gameplay has been tested with Joy-Con input, audio and 1280×720 NVDC. The tested target is the 4 GB OLED with kernel 4.9.140-l4t and NVIDIA R32.7.4. See [the OLED development notes](docs/SWITCH-OLED-L4T.md) for current limits.

## Build for L4T

Use your own local BOTW **1.9.0** files in `extracted/exefs/` and `extracted/romfs/`. The build needs Clang, LLD, Make, Python and the Linux dependencies in the [Linux source build guide](docs/linux.md#building-from-source). For cross-building, provide an ARM64 `SYSROOT` and the target SDL3, FFmpeg, Vulkan, shaderc and zlib development files in that sysroot or an ARM64 `DEPS` prefix. Build on a workstation to keep the large compilation off the OLED.

```sh
git clone https://github.com/Matthew-Doe/SavageWindRecomp-l4t.git
git clone https://github.com/Matthew-Doe/landfall-l4t.git
cd SavageWindRecomp-l4t

python3 -m venv tools/venv
tools/venv/bin/pip install lz4 capstone unicorn
make ARCH=aarch64 gen

make -j4 ARCH=aarch64 B=build/lf-embedded \
  SYSROOT=/path/to/arm64-sysroot DEPS=/path/to/arm64-deps \
  LANDFALL_DIR="$PWD/../landfall-l4t"
```

For direct NVDC, also pass `NVBUF=/path/to/r32.7.4-multimedia-headers` and, when needed, `DRM=/path/to/target-drm-headers`. The build can use SDL3 without the NVDC headers.

Keep `build/lf-embedded/savagewind`, `swgame.so` and `swgame.so.id` from the same build together. Copy them and the required ARM64 shared libraries to the OLED. Rebuild the pair together after changing generator settings or build inputs.

## Run on the OLED

Start from an active X11 session as a normal user. Keep a writable scratch profile and provide the absolute path to your own `extracted` directory. The example assumes the executable and game library are in the same directory.

```sh
cd /path/to/copied-build
profile=$(mktemp -d "$HOME/savagewind-l4t.XXXXXXXX")
ln -s /path/to/extracted "$profile/extracted"
SAVAGEWIND_DATA_ROOT="$profile" \
SAVAGEWIND_GAME_LIB="$PWD/swgame.so" \
SAVAGEWIND_GRAPHICS=landfall LANDFALL_PRESENT=sdl3 \
  ./savagewind
```

For output straight to the panel, as players use it, make Landfall's package from this build with `package/make.sh` in the Landfall repository. Its start service stops the desktop and brings it back.

Without a compiler set up, `python3 tools/switch_build.py` builds the game library with a bundled compiler (`tools/fetch_zig.sh`), and `tools/switch_check.py` and `tools/switch_copy.py` check a dump and copy it to the Switch. Landfall Setup is a window around these three.

Keep the game, saves, extracted data and generated files to yourself.

For desktop Vulkan use the [Linux guide](docs/linux.md) or [Windows guide](docs/BUILD-windows.md). The [contributing guide](CONTRIBUTING.md) explains repository policy and tests.

## Credits

Forked from [Savage Wind Recomp](https://github.com/Revivedx/SavageWindRecomp), which builds on [LAS Recomp](https://github.com/peiikai/LASRecomp). See [MIT License](LICENSE) and [third-party notices](docs/third-party.md). Project development is AI-assisted and checked on hardware. *The Legend of Zelda: Breath of the Wild* is © Nintendo. Supply your own game files.
