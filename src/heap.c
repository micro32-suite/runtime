/*
 * heap.c — alocador del heap (F2).
 *
 * Layout de cada objeto (HEAP_LAYOUT.md §2):
 *   header_addr ──┐
 *                 ├─ tag (u32 BE) : MARK_BIT | FREE_BIT | (type<<24) | reservados
 *                 ├─ length (u32 BE) : nº de elementos (arrays) o class_ptr (objetos)
 *                 ├─ payload (alineado a 4 bytes)
 *                 └─ ...
 *
 *   user_ref que ve el código BP = header_addr + 4
 *     (es decir, el "length" está en el slot [0] del payload visible).
 *
 * F2 v1 usa bump allocator simple desde `heap_start` hacia arriba. Cuando
 * el bump se queda sin espacio, corre un mark-sweep conservativo y
 * reintenta. Si tras GC sigue sin caber, error.
 *
 * F4 añade locking (synchronized(vmLock) equivalente). F2 es single-thread.
 */

#include "bpvm_internal.h"
#include "bpvm_nativa.h"   /* V7/H5 P2b.3: las natives paradas en su ejecutor, y el GC que piden */
#include "bpvm_alloc.h"   /* #339: reservas del nucleo con guardian */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <inttypes.h>
#include <setjmp.h>   /* #302 p3: volcar registros al escanear la pila de C del native */
#ifdef BPVM_GUI
#include "bpvm_gui.h"   /* #302: bpvm_gui_visit_roots (raíces GC del GUI) */
#endif

static uint32_t align4(uint32_t v) {
    return (v + 3) & ~3u;
}

/* Devuelve el tamaño total del bloque (header + payload alineado) según
 * el tag del header. Sirve tanto para objetos vivos como para libres. */
