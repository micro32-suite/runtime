/*
 * hw_esp32.h — registro de los backends de HW del ESP32-S3 (H4.5+).
 *
 * La VM core llama a las fachadas bpvm_gpio_ / bpvm_i2c_ / ... que
 * delegan en un backend de punteros a función registrable. Aquí
 * registramos las implementaciones ESP-IDF al boot. Por ahora: GPIO.
 * (I2C, SPI, UART... se irán añadiendo igual.)
 */
#ifndef BPVM_ESP32_HW_H
#define BPVM_ESP32_HW_H

#ifdef __cplusplus
extern "C" {
#endif

/* Registra todos los backends de HW disponibles para ESP32-S3.
 * Llamar una vez al arranque (tras bpvm/fs init, antes del REPL). */
void esp32_hw_register(void);

/* paso 4 cierre — causa del último reset (esp_reset_reason → string). La
 * comparten el backend del S3 (gpio_esp32.c) y el del P4 (p4_board_id.c). */
const char* esp32_reset_cause(void);

/* V8 #784 — la frecuencia de la CPU, la que lleva de verdad (en Hz), y cambiarla (en MHz: 1 si quedó en esa, 0 si el
 * chip no la da). Las comparten el backend de la familia (gpio_esp32.c), el del P4 (p4_board_id.c) y el INFO. */
int esp32_cpu_freq_hz(void);
int esp32_set_cpu_freq_mhz(int mhz);

/* V8 #826 — la temperatura del chip, en °C, con su sensor (0 si no arranca). La comparten el backend de la familia
 * (gpio_esp32.c) y el del P4 (p4_board_id.c); el INFO la lee por la fachada (Machine.tempC). */
float esp32_temp_c(void);

/* V7 #669 — el bus del IDF de un I2C ABIERTO por la cintura (o NULL): para quien lo comparte por el árbitro de G4 —el
 * táctil de la P4 se engancha como el firmware (bpvm_i2c_abrir) y pone en él su dispositivo; el IDF reparte las
 * transacciones de todos—. Es un i2c_master_bus_handle_t (declarado así para no arrastrar driver/i2c_master.h). */
struct i2c_master_bus_t* esp32_i2c_bus_handle(int bus);

/* V9 #902 — tras una operación del IDF que nadie contestó en ese bus: limpia lo que deja pendiente, que si no la
 * siguiente da por hecha sin estarlo (gpio_esp32.c). Quien habla por el bus del IDF —el táctil y el códec de la P4—, con
 * el turno tomado (bpvm_bus_tomar), y esto si falla. */
void esp32_i2c_tras_un_no(int bus);

#ifdef __cplusplus
}
#endif

#endif /* BPVM_ESP32_HW_H */
