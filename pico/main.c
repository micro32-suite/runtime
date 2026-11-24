/*
 * main.c — firmware bpgenvm-c para Pico 2 (RP2350) sobre FreeRTOS.
 *
 * Versión FP1-fix (baseline funcional): ejecuta Hello.mod embebido en
 * bucle, imprimiendo el output por USB CDC. Sirve como punto de
 * partida estable para iterar FP2 (FS + REPL) por capas.
 */

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <malloc.h>   /* V7/H7: mallinfo, para la línea `mem:` */

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"   /* V7/H12, etapa 3.1: el MPU en los dos núcleos (mpu_aplicar) */

#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "hardware/gpio.h"
#include "hardware/watchdog.h"   /* paso 4 cierre — watchdog_caused_reboot (resetCause) */
#include "flash_lock.h"          /* V7/H12, etapa 3.1: las dos víctimas del candado de la flash */
#include "nucleos.h"             /* V7/H12, etapa 3.1: las marcas del arranque y `vm.cores=1` */

#include "bpvm.h"
#include "bpvm_alloc.h"      /* V7/H12, 2b: la pila del 2º run, de malloc con la VM en la PSRAM */
#include "bpvm_internal.h"   /* #440: el MPU necesita bpvm_module_t */
#include "pico_mods.h"      /* V6/U4: la tabla GENERADA de la stdlib embebida (sólo datos) */
#include "fs.h"
#include "bpvm_fs.h"
#include "crc32.h"    /* #422: comparar lo desplegado con lo embebido */     /* H11: stat + lectura por trozos (el .mod no pasa entero por RAM) */
#include "board_desc.h"
#include "psram.h"
#include "neopixel.h"
#include "bpvm_neopixel.h"
#include "repl_v1.h"   /* wire v1: despachador + bucle (#305) + autorun (#256) */
#include "log.h"
#include "pack_pico.h"
#include "board_mgr_pico.h"   /* H9: board_boot_status (estado real del boot) */
#include "bpvm_bmgr_wire.h"   /* V7/H10, el board_mgr común: la vista del ENV (bpvm_bmgr_vista) */
#include "flash_layout.h"     /* H9: BP_ENV_*, BP_PART_BASE (layout 3 zonas) */
#include "bpvm_env.h"         /* H9: env de la zona 2 (bloque A/B) */
#include "bpvm_bus.h"         /* V7/H6.c G4.a1: los buses del ENV */
#include "bpvm_part.h"        /* H9: particiones derivadas del env */
#include "bpvm_boot.h"        /* H9: máquina de estados del arranque */
#include "bpvm_boot2.h"       /* V7/H7 (Boot 2, fase 4): el arranque común, con los ganchos de aquí */
#include "bpvm_sqlmem.h"
#include "bpvm_mem.h"
#include "bpvm_mods.h"      /* #466: la regla del /lib de la imagen, común */        /* V6/U6: el planificador comun de memoria */      /* V5/H: regla del bloque de memoria de la BD */
#include "bpvm_sd_blk.h"      /* V5/H6 → V7/H3 SD.3: la línea `sd` del ENV (SPI), al registro */
#include "bpvm_sd_placa.h"    /* V7/H3 SD.3: el registro común de la SD, que la monta */
#include "bpvm_bios.h"        /* V5/I: tabla prestada al pack nativo */
/* pico/bios_pico.c — la tabla de ESTA placa, ya verificada (NULL si tiene
 * huecos; el motivo lo deja él mismo en el log). */
const bpvm_bios_t* bios_pico_get(void);
const bpvm_ancla_t* bios_pico_ancla(void);

/* Cuánto barrer buscando el ancla. El firmware (texto+rodata) cabe de sobra en
 * 1 MB; barrer más sería tiempo de arranque tirado. Si algún día la imagen
 * creciera por encima, el propio arranque lo diría: "ancla: NO SE ENCUENTRA". */
#define ANCLA_BARRIDO_BYTES  (1u * 1024u * 1024u)
/* V8 #729 (29-oct) — y DESDE DÓNDE: el principio de ESTE firmware (`.flash_begin`, bp_memmap.ld), no el de la flash.
 * Desde el 22-oct el .uf2 de la RP2350 lleva dos (P en 0x10000000, M en 0x10100000, cada una de 1 MB): barriendo desde
 * XIP_BASE, la M de la Metro encontraba antes el ancla de P y daba «DUPLICADA», una falsa alarma. */
extern char __flash_binary_start[];
#include "hardware/flash.h"   /* FLASH_SECTOR_SIZE */
#include "bpvm_gpio.h"
#include "bpvm_i2c.h"
#include "bpvm_spi.h"
#include "bpvm_uart.h"
#include "bpvm_pulse.h"
#include "bpvm_pwm.h"
#include "bpvm_machine.h"
#include "hardware/i2c.h"
#include "hardware/spi.h"
#include "hardware/uart.h"
#include "hardware/irq.h"   /* V6/#473: IRQ de RX para el anillo de la fachada */
#include "hardware/pwm.h"
#include "hardware/adc.h"
#include "pico/unique_id.h"
#include "pico/time.h"

/* Buffer de la VM en SRAM interna. 128 KB sobra para Hello.bp y deja sitio
 * para varios módulos. */
/* H11 — AQUI ESTABA VM_BUFFER_SIZE (128 KB fijos). Se ha quedado sin
 * usuarios: la region ya no es un tamaño elegido a dedo sino TODO lo que
 * queda libre. Un numero que ya no manda sobre nada, fuera. */

/* H11 — NO es un array estático, es una REGIÓN DE LA COLA DE LA RAM.
 *
 * Antes eran 128 KB de `.bss` reservados a piñón. Pero la decisión de dónde
 * vive el heap de la VM es de RUNTIME (PSRAM si la hay) y la imagen es ÚNICA
 * para Pico y Metro ⇒ en la Metro esos 128 KB se quedaban DORMIDOS: reservados
 * en SRAM interna y sin que nadie los tocara nunca, porque el heap se iba a la
 * ventana PSRAM.
 *
 * Ahora el sitio se toma del final de la RAM (`__HeapLimit`), que el linker ya
 * deja libre: tras `.bss` sólo hay el placeholder de `.heap` y las pilas del
 * CPU viven en los bancos scratch, aparte. `malloc` crece desde `end` hacia
 * arriba y nosotros ocupamos el techo, así que crecen el uno hacia el otro con
 * todo el hueco de por medio — y `vm_sram_region()` comprueba que no se toquen.
 *
 * En la Metro no se reserva NADA: si hay PSRAM la región ni se mira, y esa RAM
 * queda entera para malloc. */
extern char end;                 /* fin de .bss — desde aquí crece sbrk/malloc */
extern char __HeapLimit;         /* tope de la RAM principal */

/* Margen que se le deja a malloc por debajo del buffer de la VM. El loader
 * pide calloc/strdup por cada import de cada módulo; con 32 KB va sobrado. */
#define VM_SRAM_MALLOC_MARGIN  (64 * 1024)

/* Piso: por debajo de esto la VM no da para nada útil y hay que DECIRLO. */
#define VM_SRAM_MIN            (64 * 1024)

/* Eduardo, 28-jul: "en la Pico quedaba RAM sin usar, ¿la podemos usar toda?".
 * Se usaban 128 KB FIJOS de ~520 y quedaban ~255 KB de SRAM sin dueño, porque el
 * único cliente serio de malloc es el loader (calloc/strdup por import).
 * Ahora la VM se queda con TODO lo que hay entre el final de .bss y el techo,
 * menos la reserva de malloc. Sin número mágico: si mañana crece el .bss, la VM
 * recibe menos AUTOMÁTICAMENTE en vez de pisarle la memoria a nadie. */
/* V6/U6.8 — LO QUE LA PICO OFRECE, enumerado en marcha.
 *
 * Aquí estaba `vm_sram_region()`, que decidía ella sola cuánto y desde dónde. Ahora
 * la familia solo dice QUÉ HAY y el planificador común (src/bpvm_mem.c) decide —
 * la misma regla que en las otras cuatro placas. Y por eso el `if (psram)` que
 * había en el arranque desaparece: con PSRAM el enumerador devuelve DOS regiones y
 * sin ella UNA; la misma imagen sirve para las dos placas sin ramas.
 *
 * SRAM: de `end` (fin de .bss, desde donde crece malloc) hasta la RAM del pack
 * (V5/I: encima vive el .data del pack y la VM tiene que pararse debajo). El
 * MARGEN de malloc NO se resta aquí: es la constante que se le pasa al plan, y el
 * plan deja el hueco al principio de la región, que es donde sbrk crece. El
 * `align8` va sobre `end` para que base_vm = align8(end)+margen sea EXACTAMENTE
 * lo que `vm_sram_region` daba antes (test_mem: 365896 B = los 357 KB del log).
 *
 * PSRAM: la ventana entera, EXCLUSIVA de la VM. La reserva de SQLite va delante y
 * la aparta el plan (bpvm_sqlmem sigue decidiendo si se puede). */
/* #466 / U4 — lo propio de esta familia para el instalador común: el put y el log. */
static int  pico_mods_put(const char* p, const uint8_t* d, uint32_t n) {
    return fs_put(p, d, n) == FS_OK ? 0 : -1;
}
static void pico_mods_log(const char* l) { log_printf("%s", l); }
/* V7/H6 (#468) — la instalación entera, registrada para volver a correrla cuando
 * cambia la zona de packs (el wire común: grabar, borrar o formatear un pack). */
static void pico_mods_install(void) {
    bpvm_mods_set_resync(pico_mods_install);
    (void) bpvm_mods_instalar_tabla(pico_mods, pico_mods_n, pico_mods_put, pico_mods_log);
}

/* V7/H7 (Boot 2, fase 3) — LA COLA de la SRAM para los motores nativos, cuando no hay PSRAM:
 * los 8 KB de siempre (PACK_RAM_BYTES) si el ENV no pide otra cosa, y `packRam=` la cambia
 * (Eduardo, 30-sep: la Pico también entiende `packRam=`). Crece HACIA ABAJO desde el techo,
 * que no se mueve: un motor sellado contra la de 8 KB sigue dentro de una mayor. La decide el
 * arranque ANTES de enumerar, porque la región de la VM se para en su base. */
static uint32_t s_cola_bytes = PACK_RAM_BYTES;
static uintptr_t cola_base(void) {
    return ((uintptr_t) PACK_SRAM_TECHO - s_cola_bytes) & ~(uintptr_t) 7u;
}

static int pico_mem_regiones(bpvm_mem_region_t* out, int max) {
    int n = 0;
    if (n < max) {
        uintptr_t top  = cola_base();
        uintptr_t base = ((uintptr_t) &end + 7u) & ~(uintptr_t) 7u;
        out[n].base = (unsigned char*) base;
        out[n].bytes = (top > base) ? (size_t)(top - base) : 0u;
        out[n].libre = out[n].bytes;          /* un solo bloque: lo contiguo ES el total */
        out[n].exclusiva = 0;
        out[n].margen = VM_SRAM_MALLOC_MARGIN;   /* lo que se le deja a malloc, pegado a `end` */
        out[n].nombre = "SRAM interna";
        n++;
    }
    if (n < max && board_desc()->psram_present && board_desc()->psram_bytes >= (1u << 20)) {
        out[n].base = (unsigned char*) (uintptr_t) PSRAM_XIP_BASE;
        out[n].bytes = out[n].libre = (size_t) board_desc()->psram_bytes;
        out[n].exclusiva = 1;
        out[n].margen = 0;                       /* en la PSRAM la VM no comparte con nadie */
        out[n].nombre = "PSRAM";
        n++;
    }
    return n;
}

uint8_t* s_vm_buffer      = NULL;   /* se fija en boot (vm_sram_region o PSRAM) */
uint32_t s_vm_buffer_size = 0;
uint8_t* g_run2_pila      = NULL;   /* V7/H12, 2b: la pila del 2º run, del techo del bloque (repl_v1.h) */
/* #691 (12-oct) — por qué no hay VM, si el plan no la dio (vacío si la hay): el motivo de layer_app. */
static char s_vm_motivo[BPVM_BOOT_REASON_MAX] = "";

/* V5/H — bloque de la BD: se reserva en el arranque desde el ENV (`SQLite=<MB>`)
 * y NO se toca nunca más (criterio de Eduardo). Sale del principio de la ventana
 * PSRAM, ANTES de que el buffer de la VM se quede con el resto, para que su
 * dirección sea DETERMINISTA y no dependa de cuánta PSRAM lleve la placa: el
 * pack se pre-enlaza contra ella en el PC. 0/NULL = no hay BD. */
uint8_t* s_sqlite_base    = NULL;
uint32_t s_sqlite_size     = 0;

/* Decision de V5/H: el AVISO vive en el INFO (criterio de Eduardo, 7-ago:
 * "es algo que el usuario puede consultar facilmente, y arreglar con
 * facilidad"). El INFO es de CONSULTA y refleja el estado ACTUAL — un aviso al
 * escribir la clave solo aparece en ese instante y luego se pierde. Para que el
 * aviso no MIENTA hace falta el MOTIVO, no solo el resultado: con SQLite=1 los
 * bytes son 0 igual que si la clave no estuviera, y son cosas distintas. */
int      s_sqlite_res      = 0;      /* bpvm_sqlite_res_t                     */
long     s_sqlite_asked_mb = 0;      /* lo que pedia el ENV (para citarlo)    */
/* V7/H8 #602 — el bloque de los MOTORES (no sólo el de la BD) para el INFO común: el motivo de la regla común,
 * la clave que lo pidió y lo que pedía (en su unidad). Sin clave, la cola de 8 KB de siempre. */
int         s_pack_ram_res    = 0;   /* bpvm_sqlite_res_t                     */
const char* s_pack_ram_clave  = NULL;
long        s_pack_ram_pedido = 0;

/* --- LED on-board (GP25 en Pico 2 igual que Pico 1) -------------- */
#ifndef PICO_DEFAULT_LED_PIN
#define PICO_DEFAULT_LED_PIN 25
#endif

static void led_init(void) {
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
    gpio_put(PICO_DEFAULT_LED_PIN, 0);
}

static void led_set(int on) { gpio_put(PICO_DEFAULT_LED_PIN, on ? 1 : 0); }

/* V9 H3 (#882) — EL COLECTOR ABIERTO, EMULADO: el pad del RP2350 no lo tiene. El pestillo, siempre a 0: de SALIDA baja
 * la línea; de ENTRADA la suelta (el alto lo pone la resistencia), y se lee igual de las dos maneras. Los pines que
 * están así, uno por bit (los 48 de la B); lo cambian init y soltar, bajo el cerrojo de la HAL, y lo lee write. */
static volatile uint64_t s_pin_od;
#define OD_BIT(pin) ((unsigned) (pin) < 64u ? 1ull << (pin) : 0ull)   /* un número de pin imposible, ninguno */

/* V7 #667 (8-oct) — UN PIN QUE UN PROGRAMA SUELTA, A COMO ESTABA (Eduardo: «los pines por defecto deben ser input o
 * nada. Si están como output se debería revertir»). El de un programa, a «nada» —la función NULL, como al cerrar un
 * bus, con el pull-down del reset—; el de la PLACA, a lo que la placa tenía: la tira de la Metro vuelve a la PIO y el
 * LED de la Pico 2 vuelve a ser del firmware (en la Metro el 25 es la línea de la tira, no un LED). */
static void pico_pin_al_reset(int pin) {
    if (pin < 0) return;
    s_pin_od &= ~OD_BIT(pin);
    if (neopixel_es_de_placa(pin)) { neopixel_reconectar(pin); return; }
    if (pin == PICO_DEFAULT_LED_PIN && board_desc()->neopixel_pin != PICO_DEFAULT_LED_PIN) { led_init(); return; }
    gpio_set_function((uint) pin, GPIO_FUNC_NULL);
    gpio_set_pulls((uint) pin, false, true);
}

/* --- Backend GPIO del Pico SDK conectado a los builtins Gpio.* ----
 *
 * La VM C llama bpvm_gpio_init/write/read/pull; aquí redirigimos esos
 * hooks a las funciones del Pico SDK, que tocan el hardware real.
 *
 * Reglas para BP:
 *   - mode: 0 = INPUT (gpio_set_dir(pin, GPIO_IN))
 *           1 = OUTPUT (gpio_set_dir(pin, GPIO_OUT))
 *           2 = OPEN_COLLECTOR, emulado (V9 H3 #882, arriba): nace suelto y sin pull
 *   - value: 0 = LOW, !=0 = HIGH (en colector abierto, HIGH = suelta)
 *   - pull: 0 = none (disable_pulls), 1 = up, 2 = down
 */
static void pico_gpio_init_impl(int pin, int mode) {
    gpio_init((uint) pin);                               /* SIO, de entrada y con el pestillo a 0 */
    if (mode == 2) { s_pin_od |= OD_BIT(pin); gpio_disable_pulls((uint) pin); }
    else           s_pin_od &= ~OD_BIT(pin);
    gpio_set_dir((uint) pin, mode == 1 ? GPIO_OUT : GPIO_IN);
}
static void pico_gpio_pull_impl(int pin, int pull_mode) {
    switch (pull_mode) {
        case 1:  gpio_pull_up((uint) pin);    break;
        case 2:  gpio_pull_down((uint) pin);  break;
        default: gpio_disable_pulls((uint) pin); break;
    }
}
static void pico_gpio_write_impl(int pin, int value) {
    if (s_pin_od & OD_BIT(pin)) gpio_set_dir((uint) pin, value ? GPIO_IN : GPIO_OUT);
    else                        gpio_put((uint) pin, value != 0);
}
static int  pico_gpio_read_impl(int pin) {
    return gpio_get((uint) pin) ? 1 : 0;
}

static const bpvm_gpio_backend_t s_pico_gpio_backend = {
    .init  = pico_gpio_init_impl,
    .pull  = pico_gpio_pull_impl,
    .write = pico_gpio_write_impl,
    .read  = pico_gpio_read_impl,
    .soltar = pico_pin_al_reset,   /* V7 #667 */
};

/* --- Backend NeoPixel (WS2812 vía PIO, H7.4) -------------------- */
static int  pico_np_init_impl(int pin, char* err, size_t n) {
    if (neopixel_init(pin)) return 1;
    /* V7/H4 — el pin ya lo validó el común contra la tabla: aquí sólo falla si no queda máquina de estados en la
     * pio0 (una por tira; nadie más usa la PIO en esta imagen). */
    snprintf(err, n, "la PIO no tiene sitio para otra tira (como mucho 4 a la vez)");
    return 0;
}
static void pico_np_show_impl(int pin, const uint32_t* grb, int count) {
    neopixel_show(pin, grb, count);
}
/* V7 #667 — soltar la tira (la de la placa se queda) y su pin, al reset. */
static void pico_np_release_impl(int pin) {
    if (neopixel_release(pin)) pico_pin_al_reset(pin);
}
static const bpvm_neopixel_backend_t s_pico_neopixel_backend = {
    .init = pico_np_init_impl,
    .show = pico_np_show_impl,
    .release    = pico_np_release_impl,   /* V7 #667 */
    .fin_de_run = neopixel_fin_de_run,
};

/* --- Backend I2C del Pico SDK ----------------------------------- */
static i2c_inst_t* i2c_inst_for(int bus) {
    return (bus == 1) ? i2c1 : i2c0;
}
static void pico_i2c_init_impl(int bus, int sda, int scl, int baud) {
    i2c_inst_t* inst = i2c_inst_for(bus);
    i2c_init(inst, (uint) baud);
    gpio_set_function((uint) sda, GPIO_FUNC_I2C);
    gpio_set_function((uint) scl, GPIO_FUNC_I2C);
    gpio_pull_up((uint) sda);
    gpio_pull_up((uint) scl);
}
/* Timeout en vez de bloqueante puro: un dispositivo ausente o un bus
 * atascado devuelve error limpio (-1) en lugar de colgar/abortar el
 * periférico, que en el RP2350 podía tumbar el run (RuntimeError no
 * atrapable). Imprescindible para que I2c.scan() tolere direcciones
 * vacías. Holgura: 2 ms fijos + 1 ms/byte (a 100 kHz un byte son ~0,2 ms,
 * así que no hay falsos timeouts con un dispositivo real). */
