# RK3588 / Orange Pi 5 kernel compatibility

This document records the kernel/userspace interfaces that were actually validated for this fork. It deliberately distinguishes tested RKMedia paths from external prerequisites that were unavailable on the validation system.

## Validated target

- Orange Pi 5 / RK3588
- Linux `6.1.119-rt45-vendor-rk35xx`
- Armbian 26.5.1 / Ubuntu 24.04
- GCC/G++ 13.3
- Rockchip MPP userspace 1.3.10
- librga API/runtime 1.10.x
- RKNN runtime 2.3.2

The target kernel exposes `/dev/mpp_service`, `/dev/rga`, Rockchip DRM, media/video nodes, RKISP/RKCIF topology and RKNPU through the DRM/platform driver model.

## MPP codec path

The RKMedia MPP integration was built with `-Werror`, LTO and RK3588 `-mcpu` tuning, then executed against the target kernel/userspace stack.

Validated hardware paths:

- H.264 encode and decode;
- H.265 encode and decode;
- JPEG encode and decode;
- no new MPP kernel errors during the test run.

Compatibility work includes current MPP header/API handling, bounded decoder waits, correct EOS/frame handling, packet-position handling, and DMA-BUF CPU synchronization around CPU access.

## RGA / IM2D

Both RGB and NV12 hardware operations passed through librga on `/dev/rga`. The modern path imports external buffers to RGA handles before wrapping them; legacy RockchipRga compatibility remains available. RK3588-valid 128x64 RGB geometry is used for the hardware smoke path, and production IM2D requests are checked with `imcheck()` before submission.

No new RGA no-core/job-assignment/submit errors were observed during the validated run.

## DRM, V4L2 and camera topology

Rockchip DRM opens successfully and enumerates connectors. Linux Media Controller topology is enumerated using the standard kernel UAPI. The RKISP/RKCIF discovery code no longer depends on the private RkAiq mediactl implementation.

A physical sensor stream was not available on the validation system, so **actual sensor capture is not claimed as end-to-end validated**. Device discovery/topology and the camera UAPI compilation path are validated.

## RKNN / RKNPU

The target RKNPU driver is exposed through DRM/platform sysfs rather than a legacy `/dev/rknpu` node. RKMedia-used Toolkit2 runtime symbols are present in `librknnrt`, and a real `.rknn` model successfully initialized and returned input/output query information.

The runtime was present, but the Toolkit2 development header `rknn_api.h` was not installed on the target. Therefore a full from-source RKNN Toolkit2 development build remains an external prerequisite, not a kernel incompatibility.

## External coverage limits

The following paths could not be fully built/executed because their external development SDKs/packages or physical device were absent:

- Ogg/Vorbis development package on the target full-profile environment;
- Live555 development libraries;
- RKAP ANR/AEC vendor SDKs;
- RockFace and RockX vendor SDKs;
- movement/occlusion vendor SDKs;
- complete RkAiq development SDK;
- rkuvc SDK/library;
- RKNN Toolkit2 development header;
- physical camera sensor capture.

The default build intentionally does not silently disable these features: missing prerequisites stop the full-profile configuration/build. Consequently, compatibility is confirmed for the exercised kernel interfaces above, while the unavailable external paths remain explicitly unclaimed rather than being inferred.
