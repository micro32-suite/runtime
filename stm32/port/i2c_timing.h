/*
 * i2c_timing.h — V9 #885: el registro de tiempos (TIMINGR) del I2C de la STM32 para una velocidad.
 *
 * El periférico es el «v2» de ST (U5, L4, G4, H7…) y sus tiempos se le dan hechos, en unidades de su reloj; hasta V9 iba
 * un valor fijo, el de CubeMX para 100 kHz, y la velocidad pedida se ignoraba en silencio. Aquí se calculan (RM0456, I2C,
 * «I2C timings»): lo que dura cada parte del reloj, con las reglas de cada modo.
 *
 *   PRESC [31:28] · SCLDEL [23:20] · SDADEL [19:16] · SCLH [15:8] · SCLL [7:0]     tPRESC = (PRESC + 1) / f
 *   bajo = (SCLL + 1) · tPRESC     alto = (SCLH + 1) · tPRESC
 *   periodo = bajo + alto + lo que tarda el periférico en ver cada flanco (su filtro, 50 ns como poco, y 2 relojes: dos veces)
 *
 * Con esa espera por lo bajo, la velocidad no pasa NUNCA de la pedida (es lo que hace CubeMX); con las resistencias y los
 * cables de verdad, la línea tarda en subir y va algo menos: a 400 kHz, unos 350. El reparto, 60 % bajo y 40 % alto.
 * Para 100 kHz con el reloj a 160 MHz da, bit a bit, el valor de antes (0x30909DEC).
 *
 * Es puro a propósito: lo prueba el PC (test/test_bus.c), sin placa.
 */
#ifndef BPVM_STM32_I2C_TIMING_H
#define BPVM_STM32_I2C_TIMING_H

#include <stdint.h>

/* El TIMINGR para `baud` (Hz) con el reloj del periférico a `f` (Hz). Más de 1 MHz es 1 MHz (Fast-mode Plus, el techo del
 * periférico); una velocidad que no es ninguna (0 o menos), 100 kHz; una más lenta de lo que cabe en el registro, la más
 * lenta que cabe. */
static uint32_t stm32_i2c_timing(uint32_t f, int baud) {
    uint64_t reloj, periodo, fijo, bajo, alto, su, hd;   /* en picosegundos: 160 MHz son 6250 exactos */
    uint32_t presc;
    if (f == 0) f = 160000000u;
    if (baud <= 0) baud = 100000;
    if (baud > 1000000) baud = 1000000;
    reloj   = 1000000000000ull / f;
    periodo = 1000000000000ull / (uint32_t) baud;
    fijo    = 2u * 50000u + 4u * reloj;
    if (periodo < fijo + 2u * reloj) periodo = fijo + 2u * reloj;
    bajo = (periodo - fijo) * 60u / 100u;
    alto = (periodo - fijo) - bajo;
    /* el dato, preparado antes del flanco de subida (con lo que tarda la línea en subir) y sujeto tras el de bajada */
    if (baud <= 100000)      { su = 250000; hd = 0; }
    else if (baud <= 400000) { su = 400000; hd = 250000; }
    else                     { su = 170000; hd = 37500; }
    for (presc = 0; presc < 16u; presc++) {
        uint64_t t = (presc + 1u) * reloj;
        uint64_t scll = (bajo + t - 1u) / t, sclh = (alto + t - 1u) / t, scldel = (su + t - 1u) / t, sdadel = hd / t;
        if (presc == 15u) {   /* el último: lo que no quepa, al tope */
            if (scll > 256u) scll = 256u;
            if (sclh > 256u) sclh = 256u;
            if (scldel > 16u) scldel = 16u;
            if (sdadel > 15u) sdadel = 15u;
        }
        if (scll <= 256u && sclh <= 256u && scldel <= 16u && sdadel <= 15u) {
            return (presc << 28) | ((uint32_t) (scldel - 1u) << 20) | ((uint32_t) sdadel << 16)
                 | ((uint32_t) (sclh - 1u) << 8) | (uint32_t) (scll - 1u);
        }
    }
    return 0;   /* no se llega: el último siempre cabe */
}

#endif /* BPVM_STM32_I2C_TIMING_H */