static int pico_i2c_write_impl(int bus, int addr, const uint8_t* data, size_t n) {
    i2c_inst_t* inst = i2c_inst_for(bus);
    int r = i2c_write_timeout_us(inst, (uint8_t) addr, data, n, false,
                                 (uint) (2000u + 1000u * n));
    return (r < 0) ? -1 : r;
}
static int pico_i2c_read_impl(int bus, int addr, uint8_t* data, size_t n) {
    i2c_inst_t* inst = i2c_inst_for(bus);
    int r = i2c_read_timeout_us(inst, (uint8_t) addr, data, n, false,
                                (uint) (2000u + 1000u * n));
    return (r < 0) ? -1 : r;
}
/* V7/H6.c G4.a1 — abrir UNA vez y cerrar. `i2c_init` del SDK RESETEA el
 * periférico: llamado en cada init (arriba), el segundo usuario de un bus se lo
 * quitaba al primero. La regla de quién lo usa es de la HAL BP (bpvm_bus.c). */
static int s_i2c_pin[2][2] = { { -1, -1 }, { -1, -1 } };
static int pico_i2c_abrir(int bus, int sda, int scl, int baud) {
    int b = (bus == 1) ? 1 : 0;
    if (s_i2c_pin[b][0] >= 0) return 0;                  /* ya abierto: NO se resetea */
    i2c_init(i2c_inst_for(bus), (uint) (baud > 0 ? baud : 100000));
    gpio_set_function((uint) sda, GPIO_FUNC_I2C);
    gpio_set_function((uint) scl, GPIO_FUNC_I2C);
    gpio_pull_up((uint) sda);
    gpio_pull_up((uint) scl);
    s_i2c_pin[b][0] = sda; s_i2c_pin[b][1] = scl;
    return 0;
}
static void pico_i2c_cerrar(int bus) {
    int b = (bus == 1) ? 1 : 0;
    if (s_i2c_pin[b][0] < 0) return;
    i2c_deinit(i2c_inst_for(bus));
    gpio_set_function((uint) s_i2c_pin[b][0], GPIO_FUNC_NULL);
    gpio_set_function((uint) s_i2c_pin[b][1], GPIO_FUNC_NULL);
    s_i2c_pin[b][0] = s_i2c_pin[b][1] = -1;
}
/* V7/H6.c G4.a3 — LA TRANSACCIÓN: el SDK la hace con `nostop`. Cada mensaje salvo el
 * último termina SIN STOP, y el siguiente empieza con un repeated start (lo apunta el SDK
 * en `restart_on_next`); el último, con su STOP. Un NAK o un plazo aborta, y el
 * periférico pone su STOP: entonces se olvida el repeated start pendiente, para que la
 * siguiente transacción empiece con un START normal. 0, o -1. */
static int pico_i2c_transaccion(int bus, int addr, const bpvm_i2c_msg_t* m, int nm) {
    i2c_inst_t* inst = i2c_inst_for(bus);
    int i;
    for (i = 0; i < nm; i++) {
        bool nostop = (i < nm - 1);
        uint plazo = (uint) (2000u + 1000u * m[i].n);
        int r = m[i].lee ? i2c_read_timeout_us(inst, (uint8_t) addr, m[i].buf, m[i].n, nostop, plazo)
                         : i2c_write_timeout_us(inst, (uint8_t) addr, m[i].buf, m[i].n, nostop, plazo);
        if (r != (int) m[i].n) { inst->restart_on_next = false; return -1; }
    }
    return 0;
}
/* V9 #888 — el SONDEO (0 bytes): START, la dirección, su ACK y STOP. El periférico no sabe —su START y
 * su STOP van pegados a un dato: con 0 bytes el SDK ni mira el bus y devuelve 0—, así que se hace en sus
 * dos pines, en colector abierto y con él parado, a unos 60 kHz; al acabar, los pines vuelven a ser suyos
 * (como MicroPython). El turno del bus es de quien llama, y la operación siguiente lo pone en marcha (el
 * SDK lo hace en cada una). ⚠️ EL ORDEN de los pines: el reloj, el primero al irse y al volver. Al revés, el
 * periférico toma la ida por un START y la vuelta no es un STOP: da el bus por ocupado y todo lo que viene
 * detrás es -1 (visto en la Metro, con un sensor que contesta). */
static void pico_od(uint pin, int suelto) {
    gpio_set_dir(pin, suelto ? GPIO_IN : GPIO_OUT);
    busy_wait_us_32(5);
}
static int pico_od_sube(uint scl) {      /* el reloj, arriba; a quien lo sujete se le esperan 2 ms. 0 = no sube */
    int i;
    pico_od(scl, 1);
    for (i = 0; i < 400 && !gpio_get(scl); i++) busy_wait_us_32(5);
    return gpio_get(scl);
}
static int pico_i2c_sondeo(int bus, int addr) {
    int b = (bus == 1) ? 1 : 0, m, sube = 1, ack = 0;
    uint sda, scl;
    if (s_i2c_pin[b][0] < 0) return -1;
    sda = (uint) s_i2c_pin[b][0]; scl = (uint) s_i2c_pin[b][1];
    i2c_inst_for(bus)->hw->enable = 0;
    gpio_set_dir(scl, GPIO_IN); gpio_put(scl, 0); gpio_set_function(scl, GPIO_FUNC_SIO);
    gpio_set_dir(sda, GPIO_IN); gpio_put(sda, 0); gpio_set_function(sda, GPIO_FUNC_SIO);
    busy_wait_us_32(5);
    if (gpio_get(sda) && gpio_get(scl)) {                  /* en reposo; si no, no hay START que hacer */
        pico_od(sda, 0); pico_od(scl, 0);                  /* START */
        for (m = 0x80; m && sube; m >>= 1) {               /* la dirección, en escritura */
            pico_od(sda, (addr << 1) & m);
            sube = pico_od_sube(scl);
            pico_od(scl, 0);
        }
        pico_od(sda, 1);                                   /* su ACK */
        if (sube && pico_od_sube(scl)) ack = !gpio_get(sda);
        pico_od(scl, 0);
        pico_od(sda, 0);                                   /* STOP */
        pico_od_sube(scl);
        pico_od(sda, 1);
    }
    gpio_set_function(scl, GPIO_FUNC_I2C);
    gpio_set_function(sda, GPIO_FUNC_I2C);
    return ack ? 0 : -1;
}
static const bpvm_i2c_backend_t s_pico_i2c_backend = {
    .init   = pico_i2c_init_impl,
    .write  = pico_i2c_write_impl,
    .read   = pico_i2c_read_impl,
    .abrir  = pico_i2c_abrir,          /* V7/H6.c G4.a1 */
    .cerrar = pico_i2c_cerrar,
    .transaccion = pico_i2c_transaccion,   /* V7/H6.c G4.a3: repeated start */
    .sondeo = pico_i2c_sondeo,             /* V9 #888 */
};

/* --- Backend SPI del Pico SDK ----------------------------------- */
static spi_inst_t* spi_inst_for(int bus) {
    return (bus == 1) ? spi1 : spi0;
}
static void pico_spi_init_impl(int bus, int sck, int mosi, int miso, int baud, int mode) {
    spi_inst_t* inst = spi_inst_for(bus);
    spi_init(inst, (uint) baud);
    /* mode 0..3 → (CPOL, CPHA). */
    spi_cpol_t  cpol = (mode & 2) ? SPI_CPOL_1 : SPI_CPOL_0;
    spi_cpha_t  cpha = (mode & 1) ? SPI_CPHA_1 : SPI_CPHA_0;
    spi_set_format(inst, 8, cpol, cpha, SPI_MSB_FIRST);
    gpio_set_function((uint) sck,  GPIO_FUNC_SPI);
    gpio_set_function((uint) mosi, GPIO_FUNC_SPI);
    gpio_set_function((uint) miso, GPIO_FUNC_SPI);
}
static int pico_spi_write_impl(int bus, const uint8_t* data, size_t n) {
    spi_inst_t* inst = spi_inst_for(bus);
    int r = spi_write_blocking(inst, data, n);
    return (r < 0) ? -1 : r;
}
static int pico_spi_read_impl(int bus, uint8_t* data, size_t n) {
    spi_inst_t* inst = spi_inst_for(bus);
    int r = spi_read_blocking(inst, 0xFF, data, n);
    return (r < 0) ? -1 : r;
}
static int pico_spi_transfer_impl(int bus, const uint8_t* tx, uint8_t* rx, size_t n) {
    spi_inst_t* inst = spi_inst_for(bus);
    int r = spi_write_read_blocking(inst, tx, rx, n);
    return (r < 0) ? -1 : r;
}
/* V7/H6.c G4.a1 — abrir UNA vez, ajustar aparte, cerrar. `spi_init` del SDK
 * RESETEA el periférico (y `init_impl`, arriba, lo llamaba en cada apertura); la
 * velocidad y el formato se cambian SIN reset con `spi_set_baudrate` y
 * `spi_set_format`. Y un pin a -1 (el MISO de una pantalla, que no lee) no se
 * toca: `gpio_set_function(-1)` era un pin 0xFFFFFFFF. */
static int s_spi_pin[2][3] = { { -1, -1, -1 }, { -1, -1, -1 } };
static int s_spi_abierto[2];
static int pico_spi_abrir(int bus, int sck, int mosi, int miso) {
    int b = (bus == 1) ? 1 : 0;
    if (s_spi_abierto[b]) return 0;                      /* ya abierto: NO se resetea */
    spi_init(spi_inst_for(bus), 1000000u);               /* la velocidad la pone ajustar */
    if (sck  >= 0) gpio_set_function((uint) sck,  GPIO_FUNC_SPI);
    if (mosi >= 0) gpio_set_function((uint) mosi, GPIO_FUNC_SPI);
    if (miso >= 0) gpio_set_function((uint) miso, GPIO_FUNC_SPI);
    s_spi_pin[b][0] = sck; s_spi_pin[b][1] = mosi; s_spi_pin[b][2] = miso;
    s_spi_abierto[b] = 1;
    return 0;
}
static void pico_spi_ajustar(int bus, int baud, int mode) {
    spi_inst_t* inst = spi_inst_for(bus);
    spi_set_baudrate(inst, (uint) baud);
    spi_set_format(inst, 8, (mode & 2) ? SPI_CPOL_1 : SPI_CPOL_0,
                   (mode & 1) ? SPI_CPHA_1 : SPI_CPHA_0, SPI_MSB_FIRST);
}
static void pico_spi_cerrar(int bus) {
    int b = (bus == 1) ? 1 : 0, i;
    if (!s_spi_abierto[b]) return;
    spi_deinit(spi_inst_for(bus));
    for (i = 0; i < 3; i++) if (s_spi_pin[b][i] >= 0) gpio_set_function((uint) s_spi_pin[b][i], GPIO_FUNC_NULL);
    s_spi_abierto[b] = 0;
}
static const bpvm_spi_backend_t s_pico_spi_backend = {
    .init     = pico_spi_init_impl,
    .write    = pico_spi_write_impl,
    .read     = pico_spi_read_impl,
    .transfer = pico_spi_transfer_impl,
    .abrir    = pico_spi_abrir,        /* V7/H6.c G4.a1 */
    .ajustar  = pico_spi_ajustar,
    .cerrar   = pico_spi_cerrar,
};

/* --- Backend UART del Pico SDK ----------------------------------- */
static uart_inst_t* uart_inst_for(int bus) {
    return (bus == 1) ? uart1 : uart0;
}
static void pico_uart_rx_irq_on(int bus);   /* V6/#473: definida abajo, con el anillo */

static int s_uart_tx[2] = { -1, -1 }, s_uart_rx[2] = { -1, -1 };   /* V7 #667: para soltarla (la red no los sabe) */
static void pico_uart_init_impl(int bus, int tx, int rx, int baud,
                                 int data_bits, int stop_bits, int parity) {
    uart_inst_t* inst = uart_inst_for(bus);
    s_uart_tx[bus == 1] = tx;
    s_uart_rx[bus == 1] = rx;
    uart_init(inst, (uint) baud);
    /* Configurar pines TX/RX a la función UART. RP2350 deja que
     * cualquiera de varios pares sirva — el SDK lo resuelve por la
     * tabla de funciones por pin. */
    gpio_set_function((uint) tx, GPIO_FUNC_UART);
    gpio_set_function((uint) rx, GPIO_FUNC_UART);
    /* Formato del carácter. parity: 0=NONE, 1=ODD, 2=EVEN. */
    uart_parity_t p = UART_PARITY_NONE;
    if (parity == 1) p = UART_PARITY_ODD;
    else if (parity == 2) p = UART_PARITY_EVEN;
    uart_set_format(inst, data_bits, stop_bits, p);
    /* Sin flow control HW (3-wire TX/RX/GND). */
    uart_set_hw_flow(inst, false, false);
    /* FIFO ON para suavizar bursts. */
    uart_set_fifo_enabled(inst, true);
    pico_uart_rx_irq_on(bus);   /* V6/#473: y a partir de aqui, anillo de 512 B */
}
static int pico_uart_write_impl(int bus, const uint8_t* data, size_t n) {
    uart_inst_t* inst = uart_inst_for(bus);
    /* uart_write_blocking del SDK no devuelve nada — escribe todo el
     * buffer bloqueando cuando el TX FIFO se llena. */
    uart_write_blocking(inst, data, n);
    return (int) n;
}
static int pico_uart_read_impl(int bus, uint8_t* data, size_t n, int timeout_ms) {
    uart_inst_t* inst = uart_inst_for(bus);
    if (timeout_ms <= 0) {
        /* Bloqueante puro: garantiza n bytes. */
        uart_read_blocking(inst, data, n);
        return (int) n;
    }
    /* Con timeout total: leemos byte a byte usando
     * uart_is_readable_within_us, que espera hasta `us` por el
     * siguiente char. Si expira, devolvemos lo que llevemos. */
    size_t got = 0;
    uint64_t budget_us = (uint64_t) timeout_ms * 1000ULL;
    /* Repartimos el budget global entre los bytes restantes —
     * implementación simple: por cada byte esperamos hasta
     * `budget_us / (n - got)` us para que el primer carácter no
     * agote todo el timeout. */
    while (got < n) {
        uint32_t remaining = (uint32_t) (n - got);
        uint64_t per_byte_us = budget_us / (remaining > 0 ? remaining : 1);
        if (per_byte_us < 1000) per_byte_us = 1000;  /* mínimo 1ms */
        if (!uart_is_readable_within_us(inst, per_byte_us)) {
            break;
        }
        data[got++] = (uint8_t) uart_getc(inst);
        if (budget_us > per_byte_us) budget_us -= per_byte_us;
        else budget_us = 0;
        if (budget_us == 0) break;
    }
    return (int) got;
}
/* ─── V6/#473 — el goteo del anillo: IRQ de RX por bus ───────────────────────
 *
 * El RP2350 no trae driver con buffer (el SDK da uart_is_readable/uart_read y ya:
 * no hay API con anillo, a diferencia de ESP-IDF). Asi que el FIFO del PL011 —32
 * bytes— era TODO lo que habia, y un programa BP perdia lo que llegara por encima
 * de eso antes de leer. El anillo vive en la fachada comun (src/uart.c); aqui solo
 * se enciende la IRQ y se empuja byte a byte. */
static void pico_uart_isr_bus(int bus) {
    uart_inst_t* inst = uart_inst_for(bus);
    while (uart_is_readable(inst)) bpvm_uart_rx_push(bus, (uint8_t) uart_getc(inst));
}
static void pico_uart0_isr(void) { pico_uart_isr_bus(0); }
static void pico_uart1_isr(void) { pico_uart_isr_bus(1); }

static void pico_uart_rx_irq_on(int bus) {
    static int handler_puesto[2] = { 0, 0 };
    if (bus < 0 || bus > 1) return;
    uart_inst_t* inst = uart_inst_for(bus);
    int irq = (bus == 0) ? UART0_IRQ : UART1_IRQ;
    if (!handler_puesto[bus]) {
        /* Esto SI es una sola vez: irq_set_exclusive_handler paniquea si repite. */
        irq_set_exclusive_handler(irq, (bus == 0) ? pico_uart0_isr : pico_uart1_isr);
        irq_set_enabled(irq, true);
        handler_puesto[bus] = 1;
    }
    /* ⚠️ Y esto va SIEMPRE, no una sola vez. `uart_init()` —unas lineas mas
     * arriba— RESETEA el periferico, y con el se lleva la mascara de interrupcion
     * (IMSC). Guardar tambien esto detras del flag dejaba la RX muda a partir del
     * SEGUNDO Uart.init: la primera ejecucion funcionaba y las demas no. Costo un
     * diagnostico: la prueba de loopback daba 0 bytes con el cable puesto. */
    uart_set_irq_enables(inst, true, false);          /* RX si, TX no */
    bpvm_uart_rx_ring_enable(bus);
}

/* V6/#473 — ya no se pregunta al FIFO: la fachada contesta desde el anillo, que es
 * lo que promete el contrato («cuantos bytes hay»). Esto queda de ultimo recurso
 * para un bus que no consiguiera ranura, y sigue diciendo la verdad que puede. */
static int pico_uart_available_impl(int bus) {
    uart_inst_t* inst = uart_inst_for(bus);
    return uart_is_readable(inst) ? 1 : 0;
}
/* V7 #667 — soltarla: sin interrupción de RX, el periférico apagado y sus pines al reset. */
static void pico_uart_release_impl(int bus, int tx, int rx) {
    int b = (bus == 1);
    uart_inst_t* inst = uart_inst_for(bus);
    uart_set_irq_enables(inst, false, false);
    uart_deinit(inst);
    pico_pin_al_reset(tx >= 0 ? tx : s_uart_tx[b]);
    pico_pin_al_reset(rx >= 0 ? rx : s_uart_rx[b]);
    s_uart_tx[b] = s_uart_rx[b] = -1;
}
static const bpvm_uart_backend_t s_pico_uart_backend = {
    .init      = pico_uart_init_impl,
    .release   = pico_uart_release_impl,   /* V7 #667 */
    .write     = pico_uart_write_impl,
    .read      = pico_uart_read_impl,
    .available = pico_uart_available_impl,
};

/* --- Backend Pulse counter del Pico SDK -------------------------
 *
 * Usa los slices PWM en modo input-gate edge counting: el contador
 * del slice avanza con flancos del pin B en lugar de con el reloj
 * del sistema. Hardware puro, sin coste de CPU. El counterId que
 * devolvemos al BP es el slice number (0..11) — así start/stop/
 * value/reset operan sobre el slice directamente.
 *
 * Constraint del HW: el pin debe ser canal B de algún slice. En el
 * RP2350 los canales B están en GPIOs impares (GP1, GP3, GP5, GP7,
 * GP9, GP11, GP13, GP15, GP17, GP19, GP21, GP23, GP25, GP27, GP29).
 * Si el pin no lo es, init devuelve -1 y la clase Counter lanza
 * RuntimeError.
 *
 * Limitación conocida: el SDK del Pico expone PWM_DIV_B_RISING y
 * PWM_DIV_B_FALLING pero NO un modo "ambos flancos". Si el usuario
 * pide BOTH, fallback a RISING (mejor que rechazar). Para BOTH
 * real haría falta un programa PIO de 4 instrucciones — se añade
 * cuando haya caso de uso. */
