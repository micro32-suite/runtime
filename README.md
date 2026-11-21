# Micro32 Suite · runtime

The C side of [BasicPlus](https://github.com/micro32-suite/BasicPlus):
**bpgenvm-c**, the C99 virtual machine, and the firmware around it for eleven
boards — RP2350, ESP32 and STM32.

> 🇪🇸 [Versión en español](README.es.md)

This repository is part of **[Micro32 Suite](https://github.com/micro32-suite)**,
together with [BasicPlus](https://github.com/micro32-suite/BasicPlus) — the
standard library, the examples, the documentation and the tests — and
[toolchain](https://github.com/micro32-suite/toolchain) — the compiler, the IDE
and the Java VM. BasicPlus brings it in as a submodule, in `bpgenvm-c/`, and
that is where it is built: the programs it runs and its tests use BasicPlus's
standard library and packs.

**To use BasicPlus you don't need to build anything:** the nine firmware
images, ready to flash, come in the Windows download of the [latest
release](https://github.com/micro32-suite/BasicPlus/releases/latest), and
[Installing the firmware](https://github.com/micro32-suite/BasicPlus/blob/main/docs/en/INSTALAR_FIRMWARE.md)
says what goes on each board.

## What's inside

The same VM runs on the PC and on the boards. On the boards, the firmware
around it runs on FreeRTOS: the file system (littlefs on the flash, FAT on the
SD card), the wire protocol the IDE talks over the cable or the network, the
packs, WiFi and Bluetooth on the ESP32s with PSRAM, and the screen's panel
driver (LVGL itself comes in a pack).

| Folder | What it is |
|---|---|
| `src/`, `include/` | The VM: loader, interpreter, heap and GC, threads, builtins, file systems, packs, the wire protocol |
| `test/` | The command-line VM for the PC (`main.c`) and the tests in C |
| `pico/` | RP2350: Raspberry Pi Pico 2 and Adafruit Metro RP2350 (pico-sdk) |
| `esp32/`, `esp32c3/`, `esp32c5/`, `esp32c6/`, `esp32p4/` | ESP32-S3, C3, C5, C6 and P4 (ESP-IDF) |
| `stm32/` | STM32U5: Nucleo-U575ZI-Q and Discovery U5G9J-DK2 (STM32CubeIDE) |
| `tools/` | The simulated micro (`bpvm_sim.c`), the wire clients and the measuring tools |
| `third_party/` | littlefs and FatFs, in the tree; LVGL and SDL2, downloaded ([its README](third_party/README.md) says how) |

And a few more: `bpstr/` (the string library, with its own tests), `aot/` (the
linker script of the native code), `samples/` (the C side's test programs),
`scripts/` and `win/`.

## Build (PC)

Requirements: GCC (MinGW on Windows) and `make`. From the root of BasicPlus,
cloned with its submodules:

```sh
git clone --recursive https://github.com/micro32-suite/BasicPlus.git
cd BasicPlus
make -C bpgenvm-c          # bpgenvm-c/build/bpgenvm-c: the C VM for the PC
make -C bpgenvm-c sim      # bpgenvm-c/build/bpvm-sim.exe: the simulated micro the IDE talks to
```

To run a program — compiled by the [toolchain](https://github.com/micro32-suite/toolchain);
`--libdir` says where the standard library is:

```sh
java -jar toolchain/lexer-java/target/basicplus-frontend.jar samples/blink.bp \
     --compile samples --backend=mivm
bpgenvm-c/build/bpgenvm-c --libdir=bpstdlib samples/Blink.mod
```

With `LVGL=1` (`make -C bpgenvm-c LVGL=1`), the graphical interface opens in a
window, and `--screen=WxH` imitates a board's panel. That is on Windows, with
LVGL and SDL2 downloaded into `third_party/`.

## Build (firmware)

Each family, with its own toolchain: pico-sdk and ninja for the RP2350, ESP-IDF
for the ESP32s, STM32CubeIDE for the STM32s. The detail, in the READMEs of
[`pico/`](pico/README.md), [`esp32/`](esp32/README.md) and
[`stm32/`](stm32/README.md), and in the `sdkconfig.defaults` of the other
ESP32s; flashing, in [Installing the
firmware](https://github.com/micro32-suite/BasicPlus/blob/main/docs/en/INSTALAR_FIRMWARE.md).

## The rule it lives by

The same `.mod` runs on this VM and on the Java VM of
[toolchain](https://github.com/micro32-suite/toolchain), and **a program's
output must be byte-identical on both**. Every feature is done first in Java,
then here — with its output compared byte for byte against Java's — and only
then does it go to the boards. More in [BasicPlus from the
inside](https://micro32-suite.github.io/BasicPlus/bp-desde-dentro.html)
*(Spanish)*.

## License

[MIT](LICENSE). The third-party code in `third_party/` keeps its own license,
next to it.
