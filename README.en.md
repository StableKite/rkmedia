[Русская версия](README.md)

# RKMedia — StableKite fork

A Rockchip RKMedia/EasyMedia fork updated for current Rockchip userspace/kernel APIs, with primary validation on RK3588 / Orange Pi 5.

## Default build

```bash
cmake -S . -B build -G Ninja
cmake --build build -j"$(nproc)"
```

Default-build contract:

- `Release` (`-O3`, `NDEBUG`);
- `WARNINGS_AS_ERRORS=ON`: GCC/Clang use `-Wall -Wextra -Wshadow -Werror`;
- `BUILD_SHARED_LIBS=OFF`: the main artifact is static `libeasymedia.a`;
- `RKMEDIA_ENABLE_LTO=ON`: LTO/IPO is enabled when supported by the toolchain;
- `-ffast-math` is enabled for GCC/Clang;
- `RKMEDIA_TARGET_SOC=AUTO` resolves target-specific tuning conservatively. A native RK3588/RK3588S build (including Orange Pi 5) is detected from Device Tree/CPU information and receives `-mcpu=cortex-a76.cortex-a55`; ordinary x86 and generic AArch64 machines do not receive that flag;
- an `AUTO` cross-build **does not guess the SoC** merely from `CMAKE_SYSTEM_PROCESSOR=aarch64`. For an RK3588 cross-build use `-DRKMEDIA_TARGET_SOC=RK3588`; for an intentionally generic AArch64 target use `-DRKMEDIA_TARGET_SOC=GENERIC`;
- `-march=native` is **never enabled by default**. When building directly on the final machine it may additionally be enabled explicitly with `-DRKMEDIA_NATIVE_OPTIMIZATION=ON`;
- `RKMEDIA_FULL_BUILD=ON`: all library capabilities are enabled by default. Missing external dependencies fail configure/build instead of silently reducing functionality.

Example cross-build specifically targeting RK3588:

```bash
cmake -S . -B build -G Ninja -DRKMEDIA_TARGET_SOC=RK3588
```

Example explicitly generic target without RK3588-specific tuning:

```bash
cmake -S . -B build -G Ninja -DRKMEDIA_TARGET_SOC=GENERIC
```

For a diagnostic source/CI build without vendor SDKs:

```bash
cmake -S . -B build-core -G Ninja -DRKMEDIA_FULL_BUILD=OFF
cmake --build build-core -j"$(nproc)"
```

This is not the production default.

## Full profile

The default full profile enables MPP encode/decode/OSD, RGA, V4L2 capture/output, DRM display, ALSA, FFmpeg, Ogg/Vorbis, Live555, UVC, RkAiq, RKNN, RockFace, RockX, RKAP AEC/ANR, motion/occlusion detection and guard flow in addition to the core Flow/Stream/Filter/Encoder/Decoder/Muxer/Demuxer code.

Vendor modules require their matching SDK/development headers. On current RK3588 systems the RKNN integration prefers Toolkit2 (`rknn_api.h` + `librknnrt`), with the legacy API retained only as a fallback for older environments.

## Static linking

RKMedia registers factories through translation-unit static initializers. The installed static `libeasymedia.pc` uses `--whole-archive/--no-whole-archive` so registrar objects are not discarded. Registry storage itself uses function-local statics and is not dependent on cross-translation-unit global initialization order.

## RK3588 compatibility

Validated Orange Pi 5 environment:

- Linux `6.1.119-rt45-vendor-rk35xx`;
- GCC/G++ 13.3;
- Rockchip MPP 1.3.10;
- librga API/runtime 1.10.x;
- Rockchip DRM/Media Controller/V4L2;
- RKNN runtime 2.3.2 through the DRM/platform RKNPU driver.

H.264/H.265/JPEG encode+decode through RKMedia, RGA RGB/NV12, DRM open/topology, and RKNN model load/query were executed successfully on that system. See [KERNEL_COMPATIBILITY.md](KERNEL_COMPATIBILITY.md) for scope and limitations.

## Install

```bash
cmake --install build --prefix /usr/local
```

This installs the library, public headers, and `pkg-config` metadata.

## License

The upstream project is Rockchip RKMedia/EasyMedia. Existing source-file licenses are preserved. Review the licenses of linked vendor SDKs and third-party libraries separately when distributing binaries.