static enum pwm_clkdiv_mode pico_pulse_edge_to_mode(int edgeKind) {
    switch (edgeKind) {
        case 1:  return PWM_DIV_B_FALLING;
        case 0:
        case 2:  /* BOTH no soportado por HW; fallback */
        default: return PWM_DIV_B_RISING;
    }
}

/* V7 #667 — QUIÉN USA CADA PIN DE UN SLICE: 1, un PWM; 2, un contador. Un slice lo comparten sus dos canales (y los
 * pines ±16): soltar el de un pin no puede parar el del otro. El slice se para cuando ya no lo usa ninguno. Tantos
 * pines como el SDK de esta imagen —48: es la misma para la Pico 2 (RP2350A, 30) y la Metro (RP2350B)—. */
#define PICO_SLICE_PINES ((int) NUM_BANK0_GPIOS)
static uint8_t s_slice_uso[PICO_SLICE_PINES];

static int pico_slice_en_uso(uint slice) {
    for (int p = 0; p < PICO_SLICE_PINES; p++) if (s_slice_uso[p] && pwm_gpio_to_slice_num((uint) p) == slice) return 1;
    return 0;
}

/* Suelta el pin de un PWM o de un contador: el pin al reset y, si el slice se queda sin nadie, parado. */
static void pico_slice_soltar(int pin) {
    if (pin < 0 || pin >= PICO_SLICE_PINES || !s_slice_uso[pin]) return;
    s_slice_uso[pin] = 0;
    pico_pin_al_reset(pin);
    uint slice = pwm_gpio_to_slice_num((uint) pin);
    if (!pico_slice_en_uso(slice)) {
        pwm_set_enabled(slice, false);
        pwm_set_counter(slice, 0);
    }
}

static int pico_slice_fin_de_run(int uso) {
    int n = 0;
    for (int p = 0; p < PICO_SLICE_PINES; p++) if (s_slice_uso[p] == uso) { pico_slice_soltar(p); n++; }
    return n;
}

static int pico_pulse_init_impl(int pin, int edgeKind) {
    /* Validación: el pin DEBE ser canal B de algún slice. */
    if (pwm_gpio_to_channel((uint) pin) != PWM_CHAN_B) {
        return -1;
    }
    uint slice = pwm_gpio_to_slice_num((uint) pin);

    /* Patrón canónico del SDK: configurar el slice ANTES de conectar
     * el GPIO al periférico (evita capturar flancos espurios del
     * estado inicial) y usar pwm_config + pwm_init en lugar de las
     * funciones sueltas — atómico, deja el slice en un estado
     * coherente sin transiciones intermedias raras.
     *
     * clkdiv a 1.0 explícito: aunque el default ya es 1.0, lo
     * forzamos por si la fábrica devuelve algo distinto en alguna
     * revisión del SDK. */
    pwm_config cfg = pwm_get_default_config();
    pwm_config_set_clkdiv(&cfg, 1.0f);
    pwm_config_set_clkdiv_mode(&cfg, pico_pulse_edge_to_mode(edgeKind));
    pwm_config_set_wrap(&cfg, 0xFFFFu);
    /* false = init sin enable; arrancamos con pwm_set_enabled en start(). */
    pwm_init(slice, &cfg, false);

    /* Ahora sí conectamos el pin al PWM. El bloque ya está
     * configurado, así que cualquier nivel inicial no incrementa
     * el contador erróneamente. */
    gpio_set_function((uint) pin, GPIO_FUNC_PWM);
    if (pin >= 0 && pin < PICO_SLICE_PINES) s_slice_uso[pin] = 2;   /* V7 #667 */
    return (int) slice;
}

static void pico_pulse_start_impl(int counterId) {
    pwm_set_enabled((uint) counterId, true);
}

static void pico_pulse_stop_impl(int counterId) {
    pwm_set_enabled((uint) counterId, false);
}

static int pico_pulse_value_impl(int counterId) {
    return (int) pwm_get_counter((uint) counterId);
}

static void pico_pulse_reset_impl(int counterId) {
    pwm_set_counter((uint) counterId, 0);
}

static void pico_pulse_release_impl(int counterId, int pin) { (void) counterId; pico_slice_soltar(pin); }   /* V7 #667 */
static int  pico_pulse_fin_de_run(void) { return pico_slice_fin_de_run(2); }
static const bpvm_pulse_backend_t s_pico_pulse_backend = {
    .init  = pico_pulse_init_impl,
    .start = pico_pulse_start_impl,
    .stop  = pico_pulse_stop_impl,
    .value = pico_pulse_value_impl,
    .reset = pico_pulse_reset_impl,
    .release    = pico_pulse_release_impl,
    .fin_de_run = pico_pulse_fin_de_run,
};

/* --- Backend PWM del Pico SDK -----------------------------------
 *
 * Genera señal PWM hardware en un pin. Política:
 *
 *  - WRAP fijo a 999 para tener resolución de duty del 0.1% (1000
 *    pasos). Si la frecuencia objetivo exige clkdiv fuera del
 *    rango [1, 256], reducimos resolución (subiendo wrap) para
 *    encajar.
 *  - f_pwm = f_sys / (clkdiv * (wrap + 1))
 *    f_sys ≈ 150 MHz en RP2350 con la config por defecto.
 *  - Ambos canales del mismo slice comparten clkdiv+wrap, por
 *    eso setFreq afecta a los dos. Duty es independiente por
 *    canal (set_chan_level).
 */

#include "hardware/clocks.h"   /* clock_get_hz(clk_sys) */

/* Calcula clkdiv y wrap para acercarse a freqHz. wrap empieza a 999
 * (1000 pasos para duty); si clkdiv calculado se sale de rango,
 * subimos wrap. Devuelve (clkdiv, wrap) por punteros. */
static void pico_pwm_calc_div_wrap(int freqHz, float* out_clkdiv,
                                   uint16_t* out_wrap) {
    if (freqHz <= 0) freqHz = 1;
    uint32_t f_sys = clock_get_hz(clk_sys);
    /* Empezamos con wrap=999 (resolución 0.1% del duty). */
    uint32_t wrap = 999;
    float clkdiv = (float) f_sys / ((float) freqHz * (float)(wrap + 1));
    /* Si clkdiv > 256, no cabe → necesitamos wrap mayor. */
    while (clkdiv > 256.0f && wrap < 65535u) {
        wrap = wrap * 2u + 1u;
        if (wrap > 65535u) wrap = 65535u;
        clkdiv = (float) f_sys / ((float) freqHz * (float)(wrap + 1));
    }
    /* Si clkdiv < 1, freq objetivo demasiado alta para wrap actual →
     * bajar wrap para subir freq. */
    while (clkdiv < 1.0f && wrap > 0u) {
        wrap = wrap / 2u;
        clkdiv = (float) f_sys / ((float) freqHz * (float)(wrap + 1));
    }
    if (clkdiv < 1.0f)   clkdiv = 1.0f;
    if (clkdiv > 255.99f) clkdiv = 255.99f;
    *out_clkdiv = clkdiv;
    *out_wrap   = (uint16_t) wrap;
}

static int pico_pwm_init_impl(int pin, int freqHz) {
    if (pin < 0 || pin > 29) return -1;
    uint slice = pwm_gpio_to_slice_num((uint) pin);

    float clkdiv;
    uint16_t wrap;
    pico_pwm_calc_div_wrap(freqHz, &clkdiv, &wrap);

    pwm_config cfg = pwm_get_default_config();
    pwm_config_set_clkdiv(&cfg, clkdiv);
    pwm_config_set_clkdiv_mode(&cfg, PWM_DIV_FREE_RUNNING);
    pwm_config_set_wrap(&cfg, wrap);
    pwm_init(slice, &cfg, false);   /* false = no enable todavía */

    /* Duty inicial 0 (pin LOW). */
    pwm_set_chan_level(slice, pwm_gpio_to_channel((uint) pin), 0);

    gpio_set_function((uint) pin, GPIO_FUNC_PWM);
    if (pin >= 0 && pin < PICO_SLICE_PINES) s_slice_uso[pin] = 1;   /* V7 #667 */
    return (int) slice;
}

static void pico_pwm_set_freq_impl(int sliceId, int freqHz) {
    float clkdiv;
    uint16_t wrap;
    pico_pwm_calc_div_wrap(freqHz, &clkdiv, &wrap);
    pwm_set_clkdiv((uint) sliceId, clkdiv);
    pwm_set_wrap((uint) sliceId, wrap);
    /* Reset del counter interno para que el nuevo wrap arranque
     * desde 0. Sin esto, si el counter está por encima del nuevo
     * wrap, se tira varios ciclos viejos hasta wrap-around — esos
     * "ciclos zombi" salen a frecuencia intermedia y aparecen como
     * pulsos perdidos en ventanas cortas (ver Test 3 de PwmTest). */
    pwm_set_counter((uint) sliceId, 0);
}

static void pico_pwm_set_duty_impl(int sliceId, int pin, int dutyPct) {
    if (dutyPct < 0)   dutyPct = 0;
    if (dutyPct > 100) dutyPct = 100;
    uint16_t wrap = pwm_hw->slice[sliceId].top;
    /* level = (dutyPct/100) * (wrap+1). Usamos enteros para evitar float. */
    uint32_t level = ((uint32_t)(wrap + 1u) * (uint32_t) dutyPct) / 100u;
    if (level > (uint32_t)(wrap + 1u)) level = wrap + 1u;
    pwm_set_chan_level((uint) sliceId, pwm_gpio_to_channel((uint) pin),
                       (uint16_t) level);
}

static void pico_pwm_start_impl(int sliceId) {
    pwm_set_enabled((uint) sliceId, true);
}

static void pico_pwm_stop_impl(int sliceId) {
    pwm_set_enabled((uint) sliceId, false);
}

static void pico_pwm_release_impl(int sliceId, int pin) { (void) sliceId; pico_slice_soltar(pin); }   /* V7 #667 */
static int  pico_pwm_fin_de_run(void) { return pico_slice_fin_de_run(1); }
static const bpvm_pwm_backend_t s_pico_pwm_backend = {
    .init    = pico_pwm_init_impl,
    .setFreq = pico_pwm_set_freq_impl,
    .setDuty = pico_pwm_set_duty_impl,
    .start   = pico_pwm_start_impl,
    .stop    = pico_pwm_stop_impl,
    .release    = pico_pwm_release_impl,
    .fin_de_run = pico_pwm_fin_de_run,
};

/* --- Backend de info del MCU (Pico) -----------------------------
 *
 * Identificación: pico_get_unique_board_id_string() escribe los
 *   8 bytes del flash chip ID como string ASCII de 16 hex chars.
 *
 * Temperatura interna: el sensor del die va al ÚLTIMO canal del mux ADC,
 *   y su índice depende de la VARIANTE del chip: input 4 en RP2350A
 *   (QFN-60) pero input 8 en RP2350B (QFN-80), donde los inputs 0-7 son
 *   los GPIO40-47. Con el 4 hardcodeado, en el Metro se leía el GPIO44
 *   flotante y salían "grados" absurdos. Como la imagen es ÚNICA
 *   (bp_rp2350b genérico, decisión 2026-06-06), la variante se decide en
 *   RUNTIME con board_desc() — las macros del SDK (NUM_ADC_CHANNELS,
 *   ADC_BASE_PIN, ADC_TEMPERATURE_CHANNEL_NUM) compilan aquí SIEMPRE como
 *   package B y en un Pico 2 seleccionarían un input inexistente.
 *   Fórmula de conversión del datasheet:
 *     T_C = 27 - (V_ADC - 0.706) / 0.001721
 *   donde V_ADC = raw * 3.3 / 4095.
 *
 * Reloj: clock_get_hz(clk_sys) — afectado por overclocks o
 *   downclocks; en boot por defecto 150 MHz en RP2350.
 *
 * Uptime: to_ms_since_boot(get_absolute_time()) — uint32 con
 *   wrap a 49 días.
 *
 * El ADC se inicializa lazy en la primera llamada a tempC(). Si
 * más adelante exponemos Adc.Channel como periférico de usuario,
 * habrá que coordinar el adc_init para que no se llame dos veces
 * (el SDK es idempotente, pero por orden). */

static bool s_adc_inited = false;
static void ensure_adc_inited(void) {
    if (s_adc_inited) return;
    adc_init();
    adc_set_temp_sensor_enabled(true);
    s_adc_inited = true;
}

static void pico_pico_unique_id_impl(char* buf, size_t len) {
    if (len == 0) return;
    /* El SDK pide len >= PICO_UNIQUE_BOARD_ID_SIZE_BYTES*2 + 1.
     * Para RP2350 son 8 bytes → 17 chars con null. */
    if (len >= 17) {
        pico_get_unique_board_id_string(buf, (uint) len);
    } else {
        /* Buffer corto: escribimos en uno temporal y truncamos. */
        char tmp[17];
        pico_get_unique_board_id_string(tmp, sizeof(tmp));
        size_t n = len - 1;
        memcpy(buf, tmp, n);
        buf[n] = '\0';
    }
}

/* ── EL MICRO DEL RP2350: A o B, y lo dice EL SILICIO ──────────────────────────
 *
 * Correccion de Eduardo (9-sep): «en la Pico el micro es RP2350A (61 pins), en la
 * Metro es el RP2350B (81 pins). Tenemos la misma imagen para 2 micros diferentes.
 * En este caso, que es un poco especial, la HAL BP deberia tener una funcion
 * INTELIGENTE que distinguiera entre los dos.»
 *
 * Y no hay que inventar nada: el dato ya se lee del chip. `board_desc_init` saca
 * `SYSINFO.PACKAGE_SEL` (1 bit, de solo lectura) y su mapeo esta CONFIRMADO en
 * placa desde el 19-jul — 1 = QFN-60 (RP2350A, Pico 2), 0 = QFN-80 (RP2350B,
 * Metro). Es INDEPENDIENTE del FS, asi que sobrevive a un borrado de flash: una
 * placa recien formateada sigue sabiendo que micro es.
 *
 * Mi primera version clavaba "rp2350" y tiraba esa informacion. Este es el unico
 * sitio del proyecto donde UNA imagen sirve a DOS micros distintos, y por eso es
 * el unico `getMicro()` que mira el hardware en vez de devolver una constante. */
static void pico_pico_micro_name_impl(char* buf, size_t len) {
    if (!buf || len == 0) return;
    const char* micro = (board_desc()->package_sel) ? "rp2350a" : "rp2350b";
    strncpy(buf, micro, len - 1);
    buf[len - 1] = '\0';
}

static void pico_pico_board_name_impl(char* buf, size_t len) {
    /* H7.3: el nombre lo da el descriptor de placa (board_desc_init lo fija
     * desde la variante por defecto o desde /sys/board.json). */
    const char* name = board_desc()->name;
    size_t n = strlen(name);
    if (len == 0) return;
    if (n > len - 1) n = len - 1;
    memcpy(buf, name, n);
    buf[n] = '\0';
}

static float pico_pico_temp_c_impl(void) {
    ensure_adc_inited();
    /* Último canal del mux = sensor del die; por variante en runtime. */
    adc_select_input(board_desc()->variant == 'B' ? 8u : 4u);
    /* Promediamos 8 muestras para reducir ruido del ADC. */
    uint32_t acc = 0;
    for (int i = 0; i < 8; i++) acc += adc_read();
    float raw = (float) acc / 8.0f;
    /* V = raw * 3.3 / 4095. Sensor: T_C = 27 - (V - 0.706) / 0.001721. */
    float v = raw * 3.3f / 4095.0f;
    float t = 27.0f - (v - 0.706f) / 0.001721f;
    return t;
}

static int pico_pico_cpu_freq_hz_impl(void) {
    return (int) clock_get_hz(clk_sys);
}

static int pico_pico_uptime_ms_impl(void) {
    return (int) to_ms_since_boot(get_absolute_time());
}

/* ══════════ V7/H4 — LA TABLA DE CAPACIDADES del RP2350, por VARIANTE ══════════
 * Una imagen, dos tablas: la A (QFN-60, 30 GPIO, ADC en GP26..29) y la B (QFN-80,
 * 48 GPIO, ADC en GP40..47). La elige `SYSINFO.PACKAGE_SEL` en el arranque (lo
 * que board_desc ya sabía). Todo GPIO del RP2350 es digital, puede dar PWM (todo
 * pin tiene slice) y contar por PIO; el colector abierto, emulado (V9 H3 #882).
 * UART/I2C/SPI: 0 y 1. 12 slices. El reloj sí se ajusta (18..300 MHz). */
#define RP_P (BPVM_PIN_DIGITAL | BPVM_PIN_PWM | BPVM_PIN_PULSE | BPVM_PIN_OPEN_DRAIN)
#define RP_A (RP_P | BPVM_PIN_ANALOG)
static const uint8_t  s_rp_bus[] = { 0, 1 };
static const uint16_t s_rp_pin_a[30] = {
    RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P,
    RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_A, RP_A, RP_A, RP_A };
static const int8_t s_rp_adc_u_a[30] = { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, 0,0,0,0 };
static const int8_t s_rp_adc_c_a[30] = { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, 0,1,2,3 };
static const uint16_t s_rp_pin_b[48] = {
    RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P,
    RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P,
    RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_P, RP_A, RP_A, RP_A, RP_A, RP_A, RP_A, RP_A, RP_A };
static const int8_t s_rp_adc_u_b[48] = { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                                         -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, 0,0,0,0,0,0,0,0 };
static const int8_t s_rp_adc_c_b[48] = { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                                         -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, 0,1,2,3,4,5,6,7 };
#undef RP_P
#undef RP_A
/* V7/H4 (#487) — el bloque de las migas: `.uninitialized_data` NO lo pone a cero
 * el arranque del SDK, así que sobrevive a un reset (watchdog, RESET del IDE,
 * BOOTSEL no: eso es power-on y el magic del común lo detecta). */
static uint32_t __uninitialized_ram(s_rp_migas)[20];

/* V7/H12, etapa 3.1 — LAS MARCAS DEL ARRANQUE, UNA POR NÚCLEO, en RAM que sobrevive al reinicio: cada núcleo escribe
 * SU palabra al pasar por cada paso (sin carreras), y el arranque siguiente las cuenta en el log. Sin sonda SWD
 * (Eduardo no la tiene), son las que dirán DÓNDE se para un arranque de dos núcleos que se cuelgue (con el perro
 * guardián del arranque, que reinicia; docs/V7_IDEAS.md §H12 «La etapa 3.1, el diseño», el paso 0). Los pasos: 0x01
 * main, 0x02 la identidad (la flash, el ENV, la PSRAM), 0x03 vm_task creada, 0x04 el planificador (núcleo 0); 0x10
 * vm_task, 0x11 las víctimas del candado de la flash (el 1 la pone su tarea), 0x12 el reparto, 0x13 la subida, 0x20
 * el arranque completo (el autorun o el REPL, tras el primer volcado del log). */
#define ARRANQUE_MAGIA 0xA5A50310u
static uint32_t __uninitialized_ram(s_arranque)[3];   /* [0] la magia; [1] el último paso del núcleo 0; [2] el del 1 */
void pico_marca_arranque(uint32_t paso) { s_arranque[1u + (get_core_num() & 1u)] = paso; }
uint32_t pico_marca_de(unsigned nucleo) { return s_arranque[1u + (nucleo & 1u)]; }

/* V7/H12, etapa 3.1, paso 4 — LA MARCA DE UN FALLO FATAL, en la misma RAM que sobrevive al reinicio: la pone
 * pico_fatal (dos núcleos) antes de reiniciar, y el arranque siguiente la lee UNA vez —la borra—: lo dice el log, lo
 * dice la causa del reinicio (el INFO) y NO hay autoarranque (un programa que falla al arrancar sería un bucle de
 * reinicios; el IDE lo arranca a mano). */
