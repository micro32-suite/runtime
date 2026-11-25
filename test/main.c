/*
 * test/main.c — CLI para la VM C. Equivalente del bpgenvm de Java a
 * efectos de smoke-testing.
 *
 * Uso:
 *   bpgenvm-c <fichero.mod>            ejecuta el módulo
 *   bpgenvm-c --trace <fichero.mod>    activa trace per-instrucción
 *   bpgenvm-c --mem=N <fichero.mod>    memorySize en bytes (default 512 KiB)
 *   bpgenvm-c --fs=lfs:<img> <f.mod>   H2·B1.2: FS littlefs sobre la imagen
 *                                       <img> (modo ORÁCULO, mismo motor que
 *                                       el micro; default = FS del host/libc)
 *   bpgenvm-c --debug-trace[=N] <m>    #139: instala un debug hook que
 *                                       cuenta cambios de línea (modo
 *                                       sintético: pc_to_line=NULL, así
 *                                       cada opcode es una "línea"). Sin
 *                                       N imprime sólo el total; con N
 *                                       imprime los primeros N hits.
 *   bpgenvm-c --pack=<f.pack> <m>      H3: "graba" la imagen en una región RAM
 *                                       que simula la partición de packs de la
 *                                       flash interna del micro (repetible).
 *                                       --pack-del=<nombre> tumba (tombstone)
 *                                       un pack tras el grabado. Imprime el
 *                                       LIST resultante de la cadena.
 *   bpgenvm-c --pila=N <m>             #648: TODO (la carga y el RUN) en un hilo
 *                                       con N bytes de pila, como la tarea de la
 *                                       placa: una recursión que en el PC pasa
 *                                       (la pila de un hilo es de megas) aquí
 *                                       revienta como allí. Y al acabar dice en
 *                                       stderr cuánta usó (#649: la marca de
 *                                       agua, como el INFO de la placa).
 */

#include "bpvm.h"
#include "bpvm_adc.h"
#include "bpvm_io.h"   /* V6/A1.1: el hilo io, tambien en el PC */
#include "bpvm_fs.h"
#include "bpvm_net.h"   /* H11 — registro del backend TCP del host */
#include "bpvm_wifi.h"     /* V8/H3 — la WiFi del PC */
#include "bpvm_bt.h"       /* V8/H2 — el Bluetooth del PC, simulado */
#include "bpvm_sonido.h"   /* V8/H4 (#708) — el sonido del PC */
#include "bpvm_pack.h"  /* H3 — zona de packs simulada (--pack=) */
#include "bpvm_entry.h" /* #344 — el RUN, escrito una vez */
#include "bpvm_rtc.h"   /* V7/H10 #625 — el reloj de pared, el del PC */
#ifdef BPVM_GUI
#include "bpvm_gui.h"   /* H10 — --screen=WxH / --no-screen (micro simulado) */
#ifdef BPVM_LVGL
#include "bpvm_gui_host.h"   /* V7 #646: --no-screen (la ventana, sólo del PC) */
#endif
#endif
#include "bpvm_smp.h"   /* V7/H12: BPVM_SABOTAJE_GUI (SÓLO PRUEBAS) */
#include "bpvm_out.h"   /* V8 #755: el fin de línea, BPVM_EOL */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>    /* #648 --pila=: WaitForSingleObject */
#include <process.h>    /* _beginthreadex */
#include <io.h>         /* V8 #755: _setmode */
#include <fcntl.h>      /* _O_BINARY */
#else
#include <pthread.h>
#endif

static size_t parse_size(const char* s) {
    char* end = NULL;
    long v = strtol(s, &end, 0);
    if (v <= 0) return 0;
    return (size_t) v;
}

/* #139 — Smoke hook: incrementa counter, opcionalmente imprime las
 * primeras N invocaciones. Como el modo es sintético (pc_to_line=NULL)
 * cada `line` recibido es el valor de pc, así que vemos la secuencia
 * de PCs ejecutados — equivalente a --trace pero pasando por el
 * camino del hook. */
typedef struct {
    long total_hits;
    long max_print;
    long printed;
} debug_trace_state_t;

/* ── H3: simulación de la zona de packs ─────────────────────────────────── */
#define PACKS_MAX_FILES   8
#define PACKS_MAX_DELS    4
#define PACKS_REGION_SIZE (1024u * 1024u)   /* 1 MB de "flash" de packs */

/* Graba cada --pack= en la región (ADD = append a la cadena), aplica los
 * --pack-del= (tombstone) y deja el LIST en stdout. Devuelve 0 o -1. */