static uint32_t block_total_size(const bpvm_t* vm, uint32_t header_addr) {
    uint32_t tag    = bpvm_read_u32_be(vm->memory + header_addr);
    /* H3: bloque libre → su tamaño total (header incluido) está en +4, lo
     * escribe add_to_free_list. No recalcular desde type/length. */
    if (tag & BPVM_TAG_FREE_BIT) {
        return bpvm_read_u32_be(vm->memory + header_addr + 4);
    }
    uint32_t length = bpvm_read_u32_be(vm->memory + header_addr + 4);
    int type = (int)((tag & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT);
    uint32_t payload;
    switch (type) {
    case BPVM_TYPE_ARRAY_I8:  payload = length;          break;
    case BPVM_TYPE_ARRAY_I16: payload = length * 2;      break;
    case BPVM_TYPE_ARRAY_I32: payload = length * 4;      break;
    case BPVM_TYPE_ARRAY_I64: payload = length * 8;      break;   /* H1.2 (V2) */
    case BPVM_TYPE_ARRAY_REF: payload = length * 8;      break;   /* H1.2a (V4): ref plana = 8 bytes */
    case BPVM_TYPE_OBJECT: {
        /* length = class_ptr absoluto. Leemos num_fields del descriptor. */
        uint16_t num_fields = bpvm_read_u16_be(vm->memory + length
                                                + BPVM_CLS_OFF_NUM_FIELDS);
        payload = (uint32_t) num_fields * 4;
        break;
    }
    default:
        /* Tipo desconocido: asumimos 0 payload para no progresar erróneamente. */
        payload = 0;
        break;
    }
    uint32_t total = align4(BPVM_OBJ_HEADER_SIZE + payload);
    if (total < BPVM_MIN_FREE_BLOCK) total = BPVM_MIN_FREE_BLOCK;
    return total;
}

/* V7/H7 #593 — lo mismo, para las pruebas que estropean una cabecera a la medida de ESTA VM (test_heapdescarrilado). */
uint32_t bpvm_heap_bloque_tam(const bpvm_t* vm, uint32_t header_addr) { return block_total_size(vm, header_addr); }

/* #355 — RETRATO DEL BLOQUE QUE MIENTE.
 *
 * Todo el recorrido del heap se apoya en que cada bloque diga la verdad sobre su
 * tamaño, y hay UN camino en block_total_size() que devuelve la palabra de +4 tal
 * cual, sin clamp ni validación: el de los bloques LIBRES. Si esa palabra se
 * corrompe, el recorrido salta a cualquier parte y todo lo que viene después —
 * mapa, marcado, barrido — es ruido.
 *
 * En la Pico el barrido sumó 3.272.343.552 bytes liberados sobre un heap de
 * 268 KB. Esa cifra dice QUE pasó pero no DÓNDE. Esto lo dice: la dirección, lo
 * que hay en la cabecera, y el bloque ANTERIOR — que es el principal sospechoso,
 * porque el que pisa una cabecera casi siempre es su vecino de la izquierda. */
static void bpvm_diag_bloque_mentiroso(const bpvm_t* vm, const char* quien,
                                       uint32_t cur, uint32_t prev, uint32_t total) {
    uint32_t t = bpvm_read_u32_be(vm->memory + cur);
    uint32_t l = bpvm_read_u32_be(vm->memory + cur + 4);
    bpvm_diag_urgente("[gc] !! BLOQUE MENTIROSO (%s) en %u: dice medir %u B y el heap entero "
              "son %u. tag=0x%08x len/size=%u tipo=%u libre=%u marcado=%u",
              quien, (unsigned) cur, (unsigned) total,
              (unsigned)(vm->heap_top - vm->heap_start),
              (unsigned) t, (unsigned) l,
              (unsigned)((t & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT),
              (unsigned)((t & BPVM_TAG_FREE_BIT) ? 1u : 0u),
              (unsigned)((t & BPVM_TAG_MARK_BIT) ? 1u : 0u));
    if (prev != 0) {
        uint32_t pt = bpvm_read_u32_be(vm->memory + prev);
        uint32_t pl = bpvm_read_u32_be(vm->memory + prev + 4);
        bpvm_diag("[gc]    el vecino anterior estaba en %u (%u B por delante): "
                  "tag=0x%08x len/size=%u tipo=%u libre=%u marcado=%u",
                  (unsigned) prev, (unsigned)(cur - prev), (unsigned) pt, (unsigned) pl,
                  (unsigned)((pt & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT),
                  (unsigned)((pt & BPVM_TAG_FREE_BIT) ? 1u : 0u),
                  (unsigned)((pt & BPVM_TAG_MARK_BIT) ? 1u : 0u));
    }
}

/* --- GC mark-sweep conservativo ---
 *
 * Mark phase:
 *   1. Para cada thread, escanea su stack [stack_base, sp) por palabras
 *      de 4 bytes que caigan en [heap_start, heap_next). Trata como ref
 *      potencial y marca el header.
 *   2. Trace recursivo para arrays REF y objetos.
 *
 * Sweep phase:
 *   3. Recorre el heap. Los headers sin MARK_BIT pasan a FREE.
 *      Quita MARK_BIT de los vivos.
 *
 * F2 v1: no compacta (no mueve objetos), no maneja free-list (los
 * bloques libres NO se reusan, sólo "perdidos" entre los vivos). Eso
 * es OK para el smoke; F2.b añadirá la free-list.
 */

/* --- Camino 1 (H-008, v3.0.1): validación de cabeceras reales ---------------
 *
 * El scan conservativo trata cualquier palabra de la pila como posible ref. Sin
 * validar, un ENTERO cuyo valor cae en el rango del heap se toma por puntero
 * (falsa raíz) y, como el MARK_BIT se escribe EN BANDA en la cabecera, PISA
 * datos vivos → corrupción no determinista. Espejo del set `valid` de la VM-Java
 * (`valid.contains(headerAddr)`): un bitmap de "esto es inicio de cabecera real"
 * reconstruido al empezar cada mark. Subsume GC-1: la cabecera de un
 * long[]/double[] real ENTRA en el bitmap (block_total_size la recorre) → se
 * reconoce; un entero a mitad de objeto NO entra → se rechaza. */
static int is_valid_header(const bpvm_t* vm, uint32_t header_addr);   /* abajo; la usa la comprobación de #593 */

/* Lo que mide el mapa de `span` bytes de heap: un bit por palabra de 4 B, y un byte de relleno. */
static size_t mapa_bytes(uint32_t span) {
    return ((size_t) (span / 4u) + 7u) / 8u + 1u;
}

int bpvm_sabotaje_mapa = 0;   /* SÓLO PRUEBAS (test_heapdescarrilado): el mapa, a la medida de lo usado, como antes de #787 */
int bpvm_sabotaje_raices = 0; /* SÓLO PRUEBAS (raices_smoke, test-raices): en las pilas y en los bloques de datos, cualquier
                               * palabra vuelve a retener, como antes de #799 y #833 (gc_es_referencia) */

static void build_gc_valid_map(bpvm_t* vm) {
    /* V8 #787 (4-nov) — EL MAPA SE PIDE UNA VEZ, PARA TODO EL HEAP, en la primera colecta. Desde el 7-jul se medía por el
     * heap USADO y se soltaba y se pedía mayor cada vez que crecía: en la Metro, con la SRAM de `malloc` casi libre, los
     * 147 KB de la sexta colecta no salían de una pieza, y un programa con 4,7 de sus 6 MB moría con «heap descarrilado».
     * Pedido al principio, con `malloc` aún vacío, cabe y no crece: ninguna colecta más pide memoria. Si no cabe, lo de
     * antes: la parte usada. (Medirlo por la capacidad colgaba la Metro en cada gc() en julio: entonces un calloc que no
     * cabía era un cuelgue; hoy `_sbrk` tiene techo, y un NULL aquí es la excepción de #598.)
     *
     * Limpiar, sólo lo usado: el recorrido y is_valid_header no miran más allá de heap_next, y en un heap grande con poco
     * dentro sería borrar en cada colecta un mapa casi entero que no se va a leer. */
    vm->gc_descarrilo = 0;   /* V7 #494: lo levanta el guardián de abajo */
    size_t bytes = mapa_bytes(vm->heap_next - vm->heap_start);   /* lo que necesita esta colecta */
    if (vm->gc_valid_map == NULL || vm->gc_valid_map_size < bytes) {
        size_t todo = bpvm_sabotaje_mapa ? bytes : mapa_bytes(vm->heap_top - vm->heap_start);
        bpvm_free(vm->gc_valid_map);
        vm->gc_valid_map = (uint8_t*) bpvm_calloc(1, todo);
        if (vm->gc_valid_map == NULL && todo > bytes) {
            todo = bytes;
            vm->gc_valid_map = (uint8_t*) bpvm_calloc(1, bytes);
        }
        vm->gc_valid_map_size = vm->gc_valid_map ? todo : 0;
    } else {
        memset(vm->gc_valid_map, 0, bytes);
    }
    /* V7/H7 #598 — SIN MEMORIA PARA EL MAPA. Aquí ponía «is_heap_ref rechaza todo (conservador)», y era lo
     * contrario: sin mapa no se reconoce ninguna raíz, no se marca nada, y lo que venía después —cerrar los File
     * inalcanzables, matar los handles de lo no marcado, barrer— se llevaba el heap ENTERO, vivo incluido. En el PC
     * el malloc no falla; en una placa es el margen pequeño de la plataforma (la revisión de #595). Ahora es lo
     * mismo que un recorrido roto (#494): este GC no marca ni barre, y la reserva que lo pidió lanza la
     * prefabricada. El siguiente GC lo vuelve a intentar: si ya hay memoria, colecta como siempre. */
    if (vm->gc_valid_map == NULL) {
        vm->gc_descarrilo = 1;
        bpvm_diag_urgente("[gc] !! SIN MEMORIA para el mapa de cabeceras del GC (%u B): este GC no marca ni barre "
                          "(sin mapa lo barreria TODO) y la reserva que lo pidio lanza la excepcion del heap.",
                          (unsigned) bytes);
        return;
    }
    uint32_t cur = vm->heap_start;
    uint32_t prev = 0;
    uint32_t vistos = 0;   /* V7/H7 #593: los bloques no libres que ve el recorrido */
    while (cur < vm->heap_next) {
        uint32_t total = block_total_size(vm, cur);
        if (total == 0) break;
        /* #355 — EL AGUJERO DEL GUARDIÁN DE ABAJO. Ese sólo mira DÓNDE acaba el
         * recorrido, y `cur += total` es aritmética de 32 bits: un bloque que
         * declare un tamaño gigantesco hace que `cur` DÉ LA VUELTA y siga
         * paseando por el heap desde el principio. Si tras el rodeo aterriza por
         * casualidad en heap_next, el guardián se calla con el mapa hecho polvo.
         * Por eso llevamos dos tandas viéndolo mudo. Aquí se caza el tamaño
         * imposible EN EL BLOQUE, antes de que la suma tape el rastro. */
        if (total > vm->heap_top - vm->heap_start) {
            bpvm_diag_bloque_mentiroso(vm, "mapa", cur, prev, total);
            break;
        }
        uint32_t word = (cur - vm->heap_start) / 4u;
        vm->gc_valid_map[word / 8u] |= (uint8_t)(1u << (word % 8u));
        if ((bpvm_read_u32_be(vm->memory + cur) & BPVM_TAG_FREE_BIT) == 0u) vistos++;
        prev = cur;
        cur += total;
    }
    /* GUARDIÁN DEL INVARIANTE (permanente; coste = UNA comparación por GC).
     * El heap es una tira contigua de bloques y NINGUNO guarda su tamaño: se
     * RECALCULA con block_total_size desde type/length. Luego, si todos miden lo
     * que ese recálculo dice, este recorrido aterriza EXACTAMENTE en heap_next.
     *
     * Si no, ya se ha desincronizado: sigue leyendo payload como si fuera
     * cabecera, el mapa sale truncado → is_heap_ref rechaza objetos VIVOS → el
     * barrido se los lleva → "use-after-free" cientos de asignaciones más tarde
     * y sin rastro del origen (así se fueron varios días con MemT4: el
     * descarrilamiento era SILENCIOSO — ojo, el `break` de arriba NO lo cazaba,
     * block_total_size nunca devuelve 0 porque clampa a MIN_FREE_BLOCK).
     * Que grite aquí, en el sitio y el instante del destrozo.
     *
     * No abortamos: el mensaje ya identifica la causa, y matar la VM en placa
     * sería peor que dejar que el error normal de la VM siga su curso.
     *
     * V7 #494 (27-sep, Eduardo) — pero tampoco se sigue como si nada, que era
     * barrer con el mapa truncado: UNA EXCEPCIÓN. Se marca `gc_descarrilo`, este
     * GC no marca ni barre (gc_mark_phase, bpvm_gc_cuerpo) y la reserva que lo
     * pidió lanza la prefabricada «heap descarrilado» (bpvm_heap_alloc →
     * bpvm_throw_runtime_error). El detalle, este aviso. */
    if (cur != vm->heap_next) {
        vm->gc_descarrilo = 1;
        /* #355 — POR bpvm_diag, NO por stderr. Este guardián existía y describía
         * EXACTAMENTE el fallo que hemos perseguido todo el día... pero gritaba
         * por stderr, que en la placa no llega a ninguna parte. Llevaba horas
         * avisando al vacío mientras nosotros lanzábamos hipótesis.
         * (Otro de los 29 fprintf de #353, y el que más caro ha salido.)
         *
         * Se añade el ÚLTIMO bloque recorrido y lo que se leyó en él: sin eso el
         * aviso dice que hay un descarrilamiento pero no dónde, y el heap tiene
         * miles de bloques. */
        uint32_t tag = (cur + 8 <= vm->heap_top) ? bpvm_read_u32_be(vm->memory + cur) : 0;
        uint32_t len = (cur + 8 <= vm->heap_top) ? bpvm_read_u32_be(vm->memory + cur + 4) : 0;
        bpvm_diag_urgente("[gc] !! HEAP DESCARRILADO: el recorrido de cabeceras acabo en %u, "
                  "no en heap_next=%u. En %u hay tag=0x%08x len=%u (tipo=%u, libre=%u). "
                  "Un bloque mide distinto de lo que dice block_total_size() -> el mapa "
                  "sale truncado, is_heap_ref rechaza objetos VIVOS y el barrido se los lleva.",
                  (unsigned) cur, (unsigned) vm->heap_next, (unsigned) cur,
                  (unsigned) tag, (unsigned) len,
                  (unsigned)((tag & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT),
                  (unsigned)((tag & BPVM_TAG_FREE_BIT) ? 1u : 0u));
    }
    /* V7/H7 #593 (29-sep) — LO QUE EL RECORRIDO NO VE SOLO. Acabar en heap_next no basta: si un bloque miente y el
     * salto cae justo en el borde de otro, el recorrido se recompone y acaba donde debe, con lo saltado fuera del mapa
     * (medido al hacer #494; por ahí se coló #597 una vez de cada tres). Dos comprobaciones más, con lo que ya existe:
     * (1) la CUENTA —los bloques no libres que ve, contra los que lleva la reserva: bpvm_heap_nuevo suma, soltar un
     * owner resta y el barrido deja los que quedan—; contar bytes no valdría (el que miente se traga justo los bytes
     * de los que se salta); y (2) los HANDLES: todo handle vivo que apunta dentro del heap cae en una cabecera vista y
     * no libre (desde #593 todo bloque nace con el suyo). Si no, heap descarrilado (#494): la excepción, sin corregir
     * nada —Eduardo: «si se detecta en un bloque vivo y un programa funcionando se debería producir una excepción»—.
     * Espejo de buildValidObjectsSet (miVM). */
    if (!vm->gc_descarrilo) {
        if (vistos != vm->heap_bloques) {
            vm->gc_descarrilo = 1;
            bpvm_diag_urgente("[gc] !! HEAP DESCARRILADO: el recorrido ve %u bloques y la reserva lleva %u (#593): "
                              "se ha saltado bloques o se ha inventado alguno.",
                              (unsigned) vistos, (unsigned) vm->heap_bloques);
        } else if (vm->handles.addr != NULL) {
            for (uint32_t idx = 1u; idx < vm->handles.next; idx++) {
                uint32_t a = vm->handles.addr[idx];
                if (a == 0u) continue;                                    /* slot libre */
                uint32_t hh = a - 4u;
                if (hh < vm->heap_start || hh >= vm->heap_next) continue;   /* fuera del heap: una constante */
                if (!is_valid_header(vm, hh)
                        || (bpvm_read_u32_be(vm->memory + hh) & BPVM_TAG_FREE_BIT) != 0u) {
                    vm->gc_descarrilo = 1;
                    bpvm_diag_urgente("[gc] !! HEAP DESCARRILADO: el handle %u apunta a %u, donde el recorrido no "
                                      "vio ningún bloque vivo (#593).", (unsigned) idx, (unsigned) hh);
                    break;
                }
            }
        }
    }
}

/* ¿`header_addr` es el inicio de una cabecera de bloque real? Usa el bitmap
 * fresco del GC en curso. Rechaza desalineadas o fuera de rango. */
static int is_valid_header(const bpvm_t* vm, uint32_t header_addr) {
    if (vm->gc_valid_map == NULL) return 0;
    if (header_addr < vm->heap_start || header_addr >= vm->heap_next) return 0;
    uint32_t off = header_addr - vm->heap_start;
    if ((off & 3u) != 0) return 0;          /* no alineada a 4 → no es cabecera */
    uint32_t word = off / 4u;
    return (vm->gc_valid_map[word / 8u] >> (word % 8u)) & 1u;
}

static int is_heap_ref(const bpvm_t* vm, uint32_t v) {
    if (v < vm->heap_start || v >= vm->heap_next) return 0;
    if (v < vm->heap_start + 4) return 0;
    /* Camino 1 (H-008): un ref real apunta a user_ref = cabecera + 4. Validamos
     * que (v-4) sea una cabecera REAL, no la vieja heurística de tipo (que
     * aceptaba enteros a mitad de objeto como falsas raíces y los pisaba). */
    return is_valid_header(vm, v - 4);
}

/* ═══ #648 (4-oct) — EL MARCADO SIN RECURSIÓN ═════════════════════════════════
 *
 * Marcaba llamándose a sí mismo por cada referencia: una lista enlazada de N nodos bajaba N niveles, 32 B de pila
 * cada uno en la Pico, y una de ~360 desbordaba la tarea de la VM —STACK OVERFLOW y la placa colgada, sin decir nada
 * (medido el 4-oct, en la revisión de H12)—. Ahora, una PILA DE MARCADO explícita y acotada: marcar un bloque es
 * ponerle la marca y apilarlo; vaciar la pila es escanear los hijos de lo apilado (que se marcan y se apilan a su vez).
 * Una lista no pasa nunca de un elemento: la pila sólo crece con bloques ANCHOS (un array de referencias). Si se
 * llena, lo que no cabe queda marcado y sin escanear, se apunta, y al final de la fase de marcado se REPASA el heap:
 * por cada bloque marcado, sus hijos —y otra vuelta si se volvió a llenar—. La pila, estática: el GC para a todos
 * (stop-the-world) y no hay dos a la vez. Espejo de markObject en la VM-Java (allí la pila es de Java y no se llena). */
#define GC_PILA_N 256u
static uint32_t s_gc_pila[GC_PILA_N];   /* user_ref de bloques marcados con los hijos por escanear */
static uint32_t s_gc_pila_n = 0;
static int      s_gc_desbordada = 0;     /* alguno no cupo: sus hijos, en el repaso */

/* `ref_word` es una PALABRA de referencia tal cual vive en pila/heap: un HANDLE
 * tageado (idx|TAG en la palabra baja) o una dirección cruda/constante sin tag.
 * bpref_deref la resuelve a user_ref (tabla si tageada, identidad si no) — espejo del
 * refDeref del scanRegion de miVM. Sin esto, un handle (idx|TAG > heap_next) se
 * rechazaría como no-heap y NADA vivo se marcaría. Marca el bloque (si es uno real, vivo y sin marcar) y lo apila. */
static void gc_marca_uno(bpvm_t* vm, uint32_t ref_word) {
    bpref_t rr; rr.v = ref_word;
    uint32_t user_ref = bpref_deref(vm, rr);
    if (!is_heap_ref(vm, user_ref)) return;
    /* V8 H9 (#786) — AL DESCARGAR UN OVERLAY SÓLO VALEN LOS HANDLES. El recorrido es conservador: un entero que cae justo
     * en un objeto (un desplazamiento de una vtable de Core, la vuelta de un marco) lo retiene de más, y normalmente da
     * igual. Pero unload pregunta qué sigue vivo de verdad, y ahí eso sería un «sigue vivo» falso. Una palabra sin TAG
     * nunca es una referencia a un objeto del heap (bpref_deref): el resto del tiempo se deja como está, por las natives.
     * V8 #833: las pilas BP y los bloques de datos ya no llegan aquí con un número (gc_es_referencia, siempre); esto
     * queda para lo demás, sobre todo las pilas de C de las natives. */
    if ((ref_word & BPVM_HANDLE_TAG) == 0u && vm->overlay != NULL && vm->overlay->cerrado && bpvm_sabotaje_overlay != 9) return;
    uint32_t header_addr = user_ref - 4;
    uint32_t tag = bpvm_read_u32_be(vm->memory + header_addr);
    if (tag & BPVM_TAG_MARK_BIT) return;   /* ya marcado */
    if (tag & BPVM_TAG_FREE_BIT) return;   /* libre, no marcar */
    bpvm_write_u32_be(vm->memory + header_addr, tag | BPVM_TAG_MARK_BIT);
    if (s_gc_pila_n < GC_PILA_N) s_gc_pila[s_gc_pila_n++] = user_ref;
    else s_gc_desbordada = 1;              /* marcado, y sus hijos en el repaso */
}

/* Los hijos de un bloque YA marcado: lo que antes era la recursión. */
static void gc_hijos(bpvm_t* vm, uint32_t user_ref) {
    uint32_t tag = bpvm_read_u32_be(vm->memory + user_ref - 4);
    int type = (int)((tag & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT);
    uint32_t length = bpvm_read_u32_be(vm->memory + user_ref);

    if (type == BPVM_TYPE_ARRAY_REF) {
        for (uint32_t i = 0; i < length; i++) {
            /* H1.2a (V4): elemento ref = 8 bytes (stride 8); la dirección va en la
             * palabra baja (big-endian) → read_i64 y (uint32_t) toma los 32 bajos. */
            uint32_t slot = (uint32_t) bpvm_read_i64_be(vm->memory + user_ref + 4 + i * 8);
            gc_marca_uno(vm, slot);
        }
    } else if (type == BPVM_TYPE_OBJECT) {
        /* length = class_ptr. Lee field_bitmap del descriptor y traza
         * cada field marcado como ref. Sube por parent_offset para
         * incluir los heredados (sus bits viven en el bitmap del propio
         * descriptor también porque ModWriter los copia al heredar; pero
         * para descriptors cross-module L2 v3 con bitmap propio sólo,
         * tendríamos que subir aquí. F2 v1 hace sólo el bitmap directo
         * — F3 generaliza). */
        uint32_t cls_ptr = length;
        uint16_t num_fields = bpvm_read_u16_be(vm->memory + cls_ptr
                                                + BPVM_CLS_OFF_NUM_FIELDS);
        uint16_t bw = bpvm_read_u16_be(vm->memory + cls_ptr
                                        + BPVM_CLS_OFF_BITMAP_WORDS);
        uint32_t fbm_base = cls_ptr + BPVM_CLS_OFF_FIELD_BITMAP;
        for (uint32_t i = 0; i < num_fields; i++) {
            uint32_t word = bpvm_read_u32_be(vm->memory + fbm_base + (i / 32) * 4);
            if (word & (1u << (i & 31))) {
                /* H1.2a (V4): campo ref = 8 bytes (2 slots, bit en el slot base);
                 * dirección en la palabra baja → read_i64 + (uint32_t) low32. */
                uint32_t slot = (uint32_t) bpvm_read_i64_be(vm->memory + user_ref + 4 + i * 4);
                gc_marca_uno(vm, slot);
            }
        }
        (void) bw;
    }
}

/* Escanea lo apilado hasta que no quede nada (lo que se va marcando entra por arriba). */
static void gc_vacia(bpvm_t* vm) {
    while (s_gc_pila_n > 0) gc_hijos(vm, s_gc_pila[--s_gc_pila_n]);
}

/* Una RAÍZ: se marca y se escanea todo lo que alcanza. Conserva el nombre de siempre —lo usan como función las raíces
 * de la GUI y de los eventos—, pero ya no recurre (#648). */
static void mark_recursive(bpvm_t* vm, uint32_t ref_word) {
    gc_marca_uno(vm, ref_word);
    gc_vacia(vm);
}

/* #648 — EL REPASO, si la pila se llenó: por cada bloque marcado del heap, sus hijos (los que estén sin marcar se
 * marcan y se escanean); otra vuelta si se volvió a llenar. Recorre el heap como build_gc_valid_map, que ya lo validó
 * en este mismo GC. */
static void gc_repasa(bpvm_t* vm) {
    while (s_gc_desbordada) {
        s_gc_desbordada = 0;
        uint32_t cur = vm->heap_start;
        while (cur < vm->heap_next) {
            uint32_t total = block_total_size(vm, cur);
            if (total == 0 || total > vm->heap_top - vm->heap_start) break;   /* el mapa ya lo habría dicho */
            uint32_t tag = bpvm_read_u32_be(vm->memory + cur);
            if ((tag & BPVM_TAG_MARK_BIT) && !(tag & BPVM_TAG_FREE_BIT)) {
                gc_hijos(vm, cur + 4);
                gc_vacia(vm);
            }
            cur += total;
        }
    }
}

#ifdef BPVM_GUI
/* #302 — adaptador visitor→mark: gui.c enumera sus objptr (opacos para él) y
 * aquí los marcamos. Así gui.c sigue sin saber nada de la VM y mark_recursive
 * sigue siendo static. */
static void gui_mark_visit(void* ctx, uint32_t objptr) {
    mark_recursive((bpvm_t*) ctx, objptr);
}
#endif

/* V8 #833 (17-nov) — ¿ES `v`, LEÍDA EN `addr`, LA MITAD BAJA DE UNA REFERENCIA VIVA? La regla de Eduardo: «no hay nada
 * incorrecto en que busque números de 4 bytes, pero antes de dar por bueno que es una referencia ha de verificar que el
 * contador coincide». En la memoria de BP —las pilas de los hilos y los bloques de datos de los módulos— una referencia
 * es un handle de 8 bytes: su contador (la generación) delante y su número con la marca (BPVM_HANDLE_TAG) detrás.
 * Cuenta si lleva la marca, su número está en la tabla y los 4 bytes de delante —dentro de la región, desde `lo`— son
 * el contador del slot: lo que mira bpvm_ref_dead cuando BP usa una referencia. No cuentan un número (lo que hacía #833:
 * un `minLibre` o un `TOPE_LOG` que valía justo la dirección de un objeto lo retenía), la mitad «contador» de una
 * referencia ni una referencia caducada (la de un objeto que su dueño soltó: su slot, reciclado, ya es de otro). Nada
 * de lo que BP pueda usar se queda fuera: lo que se escribe ahí lleva siempre su contador vivo (el censo de #833). Las
 * pilas de C de las natives no pasan por aquí (2d–2f): allí las direcciones directas son legítimas. Con el sabotaje
 * (SÓLO PRUEBAS: raices_smoke y test-raices), el recorrido de antes de #799: cualquier palabra cuenta. */
static int gc_es_referencia(const bpvm_t* vm, uint32_t lo, uint32_t addr, uint32_t v) {
    if (bpvm_sabotaje_raices) return 1;
    if ((v & BPVM_HANDLE_TAG) == 0u) return 0;
    if (addr < lo + 4u) return 0;                 /* su contador quedaría fuera de la región */
    uint32_t idx = v & ~BPVM_HANDLE_TAG;
    if (vm->handles.gen == NULL || idx == 0u || idx >= vm->handles.next) return 0;
    return bpvm_read_u32_be(vm->memory + addr - 4u) == vm->handles.gen[idx];
}

/* V8 #740 — la marca de la pila de un hilo vivo (gc_mark_phase), por su cabecera: 8 B antes de su base. Si ahí no hay
 * un bloque vivo, la pila de un hilo que aún corre se ha soltado o nunca fue del heap: no pasa, y si pasa, que se oiga.
 * Espejo de gcLocked (miVM). */
static void gc_marca_pila(bpvm_t* vm, const bpvm_thread_t* tc) {
    uint32_t h = tc->stack_base - 8u;
    uint32_t tag = is_valid_header(vm, h) ? bpvm_read_u32_be(vm->memory + h) : BPVM_TAG_FREE_BIT;
    if (tag & BPVM_TAG_FREE_BIT) {
        bpvm_diag_urgente("[gc] !! la pila del hilo t%d (%u) no es un bloque vivo del heap (#740)",
                          (int) tc->id, (unsigned) tc->stack_base);
        return;
    }
    if (!(tag & BPVM_TAG_MARK_BIT)) bpvm_write_u32_be(vm->memory + h, tag | BPVM_TAG_MARK_BIT);
}

static void gc_mark_phase(bpvm_t* vm) {
    /* Camino 1 (H-008): (re)construir el set de cabeceras reales ANTES de marcar,
     * para que el scan conservativo no tome enteros por punteros. */
    build_gc_valid_map(vm);
    /* V7 #494 — con el recorrido descarrilado el mapa está truncado: marcar con él (y luego barrer) se
     * llevaría objetos VIVOS. Este GC no hace nada más; la reserva que lo pidió lanza la excepción. */
    if (vm->gc_descarrilo) return;
    s_gc_pila_n = 0;          /* #648: la pila de marcado, vacía (un GC anterior la deja así, pero no se supone) */
    s_gc_desbordada = 0;
    /* 1. Stacks de threads (V7/H12, etapa 2: los de la cola, una vuelta). */
    for (const bpvm_thread_t* tc = bpvm_hilos_primero(vm); tc; tc = bpvm_hilos_siguiente(vm, tc)) {
        int t = tc->id;
        /* V8 #740 — un hilo que acabó DEL TODO (el que bpvm_hilos_recoger saca de la cola) ya no es raíz: su pila es un
         * bloque del heap que este barrido suelta, y escanearla en el GC siguiente sería leer lo de quien la reutilice.
         * El mismo criterio que miVM, que no mira los TERMINATED. */
        if (bpvm_hilo_acabado(vm, tc)) continue;
        /* V8 #740 — y la PILA de los demás, que es un byte[] del heap SIN handle: nadie más la alcanza, así que la marca
         * su hilo mientras viva (la del main es fija, fuera del heap). Sin hijos que escanear. */
        if (tc != vm->hilo_main) gc_marca_pila(vm, tc);
        uint32_t lo = tc->stack_base;
        uint32_t hi = tc->sp;
        /* #355 — QUE SE VEA LO QUE SE ESCANEA. El marcado daba 44 bytes vivos con
         * cuatro cadenas en uso, asi que o no mira donde debe, o mira bien y no
         * reconoce lo que hay. Estas dos cifras lo separan: cuantas PALABRAS
         * recorre y cuantas resultan ser referencias al heap. Si recorre 0, el
         * rango esta mal; si recorre miles y reconoce 0, el problema es el
         * reconocimiento. */
        uint32_t palabras = 0, refs = 0;
        for (uint32_t addr = lo; addr + 4 <= hi; addr += 4) {
            uint32_t v = bpvm_read_u32_be(vm->memory + addr);
            palabras++;
            /* V8 #799 (13-nov; Eduardo: «OK») — EN LA PILA DE UN HILO BP, SÓLO LOS HANDLES. Una palabra sin TAG nunca es
             * ahí una referencia a un objeto del heap: las referencias van como handles, y una dirección cruda sólo vive
             * en las pilas de C de las natives (los pasos 2d-2f, que siguen conservadores). Un entero que caía justo en
             * un objeto lo retenía: con Core en un pack el heap empieza donde viven los enteros pequeños (medido en el
             * micro simulado: un File en la 2944, y un entero 2944 en la pila). Lo de #786 al descargar, siempre.
             * miVM, lo mismo (scanRegion de las pilas). V8 #833: y con el contador de la referencia, que coincida. */
            if (!gc_es_referencia(vm, lo, addr, v)) continue;
            {   /* ¿esta palabra apunta a un bloque real del heap? */
                bpref_t rr; rr.v = v;
                uint32_t ur = bpref_deref(vm, rr);
                if (is_heap_ref(vm, ur)) refs++;
            }
            mark_recursive(vm, v);
        }
        bpvm_diag("[gc] pila t%d: rango [%u..%u) = %u palabras, %u son refs al heap",
                  t, (unsigned) lo, (unsigned) hi, (unsigned) palabras, (unsigned) refs);
    }
    /* 2. allocAnchor por thread: objeto anclado durante el unwind de un
     *    RuntimeError (F5), raíz mientras no esté en la pila (H-001/GC-2). */
    for (const bpvm_thread_t* tc = bpvm_hilos_primero(vm); tc; tc = bpvm_hilos_siguiente(vm, tc)) {
        uint32_t anchor = (uint32_t) tc->alloc_anchor;
        if (anchor != 0) mark_recursive(vm, anchor);
    }
    /* 2a-bis. #430 — la excepcion PREFABRICADA del OOM (idea de Eduardo):
     *     construida en el prologo del RUN, sin mas referencia que esta raiz.
     *     Tiene que sobrevivir TODAS las colectas para que lanzarla, cuando
     *     no queda memoria ni para contar el error, no aloje nada. */
    if (vm->oom_exc.v != 0) mark_recursive(vm, (uint32_t) vm->oom_exc.v);
    if (vm->heap_exc.v != 0) mark_recursive(vm, (uint32_t) vm->heap_exc.v);   /* V7 #494: la del heap descarrilado */
    /* 2b. #302 — raíces del GUI: los objptr ligados a widgets (bind_click) y la
     *     cola de eventos viven en GLOBALS C (gui.c), FUERA de vm->memory → el
     *     scan conservador no los ve. Sin esto, un objeto BP cuyo único holder
     *     es el widget se recolecta EN VIVO y el siguiente clic es un UAF real.
     *     Además, mantenerlo vivo hace sólido el regen del despacho: el slot del
     *     handle nunca se recicla mientras el widget lo retenga. */
#ifdef BPVM_GUI
    bpvm_gui_visit_roots(gui_mark_visit, vm);
#endif
    /* 2c. H5.c — la cola de eventos vive en el struct de la VM, fuera de
     *     vm->memory: el receptor y los argumentos-referencia de un evento
     *     pendiente no los ve el scan conservativo. Sin esto, un objeto cuyo
     *     único holder es un evento en cola se recolecta EN VIVO. */
    bpvm_event_mark_roots(vm, mark_recursive);
    /* 2d. #302 paso 3 — LA PILA DE C DEL NATIVE COMPILADO (idea de Eduardo:
     *     que el GC mire donde el native ya tiene sus handles, en vez de
     *     obligar al native a apartarlos a un shadow stack).
     *
     *     Si esta colecta la disparó una alocación hecha DESDE un thunk AOT
     *     (un helper como string_concat), los handles que el native retiene
     *     están en sus locales de C y en registros — y hasta hoy no los veía
     *     nadie: `make test-aotgc` demostró que un intermedio de
     *     `"valor " + intToString(n)` se reciclaba en mitad de la expresión,
     *     imprimiendo NULs con status=OK. Corrupción MUDA, y en host.
     *
     *     El rango: desde este frame (el GC corre más hondo en la MISMA pila:
     *     native → helper → alloc → gc) hasta el techo que apuntó
     *     `aot_call_guarded` al entrar al thunk más externo. Se recorre
     *     palabra a palabra dándoselo a `mark_recursive`, que ya valida — es
     *     EXACTAMENTE lo que el paso 1 hace con la pila BP, que también es
     *     conservadora. Un falso positivo retiene de más una colecta;
     *     este GC no compacta, así que retener nunca corrompe. (Heap.compact
     *     sí mueve, #595, pero nunca con una native a medias: la rechaza.)
     *
     *     El `setjmp` no es un salto: es el truco clásico (Boehm) para VOLCAR
     *     los registros preservados a la pila. Un handle puede vivir SOLO en
     *     un registro que nadie del camino native→GC haya tocado; setjmp los
     *     guarda todos en `regs`, que es un local de este frame y cae dentro
     *     del rango escaneado.
     *
     *     Con el callctx sin thunk activo (tc==NULL), cero trabajo: los
     *     programas sin AOT no pagan nada. Y en SMP el callctx es TLS por
     *     worker. Los demás workers están aparcados en frontera de quantum O,
     *     desde V7/H12, esperando a este mundo DENTRO de una native (una reserva,
     *     la zona, el puente): ésas apuntaron su pila para el 2f. Antes aquí
     *     decía «nunca a mitad de un native», y con dos runs no era verdad. */
    /* 2e. V7/H5 P2b.1.c / P2b.3 — LAS NATIVES PARADAS EN SU EJECUTOR: suspendidas, o esperando a que el
     *     worker corra este mismo GC por ellas. Su estado de C —sus variables, y los registros, que volcó un
     *     setjmp antes de pasar el testigo— está en la pila del ejecutor, desde donde se paró hasta el techo
     *     que apuntó su native más externa. Nadie más lo ve: la native no corre, así que el escaneo de abajo
     *     (el del native en curso) no la cubre. Palabra a palabra y conservador, como ese. */
    for (const bpvm_thread_t* th = bpvm_hilos_primero(vm); th; th = bpvm_hilos_siguiente(vm, th)) {
        int t = th->id;
        const struct bpvm_nativa* nv = th->nativa;
        if (nv == NULL || (nv->estado != BPVM_NATIVA_SUSPENDIDA && nv->estado != BPVM_NATIVA_PIDE_GC)) continue;
        if (nv->cc_nativa.cstack_hi == 0) {
            /* Sin marcos de native vivos: pide el GC tras salir de ella (construyendo la excepción con la que
             * lanzó, ya fuera del longjmp). No hay pila que escanear. */
            bpvm_diag("[gc] el ejecutor del hilo %d pide este GC sin native viva (lanzando su excepción)", t);
            continue;
        }
        {
            uintptr_t lo = (nv->sp_parado + 3u) & ~(uintptr_t) 3u;
            uintptr_t hi = nv->cc_nativa.cstack_hi;
            uint32_t palabras = 0;
            for (uintptr_t a = lo; a + 4u <= hi; a += 4u) {
                uint32_t v;
                memcpy(&v, (const void*) a, 4);
                palabras++;
                mark_recursive(vm, v);
            }
            bpvm_diag("[gc] pila C de la native %s del hilo %d (en su ejecutor): [%p..%p) = %u palabras",
                      nv->estado == BPVM_NATIVA_PIDE_GC ? "que pide este GC" : "SUSPENDIDA",
                      t, (void*) lo, (void*) hi, (unsigned) palabras);
        }
    }
    /* 2f. V7/H12 — LAS NATIVES DE OTRO RUN QUE ESPERAN A ESTE MUNDO PARADO DENTRO DE SÍ MISMAS (una reserva que
     *     encontró a este colector trabajando, la zona de rascar, el puente): cada una dejó su trozo de pila de C, con
     *     los registros volcados, en la lista de la cola (bpvm_aparcada_poner). Con un run no hay ninguna. Palabra a
     *     palabra y conservador, como el 2d. */
    if (vm->smp != NULL) {
        for (const bpvm_aparcada_t* p = vm->smp->aparcadas; p != NULL; p = p->sig) {
            uint32_t palabras = 0;
            for (uintptr_t a = p->lo; a + 4u <= p->hi; a += 4u) {
                uint32_t v;
                memcpy(&v, (const void*) a, 4);
                palabras++;
                mark_recursive(vm, v);
            }
            vm->smp->nativas_aparcadas++;   /* con el mundo parado: sólo el colector lo toca */
            bpvm_diag("[gc] pila C de una native de otro run, aparcada por este mundo: [%p..%p) = %u palabras",
                      (void*) p->lo, (void*) p->hi, (unsigned) palabras);
        }
    }
    {
        bpvm_aot_callctx_t* cc = bpvm_aot_callctx();
        if (cc->tc != NULL && cc->cstack_hi != 0) {
            jmp_buf regs;
            if (setjmp(regs) == 0) { /* volcado de registros, no un salto */ }
            uintptr_t lo = (uintptr_t) &regs;
            uintptr_t marca = (uintptr_t) &cc;         /* otro local: el menor manda */
            if (marca < lo) lo = marca;
            lo = (lo + 3u) & ~(uintptr_t) 3u;
            uintptr_t hi = cc->cstack_hi;
            uint32_t palabras = 0, refs = 0;
            for (uintptr_t a = lo; a + 4u <= hi; a += 4u) {
                uint32_t v;
                memcpy(&v, (const void*) a, 4);        /* palabra NATIVA, no BE */
                palabras++;
                {   bpref_t rr; rr.v = v;
                    uint32_t ur = bpref_deref(vm, rr);
                    if (is_heap_ref(vm, ur)) refs++;
                }
                mark_recursive(vm, v);
            }
            /* V7/H5 P2b.3 — aquí sólo llega una native que corre en la pila del WORKER (sin ejecutor, por
             * falta de memoria): las de un ejecutor le piden el GC al worker y se escanean arriba (2e). Que lo
             * diga: es la forma de saber, en el artefacto, por qué pila corre una native. */
            bpvm_diag("[gc] pila C del native (en la del worker, sin ejecutor): [%p..%p) = %u palabras, %u refs",
                      (void*) lo, (void*) hi, (unsigned) palabras, (unsigned) refs);
        }
    }
    /* 3. GC-2: data blocks de módulo. Consts + globales de módulo viven en
     *    [data_start, code_start) (crecen hacia atrás desde CS). Un global que
     *    apunte a heap es una RAÍZ; sin escanearlo se recolecta en vivo (UAF).
     *    Espejo del getDataRegions de la VM-Java.
     *    V8 #833 (17-nov) — SÓLO LAS REFERENCIAS VIVAS, como en las pilas (gc_es_referencia). Era conservador: un
     *    número que valía justo la dirección de un objeto lo retenía, y con Core en un pack el heap empieza donde viven
     *    los números corrientes. La prueba de resistencia: en la C6, `minLibre` retuvo tres bloques de 0,9 a 1,1 KB; en
     *    la Pico 2, la constante TOPE_LOG (65536), uno de 1928 B hasta el final; y los dos partían el heap. */
    /* V8 H9 (#786) — un overlay que se está descargando ya no es raíz: lo que sólo alcanzan sus globales, se va. */
    int con_datos = (vm->overlay != NULL && vm->overlay->cerrado) ? vm->overlay->modulos : vm->module_count;
    for (int i = 0; i < con_datos; i++) {
        const bpvm_module_t* m = &vm->modules[i];
        uint32_t lo = m->data_start;
        uint32_t hi = m->data_start + m->data_size;
        for (uint32_t addr = lo; addr + 4 <= hi; addr += 4) {
            uint32_t v = bpvm_read_u32_be(vm->memory + addr);
            if (!gc_es_referencia(vm, lo, addr, v)) continue;
            mark_recursive(vm, v);
        }
    }
    /* #648 — si la pila de marcado se llenó con alguna raíz, lo marcado y sin escanear: el repaso. */
    gc_repasa(vm);
    /* 4. V7 #668 — lo pendiente de destruir, raíz; y lo que tiene destructor y nadie alcanza NO se suelta: se resucita
     *    y pasa a pendientes (lo destruye Core.__destruyePendientes, entre cuantos). Tras TODAS las raíces y su repaso:
     *    lo que queda sin marcar es lo inalcanzable de verdad. Antes de los Files y de los barridos. */
    bpvm_destruir_en_el_gc(vm, mark_recursive);
    gc_repasa(vm);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * V8 #718 (30-oct) — LOS HUECOS, EN LISTAS POR TAMAÑO.
 *
 * Hasta hoy los huecos iban en UNA lista, en orden de dirección: la reserva la recorría desde la cabeza y se quedaba
 * con el primero que le valía. La POLÍTICA es buena y se queda (la de #355, abajo): el primero por dirección empaqueta
 * los objetos abajo y deja libre el final, que vuelve al bump. Lo malo era el MECANISMO: con k huecos, una reserva que
 * no cabía en ninguno daba k pasos, cada vez —en la PSRAM, un fallo de caché cada uno— (Eduardo: «lo que si veo lento
 * es en el caso de tener una lista larga de huecos»); y el barrido rehacía la lista buscando el sitio de cada hueco
 * desde la cabeza: cuadrático (#715).
 *
 * Ahora, 48 listas (vm->huecos_*): una por cada tamaño exacto de 12 a 124 B —lo que más se reserva— y una por potencia
 * de dos desde 128 B. Cada una, en orden de dirección: su cabeza es su hueco más bajo. Un mapa de 64 bits dice cuáles
 * tienen huecos. Reservar elige EL MISMO hueco que la lista única —el de dirección más baja entre los que valen—
 * comparando sólo las cabezas de las listas que pueden valer, que están en la VM y no en el heap: no se recorre nada,
 * y en la PSRAM sólo se toca el hueco elegido. Medido en una copia (FICHAS #718): coloca exactamente igual que antes
 * —los mismos GC, «No space», techo y huecos— y los pasos por reserva bajan de 5–38 a ~1. El «best fit» (la lista más
 * pequeña que vale), más simple, FRAGMENTABA: hasta el doble de «No space» con tamaños como los de los programas.
 *
 * Dar de alta un hueco lo pone en su sitio por dirección, recorriendo su lista desde el DEDO (el último dado de alta
 * en ella) si está por debajo: el reparto sube por el heap y el siguiente suele caer detrás. Al barrer y al compactar
 * las altas llegan por dirección y el dedo es la cola: un paso cada una. El dedo es siempre un hueco de su lista: el
 * alta lo pone, sacar ese hueco lo pasa al de delante, vaciar lo pone a 0.
 *
 * Fuera del GC no se funde: lo que suelta un owner entra en su lista tal cual, y el barrido siguiente junta los huecos
 * seguidos (lo hace con todo lo libre que encuentra). Antes de decir «No space» la reserva colecta y reintenta: no se
 * pierde nada. Con el GC apagado, dos owners vecinos se quedarían separados.
 *
 * El bloque no cambia: un hueco es [FREE][tamaño@+4][siguiente@+8], de 12 B como mínimo.
 *
 * ── #355 · propuesta de Eduardo, 2-ago: POR QUÉ POR DIRECCIÓN ──────────────
 *
 * ANTES se insertaba en la CABEZA, y la lista acababa al revés, de mayor a menor dirección: servir el primero era servir
 * SIEMPRE desde el hueco más alto —el gran bloque menguante pegado al techo, que es justo el que no hay que tocar—. Los
 * objetos se quedaban pegados arriba, la cola del heap no quedaba libre nunca y `heap_next` NO RETROCEDÍA JAMÁS (el
 * barrido sólo lo baja si el último tramo libre llega hasta él): el "recupera 0 B" de todos los logs de la placa,
 * colecta tras colecta, con 48 bytes vivos. Por dirección, las reservas se empaquetan abajo y el final queda libre.
 * Elegir por tamaño sin mirar la dirección (el «best fit» de arriba) devolvía parte de aquello.
 * ═══════════════════════════════════════════════════════════════════════════ */
static uint32_t g_altas = 0;   /* #355: huecos dados de alta (la línea del GC) */

/* La lista de un hueco de `t` B (múltiplo de 4, de 12 o más): de las exactas, la (t-12)/4; desde 128 B, la de su
 * potencia de dos (la última, también lo que pase de 64 MB). */
static inline BPVM_EN_LINEA uint32_t huecos_lista(uint32_t t) {
    if (t < 128u) return (t - BPVM_MIN_FREE_BLOCK) >> 2;
    uint32_t c = BPVM_HUECOS_EXACTAS + (31u - (uint32_t) __builtin_clz(t)) - 7u;
    return c < BPVM_HUECOS_LISTAS ? c : BPVM_HUECOS_LISTAS - 1u;
}

/* El hueco más pequeño que puede haber en la lista c. */
static uint32_t huecos_minimo(uint32_t c) {
    return (c < BPVM_HUECOS_EXACTAS) ? BPVM_MIN_FREE_BLOCK + 4u * c : 1u << (c - BPVM_HUECOS_EXACTAS + 7u);
}

void bpvm_huecos_vaciar(bpvm_t* vm) {
    memset(vm->huecos_cab, 0, sizeof vm->huecos_cab);
    memset(vm->huecos_dedo, 0, sizeof vm->huecos_dedo);
    vm->huecos_mapa[0] = vm->huecos_mapa[1] = 0u;
}

/* Un hueco de la lista c, mirado antes de fiarse de él (huecos_nodo: su tamaño, si es un hueco de esa lista dentro del
 * heap; 0 si no). Si no lo es, la lista está rota: se dice, y se vacían TODAS (los huecos siguen marcados en el heap y
 * el barrido siguiente los recupera).
 *
 * #355 — DETRÁS DEL HEAP ESTÁ LA PILA (pregunta de Eduardo, y la respuesta era mala). El mapa es
 *
 *   [ módulos ][ HEAP →→→ ][ PILA del thread main ][ pilas del resto ]
 *               heap_start  stack_base
 *
 * o sea que el heap acaba EXACTAMENTE donde empiezan los locales y los frames del programa. El camino de bump no puede
 * cruzar (comprueba el techo). Una lista SÍ podía: su siguiente sale de una palabra LEÍDA DE LA MEMORIA (el `next` del
 * hueco anterior). Con esa palabra corrompida —la misma que en la Pico valía 0xC30C0000— el recorrido se iba a la zona
 * de pilas, se entregaba esa dirección como bloque libre, y quien la pidió escribía su objeto ENCIMA DE LA PILA:
 * corrupción en un sitio donde el GC ni mira. Aquí se corta, y se dice por el canal urgente, que sobrevive a un cuelgue.
 * V8 #718: y además, que sea un hueco (la marca FREE) y de esa lista (su tamaño).
 *
 * Lo que lo dice va APARTE, fuera de línea (`cold`): el camino de la reserva (try_allocate_inner y add_to_free_list)
 * va a la SRAM en la RP2350 (BPVM_EN_SRAM: en la imagen P todo lo demás corre desde la flash por la caché del XIP, y
 * traer ese camino de la flash en cada reserva costaba ~0,6 µs por línea de 8 B; FICHAS #718), y lo que no pasa nunca
 * no tiene que ocupar sitio en él. */
static void __attribute__((noinline, cold)) huecos_rota(bpvm_t* vm, uint32_t a, uint32_t c) {
    if (a < vm->heap_start || a + BPVM_MIN_FREE_BLOCK > vm->heap_top) {
        bpvm_diag_urgente("[gc] !! LISTA DE LIBRES ROTA: el nodo %u (lista %u) cae fuera del heap [%u..%u). "
                          "Detras del heap estan las PILAS: servir ese bloque habria escrito encima de los locales "
                          "del programa. Se abandonan las listas y se reserva por bump.",
                          (unsigned) a, (unsigned) c, (unsigned) vm->heap_start, (unsigned) vm->heap_top);
    } else {
        uint32_t tag = bpvm_read_u32_be(vm->memory + a), s = bpvm_read_u32_be(vm->memory + a + 4);
        bpvm_diag_urgente("[gc] !! BLOQUE LIBRE IMPOSIBLE en %u (lista %u): etiqueta %08x, dice medir %u B y "
                          "acabaria en %u (el heap acaba en %u). Se abandonan las listas: entregarlo pisaria lo que "
                          "no es suyo.", (unsigned) a, (unsigned) c, (unsigned) tag, (unsigned) s,
                          (unsigned) (a + s), (unsigned) vm->heap_top);
    }
    bpvm_huecos_vaciar(vm);
}

/* El tamaño del hueco `a` de la lista c, o 0 si no lo es (y entonces, huecos_rota). */
static inline BPVM_EN_LINEA uint32_t huecos_nodo(bpvm_t* vm, uint32_t a, uint32_t c) {
    if (a >= vm->heap_start && a + BPVM_MIN_FREE_BLOCK <= vm->heap_top) {
        uint32_t tag = bpvm_read_u32_be(vm->memory + a), s = bpvm_read_u32_be(vm->memory + a + 4);
        if ((tag & BPVM_TAG_FREE_BIT) && s >= BPVM_MIN_FREE_BLOCK && a + s <= vm->heap_top && huecos_lista(s) == c)
            return s;
    }
    huecos_rota(vm, a, c);
    return 0u;
}

/* Da de alta [addr, addr+size) como hueco, en su lista y en su sitio por dirección: desde el dedo si está por debajo,
 * si no desde la cabeza. */
static void BPVM_EN_SRAM add_to_free_list(bpvm_t* vm, uint32_t addr, uint32_t size) {   /* #718: en la SRAM de la RP2350 */
    uint8_t* mem = vm->memory;
    /* #355 — ÚLTIMA PUERTA. Esta palabra de +4 es la ÚNICA que block_total_size()
     * devuelve tal cual, sin clamp ni recálculo (camino de bloque libre). Todo el
     * recorrido del heap se apoya en ella, así que un valor imposible aquí es un
     * descarrilamiento garantizado unas cuantas reservas más tarde, ya sin rastro
     * de quién lo escribió. Que se cace EN LA ESCRITURA, no en la lectura. */
    if (size < BPVM_MIN_FREE_BLOCK || addr + size > vm->heap_top) {
        bpvm_diag_urgente("[gc] !! ALTA IMPOSIBLE en la lista de libres: bloque en %u de %u B "
                  "(minimo %u, y el heap acaba en %u). No se da de alta: dejarlo entrar "
                  "descarrilaria el recorrido del heap en el proximo GC.",
                  (unsigned) addr, (unsigned) size,
                  (unsigned) BPVM_MIN_FREE_BLOCK, (unsigned) vm->heap_top);
        return;
    }
    g_altas++;
    bpvm_write_u32_be(mem + addr,     BPVM_TAG_FREE_BIT);
    bpvm_write_u32_be(mem + addr + 4, size);
    uint32_t c = huecos_lista(size);
    uint32_t prev = 0u, cur = vm->huecos_cab[c], dedo = vm->huecos_dedo[c];
    if (dedo != 0u && dedo < addr) { prev = dedo; cur = bpvm_read_u32_be(mem + dedo + 8); }
    while (cur != 0u && cur < addr) {
        if (huecos_nodo(vm, cur, c) == 0u) { prev = 0u; cur = 0u; break; }   /* rota: vaciadas; éste, solo */
        prev = cur;
        cur = bpvm_read_u32_be(mem + cur + 8);
    }
    bpvm_write_u32_be(mem + addr + 8, cur);
    if (prev != 0u) bpvm_write_u32_be(mem + prev + 8, addr); else vm->huecos_cab[c] = addr;
    vm->huecos_dedo[c] = addr;
    vm->huecos_mapa[c >> 5] |= 1u << (c & 31u);
}

/* Saca `cur` de la lista c (`prev`, el de delante; 0 si es la cabeza). */
static inline BPVM_EN_LINEA void huecos_quita(bpvm_t* vm, uint32_t c, uint32_t prev, uint32_t cur) {
    uint32_t next = bpvm_read_u32_be(vm->memory + cur + 8);
    if (prev != 0u) bpvm_write_u32_be(vm->memory + prev + 8, next); else vm->huecos_cab[c] = next;
    if (vm->huecos_dedo[c] == cur) vm->huecos_dedo[c] = prev;
    if (vm->huecos_cab[c] == 0u) vm->huecos_mapa[c >> 5] &= ~(1u << (c & 31u));
}

/* Los huecos de todas las listas: cuántos, lo que suman y el mayor (la línea del GC y la información del heap). */
static void huecos_cuenta(const bpvm_t* vm, uint32_t* n, uint32_t* suma, uint32_t* mayor) {
    for (uint32_t c = 0u; c < BPVM_HUECOS_LISTAS; c++)
        for (uint32_t a = vm->huecos_cab[c]; a != 0u && *n < 100000u; a = bpvm_read_u32_be(vm->memory + a + 8)) {
            uint32_t sz = bpvm_read_u32_be(vm->memory + a + 4);
            (*n)++; *suma += sz; if (sz > *mayor) *mayor = sz;
        }
}

/* H-010 (v3.0.1): libera un bloque de objeto dejándolo CONSISTENTE (espejo del
 * freeOwnedObject de la VM-Java). Antes, OP_FREE_REF/OP_SET_FIELD_OWNER solo
 * ponían FREE_BIT sin el tamaño en +4 → block_total_size leía el class_ptr como
 * tamaño y DESINCRONIZABA el recorrido del heap (el sweep y el build_gc_valid_map
 * de Camino 1). Aquí calculamos el tamaño ANTES de tocar la cabecera y lo
 * escribimos vía add_to_free_list ([FREE_BIT][size@+4][next]) → bloque caminable
 * y reutilizable de inmediato. */
/* #355 — SUELTA LA RESERVA DE EMERGENCIA (idea de Eduardo).
 *
 * La llama el camino del THROW, no el de la reserva normal, y esa distincion es
 * TODO el diseno: si se soltara al fallar una reserva cualquiera y se reintentara,
 * se la quedaria el programa —la peticion que fallo cabria y seguiria como si
 * nada— y cuando de verdad hiciera falta construir el error ya no habria nada.
 * La reserva existe para PODER AVISAR, no para estirar el heap un poco mas.
 *
 * Se gasta una vez por RUN. Devuelve los bytes soltados (0 si ya no habia). */
uint32_t bpvm_heap_release_reserve(bpvm_t* vm) {
    uint32_t r = vm->heap_reserve;
    if (r != 0u) {
        vm->heap_reserve = 0u;
        bpvm_diag("[bpvm] heap lleno: se suelta la reserva de emergencia (%u B) "
                  "para poder construir el error", (unsigned) r);
    }
    return r;
}

/* V8 #831 — UN MUTEX QUE MUERE SUELTA SU ENTRADA de la tabla de mutex de la VM (threading.c): si el bloque es un objeto
 * de Core.Mutex, o de una hija —su clase y la cadena de padres, como INSTANCEOF—, su campo 0 (__mid) va a las sueltas,
 * y el siguiente __mutexCreate la reutiliza. Lo llaman el barrido (lo que el GC recoge) y bpvm_heap_free_block (lo que
 * suelta un dueño), los dos con el cerrojo tomado y el bloque aún entero. Antes la entrada se quedaba hasta el final del
 * RUN: cada Collections.Map lleva su Mutex, y en la Pico 2 la prueba de resistencia se quedó sin mutex hacia los 256
 * mapas. Es memoria de la VM ligada a un objeto, como la tabla de handles, que también la limpia el GC. Sin el descriptor
 * (un Core MOD7/MOD8, que no pasa por el enlace tardío), nada: como antes. */
static void soltar_si_mutex(bpvm_t* vm, uint32_t header) {
    if (vm->clase_mutex == 0u) return;
    uint32_t tag = bpvm_read_u32_be(vm->memory + header);
    if ((int) ((tag & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT) != BPVM_TYPE_OBJECT) return;
    uint32_t cur = bpvm_read_u32_be(vm->memory + header + 4u);   /* el descriptor de su clase */
    for (int n = 0; cur != 0u && n < 64; n++) {   /* 64: ninguna herencia es tan honda; un descriptor roto no da vueltas */
        if (cur == vm->clase_mutex) {
            bpvm_mutex_soltar_locked(vm, bpvm_read_i32_be(vm->memory + header + BPVM_OBJ_HEADER_SIZE));   /* __mid */
            return;
        }
        int32_t parent_off = bpvm_read_i32_be(vm->memory + cur + BPVM_CLS_OFF_PARENT_OFF);
        if (parent_off == 0) return;
        cur = (uint32_t) ((int32_t) bpvm_get_cs_for_data_addr(vm, cur) + parent_off);
    }
}

void bpvm_heap_free_block(bpvm_t* vm, uint32_t header_addr) {
    /* V7/H7 #603 (29-sep) — BAJO EL CERROJO: la lista de libres es de todos los workers. Aquí llega el FREE_REF de
     * un `var owner` (bpvm_free_owned, interp.c), que corre SIN cerrojo, mientras el alocador de otro worker recorre
     * la misma lista bajo él (bpvm_heap_alloc): con --smp=2, dos hilos soltando owners rompían el heap 10 de cada 10
     * veces (samples/OwnerSmp.bp). El barrido y la compactación también la tocan, pero con el mundo parado y el
     * cerrojo ya tomado; ésta es la única entrada desde el bytecode. Con un worker, el cerrojo no hace nada. */
    bpvm_smp_lock(vm);
    /* V7/H12, 2b (la revisión) — y soltar uno ya libre no hace nada, mirado AQUÍ, bajo el cerrojo: dos veces en la
     * lista de libres, la lista se apunta a sí misma (el nodo se enlaza consigo) y la siguiente reserva da vueltas sin
     * fin. Quien llama ya lo mira (bpvm_free_owned, con el handle), pero fuera del cerrojo: esto es lo último. */
    if ((bpvm_read_u32_be(vm->memory + header_addr) & BPVM_TAG_FREE_BIT) != 0u
            && !bpvm_la_cola.sabotaje_owner) {   /* (el sabotaje: SÓLO PRUEBAS, test_cola) */
        bpvm_smp_unlock(vm);
        return;
    }
    uint32_t size = block_total_size(vm, header_addr);
    if (size != 0) {   /* defensivo: 0 = no sabemos el tamaño, no tocar */
        soltar_si_mutex(vm, header_addr);   /* V8 #831: un Mutex con dueño, su entrada (el bloque, aún entero) */
        add_to_free_list(vm, header_addr, size);   /* #718: a su lista, sin fundirse (lo hace el barrido) */
        vm->heap_bloques--;   /* V7/H7 #593: un bloque menos */
    }
    bpvm_smp_unlock(vm);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * #656 (7-oct) — SOLTAR UN OWNER, SIN RECURSIÓN. Soltar un owner suelta en cascada sus campos owner y los elementos de
 * un array owner; era una función que se llamaba a sí misma por cada uno (bpvm_free_owned, interp.c), así que una
 * cadena de N owners bajaba N niveles de pila: en placa, con 16 KB en `run`, una larga desbordaba la tarea y la VM se
 * colgaba sin decir nada (en el PC, con megas de pila, no se veía). La familia de #648 (el marcado del GC), y el mismo
 * arreglo: una pila de trabajo pequeña y acotada —en la pila de C de quien suelta: con dos runs, dos pueden soltar a la
 * vez—. Una cadena no pasa nunca de UN elemento —la pila sólo crece con un array owner ANCHO—; si se llena, lo que no
 * cabe queda SEÑALADO en su cabecera (BPVM_TAG_SOLTANDO) y, vaciada la pila, se REPASA el heap buscándolo (otra vuelta,
 * si se volvió a llenar: acaba, cada bloque se señala una vez como mucho). Nada se escribe en los CAMPOS de un objeto
 * muerto: con dos runs, otro hilo puede estar a mitad de una instrucción sobre él.
 *
 * EL ORDEN cambia —antes, el bloque de un objeto volvía a la lista de libres DESPUÉS que los de sus hijos; ahora,
 * antes—, y no se nota: la lista de libres va ordenada por dirección y funde los vecinos por los dos lados, así que
 * acaba igual sea cual sea el orden (cambian sólo las cuentas de fusiones del diagnóstico). La VM-Java sí lo conserva
 * (allí la lista es una pila y el orden decide el siguiente hueco): imita la recursión con una pila de Java. */
#define SOLTAR_PILA_N 64u

/* La entrada de antes: nulo, handle rancio, fuera del heap o ya libre, nada (eso hace segura la cascada ante un alias);
 * si vale, su handle MUERE (bajo el cerrojo: con dos runs, el segundo que llega lo encuentra muerto y no sigue).
 * Devuelve su cabecera, o 0. (El sabotaje de test_cola: SÓLO PRUEBAS.) */
static uint32_t soltar_entra(bpvm_t* vm, bpref_t r) {
    if (bpref_is_null(r)) return 0u;
    if (bpvm_ref_dead(vm, r)) return 0u;
    uint32_t addr = bpref_deref(vm, r);
    if (addr < vm->heap_start || addr >= vm->heap_next) return 0u;
    uint32_t header = addr - 4u;
    if ((bpvm_read_u32_be(vm->memory + header) & BPVM_TAG_FREE_BIT) != 0u) return 0u;
    if (bpvm_la_cola.sabotaje_owner) bpvm_handle_kill(vm, r);
    else if (!bpvm_handle_kill(vm, r)) return 0u;
    return header;
}

/* Un bloque ya muerto, a la pila de trabajo; si no cabe, señalado para el repaso. */
static void soltar_apila(bpvm_t* vm, uint32_t header, uint32_t* pila, uint32_t* n, int* desborde) {
    if (*n < SOLTAR_PILA_N) {
        pila[(*n)++] = header;
        return;
    }
    bpvm_write_u32_be(vm->memory + header, bpvm_read_u32_be(vm->memory + header) | BPVM_TAG_SOLTANDO);
    *desborde = 1;
}

/* Un bloque ya muerto: sus hijos owner entran (mueren y se apilan) y el bloque vuelve a la lista de libres. Con dos
 * runs el hueco no vuelve todavía: se lo lleva el siguiente GC —otro hilo, en el otro run, puede estar a mitad de una
 * instrucción sobre este objeto, y devuelto ya, el hueco podía ser de uno nuevo—. Con un run, en el acto. */
static void soltar_uno(bpvm_t* vm, uint32_t header, uint32_t* pila, uint32_t* n, int* desborde) {
    uint32_t tag = bpvm_read_u32_be(vm->memory + header);
    int type = (int) ((tag & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT);
    if (type == BPVM_TYPE_OBJECT) {
        /* el sub-campo owner es una ref plana de 8 B: el bit del owner-bitmap está en su 1er slot (i*4) */
        uint32_t class_ptr    = bpvm_read_u32_be(vm->memory + header + 4u);
        uint32_t num_fields   = bpvm_read_u16_be(vm->memory + class_ptr + BPVM_CLS_OFF_NUM_FIELDS);
        uint32_t bitmap_words = bpvm_read_u16_be(vm->memory + class_ptr + BPVM_CLS_OFF_BITMAP_WORDS);
        uint32_t owner_base   = class_ptr + BPVM_CLS_OFF_FIELD_BITMAP + bitmap_words * 4u;
        for (uint32_t i = 0; i < num_fields; i++) {
            uint32_t word = bpvm_read_u32_be(vm->memory + owner_base + (i >> 5) * 4u);
            if (((word >> (i & 31)) & 1u) != 0u) {
                uint32_t h = soltar_entra(vm, bpref_load(vm, header + BPVM_OBJ_HEADER_SIZE + i * 4u));
                if (h != 0u) soltar_apila(vm, h, pila, n, desborde);
            }
        }
    } else if (type == BPVM_TYPE_ARRAY_REF) {
        uint32_t addr   = header + 4u;
        uint32_t length = bpvm_read_u32_be(vm->memory + addr);
        for (uint32_t i = 0; i < length; i++) {
            uint32_t h = soltar_entra(vm, bpref_load(vm, addr + BPVM_ARR_DATA_OFF + i * BPVM_REF_SIZE));
            if (h != 0u) soltar_apila(vm, h, pila, n, desborde);
        }
    }
    if (vm->smp != NULL && !bpvm_la_cola.sabotaje_owner) return;
    bpvm_heap_free_block(vm, header);   /* H-010: bloque consistente */
}

/* V7 #668 — soltar UN bloque y nada más (Core.__liberaSolo, tras su destructor): sus hijos owner ya se destruyeron,
 * antes que él. La misma entrada que la cascada (su handle muere) y su bloque, como soltar_uno: a la lista de libres;
 * con dos runs, al siguiente GC. */
void bpvm_heap_soltar_solo(bpvm_t* vm, bpref_t r) {
    uint32_t h = soltar_entra(vm, r);
    if (h == 0u) return;
    if (vm->smp != NULL && !bpvm_la_cola.sabotaje_owner) return;
    bpvm_heap_free_block(vm, h);
}

void bpvm_heap_soltar_owned(bpvm_t* vm, bpref_t r) {
    uint32_t pila[SOLTAR_PILA_N];
    uint32_t n = 0u;
    int desborde = 0;
    uint32_t repasos = 0u;
    uint32_t h = soltar_entra(vm, r);
    if (h == 0u) return;
    pila[n++] = h;
    for (;;) {
        while (n > 0u) soltar_uno(vm, pila[--n], pila, &n, &desborde);
        if (!desborde) {
            /* que se vea cuándo hizo falta el repaso (test-ownerhondo lo exige con su array ancho: un camino que
             * nadie recorre no está probado) */
            if (repasos > 0u)
                bpvm_diag("[bpvm] soltar un owner: %u repaso(s) del heap (un array owner con mas de %u owners)",
                          (unsigned) repasos, (unsigned) SOLTAR_PILA_N);
            return;
        }
        repasos++;
        /* EL REPASO: los señalados, a la pila —los que quepan; los demás, a la vuelta siguiente—. Con el cerrojo: con
         * dos runs, el otro puede estar reservando (partiendo un hueco) mientras se recorre. Sólo se recoge: soltar
         * durante el recorrido movería la lista de libres bajo los pies. */
        desborde = 0;
        bpvm_smp_lock(vm);
        uint32_t cur = vm->heap_start;
        while (cur < vm->heap_next) {
            uint32_t total = block_total_size(vm, cur);
            if (total == 0u || total > vm->heap_top - vm->heap_start) break;   /* descarrilado: lo dirá el GC (#494) */
            uint32_t tag = bpvm_read_u32_be(vm->memory + cur);
            if ((tag & BPVM_TAG_SOLTANDO) && !(tag & BPVM_TAG_FREE_BIT)) {
                if (n < SOLTAR_PILA_N) {
                    bpvm_write_u32_be(vm->memory + cur, tag & ~BPVM_TAG_SOLTANDO);
                    pila[n++] = cur;
                } else {
                    desborde = 1;
                }
            }
            cur += total;
        }
        bpvm_smp_unlock(vm);
    }
}

/* H3 (V2): sweep que RECONSTRUYE la free-list coalesciendo runs de bloques
 * libres/muertos adyacentes, y RETROCEDE heap_next si el run final lo toca
 * (devuelve memoria al bump sin compactar). Espejo del gcLocked de la VM-Java. */
/* #355 — ¿SE REUTILIZA LA MEMORIA LIBERADA, O NO?
 *
 * En la placa el GC libera 33.724 B a la lista de libres... y acto seguido
 * `heap_next` sube otros 33.768 B, que es clavado el umbral de la siguiente
 * colecta. Con 48 bytes vivos. La lectura de esos dos numeros es que el
 * recolector SI libera y el alocador NO recoge — pero es una lectura, no una
 * medida, y ya nos ha pasado hoy dar por bueno un razonamiento asi.
 *
 * Estos tres contadores lo contestan sin interpretar nada: cuantas reservas
 * salen de la lista de libres, cuantas del bump, y cuantas RECHAZAN un bloque
 * suficientemente grande porque el sobrante seria una astilla no representable
 * (la regla que arreglo el UAF de #352 y que, si muerde mucho, deja la lista
 * llena de huecos que nadie puede usar). Se imprimen en la linea del GC. */
static uint32_t g_alloc_de_lista = 0;   /* servidas desde la lista de libres */
static uint32_t g_alloc_de_bump  = 0;   /* servidas ampliando el heap */
static uint32_t g_alloc_astilla  = 0;   /* bloques descartados por sobrante no representable */

static void gc_sweep_phase(bpvm_t* vm) {
    uint8_t* mem = vm->memory;
    bpvm_huecos_vaciar(vm);   /* #718: las rehace el barrido, por dirección: un paso cada hueco (#715) */
    uint32_t cur = vm->heap_start;
    uint32_t freed = 0, kept = 0;
    uint32_t quedan = 0;                      /* V7/H7 #593: los bloques que siguen vivos, la cuenta nueva */
    uint32_t pend_start = 0, pend_size = 0;   /* 0 = sin run pendiente (heap_start>0) */
    uint32_t prev_blk = 0;                    /* #355: el vecino de la izquierda del culpable */
    while (cur < vm->heap_next) {
        uint32_t total = block_total_size(vm, cur);
        /* V7/H7 #595 — un barrido cortado deja los bloques de detrás con la marca del GC puesta, y sin recorrer:
         * es un heap descarrilado (#494) aunque el mapa no lo viera. Se dice, y nadie lo compacta después (la
         * compactación toma el bit 31 por un bloque enhebrado; la revisión de #595). */
        if (total == 0) { vm->gc_descarrilo = 1; break; }
        /* #355 — el mismo cazador que en el mapa. Si salta AQUÍ y no allí, la
         * corrupción nace ENTRE los dos recorridos, y en medio sólo pasa una
         * cosa: el marcado escribiendo MARK_BIT en las cabeceras. Si salta en
         * los dos, ya venía de antes. Esa diferencia es la respuesta. */
        if (total > vm->heap_top - vm->heap_start) {
            bpvm_diag_bloque_mentiroso(vm, "barrido", cur, prev_blk, total);
            vm->gc_descarrilo = 1;   /* V7/H7 #595: ídem */
            break;   /* no seguir: el recorrido ya no significa nada */
        }
        uint32_t tag = bpvm_read_u32_be(mem + cur);
        int is_free     = (tag & BPVM_TAG_FREE_BIT) != 0;
        int is_unmarked = !is_free && !(tag & BPVM_TAG_MARK_BIT);
        if (is_free || is_unmarked) {
            if (is_unmarked) soltar_si_mutex(vm, cur);   /* V8 #831: un Mutex que el GC recoge, su entrada */
            if (pend_start == 0) { pend_start = cur; pend_size = 0; }
            pend_size += total;
            freed += total;
        } else {
            /* Vivo: cierra el run pendiente y limpia el mark. */
            if (pend_start != 0) { add_to_free_list(vm, pend_start, pend_size); pend_start = 0; }
            tag &= ~BPVM_TAG_MARK_BIT;
            bpvm_write_u32_be(mem + cur, tag);
            kept += total;
            quedan++;
        }
        prev_blk = cur;
        cur += total;
    }
    if (!vm->gc_descarrilo) vm->heap_bloques = quedan;   /* V7/H7 #593: lo que el barrido deja */
    if (pend_start != 0) {
        /* El run libre FINAL toca heap_next → retroceder (devolver al bump). */
        vm->heap_next = pend_start;
    }
    vm->last_gc_heap_next = vm->heap_next;
    vm->alloc_since_gc    = 0u;   /* #357: empieza a contar el siguiente ciclo */
    /* #355 — EL NUMERO QUE CONTESTA LA PREGUNTA, y llevaba todo el dia escondido
     * tras --trace y un fprintf que en placa no llega a ninguna parte.
     *
     * `vivo` = bytes que el MARCADO dio por alcanzables. Si sale ~0 mientras el
     * programa esta a media vuelta con sus cadenas en uso, el marcado NO VE LAS
     * RAICES y el barrido se lleva datos vivos por delante. Eso es exactamente
     * lo que delato en la Pico el "I32_TO_U8: valor fuera de rango 792" en el
     * MISMO milisegundo que una colecta que libero el heap entero: un byte de
     * cadena no puede valer 792; se leyo de memoria ya reciclada.
     *
     * Sale SIEMPRE, no solo con --trace, y por bpvm_diag para que llegue al log
     * de la placa. Una linea por colecta, y las colectas son pocas.
     * De paso cierra otro de los 29 fprintf de #353. */
    bpvm_diag("[gc] vivo=%u liberado=%u heap=[%u..%u) freelist=%s",
              (unsigned) kept, (unsigned) freed,
              (unsigned) vm->heap_start, (unsigned) vm->heap_next,
              (vm->huecos_mapa[0] | vm->huecos_mapa[1]) ? "si" : "vacia");
    /* #355 — LA PREGUNTA DE EDUARDO, CONTESTADA CON NUMEROS: "se está agotando
     * la memoria sin que esta se recicle". Con 48 bytes vivos, un recolector que
     * hiciera su trabajo daria vueltas indefinidamente; da ~200 mas. Si
     * `de_lista` se queda pegado a cero mientras `de_bump` sube, el GC libera
     * pero el alocador NO recoge — y entonces el problema no esta en el
     * recolector sino en la lista de libres. `astilla` mide cuantas veces se
     * descarto un bloque que SI cabia porque el sobrante no era representable
     * (la regla que cerro el UAF de #352): si esa cifra es alta, la lista se
     * llena de huecos que nadie puede usar y el efecto es el mismo que no
     * reciclar. Acumulados desde el arranque; se leen por diferencia. */
    bpvm_diag("[gc] reservas: de_lista=%u de_bump=%u astilla=%u",
              (unsigned) g_alloc_de_lista, (unsigned) g_alloc_de_bump,
              (unsigned) g_alloc_astilla);
    {   /* #355 — los huecos, contados: cuántos quedan, lo que suman y el mayor. V8 #718: los de las 48 listas;
         * las fusiones de fuera del barrido ya no existen (lo que suelta un owner, lo funde el barrido siguiente). */
        uint32_t n = 0, mayor = 0, suma = 0;
        huecos_cuenta(vm, &n, &suma, &mayor);
        bpvm_diag("[gc] libres: %u huecos, %u B en total, el mayor %u | altas=%u",
                  (unsigned) n, (unsigned) suma, (unsigned) mayor, (unsigned) g_altas);
    }
}


/* #355 — el interruptor del recolector. Una línea, pero puesta sobre el MISMO
 * guarda que ya usaba la migración a handles (gc_suspended), que es el único
 * sitio por el que pasan las tres puertas del GC. Así "apagado" es apagado de
 * verdad y no queda un camino olvidado que siga recolectando. */
void bpvm_set_gc_enabled(bpvm_t* vm, int enabled) {
    if (vm) vm->gc_suspended = enabled ? 0 : 1;
}


static void bpvm_gc(bpvm_t* vm) {
    /* V4: GC suspendido durante la migración a handles — guarda en el NÚCLEO
     * (espejo del gcLocked de miVM): cubre gc_stw Y bpvm_heap_gc (builtin gc()).
     * Sin esto, el gc() manual corría y su escaneo conservativo no reconoce los
     * handles tageados → no marca nada → libera TODO lo vivo (ownerreassign). */
    if (vm->gc_suspended) return;
    /* V7/H5 P2b.3 — pedido DENTRO del ejecutor de una native: el marcado es recursivo (una lista larga es una
     * recursión igual de honda) y la pila del ejecutor es pequeña a propósito. Se le pasa el testigo al worker
     * con el encargo y corre en SU pila; la del ejecutor se escanea como la de una native parada (2e). */
    if (bpvm_aot_callctx()->ejecutor != NULL) {
        bpvm_nativa_gc_en_worker(vm);
        return;
    }
    bpvm_gc_cuerpo(vm);
}

/* V7/H5 P2b.3 — el GC en sí. Lo llama bpvm_gc y, por encargo de un ejecutor, el worker (sin el cerrojo del SMP:
 * el ejecutor que lo pide ya lo tiene tomado). */
void bpvm_gc_cuerpo(bpvm_t* vm) {
    /* V7/H12, etapa 2b — LA REGLA, mirada: con varios runs, una colecta no puede tener a otro run dentro de su cuanto
     * (ejecutando bytecode, con objetos recién creados que el GC aún no ve). No debe pasar nunca: se cuenta, y el fin del
     * programa lo dice (scheduler.c, acabar). Es lo que mira la prueba del `gc()` con dos runs (test_cola, parte 5). */
    if (vm->smp && vm->smp->running_workers > 1) vm->smp->gc_con_otro_dentro++;
    /* V7/H12 (#661) — los números que mató un `owner` con varios runs, de vuelta, ANTES de marcar: una referencia
     * rancia a uno de ellos ya no alcanza su bloque (bpvm_free_owned se lo dejó al GC), y el barrido lo libera. */
    bpvm_handles_aplicar_pendientes(vm);
    gc_mark_phase(vm);
    if (vm->gc_descarrilo) return;   /* V7 #494: ni cerrar Files ni reciclar handles ni barrer */
    bpvm_files_gc(vm);         /* V7/H3 (#491): un File inalcanzable se cierra AQUÍ, con su bloque intacto y su handle vivo */
    bpvm_handles_gc_sweep(vm); /* paso 6: recicla slots de tabla de lo inalcanzable (bpvm_handles.c) */
    gc_sweep_phase(vm);
    vm->gc_colectas++;         /* V7 (28-sep): Heap.getCollections */
}

/* V7 (28-sep) — lo que un programa puede preguntar del heap (Heap.bp; V7_IDEAS §H7). Lee contadores: no reserva nada
 * ni recorre el heap, sólo la lista de libres (como la línea «[gc] libres» de gc_sweep_phase, con el mismo tope). El
 * techo que ve un programa es heap_top menos la reserva de emergencia (#355), que no se le presta. */
void bpvm_heap_cuentas(bpvm_t* vm, bpvm_heap_cuentas_t* out) {
    memset(out, 0, sizeof *out);
    bpvm_smp_lock(vm);
    uint32_t techo = (vm->heap_top > vm->heap_reserve) ? vm->heap_top - vm->heap_reserve : vm->heap_top;
    uint32_t final = (techo > vm->heap_next) ? techo - vm->heap_next : 0u;
    out->tamano = (techo > vm->heap_start) ? techo - vm->heap_start : 0u;
    out->libre = final;
    out->mayor_libre = final;
    {   /* V8 #718: los huecos de las 48 listas */
        uint32_t n = 0u, suma = 0u, mayor = 0u;
        huecos_cuenta(vm, &n, &suma, &mayor);
        out->huecos = n;
        out->libre += suma;
        if (mayor > out->mayor_libre) out->mayor_libre = mayor;
    }
    uint32_t repartidos = (vm->handles.next > 0u) ? vm->handles.next - 1u : 0u;   /* el slot 0 es el null */
    out->handles = (repartidos > vm->handles.free_top) ? repartidos - vm->handles.free_top : 0u;
    out->colectas = vm->gc_colectas;
    bpvm_smp_unlock(vm);
}

/* V6/U5 — la TABLA DE HANDLES vive en src/bpvm_handles.c: registro, baja,
 * crecimiento (dentro del bloque, hacia abajo, #451) y barrido del GC. Aquí
 * sólo quedan sus dos llamadas: bpvm_handles_gc_sweep (en bpvm_gc) y
 * bpvm_handles_grow (en la puerta de heap_alloc). */

/* El mundo parado (SMP): se pide y se espera a que el único worker en marcha sea el que llama. Asume vm_lock
 * tomado. Lo comparten gc_stw y la compactación (V7/H7 #595). */
static void stw_parar(bpvm_t* vm) {
    if (!vm->smp) return;
    vm->smp->stop_the_world = true;
    bpvm_cola_aviso_mundo(vm->smp);   /* V7/H12, la 3.2: en la condición del mundo, no en la de la cola (bpvm_smp.h) */
    while (vm->smp->running_workers > 1) {
        bpvm_platform_cond_wait(&vm->smp->mundo_cond, &vm->smp->vm_lock);
    }
}
static void stw_seguir(bpvm_t* vm) {
    if (!vm->smp) return;
    vm->smp->stop_the_world = false;
    bpvm_cola_aviso_mundo(vm->smp);
}
/* V7/H12 — UNA NATIVE QUE ESPERA AL MUNDO DENTRO DE SÍ MISMA (una reserva que encuentra a otro colectando, la zona de
 * rascar, el puente native→BP): su pila de C, con los registros volcados, a la lista que escanea el colector del otro
 * run (2f). Antes nadie la veía —el comentario del 2d decía «nunca a mitad de un native», y con dos runs no es verdad—:
 * un handle que la native sólo tenía en un local se reciclaba bajo sus pies. `nodo` vive en el marco de quien espera,
 * por debajo de los de la native: el trozo va de él al techo de su native más externa. Fuera de una native, nada. Con
 * el cerrojo cogido. (El sabotaje: SÓLO PRUEBAS.) */
void bpvm_aparcada_poner(bpvm_cola_t* q, bpvm_aparcada_t* nodo) {
    bpvm_aot_callctx_t* cc = bpvm_aot_callctx();
    nodo->hi = 0;
    if (cc->tc == NULL || cc->cstack_hi == 0 || q->sabotaje_aparcada) return;
    if (setjmp(nodo->regs) == 0) { /* volcado de registros, no un salto */ }
    nodo->lo = ((uintptr_t) nodo + 3u) & ~(uintptr_t) 3u;
    nodo->hi = cc->cstack_hi;
    nodo->sig = q->aparcadas;
    q->aparcadas = nodo;
}
void bpvm_aparcada_quitar(bpvm_cola_t* q, bpvm_aparcada_t* nodo) {
    if (nodo->hi == 0) return;
    for (bpvm_aparcada_t** p = &q->aparcadas; *p != NULL; p = &(*p)->sig)
        if (*p == nodo) { *p = nodo->sig; break; }
    nodo->hi = 0;
}

/* Si OTRO worker ya ha parado el mundo (está colectando), el que llega no puede esperarlo como un worker en marcha:
 * se descuenta de `running_workers` mientras espera a que acabe (ver gc_stw). Asume vm_lock tomado. V7/H12: y si
 * espera dentro de una native, deja su pila de C a la vista del colector (bpvm_aparcada_poner). */
static void stw_esperar_al_otro(bpvm_t* vm) {
    bpvm_aparcada_t nodo;
    bpvm_aparcada_poner(vm->smp, &nodo);
    vm->smp->running_workers--;
    bpvm_cola_aviso_mundo(vm->smp);
    int ensanchada = 0;
    for (;;) {
        while (vm->smp->stop_the_world) {
            bpvm_platform_cond_wait(&vm->smp->mundo_cond, &vm->smp->vm_lock);
        }
        /* SÓLO PRUEBAS (V7/H12, etapa 2a.2: test/test_cola.c) — la ventana ensanchada: tarda en volver a contarse, con
         * su hilo a medias. Soltar el cerrojo aquí es como haber esperado más (quien llama aún no ha tocado nada y
         * reintenta su reserva); a la vuelta se mira otra vez, que otro puede haber parado el mundo mientras tanto. */
        if (vm->smp->ensayo_stw_ms > 0 && !ensanchada) {
            ensanchada = 1;
            bpvm_platform_mutex_unlock(&vm->smp->vm_lock);
            bpvm_platform_thread_sleep_ms(vm->smp->ensayo_stw_ms);
            bpvm_platform_mutex_lock(&vm->smp->vm_lock);
            continue;
        }
        break;
    }
    bpvm_aparcada_quitar(vm->smp, &nodo);   /* contado otra vez: ningún colector puede empezar sin él */
    vm->smp->running_workers++;
}

/* V7/H12 — EL MUNDO PARADO A MITAD DE UNA LLAMADA ANIDADA (el puente: un builtin de la GUI que llama a BP —el despacho
 * de un clic, el `invoke` de un formulario— o una native sin ejecutor). El bucle anidado no vuelve al planificador:
 * quien espera el mundo tiene que esperar aquí, sin contarse en marcha, como quien encuentra a otro colector en una
 * reserva. Antes el puente volvía a entrar sin fin —el intérprete cortaba el cuanto en el punto seguro y el puente lo
 * volvía a llamar—: el run giraba y el colector del otro lo esperaba para siempre. La pila BP del hilo ya está al día
 * (el cuanto la guardó); la de C, si es de una native, la apunta stw_esperar_al_otro. */
void bpvm_stw_aparcar_anidado(bpvm_t* vm) {
    if (vm->smp == NULL) return;
    bpvm_platform_mutex_lock(&vm->smp->vm_lock);
    if (vm->smp->stop_the_world) stw_esperar_al_otro(vm);
    bpvm_platform_mutex_unlock(&vm->smp->vm_lock);
}

/* V7/H7 #610 (29-sep) — LA TABLA CRECE CON EL MUNDO PARADO. bpvm_handles_grow la MUEVE —un memmove dentro del heap:
 * el addr[] nuevo cae encima del gen[] viejo, y el final del addr[] viejo se pone a cero— y los demás workers la leen
 * sin cerrojo (bpref_deref, bpvm_ref_dead). Quien leyera a mitad encontraría una dirección donde espera una generación
 * (un use-after-free falso) o un cero donde espera una dirección: medido en la prueba de estrés de #593 (TablaCrece
 * con --nogc: 58 y 93 de 150 con 2 y 4 workers). Así que se crece como se colecta, con los demás parados, también con
 * el GC apagado. Si otro worker ya ha parado el mundo, se le deja acabar y se vuelve a mirar si hay sitio. Asume
 * vm_lock tomado. Sólo la llama la puerta de la reserva (tabla_con_sitio), donde quien reserva aún no tiene nada a
 * medias: esperar dentro de la ventana entre la reserva y el alta del handle corrompe (medido: V7_IDEAS §H7 #593). */
static int tabla_crecer(bpvm_t* vm) {
    if (vm->smp) {
        if (vm->smp->stop_the_world) {
            stw_esperar_al_otro(vm);
            if (vm->handles.free_top > 0u || vm->handles.next < vm->handles.cap) return 1;
        }
        stw_parar(vm);
    }
    int r = bpvm_handles_grow(vm);
    stw_seguir(vm);
    return r;
}

/* H3: GC stop-the-world. Asume vm_lock tomado. Lo usan el disparo proactivo
 * por umbral y la ruta de OOM. En legacy/single-worker no hay baile.
 * V8 #762: devuelve 0 si la colecta fue de otro, y 1 si no (la hizo éste, o con el GC suspendido no la hay): la reserva
 * necesita saberlo, porque sólo quien colecta sale de aquí con el cerrojo sin haberlo soltado desde que acabó. */
static int gc_stw(bpvm_t* vm) {
    if (vm->gc_suspended) return 1;   /* V4: GC suspendido durante la migración a handles */
    if (vm->smp) {
        /* ── UN SOLO COLECTOR ──────────────────────────────────────────────────
         *
         * Sin esto, DOS workers podian entrar aqui a la vez y quedarse esperando
         * el uno al otro: cada uno ponia stop_the_world y se dormia hasta que
         * `running_workers` bajara de 1 — pero los dos SON workers en ejecucion
         * (el contador se sube antes de soltar el vm_lock para correr el quantum),
         * y ninguno puede bajarlo sin salir del quantum, que es justo lo que no van
         * a hacer. Cuelgue mudo, y con su huella: los DOS imprimen «GC por TABLA de
         * handles» y ahi se acaba la salida. Medido con --smp=2 y --smp=4.
         *
         * Asi que el que llega y encuentra una colecta en marcha NO colecta: cede.
         * Y mientras espera se DESCUENTA de `running_workers`, porque no esta
         * ejecutando bytecode — si no, el colector lo estaria esperando a el.
         * Al volver, el heap ya esta colectado por el otro: el llamante reintenta
         * su asignacion, que es lo que hace igualmente tras un GC propio.
         *
         * V7/H12, 2b (la revisión) — SI COLECTÓ. Parar el mundo no es siempre colectar: también lo paran la tabla
         * que crece (tabla_crecer) y Heap.compact() —que, con otro hilo vivo, mira y no hace nada—. Volver de esas
         * «sin colecta» daba un OOM que con un run no sale (la reserva reintentaba sobre el mismo heap) y un gc() del
         * programa que no colectaba. Si la cuenta de colectas no se movió mientras se esperaba, colecta éste. */
        if (vm->smp->stop_the_world) {
            uint32_t antes = vm->gc_colectas;
            stw_esperar_al_otro(vm);
            if (vm->gc_colectas != antes || bpvm_la_cola.sabotaje_colecta) return 0;   /* (sabotaje: SÓLO PRUEBAS) */
        }
    }
    stw_parar(vm);
    /* SÓLO PRUEBAS (V7/H12, test-nat2runs): la colecta, más larga con el mundo parado: las reservas del otro run la
     * encuentran casi siempre, también las de dentro de una native (N3), y la prueba no depende de la suerte. Espera
     * ACTIVA, en µs: un `sleep` de 1 ms en Windows duerme ~15, y con un GC por reserva la prueba se iba a 5 minutos. */
    if (vm->smp != NULL && vm->smp->ensayo_colecta_us > 0) {
        int64_t hasta = bpvm_platform_now_us() + vm->smp->ensayo_colecta_us;
        while (bpvm_platform_now_us() < hasta) { /* nada */ }
    }
    bpvm_gc(vm);
    stw_seguir(vm);
    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * V7/H7 #595 (28-sep) — Heap.compact(): COMPACTAR el heap a petición del programa. Eduardo: «me gustaría la
 * posibilidad de que el usuario pudiese pedir compactar el heap. Siempre en condiciones controladas, como por
 * ejemplo al terminar la aplicación». Mover un objeto es posible porque una referencia es un HANDLE (V4): basta
 * con cambiar su entrada de la tabla. Espejo de compactarLocked (miVM): el MISMO algoritmo y las mismas reglas
 * (qué se mueve y qué no); los heaps de las dos VMs no son iguales ni antes ni después.
 *
 * Precondición: el mundo parado y una colecta RECIÉN hecha (ningún bloque con la marca del GC; los libres, con
 * FREE_BIT). Sin memoria aparte —en una placa no la hay—: lo que hace falta saber vive, mientras dura, en la
 * propia tabla de handles y en las cabeceras.
 *  1. CLAVAR lo que no se puede mover aunque tenga handle: el bloque de estado de un fichero abierto
 *     (bpvm_files_clavar: el motor guarda ahí su estado, y littlefs lo enlaza en su lista de abiertos).
 *  2. ENHEBRAR la tabla en las cabeceras: cada bloque apuntado queda con la cadena de los índices que lo apuntan
 *     (casi siempre uno). Un bloque vivo SIN handle no se enhebra —nadie sabe quién lo apunta—: se queda en su
 *     sitio, como uno clavado.
 *  3. DESLIZAR en orden de dirección: un bloque enhebrado baja al primer sitio libre (el destino nunca pasa del
 *     origen: memmove) y cada índice de su cadena pasa a apuntar ahí; uno clavado se queda, y el hueco que le
 *     quede delante vuelve a la lista de libres. Lo que queda detrás del último bloque es el bump.
 * ═══════════════════════════════════════════════════════════════════════════ */
static void compactar(bpvm_t* vm) {
    uint8_t* mem = vm->memory;
    uint32_t antes = vm->heap_next;
    /* 1. Clavar el estado de los ficheros abiertos (los de un File inalcanzable ya los cerró la colecta). */
    bpvm_files_clavar(vm);
    /* 2. Enhebrar. */
    for (uint32_t idx = 1u; idx < vm->handles.next; idx++) {
        uint32_t a = vm->handles.addr[idx];
        if (a == 0u) continue;                                        /* slot libre */
        uint32_t h = a - 4u;
        if (h < vm->heap_start || h >= vm->heap_next) continue;       /* defensivo */
        uint32_t w = bpvm_read_u32_be(mem + h);
        if (!(w & BPVM_TAG_ENHEBRADO) && (w & (BPVM_TAG_FREE_BIT | BPVM_TAG_CLAVADO))) continue;   /* clavado (o libre) */
        vm->handles.addr[idx] = w;
        bpvm_write_u32_be(mem + h, BPVM_TAG_ENHEBRADO | idx);
    }
    /* 3. Deslizar. */
    bpvm_huecos_vaciar(vm);   /* las rehacen los huecos que queden delante de un clavado (#718: por dirección) */
    uint32_t dst = vm->heap_start, cur = vm->heap_start;
    uint32_t movidos = 0, clavados = 0, huecos = 0;
    while (cur < vm->heap_next) {
        uint32_t w = bpvm_read_u32_be(mem + cur);
        uint32_t tag = w;
        while (tag & BPVM_TAG_ENHEBRADO) tag = vm->handles.addr[tag & ~BPVM_TAG_ENHEBRADO];   /* al final, la etiqueta */
        bpvm_write_u32_be(mem + cur, tag & ~BPVM_TAG_CLAVADO);   /* la cabecera vuelve a ser la de siempre */
        uint32_t total = block_total_size(vm, cur);
        if (tag & BPVM_TAG_FREE_BIT) { cur += total; continue; }
        if (w & BPVM_TAG_ENHEBRADO) {
            for (uint32_t c = w; c & BPVM_TAG_ENHEBRADO; ) {         /* cada índice de la cadena, al sitio nuevo */
                uint32_t idx = c & ~BPVM_TAG_ENHEBRADO;
                c = vm->handles.addr[idx];
                vm->handles.addr[idx] = dst + 4u;
            }
            if (dst != cur) { memmove(mem + dst, mem + cur, total); movidos++; }
            dst += total;
        } else {
            if (dst < cur) { add_to_free_list(vm, dst, cur - dst); huecos++; }
            clavados++;
            dst = cur + total;
        }
        cur += total;
    }
    vm->heap_next = dst;
    vm->last_gc_heap_next = dst;
    vm->alloc_since_gc = 0u;
    for (bpvm_thread_t* th = bpvm_hilos_primero(vm); th; th = bpvm_hilos_siguiente(vm, th))
        th->alloc_anchor = 0;   /* un ancla es transitoria */
    bpvm_diag("[gc] compactado: bump %u -> %u (%u bloques movidos, %u clavados, %u huecos)",
              (unsigned) antes, (unsigned) vm->heap_next,
              (unsigned) movidos, (unsigned) clavados, (unsigned) huecos);
}

int bpvm_heap_compactar(bpvm_t* vm, const bpvm_thread_t* tc) {
    int r = 0;
    bpvm_smp_lock(vm);
    /* Si otro worker está colectando, se le deja acabar; luego, el mundo parado es de la compactación. */
    if (vm->smp && vm->smp->stop_the_world) stw_esperar_al_otro(vm);
    stw_parar(vm);
    /* SIN OTROS HILOS VIVOS, mirado AQUÍ, con el mundo ya parado: fuera, entre mirar y parar, un worker podía
     * resucitar a un hilo con eventos pendientes (#342) y dejarlo a medias de un builtin o de una expresión con
     * una dirección cruda (la revisión de #595). Parado, los workers esperan antes de despertar a nadie. Un hilo
     * TERMINATED que aún debe eventos cuenta como vivo, como en miVM. */
    for (const bpvm_thread_t* o = bpvm_hilos_primero(vm); o && r == 0; o = bpvm_hilos_siguiente(vm, o)) {
        if (o != tc && (o->status != BPVM_THREAD_TERMINATED || bpvm_events_con_deuda(vm, o))) r = 2;
    }
    if (r == 0 && !vm->gc_suspended) {   /* con el GC apagado, nada: apagado es apagado (#355) */
        bpvm_gc_cuerpo(vm);
        if (vm->gc_descarrilo) { bpvm_aot_callctx()->reserva_descarrilada = 1; r = 1; }   /* #494: sin recorrido fiable, no (#659: la marca, de la tarea) */
        else compactar(vm);
    }
    stw_seguir(vm);
    bpvm_smp_unlock(vm);
    return r;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * V8 H9 (#786) — LOS OVERLAYS: lo que toca al heap (Overlays.bp, V8_IDEAS §E13). Espejo de overlayCargaLocked,
 * overlayLoQueQuedaLocked y overlaySueltaLocked (miVM).
 *
 * Un módulo va siempre detrás del último y el heap detrás de los módulos, y un literal se reconoce por estar por debajo
 * de heap_start. Así que para cargar con el programa en marcha, lo que se mueve son los objetos: se compacta, se aparta
 * todo hasta arriba, se carga como al arrancar —el cargador ve un heap vacío— y los objetos vuelven detrás de lo cargado.
 * Al descargar no se mueve nada: heap_start baja, y lo que ocupaba el programa es un bloque libre más.
 * ═══════════════════════════════════════════════════════════════════════════ */
#define OVERLAY_MARGEN 1024u   /* lo que queda libre detrás de lo cargado, como poco: la reserva de emergencia (#355) */

/* Mueve el trozo de objetos [desde, desde + largo) a `hasta`. Sin huecos ni clavados dentro. */
static void mueve_objetos(bpvm_t* vm, uint32_t desde, uint32_t hasta, uint32_t largo) {
    memmove(vm->memory + hasta, vm->memory + desde, largo);
    if (bpvm_sabotaje_overlay == 2) return;
    for (uint32_t idx = 1u; idx < vm->handles.next; idx++) {
        uint32_t a = vm->handles.addr[idx];
        if (a == 0u) continue;                                        /* slot libre */
        uint32_t h = a - 4u;
        if (h >= desde && h < desde + largo) vm->handles.addr[idx] = a - desde + hasta;
    }
}

/* Cuántos otros hilos vivos hay. Como en Heap.compact: un TERMINATED que aún debe eventos cuenta como vivo. Con el cerrojo. */
int bpvm_overlay_otros_hilos(bpvm_t* vm, const bpvm_thread_t* tc) {
    int n = 0;
    for (const bpvm_thread_t* o = bpvm_hilos_primero(vm); o; o = bpvm_hilos_siguiente(vm, o))
        if (o != tc && (o->status != BPVM_THREAD_TERMINATED || bpvm_events_con_deuda(vm, o))) n++;
    return n;
}

int bpvm_overlay_apartar(bpvm_t* vm, const bpvm_thread_t* tc, bpvm_overlay_t* o, char* fallo, size_t cap) {
    const char* msg = NULL;
    bpvm_smp_lock(vm);
    if (vm->smp && vm->smp->stop_the_world) stw_esperar_al_otro(vm);
    stw_parar(vm);
    if (bpvm_overlay_otros_hilos(vm, tc))  msg = BPVM_MSG_OVERLAY_HILOS;
    else if (vm->files_head != 0u)         msg = BPVM_MSG_OVERLAY_FICHEROS;
    else if (vm->gc_suspended)             msg = BPVM_MSG_OVERLAY_GC;
    else {
        bpvm_gc_cuerpo(vm);
        if (vm->gc_descarrilo) { bpvm_aot_callctx()->reserva_descarrilada = 1; msg = BPVM_MSG_HEAP_DESCARRILADO; }   /* #494 */
        else {
            compactar(vm);
            if ((vm->huecos_mapa[0] | vm->huecos_mapa[1]) != 0u) msg = BPVM_MSG_OVERLAY_FIJO;   /* un hueco delante de algo fijo */
        }
    }
    if (msg != NULL) {
        stw_seguir(vm);
        bpvm_smp_unlock(vm);
        snprintf(fallo, cap, "%s", msg);
        return 1;
    }
    o->largo   = vm->heap_next - vm->heap_start;
    o->arriba  = (vm->heap_top - o->largo) & ~7u;
    o->techo   = vm->heap_top;
    o->bloques = vm->heap_bloques;
    o->reserva = vm->heap_reserve;
    mueve_objetos(vm, vm->heap_start, o->arriba, o->largo);
    vm->heap_top = (o->arriba > OVERLAY_MARGEN) ? o->arriba - OVERLAY_MARGEN : 0u;   /* el cargador no pisa lo apartado */
    return 0;   /* el mundo, parado: lo suelta bpvm_overlay_devolver */
}

void bpvm_overlay_devolver(bpvm_t* vm, bpvm_overlay_t* o, uint32_t nuevo) {
    mueve_objetos(vm, o->arriba, nuevo, o->largo);
    vm->heap_top          = o->techo;
    vm->heap_start        = nuevo;
    vm->heap_next         = nuevo + o->largo;
    vm->heap_bloques      = o->bloques;
    vm->heap_reserve      = o->reserva;
    bpvm_huecos_vaciar(vm);
    vm->last_gc_heap_next = vm->heap_next;
    vm->alloc_since_gc    = 0u;
    vm->gc_bump_threshold = (vm->heap_top - vm->heap_start) / 8u;
    if (vm->gc_bump_threshold < 4096u) vm->gc_bump_threshold = 4096u;
    stw_seguir(vm);
    bpvm_smp_unlock(vm);
}

/* Recorre el heap: ni un objeto de una clase que se va, ni una referencia cruda a su zona (un array del bloque de datos;
 * las cadenas ya son del heap, LEA_STR). Los bitmaps dicen qué campos son referencias: es exacto. 0 si no queda nada. */
int bpvm_overlay_lo_que_queda(bpvm_t* vm, const bpvm_overlay_t* o, char* fallo, size_t cap) {
    uint8_t* mem = vm->memory;
    uint32_t lo = o->heap_antes, hi = vm->heap_start;
    uint32_t cur = vm->heap_start;
    while (cur < vm->heap_next) {
        uint32_t total = block_total_size(vm, cur);
        if (total == 0u || total > vm->heap_top - vm->heap_start) break;
        uint32_t tag = bpvm_read_u32_be(mem + cur);
        if (!(tag & BPVM_TAG_FREE_BIT)) {
            int type = (int) ((tag & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT);
            if (type == BPVM_TYPE_OBJECT) {
                uint32_t cls = bpvm_read_u32_be(mem + cur + 4u);
                char nombre[160];
                if (cls >= lo && cls < hi) {
                    if (!bpvm_link_nombre_de_clase(vm, cls, nombre, sizeof nombre)) snprintf(nombre, sizeof nombre, "?");
                    snprintf(fallo, cap, "Overlay.unload: sigue vivo un objeto de %s", nombre);
                    return 1;
                }
                uint32_t nf = bpvm_read_u16_be(mem + cls + BPVM_CLS_OFF_NUM_FIELDS);
                for (uint32_t i = 0; i < nf; i++) {
                    uint32_t word = bpvm_read_u32_be(mem + cls + BPVM_CLS_OFF_FIELD_BITMAP + (i / 32u) * 4u);
                    if (!(word & (1u << (i & 31u)))) continue;
                    uint32_t r = (uint32_t) bpvm_read_i64_be(mem + cur + BPVM_OBJ_HEADER_SIZE + i * 4u);
                    if (!(r & BPVM_HANDLE_TAG) && r >= lo && r < hi) {
                        if (!bpvm_link_nombre_de_clase(vm, cls, nombre, sizeof nombre)) snprintf(nombre, sizeof nombre, "?");
                        snprintf(fallo, cap, "Overlay.unload: un objeto de %s apunta a un dato del programa cargado", nombre);
                        return 1;
                    }
                }
            } else if (type == BPVM_TYPE_ARRAY_REF) {
                uint32_t n = bpvm_read_u32_be(mem + cur + 4u);
                for (uint32_t i = 0; i < n; i++) {
                    uint32_t r = (uint32_t) bpvm_read_i64_be(mem + cur + BPVM_OBJ_HEADER_SIZE + i * 8u);
                    if (!(r & BPVM_HANDLE_TAG) && r >= lo && r < hi) {
                        snprintf(fallo, cap, "Overlay.unload: un array apunta a un dato del programa cargado");
                        return 1;
                    }
                }
            }
        }
        cur += total;
    }
    return 0;
}

/* Lo que ocupaba el programa, un bloque libre más. */
void bpvm_overlay_heap_suelta(bpvm_t* vm, const bpvm_overlay_t* o) {
    uint32_t hi = vm->heap_start;
    vm->heap_start = o->heap_antes;
    add_to_free_list(vm, o->heap_antes, hi - o->heap_antes);
    vm->gc_bump_threshold = (vm->heap_top - vm->heap_start) / 8u;
    if (vm->gc_bump_threshold < 4096u) vm->gc_bump_threshold = 4096u;
}

/* V8 #718 — el hueco para `total` B: el de dirección más baja entre los que valen, EL MISMO que encontraba la lista
 * única (#355). Un hueco vale si mide `total` justo o deja 12 B o más. Se miran las cabezas de las listas que pueden
 * valer —la de su tamaño y las de encima, menos las de R+4 y R+8—, que están en la VM; del heap sólo se lee el hueco
 * elegido, salvo en una lista por potencia de dos, donde caben tamaños distintos: en la suya, hasta el primero que
 * valga; en una que empieza a menos de 12 B de `total`, hasta el primero sin astilla. Devuelve 0 si ninguno vale; si
 * no, el hueco, y su lista, el de delante en ella y su tamaño.
 *
 * INVARIANTE DEL HEAP (por qué la astilla): un bloque ASIGNADO no guarda su tamaño en ningún sitio —block_total_size
 * lo RECALCULA desde type/length—, así que el tamaño físico de un bloque tiene que coincidir SIEMPRE con ese
 * recálculo, o el recorrido del heap (build_gc_valid_map / gc_sweep_phase) aterriza a mitad del siguiente y DESCARRILA
 * en silencio. BUG (cazado 15-jul, repro `--mem=131072 samples/MemT4d_Count.bp`, petaba en el concat nº 193 igual en
 * host que en la Pico): si el sobrante era < MIN_FREE_BLOCK (no representable como bloque libre) se REGALABA al bloque
 * asignado → ocupaba block_size pero block_total_size decía `total` → recorrido corto → mapa de cabeceras truncado →
 * is_heap_ref rechazaba objetos VIVOS → el barrido se los llevaba → USE-AFTER-FREE. Por eso un hueco que dejaría 4 u
 * 8 B de sobra no vale: se queda para una petición que le encaje.
 *
 * Dos caminos (el corto va con try_allocate_inner a la SRAM de la RP2350; el largo, poco frecuente, se queda fuera):
 * - EL CORTO, de 12 a 116 B —casi todas las reservas—: las listas de encima, salvo las de R+4 y R+8, valen enteras
 *   (sus huecos dejan 12 B o más), así que basta la cabeza más baja: un bucle pequeño sobre las dos palabras del mapa;
 * - EL LARGO, de 120 B en adelante, fuera de línea: en una lista por potencia de dos caben tamaños distintos (en la
 *   suya, hasta el primero que valga; en una que empieza a menos de 12 B de `total`, hasta el primero sin astilla). */
static inline BPVM_EN_LINEA uint32_t huecos_corta(const bpvm_t* vm, uint32_t total, uint32_t* lista) {
    uint32_t c = (total - BPVM_MIN_FREE_BLOCK) >> 2;   /* de 0 a 26 */
    uint32_t mejor = vm->huecos_cab[c], mc = c;          /* su tamaño justo: el más bajo */
    for (uint32_t w = 0u; w < 2u; w++) {
        uint32_t m = vm->huecos_mapa[w];
        if (w == 0u) m &= 0xFFFFFFFFu << (c + 3u);      /* las de encima, sin R+4 ni R+8 */
        while (m != 0u) {
            uint32_t j = (w << 5) + (uint32_t) __builtin_ctz(m);
            uint32_t h = vm->huecos_cab[j];
            m &= m - 1u;
            if (h != 0u && (mejor == 0u || h < mejor)) { mejor = h; mc = j; }
        }
    }
    *lista = mc;
    return mejor;
}

static uint32_t __attribute__((noinline)) huecos_larga(bpvm_t* vm, uint32_t total, uint32_t* lista,
                                                       uint32_t* anterior, uint32_t* tam) {
    uint8_t* mem = vm->memory;
    uint32_t c = huecos_lista(total);
    uint32_t mejor = 0u, mc = 0u, mprev = 0u, ms = 0u;   /* ms = 0: el elegido, aún sin leer */
    uint64_t m = (((uint64_t) vm->huecos_mapa[1] << 32) | vm->huecos_mapa[0])
                 & ~((((uint64_t) 2u) << c) - 1u);       /* las listas de encima */
    if (c < BPVM_HUECOS_EXACTAS) {
        if (vm->huecos_cab[c] != 0u) { mejor = vm->huecos_cab[c]; mc = c; }   /* su tamaño justo: el más bajo */
        if (c + 1u < BPVM_HUECOS_EXACTAS) m &= ~((uint64_t) 1u << (c + 1u));   /* R+4 y R+8: la astilla */
        if (c + 2u < BPVM_HUECOS_EXACTAS) m &= ~((uint64_t) 1u << (c + 2u));
    } else {   /* 128 B o más: en su lista caben tamaños distintos; el primero que valga */
        uint32_t prev = 0u, cur = vm->huecos_cab[c];
        while (cur != 0u) {
            uint32_t s = huecos_nodo(vm, cur, c);
            if (s == 0u) return 0u;
            if (s == total || (s > total && s - total >= BPVM_MIN_FREE_BLOCK)) {
                mejor = cur; mc = c; mprev = prev; ms = s;
                break;
            }
            if (s > total) g_alloc_astilla++;   /* #355: cabía, pero se descarta por la astilla */
            prev = cur;
            cur = bpvm_read_u32_be(mem + cur + 8);
        }
    }
    while (m != 0u) {   /* las de encima: todos sus huecos son mayores; vale su cabeza si es más baja que el mejor */
        uint32_t j = (uint32_t) __builtin_ctzll(m);
        uint32_t cur = vm->huecos_cab[j];
        m &= m - 1u;
        if (cur == 0u || (mejor != 0u && cur > mejor)) continue;
        if (huecos_minimo(j) - total >= BPVM_MIN_FREE_BLOCK) { mejor = cur; mc = j; mprev = 0u; ms = 0u; continue; }
        uint32_t prev = 0u;   /* empieza a menos de 12 B de `total`: el primero sin astilla */
        while (cur != 0u && (mejor == 0u || cur < mejor)) {
            uint32_t s = huecos_nodo(vm, cur, j);
            if (s == 0u) return 0u;
            if (s - total >= BPVM_MIN_FREE_BLOCK) { mejor = cur; mc = j; mprev = prev; ms = s; break; }
            g_alloc_astilla++;
            prev = cur;
            cur = bpvm_read_u32_be(mem + cur + 8);
        }
    }
    if (mejor == 0u) return 0u;
    if (ms == 0u && (ms = huecos_nodo(vm, mejor, mc)) == 0u) return 0u;   /* el elegido, mirado antes de entregarlo */
    *lista = mc;
    *anterior = mprev;
    *tam = ms;
    return mejor;
}

/* H3: intenta asignar `total` bytes. Devuelve la dirección de la cabecera, o 0 si no cabe (heap_start>0 → 0 nunca es
 * una cabecera válida). 1) el hueco más bajo que vale, de las listas (#718), partido si sobra; 2) bump desde
 * heap_next. */
static uint32_t BPVM_EN_SRAM try_allocate_inner(bpvm_t* vm, uint32_t total) {   /* #718: en la SRAM de la RP2350 */
    if ((vm->huecos_mapa[0] | vm->huecos_mapa[1]) != 0u) {   /* sin huecos, al final sin mirar nada */
        uint32_t lista = 0u, anterior = 0u, tam = 0u, cur;
        if (total <= 116u) {
            cur = huecos_corta(vm, total, &lista);
            if (cur != 0u && (tam = huecos_nodo(vm, cur, lista)) == 0u) cur = 0u;   /* mirado antes de entregarlo */
        } else {
            cur = huecos_larga(vm, total, &lista, &anterior, &tam);
        }
        if (cur != 0u) {
            huecos_quita(vm, lista, anterior, cur);
            if (tam > total) add_to_free_list(vm, cur + total, tam - total);   /* lo que sobra (12 B o más), a la suya */
            g_alloc_de_lista++;   /* #355: servida reciclando */
            vm->alloc_since_gc += total;   /* #357: el umbral cuenta VOLUMEN, no bump */
            return cur;
        }
    }
    /* 2) Bump.
     *
     * #355 — RESERVA DE EMERGENCIA (idea de Eduardo). El techo NO es stack_base:
     * es stack_base menos `heap_reserve`. Ese hueco queda intocable para el
     * programa y sólo se suelta cuando la reserva ya ha fallado de verdad, para
     * que quede sitio con el que CONSTRUIR el error.
     *
     * Por qué hacía falta: lanzar el OOM necesita memoria (la cadena del mensaje
     * y el objeto RuntimeError). Con el heap lleno esa reserva falla también,
     * `bpvm_throw_runtime_error` devuelve nulo y no hay excepción que lanzar —
     * el programa se queda sin aviso justo cuando más falta hace. La pescadilla
     * clásica: te quedas sin memoria para avisar de que no hay memoria.
     *
     * Se hace bajando el TECHO y no reservando un bloque a propósito: así no
     * fragmenta, no hay que llevarle la cuenta a nadie y soltarla es poner un
     * campo a cero. */
    if (vm->heap_next + total > vm->heap_top - vm->heap_reserve) return 0;
    uint32_t addr = vm->heap_next;
    vm->heap_next += total;
    g_alloc_de_bump++;   /* #355: servida ampliando el heap, sin reciclar nada */
    vm->alloc_since_gc += total;   /* #357 */
    return addr;
}

/* --- API pública del heap ---
 *
 * V7/H7 #593 (29-sep) — LA reserva, en UN método (Eduardo: «al final la reserva la ha de hacer un método único, no
 * n métodos»). Hasta hoy la repartían el asignador —el tipo y un 0 donde va la longitud o la clase— y 23 sitios que
 * escribían esa palabra a mano y daban de alta el handle aparte, a veces después de llenar el contenido: correcto
 * porque todos lo hacían bien, no porque no pudiera salir mal. Ahora, bajo el cerrojo y de una vez: el hueco (abajo,
 * heap_reservar), la cabecera ENTERA, el contenido a cero, la cuenta del bloque y el handle. El bloque nace completo
 * y con su handle: ningún GC lo ve a medias, y la tabla de handles conoce todo bloque vivo (con eso, las dos
 * comprobaciones de build_gc_valid_map son exactas). Devuelve el handle —bpref_deref da la dirección, para llenar
 * el contenido— o nulo si no cabe, en el heap o en la tabla; quien llama lanza «No space in heap» y
 * bpvm_throw_runtime_error escoge la prefabricada que toque (#430, #494). Espejo de heapNuevo (miVM). */
static uint32_t heap_reservar(bpvm_t* vm, uint32_t payload_bytes, int type, uint32_t cabecera, int para_error,
                              int a_cero);

/* `para_error`: es para construir un error (#355), y sólo entonces, si no cabe, puede gastar la reserva de emergencia.
 * V7/H12, 2b (5-oct): era una bandera de la VM (`building_error`), puesta mientras se construía la excepción; con dos
 * runs la veía también el otro: una reserva cualquiera suya, con el heap lleno, se llevaba la reserva del error, y al
 * acabar éste la bajaba con el otro aún construyendo el suyo. Ahora lo dice cada reserva, y no hay nada compartido. */
static bpref_t heap_nuevo(bpvm_t* vm, int type, uint32_t cabecera, uint32_t payload_bytes, int para_error, int a_cero) {
    bpref_t h = bpref_null();
    /* V8 #712 — lo que no cabe en la memoria de la VM entera, sin sitio y sin colectar; y así la cabecera y el redondeo
     * que se le suman dentro nunca dan la vuelta a los 32 bits. (Los tamaños calculados se multiplican en 64 bits en
     * quien llama: bpvm_prim_nuevo_array.) */
    if ((uint64_t) payload_bytes > (uint64_t) vm->memory_size) return h;
    /* SÓLO PRUEBAS (V7/H12, test-nat2runs) — una reserva hecha DESDE UNA NATIVE tarda en llegar: espera activa, en µs, y
     * SIN el cerrojo (con él, el otro run ni podría empezar a colectar). Así el otro run tiene tiempo de parar el mundo,
     * y la reserva lo encuentra con lo que la native lleva a medias sólo en su pila de C: el caso de N3 (heap.c, 2f).
     * Sin esto la carrera la ganaba casi siempre la native —tras su propia colecta seguía al instante, y el otro run
     * tardaba en despertar—: N3 se ejercitaba en ~1 de cada 100 llamadas, y su sabotaje salía verde 2 y 4 veces de cada
     * 10 (dos medidas). Con 300 µs, 10 de 10 rojas y ~500 etiquetas malas de 600 (V7_IDEAS §«La guarda de N3»). */
    if (vm->smp != NULL && vm->smp->ensayo_reserva_nativa_us > 0) {
        const bpvm_aot_callctx_t* cc = bpvm_aot_callctx();
        if (cc->tc != NULL && cc->cstack_hi != 0) {
            int64_t hasta = bpvm_platform_now_us() + vm->smp->ensayo_reserva_nativa_us;
            while (bpvm_platform_now_us() < hasta) { /* nada */ }
        }
    }
    bpvm_smp_lock(vm);
    uint32_t o = heap_reservar(vm, payload_bytes, type, cabecera, para_error, a_cero);
    if (o != 0u) h = bpvm_handle_register_bajo_cerrojo(vm, o);
    bpvm_smp_unlock(vm);
    return h;
}

bpref_t bpvm_heap_nuevo(bpvm_t* vm, int type, uint32_t cabecera, uint32_t payload_bytes) {
    return heap_nuevo(vm, type, cabecera, payload_bytes, 0, 1);
}

bpref_t bpvm_heap_nuevo_error(bpvm_t* vm, int type, uint32_t cabecera, uint32_t payload_bytes) {
    return heap_nuevo(vm, type, cabecera, payload_bytes, 1, 1);
}

/* V8 #736 (29-oct) — la tercera (bpvm_internal.h): la de un bloque que quien lo pide LLENA ENTERO antes de soltarlo;
 * sin la pasada a cero. */
bpref_t bpvm_heap_nuevo_para_llenar(bpvm_t* vm, int type, uint32_t cabecera, uint32_t payload_bytes) {
    return heap_nuevo(vm, type, cabecera, payload_bytes, 0, 0);
}

/* V8 #740 (29-oct) — la PILA de un hilo (bpvm_internal.h): el hueco de un byte[], con su cabecera entera y a cero, sin
 * handle. Lo que no cabe en la VM entera, como en heap_nuevo (#712), ni se intenta: ni colectar, ni que la cabecera y
 * el redondeo den la vuelta. Con el vm_lock tomado. */
uint32_t bpvm_heap_reservar_pila(bpvm_t* vm, uint32_t bytes) {
    if ((uint64_t) bytes > (uint64_t) vm->memory_size) return 0u;
    uint32_t user_ref = heap_reservar(vm, bytes, BPVM_TYPE_ARRAY_I8, bytes, 0, 1);
    return (user_ref != 0u) ? user_ref + 4u : 0u;
}

/* V7/H7 #610 — la puerta de la TABLA de handles, en su función porque se mira DOS veces en heap_reservar: antes de
 * reservar y tras la colecta del reintento (gc_stw suelta el cerrojo mientras espera, y otros workers pueden gastarse
 * los slots que había). El alta del handle va detrás de la reserva sin soltarlo, así que lo último que se mira es
 * esto: 1 = hay sitio para ella; 0 = no cabe. V8 #829: 0 ya no es por sí solo el OOM —tras la colecta de otro, quien
 * reserva colecta él y vuelve a mirar (heap_reservar)—, así que el aviso lo da quien se rinde (tabla_sin_sitio).
 * Asume vm_lock tomado. */
/* V9 #830 — tras la colecta de la marca, ¿la tabla sigue casi llena de vivos? Lo libre —lo que no se ha repartido nunca
 * y lo reciclado— por debajo del 20 % de la tabla, o de 128 huecos con las tablas chicas. Hasta #830 la tabla sólo crecía
 * si la colecta no reciclaba NINGÚN hueco: con los vivos cerca del tope reciclaba unos pocos, no crecía, y volvía a
 * colectar en cuanto se gastaban (un modelo, en FICHAS #830: al 97 % vivo, una colecta cada 124 reservas, 1610 en
 * 200 000; con esto, 47, y la tabla crece una vez). Hasta el 80 % vivo, las mismas colectas que antes. Se mira DESPUÉS de
 * colectar, así que la basura no hace crecer la tabla (8 B por hueco dentro del bloque: en la C3 y la C6 cuenta). La misma
 * regla en la VM-Java (heapAlloc, tablaCasiLlena). Asume vm_lock tomado. */
static int tabla_casi_llena(const bpvm_t* vm) {
    uint32_t cap    = vm->handles.cap;
    uint32_t libres = (vm->handles.next < cap ? cap - vm->handles.next : 0u) + vm->handles.free_top;
    uint32_t umbral = cap / 5u;
    if (umbral < 128u) umbral = 128u;
    return libres < umbral;
}

static int tabla_con_sitio(bpvm_t* vm) {
    /* #430 — resolver la presion de tabla, si la habia. Dos salidas buenas:
     * la colecta rellena la free-list (recicla) o, si todo sigue VIVO, se
     * crece AQUI — donde fallar tiene camino digno: el mismo contrato
     * "return 0 = OOM atrapable" del heap lleno. El flag se desarma en las
     * dos; volvera a armarse solo al cruzar la marca siguiente. (El segundo
     * termino: mismo lleno-duro que arriba — la colecta de la puerta pudo no
     * reciclar nada y el flag estar en 0.)
     * V9 #830 — y se crece también si recicló pero la tabla sigue casi llena de vivos (tabla_casi_llena), si cabe; si
     * no cabe (el tope, o el heap vivo), sigue con lo reciclado sin parar el mundo para nada. */
    if (vm->handles.pressure != 0 ||
        (vm->handles.cap != 0u && vm->handles.free_top == 0u &&
         vm->handles.next >= vm->handles.cap)) {
        int crecer = vm->handles.free_top == 0u
                     || (!bpvm_la_cola.sabotaje_crecer   /* (sabotaje: SÓLO PRUEBAS, la regla de antes) */
                         && tabla_casi_llena(vm) && bpvm_handles_puede_crecer(vm));
        if (!crecer) {
            vm->handles.pressure = 0;          /* reciclado, y con margen (o sin sitio para crecer): presion resuelta */
        } else if (tabla_crecer(vm)) {   /* #610: con el mundo parado */
            vm->handles.pressure = 0;          /* todo vivo, o casi (#830): tabla mas grande */
        } else if (vm->handles.free_top > 0u) {
            vm->handles.pressure = 0;          /* #830: no creció, pero hay reciclados: con ellos, como antes */
        } else {
            return 0;   /* ni reciclado ni más grande: quien llama decide si es el OOM (V8 #829) */
        }
    }
    return 1;
}

/* El aviso de la tabla sin sitio, cuando de verdad no lo hay: tras una colecta propia (V8 #829; antes lo daba
 * tabla_con_sitio, y con ella el OOM). Asume vm_lock tomado. */
static void tabla_sin_sitio(bpvm_t* vm) {
    /* ⚠️ EL AVISO ESTABA MUDO (29-ago). Era un `static` de fichero, o sea
     * UNA VEZ POR ARRANQUE — no por ejecucion, que es lo que decia su
     * propio texto. En la Pico, con la placa encendida y varias pruebas
     * corridas, ya estaba gastado: `SyncListDiag` murio por la tabla y
     * el unico mensaje que lo decia no salio. Se buscó el fallo en el
     * heap durante media hora. Ahora vive en el `vm`, que nace a cero en
     * cada RUN (calloc).
     *
     * Y dice el heap LIBRE a proposito: el OOM que el programa recibe se
     * llama "No space in heap" —no se puede cambiar sin romper la
     * paridad con la VM-Java— asi que sin este numero al lado, el
     * mensaje manda a mirar precisamente donde no esta el problema. */
    if (!vm->handles.oom_avisado) {
        vm->handles.oom_avisado = 1;
        /* #451 — desde que la tabla vive DENTRO del bloque, quedarse sin
         * handles ya significa quedarse sin memoria de verdad: la tabla
         * bajo hasta tocar el heap. Ya no hay que aclarar "no es el
         * heap", porque ahora si lo es — es la misma bolsa. */
        bpvm_diag_urgente("[bpvm] SIN SITIO para mas handles: %u slots ocupan "
                  "%u KB y la tabla ya toca el heap (vivo hasta %u, techo %u). "
                  "OOM atrapable.",
                  (unsigned) vm->handles.cap,
                  (unsigned)((vm->handles.cap * 8u) / 1024u),
                  (unsigned) vm->heap_next, (unsigned) vm->heap_top);
    }
}

/* El hueco: el GC proactivo, la presión de la tabla, la lista de libres, el bump y el OOM. Con el vm_lock tomado
 * (bpvm_heap_nuevo); sólo la llama él. Devuelve user_ref (= header_addr + 4), con la cabecera entera y el
 * contenido a cero, o 0 si no cabe. */
static uint32_t heap_reservar(bpvm_t* vm, uint32_t payload_bytes, int type, uint32_t cabecera, int para_error,
                              int a_cero) {
    uint32_t total = align4(BPVM_OBJ_HEADER_SIZE + payload_bytes);
    if (total < BPVM_MIN_FREE_BLOCK) total = BPVM_MIN_FREE_BLOCK;
    /* V8 #762 y #829 — si la última colecta la hizo ésta (o no ha habido): gc_stw lo dice. Quien sólo esperó la de
     * otro llega tarde a lo que soltó, y antes de rendirse colecta ella. */
    int propia = 1;

    /* H2 — Heap allocation y GC son críticos en SMP: bump pointer y
     * mark/sweep escriben estado compartido. Tomar el vm_lock global
     * serializa los workers contra heap. En legacy mode (vm->smp NULL)
     * el lock es no-op. V7/H7 #593: lo toma bpvm_heap_nuevo, para la reserva y el alta del handle juntas. */

    /* H3 (V2): GC PROACTIVO por umbral de crecimiento de bump. Evita el
     * over-commit (que el heap suba a su pico antes de colectar): si el bump
     * avanzó >= umbral desde el último GC, colecta ahora. gc_stw hace el baile
     * STW (mark scanea las pilas de todos los threads → deben estar en
     * safepoint con tc->sp sincronizado; en legacy/single-worker no hay baile).
     *
     * #430 — SEGUNDO EJE de presión: la TABLA DE HANDLES. El umbral #357 cuenta
     * VOLUMEN, y un programa de objetos chicos se le escapaba: 30.000 strings
     * son ~600 KB (bajo el umbral de 704 KB de la Metro) pero 30.000 slots — y
     * el salto de tabla a 65536 pide ~512 KB de SRAM que la Pico no tiene. Se
     * moría SIN haber colectado ni una vez (AotGcRt/AotGcRt2, 17-ago). El aviso
     * llega por la MARCA del final de la tabla (register arma handle_pressure
     * al repartir slot de la zona final) y dispara la MISMA colecta en la MISMA
     * puerta segura. Resolución abajo: reciclado ⇒ listo; todo vivo ⇒ crecer;
     * no se puede crecer ⇒ OOM atrapable. */
    {
        /* #430 — la presion de tabla llega como FLAG, no como aritmetica: la
         * MARCA al final de la tabla (idea de Eduardo) se cruza en register al
         * repartir un slot fresco de la zona final, y aqui solo se consulta.
         * Una colecta por cruce — el ritmo correcto sin heuristicas.
         * El segundo termino es el LLENO-DURO: los reusos de free-list no
         * rearman la marca, asi que la tabla puede llegar a llenarse del todo
         * con el flag en 0 (se vio con --handlecap=2048: el register de un
         * OP_NEW_OBJECT devolvia null y moria en INVOKE_VIRTUAL). Barato: solo
         * es verdad con la free-list seca. */
        int por_tabla = (vm->handles.pressure != 0) ||
                        (vm->handles.cap != 0u && vm->handles.free_top == 0u &&
                         vm->handles.next >= vm->handles.cap);
        int por_volumen = (vm->gc_bump_threshold != 0 &&
                           vm->alloc_since_gc >= vm->gc_bump_threshold);
        if (!vm->gc_suspended && (por_volumen || por_tabla)) {
            if (por_tabla)
                bpvm_diag("[bpvm] GC por TABLA de handles: %u/%u slots (marca cruzada)",
                          (unsigned) vm->handles.next, (unsigned) vm->handles.cap);
            /* #355 — QUE SE VEA SI EL GC RECICLA. Sin esto, una colecta que no
             * recupera nada es indistinguible de una que va bien: el heap se acaba
             * y el fallo aparece diez pasos mas alla, disfrazado de cadena vacia.
             *  es el bump antes de colectar; , tras el barrido (el
             * sweep RETROCEDE heap_next si la cola queda libre). Si los dos numeros
             * son iguales colecta a colecta, es que NO se esta reciclando. */
            uint32_t antes = vm->heap_next;
            if (por_tabla && bpvm_la_cola.ensayo_tabla_ajena) {
                /* SÓLO PRUEBAS (test_cola, la 22; #829): la colecta de la marca de la tabla, como si la hubiera hecho
                 * otro y los demás se hubieran gastado los slots que soltó —lo que con dos runs pasa de vez en
                 * cuando—, sin colectar. Si la tabla no tiene sitio, la reserva tiene que ir a colectar ella. */
                propia = 0;
                bpvm_la_cola.tablas_ajenas_fingidas++;
            } else {
                propia = gc_stw(vm);
            }
            bpvm_diag("[bpvm] GC: bump %u -> %u (recupera %d B, tope %u, heap %u..%u)",
                      (unsigned) antes, (unsigned) vm->heap_next,
                      (int)((long) antes - (long) vm->heap_next),
                      (unsigned) vm->gc_bump_threshold,
                      (unsigned) vm->heap_start, (unsigned) vm->heap_top);
            if (vm->gc_descarrilo) {   /* V7 #494: esta reserva lanza la del heap descarrilado (#659: la marca, de la tarea) */
                bpvm_aot_callctx()->reserva_descarrilada = 1;
                return 0;
            }
        }
    }

    /* #430: la presión de la tabla, resuelta ANTES de reservar (#610). V8 #829 — como #762 con el bloque: si tras la
     * colecta de otro la tabla no tiene sitio (los demás workers se gastaron los slots que soltó mientras ésta
     * esperaba, y no cabe más grande), colecta ésta y vuelve a mirar; sólo tras una colecta propia no lo hay. Lo vio la
     * red de #827: HeapEstres con dos workers, «No space in heap» con el heap lleno de basura. */
    while (!tabla_con_sitio(vm)) {
        if (propia || bpvm_la_cola.sabotaje_tabla) {   /* (sabotaje: SÓLO PRUEBAS, se rinde como antes) */
            tabla_sin_sitio(vm);
            return 0;   /* mismo cauce que el heap lleno: el caller lanza OOM */
        }
        propia = gc_stw(vm);
        if (vm->gc_descarrilo) {   /* V7 #494, como arriba (#659: la marca, de la tarea) */
            bpvm_aot_callctx()->reserva_descarrilada = 1;
            return 0;
        }
    }

    uint32_t addr = try_allocate_inner(vm, total);
    if (addr == 0) {
        /* Sin sitio en free-list ni bump: STW GC y reintentar. V8 #762 — hasta una colecta PROPIA: quien colecta sigue con
         * el cerrojo y reserva el primero, y si ahí no cabe, no cabe. Quien sólo esperó la de otro llega tarde: lo que se
         * soltó puede habérselo gastado ya el resto, y rendirse entonces era un «No space in heap» con el heap lleno de
         * basura. (La VM-Java siempre colectó ella: heapAlloc.) */
        int fingida = bpvm_la_cola.ensayo_colecta_ajena;   /* SÓLO PRUEBAS (test_cola, la 21; #800) */
        do {
            if (fingida) {
                /* SÓLO PRUEBAS: la primera, como si la hubiera hecho otro y no hubiera dejado sitio —lo que con dos runs
                 * pasa de vez en cuando, y con uno nunca—, sin colectar. La reserva tiene que ir a colectar ella. */
                fingida = 0;
                propia = 0;
                bpvm_la_cola.colectas_ajenas_fingidas++;
            } else {
                propia = gc_stw(vm);
            }
            if (vm->gc_descarrilo) {   /* V7 #494: no hay reintento; la del heap descarrilado (#659: la marca, de la tarea) */
                bpvm_aot_callctx()->reserva_descarrilada = 1;
                return 0;
            }
            /* V7/H7 #610 — la tabla, otra vez: gc_stw soltó el cerrojo mientras esperaba, y otros workers pueden haberse
             * gastado los slots que había. Aún no hay nada reservado: si hay que crecer, se puede esperar. V8 #829: y si
             * no hay sitio tras la colecta de otro, otra vuelta, que colecta ésta. */
            if (!tabla_con_sitio(vm)) {
                if (propia || bpvm_la_cola.sabotaje_tabla) {   /* (sabotaje: SÓLO PRUEBAS) */
                    tabla_sin_sitio(vm);
                    return 0;
                }
                continue;   /* al `while`: addr sigue en 0 y la colecta no fue propia */
            }
            addr = try_allocate_inner(vm, total);
        } while (addr == 0 && !propia && !bpvm_la_cola.sabotaje_reserva);   /* (sabotaje: SÓLO PRUEBAS) */
        if (addr == 0) {
            /* #355 — EL OOM ERA MUDO: se devolvia 0 y el que llama decidia si
             * mirarlo. Los que no lo miran empujan una ref nula, y de ahi salen
             * cadenas VACIAS que se imprimen como lineas en blanco y revientan
             * al leerlas. Con handles el OOM es ATRAPABLE desde H1: esto tiene
             * que llegar ahi, no evaporarse. De momento GRITA. */
            /* #355 — LA RESERVA SE GASTA AQUI Y SOLO AQUI: una reserva PARA
             * construir una excepcion que falla (`para_error`). Antes la soltaba el
             * throw nada mas entrar, y el log de la Pico lo delato — se la
             * llevaba el primer RuntimeError de cualquier clase y encima decia
             * "heap lleno" con el heap recien vaciado. La red es para cuando
             * de verdad no cabe el error, no para cada excepcion. */
            if (para_error && vm->heap_reserve != 0u) {
                bpvm_heap_release_reserve(vm);
                addr = try_allocate_inner(vm, total);
                if (addr != 0) goto con_reserva;
            }
            /* #355 — CON FRENO. La 1a version de esto no lo tenia y fue un
             * ERROR CARO: con el heap lleno CADA intento de reserva ya hace DOS
             * barridos completos (el proactivo y el del reintento), y encima
             * escribia una linea de log. En un bucle, a 150 MHz y con 268 KB,
             * eso no parece lento: parece un CUELGUE. Lo vio Eduardo en la Pico.
             * El 1er aviso es el que informa; los demas solo estorban. */
            /* Mismo arreglo que el aviso de la tabla: era un `static`, o sea una
             * vez por ARRANQUE aunque el texto dijera "por ejecucion". Ahora en
             * el `vm`, que nace a cero en cada RUN. Este SI es el heap lleno de
             * verdad — y por eso importa que se distinga del otro. */
            if (!vm->heap_oom_avisado) {
                vm->heap_oom_avisado = 1;
                bpvm_diag_urgente("[bpvm] SIN MEMORIA en el heap DE VERDAD: pedidos %u B y no "
                          "caben (bump %u, tope de pila %u, libres %u KB). Este aviso sale "
                          "UNA vez por ejecucion; el que llamo deberia lanzar OOM atrapable.",
                          (unsigned) total, (unsigned) vm->heap_next,
                          (unsigned) vm->heap_top,
                          (unsigned)((vm->heap_top - vm->heap_next) / 1024u));
            }
            return 0;   /* OOM real: ni con la reserva de emergencia cabe */
        }
    }
con_reserva: ;

    uint32_t tag = ((uint32_t)(type & 0x3F)) << BPVM_TAG_TYPE_SHIFT;
    bpvm_write_u32_be(vm->memory + addr, tag);
    /* V7/H7 #593 — la cabecera ENTERA, aquí y no en quien llama: la longitud de un array o la clase de un
     * objeto. Antes se dejaba un 0 y la escribían a mano 23 sitios. */
    bpvm_write_u32_be(vm->memory + addr + 4, cabecera);

    uint32_t user_ref = addr + 4;
    /* Zero-inicializar el resto del payload (importante al reusar free-list). V8 #736 (29-oct): salvo el de un bloque
     * que quien lo pide llena ENTERO antes de soltarlo (bpvm_heap_nuevo_para_llenar: una cadena que nace con sus
     * bytes): ahí los ceros no los veía nadie, y en la PSRAM de la Metro eran un 28 % de crear una cadena grande. Un
     * byte[] no lleva referencias que el GC siga, así que no ponerlo a cero es seguro. SÓLO PRUEBAS: con
     * -DBPVM_ENVENENA_SIN_CERO, esos bloques nacen llenos de 0xA5: un sitio que no los llenara entero sacaría basura a
     * la vista, y la paridad contra miVM lo cantaría. */
    if (payload_bytes > 0 && a_cero) {
        memset(vm->memory + user_ref + 4, 0, payload_bytes);
    }
#ifdef BPVM_ENVENENA_SIN_CERO
    else if (payload_bytes > 0) {
        memset(vm->memory + user_ref + 4, 0xA5, payload_bytes);
    }
#endif
    vm->heap_bloques++;   /* V7/H7 #593: un bloque más */
    return user_ref;
}

/* Helper: aloca un string a partir de una const-string C. H2 (V2): los
 * strings son TYPE_ARRAY_I8 con los bytes UTF-8 tal cual (1 byte/elem).
 * `len` = nº de bytes de `s`. */
static uint32_t heap_alloc_string(bpvm_t* vm, const char* s, size_t len, int para_error) {
    bpref_t h = heap_nuevo(vm, BPVM_TYPE_ARRAY_I8, (uint32_t) len, (uint32_t) len, para_error, 0);   /* #593; #736 */
    if (h.v == 0u) return 0;
    uint32_t ref = bpref_deref(vm, h);
    if (len > 0) memcpy(vm->memory + ref + 4, s, len);   /* V8/H5: una copia de bytes, de una vez */
    bpvm_str_nace(vm, ref);   /* V8/H5: el bit «todo ASCII», por los bytes que lleva */
    return (uint32_t) h.v;   /* string: idx|TAG (gen=0); reuso de strings = paso 6 */
}

uint32_t bpvm_heap_alloc_string(bpvm_t* vm, const char* s, size_t len) {
    return heap_alloc_string(vm, s, len, 0);
}

uint32_t bpvm_heap_alloc_string_error(bpvm_t* vm, const char* s, size_t len) {
    return heap_alloc_string(vm, s, len, 1);
}

/* Trigger manual de GC (el `gc()` del programa). V7/H12, etapa 2b (5-oct): por el MISMO camino que el GC que salta
 * solo al reservar —gc_stw—: con varios runs, el mundo parado (los demás, quietos en su punto seguro) y un colector a
 * la vez (si otro ya colecta, se espera a que acabe: ésa es la colecta). Antes sólo cogía el cerrojo, y con dos runs
 * recogía mientras el otro seguía ejecutando, con un objeto recién creado que el GC aún no veía. Con un run, igual
 * que siempre. (SÓLO PRUEBAS: con el sabotaje de la cola, el camino de antes.) */
void bpvm_heap_gc(bpvm_t* vm) {
    bpvm_smp_lock(vm);
    if (bpvm_la_cola.sabotaje_gc) bpvm_gc(vm);
    else                          gc_stw(vm);
    bpvm_smp_unlock(vm);
}
