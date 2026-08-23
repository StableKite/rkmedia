[English version](README.en.md)

# RKMedia — StableKite fork

Форк Rockchip RKMedia/EasyMedia с актуализацией под современные userspace/kernel API Rockchip и приоритетной проверкой на RK3588 / Orange Pi 5.

## Сборка по умолчанию

```bash
cmake -S . -B build -G Ninja
cmake --build build -j"$(nproc)"
```

Контракт default build:

- `Release` (`-O3`, `NDEBUG`);
- `WARNINGS_AS_ERRORS=ON`: GCC/Clang собираются с `-Wall -Wextra -Wshadow -Werror`;
- `BUILD_SHARED_LIBS=OFF`: основной артефакт — статический `libeasymedia.a`;
- `RKMEDIA_ENABLE_LTO=ON`: LTO/IPO включается, если toolchain его поддерживает;
- `-ffast-math` включён для GCC/Clang;
- `RKMEDIA_TARGET_SOC=AUTO`: target-specific настройка определяется консервативно. При native-сборке на RK3588/RK3588S (включая Orange Pi 5) по Device Tree/CPU info добавляется `-mcpu=cortex-a76.cortex-a55`; на обычной x86 или generic AArch64 машине такой флаг не добавляется;
- cross-build в режиме `AUTO` **не угадывает SoC** только по `CMAKE_SYSTEM_PROCESSOR=aarch64`. Для кросс-сборки именно под RK3588 укажите `-DRKMEDIA_TARGET_SOC=RK3588`; для заведомо универсального AArch64 target используйте `-DRKMEDIA_TARGET_SOC=GENERIC`;
- `-march=native` **никогда не включается по умолчанию**. При сборке непосредственно на конечной машине его можно дополнительно включить явно: `-DRKMEDIA_NATIVE_OPTIMIZATION=ON`;
- `RKMEDIA_FULL_BUILD=ON`: все возможности библиотеки включены по умолчанию. Отсутствующая внешняя зависимость завершает configure/build ошибкой, а не приводит к тихому урезанию библиотеки.

Пример кросс-сборки специально под RK3588:

```bash
cmake -S . -B build -G Ninja -DRKMEDIA_TARGET_SOC=RK3588
```

Пример принудительно универсального target без RK3588-specific флага:

```bash
cmake -S . -B build -G Ninja -DRKMEDIA_TARGET_SOC=GENERIC
```

Для диагностической минимальной сборки без vendor SDK:

```bash
cmake -S . -B build-core -G Ninja -DRKMEDIA_FULL_BUILD=OFF
cmake --build build-core -j"$(nproc)"
```

Это не production-default, а режим для локального анализа/CI.

## Возможности полного профиля

По умолчанию включаются MPP encode/decode/OSD, RGA, V4L2 capture/output, DRM display, ALSA, FFmpeg, Ogg/Vorbis, Live555, UVC, RkAiq, RKNN, RockFace, RockX, RKAP AEC/ANR, motion/occlusion detection и guard flow вместе с базовыми Flow/Stream/Filter/Encoder/Decoder/Muxer/Demuxer.

Vendor-модули требуют соответствующие SDK/development headers. Для RKNN на современных RK3588 сначала используется Toolkit2 (`rknn_api.h` + `librknnrt`), legacy API оставлен как fallback для старых окружений.

## Статическая линковка

RKMedia регистрирует фабрики через статические инициализаторы. Для статической установки `libeasymedia.pc` использует `--whole-archive/--no-whole-archive`, чтобы linker не удалял registrar objects. Сами реестры используют function-local statics и не зависят от межмодульного порядка глобальной инициализации.

## Совместимость RK3588

Проверенная конфигурация Orange Pi 5:

- Linux `6.1.119-rt45-vendor-rk35xx`;
- GCC/G++ 13.3;
- Rockchip MPP 1.3.10;
- librga API/runtime 1.10.x;
- Rockchip DRM/Media Controller/V4L2;
- RKNN runtime 2.3.2 через DRM/platform RKNPU.

На этой системе реально проверены H.264/H.265/JPEG encode+decode через RKMedia, RGA RGB/NV12, DRM open/topology и RKNN model load/query. Подробности и границы проверки — в [KERNEL_COMPATIBILITY.md](KERNEL_COMPATIBILITY.md).

## Установка

```bash
cmake --install build --prefix /usr/local
```

Устанавливаются библиотека, публичные заголовки и `pkg-config` metadata.

## Лицензия

Исходный проект — Rockchip RKMedia/EasyMedia. Лицензии исходных файлов сохранены; лицензии подключаемых vendor SDK и сторонних библиотек проверяются отдельно при распространении бинарных сборок.