static int packs_setup(uint8_t* region,
                       const char** files, int n_files,
                       const char** dels, int n_dels) {
    memset(region, 0xFF, PACKS_REGION_SIZE);   /* NOR borrada */
    for (int i = 0; i < n_files; i++) {
        FILE* f = fopen(files[i], "rb");
        if (!f) { fprintf(stderr, "--pack: no puedo abrir %s\n", files[i]); return -1; }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t* img = (sz > 0) ? (uint8_t*) malloc((size_t) sz) : NULL;
        if (!img || fread(img, 1, (size_t) sz, f) != (size_t) sz) {
            fprintf(stderr, "--pack: error leyendo %s\n", files[i]);
            free(img); fclose(f); return -1;
        }
        fclose(f);
        int32_t off = bpvm_pack_add(region, PACKS_REGION_SIZE, img, (uint32_t) sz);
        free(img);
        if (off == BPVM_PACK_ERR_BADIMG) {
            fprintf(stderr, "--pack: %s no es un pack valido (magic/CRC/formato)\n", files[i]);
            return -1;
        }
        if (off == BPVM_PACK_ERR_NOSPACE) {
            fprintf(stderr, "--pack: %s no cabe en la region (%u B)\n", files[i], PACKS_REGION_SIZE);
            return -1;
        }
        /* V9 #855 (b) — lo de la VM, a la salida de errores: en la estándar, sólo lo que imprime el programa. */
        fprintf(stderr, "[packs] + %s grabado en 0x%06X\n", files[i], (unsigned) off);
    }
    for (int i = 0; i < n_dels; i++) {
        int32_t off = bpvm_pack_remove(region, PACKS_REGION_SIZE, dels[i]);
        if (off < 0) {
            fprintf(stderr, "--pack-del: no hay ningun pack activo llamado '%s'\n", dels[i]);
            return -1;
        }
        fprintf(stderr, "[packs] - '%s' tombstone en 0x%06X\n", dels[i], (unsigned) off);
    }
    /* LIST de la cadena resultante (lo que veria el micro en su flash). */
    bpvm_pack_info_t inf[PACKS_MAX_FILES];
    uint32_t end = 0;
    int n = bpvm_pack_scan(region, PACKS_REGION_SIZE, inf, PACKS_MAX_FILES, 1, &end);
    int alive = 0;
    for (int i = 0; i < n && i < PACKS_MAX_FILES; i++) {
        fprintf(stderr, "[packs]   0x%06X  %-24s v'%s'  %7u B  %2u fich  %s%s\n",
               (unsigned) inf[i].off, inf[i].nombre, inf[i].vercont,
               (unsigned) inf[i].size_total, (unsigned) inf[i].n_entries,
               inf[i].alive ? "activo" : "borrado",
               inf[i].crc_ok ? "" : "  [CRC MAL]");
        if (inf[i].alive) alive++;
    }
    fprintf(stderr, "[packs] %d packs (%d activos), libre %u B\n",
           n, alive, (end == BPVM_PACK_NO_SPACE) ? 0u : (unsigned) (PACKS_REGION_SIZE - end));
    fflush(stderr);
    return 0;
}

static void debug_trace_hook(bpvm_t* vm, bpvm_thread_t* tc,
                              uint32_t pc, int line, const char* source,
                              void* user) {
    (void) vm; (void) source;
    debug_trace_state_t* st = (debug_trace_state_t*) user;
    st->total_hits++;
    if (st->printed < st->max_print) {
        fprintf(stderr, "[dbg] hit tid=%d pc=%u line=%d\n",
                bpvm_thread_id(tc), pc, line);
        st->printed++;
    }
}

/* V9 #855 (d) — las opciones, para `--help` (a stdout, y 0) y para cuando falta el .mod (a stderr, y 1). */
static void uso(FILE* f) {
    fprintf(f, "Uso: bpgenvm-c [opciones] <fichero.mod> [argumento]\n");
    fprintf(f, "  --libdir=<carpeta>     el /lib del PC: la stdlib (sin ella, no encuentra Core)\n");
    fprintf(f, "  --basedir=<carpeta>    la raiz del proyecto (las rutas relativas del programa)\n");
    fprintf(f, "  --flash-dir=<carpeta>  la flash de la placa: \"/sys/x\" es <carpeta>/sys/x (por defecto, la del usuario)\n");
    fprintf(f, "  --screen=ANCHOxALTO    la pantalla de la GUI (por defecto, 480x320)\n");
    fprintf(f, "  --no-screen            sin ventana: la GUI corre sin pantalla\n");
    fprintf(f, "  --mem=N                la memoria de la VM, en bytes (por defecto, 524288)\n");
    fprintf(f, "  --stack=KB             la pila del main, como el stack=N del ENV de la placa\n");
    fprintf(f, "  --smp=N                N workers en paralelo\n");
    fprintf(f, "  --nogc                 sin recolector, como el gc=0 del ENV de la placa\n");
    fprintf(f, "  --quantum=N            el cuanto del planificador, como el quantum=N del ENV\n");
    fprintf(f, "  --trace                traza por instruccion\n");
    fprintf(f, "  -h | --help            esta ayuda\n");
    fprintf(f, "Otras, solo para pruebas: --debug-trace[=N], --handlecap=N, --fs=lfs:<imagen>, --pack=<f>,\n");
    fprintf(f, "--pack-del=<nombre>, --pila=N.\n");
    fprintf(f, "En la salida estandar, solo lo que imprime el programa; lo de la VM, en la de errores.\n");
    fprintf(f, "Sale con 0 si acaba bien; 1, excepcion sin atrapar; 2, no se pudo cargar; 3, fallo interno;\n");
    fprintf(f, "4, sin memoria; 130, parado.\n");
}