#define FATAL_MAGIA      0xFA7A1003u
#define FATAL_PLAZO_MS   250u     /* lo que tiene el informe para escribirse (unas líneas: microsegundos) */
static uint32_t __uninitialized_ram(s_fatal_marca)[2];   /* [0] la magia; [1] 1 + el núcleo que falló */
static int s_tras_fatal = 0;
int pico_arranque_tras_fatal(void) { return s_tras_fatal; }
static void fatal_mirar_arranque(void) {
    if (s_fatal_marca[0] == FATAL_MAGIA) {
        s_tras_fatal = 1;
        log_printf("boot: el arranque anterior acabo en un FALLO FATAL (nucleo %lu; su informe, arriba): sin autoarranque",
                   (unsigned long) (s_fatal_marca[1] - 1u));
    }
    s_fatal_marca[0] = 0u;
}

#if ( configNUMBER_OF_CORES > 1 )
/* V7/H12, etapa 3.1 — `vm.cores=1` en el ENV (la vuelta atrás que decidió Eduardo, sin grabar): la imagen de dos
 * núcleos con TODAS nuestras tareas ancladas al 0; el 1, sólo con su tarea ociosa (y víctima del candado de la flash). */
static int s_un_nucleo = 0;
void pico_tarea_nucleos(TaskHandle_t t) { if (s_un_nucleo && t != NULL) vTaskCoreAffinitySet(t, 1u << 0); }

/* V7/H12, etapa 3.1, paso 4 — UN FALLO FATAL CON DOS NÚCLEOS (el assert, la pila, la memoria de FreeRTOS, el panic
 * del SDK y el HardFault): el informe al log y REINICIAR. Decidido por Eduardo (5-oct): «fatal error, el log y reset»;
 * que el fallo de un run no tumbe la placa —terminar esa tarea y que `io` siga, con el MPU de la M33 protegiendo la
 * memoria del SO y la de `io`— queda para V8 («es un tema complejo… hacemos lo que podemos, sabiendo que nos puede
 * quedar algún caso suelto»). Ni se vuelca a la flash —aparcar al otro núcleo desde un fallo puede no volver: tiene
 * las interrupciones apagadas, o espera un cerrojo que tenía el que falló— ni se para al otro núcleo: el log se queda
 * en la RAM que sobrevive al reinicio, y el arranque siguiente lo encuentra («RAM SUPERVIVIENTE») y lo vuelca él. El
 * perro guardián, LO PRIMERO: pase lo que pase después —el informe a medias, un cerrojo que no se suelta—, la placa
 * se reinicia; nunca se queda muda. Cada camino fatal sigue como estaba (su informe, y su bucle): el perro lo corta. */
static volatile uint32_t s_fatal = 0u;   /* 0, o 1 + el núcleo del primer fallo fatal */

