# Micro32 Suite · runtime

Lo de C de [BasicPlus](https://github.com/micro32-suite/BasicPlus):
**bpgenvm-c**, la máquina virtual en C99, y el firmware que la rodea en once
placas —RP2350, ESP32 y STM32—.

> 🇬🇧 [English version](README.md)

Este repositorio es parte de **[Micro32 Suite](https://github.com/micro32-suite)**,
junto a [BasicPlus](https://github.com/micro32-suite/BasicPlus) —la biblioteca
estándar, los ejemplos, la documentación y las pruebas— y
[toolchain](https://github.com/micro32-suite/toolchain) —el compilador, el IDE y
la VM Java—. BasicPlus lo trae como submódulo, en `bpgenvm-c/`, y es allí donde
se compila: los programas que ejecuta y sus pruebas usan la biblioteca estándar
y los packs de BasicPlus.

**Para usar BasicPlus no hace falta compilar nada:** las nueve imágenes de
firmware, listas para grabar, vienen en la descarga para Windows de la [última
versión](https://github.com/micro32-suite/BasicPlus/releases/latest), e
[Instalar el firmware](https://github.com/micro32-suite/BasicPlus/blob/main/docs/INSTALAR_FIRMWARE.md)
dice qué va en cada placa.

## Qué hay dentro

La misma VM corre en el PC y en las placas. En las placas, el firmware que la
rodea corre sobre FreeRTOS: el sistema de ficheros (littlefs en la flash, FAT en
la tarjeta SD), el protocolo wire con el que habla el IDE por el cable o por la
red, los packs, la WiFi y el Bluetooth en las ESP32 con PSRAM, y el driver del
panel de la pantalla (LVGL va en un pack).

| Carpeta | Qué es |
|---|---|
| `src/`, `include/` | La VM: cargador, intérprete, heap y GC, hilos, builtins, sistemas de ficheros, packs, el protocolo wire |
| `test/` | La VM de línea de comandos del PC (`main.c`) y las pruebas en C |
| `pico/` | RP2350: Raspberry Pi Pico 2 y Adafruit Metro RP2350 (pico-sdk) |
| `esp32/`, `esp32c3/`, `esp32c5/`, `esp32c6/`, `esp32p4/` | ESP32-S3, C3, C5, C6 y P4 (ESP-IDF) |
| `stm32/` | STM32U5: Nucleo-U575ZI-Q y Discovery U5G9J-DK2 (STM32CubeIDE) |
| `tools/` | El micro simulado (`bpvm_sim.c`), los clientes del wire y las herramientas de medida |
| `third_party/` | littlefs y FatFs, en el árbol; LVGL y SDL2, descargadas ([su README](third_party/README.md) dice cómo) |

Y algunas más: `bpstr/` (la biblioteca de cadenas, con sus pruebas), `aot/` (el
script de enlace del código nativo), `samples/` (los programas de prueba de lo
de C), `scripts/` y `win/`.

## Compilar (PC)

Requisitos: GCC (MinGW en Windows) y `make`. Desde la raíz de BasicPlus, clonado
con sus submódulos:

```sh
git clone --recursive https://github.com/micro32-suite/BasicPlus.git
cd BasicPlus
make -C bpgenvm-c          # bpgenvm-c/build/bpgenvm-c: la VM C del PC
make -C bpgenvm-c sim      # bpgenvm-c/build/bpvm-sim.exe: el micro simulado con el que habla el IDE
```

Para ejecutar un programa —compilado con el
[toolchain](https://github.com/micro32-suite/toolchain); `--libdir` dice dónde
está la biblioteca estándar—:

```sh
java -jar toolchain/lexer-java/target/basicplus-frontend.jar samples/blink.bp \
     --compile samples --backend=mivm
bpgenvm-c/build/bpgenvm-c --libdir=bpstdlib samples/Blink.mod
```

Con `LVGL=1` (`make -C bpgenvm-c LVGL=1`), la interfaz gráfica se abre en una
ventana, y `--screen=WxH` imita el panel de una placa. Eso, en Windows, con LVGL
y SDL2 descargadas en `third_party/`.

## Compilar (firmware)

Cada familia, con su toolchain: pico-sdk y ninja para la RP2350, ESP-IDF para
las ESP32, STM32CubeIDE para las STM32. El detalle, en los README de
[`pico/`](pico/README.md), [`esp32/`](esp32/README.md) y
[`stm32/`](stm32/README.md), y en los `sdkconfig.defaults` de las otras ESP32;
cómo se graban, en [Instalar el
firmware](https://github.com/micro32-suite/BasicPlus/blob/main/docs/INSTALAR_FIRMWARE.md).

## La regla con la que vive

El mismo `.mod` corre en esta VM y en la VM Java del
[toolchain](https://github.com/micro32-suite/toolchain), y **la salida de un
programa debe ser byte a byte la misma en las dos**. Cada novedad se hace
primero en Java, después aquí —con su salida comparada byte a byte con la de
Java—, y sólo entonces pasa a las placas. Más en [BasicPlus desde
dentro](https://micro32-suite.github.io/BasicPlus/bp-desde-dentro.html).

## Licencia

[MIT](LICENSE). El código de terceros de `third_party/` conserva su licencia,
a su lado.