static int main_real(int argc, char** argv) {
    /* V9 #855 — stdout y stderr CON búfer, y un fflush tras cada línea (la del programa, en bpvm_io.c; la de la VM,
     * en diag_stderr): cada línea sale de una vez. Sin búfer, la C de Windows escribe un fprintf o un fwrite a trozos
     * cuando la salida es una tubería (bp, el IDE, una IA), y con la salida del programa en otro hilo (io) las líneas
     * se partían: medido, 2600-2800 de 6000 partidas; así, 0. Lo que no hace fflush sale al acabar (exit vacía los
     * búferes); antes iban sin búfer «para que un crash no se trague output»: lo del programa y los avisos de la VM
     * siguen saliendo línea a línea. */
    setvbuf(stdout, NULL, _IOFBF, 1 << 14);
    setvbuf(stderr, NULL, _IOFBF, 1 << 14);
#ifdef _WIN32
    /* V8 #755 — la consola del PC: el stdout en binario, para que la C de Windows no cambie los `\n` del programa por
     * `\r\n` (un `\n` es LF, siempre: Eduardo, 31-oct); el salto de cada línea lo pone la VM, el de la plataforma. */
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    bpvm_set_salto(BPVM_EOL);

    const char* path  = NULL;
    const char* run_arg = NULL;   /* V6/#412 — el argumento de ejecucion */
    int   trace       = 0;
    int   debug_trace = 0;
    long  debug_print = 0;
    int   smp_workers = 0;        /* 0 = single-worker legacy */
    int   no_gc       = 0;        /* #355: --nogc = el recolector no corre (ver repl_v1) */
    long  handle_cap  = -1;       /* #430: --handlecap=N; -1 = el default del build */
    unsigned long stack_kb = 0;   /* --stack=N (KB); 0 = el reparto de siempre */
    size_t mem_size   = 512 * 1024;
    const char* basedir = NULL;   /* H19-F1: raíz de proyecto (paths relativos) */
    const char* flash = NULL;     /* V8 #808: la flash (las rutas de la placa); sin --flash-dir, la del usuario */
    const char* libdir  = NULL;   /* V7/H2 (#493): el /lib del PC (--libdir=) */
    const char* fs_lfs_img = NULL;/* H2·B1.2: modo ORÁCULO — littlefs sobre imagen */
    const char* pack_files[PACKS_MAX_FILES]; int n_pack_files = 0;  /* H3 --pack= */
    const char* pack_dels[PACKS_MAX_DELS];   int n_pack_dels  = 0;  /* H3 --pack-del= */

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) { uso(stdout); fflush(stdout); return 0; }   /* V9 #855 (d) */
        else if (strcmp(a, "--trace") == 0)    { trace = 1; }
        else if (strcmp(a, "--debug-trace") == 0) {
            debug_trace = 1;
        }
        else if (strncmp(a, "--debug-trace=", 14) == 0) {
            debug_trace = 1;
            debug_print = strtol(a + 14, NULL, 10);
            if (debug_print < 0) debug_print = 0;
        }
        else if (strncmp(a, "--mem=", 6) == 0) {
            size_t n = parse_size(a + 6);
            if (n > 0) mem_size = n;
        }
        else if (strncmp(a, "--smp=", 6) == 0) {
            smp_workers = (int) strtol(a + 6, NULL, 10);
            if (smp_workers < 1) smp_workers = 1;
        }
        else if (strcmp(a, "--nogc") == 0) {
            no_gc = 1;   /* #355: espejo en el PC del `gc=0` del ENV de la placa */
        }
        else if (strncmp(a, "--quantum=", 10) == 0) {
            /* #462 - espejo en el PC del `quantum=N` del ENV de la placa. Lo
             * tenia SOLO la Pico (pico/main.c:1154), asi que el mando que
             * separo las dos causas de la latencia del GUI no se podia usar
             * aqui: habia que flashear para mover un numero. */
            bpvm_set_quantum_ops(strtol(a + 10, NULL, 10));
        }
        else if (strncmp(a, "--stack=", 8) == 0) {
            /* Espejo en el PC del `stack=N` del ENV de la placa (KB), igual que
             * --nogc lo es de `gc=0`. Sirve para probar aquí el reparto antes de
             * flashear: mismo camino y mismos topes que en el micro. */
            stack_kb = strtoul(a + 8, NULL, 10);
        }
        else if (strncmp(a, "--handlecap=", 12) == 0) {
            /* #430: fuerza en host el tope de tabla de un puerto (0 = sin tope).
             * Con el la prueba del OOM-por-tabla corre aqui, sin build especial. */
            handle_cap = strtol(a + 12, NULL, 10);
            if (handle_cap < 0) handle_cap = 0;
        }
        else if (strncmp(a, "--basedir=", 10) == 0) {
            basedir = a + 10;        /* H19-F1: raíz de proyecto (paths relativos) */
        }
        else if (strncmp(a, "--flash-dir=", 12) == 0) {
            flash = a + 12;          /* V8 #808: la flash de la VM del PC, una carpeta (el sim tiene --flash=N, el tamaño) */
        }
        else if (strncmp(a, "--fs=lfs:", 9) == 0) {
            fs_lfs_img = a + 9;      /* H2·B1.2: FS littlefs sobre <imagen> (oráculo) */
        }
        /* H10 — pantalla del micro simulado. Sin GUI en el build, se aceptan y se
         * ignoran: así el IDE puede pasarlas siempre sin saber cómo se compiló. */
        else if (strncmp(a, "--screen=", 9) == 0) {
            int sw = 0, sh = 0;
            if (sscanf(a + 9, "%dx%d", &sw, &sh) == 2 && sw > 0 && sh > 0) {
#ifdef BPVM_GUI
                bpvm_gui_set_screen_size(sw, sh);
#endif
            } else {
                fprintf(stderr, "--screen espera ANCHOxALTO (p.ej. --screen=480x320)\n");
                return 2;
            }
        }
        else if (strcmp(a, "--no-screen") == 0) {
#ifdef BPVM_LVGL
            bpvm_gui_disp_set_headless(1);
#endif
        }
        else if (strncmp(a, "--libdir=", 9) == 0) { libdir = a + 9; }   /* V7/H2 (#493): /lib del PC */
        else if (strncmp(a, "--pila=", 7) == 0) { /* #648: la atiende main(), antes de llegar aquí */ }
        else if (strncmp(a, "--pack=", 7) == 0) {
            if (n_pack_files >= PACKS_MAX_FILES) {
                fprintf(stderr, "Demasiados --pack (max %d)\n", PACKS_MAX_FILES);
                return 2;
            }
            pack_files[n_pack_files++] = a + 7;   /* H3: pack "ya grabado" en flash */
        }
        else if (strncmp(a, "--pack-del=", 11) == 0) {
            if (n_pack_dels >= PACKS_MAX_DELS) {
                fprintf(stderr, "Demasiados --pack-del (max %d)\n", PACKS_MAX_DELS);
                return 2;
            }
            pack_dels[n_pack_dels++] = a + 11;    /* H3: tombstone tras el grabado */
        }
        else if (a[0] == '-')                  {
            fprintf(stderr, "Argumento desconocido: %s (las opciones: bpgenvm-c --help)\n", a);
            return 2;
        }
        else if (!path)                        { path = a; }
        /* V6/#412 — el SEGUNDO posicional es el ARGUMENTO DE EJECUCION del
         * programa: `bpgenvm-c X.mod "loquesea"`. Antes se rechazaba, asi que la
         * receta de paridad del proyecto (compilar + correr en las dos + diff) no
         * podia ni ejercitar la feature. */
        else if (!run_arg) {
            /* V8 #764 (2-nov) — uno que no cabe es un error, sin ejecutar nada: no se corta (el tope, el de las dos
             * VMs; el mismo texto que miVM). */
            if (strlen(a) > BPVM_RUN_ARG_MAX) {
                fprintf(stderr, "el argumento no cabe: %u bytes (el tope es %u)\n", (unsigned) strlen(a),
                        (unsigned) BPVM_RUN_ARG_MAX);
                return 2;
            }
            run_arg = a;
        }
        else {
            fprintf(stderr, "Sólo se admite un .mod por invocación.\n");
            return 2;
        }
    }
    if (!path) {
        uso(stderr);
        return 1;
    }

    /* H3.c — la región de packs se TALLA a continuación de la memoria de la VM,
     * dentro del mismo buffer: así los offsets virtuales del código XIP
     * (cb = puntero_región − vm->memory) caben en uint32 también en host de
     * 64 bits. En placa la resta envuelve módulo 2^32 y cae en la flash real. */
    size_t alloc_size = mem_size
        + ((n_pack_files > 0 || n_pack_dels > 0) ? (size_t) PACKS_REGION_SIZE : 0);
    uint8_t* mem = (uint8_t*) calloc(1, alloc_size);
    if (!mem) {
        fprintf(stderr, "No se pudo alocar %zu bytes\n", alloc_size);
        return 1;
    }
    /* Diagnóstico: BPVM_POISON=1 rellena el buffer de la VM con 0xAA ANTES del
     * init → simula la SRAM SIN INICIALIZAR de un micro (bare-metal no zeroa el
     * buffer como sí hace calloc en el host). Reproduce en host los bugs que
     * solo salen en placa por leer memoria sin inicializar (gen de handle en
     * pila/local, etc.). Runs normales sin la env → intactos. */
    if (getenv("BPVM_POISON")) {
        memset(mem, 0xAA, mem_size);
        fprintf(stderr, "[BPVM_POISON] buffer de %zu bytes envenenado con 0xAA\n", mem_size);
    }
    /* SÓLO PRUEBAS (V7/H12, LVGL con dos runs): BPVM_SABOTAJE_GUI=1, un builtin de la GUI se ejecuta en el run que lo
     * encuentra, como antes del viaje al run 0 —para ver que la guarda de la ventana (gui_display_sdl.c) lo caza—. */
    if (getenv("BPVM_SABOTAJE_GUI")) {
        bpvm_la_cola.sabotaje_gui = 1;
        fprintf(stderr, "[BPVM_SABOTAJE_GUI] la GUI, sin viajar al run 0 (SOLO PRUEBAS)\n");
    }
    /* SÓLO PRUEBAS (V8 H9, #786): BPVM_SABOTAJE_OVERLAY=N, cada N rompe una pieza de los overlays (overlay_smoke). */
    if (getenv("BPVM_SABOTAJE_OVERLAY")) {
        extern int bpvm_sabotaje_overlay;
        bpvm_sabotaje_overlay = atoi(getenv("BPVM_SABOTAJE_OVERLAY"));
    }

    /* V6/U6.1 — EL MISMO REPARTO QUE LAS PLACAS, TAMBIÉN SIN `--stack`.
     *
     * Antes, sin `--stack` se pasaba 0 = «mitad y mitad», *«que es lo que el host
     * ha hecho siempre: nadie nota nada»*. El censo `U6.0` enseña que sí se nota:
     * era uno de los tres consumidores que no llamaban a la regla común, y el
     * host es la VM contra la que se comprueba la paridad. Que reparta distinto
     * de la placa quiere decir que un programa al límite de memoria se comporta
     * distinto aquí y allí — y aquí es donde miramos.
     *
     * `--stack=N` sigue mandando, igual que `stack=N` en el ENV de la placa. */
    if (stack_kb) bpvm_set_stack_kb(stack_kb);
    size_t stack_base = mem_size - bpvm_stack_region_bytes(mem_size);
    /* V6/#469 — el PC no tiene ADC, y lo dice a proposito: registra el backend
     * simulado. Asi «no hay backend» queda reservado para el olvido de una placa. */
    bpvm_adc_set_backend(bpvm_adc_backend_host());
    bpvm_t* vm = bpvm_init(mem, mem_size, stack_base);

    /* V6/#412 — el argumento de ejecucion, ANTES de arrancar: lo lee el
     * builtin __runArg que `__startup` llama justo antes de entrar en Main. */
    if (vm && run_arg) bpvm_set_run_arg(vm, run_arg);
    if (!vm) {
        fprintf(stderr, "bpvm_init falló (memSize=%zu)\n", mem_size);
        free(mem);
        return 1;
    }
    bpvm_set_tracing(vm, trace);
    /* V7/H10 #625 (2-oct) — el reloj de pared, el del PC. La VM-Java da System.currentTimeMillis() desde el
     * principio, y la VM-C de host contaba desde el arranque del PC (CLOCK_MONOTONIC sin calibrar):
     * Rtc.epochSec() salía 17737 en una y 1790931534 en la otra. En una placa el reloj empieza en 0 hasta que el
     * IDE lo calibra (TIME); en el PC está en hora desde el principio, y aquí se calibra como lo haría el IDE. (El
     * micro simulado hace de placa: él no.) */
    bpvm_rtc_set_now_ms((int64_t) time(NULL) * 1000);   /* time(): C estándar; el Rtc se lee en segundos */
    /* H2·B1.2 — selección de backend de FS: libc (default, dev-loop de siempre)
     * o littlefs sobre imagen (--fs=lfs:<img> → el ORÁCULO: mismo motor que el
     * micro; formatea la imagen solo si no monta = primer arranque). */
    /* #344 — el ORDEN importa desde que el núcleo carga por la fachada: el
     * .mod que se ejecuta vive en el disco del HOST aunque `--fs=lfs:` ponga
     * una imagen littlefs para lo que ve el programa BP. Así que se registra
     * el host, se carga el entry, y sólo DESPUÉS se cambia a la imagen.
     * (Antes daba igual porque el loader hacía fopen a pelo — un atajo que
     * escondía justo esta distinción.) */
    bpvm_fs_register_host();
    /* [V7/H2, #493] `--libdir=<dir>` = el /lib del PC (el espejo del --stdlibDir
     * de miVM): sin él, `/lib/X.mod` es un fopen literal y el orden /app → /lib
     * y el aviso «tapa al de /lib» no se pueden probar aquí. */
    if (libdir && bpvm_fs_register_host_dir("/lib", libdir) != 0) {
        fprintf(stderr, "--libdir: no se pudo montar '%s' en /lib\n", libdir);
        bpvm_destroy(vm); free(mem);
        return 2;
    }
    if (basedir) bpvm_fs_set_basedir(basedir);   /* H19-F1: readFile/load relativos resuelven bajo la raíz */
    {   /* V8 #808 — la flash de la VM del PC (Eduardo: «una carpeta que simule la flash, así que lo se guarde ahí no
         * borre»): la de --flash-dir, o la del usuario, la misma que la VM-Java. */
        char def[512];
        const char* casa = getenv("USERPROFILE");
        if (!casa || !casa[0]) casa = getenv("HOME");
        if (!flash && casa && casa[0]) { snprintf(def, sizeof def, "%s/.basicplus/flash", casa); flash = def; }
        bpvm_fs_host_set_flash(flash);
    }
    bpvm_fs_set_main_module_path(path);          /* H19: App.mainModulePath() = el .mod ejecutado */
    bpvm_net_register_host();  /* H11 — sockets TCP del SO (host) */
    bpvm_wifi_register_host();     /* V8/H3 — la WiFi del PC: el módulo Air */
    bpvm_bt_register_host();       /* V8/H2 — el Bluetooth del PC, simulado (bt_host.c) */
    bpvm_bt_arranque(-1);          /* y como una placa al arrancar: si /sys/bluetooth.json dice "autoStart", los recordados
                                    * (el PC no tiene Entorno: sin `bt=`) */
    bpvm_sonido_register_host();   /* V8/H4 (#708) — el audio del sistema (o en silencio, con BPVM_SONIDO=mudo) */

    /* H3 — zona de packs simulada: la región RAM hace de flash interna del
     * micro; los --pack= quedan "grabados" en ella antes de arrancar la VM. */
    uint8_t* packs_region = NULL;
    if (n_pack_files > 0 || n_pack_dels > 0) {
        packs_region = mem + mem_size;   /* tallada en el mismo buffer (ver arriba) */
        if (packs_setup(packs_region, pack_files, n_pack_files,
                        pack_dels, n_pack_dels) != 0) {
            bpvm_destroy(vm); free(mem);
            return 1;
        }
        /* H3.c — montar la región: la resolución de imports (discover_deps) la
         * consulta como fallback tras el FS. Como en la placa. */
        bpvm_pack_mount(packs_region, packs_region, PACKS_REGION_SIZE);
    }

    debug_trace_state_t dbg_state = { 0, debug_print, 0 };
    if (debug_trace) {
        /* pc_to_line=NULL → modo sintético "todo opcode es una línea". */
        bpvm_set_debug_hook(vm, debug_trace_hook, NULL, &dbg_state);
    }

    /* #344 — UNA sola carga: bpvm_load_entry mira la extensión y despacha
     * .mod/.pack, resuelve las dependencias con la regla común y avisa si
     * falta alguna. El `if` del pack ya no vive aquí (vivía SÓLO aquí, y por
     * eso los packs no llegaban a la placa). */
    bpvm_entry_t entry;
    memset(&entry, 0, sizeof entry);
    bpvm_status_t s = bpvm_load_entry(vm, path, &entry);
    /* V7/H2 (#493): a stderr, como el resto del rastro del CLI — por stdout
     * rompía la paridad de cualquier pack con miVM, que no lo imprime. */
    if (s == BPVM_OK && entry.from_pack)
        fprintf(stderr, "[packs] ejecutando '%s' (main=%s)\n", path, entry.main_module);
    if (s != BPVM_OK) {
        if (entry.missing[0])
            fprintf(stderr, "load %s: falta el modulo '%s'\n", path, entry.missing);
        else if (entry.fallo[0])            /* #421 — el porqué, que el CLI tiraba (visto en #493) */
            fprintf(stderr, "load_mod %s: %s (%s)\n", path, bpvm_status_str(s), entry.fallo);
        else
            fprintf(stderr, "load_mod %s: %s\n", path, bpvm_status_str(s));
        bpvm_destroy(vm); free(mem);
        /* #481 - la TABLA, no el ordinal del enum. Aqui da 2, «no se pudo
         * cargar el modulo», que es justo lo que paso. */
        return bpvm_exit_code(s);
    }

    /* Ya con los módulos DENTRO, el FS pasa a ser el que verá el programa BP.
     * `--fs=lfs:` = modo ORÁCULO (mismo motor que el micro); la imagen se
     * formatea sólo si no monta = primer arranque. Va aquí y no antes porque
     * el .mod que se ejecuta vive en el disco del host: el orden separa "de
     * dónde saco el programa" de "qué FS ve el programa", que antes se
     * confundían porque el loader hacía fopen a pelo. */
    if (fs_lfs_img) {
        if (bpvm_fs_register_lfs_filebd(fs_lfs_img, 0, 0, 1) != 0) {
            fprintf(stderr, "--fs=lfs: no se pudo montar littlefs sobre %s\n", fs_lfs_img);
            bpvm_destroy(vm); free(mem);
            return 1;
        }
        if (basedir) bpvm_fs_set_basedir(basedir);
        bpvm_fs_set_main_module_path(path);
    }

    if (no_gc) {
        bpvm_set_gc_enabled(vm, 0);
        /* V9 #855 (b) — un aviso de la VM: a la salida de errores (en la estándar, sólo lo del programa). */
        fprintf(stderr, "=== GC DESACTIVADO (--nogc): memoria de un solo uso ===\n");
        fflush(stderr);
    }

    if (handle_cap >= 0) {
        bpvm_set_handle_cap_max(vm, (uint32_t) handle_cap);   /* #430 */
        fprintf(stderr, "config: handle_cap_max=%ld (--handlecap)\n", handle_cap);
    }

    /* -- V6/A1.1 - LOS DOS HILOS, TAMBIEN EN EL PC -------------------------
     *
     * El CLI es el `io` mas sencillo que hay: no atiende transporte (aqui no
     * hay wire) y entrega cada linea a `stdout`, que es donde iba antes. Pero
     * recorre EL MISMO camino que la placa - `print` encola, `io` trocea por
     * lineas y entrega - y por eso los 38 samples del arnes de paridad
     * ejercitan la arquitectura de dos hilos en CADA pasada. Es la cascada: lo
     * que no va en el PC no llega al micro.
     *
     * El `fflush` de antes y el `bpvm_io_stop` de despues no son adorno: el
     * banner sale desde ESTE hilo y la salida del programa desde `io`, asi que
     * el orden entre los dos se fija cerrando uno antes de abrir el otro. */
    fflush(stdout);
    if (bpvm_io_start(vm, NULL, 0) != 0) {
        fprintf(stderr, "no se pudo arrancar el hilo io\n");
        bpvm_destroy(vm); free(mem);
        return 1;
    }
    /* V9 #855 (b) — sin «=== INICIANDO …» ni «=== FIN …»: en la salida estándar, sólo lo que imprime el programa
     * (Eduardo, 23-nov: «En las VM la salida estándar tal cual … Es el IDE el que puede añadir … el Inicio y Fin de
     * ejecución»). El estado, en el código de salida; con SMP, un diagnóstico más. */
    if (smp_workers > 0) {
        fprintf(stderr, "[bpvm-c] SMP: %d workers\n", smp_workers);
        fflush(stderr);
        s = bpvm_run_smp(vm, smp_workers);
    } else {
        s = bpvm_run(vm);
    }
    bpvm_io_stop(vm);   /* drena la cola ENTERA antes de seguir imprimiendo */
    fflush(stdout);
    {
        const char* le = bpvm_link_error(vm);   /* paso 4 — detalle de lib/símbolo no resuelto */
        if (le[0]) fprintf(stderr, "=== ERROR DE LINK: %s ===\n", le);   /* V9 #855: no es del programa */
        /* Detalle del RuntimeError no atrapado (en vez del status genérico). */
        const char* re = bpvm_runtime_error(vm);
        /* #481 - A STDERR, no a stdout. Esto no lo imprime el PROGRAMA: lo imprime
         * el runner, explicando por que murio. Mientras estuvo en stdout,
         * CUALQUIER programa que muriera rompia la paridad por construccion
         * -miVM lo manda por stderr-, y no lo veia nadie porque no habia ni un
         * sample que muriese en el corpus. En placa esto no pasa por aqui: el
         * detalle viaja en el `errorMessage` del EXITED. */
        if (s == BPVM_ERR_RUNTIME && re[0]) fprintf(stderr, "=== RuntimeError: %s ===\n", re);
        /* V8 #582 — dónde, como la VM-Java (Main.java). V9 #855 (c): en crudo, que la VM-C no tiene el .dbg (como en la
         * placa); con sus nombres la escribe `bp run --c` (la traducción, del lado del host). */
        if (s == BPVM_ERR_RUNTIME && bpvm_runtime_traza(vm)[0]) fprintf(stderr, "=== traza: %s ===\n", bpvm_runtime_traza(vm));
    }
    fflush(stdout);
    fflush(stderr);

    if (debug_trace) {
        fprintf(stderr, "[dbg] total hook hits: %ld\n", dbg_state.total_hits);
    }

    bpvm_destroy(vm);
    free(mem);
    (void) packs_region;   /* tallada dentro de mem: se libera con él */
    /* #481 - la TABLA, no el ordinal del enum: un `exit 11` no dice nada. */
    return bpvm_exit_code(s);
}