void pico_fatal(void) {
    uint32_t yo = get_core_num(), antes = 0u;
    if (!__atomic_compare_exchange_n(&s_fatal, &antes, 1u + yo, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        if (antes == 1u + yo) return;           /* este núcleo, otra vez (el gancho de la memoria acaba en el assert) */
        (void) save_and_disable_interrupts();   /* el otro núcleo ya cuenta el suyo, y reinicia */
        for (;;) __wfi();
    }
    watchdog_reboot(0u, 0u, FATAL_PLAZO_MS);
    s_fatal_marca[1] = 1u + yo;
    s_fatal_marca[0] = FATAL_MAGIA;
    log_modo_fatal();          /* el volcado ya no toca la flash */
    bpvm_log_set_enabled(1);   /* un fatal se registra aunque el log esté apagado (#423) */
    log_printf("FATAL en el nucleo %lu: su informe, debajo; la placa se reinicia en %u ms (el log, en la RAM)",
               (unsigned long) yo, (unsigned) FATAL_PLAZO_MS);
}
#else
void pico_tarea_nucleos(TaskHandle_t t) { (void) t; }
void pico_fatal(void) {}   /* con un núcleo, como hoy: el log a la flash, y parada (el LED en el assert) */
#endif
static const bpvm_caps_t s_rp_caps_a = {
    .micro = "rp2350a", .paquete = "QFN-60", .fabricante = "Raspberry Pi",
    .cpu_hz_max = 300000000u, .cpu_hz_min = 18000000u, .cpu_ajustable = 1,
    .uart = s_rp_bus, .n_uart = 2, .i2c = s_rp_bus, .n_i2c = 2, .spi = s_rp_bus, .n_spi = 2,
    .n_pwm = 12, .pwm_unidad = "slice", .n_adc = 1,
    .pin = s_rp_pin_a, .n_pin = 30, .pin_adc_unit = s_rp_adc_u_a, .pin_adc_ch = s_rp_adc_c_a,
    .breadcrumb = 1,
};
static const bpvm_caps_t s_rp_caps_b = {
    .micro = "rp2350b", .paquete = "QFN-80", .fabricante = "Raspberry Pi",
    .cpu_hz_max = 300000000u, .cpu_hz_min = 18000000u, .cpu_ajustable = 1,
    .uart = s_rp_bus, .n_uart = 2, .i2c = s_rp_bus, .n_i2c = 2, .spi = s_rp_bus, .n_spi = 2,
    .n_pwm = 12, .pwm_unidad = "slice", .n_adc = 1,
    .pin = s_rp_pin_b, .n_pin = 48, .pin_adc_unit = s_rp_adc_u_b, .pin_adc_ch = s_rp_adc_c_b,
    .breadcrumb = 1,
};

/* setCpuFreqMHz — cambia el clk_sys del RP2350.
 *
 * `set_sys_clock_khz(khz, required=false)` busca la combinación de PLL
 * más cercana al objetivo y la aplica. Con `required=false` no resetea
 * si no encuentra una válida; devolvemos 0 al BP en ese caso para que
 * pueda detectar el fallo y reintentar con otro valor.
 *
 * El clamp al máximo soportado (MAX_CPU_MHZ) lo hace BP en Pico.bp
 * ANTES de llamar — aquí no necesitamos saber el techo absoluto del
 * chip. Sí descartamos valores ridículamente bajos (< 18 MHz que es
 * el mínimo razonable de la PLL del RP2350).
 *
 * VOLTAJE: el RP2350 nominal a Vdd_core=1.10V solo sostiene ~200 MHz.
 * Por encima necesita subir Vdd_core. Escalamos automáticamente para
 * que el contrato del builtin sea estable ("pides MHz, te los da si
 * puede"):
 *   - mhz <= 200: 1.10 V (default, no tocamos vreg)
 *   - 200 <  mhz <= 250: 1.15 V
 *   - 250 <  mhz <= 280: 1.20 V
 *   - mhz >  280       : 1.30 V  (techo razonable sin overshoot)
 * Tras vreg_set_voltage hay que dar tiempo para que la rampa se
 * estabilice (10 ms es el valor que recomiendan los ejemplos del SDK).
 * Si BAJAMOS clk_sys, bajamos voltaje también — ahorra energía.
 *
 * AVISO documentado: tras cambiar clk_sys, los periféricos derivados
 * de clk_peri (UART/SPI/I2C/PWM) que ya estuvieran configurados
 * quedan con la frecuencia mal — el SDK del Pico recalcula clk_peri
 * automáticamente, pero los baudrates/clkdivs precalculados en
 * Uart.init/Spi.init/etc. NO se reajustan. Llamar a setCpuFreqMHz
 * ANTES de configurar periféricos. Las funciones sleep* siguen
 * exactas porque el timer hardware del Pico corre a 1 MHz
 * independiente del clk_sys. */
#include "hardware/vreg.h"

static int pico_pico_set_cpu_freq_mhz_impl(int mhz) {
    if (mhz < 18) mhz = 18;

    enum vreg_voltage target_v;
    if (mhz <= 200)      target_v = VREG_VOLTAGE_1_10;
    else if (mhz <= 250) target_v = VREG_VOLTAGE_1_15;
    else if (mhz <= 280) target_v = VREG_VOLTAGE_1_20;
    else                 target_v = VREG_VOLTAGE_1_30;

    uint32_t cur_khz = clock_get_hz(clk_sys) / 1000u;
    uint32_t new_khz = (uint32_t) mhz * 1000u;
    bool going_up = (new_khz > cur_khz);

    /* Regla anti-cuelgue:
     *   - SUBIR freq → subir voltaje PRIMERO, luego subir freq.
     *     Asegura que el core no opere a más MHz de los que el
     *     voltaje actual sostiene.
     *   - BAJAR freq → bajar freq PRIMERO, luego bajar voltaje.
     *     Asegura que el core no quede a freq alta con voltaje
     *     reducido (cuelgue garantizado a 300 MHz con 1.10 V).
     * El vreg HW filtra writes redundantes, así que llamar siempre
     * no daña aunque target_v == voltaje actual. */
    bool ok;
    if (going_up) {
        vreg_set_voltage(target_v);
        busy_wait_us(10000);   /* 10 ms para estabilizar la rampa */
        ok = set_sys_clock_khz(new_khz, false);
    } else {
        ok = set_sys_clock_khz(new_khz, false);
        vreg_set_voltage(target_v);
        /* Sin sleep aquí: la freq ya bajó, no hay riesgo. */
    }
    return ok ? 1 : 0;
}

/* paso 4 cierre — causa del último reset. Registro HW, sin RAM retenida.
 *
 * OJO con el watchdog del RP2350: el reinicio por software TAMBIÉN pasa por él.
 * El verbo RESET del wire llama a watchdog_reboot() (repl_v1.c), así que un
 * reinicio pedido desde el IDE —cambiar particiones, por ejemplo— dejaba el
 * INFO diciendo "watchdog", que se lee como un cuelgue. En H13 (3-ago) eso mandó
 * a buscar un cuelgue inexistente, y peor: con el mismo texto para las dos cosas,
 * la prueba del watchdog de verdad (WdtTest/WdtDemo) no demostraba nada.
 *
 * watchdog_enable_caused_reboot() del SDK sí los separa: sólo es cierto cuando
 * disparó un watchdog ARMADO con watchdog_enable(), no cuando alguien pidió el
 * reinicio con watchdog_reboot(). El orden importa — el caso específico primero.
 *
 * V8/H5 (22-oct) — la causa como número, para que P se la pase a M al saltar (pico_pasar_a_m, abajo): M no la puede
 * leer del perro, porque P lo arma antes del salto y `watchdog_enable` escribe la palabra que mira la primera pregunta.
 * Mientras el salto está en curso (scratch[0] = SALTO_MAGIA, hasta que M llega al REPL), scratch[1] lleva la de P. */
#define SALTO_MAGIA 0x5041534Du   /* "PASM": P pasó a M, y M aún no ha llegado al REPL */
enum { CAUSA_ENCENDIDO = 0, CAUSA_PEDIDO = 1, CAUSA_PERRO = 2 };
static uint32_t causa_reset_codigo(void) {
    if (watchdog_enable_caused_reboot()) return CAUSA_PERRO;    /* disparó de verdad */
    if (watchdog_caused_reboot())        return CAUSA_PEDIDO;   /* RESET del IDE */
    return CAUSA_ENCENDIDO;
}
static const char* causa_reset_del_hardware(void) {
    static const char* const texto[3] = { "power-on/run", "reinicio pedido", "watchdog" };
    uint32_t c = causa_reset_codigo();
#if defined(BPVM_IMAGEN_M)
    if (watchdog_hw->scratch[0] == SALTO_MAGIA && watchdog_hw->scratch[1] <= CAUSA_PERRO) c = watchdog_hw->scratch[1];
#endif
    return texto[c];
}
/* V7/H12, etapa 3.1 — la causa, UNA vez: la primera llamada es la del arranque (main, la línea «causa del reset»),
 * antes del perro guardián del arranque. `watchdog_enable_caused_reboot()` mira una palabra (scratch[4]) que escribe
 * el propio `watchdog_enable()`: preguntada después de armarlo, decía «watchdog» sin haber disparado nada (lo destapó
 * la puerta de la 3.1, en el INFO). */
static const char* s_causa_reset = NULL;
static const char* pico_pico_reset_cause_impl(void) {
    if (s_tras_fatal) return "fallo fatal";     /* V7/H12 3.1: el perro, armado por pico_fatal */
    if (s_causa_reset == NULL) s_causa_reset = causa_reset_del_hardware();
    return s_causa_reset;
}

static const bpvm_machine_backend_t s_pico_pico_backend = {
    .uniqueId      = pico_pico_unique_id_impl,
    .microName     = pico_pico_micro_name_impl,
    .boardName     = pico_pico_board_name_impl,
    .tempC         = pico_pico_temp_c_impl,
    .cpuFreqHz     = pico_pico_cpu_freq_hz_impl,
    .uptimeMs      = pico_pico_uptime_ms_impl,
    .setCpuFreqMHz = pico_pico_set_cpu_freq_mhz_impl,
    .resetCause    = pico_pico_reset_cause_impl,   /* paso 4 cierre */
};

/* ============================ Adc ============================ */

#include "bpvm_adc.h"
#include "hardware/adc.h"   /* ya incluido para tempC pero idempotente */

/* Canales ADC externos según VARIANTE, decidida en RUNTIME (board_desc):
 * RP2350A = 4 (GPIO26-29, sensor en input 4), RP2350B = 8 (GPIO40-47,
 * sensor en input 8). Imagen única → NO usar ADC_BASE_PIN /
 * NUM_ADC_CHANNELS del SDK (en este build genérico son siempre los del
 * package B): con el 26 hardcodeado el Metro configuraba un GPIO digital
 * y leía otro pin. bd->adc_channels ya trae 4/8 por variante. Adc.bp
 * sigue limitando a 0..3 en BP (subset común; ampliar = P-adc-8ch). */
static int s_adc_chan_inited[8] = { 0 };   /* máx. externos (RP2350B) */

static int adc_base_gpio(void) {
    return board_desc()->variant == 'B' ? 40 : 26;
}

static int pico_adc_init_channel_impl(int ch) {
    if (ch < 0 || ch >= board_desc()->adc_channels) return -1;
    if (!s_adc_chan_inited[ch]) {
        /* ensure_adc_inited() (más arriba) ya hace adc_init() la
         * primera vez que tempC se usa. Lo replicamos aquí por si
         * Adc.Channel se usa SIN haber tocado Pico.tempC antes. El
         * SDK es idempotente. */
        ensure_adc_inited();
        adc_gpio_init((uint)(adc_base_gpio() + ch));
        s_adc_chan_inited[ch] = 1;
    }
    return adc_base_gpio() + ch;
}

static int pico_adc_read_channel_impl(int ch) {
    if (ch < 0 || ch >= board_desc()->adc_channels) return -1;
    adc_select_input((uint) ch);
    return (int) adc_read();
}

static const bpvm_adc_backend_t s_pico_adc_backend = {
    .initChannel = pico_adc_init_channel_impl,
    .readChannel = pico_adc_read_channel_impl,
};

/* ============================ Wdt ============================ */

#include "bpvm_wdt.h"
#include "hardware/watchdog.h"

static int s_wdt_active = 0;

/* Tope REAL de watchdog_enable(). El contador es de 24 bits (WATCHDOG_LOAD_BITS)
 * y cuenta µs —x2 en RP2040 por la errata E1—, así que el SDK hace
 * `load = delay_ms * (1000 * XFACTOR)` en uint32. Pasarse NO da "más plazo":
 * el producto desborda y/o el SDK recorta a WATCHDOG_LOAD_BITS. Sale ~16777 ms
 * en RP2350 y ~8388 ms en RP2040. Se CALCULA (no se pone a ojo) para que siga
 * bien si cambia el silicio; el #if es el mismo que usa el SDK en watchdog.c,
 * porque WATCHDOG_XFACTOR es privado de ese .c y no lo exporta ningún header. */
#if PICO_RP2040
#define PICO_WDT_XFACTOR 2u     /* errata RP2040-E1: decrementa 2 veces por tick */
#else
#define PICO_WDT_XFACTOR 1u
#endif
#define PICO_WDT_MAX_MS (WATCHDOG_LOAD_BITS / (1000u * PICO_WDT_XFACTOR))

static void pico_wdt_enable_impl(int timeoutMs) {
    /* watchdog_enable(ms, pause_on_debug=true). pause_on_debug evita
     * que el watchdog dispare cuando el chip está paused en debugger,
     * que es lo razonable para desarrollo. */
    if (timeoutMs <= 0) timeoutMs = 100;
    /* Recorte al tope: por encima, el uint32 del SDK desborda y el plazo que
     * sale no se parece al pedido — puede quedar en microsegundos y resetear
     * la placa al instante. Mejor un plazo corto que uno IMPREDECIBLE. */
    if ((uint32_t) timeoutMs > PICO_WDT_MAX_MS) timeoutMs = (int) PICO_WDT_MAX_MS;
    watchdog_enable((uint32_t) timeoutMs, true);
    s_wdt_active = 1;
}

static void pico_wdt_feed_impl(void) {
    if (s_wdt_active) watchdog_update();
}

static void pico_wdt_disable_impl(void) {
    /* watchdog_disable() limpia WATCHDOG_CTRL_ENABLE_BITS: PARA el contador de
     * verdad, sin rebotar ni dejar nada armado.
     * Antes esto llamaba a watchdog_enable(0x7FFFFF) creyendo que era un plazo
     * "tan largo que nunca dispara". No existe tal valor: el SDK recorta el load
     * a WATCHDOG_LOAD_BITS, así que el techo son ~16,8 s (RP2350) pase lo que
     * pase. O sea que Wdt.disable() NO desactivaba: dejaba el perro armado a
     * ~16,8 s y la placa se reseteaba sola si el programa seguía sin feed. */
    watchdog_disable();
    s_wdt_active = 0;
}

static const bpvm_wdt_backend_t s_pico_wdt_backend = {
    .enable  = pico_wdt_enable_impl,
    .feed    = pico_wdt_feed_impl,
    .disable = pico_wdt_disable_impl,
};

/* --- Sink para los `print` de la VM. Sale por USB CDC. ----------- */
static void usb_sink(const char* data, size_t len, void* user) {
    (void) user;
    fwrite(data, 1, len, stdout);
    fflush(stdout);
}

/* Lector por trozos para el loader (H11): el .mod nunca pasa entero por RAM. */
static long boot_mod_read_at(void* user, uint32_t off, uint8_t* dst, uint32_t n) {
    return bpvm_fs_read_at((const char*) user, off, dst, n);
}

/* Ejecuta una vez la VM sobre Hello.mod cargado del FS. */
static bpvm_status_t run_vm_once(int iteration) {
    printf("\n");
    printf("===========================================\n");
    printf(" bpgenvm-c on RP2350 / FreeRTOS — FP2 step 1\n");
    printf(" iteration #%d (FS-backed)\n", iteration);
    printf("===========================================\n");

    /* H11 — el .mod se queda en el FS: sólo miramos que exista y cuánto ocupa;
     * los bytes los lee el loader por trozos, directamente a su sitio. */
    uint32_t size;
    if (bpvm_fs_stat("Hello.mod", &size) != 0) {
        printf("[ERR] Hello.mod no está en el FS\n");
        return BPVM_ERR_IO;
    }
    printf("[fs] Hello.mod %u bytes  (fs_used=%u/%u)\n",
           (unsigned) size, (unsigned) fs_used_bytes(),
           (unsigned) fs_total_bytes());

    /* H11 — el TAMAÑO REAL, no la constante: la región se recorta si malloc
     * necesita su margen, y decirle a la VM que tiene más de lo que hay es
     * exactamente cómo se pisa memoria. */
    /* EL MISMO reparto que el RUN y el INFO: vm_stack_region_bytes() (repl_v1.c)
     * es el único sitio donde vive la regla. Aquí se PIDE, no se recalcula —
     * copiarla fue justo lo que hizo que el INFO enseñara 171+171. */
    size_t stack_region = vm_stack_region_bytes();
    bpvm_t* vm = bpvm_init(s_vm_buffer, s_vm_buffer_size,
                           s_vm_buffer_size - stack_region);
    if (!vm) {
        printf("[ERR] bpvm_init failed\n");
        return BPVM_ERR_OOM;
    }
    bpvm_set_output(vm, usb_sink, NULL);

    bpvm_status_t s = bpvm_load_mod_stream(vm, boot_mod_read_at,
                                            (void*) "Hello.mod", size, "Hello");
    if (s != BPVM_OK) {
        printf("[ERR] load_mod_buffer: %s\n", bpvm_status_str(s));
        bpvm_destroy(vm);
        return s;
    }

    printf("--- VM output ---\n");
    s = bpvm_run(vm);
    printf("\n--- VM finished: %s ---\n", bpvm_status_str(s));

    bpvm_destroy(vm);
    return s;
}

/* vm_task — arranca FS + stdlib + REPL, sin ruido visible.
 *
 * El bring-up histórico tenía blinks de hitos (mark()) y prints
 * `[boot N] bpvm_pico vivo`, `[stdlib] X.mod (Y bytes)`, etc. — útiles
 * los primeros días cuando el USB CDC fallaba a oscuras, pero
 * innecesarios ahora que la cadena está estable. Si vuelven a hacer
 * falta para post-mortem, log_printf() sigue ahí escribiendo al log
 * persistente en flash (silencioso pero recuperable con LOG en REPL).
 */
/* ===== H9: arranque escalonado (unificación 19-jul) =====================
 * El boot deja de ser monolítico: 0) identidad en el SUELO → 1) particiones
 * del env → 2) FS → 3) VM. bpvm_boot_climb sube capa a capa y PARA en la
 * primera que falla (último estado bueno + motivo). STATE (wire) reporta este
 * estado REAL vía board_boot_status(), y repl_v1 gatea los comandos FS/RUN. */

static bpvm_part_layout_t s_layout;   /* particiones derivadas del env */
static bpvm_boot_status_t s_boot;     /* estado REAL alcanzado por el boot */

const bpvm_boot_status_t* board_boot_status(void) { return &s_boot; }

/* #355 — una clave booleana del ENV, para quien la necesite fuera de main.c.
 * El env es la vista común (board_env, payload en XIP); esto sólo abre la ventanilla en
 * vez de repartir copias del bloque. Hoy la usa repl_v1 para el interruptor del
 * GC (`gc=0`): sirve para PARTIR el experimento en dos —misma memoria, mismo
 * programa, con y sin recolector— sin regrabar la placa entre prueba y prueba. */
int board_env_bool(const char* key, int def) {
    return bpvm_env_get_bool(board_env(), key, def);
}

/* V7/H6.c G1 — el ENV ENTERO, de sólo lectura, para la ranura `env_get` de la
 * BIOS (bios_pico.c): un driver en un pack lee ahí sus pines y su panel. La
 * misma ventanilla que la de arriba, sin repartir copias del bloque.
 *
 * #626 — la vista apunta a la FLASH, y la flash cambia: un ENV_SET escribe la copia
 * rancia, y el SEGUNDO de una sesión, la que eligió el arranque. Con la longitud de
 * entonces, la vista leía el payload nuevo cortado (o con el relleno detrás). Si la
 * copia elegida ya no es la que era —otra secuencia, o ya no vale—, se elige otra vez:
 * la de la flash. Hasta entonces es la del arranque, como en las otras familias (que
 * la tienen copiada en RAM: aquí se ahorran esos 8 KB). */
const bpvm_env_t* board_env(void) {
    /* V7/H10, el board_mgr común (D1, #638): la vista común, la de la FLASH. Volvía a elegir sólo si cambiaba la copia
     * del arranque: el primer ENV_SET (que escribe la otra) no se veía, y el segundo sí, con lo del primero. Ahora toda
     * escritura pasa por el común y la vista vuelve a elegir. Sigue sin copia: lee por XIP. */
    board_mgr_pico_familia();
    return bpvm_bmgr_vista();
}

/* V7/H10 (#626) — el arranque común anota una clave que falta (la fecha de la imagen):
 * la escribe el gestor de placa y la vista se elige otra vez, para que el programa la
 * vea sin reiniciar. */
static int pico_env_anadir(const char* clave, const char* valor) {
    return board_mgr_pico_env_anadir(clave, valor);   /* la vista común la ve sola (V7/H10) */
}

/* #327 — el layout REAL del arranque, para quien necesite una partición que no
 * sea el FS (hoy: la zona de packs del gestor de placa). NULL mientras el boot
 * no haya pasado de la capa 1: sin layout válido no hay particiones que dar.
 * El STM32 tenía su propio s_layout dentro del board_mgr; aquí se comparte el
 * del boot, que es el que manda. */
const bpvm_part_layout_t* board_partitions(void) {
    return (s_boot.state >= BPVM_BOOT_PARTITIONS) ? &s_layout : NULL;
}

/* 0→1: particiones del env (mismo base+clamp que board_mgr — una sola verdad). */
static bpvm_boot_step_t layer_partitions(void* u) {
    (void) u;
    bpvm_boot_step_t r; r.ok = 0; r.reason[0] = '\0';
    uint32_t usable = bpvm_part_usable_flash(board_desc()->flash_bytes,
                                             PICO_FLASH_SIZE_BYTES);   /* clamp #292 */
    int bad = -1;
    bpvm_part_err_t e = bpvm_part_layout(board_env(), BP_PART_BASE, usable,
                                         FLASH_SECTOR_SIZE, &s_layout, &bad);
    if (e == BPVM_PART_OK) {
        char l[160];   /* V7/H10: de dónde sale el reparto, y cómo queda */
        if (bpvm_part_describe(&s_layout, "del ENV (part.fs.size)", l, sizeof l) > 0) log_printf("%s", l);
        r.ok = 1;
        return r;
    }
    snprintf(r.reason, sizeof r.reason, "%s", bpvm_part_err_str(e));
    return r;
}

/* 1→2: montar littlefs en la región FS derivada (formatea si no monta:
 * región recién definida por el usuario = legítimo). */
static bpvm_boot_step_t layer_fs(void* u) {
    (void) u;
    bpvm_boot_step_t r; r.ok = 0; r.reason[0] = '\0';
    const bpvm_part_t* fsp = bpvm_part_get(&s_layout, BPVM_PART_FS);
    if (!fsp) { snprintf(r.reason, sizeof r.reason, "sin region FS"); return r; }
    if (fs_init_at(fsp->offset, fsp->size) != FS_OK) {
        snprintf(r.reason, sizeof r.reason, "littlefs no monta ni formatea");
        return r;
    }
    r.ok = 1;
    return r;
}

/* 2→3: la VM está lista si hay heap (SRAM o PSRAM, ya elegido). */
static bpvm_boot_step_t layer_app(void* u) {
    (void) u;
    bpvm_boot_step_t r; r.reason[0] = '\0';
    r.ok = (s_vm_buffer != NULL && s_vm_buffer_size > 0);
    /* #691 — el motivo de verdad, el que dejó pico_memoria: «heap de la VM no disponible» no decía la causa. */
    if (!r.ok) snprintf(r.reason, sizeof r.reason, "%s", s_vm_motivo[0] ? s_vm_motivo : "heap de la VM no disponible");
    return r;
}

/* #354 — handle de la task de la VM, para poder preguntarle su marca de agua
 * desde el INFO (lo responde la task de comms, no esta). Ver bpvm_stack_probe. */
TaskHandle_t g_vm_task = NULL;

/* ===== V7/H7 (Boot 2, fase 4) — LOS GANCHOS DE LA PICO =====================
 * El orden, la capa que pide cada paso y las reglas (con el FS, la zona y /lib; con la app
 * sana, el autorun) son del arranque común (src/bpvm_boot2.c). Aquí, sólo lo que es de la
 * Pico. El hardware y el cable no son ganchos: los pone main(), antes del planificador. */

/* 2a — la memoria: DÓNDE va el bloque de los motores y el de la VM (la regla, común). */
static void pico_memoria(void) {
    /* H7.2.b — si hay PSRAM USABLE (detectada + QPI + RW test OK), el heap de la
     * VM va a la ventana PSRAM (MBs). El resto del firmware no cambia: sólo de
     * dónde sale s_vm_buffer.
     * H11 — y si NO la hay, se toma del final de la RAM (vm_sram_region). La
     * diferencia con antes: en la placa CON PSRAM no se reserva nada de SRAM
     * interna, porque ya no hay array estático que reservar. */
    /* V6/U6.8 — ENUMERAR, PLANIFICAR, TOMAR. Antes esto era un if/else de 50
     * líneas (PSRAM sí / PSRAM no) que decidía cuánto y desde dónde con su propia
     * aritmética. Ahora la Pico dice qué hay, el planificador común decide con la
     * regla de las cinco placas, y aquí solo se TOMA lo decidido y se apuntan las
     * direcciones que el resto del arranque necesita. Los números son los de
     * siempre (test_mem los fija); lo que cambia es que ya no hay dos ramas. */
    {
        /* V7/H7 (Boot 2, fase 3) — el bloque de los motores por la regla COMÚN
         * (bpvm_packram_region): `packRam=` y, si no, `SQLite=`. Sin PSRAM, `packRam=`
         * cambia la cola de la SRAM, y eso va ANTES de enumerar. */
        long pack_kb = bpvm_env_get_long(board_env(), "packRam", 0);
        int con_psram = board_desc()->psram_present && board_desc()->psram_bytes >= (1u << 20);
        if (!con_psram && pack_kb > 0) {
            uintptr_t ini = ((uintptr_t) &end + 7u) & ~(uintptr_t) 7u;   /* lo que queda sobre el margen de malloc */
            size_t sram = ((uintptr_t) PACK_SRAM_TECHO > ini + VM_SRAM_MALLOC_MARGIN)
                        ? (size_t) ((uintptr_t) PACK_SRAM_TECHO - ini - VM_SRAM_MALLOC_MARGIN) : 0u;
            size_t b = 0;
            bpvm_sqlite_res_t rc = bpvm_packram_region(pack_kb, 0, sram, &b);
            s_pack_ram_res = (int) rc;   /* #602: sin PSRAM, el motivo es el de la cola */
            if (rc == BPVM_SQLITE_OK) s_cola_bytes = (uint32_t) b;
            else log_printf("packs: packRam=%ld KB %s: la cola de la SRAM se queda en %u KB",
                            pack_kb, bpvm_sqlite_res_str(rc), (unsigned) (s_cola_bytes / 1024u));
        }

        bpvm_mem_region_t reg[2];
        int nreg = pico_mem_regiones(reg, 2);

        /* La BD muerde PRIMERO de la exclusiva, del principio de la ventana: así
         * su dirección no depende de cuánta PSRAM haya, que es lo que el IDE
         * necesita para pre-enlazar el pack. Si se puede lo decide bpvm_sqlmem
         * (un solo sitio, como #335); el plan solo la aparta. Sin PSRAM, sqlmem
         * dice OFF y aquí no hay reserva. */
        size_t sqlbytes = 0;
        s_sqlite_asked_mb = bpvm_env_get_long(board_env(), "SQLite", 0);
        /* #602 — para el INFO: qué clave pidió el bloque y cuánto, en su unidad (packRam= manda). */
        s_pack_ram_clave  = (pack_kb > 0) ? "packRam" : (s_sqlite_asked_mb > 0) ? "SQLite" : NULL;
        s_pack_ram_pedido = (pack_kb > 0) ? pack_kb : s_sqlite_asked_mb;
        bpvm_sqlite_res_t sqlres = BPVM_SQLITE_OFF;
        for (int k = 0; k < nreg; k++) {
            if (!reg[k].exclusiva) continue;
            sqlres = bpvm_packram_region(pack_kb, s_sqlite_asked_mb, reg[k].bytes, &sqlbytes);
            break;
        }
        s_sqlite_res = (int) sqlres;
        if (con_psram) s_pack_ram_res = (int) sqlres;   /* #602 (sin PSRAM lo puso la cola, arriba) */
        if (sqlres != BPVM_SQLITE_OK) sqlbytes = 0;

        bpvm_mem_cfg_t cfg;
        /* La Pico toma todo lo que el plan deje, salvo `vmheap=N` (KB, el bloque entero;
         * V7/H7): lo que no coja se queda para malloc —el techo de `_sbrk` es la base
         * del bloque—, que es donde van, por ejemplo, las pilas de los nativos. */
        long vmheap_kb     = bpvm_env_get_long(board_env(), "vmheap", 0);
        cfg.objetivo       = bpvm_mem_objetivo_env(vmheap_kb, 0);
        if (vmheap_kb > 0) log_printf("vm: vmheap=%ld KB (ENV): el objetivo del bloque", vmheap_kb);
        cfg.vm_min         = VM_SRAM_MIN;
        cfg.reserva_bytes  = sqlbytes;
        cfg.reserva_nombre = (pack_kb > 0) ? "packs" : "SQLite";

        bpvm_mem_plan_t plan;
        bpvm_mem_plan(reg, nreg, &cfg, &plan);

        char linea[160];
        bpvm_mem_plan_str(&plan, reg, &cfg, linea, sizeof linea);
        log_printf("%s", linea);

        if (plan.res != BPVM_MEM_OK) {
            s_vm_buffer = NULL; s_vm_buffer_size = 0;
            s_pack_ram_base = (uint8_t*) cola_base();
            s_pack_ram_size = s_cola_bytes;
            /* #691 — el motivo corto, el que sube al estado del arranque y al IDE (la línea del plan, sólo al log). */
            bpvm_mem_sin_vm_motivo(&plan, reg, &cfg, vmheap_kb, s_vm_motivo, sizeof s_vm_motivo);
            log_printf("vm: AVISO la placa arranca SIN VM: %s", s_vm_motivo);
            log_flush();
        } else if (reg[plan.idx].exclusiva) {
            /* TOMAR de la PSRAM: la reserva delante, la VM detrás. */
            s_sqlite_base = plan.reserva_bytes ? reg[plan.idx].base : NULL;
            s_sqlite_size = (uint32_t) plan.reserva_bytes;
            s_vm_buffer      = reg[plan.idx].base + plan.reserva_bytes;
            s_vm_buffer_size = (uint32_t) plan.bytes;
            /* V5/I — la RAM del pack sale del PRINCIPIO de este bloque:
             * `[estáticos | arena]`, como se decidió al cerrar la RAM de la BD.
             * Criterio de Eduardo (7-ago): "la reserva solamente hace falta si
             * SQLite=0" — donde hay arena no se le quita nada a la SRAM. */
            s_pack_ram_base = plan.reserva_bytes ? s_sqlite_base : (uint8_t*) cola_base();
            /* V7/H6.c G1: el tamaño del bloque que EMPIEZA en esa base — el de
             * la BD o la cola de 8 KB de la SRAM. Antes el wire contaba sólo
             * `s_sqlite_size`, y sin BD decía 0 KB de un bloque que existía. */
            s_pack_ram_size = plan.reserva_bytes ? s_sqlite_size : s_cola_bytes;
            log_printf("vm: heap en PSRAM %u MB @ 0x%08x (SRAM interna sin reservar)",
                       (unsigned)(s_vm_buffer_size / (1024u * 1024u)),
                       (unsigned)(uintptr_t) s_vm_buffer);
            /* V7/H12, 2b — la pila del 2º run (`vm.runs=2`): con la VM en la PSRAM la SRAM queda para malloc, y una pila
             * va en la SRAM (en la PSRAM sería lenta, y no se puede leer mientras se escribe la flash). */
            if (bpvm_runs() >= 2) {
                g_run2_pila = (uint8_t*) bpvm_malloc_os(PICO_RUN_PILA_BYTES);
                log_printf("vm: vm.runs=%d: la pila del 2o run, %u KB de malloc (SRAM)%s", bpvm_runs(),
                           (unsigned) (PICO_RUN_PILA_BYTES / 1024u), g_run2_pila ? "" : ": NO HAY; va con uno");
            }
            /* El motivo de un NO se dice siempre: "se pidió mal" no puede
             * parecerse a "no se pidió" (patrón del clamp de #292). */
            if (sqlres != BPVM_SQLITE_OFF) {
                log_printf("packs: bloque de RAM %s (%s=%ld) -> %u KB @ 0x%08x en PSRAM",
                           bpvm_sqlite_res_str(sqlres), pack_kb > 0 ? "packRam" : "SQLite",
                           pack_kb > 0 ? pack_kb : s_sqlite_asked_mb,
                           (unsigned)(s_sqlite_size / 1024u),
                           (unsigned)(uintptr_t) s_sqlite_base);
            }
        } else {
            /* TOMAR de la SRAM: por ARRIBA de la región, para que el margen quede
             * abajo, pegado a `end`, que es desde donde crece sbrk/malloc. Sin
             * PSRAM no hay arena de donde sacar la RAM del pack: va a la SRAM, y
             * la región ya se para justo debajo. */
            s_pack_ram_base  = (uint8_t*) cola_base();
            s_pack_ram_size  = s_cola_bytes;
            log_printf("packs: bloque de RAM %u KB @ 0x%08x, la cola de la SRAM%s",
                       (unsigned) (s_cola_bytes / 1024u), (unsigned) cola_base(),
                       (pack_kb > 0) ? " (packRam= del ENV)" : "");
            s_vm_buffer      = reg[plan.idx].base + (reg[plan.idx].bytes - plan.bytes);
            s_vm_buffer_size = (uint32_t) plan.bytes;
            /* V7/H12, 2b — LA PILA DEL 2º RUN (`vm.runs=2`), del TECHO del bloque: así sólo cuesta con dos runs, y el
             * margen de malloc —abajo, pegado a `end`; su techo es la base del bloque (_sbrk)— no cambia. Estática en
             * el .bss la pagaría también quien va con uno. Alineada a 8 (la pila de un Cortex-M). */
            if (bpvm_runs() >= 2 && s_vm_buffer_size >= VM_SRAM_MIN + PICO_RUN_PILA_BYTES) {
                s_vm_buffer_size = (s_vm_buffer_size - PICO_RUN_PILA_BYTES) & ~7u;
                g_run2_pila      = s_vm_buffer + s_vm_buffer_size;
                log_printf("vm: vm.runs=%d: la pila del 2o run, %u KB del techo del bloque @ 0x%08x",
                           bpvm_runs(), (unsigned) (PICO_RUN_PILA_BYTES / 1024u), (unsigned) (uintptr_t) g_run2_pila);
            } else if (bpvm_runs() >= 2) {
                log_printf("vm: vm.runs=%d, pero el bloque (%u KB) no da para la pila del 2o run: va con uno",
                           bpvm_runs(), (unsigned) (s_vm_buffer_size / 1024u));
            }
            size_t stk = vm_stack_region_bytes();   /* la regla, no una copia */
            log_printf("vm: SRAM interna %u KB @ 0x%08x -> heap %u KB + stacks %u KB | libre para malloc: %u KB",
                       (unsigned)(s_vm_buffer_size / 1024u), (unsigned)(uintptr_t) s_vm_buffer,
                       (unsigned)((s_vm_buffer_size - stk) / 1024u), (unsigned)(stk / 1024u),
                       (unsigned)(((uintptr_t) s_vm_buffer - (uintptr_t) &end) / 1024u));
        }
    }
}

/* 2a — la BIOS de los motores y su ancla, verificadas en cada arranque. */
static void pico_bios(void) {
    /* V5/I — la tabla BIOS del pack nativo, VERIFICADA aquí aunque no haya
     * ningún pack grabado. El motivo de comprobarla siempre: un hueco que sólo
     * se descubre el día que alguien graba un pack aparece cuando YA estás
     * depurando otra cosa, y entonces cuesta el doble. Que la placa diga en cada
     * arranque si su BIOS está entera. */
    {
        const bpvm_bios_t* bios = bios_pico_get();   /* él ya loguea qué falta */
        if (bios) log_printf("bios: lista (%d ranuras, v%u)",
                             bpvm_bios_slot_count(), (unsigned) bios->version);

        /* EL ANCLA, y su CONTROL. No basta con que la búsqueda encuentre algo:
         * tiene que encontrar EXACTAMENTE el objeto que este firmware conoce por
         * su nombre. Si difieren, la marca ha aparecido dos veces en la imagen y
         * el pack leería punteros de otro sitio — que es el fallo que el ancla
         * viene a evitar, así que sería especialmente tonto no mirarlo.
         *
         * Y se comprueba en CADA arranque, haya pack o no: si un día el enlace
         * deja la marca duplicada, se sabe ese día. */
        const bpvm_ancla_t* real = bios_pico_ancla();
        const bpvm_ancla_t* hallada =
            bpvm_ancla_buscar((const void*) __flash_binary_start, ANCLA_BARRIDO_BYTES);   /* #729: desde la suya */
        if (hallada == real) {
            log_printf("ancla: en 0x%08lX (la busqueda la encuentra, y es LA misma)",
                       (unsigned long) (uintptr_t) real);
        } else if (hallada == 0) {
            log_printf("ancla: NO SE ENCUENTRA barriendo %u KB desde 0x%08lX "
                       "(esta en 0x%08lX) -> ningun pack podra hallar la BIOS",
                       (unsigned) (ANCLA_BARRIDO_BYTES / 1024),
                       (unsigned long) (uintptr_t) __flash_binary_start, (unsigned long) (uintptr_t) real);
        } else {
            log_printf("ancla: DUPLICADA — la busqueda da 0x%08lX y la buena es "
                       "0x%08lX -> un pack leeria punteros de basura",
                       (unsigned long) (uintptr_t) hallada,
                       (unsigned long) (uintptr_t) real);
        }
    }
}

/* 2b — subir: las capas de la Pico (particiones del env → FS → VM). */
static const bpvm_boot_status_t* pico_subir(void) {
    /* 1)→3): particiones del env → FS → VM. bpvm_boot_climb para en la
     * PRIMERA capa que falla: último estado bueno + motivo (nada se
     * auto-inicializa; sin particiones NO hay FS — norma de Eduardo). */
    {
        bpvm_boot_layers_t layers;
        layers.to_partitions = layer_partitions;
        layers.to_fs         = layer_fs;
        layers.to_app        = layer_app;
        layers.user          = NULL;
        layers.max_state     = BPVM_BOOT_APP;
        bpvm_boot_climb(&layers, &s_boot);
    }
    return &s_boot;
}

/* 2b — lo de la Pico que pide el FS: board.json (el nombre, el LED, el NeoPixel). */
static void pico_con_fs(void) {
    /* H7.3: overrides de /sys/board.json (name/led/neopixel) — ya con FS. La
     * variante, la flash y la PSRAM vienen del suelo/env, no de aquí. */
    board_desc_init();

    /* H7.4.a — test del driver NeoPixel: si la placa declara neopixelPin, enciende
     * el LED onboard en verde tenue al boot. Valida la 1ª infra PIO de forma
     * visible antes de la clase BP (H7.4.b). Sin neopixelPin (Pico) → no-op. */
    if (board_desc()->neopixel_pin >= 0) {
        if (neopixel_init_placa(board_desc()->neopixel_pin)) {   /* V7 #667: de la placa: ningún programa la suelta */
            uint32_t verde = (8u << 16);   /* GRB: g=8 (tenue), r=0, b=0 */
            neopixel_show(board_desc()->neopixel_pin, &verde, 1);
            log_printf("neopixel: onboard @ GP%d verde tenue (test H7.4.a)",
                       board_desc()->neopixel_pin);
        } else {
            log_printf("neopixel: init FALLO en GP%d", board_desc()->neopixel_pin);
        }
    }

    log_printf("fs: %d ficheros, %u/%u bytes usados",
               fs_file_count(), (unsigned) fs_used_bytes(),
               (unsigned) fs_total_bytes());
}

/* 2b — la SD: la línea `sd` del ENV (SPI), al registro común (V5/H1 → V7/H3 SD.3). Una
 * sola línea con etiquetas —decisión de Eduardo: más simple para el usuario que cinco—:
 *
 *     sd=sck:34,mosi:35,miso:36,cs:39,cd:40      (los de la Metro)
 *
 * Aquí SOLO se registran —o se anota el porqué no, que es la diferencia entre «esta placa
 * no tiene lector» y «la línea está mal escrita»—: no se toca la tarjeta. La monta el común
 * con el FS, y después de los buses: la línea corta (`sd=bus:2,cs:23`) se engancha a uno. */
static void pico_sd(void) {
    (void) bpvm_sd_blk_registrar_desde_env(board_env());
}

/* 2b — el cable: el USB está abierto desde main(); aquí sólo el LED de la puesta en marcha. */
static void pico_cable(void) {
#ifdef BPVM_PICO_BOOT_LED
    /* #153 bring-up: llegamos al REPL → boot OK. Apaga el LED que main() encendió antes
     * del scheduler. Si tras flashear el LED queda ENCENDIDO fijo → el boot se colgó ANTES
     * de aquí (arranque del scheduler / core 1 / vm_task). Si queda APAGADO → boot llegó al
     * REPL y un "no conecta" es problema de USB/conexión, no de boot. */
    led_set(0);
#endif
}

static const bpvm_boot2_familia_t s_boot2 = {
    .env          = board_env,
    .env_anadir   = pico_env_anadir,
    .memoria      = pico_memoria,
    .bios         = pico_bios,
    .subir        = pico_subir,
    .mapear_packs = pack_pico_montar,
    .stdlib       = pico_mods_install,
    .con_fs       = pico_con_fs,
    .hw           = NULL,              /* main(), antes del planificador */
    .sd           = pico_sd,
    .identidad    = NULL,              /* la de la Pico la dice su cintura */
    .cintura      = repl_v1_cintura,
    .cable        = pico_cable,
    .autorun      = repl_v1_autorun,
    .repl         = repl_v1_run,
    .nucleos      = configNUMBER_OF_CORES,   /* V7/H12: la imagen de dos (la de por defecto), dos runs */
};


/* V7/H12, etapa 3.1 — el arranque llegó al REPL (la cintura, repl_v1.c): la marca y, con dos núcleos, el perro guardián
 * del arranque, apagado (lo armó main antes del planificador).
 * V8/H5 (22-oct) — en M, además, el salto desde P, completo: el perro que armó P al saltar (con un núcleo, el único que
 * hay), apagado, y la marca del salto, borrada. Desde aquí, si la placa se reinicia, P vuelve a pasar a M. */
void pico_arranque_completo(void) {
    pico_marca_arranque(0x20);
#if ( configNUMBER_OF_CORES > 1 ) || defined(BPVM_IMAGEN_M)
    watchdog_disable();
#endif
#if defined(BPVM_IMAGEN_M)
    watchdog_hw->scratch[0] = 0u;
#endif
}

static void vm_task(void* arg) {
    (void) arg;

    log_printf("vm_task: started");
    setvbuf(stdout, NULL, _IONBF, 0);
    log_printf("vm_task: setvbuf OK");

#if defined(BPVM_PICO_BRINGUP) && BPVM_PICO_BRINGUP == 9
    /* #292 — nivel 9: LA PELÍCULA EN DIRECTO, un solo flasheo (idea de Eduardo:
     * "la comunicación es nuestro chivato").
     *
     * El truco: ESPERAR a que el USB esté enumerado ANTES de tocar nada. Así el
     * puerto ya existe cuando llega el fallo, y no se pierde el desenlace. Y de
     * regalo: panic() del SDK IMPRIME ("*** PANIC ***" + el mensaje, panic.c:65)
     * — o sea que un hard_assert nos cuenta él mismo qué aserto reventó.
     *
     * Cada paso se ANUNCIA antes de darlo: la última línea que veas es el paso
     * que mató la placa. */
    /* PAUSA LARGA con cuenta atrás (Eduardo: "necesito que el arranque sea más
     * lento, que me dé tiempo a abrir el puerto"). No sirve esperar a
     * stdio_usb_connected(): con PICO_STDIO_USB_CONNECTION_WITHOUT_DTR=1 eso es
     * tud_ready(), que es true en cuanto enumera — no espera a que ABRAS. Así que
     * esperamos por reloj: 30 s cantando cada segundo. Si ves la cuenta atrás,
     * la placa está viva y te da tiempo de sobra a abrir el terminal. */
    for (int s = 30; s > 0; s--) {
        printf("bringup-9: esperando %2d s antes de tocar nada (abre el puerto)\n", s);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    printf("\n===== bringup-9: arranque paso a paso =====\n");
    printf("[1] USB listo. A partir de aquí, la ULTIMA linea que veas es la que mata.\n");

    printf("[2] probe JEDEC (flash_do_cmd 0x9F)...\n");
    unsigned fb = board_desc_probe_flash_bytes();
    printf("[2] OK -> flash = %u bytes (%u MB)\n", fb, fb / (1024u * 1024u));

    printf("[3] LO QUE VIENE: fs_init() escribe en flash. El board header declara\n");
    printf("    PICO_FLASH_SIZE_BYTES = %u (%u MB), y el SDK hace hard_assert de que\n",
           (unsigned) PICO_FLASH_SIZE_BYTES, (unsigned) PICO_FLASH_SIZE_BYTES / (1024u*1024u));
    printf("    todo flash_range_erase/program caiga DENTRO de ese limite.\n");
    printf("    Si el FS de esta placa empieza en 0x400000 y el limite son 4MB -> panic.\n");
    printf("[3] H9: el mount del FS lo conduce el env (particiones derivadas);\n");
    printf("    este nivel de bringup ya no monta nada por si mismo.\n");

    printf("[4] llamando a board_desc_init() (board.json + sondeo QMI de PSRAM)...\n");
    board_desc_init();
    printf("[4] OK -> variante %c, psram %u MB\n", board_desc()->variant,
           (unsigned)(board_desc()->psram_bytes / (1024u * 1024u)));

    printf("===== TODO EL ARRANQUE SOBREVIVIO =====\n");
    for (unsigned i = 0; ; i++) {
        printf("bringup-9 vivo %u (arranque completo OK)\n", i);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
#endif

#if defined(BPVM_PICO_BRINGUP) && BPVM_PICO_BRINGUP == 26
    /* #292 — nivel 2.6: parte fs_init() por dentro. Hace SÓLO el primer paso,
     * el probe JEDEC (board_desc_probe_flash_bytes → flash_do_cmd 0x9F, que
     * suspende el XIP), y CANTA EL NÚMERO. No escribe el descriptor ni monta
     * ni formatea nada.
     *   · Si habla: el JEDEC es inocente y el asesino es escribir/formatear.
     *     Y de propina sabemos qué tamaño de flash ve la Metro — que es el
     *     único dato del que cuelga TODO el layout del FS (>4MB → 12 MB de
     *     volumen; si sale 0 o un valor raro, el descriptor sale mal).
     *   · Si calla: es el probe JEDEC, y estamos en el #256 otra vez. */
    for (unsigned i = 0; ; i++) {
        unsigned fb = board_desc_probe_flash_bytes();
        printf("bringup-2.6 vivo %u — JEDEC dice flash = %u bytes (%u MB)%s\n",
               i, fb, fb / (1024u * 1024u),
               fb == 0 ? "  <-- CERO: JEDEC no reconocido!" : "");
        vTaskDelay(pdMS_TO_TICKS(500));
    }
#endif

#if defined(BPVM_PICO_BRINGUP) && BPVM_PICO_BRINGUP == 25
    /* #292 — nivel 2.5: parte el hueco entre el 2 y el 3, que metía DOS cosas
     * de golpe (scheduler+core1 Y fs_init). Aquí el scheduler YA corre y la
     * tarea vive, pero NO se ha tocado el FS. Si el 2 habla y el 2.5 calla,
     * el asesino es el scheduler/core 1, no el FS. Si el 2.5 habla y el 3
     * calla, es el FS. Una variable cada vez. */
    for (unsigned i = 0; ; i++) {
        printf("bringup-2.5 vivo %u (scheduler + vm_task OK, SIN tocar el FS)\n", i);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
#endif

    /* ===== H9: subida escalonada (unificación 19-jul) =====
     * V7/H12, etapa 3.1 — la identidad (variante y flash), el ENV y la PSRAM se hacen ya en main(), antes del
     * planificador: el sondeo de la flash y la PSRAM sacan la flash del XIP, y con dos núcleos aquí ya corre el otro. */
    pico_marca_arranque(0x10);
#if ( configNUMBER_OF_CORES > 1 )
    /* V7/H12, etapa 3.1 — el candado de la flash: un APARCADOR en cada núcleo (pico/flash_lock.c), creado en main(). */
    log_printf("boot: el candado de la flash, con %d aparcador(es)%s", pico_flash_lock_victimas(),
               pico_flash_lock_victimas() < 2 ? " — FALTA uno: la flash no se escribira (pico_flash: -1)" : "");
#endif

#if defined(BPVM_PICO_BRINGUP) && BPVM_PICO_BRINGUP == 3
    /* nivel 3 (H9): identidad + env + psram hechos, SIN tocar el FS aún. */
    for (unsigned i = 0; ; i++) {
        printf("bringup-3 vivo %u (identidad: variante %c, flash %u MB, psram %u MB)\n",
               i, board_desc()->variant,
               (unsigned)(board_desc()->flash_bytes / (1024u * 1024u)),
               (unsigned)(board_desc()->psram_bytes / (1024u * 1024u)));
        vTaskDelay(pdMS_TO_TICKS(500));
    }
#endif

    /* V7/H7 (Boot 2, fase 4) — AQUÍ ACABA EL BOOT 1 DE LA PICO (la identidad, el ENV y la
     * PSRAM que pide el ENV). Lo demás es el arranque común, con los ganchos de arriba: 2a
     * reparte (las claves `stack=` y `quantum=`, la memoria y la BIOS) y 2b sube (las capas,
     * la zona, /lib, los buses, la SD, la cintura del REPL, `log=`, el autorun con la placa
     * sana y el REPL, que no vuelve). */
    pico_marca_arranque(0x12);
    bpvm_boot2_repartir(&s_boot2);
    pico_marca_arranque(0x13);
    bpvm_boot2_subir(&s_boot2);   /* no vuelve: acaba en el REPL */

    /* H13 hallazgo 12 — AQUÍ CORRÍA UN fib(28) EN C EN CADA ARRANQUE. Era el
     * micro-bench de #159, el que tenía que decidir si el AOT valía la pena
     * ("si el ratio C:BP < 2× aparcamos AOT"). La decisión se tomó hace un
     * año y el AOT está publicado con 113× medidos, así que lo único que
     * seguía haciendo era gastar ~105 ms de CADA boot de CADA usuario para
     * escribir un número que ya nadie compara. Retirado con bench.c/.h. */

    (void) run_vm_once;  /* silenciar unused warning */
}

/* --- assert hook --------------------------------------------------- */
void vAssertCalled(const char *pcFileName, unsigned long ulLine) {
    /* Best-effort: registra el assert en el log y flushea a flash
     * ANTES de detener los IRQs. Si log_flush funciona, en el siguiente
     * arranque el comando LOG mostrará exactamente este ASSERT.
     * V7/H12 3.1, paso 4 — con dos núcleos, primero pico_fatal (el perro guardián armado: la placa se reinicia en
     * 250 ms; el log, en la RAM, porque el volcado ya no toca la flash) y sin `printf`: con las interrupciones apagadas
     * el cable no sale, y esperarlo sólo gastaría el plazo. */
    pico_fatal();
    log_printf("ASSERT %s:%lu", pcFileName, ulLine);
    log_flush();

    taskDISABLE_INTERRUPTS();
#if ( configNUMBER_OF_CORES == 1 )
    printf("[ASSERT] %s:%lu\n", pcFileName, ulLine);
#endif
    for (;;) {
        led_set(1); for (volatile int i = 0; i < 2000000; i++);
        led_set(0); for (volatile int i = 0; i < 2000000; i++);
    }
}

#if ( configNUMBER_OF_CORES > 1 )
/* V7/H12, etapa 3.1 — las tareas ociosas, DORMIDAS hasta la siguiente interrupción (el tick en el 0; el aviso
 * entre núcleos en el 1) en vez de girar: girar es ejecutar desde la flash sin parar, y la caché del XIP es de los dos
 * núcleos. */
void vApplicationIdleHook(void) { __wfi(); }
void vApplicationPassiveIdleHook(void) { __wfi(); }
#endif

void vApplicationMallocFailedHook(void) {
    pico_fatal();   /* V7/H12 3.1, paso 4 (ver vAssertCalled) */
    log_printf("MALLOC FAIL");
    log_flush();
#if ( configNUMBER_OF_CORES == 1 )
    printf("[MALLOC FAIL]\n");
#endif
    vAssertCalled(__FILE__, __LINE__);
}

void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName) {
    (void) xTask;
    pico_fatal();   /* V7/H12 3.1, paso 4 (ver vAssertCalled) */
    bpvm_log_set_enabled(1);   /* V7/H5 P2b.3: fatal → se registra aunque el log esté apagado (#423) */
    log_printf("STACK OVERFLOW task=%s", pcTaskName ? pcTaskName : "?");
    log_flush();
#if ( configNUMBER_OF_CORES == 1 )
    printf("[STACK OVERFLOW] task=%s\n", pcTaskName);
#endif
    vAssertCalled(__FILE__, __LINE__);
}

/* Buffers estáticos para idle/timer task (configSUPPORT_STATIC_ALLOCATION=1). */
static StaticTask_t s_idle_tcb;
static StackType_t  s_idle_stack[configMINIMAL_STACK_SIZE];
void vApplicationGetIdleTaskMemory(StaticTask_t **ppxTCB,
                                    StackType_t **ppxStack,
                                    uint32_t *pulStackSize) {
    *ppxTCB      = &s_idle_tcb;
    *ppxStack    = s_idle_stack;
    *pulStackSize = configMINIMAL_STACK_SIZE;
}

static StaticTask_t s_timer_tcb;
static StackType_t  s_timer_stack[configTIMER_TASK_STACK_DEPTH];
void vApplicationGetTimerTaskMemory(StaticTask_t **ppxTCB,
                                     StackType_t **ppxStack,
                                     uint32_t *pulStackSize) {
    *ppxTCB      = &s_timer_tcb;
    *ppxStack    = s_timer_stack;
    *pulStackSize = configTIMER_TASK_STACK_DEPTH;
}

#if ( configNUMBER_OF_CORES > 1 )
/* #153 — SMP necesita un idle "pasivo" por cada core extra (N-1). Con
 * static allocation hay que proveer su memoria igual que el idle/timer.
 * configNUMBER_OF_CORES-1 sets. */
static StaticTask_t s_passive_idle_tcb[ configNUMBER_OF_CORES - 1 ];
static StackType_t  s_passive_idle_stack[ configNUMBER_OF_CORES - 1 ]
                                        [ configMINIMAL_STACK_SIZE ];
void vApplicationGetPassiveIdleTaskMemory(StaticTask_t **ppxTCB,
                                          StackType_t **ppxStack,
                                          uint32_t *pulStackSize,
                                          BaseType_t xPassiveIdleTaskIndex) {
    *ppxTCB       = &s_passive_idle_tcb[ xPassiveIdleTaskIndex ];
    *ppxStack     =  s_passive_idle_stack[ xPassiveIdleTaskIndex ];
    *pulStackSize =  configMINIMAL_STACK_SIZE;
}
#endif

/* #353 — sink de diagnóstico de la VM: al log persistente, no al wire. */
static void diag_al_log(const char* linea) { log_printf("%s", linea); }

/* ===================== V8/H5 (22-oct): los dos firmwares de la imagen, P y M =====================
 * La imagen lleva dos firmwares completos, de los mismos fuentes (CMakeLists.txt, bp_memmap.ld): P, el de siempre, al
 * principio de la flash, y M —el código caliente de la VM y el cerrojo de FreeRTOS en la SRAM— en BPVM_IMAGEN_M_BASE.
 * Arranca P (el ROM sólo conoce ése) y, con PSRAM, pasa a M al empezar main(). Cada uno lleva su FIRMA en su zona 1 (la
 * sección .bp_firma, a 4 KB del principio): P lee la de M antes de saltar. La PAREJA es un número de la configuración
 * del build, el mismo en los dos: una M de otra compilación no se arranca.
 * Lo que sobrevive a un reinicio en la RAM (el log, las migas, la marca del fallo fatal: `.uninitialized_data`) está en
 * el mismo sitio en los dos —lo comprueba scripts/juntar_uf2.py al juntarlos—, y lo del salto va en los registros del
 * perro que no usa el SDK (scratch[0] y [1]). */
#if !defined(BPVM_PAREJA) || !defined(BPVM_IMAGEN_M_BASE)
#error "BPVM_PAREJA y BPVM_IMAGEN_M_BASE los pone CMakeLists.txt (V8/H5: la imagen con P y M)"
#endif
#include "hardware/structs/m33.h"
#define FIRMA_MAGIA   0x4D465042u   /* "BPFM" */
#define FIRMA_DESPL   0x1000u       /* bp_memmap.ld: .bp_firma, en ORIGIN(FLASH_BOOT) + 0x1000 */
#define IMAGEN_M_TAM  0x00100000u   /* M: de BPVM_IMAGEN_M_BASE a las particiones (0x10200000) */
typedef struct { uint32_t magia, pareja, imagen, reservado; } pico_firma_t;
#if defined(BPVM_IMAGEN_M)
#define IMAGEN_LETRA 'M'
#else
#define IMAGEN_LETRA 'P'
#endif
__attribute__((section(".bp_firma"), used))
static const pico_firma_t s_firma = { FIRMA_MAGIA, BPVM_PAREJA, (uint32_t) IMAGEN_LETRA, 0u };

#if !defined(BPVM_IMAGEN_M) && !defined(BPVM_PICO_BRINGUP)
/* Por qué P NO pasó a M habiendo PSRAM (NULL: no tocaba), para el log: un formato con hasta dos números, que se
 * escribe al anotarlo (main). Sin búfer estático: en la Pico 2 la SRAM es de la VM. */
static const char* s_salto_no = NULL;
static uint32_t s_salto_dato[2];
static void salto_no(const char* por_que, uint32_t a, uint32_t b) {
    s_salto_no = por_que;
    s_salto_dato[0] = a;
    s_salto_dato[1] = b;
}
/* El salto, al empezar main(). Con PSRAM —`psram=1` y una RP2350B, la misma condición con que se activa—, sin
 * `imagen=P` en el ENV (la vuelta atrás sin grabar), con una M que sea la pareja de este P, y si el salto de antes no se
 * quedó a medias. El ENV se puede leer ya: la vista es por XIP, sin FS. Antes de saltar, el perro (15 s, como el del
 * arranque): si M no llega al REPL, la placa se reinicia y P, al ver la marca, se queda (esa vez: el reinicio siguiente
 * lo vuelve a intentar). Y las interrupciones, todas apagadas: M tiene que encontrar la placa como al encenderla (aquí
 * aún no hay USB, ni planificador, ni segundo núcleo). */
static void pico_pasar_a_m(void) {
    if (watchdog_hw->scratch[0] == SALTO_MAGIA) {
        watchdog_hw->scratch[0] = 0u;
        if (watchdog_enable_caused_reboot()) {
            salto_no("M no llego al REPL la ultima vez (el perro reinicio la placa)", 0u, 0u);
            return;
        }
    }
    if (!bpvm_env_get_bool(board_env(), "psram", 0) || board_desc_package_sel_hw()) return;   /* sin PSRAM: P */
    char quiere[4];
    if (bpvm_env_get_exacto(board_env(), "imagen", quiere, sizeof quiere) == 1 && (quiere[0] == 'P' || quiere[0] == 'p')) {
        salto_no("el ENV dice imagen=P", 0u, 0u);
        return;
    }
    const pico_firma_t* f = (const pico_firma_t*) (uintptr_t) (BPVM_IMAGEN_M_BASE + FIRMA_DESPL);
    if (f->magia != FIRMA_MAGIA || f->imagen != (uint32_t) 'M') {
        salto_no("no hay una M en 0x%08lx", BPVM_IMAGEN_M_BASE, 0u);
        return;
    }
    if (f->pareja != BPVM_PAREJA) {
        salto_no("la M de la flash es de otra compilacion (pareja %08lx; la de P, %08lx)", f->pareja, BPVM_PAREJA);
        return;
    }
    const uint32_t* vt = (const uint32_t*) (uintptr_t) BPVM_IMAGEN_M_BASE;
    uint32_t sp = vt[0], pc = vt[1] & ~1u;
    if (sp < 0x20000000u || sp > 0x20082000u || pc < BPVM_IMAGEN_M_BASE || pc >= BPVM_IMAGEN_M_BASE + IMAGEN_M_TAM) {
        salto_no("la tabla de vectores de M no vale (pila %08lx, reset %08lx)", sp, pc);
        return;
    }
    watchdog_hw->scratch[1] = causa_reset_codigo();   /* ANTES de armar el perro: watchdog_enable cambia la respuesta */
    watchdog_hw->scratch[0] = SALTO_MAGIA;
    watchdog_enable(15000, true);
    m33_hw->nvic_icer[0] = 0xFFFFFFFFu;
    m33_hw->nvic_icer[1] = 0xFFFFFFFFu;
    m33_hw->nvic_icpr[0] = 0xFFFFFFFFu;
    m33_hw->nvic_icpr[1] = 0xFFFFFFFFu;
    /* La flash queda como la dejó el arranque normal (la traducción del XIP, en la identidad), y M empieza en su crt0
     * como si viniera del ROM: su tabla de vectores, su pila y su reset. */
    m33_hw->vtor = BPVM_IMAGEN_M_BASE;
    __asm volatile ("msr msp, %0\n\tbx %1" : : "r" (sp), "r" (pc | 1u) : "memory");
    __builtin_unreachable();
}
#endif

int main(void) {
#if defined(BPVM_PICO_BRINGUP) && BPVM_PICO_BRINGUP == 1
    /* #292 — bring-up nivel 1: el mínimo absoluto. Sólo USB y un bucle.
     * NADA de LED (en la Metro el pin 25 de PICO_DEFAULT_LED_PIN es la línea
     * del NeoPixel, no un LED), log, FS, board_desc, PSRAM ni scheduler.
     * Si esto no enumera, el problema no es nuestro software de arriba. */
    stdio_init_all();
    stdio_set_translate_crlf(&stdio_usb, false);
    for (unsigned i = 0; ; i++) {
        printf("bringup-1 vivo %u\n", i);
        sleep_ms(500);
    }
#else
#if !defined(BPVM_IMAGEN_M) && !defined(BPVM_PICO_BRINGUP)
    pico_pasar_a_m();   /* V8/H5: con PSRAM, a M (si salta, no vuelve) */
#endif
    led_init();
    stdio_init_all();
    /* CRÍTICO para el wire v1: el stdout del Pico SDK trae la traducción
     * CRLF ACTIVADA por defecto (PICO_STDIO_DEFAULT_CRLF=1), que inserta un
     * '\r' antes de cada '\n'. Es inocua para las líneas JSON y la salida de
     * RUN (el cliente descarta '\r'), pero CORROMPE el bulk binario: en un
     * GET, cada 0x0A del fichero se transmite como 0x0D 0x0A, el cliente lee
     * sólo los `bulk` bytes declarados y el fichero llega TRUNCADO (se destapó
     * al añadir ver/editar ficheros del device, #231). El protocolo es 8-bit
     * limpio y pone sus propios '\n' → desactivamos la traducción. */
    stdio_set_translate_crlf(&stdio_usb, false);

    /* Log persistente: carga el snapshot anterior antes de pisarlo con
     * mensajes del boot actual. */
    log_init();
    /* #439 — y que DIGA de dónde salió lo que trae. Leer una autopsia sin saber
     * si son las líneas de antes del cuelgue o las del arranque anterior es
     * exactamente el error que la ficha vino a quitar: la primera vez que el
     * log del P4 fallo, costo una vuelta entera de hipotesis. */
    log_printf(bpvm_log_origen_ram()
               ? "log: RAM SUPERVIVIENTE (lineas de ANTES del reset)"
               : "log: arranque en frio (cargado de flash)");
    /* #353 — y en cuanto hay log, se le desvía lo que dice la VM. En la Pico
     * NO es cosmético: el `_write` del SDK manda stderr al MISMO USB CDC que el
     * wire, y a diferencia de wire_v1_send_line no coge el mutex TX → podía
     * partir un frame JSON por la mitad. Al log, además, sobrevive al reset. */
    bpvm_diag_set_sink(diag_al_log);
    /* #355 — y el volcado del canal URGENTE. `log_printf` sólo escribe en RAM;
     * sin esto, todo lo anotado desde el último volcado se pierde si la placa se
     * cuelga — que es justo cuando hace falta. Con esto, los avisos que pueden ir
     * seguidos de una muerte (sin memoria, excepción sin handler, bloque
     * descarrilado) están en flash ANTES de que pase lo que sea. */
    bpvm_diag_set_flush(log_flush);
    log_printf("=== boot " __DATE__ " " __TIME__ " ===");
    /* La causa del reset ya la sabía el firmware (era un builtin de BP), pero no
     * la contaba al arrancar: distinguir "watchdog" de "power-on" es gratis y
     * ahorra media investigación. #466 (resto, V7): con la MISMA función que
     * resetCause — aquí se leía watchdog_caused_reboot() a secas, y un RESET
     * pedido por el wire (watchdog_reboot) salía en el log como "WATCHDOG". */
    log_printf("boot: causa del reset = %s", pico_pico_reset_cause_impl());
    /* V8/H5 — y qué firmware de la imagen es éste (y, si hay PSRAM y es P, por qué no pasó a M). */
#if defined(BPVM_IMAGEN_M)
    log_printf("boot: imagen M (la VM caliente en la SRAM), pasada por P");
#elif !defined(BPVM_PICO_BRINGUP)
    if (s_salto_no != NULL) {
        char nota[112];
        snprintf(nota, sizeof nota, s_salto_no, (unsigned long) s_salto_dato[0], (unsigned long) s_salto_dato[1]);
        log_printf("boot: imagen P (el codigo en la flash); no paso a M: %s", nota);
    } else {
        log_printf("boot: imagen P (el codigo en la flash)");
    }
#endif
    /* V7/H12, etapa 3.1 — las marcas del arranque ANTERIOR (una por núcleo; ver s_arranque): dónde estaba cada núcleo
     * cuando se reinició. Después, las de éste, desde cero. */
    if (s_arranque[0] == ARRANQUE_MAGIA)
        log_printf("boot: el arranque anterior llego, en el nucleo 0, al paso 0x%02lx; en el 1, al 0x%02lx",
                   (unsigned long) s_arranque[1], (unsigned long) s_arranque[2]);
    s_arranque[0] = ARRANQUE_MAGIA;
    s_arranque[1] = 0u;
    s_arranque[2] = 0u;
    pico_marca_arranque(0x01);
    fatal_mirar_arranque();   /* paso 4: ¿acabó el anterior en un fallo fatal? */

    /* Conecta los backends de HW reales (Pico SDK) a los builtins de
     * la VM. Sin esto los handlers caen al stub con logging. */
    bpvm_gpio_set_backend(&s_pico_gpio_backend);
    bpvm_i2c_set_backend(&s_pico_i2c_backend);
    bpvm_spi_set_backend(&s_pico_spi_backend);
    bpvm_uart_set_backend(&s_pico_uart_backend);
    bpvm_pulse_set_backend(&s_pico_pulse_backend);
    bpvm_pwm_set_backend(&s_pico_pwm_backend);
    /* V7/H4 — la tabla de ESTE micro, leída del SILICIO (#549, 24-sep). Estaba escrita con
     * `board_desc()->variant`, pero aquí, en `main()`, el descriptor aún no existe: lo llena
     * `board_desc_early_init()` en la primera línea de `vm_task`, que corre DESPUÉS. `variant` valía 0,
     * y las DOS placas se quedaban con la tabla de la A: la Metro decía «rp2350a, QFN-60, 30 GPIO» en el
     * INFO y en `Machine`, y rechazaba todo pin ≥ 30 —su SD (34–40): «el pin 34 no existe en rp2350a»—
     * desde H4 P1 (22-sep), que se verificó sólo en la Pico 2. */
    bpvm_caps_set(board_desc_package_sel_hw() ? &s_rp_caps_a : &s_rp_caps_b);
    bpvm_breadcrumb_attach(s_rp_migas, 20u);   /* V7/H4 (#487): las migas, en RAM que sobrevive al reset */
    bpvm_machine_set_backend(&s_pico_pico_backend);
    bpvm_adc_set_backend(&s_pico_adc_backend);
    bpvm_wdt_set_backend(&s_pico_wdt_backend);
    bpvm_neopixel_set_backend(&s_pico_neopixel_backend);   /* H7.4 */
    fs_register_bpvm();                                    /* #247 — file I/O desde BP */
    /* Rtc en Pico usa el stub portable (bpvm_platform_now_ms + offset).
     * Cuando reset, el offset = 0 → epochSec devuelve segundos desde
     * boot. El IDE envía TIME <epochsec> al conectar y el comando
     * del REPL llama a bpvm_rtc_set_now_ms — a partir de ahí el reloj
     * está calibrado. */

#if defined(BPVM_PICO_BRINGUP) && BPVM_PICO_BRINGUP == 2
    /* #292 — nivel 2: todo lo de main() (led + stdio + log_init + backends) y
     * PARA. log_init() ya toca flash (su sector propio), así que este nivel
     * distingue "la flash mata el boot" de "el FS mata el boot". No arranca el
     * scheduler: sin core 1 no hay multicore_lockout, y fs_init() se colgaría. */
    for (unsigned i = 0; ; i++) {
        printf("bringup-2 vivo %u (led+stdio+log_init+backends OK)\n", i);
        sleep_ms(500);
    }
#endif
    /* ===== H9: subida escalonada (unificación 19-jul) — el BOOT 1 de la Pico, AQUÍ =====
     * V7/H12, etapa 3.1 — antes del planificador (estaba en la primera línea de vm_task): el sondeo JEDEC saca la flash
     * del XIP con sólo las interrupciones de ESTE núcleo apagadas, y la PSRAM reconfigura el QMI, que comparte con la
     * flash; con dos núcleos, el otro estaría ejecutando desde la flash en ese momento. Aquí sólo vive el núcleo 0.
     * 0) Identidad en el SUELO: variante (PACKAGE_SEL) + flash real (JEDEC). Hardware puro — sin FS, sin env. */
    board_desc_early_init();
    /* Env de la ZONA 2, por XIP (sin copia y sin FS): la verdad de la placa. V7/H10: la vista común, con la cintura de
     * la Pico registrada antes de la primera lectura. */
    board_mgr_pico_familia();
    /* PSRAM conducida por el env (`psram=1` ∧ RP2350B → CS=GPIO47), ANTES de
     * elegir el heap — "distribuir la memoria pronto" (Eduardo, H9). */
    board_desc_psram_from_env(bpvm_env_get_bool(board_env(), "psram", 0));
    pico_marca_arranque(0x02);
#if ( configNUMBER_OF_CORES > 1 )
    /* V7/H12, etapa 3.1 — `vm.cores=1`: todo en el núcleo 0 (la vuelta atrás sin grabar; ver pico_tarea_nucleos). */
    s_un_nucleo = (bpvm_env_get_long(board_env(), "vm.cores", 2) == 1);
    log_printf("boot: imagen de DOS nucleos%s", s_un_nucleo ? "; vm.cores=1: todas las tareas, en el nucleo 0" : "");
    pico_flash_lock_prepara();   /* el mutex de la ventana, antes de que haya dos núcleos que escriban */
#endif

    /* #354 — el handle se GUARDA (antes se tiraba con NULL). Sin él no se le
     * puede preguntar su marca de agua desde la task de comms, que es la que
     * responde al INFO. Es la unica razon del cambio: diagnostico. */
    BaseType_t r = xTaskCreate(vm_task, "vm_task", 4096, NULL,
                                tskIDLE_PRIORITY + 2, &g_vm_task);
    if (r == pdPASS) pico_tarea_nucleos(g_vm_task);
    pico_marca_arranque(0x03);
    if (r != pdPASS) {
        log_printf("xTaskCreate(vm_task) FAILED");
        log_flush();
        led_set(1);
        for (;;) {}
    }

#ifdef BPVM_PICO_BOOT_LED
    /* #153 bring-up: LED ON justo antes de arrancar el scheduler (que en
     * dual-core lanza el core 1). vm_task lo apaga al llegar al REPL.
     * LED fijo encendido tras flashear = boot colgado entre aquí y el
     * REPL (scheduler/core1). LED apagado = boot OK. */
    led_set(1);
#endif
#if ( configNUMBER_OF_CORES > 1 )
    /* V7/H12, etapa 3.1 — EL PERRO GUARDIÁN DEL ARRANQUE (sin sonda): si el arranque de dos núcleos se cuelga antes del
     * REPL, la placa se reinicia sola y el arranque siguiente cuenta en el log hasta dónde llegó cada núcleo (las
     * marcas). Lo apaga el REPL al llegar (pico_arranque_completo). 15 s (el tope del perro son 16,7): el arranque
     * normal tarda menos de uno, y el que instala la stdlib en /lib, unos pocos. */
    watchdog_enable(15000, true);
#endif
    pico_marca_arranque(0x04);
    vTaskStartScheduler();
    for (;;) {}
#endif  /* BPVM_PICO_BRINGUP == 1 */
    return 0;
}




/* ══════════════════════════════════════════════════════════════════════════
 * #440 — LA FRONTERA, QUE HASTA HOY VIVIA EN UN COMENTARIO.
 *
 * El reparto de esta placa es: `malloc` crece desde `end` hacia arriba y el
 * bloque de la VM ocupa el techo, con `VM_SRAM_MALLOC_MARGIN` de hueco entre
 * los dos. El comentario de `vm_sram_region()` decia que "crecen el uno hacia
 * el otro con todo el hueco de por medio" — pero esa comprobacion se hace UNA
 * VEZ, en el arranque. Nada impedia que `malloc` siguiera creciendo despues:
 * el `_sbrk` del SDK se limita en `__StackLimit`, que esta MUY por encima del
 * bloque de la VM.
 *
 * Y eso es lo que paso el 28-ago: la tabla de handles pidio 32 KB, el heap de
 * `malloc` cruzo el margen y `_malloc_r` acabo escribiendo DENTRO del codigo de
 * un modulo cargado. Sintoma: `opcode 0x43 desconocido`. Lo pillo el MPU en la
 * primera ejecucion, con el PC apuntando a `_malloc_r`.
 *
 * `_sbrk` es `__weak` en el SDK, asi que se sustituye: el techo pasa a ser la
 * base del bloque de la VM. Cruzarla deja de ser posible; `malloc` devuelve
 * NULL —que desde #448 ya no mata— y la VM lanza su OOM ATRAPABLE.
 *
 * ⚠️ Si el heap de la VM se fue a la PSRAM (Metro), `s_vm_buffer` apunta fuera
 * de la SRAM y no sirve de techo: ahi se usa `__StackLimit`, como siempre. Y
 * antes de que el arranque fije el bloque, tambien. */
static char* sbrk_techo(void) {
    extern char end;
    extern char __StackLimit;
    /* El techo: la base del bloque de la VM si esta en SRAM; si no, el de
     * siempre. La comparacion con __StackLimit es la que descarta la PSRAM. */
    char* techo = &__StackLimit;
    if (s_vm_buffer != NULL && (char*) s_vm_buffer < techo
                            && (char*) s_vm_buffer > &end)
        techo = (char*) s_vm_buffer;
    return techo;
}

static char* s_sbrk_max = 0;   /* V7/H7: lo más alto que ha llegado malloc (bpvm_pico_mem_log) */

void* _sbrk(int incr);
void* _sbrk(int incr) {
    extern char end;
    static char* heap_end = 0;
    if (heap_end == 0) heap_end = &end;

    char* prev = heap_end;
    char* next = heap_end + incr;
    if (next > sbrk_techo()) return (void*) -1;   /* -> malloc devuelve NULL */
    heap_end = next;
    if (next > s_sbrk_max) s_sbrk_max = next;
    return (void*) prev;
}

/* V7/H7 (30-sep) — EL MARGEN, MEDIDO. Los 64 KB de `VM_SRAM_MALLOC_MARGIN` y los
 * 32 KB del heap de FreeRTOS son números puestos a mano; hasta hoy la Pico no
 * decía cuánto de ellos se llega a usar (la línea `mem:` sólo existía en la
 * ESP32; la lee `tools/medir_margen.py`). Se emite tras cada RUN, antes de soltar
 * la VM —el momento de más memoria—, con las dos marcas de agua:
 *  · malloc: lo más alto que ha llegado `sbrk` desde `end` (el newlib no devuelve
 *    memoria por debajo de 128 KB, así que lo que se ha pedido una vez se queda
 *    pedido: ESE es el consumo que tiene que caber en el margen), y lo que hay
 *    en uso ahora (si crece de un RUN a otro, es una fuga);
 *  · el heap de FreeRTOS (`ucHeap`): libre ahora y su mínimo histórico. Ahí van
 *    las PILAS de las tareas de la plataforma —la de la VM, la de `io` y, con
 *    SMP, las de los workers; los hilos BP no son tareas—. La del ejecutor de un
 *    nativo NO: sale de malloc (platform_freertos.c), y cuenta en el margen. */
void bpvm_pico_mem_log(void) {
    extern char end;
    struct mallinfo mi = mallinfo();
    unsigned maximo = s_sbrk_max ? (unsigned) (s_sbrk_max - &end) : 0u;
    log_printf("mem: malloc en uso %u B | MAXIMO %u B de %u | heap RTOS libre %u B de %u, MINIMO HISTORICO %u B",
               (unsigned) mi.uordblks, maximo, (unsigned) (sbrk_techo() - &end),
               (unsigned) xPortGetFreeHeapSize(), (unsigned) configTOTAL_HEAP_SIZE,
               (unsigned) xPortGetMinimumEverFreeHeapSize());
}

/* ══════════════════════════════════════════════════════════════════════════
 * #440 — EL MPU COMO TESTIGO: quién escribe en el código de un módulo.
 *
 * El síntoma es que el código de `Json` aparece PISADO en ejecución (a
 * `Json+3754` hay un `"Core"` donde el `.mod` tiene un `ENTER`). Saber QUÉ pasa
 * ya lo sabemos; falta QUIÉN lo escribe, y eso no se deduce leyendo: se pilla
 * en el acto.
 *
 * El Cortex-M33 tiene MPU y aquí está libre — ni FreeRTOS (sin
 * `portUSING_MPU_WRAPPERS`) ni el SDK lo tocan. Se marca el código de cada
 * módulo como SÓLO LECTURA y la primera escritura levanta un DACCVIOL, que el
 * manejador de #447 ya cuenta con su `PC` y su `MMFAR`. El `PC` es el culpable.
 *
 * ⚠️ POR QUÉ SÓLO EL CÓDIGO, y no "los módulos" (lo vio Eduardo). El reparto en
 * memoria es `[ext-table][data][code]` POR MÓDULO, así que en el bloque queda
 * intercalado:
 *
 *     [JsonDemo: ext|data|CODE][Json: ext|data|CODE][Core: ext|data|CODE][heap…]
 *
 * El `data` son las ESTÁTICAS del módulo y se escriben con `SET_GLOBAL` todo el
 * rato. Una región que cubriera "el módulo" saltaría con cada escritura
 * legítima a una global. De ahí una región por módulo y sólo sobre
 * `[code_start, code_start+code_size)`.
 *
 * CUÁNDO se arma: DESPUÉS de enlazar, porque el enlace escribe en el código (el
 * fixup de `eh_class` va a `code_start + code_off`). `bpvm_link_all` escribe
 * valores resueltos absolutos, o sea que es idempotente y se puede llamar antes
 * a mano sin romper el que hace `bpvm_run`.
 *
 * Andamio de diagnóstico: va detrás del ENV `mpu=1` y por defecto NO se arma.
 * Una región mal calculada tumbaría una placa buena con un falso positivo, y
 * eso es peor que el bug que persigue. */

/* Registros del MPU (ARMv8-M). Se tocan a pelo porque el CMSIS que trae el SDK
 * es el stub del RP2040 y declara `__MPU_PRESENT 0`, que no aplica al M33. */
#define MPU_TYPE_ADDR   0xE000ED90u
#define MPU_CTRL_ADDR   0xE000ED94u
#define MPU_RNR_ADDR    0xE000ED98u
#define MPU_RBAR_ADDR   0xE000ED9Cu
#define MPU_RLAR_ADDR   0xE000EDA0u
#define MPU_MAIR0_ADDR  0xE000EDC0u

static int s_mpu_armado = 0;   /* se intentó armar (con dos núcleos, lo que dice si hay que desarmar) */

/* Cuántas regiones tiene ESTE chip. Se lee, no se supone. */
static unsigned mpu_regiones(void) {
    volatile uint32_t* t = (volatile uint32_t*) MPU_TYPE_ADDR;
    return (unsigned) ((*t >> 8) & 0xFFu);
}

/* Apaga el MPU del núcleo que lo ejecuta (sus registros están en SU bus privado). */
static void mpu_apagar_aqui(void) {
    volatile uint32_t* ctrl = (volatile uint32_t*) MPU_CTRL_ADDR;
    volatile uint32_t* rnr  = (volatile uint32_t*) MPU_RNR_ADDR;
    volatile uint32_t* rlar = (volatile uint32_t*) MPU_RLAR_ADDR;
    __asm volatile ("dsb");
    *ctrl = 0u;
    /* ⚠️ APAGAR CTRL NO BASTA, Y ESO COSTO UN FALSO POSITIVO (29-ago).
     *
     * Antes esto era sólo `*ctrl = 0`. Las regiones se quedaban CONFIGURADAS y
     * con su bit EN a 1, así que la siguiente ejecución heredaba las del
     * programa anterior. Con `SyncListDiag` (4 módulos) se armaban 4 regiones;
     * al correr después `ThreadFieldTest` (2 módulos) se reconfiguraban la 0 y
     * la 1 — y las regiones 2 y 3 seguían VIVAS, prohibiendo escribir donde
     * antes estaban `Collections` y `Str` y ahora está el HEAP. DACCVIOL en
     * 0x20027260, fuera de las dos regiones que el log decía. Un programa sano
     * muerto por la basura del anterior.
     *
     * Se apagan TODAS, no `usadas`: el número de regiones de la vez anterior no
     * se sabe aquí, y de todas formas apagar una que ya está apagada es gratis. */
    unsigned max = mpu_regiones();
    for (unsigned r = 0; r < max; r++) {
        *rnr  = r;
        *rlar = 0u;              /* EN = 0 */
    }
    __asm volatile ("dsb" ::: "memory");
    __asm volatile ("isb");
}

/* Arma el MPU del núcleo que lo ejecuta con las regiones ya calculadas (siempre desde limpio: ver mpu_apagar_aqui). */
static void mpu_poner_aqui(const uint32_t* rbar, const uint32_t* rlar, unsigned usadas) {
    volatile uint32_t* ctrl  = (volatile uint32_t*) MPU_CTRL_ADDR;
    volatile uint32_t* rnr   = (volatile uint32_t*) MPU_RNR_ADDR;
    volatile uint32_t* rbarp = (volatile uint32_t*) MPU_RBAR_ADDR;
    volatile uint32_t* rlarp = (volatile uint32_t*) MPU_RLAR_ADDR;
    volatile uint32_t* mair0 = (volatile uint32_t*) MPU_MAIR0_ADDR;
    mpu_apagar_aqui();
    /* attr0 = Normal, write-back read/write-allocate. Sin esto la región sería
     * Device-nGnRnE y el código NO SE PODRIA EJECUTAR desde ella. */
    *mair0 = 0x000000FFu;
    for (unsigned r = 0; r < usadas; r++) {
        *rnr   = r;
        *rbarp = rbar[r];
        *rlarp = rlar[r];
    }
    __asm volatile ("dsb");
    /* ENABLE | PRIVDEFENA: fuera de las regiones, los permisos de siempre. Sin
     * PRIVDEFENA todo lo demas quedaria prohibido y la placa moriria al
     * instante. */
    *ctrl = (1u << 0) | (1u << 2);
    __asm volatile ("dsb" ::: "memory");
    __asm volatile ("isb");
}

#if ( configNUMBER_OF_CORES > 1 )
/* V7/H12, etapa 3.1, paso 7 — EL MPU ES DE CADA NÚCLEO, y con dos una tarea pasa de uno a otro: armarlo sólo en el
 * núcleo que enlaza dejaba el código sin proteger la mitad del tiempo (y desarmarlo sólo en uno, regiones vivas en el
 * otro). Lo aplica en cada núcleo una tarea anclada a él, que hace eso y se va; se espera a las dos (con tope: si una
 * no llega, el log lo dice). Sólo con `mpu=1` (desarmar sin haber armado no crea nada). */
static struct { const uint32_t* rbar; const uint32_t* rlar; unsigned usadas; } s_mpu_encargo;
static SemaphoreHandle_t s_mpu_hecho = NULL;

static void mpu_tarea(void* p) {
    (void) p;
    if (s_mpu_encargo.usadas) mpu_poner_aqui(s_mpu_encargo.rbar, s_mpu_encargo.rlar, s_mpu_encargo.usadas);
    else                      mpu_apagar_aqui();
    xSemaphoreGive(s_mpu_hecho);
    vTaskDelete(NULL);
}

static void mpu_aplicar(const uint32_t* rbar, const uint32_t* rlar, unsigned usadas) {
    if (s_mpu_hecho == NULL) s_mpu_hecho = xSemaphoreCreateCounting(2, 0);
    if (s_mpu_hecho == NULL) { log_printf("mpu: sin semaforo: NO se toca el MPU"); return; }
    s_mpu_encargo.rbar = rbar; s_mpu_encargo.rlar = rlar; s_mpu_encargo.usadas = usadas;
    int creadas = 0, hechas = 0;
    for (UBaseType_t c = 0; c < 2u; c++)
        if (xTaskCreateAffinitySet(mpu_tarea, "mpu", configMINIMAL_STACK_SIZE, NULL, configMAX_PRIORITIES - 1,
                                   (UBaseType_t) 1u << c, NULL) == pdPASS)
            creadas++;
    for (int k = 0; k < creadas; k++)
        if (xSemaphoreTake(s_mpu_hecho, pdMS_TO_TICKS(1000)) == pdTRUE) hechas++;
    if (hechas < 2)
        log_printf("mpu: OJO, %s en %d de los 2 nucleos", usadas ? "armado" : "desarmado", hechas);
}
#else
static void mpu_aplicar(const uint32_t* rbar, const uint32_t* rlar, unsigned usadas) {
    if (usadas) mpu_poner_aqui(rbar, rlar, usadas);
    else        mpu_apagar_aqui();
}
#endif

void bpvm_pico_mpu_desarmar(void) {
    /* Nótese que con UN núcleo no hay guarda `if (!s_mpu_armado) return;`: lo que
     * hay que limpiar es el estado que quedó de OTRA ejecución, y apagar cuesta
     * unas escrituras. Con dos, desarmar es crear dos tareas: sólo si se armó (y
     * armar empieza siempre desde limpio, en los dos). */
#if ( configNUMBER_OF_CORES > 1 )
    if (!s_mpu_armado) return;
#endif
    mpu_aplicar(NULL, NULL, 0u);
    s_mpu_armado = 0;
}

#define MPU_REGIONES_TOPE 16u   /* las que se calculan como mucho (la RP2350 tiene 8 por núcleo; se lee) */

/* Protege el CÓDIGO de cada módulo cargado. `base` es vm->memory (las
 * direcciones de la VM son offsets sobre él). */
void bpvm_pico_mpu_armar(const uint8_t* base, const bpvm_module_t* mods, int n) {
    unsigned max = mpu_regiones();
    if (max == 0u) { log_printf("mpu: este chip no declara regiones — no se arma"); return; }
    if (max > MPU_REGIONES_TOPE) max = MPU_REGIONES_TOPE;
    static uint32_t rbar[MPU_REGIONES_TOPE], rlar[MPU_REGIONES_TOPE];   /* las lee la tarea de cada núcleo */

    unsigned usadas = 0;
    for (int i = 0; i < n && usadas < max; i++) {
        /* Alineación de 32 B, y REDONDEANDO HACIA DENTRO: la base sube y el
         * tope baja. Perder 31 bytes en cada extremo no importa —lo que se
         * persigue es una escritura de kilobytes— y a cambio se garantiza que
         * la región no roza ni el `data` de este módulo ni el `ext` del
         * siguiente. Un falso positivo aquí costaría más que el bug. */
        uint32_t ini = ((uint32_t)(uintptr_t) base + mods[i].code_start + 31u) & ~31u;
        uint32_t fin = ((uint32_t)(uintptr_t) base + mods[i].code_start
                        + mods[i].code_size) & ~31u;
        if (fin <= ini + 32u) continue;   /* código minúsculo: no cabe región */

        /* RBAR: BASE[31:5] | SH=0 | AP=10 (RO, privilegiado) | XN=0 (ejecutable) */
        rbar[usadas] = (ini & ~31u) | (2u << 1);
        /* RLAR: LIMIT[31:5] (inclusivo) | AttrIndx=0 | EN=1 */
        rlar[usadas] = ((fin - 32u) & ~31u) | 1u;
        log_printf("mpu: region %u = %s code [%08lX,%08lX) SOLO LECTURA",
                   usadas, mods[i].name, (unsigned long) ini, (unsigned long) fin);
        usadas++;
    }
    s_mpu_armado = 1;   /* desde aquí, desarmar limpia (con dos núcleos, en los dos) */
    if (usadas == 0u) { mpu_aplicar(NULL, NULL, 0u); log_printf("mpu: nada que proteger"); return; }
    if ((unsigned) n > max)
        log_printf("mpu: OJO, %d modulos y solo %u regiones — los ultimos SIN proteger",
                   n, max);

    mpu_aplicar(rbar, rlar, usadas);
    log_printf("mpu: ARMADO (%u de %u regiones%s) — una escritura al codigo dara DACCVIOL",
               usadas, max, configNUMBER_OF_CORES > 1 ? ", en los dos nucleos" : "");
}

/* #447 — el panic, contado en el log en vez de por un cable que nadie lee.
 *
 * El `panic()` del SDK escribe "*** PANIC ***" + el motivo por stdout. En esta
 * placa stdout ES el wire, asi que el IDE recibe esos bytes en medio del
 * protocolo y los descarta: el motivo existe y se pierde. Con
 * PICO_PANIC_FUNCTION el SDK llama aqui y el motivo acaba en el log de flash,
 * que sobrevive al reset.
 *
 * Y el motivo importa: los panic del SDK vienen con texto ("Hard assert at
 * ...", "Mutex not owned", ...) y ese texto suele nombrar el bug directamente.
 * Sin el, un panic y un bucle infinito se ven igual desde fuera. */
void __attribute__((noreturn)) bpvm_pico_panic(const char* fmt, ...);
void __attribute__((noreturn)) bpvm_pico_panic(const char* fmt, ...) {
    char msg[192];
    if (fmt) {
        va_list ap; va_start(ap, fmt);
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
    } else {
        msg[0] = '\0';
    }
    pico_fatal();   /* V7/H12 3.1, paso 4 (ver vAssertCalled) */
    log_printf("PANIC: %s", msg[0] ? msg : "(sin mensaje)");
    log_flush();
    for (;;) { __asm volatile ("bkpt #0"); }
}

/* ══════════════════════════════════════════════════════════════════════════
 * #447 — QUE EL CUELGUE HABLE: manejador de fallos del Cortex-M33.
 *
 * El SDK de la Pico deja `isr_hardfault` como un bucle infinito: ante un fallo
 * de bus, de memoria o de uso, la placa se para EN SECO. Sin print, sin código
 * de salida y sin nada en el log — que es exactamente el sintoma que teniamos
 * el 28-ago en seis samples de la bateria de V4 (`stacktrace`, `MemT4b_ReadOnly`,
 * `MemT5_Gc`, `synclisttest`, `synctest`, `PropLongTest`): cuelgue mudo, y los
 * mismos programas verdes en el host.
 *
 * Y el silencio no es neutral: sin esto, un HardFault y un bucle infinito de BP
 * se ven EXACTAMENTE IGUAL desde fuera, asi que ni siquiera sabiamos en cual de
 * los dos mundos estabamos.
 *
 * V7/H5 P2b.3 (27-sep) — el INFORME ya no vive aqui: esta en el comun
 * (src/bpvm_fallo_cm33.c), que comparte con las STM32 —que seguian con el bucle
 * mudo de CubeMX— y que ademas dice STKOF (el limite de pila de la tarea: el
 * desborde de un ejecutor de natives), STKERR/UNSTKERR, la tarea en curso y su
 * pila con su limite. Aqui queda lo que es de la Pico: el envoltorio. */
#include "bpvm_fallo_cm33.h"

/* El wrapper elige la pila donde el hardware apilo el frame (MSP o PSP, segun el
 * bit 2 del EXC_RETURN) y salta al reporte con ese puntero en r0 — que es
 * justo el primer argumento — y el EXC_RETURN en r1, el segundo. Es `naked`
 * porque cualquier prologo del compilador pisaria los registros que hay que leer.
 *
 * Un solo manejador basta: en Cortex-M33 los fallos configurables (memoria,
 * bus, uso) vienen DESHABILITADOS de fabrica y escalan a HardFault, asi que
 * todos pasan por aqui. El desglose de cual fue lo da el CFSR. */
void bpvm_pico_fault_hard(struct bpvm_fault_frame* f, uint32_t exc_return);
void bpvm_pico_fault_hard(struct bpvm_fault_frame* f, uint32_t exc_return) {
    pico_fatal();   /* V7/H12 3.1, paso 4 (ver vAssertCalled): con dos núcleos, el informe se queda en la RAM */
    bpvm_cm33_fallo_informe(f, exc_return, "HardFault");
}

void isr_hardfault(void) __attribute__((naked));
void isr_hardfault(void) {
    __asm volatile (
        "tst   lr, #4                  \n"
        "ite   eq                      \n"
        "mrseq r0, msp                 \n"
        "mrsne r0, psp                 \n"
        "mov   r1, lr                  \n"
        "b     bpvm_pico_fault_hard    \n"
    );
}