/* -- #648 (4-oct) - `--pila=N`: TODO en un hilo con N bytes de pila ----------
 *
 * En la placa, la carga corre en la tarea del REPL y el programa en la de `run`,
 * con 16 KB de pila cada una; en el PC, en el hilo principal, con megas. Por eso
 * el GC que marcaba recursivamente colgaba la Pico 2 con una lista de ~360 nodos
 * y en el PC no se veía. Con `--pila=N`, la carga y el RUN corren en un hilo de N
 * bytes, y una recursión sin tope revienta aquí como allí (`make test-gchondo`).
 *
 * En Windows la pila se pide RESERVADA (STACK_SIZE_PARAM_IS_A_RESERVATION): sin
 * eso, N es sólo lo que se compromete al principio y el hilo crece hasta la
 * reserva por defecto del ejecutable (2 MB), que es justo lo que no se quiere.
 * (Por eso no se usa aquí bpvm_platform_thread_create_nativa: winpthreads pide
 * la pila de esa otra forma.)
 *
 * #649 (4-oct) — Y LA MARCA DE AGUA, como la de FreeRTOS en el INFO de la placa:
 * antes de empezar, el hilo PINTA casi toda su pila con un patrón, y al acabar
 * mira hasta dónde se borró. Hace falta porque en Windows la reserva se redondea
 * a 64 KB y una recursión de unas decenas de KB (la de la carga, #649: 16
 * módulos como mucho, ~2 KB cada uno) no llega a reventar: se MIDE y se exige un
 * tope (`make test-importhondo`). Sale por stderr: no es del programa. Lo que
 * no se pinta, PILA_MARGEN: el marco de arriba y lo que Windows se guarda al
 * fondo de la pila de un hilo (medido el 4-oct: dejando 16 KB, el pintado
 * reventaba; con 20, no). */
#define PILA_PATRON  0xA5u
#define PILA_MARGEN  (24u * 1024u)

typedef struct { int argc; char** argv; int rc; size_t pintada, usada; } main_en_hilo_t;

static unsigned char* s_pila_fondo;  /* lo más hondo que se pintó */

/* Pinta `n` bytes por debajo de su propio marco: un VLA (C99), que el gcc baja página a página —en Windows, por la
 * guarda—; y el `asm` vacío con "memory" para que el optimizador no se salte un memset que nadie vuelve a leer. */
static void __attribute__((noinline)) pila_pinta(size_t n) {
    unsigned char zona[n];
    memset(zona, PILA_PATRON, n);
    __asm__ __volatile__("" : : "r"(zona) : "memory");
    s_pila_fondo = zona;
}

/* Lo que se usó: de lo más hondo pintado hacia arriba, hasta el primer byte que ya no es el patrón. */
static size_t pila_usada(size_t pintada) {
    size_t i = 0;
    while (i < pintada && s_pila_fondo[i] == PILA_PATRON) i++;
    return pintada - i;
}

static void main_en_hilo_cuerpo(main_en_hilo_t* m) {
    pila_pinta(m->pintada);
    m->rc = main_real(m->argc, m->argv);
    m->usada = pila_usada(m->pintada);
}

#ifdef _WIN32
static unsigned __stdcall main_en_hilo(void* p) {
    main_en_hilo_cuerpo((main_en_hilo_t*) p);
    return 0;
}
#else
static void* main_en_hilo(void* p) {
    main_en_hilo_cuerpo((main_en_hilo_t*) p);
    return NULL;
}
#endif

int main(int argc, char** argv) {
    size_t pila = 0;
    for (int i = 1; i < argc; i++)
        if (strncmp(argv[i], "--pila=", 7) == 0) pila = parse_size(argv[i] + 7);
    if (pila == 0) return main_real(argc, argv);

    if (pila <= PILA_MARGEN) {
        fprintf(stderr, "--pila: %zu B no da ni para el margen (%u B)\n", pila, (unsigned) PILA_MARGEN);
        return 2;
    }
    main_en_hilo_t m = { argc, argv, 1, pila - PILA_MARGEN, 0 };
#ifdef _WIN32
    HANDLE h = (HANDLE) _beginthreadex(NULL, (unsigned) pila, main_en_hilo, &m,
                                       STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) { fprintf(stderr, "--pila: no se pudo crear el hilo de %zu B\n", pila); return 1; }
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
#else
    pthread_attr_t at;
    pthread_t t;
    if (pthread_attr_init(&at) != 0 || pthread_attr_setstacksize(&at, pila) != 0
        || pthread_create(&t, &at, main_en_hilo, &m) != 0) {
        fprintf(stderr, "--pila: no se pudo crear el hilo de %zu B\n", pila);
        return 1;
    }
    pthread_attr_destroy(&at);
    pthread_join(t, NULL);
#endif
    fprintf(stderr, "[pila] el hilo de --pila=%zu uso %zu B%s\n", pila, m.usada,
            m.usada >= m.pintada ? " o mas (todo lo pintado)" : "");
    return m.rc;
}
