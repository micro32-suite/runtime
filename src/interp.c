/*
 * interp.c — intérprete F1.
 *
 * Subset cubierto: opcodes 0x00..0x6C salvo los que requieren heap
 * (NEWARRAY*, ALOAD*, ASTORE*, CALL_BUILTIN, NEW_OBJECT, GET/SET_FIELD,
 * INVOKE_VIRTUAL, TRY/THROW, INSTANCEOF, FREE_REF, PRINT_STRING que
 * lee desde array). Eso queda para F2 (heap) y F3 (clases).
 *
 * Single-thread: usamos siempre el hilo main (vm->hilo_main; V7/H12: la cola de hilos). El scheduler
 * propio de la VM viene en F4 con FreeRTOS.
 *
 * El intérprete trabaja sobre locales `pc`, `sp`, `bp`, `cs` que se
 * cargan/guardan al ThreadContext del thread main. Mismo patrón que
 * la VM Java.
 */

#include "bpvm_out.h"
#include <stdarg.h>
#include "bpvm_internal.h"
#include "bpvm_opcodes.h"
#include "aot_registry.h"        /* H3 #160: hijack BP→AOT en OP_CALL/CALL_EXT */
#include "bpvm_aot_helpers.h"    /* P-aot-call-bp: struct aot_helpers_v1 completa */
#include "bpvm_nativa.h"         /* V7/H5 P2b.3: el ejecutor de una native */
#include "bpvm_prims.h"          /* V7/H5 P2b: las primitivas compartidas con el AOT */

#include "bpvm_comm.h"
#include "bpvm_io.h"   /* V6/A1 — la salida va al hilo io */
#include "bpvm_alloc.h"   /* V7/H7 #600: el búfer de la línea de un hilo */

#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include <math.h>      /* fmodf */

/* Helper: emite un texto al sink correcto.
 *
 * Orden de prioridad:
 *   1. Modo SMP — encola en la output queue. El comm task drena y, EN
 *      HILO ÚNICO, invoca output_cb (o fwrite a stdout si no hay). Esto
 *      serializa: dos workers no entrelazan ni fwrite ni una llamada al
 *      callback (importante en Pico, donde output_cb hace wire-v1
 *      wrapping con varios fputs por chunk). oq_push es atómico por
 *      llamada (toma el mutex de la queue), así que cada emit_text sale
 *      contiguo. NOTA: la atomicidad de LÍNEA completa (bufferizar
 *      per-tc hasta '\n') se intentó en #185 pero infló bpvm_t ~4 KB
 *      (×32 threads) y reventó la RAM de la Pico → revertido. Desde
 *      V7/H7 #600 la línea de un `print` se guarda en el hilo con un
 *      PUNTERO (bpvm_thread_t.linea: el búfer, sólo en quien imprime
 *      varias piezas) y sale entera: ver bpvm_linea_* más abajo.
 *   2. Modo legacy single-worker — si hay callback, va ahí; si no,
 *      fwrite directo. Sin overhead extra para el camino existente.
 */
static void emit_textv(bpvm_t* vm, const bpvm_trozo_t* t, int n) {
    /* V6/A1 — con el hilo `io` en marcha, un `print` es UN EMPUJÓN A LA COLA y
     * vuelve. Ni marco JSON ni escritura al transporte: eso lo hace `io`, una
     * vez por línea. Medido en la C6 (4-sep): 0,84 ms por línea antes.
     * V7/H7 #600 — y los trozos de una línea, seguidos (bpvm_oq_pushv). */
    if (vm->io) {
        bpvm_io_writev(vm, t, n);
    } else if (vm->smp) {
        bpvm_comm_output_enqueuev(vm, t, n);
    } else if (vm->output_cb) {
        for (int i = 0; i < n; i++) if (t[i].n) vm->output_cb(t[i].p, t[i].n, vm->output_user);
    } else {
        for (int i = 0; i < n; i++) if (t[i].n) fwrite(t[i].p, 1, t[i].n, stdout);
    }
}

static void emit_text(bpvm_t* vm, const char* s, size_t len) {
    bpvm_trozo_t t;
    t.p = s; t.n = len;
    emit_textv(vm, &t, 1);
}

/* ─── V7/H7 #600 — LA LÍNEA DE UN `print`, ENTERA (el porqué, en bpvm_out.h) ───────────────────────────
 * Las piezas (*_NONL, PRINT_CHAR) van a la línea del hilo; el salto (PRINT_NL, o las que llevan salto:
 * PRINT_STRING, LPRINT…) la saca de UN empujón con lo suyo. Lo que sale es lo mismo que antes, byte a byte. */

/* Que quepan `mas` bytes más en la línea de `tc`: crece doblando, hasta BPVM_LINEA_MAX. 0 = no caben (la línea
 * pasa del tope, o no hay memoria): entonces ya no puede salir entera. */
static int linea_hueco(bpvm_thread_t* tc, size_t mas) {
    size_t need = (size_t) tc->linea_len + mas;
    if (need > BPVM_LINEA_MAX) return 0;
    if (need <= tc->linea_cap) return 1;
    size_t cap = tc->linea_cap ? tc->linea_cap : 64u;
    while (cap < need) cap *= 2;
    if (cap > BPVM_LINEA_MAX) cap = BPVM_LINEA_MAX;
    char* p = (char*) bpvm_malloc(cap);
    if (!p) return 0;
    if (tc->linea_len) memcpy(p, tc->linea, tc->linea_len);
    bpvm_free(tc->linea);
    tc->linea = p;
    tc->linea_cap = (uint32_t) cap;
    return 1;
}

void bpvm_linea_pieza(bpvm_t* vm, bpvm_thread_t* tc, const char* s, size_t len) {
    if (!vm || !s || len == 0) return;
    if (tc && linea_hueco(tc, len)) {
        memcpy(tc->linea + tc->linea_len, s, len);
        tc->linea_len += (uint32_t) len;
        return;
    }
    /* Sin hilo al que guardársela, o la línea ya no cabe: lo guardado y esta pieza salen ya, como antes. */
    bpvm_linea_vaciar(vm, tc);
    emit_text(vm, s, len);
}

/* V8 #755 — el salto que pone la VM al final de una línea (el porqué, en bpvm_out.h): `\n` salvo que quien la arranca
 * fije otro (la consola del PC en Windows, `\r\n`). Uno para todo el proceso: una app por VM. */
static const char* s_salto = "\n";
static size_t s_salto_len = 1u;

void bpvm_set_salto(const char* s) {
    if (!s || !*s) return;
    s_salto = s;
    s_salto_len = strlen(s);
}

void bpvm_linea_fin(bpvm_t* vm, bpvm_thread_t* tc, const char* s, size_t len) {
    bpvm_trozo_t t[3];
    int n = 0;
    if (!vm) return;
    if (tc && tc->linea_len) { t[n].p = tc->linea; t[n].n = tc->linea_len; n++; }
    if (s && len)            { t[n].p = s;         t[n].n = len;           n++; }
    t[n].p = s_salto; t[n].n = s_salto_len; n++;
    emit_textv(vm, t, n);
    if (tc) tc->linea_len = 0;
}

void bpvm_linea_vaciar(bpvm_t* vm, bpvm_thread_t* tc) {
    if (!vm || !tc || tc->linea_len == 0) return;
    emit_text(vm, tc->linea, tc->linea_len);
    tc->linea_len = 0;
}

/* V7/H5 (#558) — el mismo camino, para quien escribe en nombre del programa desde C (los helpers del AOT). */
void bpvm_emit(bpvm_t* vm, const char* s, size_t len) {
    if (vm && s && len) emit_text(vm, s, len);
}

/* V6/#478 — LA TRAZA DE LAS FACHADAS, POR EL MISMO CAMINO QUE EL `print`.
 *
 * Antes escribian con printf directo a stdout: otro buffer, otro orden, y en
 * placa ni siquiera llegaban al wire. El porque largo, en include/bpvm_diag.h.
 * La VM activa es un global a proposito (una app por VM), como el s_dbg_vm del
 * depurador. */
static bpvm_t* s_out_vm = NULL;

void bpvm_out_set_vm(bpvm_t* vm) { s_out_vm = vm; }

static void out_texto_tal_cual(const char* s, size_t len) {
    if (s_out_vm) emit_text(s_out_vm, s, len);
    else          fwrite(s, 1, len, stdout);   /* fachada suelta en una herramienta */
}

/* Una traza la escribe la VM: sus `\n` son saltos de línea, y salen con el salto fijado (#755), como en la VM-Java,
 * que las escribe con println. De UN empujón, como antes (#659): los trozos, en una sola escritura. */
static void out_texto(const char* s, size_t len) {
    if (!s_out_vm || (s_salto_len == 1u && s_salto[0] == '\n')) { out_texto_tal_cual(s, len); return; }
    bpvm_trozo_t t[16];
    int n = 0;
    size_t ini = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] != '\n') continue;
        if (n + 2 > (int) (sizeof t / sizeof t[0])) { emit_textv(s_out_vm, t, n); n = 0; }   /* una traza de muchas líneas */
        if (i > ini) { t[n].p = s + ini; t[n].n = i - ini; n++; }
        t[n].p = s_salto; t[n].n = s_salto_len; n++;
        ini = i + 1;
    }
    if (len > ini) {
        if (n + 1 > (int) (sizeof t / sizeof t[0])) { emit_textv(s_out_vm, t, n); n = 0; }
        t[n].p = s + ini; t[n].n = len - ini; n++;
    }
    if (n) emit_textv(s_out_vm, t, n);
}

void bpvm_out(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    out_texto(buf, ((size_t) n < sizeof(buf)) ? (size_t) n : sizeof(buf) - 1);
}

/* V7 #659 — una traza en varias piezas, compuesta y de UN empujón (el porqué, en bpvm_out.h). */
void bpvm_out_linea(bpvm_out_linea_t* l, const char* fmt, ...) {
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = ((size_t) n < sizeof(buf)) ? (size_t) n : sizeof(buf) - 1;
    if (l->n + len > l->cap) {
        size_t cap = l->cap ? l->cap : 128u;
        while (cap < l->n + len) cap *= 2u;
        char* p = (char*) bpvm_malloc(cap);
        if (!p) {   /* sin memoria: lo compuesto sale ya, y esta pieza detrás —a trozos, como antes— */
            bpvm_out_linea_fin(l);
            out_texto(buf, len);
            return;
        }
        if (l->n) memcpy(p, l->p, l->n);
        bpvm_free(l->p);
        l->p = p;
        l->cap = cap;
    }
    memcpy(l->p + l->n, buf, len);
    l->n += len;
}

void bpvm_out_linea_fin(bpvm_out_linea_t* l) {
    if (l->n) out_texto(l->p, l->n);
    bpvm_free(l->p);
    l->p = NULL;
    l->n = 0u;
    l->cap = 0u;
}

/* V7/H7 #600 — los números: con salto, la línea se cierra con ellos (bpvm_linea_fin); sin él, son una pieza. */
static void emit_pieza_o_fin(bpvm_t* vm, bpvm_thread_t* tc, const char* buf, int n, int newline) {
    if (n <= 0) return;
    if (newline) bpvm_linea_fin(vm, tc, buf, (size_t) n);
    else         bpvm_linea_pieza(vm, tc, buf, (size_t) n);
}

static void emit_int(bpvm_t* vm, bpvm_thread_t* tc, int32_t v, int newline) {
    char buf[32];
    int n = bpvm_format_i32(buf, v);   /* V8 #734: antes, snprintf */
    emit_pieza_o_fin(vm, tc, buf, n, newline);
}

/* H1.2 (V2): print de un long (i64). Vía bpvm_format_i64 (u64_dec) — NO %lld de
 * snprintf, que el newlib-nano del STM32 no soporta (salía "ld"). Byte-idéntico. */
static void emit_long(bpvm_t* vm, bpvm_thread_t* tc, int64_t v, int newline) {
    char buf[24];
    int n = bpvm_format_i64(buf, v);
    emit_pieza_o_fin(vm, tc, buf, n, newline);
}

/* #186 — invoca un thunk AOT con un boundary de fault armado.
 *
 * El setjmp vive AQUÍ (no en bpvm_interp_run_quantum) a propósito: si
 * estuviera en el intérprete, sus registros calientes (pc/sp/bp/cs/mem)
 * quedarían potencialmente clobbered por el longjmp (-Wclobbered) y
 * habría que marcarlos volatile, penalizando el hot loop. Con el setjmp
 * en este wrapper, el frame del intérprete nunca está en juego.
 *
 * Si el native lanza (throw_runtime → longjmp), construimos el
 * RuntimeError con el mensaje del fault-slot y lo propagamos por el
 * eh_stack del thread (maquinaria F5 reutilizada). Devuelve:
 *   0 = el native terminó normal,
 *   1 = fault cazado por un try/catch BP (tc->pc/sp/bp/cs → handler),
 *   2 = fault NO cazado (eh_unwind dejó el thread TERMINATED).
 * tc->cs debe estar fijado por el caller (throw_runtime_error localiza
 * la clase RuntimeError por el cs del módulo en curso). */
/* #389 — class_ptr del bloque de una ref, o 0 si la ref no apunta a un OBJETO
 * vivo del heap. ESPEJO de `classPtrOfRefOr0` de la VM-Java, que ya validaba
 * el tipo de bloque; aquí INSTANCEOF leía el class_ptr A CIEGAS, así que una
 * cadena dentro de un `Object` hacía que el recorrido de herencia caminara
 * sobre su longitud como si fuera un descriptor — basura, y una divergencia
 * de paridad latente (miVM contestaba 0 limpio). La usan INSTANCEOF y
 * CHECKCAST: una regla, un sitio. */
static uint32_t class_ptr_of_ref_or0(bpvm_t* vm, bpref_t ref) {
    if (bpref_is_null(ref)) return 0;
    uint32_t ur = bpref_deref(vm, ref);
    if (ur == 0) return 0;
    uint32_t header = ur - 4;
    if (header < vm->heap_start || header >= vm->heap_next) return 0;
    uint32_t tag = bpvm_read_u32_be(vm->memory + header);
    if (tag & BPVM_TAG_FREE_BIT) return 0;
    if ((int)((tag & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT) != BPVM_TYPE_OBJECT)
        return 0;
    return (uint32_t) bpvm_read_i32_be(vm->memory + ur);
}

/* #389 — ¿la ref es una CADENA? Para `string(o)`. Y las cadenas viven en DOS
 * sitios, que es lo que el primer intento no sabía (lo cazó el caso 6 del
 * reproductor: `string(o)` con un literal dentro LANZABA):
 *
 *   - en el HEAP (las construidas: concat, substring…): bloque con cabecera,
 *     el tag tiene que decir ARRAY_I8 y no estar libre;
 *   - en la REGIÓN DE DATOS (los literales, `[u32 len][utf8]` SIN cabecera de
 *     bloque): cualquier dirección por debajo del heap. Ahí no hay tag que
 *     mirar — y no hace falta: en un `Object` sólo pueden vivir objetos
 *     (siempre heap), cadenas y null, así que una dirección de datos SOLO
 *     puede ser un literal de cadena. Es el sistema de tipos el que lo
 *     garantiza, no esta función.
 *
 * Direcciones por ENCIMA del heap (la zona de pilas) se rechazan: una cadena
 * legítima no vive ahí. */
static int ref_es_cadena(bpvm_t* vm, bpref_t ref) {
    if (bpref_is_null(ref)) return 0;
    uint32_t ur = bpref_deref(vm, ref);
    if (ur == 0) return 0;
    if (ur < vm->heap_start) return 1;              /* literal en datos */
    uint32_t header = ur - 4;
    if (header >= vm->heap_next) return 0;          /* zona de pilas: jamás */
    uint32_t tag = bpvm_read_u32_be(vm->memory + header);
    if (tag & BPVM_TAG_FREE_BIT) return 0;
    return (int)((tag & BPVM_TAG_TYPE_MASK) >> BPVM_TAG_TYPE_SHIFT) == BPVM_TYPE_ARRAY_I8;
}

int bpvm_aot_call_guarded(bpvm_t* vm, bpvm_thread_t* tc,
                          bpvm_aot_thunk_t aot, uint32_t* sp, uint32_t* bp) {
    bpvm_aot_fault_t* f = bpvm_aot_fault_slot();
    int prev_armed = f->armed;   /* leaf natives: siempre 0; defensivo si anidaran */
    /* #571 — SU límite, en SU marco: una native interior (native → BP → native) arma el suyo y, al
     * volver, deja armado otra vez el de fuera. Fijados antes del setjmp y sin mutar después. */
    jmp_buf mi_buf;
    jmp_buf* prev_buf = f->buf;
    /* P-aot-call-bp: publica el contexto del puente native→BP por si el thunk
     * llama a vm->aot_helpers->call_bp_i32 (necesita tc + los registros sp/bp
     * vivos del intérprete). Save/restore para soportar anidamiento
     * native→BP→native. prev_cc/prev_armed se fijan ANTES del setjmp y no se
     * mutan después → seguros tras el longjmp (no requieren volatile). */
    bpvm_aot_callctx_t* cc = bpvm_aot_callctx();
    bpvm_aot_callctx_t prev_cc = *cc;
    cc->tc = tc; cc->sp_p = sp; cc->bp_p = bp;
    cc->vm = vm;   /* V8 #805: para la entrada de la native (read_ref) */
    /* #302 paso 3 — el techo para el escaneo conservador del GC (ver el campo).
     * Con anidamiento gana el guard MÁS EXTERNO: sus frames quedan por encima
     * del interno y también contienen handles vivos. `prev_cc` es un local de
     * ESTE frame, así que su dirección es un techo válido. El restore de abajo
     * (`*cc = prev_cc`) lo deja como estaba, anidado o no. */
    if (cc->cstack_hi == 0) cc->cstack_hi = (uintptr_t) &prev_cc;
    /* Y tc->sp al día: el GC marca la pila BP hasta tc->sp, y el camino AOT era
     * el único que alocaba (vía helpers) sin sincronizarlo — los 19 safepoints
     * del intérprete lo hacen siempre. Aquí `*sp` aún es el valor PRE-pop, así
     * que los slots de los argumentos quedan dentro del rango escaneado. */
    tc->sp = *sp;
    /* V7 #578 — los aterrizajes de los `try` de una native de FUERA quedan debajo de este límite: lo que lance ésta
     * llega aquí (y de aquí, por el intérprete, a su `try` si está). Fijado antes del setjmp, como los de arriba. */
    void** prev_nativo = f->nativo;
    f->nativo = NULL;
    f->buf = &mi_buf;
    if (setjmp(mi_buf) == 0) {
        f->armed = 1;
        f->pending_ref = 0;   /* #213: estado fresco por invocación */
        f->clase = NULL;      /* H7.5: también la clase */
        aot(vm, sp, bp);
        /* #578 — una native vuelve con todos sus `try` cerrados; si no, el AOT se equivocó (el registro estaba en su
         * marco, ya muerto). Se dice y se sigue: el de fuera se repone igual. */
        if (f->nativo != NULL)
            bpvm_diag_urgente("[aot] #578: una native vuelve con un try sin cerrar (el C del AOT no saca su aterrizaje)");
        f->armed = prev_armed;
        f->buf = prev_buf;    /* #571 */
        f->nativo = prev_nativo;
        *cc = prev_cc;
        return 0;
    }
    f->armed = prev_armed;
    f->buf = prev_buf;        /* #571: el de fuera, otra vez */
    f->nativo = prev_nativo;  /* #578 */
    *cc = prev_cc;
    /* #213 — si el native dejó una excepción YA construida (throw_ref de una
     * clase de usuario via factory), propagarla tal cual; si no, construir el
     * RuntimeError clásico con el mensaje del fault-slot. */
    bpref_t obj;
    if (f->pending_ref != 0) {
        /* #302 paso 2 — pending_ref es un handle EMPAQUETADO (idx|TAG); regen le
         * pone la gen VIVA del slot → handle válido que el eh_stack propaga (antes
         * quedaba gen=0, sólo correcto para un objeto recién creado sin GC). */
        obj = bpref_regen(vm, f->pending_ref);
        f->pending_ref = 0;
    } else {
        obj = bpvm_throw_error_clase(vm, tc, f->clase ? f->clase : BPVM_CLASE_RUNTIME, f->msg);   /* H7.5: con su tipo */
        f->clase = NULL;
    }
    return bpvm_eh_unwind(vm, tc, obj) ? 1 : 2;
}

/* P-aot-call-bp — NÚCLEO del puente native→BP. Monta un frame BP sobre el
 * stack de tc (igual que OP_CALL, pero saved_pc = celda del sentinela
 * OP_NATIVE_RETURN), corre bpvm_interp_run_quantum ANIDADO hasta que el status
 * sea BPVM_NATIVE_RETURN (la función BP hizo RET → pc cayó en el sentinela con
 * el retorno en el top), lee el retorno (4 bytes) y restaura los registros del
 * intérprete exterior (vía cc->sp_p/bp_p). Para métodos, args[0] = this.
 * Restricción v1: la función BP no debe ceder al scheduler ni terminar el
 * thread. Errores → throw_runtime (longjmp al boundary de #186). cc/tc ya
 * validados por el caller. */
static int32_t bridge_run_bp_frame(bpvm_t* vm, bpvm_thread_t* tc,
                                   bpvm_aot_callctx_t* cc,
                                   uint32_t target_cs, uint32_t target_abs,
                                   const int32_t* args, int nargs, uint32_t ref_mask,
                                   int ret_is_ref, int desde_nativa) {
    uint8_t* mem = vm->memory;
    uint32_t sp = *cc->sp_p;        /* registros vivos del intérprete exterior */
    uint32_t bp = *cc->bp_p;
    uint32_t caller_cs = tc->cs;

    /* V8 #740 (29-oct, la b) — el marco que monta el puente (los argumentos, hasta 32 de 8 B, y los 12 B del CALL) se
     * escribe aquí, en C, sin pasar por la comprobación del intérprete: se mira antes, con el mismo paso. Si no cabe,
     * la excepción de siempre, en la native que llamó; antes de apilar nada (ni el suelo de abajo). */
    {
        uint32_t marco = 12u;
        for (int i = 0; i < nargs; i++) marco += ((ref_mask >> i) & 1u) ? 8u : 4u;
        if ((uint64_t) sp + marco + BPVM_PILA_PASO > (uint64_t) tc->stack_top) {
            char em[64];
            snprintf(em, sizeof em, "desbordamiento de pila (el hilo tiene %u B)",
                     (unsigned) (tc->stack_top - tc->stack_base));
            vm->aot_helpers->throw_runtime(vm, em);
            return 0;   /* inalcanzable */
        }
    }

    /* V7 #672 (9-oct) — EL SUELO DE LAS EXCEPCIONES. Una excepción que el código BP no atrapa no puede buscar
     * manejador por DEBAJO de la native: sus marcos de C siguen vivos. Lo hacía —el `catch` de fuera corría DENTRO de
     * este intérprete anidado, encima de la native, y al acabar el programa el puente decía «la función BP
     * cedió/falló»—. Ahora el puente apila un `catch` de cualquier clase cuyo código es el sentinela de vuelta, con la
     * pila de la native: la excepción que llega hasta él sale de aquí y se relanza DENTRO de la native (throw_ref, al
     * acabar), que la deja pasar —o la atrapa su `try`, #578— hasta el límite de fallos, como en el intérprete. Lo
     * que el código anidado apiló se va con él en cualquier salida (`suelo`). El puente de un builtin (la GUI de
     * legado) no lo pone: allí no hay native a la que salir. */
    int suelo = tc->eh_stack_size;
    if (desde_nativa) {
        bpvm_eh_push(tc, (int32_t) BPVM_SENTINEL_NATIVE_RETURN_ADDR, (int32_t) sp, (int32_t) bp,
                     (int32_t) caller_cs, 0 /* cualquier clase */);
        if (tc->eh_stack_size != suelo + 1) {
            vm->aot_helpers->throw_runtime(vm, "call_bp: sin memoria para el suelo de las excepciones del puente");
            return 0;   /* inalcanzable */
        }
    }

    /* Frame falso (réplica exacta de OP_CALL): args, luego saved pc/bp/cs.
     *
     * #302 paso 1 — ref_mask: bit i = arg i es una REFERENCIA. La función BP la
     * lee como HANDLE de 8 bytes (una ref = 8 bytes en la pila BP desde el 4->8B).
     * args[i] llega como idx|TAG (32 bits, gen perdida al truncar a int32_t);
     * bpref_regen reconstruye la gen VIVA del slot → handle válido. Sin esto la
     * función recibía un handle con gen basura (idx|TAG + el sentinela como gen)
     * → self.onClick() daba "referencia a objeto eliminado (use-after-free)".
     * Los args no-ref (bit 0) siguen a 4 bytes. Los args-ref van a 8 bytes, que
     * es EXACTAMENTE lo que emite OP_CALL para un parámetro de tipo referencia. */
    for (int i = 0; i < nargs; i++) {
        if ((ref_mask >> i) & 1u) {
            bpvm_write_i64_be(mem + sp, (int64_t) bpref_regen(vm, (uint32_t) args[i]).v);
            sp += 8;
        } else {
            bpvm_write_i32_be(mem + sp, args[i]); sp += 4;
        }
    }
    bpvm_write_i32_be(mem + sp, (int32_t) BPVM_SENTINEL_NATIVE_RETURN_ADDR); sp += 4;
    bpvm_write_i32_be(mem + sp, (int32_t) bp);        sp += 4;
    bpvm_write_i32_be(mem + sp, (int32_t) caller_cs); sp += 4;

    tc->sp = sp;
    tc->bp = sp;
    tc->pc = target_abs;
    tc->cs = target_cs;

    /* V7/H5 P2b.1.c — si el hilo corre en su ejecutor (P2b.3), la función BP puede BLOQUEARSE y agotar su
     * quantum como cualquier otra: la native se suspende entera y el worker atiende a los demás hilos.
     * Antes, un bloqueo aquí era «cedió/falló (no soportado por el puente v1)» y el quantum no se acababa
     * nunca (1 << 24 operaciones). Sin ejecutor, todo sigue como antes. */
    int puede_ceder = tc->nativa != NULL && tc->nativa->estado == BPVM_NATIVA_CORRIENDO;
    /* V7/H5 P2b.2 — el código BP anidado deshace sus propias excepciones: la marca de «builtin llamado desde
     * una native» (un builtin de la GUI que llama de vuelta a BP) no vale aquí dentro. */
    int prev_bdn = tc->builtin_de_nativa;
    tc->builtin_de_nativa = 0;
    int quantum = puede_ceder ? (vm->quantum_ops > 0 ? vm->quantum_ops : 1024) : (1 << 24);
    for (;;) {
        int y = 0;
        bpvm_status_t st = bpvm_interp_run_quantum(vm, tc, quantum, &y);
        if (st == BPVM_NATIVE_RETURN) break;
        /* V7/H12 — un builtin de la GUI fuera del run 0 DENTRO de una llamada anidada (una native que llama a BP): el
         * hilo no puede viajar al run 0 con los marcos de C de la native debajo, y repetir el cuanto lo intentaría sin
         * fin. Hoy no pasa (un programa con natives va con un run); si pasa, que lo diga. */
        if (st == BPVM_OK && tc->al_run0) {
            tc->al_run0 = 0;
            tc->cs = caller_cs;
            tc->eh_stack_size = suelo;   /* #672 */
            vm->aot_helpers->throw_runtime(vm,
                "GUI: un builtin de la GUI desde una native, fuera del run 0 (con dos runs, todavia no)");
            return 0;   /* inalcanzable */
        }
        if (st == BPVM_OK && puede_ceder
            && (tc->status == BPVM_THREAD_RUNNABLE || tc->status == BPVM_THREAD_BLOCKED_SLEEP
                || tc->status == BPVM_THREAD_BLOCKED_MUTEX || tc->status == BPVM_THREAD_BLOCKED_JOIN)) {
            if (bpvm_nativa_ceder(vm, tc)) continue;   /* suspendida… y reanudada: sigue interpretando */
        }
        /* V7/H12 — EL MUNDO PARADO DE OTRO RUN cortó el cuanto anidado en su punto seguro: el puente no vuelve al
         * planificador, así que se espera aquí, sin contarse en marcha (heap.c). Antes se volvía a entrar sin fin: este
         * run giraba y el colector del otro lo esperaba para siempre —con dos runs, un clic de la GUI (su despacho
         * corre aquí) mientras otro hilo reserva bastaba—. (El sabotaje: SÓLO PRUEBAS, test-cola 19.) */
        if (st == BPVM_OK && tc->status == BPVM_THREAD_RUNNABLE && vm->smp != NULL && vm->smp->stop_the_world
            && !bpvm_la_cola.sabotaje_anidada) {
            bpvm_stw_aparcar_anidado(vm);
            continue;
        }
        if (st == BPVM_OK && tc->status == BPVM_THREAD_RUNNABLE) {
            continue;   /* quantum agotado: seguir interpretando */
        }
        /* Bloqueo, terminación o error no soportado por el puente v1. */
        tc->cs = caller_cs;
        tc->eh_stack_size = suelo;   /* #672 */
        vm->aot_helpers->throw_runtime(vm,
            "call_bp/call_method: la función BP cedió/falló (no soportado por el puente v1)");
        return 0;   /* inalcanzable */
    }

    /* V7 #672 — el suelo la atrapó: el código BP lanzó y nadie la atrapó por encima. eh_unwind la dejó en la cima
     * de la pila (8 bytes); la native recupera su estado y la relanza. Hasta que la recoja quien la atrape, su raíz
     * es el ancla del hilo: en la pila BP ya no está. */
    if (desde_nativa && tc->eh_stack_size <= suelo) {
        bpref_t exc;
        exc.v = (uint64_t) bpvm_read_i64_be(vm->memory + tc->sp - 8);
        tc->eh_stack_size = suelo;
        tc->builtin_de_nativa = prev_bdn;
        tc->sp = *cc->sp_p;
        tc->bp = *cc->bp_p;
        tc->cs = caller_cs;
        tc->status = BPVM_THREAD_RUNNING;
        tc->alloc_anchor = (int32_t) (uint32_t) exc.v;
        vm->aot_helpers->throw_ref(vm, (uint32_t) exc.v);
        return 0;   /* inalcanzable */
    }
    tc->eh_stack_size = suelo;   /* #672: el suelo fuera (la función volvió con sus `try` cerrados) */

    /* #302 paso 2 — retorno-ref: la función BP dejó 8 bytes (handle) en el top;
     * si no, 4 (i32). En ambos casos el VALOR útil son los 4 bytes bajos (rsp-4,
     * big-endian = idx|TAG para una ref = handle empaquetado que el cuerpo AOT
     * consume). Solo cambia cuánto POPeamos del stack del intérprete exterior. */
    tc->builtin_de_nativa = prev_bdn;   /* P2b.2 */
    uint32_t rsp = tc->sp;
    uint32_t retw = ret_is_ref ? 8u : 4u;
    int32_t result = bpvm_read_i32_be(vm->memory + rsp - 4);
    *cc->sp_p = rsp - retw;
    *cc->bp_p = tc->bp;             /* == bp del caller (restaurado por el RET) */
    tc->cs = caller_cs;
    tc->status = BPVM_THREAD_RUNNING;   /* restaura invariante del quantum exterior */
    return result;
}

/* P-aot-call-bp — puente native→función BP. Contrato en bpvm_internal.h, diseño
 * en docs/AOT_CROSS_MODULE.md §8. Lo invoca un thunk AOT vía
 * vm->aot_helpers->call_bp_i32. Deriva el CS del módulo dueño de target_abs y
 * delega en bridge_run_bp_frame. */
int32_t bpvm_aot_call_bp_i32(bpvm_t* vm, uint32_t target_abs,
                             const int32_t* args, int nargs,
                             uint32_t ref_mask, int ret_is_ref) {
    bpvm_aot_callctx_t* cc = bpvm_aot_callctx();
    bpvm_thread_t* tc = cc ? cc->tc : NULL;
    if (!tc || target_abs == 0) {
        vm->aot_helpers->throw_runtime(vm,
            "call_bp: contexto AOT inválido o función destino no encontrada");
        return 0;   /* inalcanzable: throw_runtime hace longjmp */
    }
    /* cs del módulo dueño de target_abs (para sus CALL/globals). Por defecto el
     * mismo módulo que el caller (native→BP intra-módulo). */
    uint32_t target_cs = tc->cs;
    {
        const bpvm_module_t* m = bpvm_module_for_code_addr(vm, target_abs);
        if (m) target_cs = m->code_start;   /* H3.c: rango de CÓDIGO [cb, cb+size) */
    }
    /* #302 paso 2 — el AOT (aot_helpers v2) ya provee ref_mask/ret_is_ref reales:
     * los args-ref se ensanchan a 8 bytes con regen y el retorno-ref popea 8. */
    return bridge_run_bp_frame(vm, tc, cc, target_cs, target_abs, args, nargs,
                               ref_mask, ret_is_ref, 1 /* #672: desde una native */);
}

/* H4 — puente BUILTIN→función BP (upcall de eventos GUI). Como bpvm_aot_call_bp_i32
 * pero el caller es un builtin, no código AOT: los registros vivos son tc->sp/tc->bp
 * (OP_CALL_BUILTIN los sincronizó). Monta un cc local sobre ellos, delega en
 * bridge_run_bp_frame y RESTAURA tc->sp al valor previo — descarta el frame y el
 * retorno (el handler onClick es void). target_abs lo resuelve el caller por nombre
 * (vm->symbols). Restricción v1: la función BP no debe ceder al scheduler. */
int32_t bpvm_call_bp_from_builtin(bpvm_t* vm, bpvm_thread_t* tc,
                                  uint32_t target_abs, const int32_t* args, int nargs,
                                  uint32_t ref_mask) {
    if (target_abs == 0) return 0;
    uint32_t target_cs = tc->cs;
    {
        const bpvm_module_t* m = bpvm_module_for_code_addr(vm, target_abs);
        if (m) target_cs = m->code_start;   /* H3.c: rango de CÓDIGO [cb, cb+size) */
    }
    /* El dispatcher de OP_CALL_BUILTIN RE-LEE tc->pc/sp/bp/cs al volver del
     * builtin; bridge_run_bp_frame deja tc->pc en el sentinela y tc->sp/bp en el
     * frame anidado. Guardamos el punto de retorno del builtin y lo restauramos
     * (igual que invokeGuiDispatch en miVM, que salva pc/bp/cs/sp). */
    uint32_t saved_pc = tc->pc, saved_cs = tc->cs;
    uint32_t base = tc->sp;
    uint32_t sp = tc->sp, bp = tc->bp;
    bpvm_aot_callctx_t cc;
    cc.tc = tc; cc.sp_p = &sp; cc.bp_p = &bp;
    int32_t r = bridge_run_bp_frame(vm, tc, &cc, target_cs, target_abs, args, nargs,
                                    ref_mask, 0 /*ret_is_ref: el handler onClick es void*/,
                                    0 /* #672: sin suelo (no hay native a la que salir) */);
    tc->sp = base;       /* descarta el frame de la llamada + el retorno (void) */
    tc->bp = bp;         /* bridge restauró bp del caller vía cc->bp_p */
    tc->pc = saved_pc;   /* CRÍTICO: el dispatcher re-lee tc->pc tras el builtin */
    tc->cs = saved_cs;
    return r;
}

/* P-aot-methods (#174, mitad-VM) — despacho VIRTUAL de un método público desde
 * native. Réplica del paseo vtable de OP_INVOKE_VIRTUAL (con fallback al padre)
 * para resolver la dirección del método según la clase REAL de `this_ref`, y
 * luego el puente con `this_ref` como arg0. El compilador provee `slot` (índice
 * de vtable); la VM hace obj→class_ptr→vtable[slot]→cs+offset. NO requiere que
 * el método esté exportado (la vtable lo lleva). Contrato en bpvm_internal.h. */
int32_t bpvm_aot_call_method_i32(bpvm_t* vm, uint32_t this_ref, int slot,
                                 const int32_t* args, int nargs,
                                 uint32_t ref_mask, int ret_is_ref) {
    bpvm_aot_callctx_t* cc = bpvm_aot_callctx();
    bpvm_thread_t* tc = cc ? cc->tc : NULL;
    if (!tc) {
        vm->aot_helpers->throw_runtime(vm, "call_method: contexto AOT inválido");
        return 0;
    }
    if (this_ref == 0) {
        bpvm_aot_throw_tipo(vm, BPVM_CLASE_NULA, "call_method: receptor null");   /* H7.5 */
        return 0;
    }
    uint8_t* mem = vm->memory;
    /* #302 paso 2 — this_ref es un HANDLE EMPAQUETADO (idx|TAG): derefiar a su
     * offset crudo antes de leer el class_ptr. En v1 se asumía offset directo. */
    uint32_t this_addr = bpref_deref(vm, bpref_regen(vm, this_ref));
    /* Paseo vtable con fallback al padre: la misma regla que OP_INVOKE_VIRTUAL. */
    uint32_t desc = (uint32_t) bpvm_read_i32_be(mem + this_addr);
    int32_t  method_off = -1;
    uint32_t target_cs  = 0;
    if (slot < 0 || bpvm_vt_resolver(vm, desc, (uint32_t) slot, &method_off, &target_cs) != 0) {
        vm->aot_helpers->throw_runtime(vm,
            "call_method: slot no resoluble en la jerarquía de clases");
        return 0;
    }
    uint32_t target_abs = bpvm_cb_for_cs(vm, tc, target_cs) + (uint32_t) method_off;   /* H3.c: vtable → cb */

    /* args con `this` como arg0. Cap defensivo (los métodos rara vez tienen >16). */
    int32_t buf[1 + 16];
    int total = nargs + 1;
    if (nargs < 0 || total > (int)(sizeof(buf) / sizeof(buf[0]))) {
        vm->aot_helpers->throw_runtime(vm, "call_method: demasiados argumentos (max 16)");
        return 0;
    }
    buf[0] = (int32_t) this_ref;   /* handle empaquetado; el frame lo regen (bit 0) */
    for (int i = 0; i < nargs; i++) buf[1 + i] = args[i];
    /* #302 paso 2 — el frame lleva [this, args...]: this SIEMPRE es ref (bit 0);
     * los args-ref del usuario van desplazados un bit (ref_mask << 1). */
    uint32_t frame_mask = (ref_mask << 1) | 1u;
    return bridge_run_bp_frame(vm, tc, cc, target_cs, target_abs, buf, total,
                               frame_mask, ret_is_ref, 1 /* #672: desde una native */);
}

/* BUG-7 — Lanza un RuntimeError BP desde un opcode del intérprete (no-native):
 * sincroniza los registros, construye el error y desenrolla por el eh_stack.
 * Devuelve 1 si fue ATRAPADO (restaura los registros locales vía punteros; el
 * caller hace `break` para seguir en el catch), 0 si NO (el caller fija
 * exit_status + goto done). Es el mismo baile que div0/mod0, factorizado para
 * los chequeos de bounds de arrays y de rango de casts narrow. */
static int interp_throw_rt(bpvm_t* vm, bpvm_thread_t* tc,
                           uint32_t* sp, uint32_t* bp, uint32_t* pc, uint32_t* cs,
                           uint8_t** mem, const char* clase, const char* msg) {
    /* #355 — LA MISMA TRAZA QUE builtin_throw, y hacia falta: el log de la Pico
     * mostro la reserva de emergencia soltandose SIN ninguna linea "throw:".
     * Solo podia significar una cosa — el throw no venia de un builtin sino de
     * AQUI (el NEWARRAY del __strconcat, por ejemplo), y yo habia instrumentado
     * un solo camino de los dos. Media hora de teorias por un hueco de traza. */
    /* V7 #659: los cinco primeros de ESTE RUN (era un `static`, de proceso), sin perder cuentas con dos runs. */
    int hablar = vm->avisos_throw_interp < 5
                 && __atomic_fetch_add(&vm->avisos_throw_interp, 1, __ATOMIC_RELAXED) < 5;
    if (hablar) bpvm_diag("[bpvm] throw (interp): \"%s\"", msg ? msg : "");

    tc->sp = *sp; tc->bp = *bp; tc->pc = *pc; tc->cs = *cs;
    bpref_t ref = bpvm_throw_error_clase(vm, tc, clase, msg);   /* V8/H7.5: con su tipo */
    if (bpref_is_null(ref)) {
        if (hablar) bpvm_diag("[bpvm] throw (interp): NO SE PUDO CONSTRUIR la excepcion "
                              "-> el programa NO se entera");
        return 0;
    }
    if (bpvm_eh_unwind(vm, tc, ref)) {
        if (hablar) bpvm_diag("[bpvm] throw (interp): ATRAPADA por un catch del programa");
        *pc = tc->pc; *sp = tc->sp; *bp = tc->bp; *cs = tc->cs;
        *mem = vm->memory;
        return 1;
    }
    if (hablar) bpvm_diag("[bpvm] throw (interp): construida pero SIN handler -> el RUN termina en error");
    return 0;
}

/* Azúcar para los call-sites: formatea el mensaje EXACTO (paridad con VM-Java),
 * lanza, y si se atrapa `break` (sigue el switch en el catch); si no, termina.
 * Es un bloque-llave (no do/while) para que `break` rompa el switch del intérprete. */
#define BPVM_RT_THROW_DE(clase, ...) \
    { char _em[128]; snprintf(_em, sizeof _em, __VA_ARGS__); \
      if (interp_throw_rt(vm, tc, &sp, &bp, &pc, &cs, &mem, (clase), _em)) break; \
      exit_status = BPVM_ERR_RUNTIME; if (yielded) *yielded = 1; goto done; }
/* V8/H7.5 — un RuntimeError; los que tienen su tipo, BPVM_RT_THROW_DE con su clase (BPVM_CLASE_*). */
#define BPVM_RT_THROW(...) BPVM_RT_THROW_DE(BPVM_CLASE_RUNTIME, __VA_ARGS__)
/* V7/H5 P2b — lo mismo con un texto YA HECHO (el de una primitiva compartida, bpvm_prims.h). No
 * BPVM_RT_THROW("%s", em): su _em[128] y el búfer del case estarían vivos a la vez, y el marco de TODO el
 * intérprete lo fija el case más gordo — +88 B en la Pico, medido con -fstack-usage (248 → 336). */
#define BPVM_RT_THROW_TEXTO_DE(clase, texto) \
    { if (interp_throw_rt(vm, tc, &sp, &bp, &pc, &cs, &mem, (clase), (texto))) break; \
      exit_status = BPVM_ERR_RUNTIME; if (yielded) *yielded = 1; goto done; }
#define BPVM_RT_THROW_TEXTO(texto) BPVM_RT_THROW_TEXTO_DE(BPVM_CLASE_RUNTIME, texto)
/* #573 — un índice fuera de rango al leer o escribir un elemento: el texto, de la primitiva que comparten el opcode
 * y el helper del AOT (bpvm_prims.h). Su búfer vive solo en su case, sin otro a la vez: no crece el marco. */
/* V8/H7.5: un IndexError; y si el array es null (su longitud es 0), un NullReferenceError, como en Java: sólo en el
 * camino del error, sin otro búfer. El espejo, indiceFuera (miVM). */
#define BPVM_RT_INDICE(arr, op, idx, len) \
    { if (bpref_is_null(arr)) BPVM_RT_THROW_TEXTO_DE(BPVM_CLASE_NULA, "referencia nula: acceso a un elemento de un array null"); \
      char _ei[80]; bpvm_prim_texto_indice(_ei, sizeof _ei, (op), (idx), (len)); BPVM_RT_THROW_TEXTO_DE(BPVM_CLASE_INDICE, _ei); }

/* GAP-4 — formateo canónico de double/float para print. Punto fijo estilo
 * Str.doubleToString (entero-based: escala por 1e6 a un int64, redondea, separa
 * parte entera/decimal, recorta ceros). Magnitudes fuera del rango seguro del
 * int64 (|x| >= 1e12 o 0 < |x| < 1e-6) → notación científica. TODO en
 * aritmética IEEE determinista (solo *,/,+ por literales exactos + cast a
 * int64) y %lld/%06lld para las piezas enteras → byte-idéntico a
 * VirtualMachine.formatBpDouble (Java). NO usa %g/%f de printf sobre el float. */
/* int64 no-negativo -> decimal en buf (sin '\0'); zero-pad a la izquierda hasta
 * min_width. Sustituye a %lld de snprintf: el newlib-nano de algunos firmwares
 * (p.ej. STM32) NO incluye el soporte de long long en printf y %lld saldria como
 * "ld" literal. Manual = portable y byte-identico en todas las plataformas. */
static int u64_dec(char* buf, unsigned long long v, int min_width) {
    char tmp[24];
    int t = 0;
    do { tmp[t++] = (char) ('0' + (int) (v % 10ULL)); v /= 10ULL; } while (v > 0ULL);
    while (t < min_width) tmp[t++] = '0';
    int n = 0;
    while (t > 0) buf[n++] = tmp[--t];
    return n;
}

int bpvm_format_double(char* out, double v) {   /* L13: lo usa builtins.c */
    if (isnan(v)) { memcpy(out, "NaN", 4); return 3; }
    if (isinf(v)) {
        if (v > 0.0) { memcpy(out, "Infinity", 9); return 8; }
        memcpy(out, "-Infinity", 10); return 9;
    }
    int neg = (v < 0.0);
    double ax = neg ? -v : v;
    if (ax == 0.0) { out[0] = '0'; out[1] = '\0'; return 1; }

    if (ax >= 1e12 || ax < 1e-6) {
        /* científico */
        int e = 0;
        double m = ax;
        while (m >= 10.0) { m = m / 10.0; e++; }
        while (m < 1.0)   { m = m * 10.0; e--; }
        long long scaled = (long long) (m * 1e6 + 0.5);
        if (scaled >= 10000000LL) { scaled = 1000000LL; e++; }
        long long ip = scaled / 1000000LL;
        long long fr = scaled % 1000000LL;
        char tmp[48];
        int n = 0;
        if (neg) tmp[n++] = '-';
        n += u64_dec(tmp + n, (unsigned long long) ip, 0);
        tmp[n++] = '.';
        n += u64_dec(tmp + n, (unsigned long long) fr, 6);
        tmp[n] = '\0';
        while (n > 0 && tmp[n - 1] == '0') n--;
        if (n > 0 && tmp[n - 1] == '.') n--;
        tmp[n] = '\0';
        return snprintf(out, 48, "%sE%d", tmp, e);
    } else {
        /* punto fijo, 6 decimales */
        long long scaled = (long long) (ax * 1e6 + 0.5);
        if (scaled == 0) neg = 0;               /* evita "-0" */
        long long ip = scaled / 1000000LL;
        long long fr = scaled % 1000000LL;
        int n = 0;
        if (neg) out[n++] = '-';
        n += u64_dec(out + n, (unsigned long long) ip, 0);
        out[n++] = '.';
        n += u64_dec(out + n, (unsigned long long) fr, 6);
        out[n] = '\0';
        while (n > 0 && out[n - 1] == '0') n--;
        if (n > 0 && out[n - 1] == '.') n--;
        out[n] = '\0';
        return n;
    }
}

/* i64 → decimal con signo en out ('\0'-terminado). Como bpvm_format_double, usa
 * u64_dec (NO %lld de snprintf: el newlib-nano del STM32 no lleva long long y
 * salía "ld"). Byte-idéntico a Long.toString en todas las plataformas. */
int bpvm_format_i64(char* out, int64_t v) {
    int n = 0;
    unsigned long long mag;
    if (v < 0) { out[n++] = '-'; mag = (unsigned long long) (-(v + 1)) + 1ULL; }
    else       { mag = (unsigned long long) v; }
    n += u64_dec(out + n, mag, 0);
    out[n] = '\0';
    return n;
}

/* V8 #734 (29-oct) — un int32 a decimal, sin snprintf: en la RP2350, el de newlib arrastra vfprintf (8,8 KB) por la
 * caché del XIP en cada llamada, y su coste dependía de dónde cayera en la flash. En 32 bits (el M33 divide por
 * hardware; u64_dec, en 64, pasaría por la división de la libgcc). La magnitud, sin signo: así cabe -2^31. */
int bpvm_format_i32(char* out, int32_t v) {
    char tmp[10];
    uint32_t mag = (v < 0) ? 0u - (uint32_t) v : (uint32_t) v;
    int t = 0, n = 0;
    do { tmp[t++] = (char) ('0' + (int) (mag % 10u)); mag /= 10u; } while (mag > 0u);
    if (v < 0) out[n++] = '-';
    while (t > 0) out[n++] = tmp[--t];
    out[n] = '\0';
    return n;
}

static void emit_float(bpvm_t* vm, bpvm_thread_t* tc, float v, int newline) {
    char buf[52];
    int n = bpvm_format_double(buf, (double) v);
    emit_pieza_o_fin(vm, tc, buf, n, newline);   /* V7/H7 #600 */
}

/* Helpers de reinterpretación int↔float (tipo punning seguro en C99 vía
 * memcpy; los compiladores lo optimizan a 0 instrucciones). */
static inline float bits_to_float(int32_t bits) {
    float f; memcpy(&f, &bits, 4); return f;
}
static inline int32_t float_to_bits(float f) {
    int32_t bits; memcpy(&bits, &f, 4); return bits;
}
/* H1.3 (V2): reinterpretación int64↔double (raw bits, sin conversión). */
static inline double bits_to_double(int64_t bits) {
    double d; memcpy(&d, &bits, 8); return d;
}
static inline int64_t double_to_bits(double d) {
    int64_t bits; memcpy(&bits, &d, 8); return bits;
}
/* GAP-4: print de un double via bpvm_format_double (punto fijo + sci,
 * byte-idéntico a la VM Java). */
static void emit_double(bpvm_t* vm, bpvm_thread_t* tc, double v, int newline) {
    char buf[52];
    int n = bpvm_format_double(buf, v);
    emit_pieza_o_fin(vm, tc, buf, n, newline);   /* V7/H7 #600 */
}

/* V4 / H-006: liberación determinista de un ref owned EN CASCADA — espejo de
 * freeOwnedObjectLocked de miVM. Recorre el owner-bitmap del descriptor de clase
 * y libera en cascada los sub-campos owner; para arrays de refs owned libera cada
 * slot. Al final libera el bloque contenedor sea cual sea su tipo (objeto, array
 * de refs, array de primitivos o string). Cada bloque queda CONSISTENTE
 * (size@+4 + free-list) vía bpvm_heap_free_block. NOP en null / fuera del heap /
 * ya-libre (FREE_BIT), lo que hace la cascada segura ante alias.
 *
 * #656 (7-oct): era RECURSIVA —una cadena de N owners bajaba N niveles de pila de C y, en placa, desbordaba la tarea—;
 * ahora la hace bpvm_heap_soltar_owned (heap.c), sin recursión. Las razones de cada paso (el handle que muere bajo el
 * cerrojo, el hueco que con dos runs espera al GC), allí, con el código. */
static void bpvm_free_owned(bpvm_t* vm, bpref_t r) {
    bpvm_heap_soltar_owned(vm, r);
}

/* V9 #781 — ¿puede ir esta instruccion tras WIDE? Las que llevan el desplazamiento de un DATO del modulo (las 19 de la
 * marca «doff» de OPCODES.md; espejo de OpCode.llevaDato). Las variantes S8 no: ya llegan con su byte. */
static int op_lleva_dato(uint8_t op) {
    switch (op) {
    case OP_GET_GLOBAL: case OP_SET_GLOBAL: case OP_LEA_GLOBAL:
    case OP_GET_GLOBAL_I8: case OP_GET_GLOBAL_U8: case OP_GET_GLOBAL_I16: case OP_GET_GLOBAL_U16:
    case OP_SET_GLOBAL_I8: case OP_SET_GLOBAL_I16: case OP_GET_GLOBAL_L: case OP_SET_GLOBAL_L:
    case OP_NEW_OBJECT: case OP_INSTANCEOF: case OP_TRY_BEGIN:
    case OP_CHECKCAST: case OP_CHECKCAST_EXT: case OP_CHECKCAST_REF: case OP_CHECKCAST_IFAZ_REF:
    case OP_LEA_STR:
        return 1;
    default:
        return 0;
    }
}

/* V9 #781 — el desplazamiento de un DATO del modulo, y el pc, detras: en 16 bits (bpvm_read_csoff_be, hasta 64 KB por
 * debajo del CS) o, tras WIDE, en 32 con signo. `ancho` y `pc`, los del bucle de bpvm_interp_run_quantum. Sin WIDE, una
 * comparacion que nunca se cumple: en el camino de siempre no se nota. */
#define LEE_DOFF() (ancho ? (pc += 4u, bpvm_read_i32_be(mem + pc - 4u)) \
                          : (pc += 2u, bpvm_read_csoff_be(mem + pc - 2u)))

/* Ejecuta el thread `tc` durante hasta `max_ops` opcodes o hasta que
 * el thread ceda (yield, sleep, mutex_lock contended, join, HALT,
 * THREAD_EXIT). Setea *yielded a 1 si cedió, 0 si quedó RUNNABLE
 * (consumió el quantum y volverá a correr). El scheduler le da
 * el siguiente quantum. */
bpvm_status_t bpvm_interp_run_quantum(bpvm_t* vm, bpvm_thread_t* tc,
                                       int max_ops, int* yielded) {
    if (yielded) *yielded = 0;
    uint8_t* mem = vm->memory;

    /* Registros locales del intérprete — más rápidos que tocar tc.* */
    uint32_t pc = tc->pc;
    uint32_t sp = tc->sp;
    uint32_t bp = tc->bp;
    uint32_t cs = tc->cs;

    tc->status = BPVM_THREAD_RUNNING;
    bpvm_status_t exit_status = BPVM_OK;
    int ops = 0;
    const uint32_t pila_lim = tc->stack_top - BPVM_PILA_PASO;   /* V8 #740 (la b): el tope, antes de cada instrucción */

    /* V7/H5 P2b.1.c — un hilo suspendido DENTRO de una native no se interpreta: se REANUDA su native (y con
     * ella lo que haya en su ejecutor: el intérprete anidado del puente, otras natives; P2b.3). Si vuelve a
     * suspenderse, se acaba el quantum sin tocar tc; si termina, el intérprete de fuera sigue tras su CALL. */
    if (bpvm_nativa_suspendida(tc)) {
        int r = bpvm_nativa_reanudar(vm, tc, &pc, &cs, &sp, &bp);
        if (r == BPVM_NATIVA_SUSPENDIDA_R) {
            if (yielded) *yielded = 1;
            return BPVM_OK;
        }
        if (r != 0) {   /* lanzó: eh_unwind dejó tc en el handler (r == 1) o el hilo muerto (r == 2) */
            pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
            if (r == 2) {
                exit_status = BPVM_ERR_RUNTIME;
                if (yielded) *yielded = 1;
                goto done;
            }
        }
    }

    for (;;) {
        if (ops >= max_ops) {
            /* Quantum agotado — el scheduler decide. Quedamos RUNNABLE. */
            tc->status = BPVM_THREAD_RUNNABLE;
            break;
        }
        /* H2 — Safepoint para STW GC. Si otro worker pidió GC, salimos
         * del quantum aquí. El worker_loop verá stop_the_world y se
         * parqueará en cond_wait hasta que GC termine. Coste hot-path:
         * un null-check + un volatile read si SMP, NADA si single-worker
         * (vm->smp es NULL en legacy). */
        if (vm->smp && vm->smp->stop_the_world) {
            tc->status = BPVM_THREAD_RUNNABLE;
            break;
        }
        ops++;
        if (pc >= vm->memory_size
            && (pc < vm->xip_lo || pc >= vm->xip_hi)) {   /* H3.c: pc XIP válido */
            exit_status = BPVM_ERR_BAD_PC; break;
        }

        /* #353 — ESTE SE QUEDA EN stderr A PROPOSITO, y es el unico del
         * interprete que lo hace. Sale UNA VEZ POR OPCODE: mandarlo al canal de
         * diagnostico significaria, en la placa, un borrado+programacion de
         * flash por instruccion ejecutada. Ademas es una herramienta de host
         * (se enciende con --trace, que en el firmware no existe). El resto de
         * avisos del interprete SI van por bpvm_diag: aquellos son raros y
         * cuentan por que se muere algo. */
        if (vm->tracing) {
            fprintf(stderr, "[trace] pc=%" PRIu32 " sp=%" PRIu32 " bp=%" PRIu32 " cs=%" PRIu32 " op=0x%02X\n",
                    pc, sp, bp, cs, mem[pc]);
        }

        /* #139 — Debug hook (cambio de línea). Coste cuando NO está
         * instalado: un único null-check por opcode. Cuando lo está:
         * un callback pc_to_line + comparación contra last_debug_line.
         * El hook puede bloquear el thread; al volver NO mutamos
         * pc/sp/bp/cs (edit-and-continue queda para v2). */
        if (vm->debug_hook != NULL) {
            int dbg_line = -1;
            const char* dbg_src = NULL;
            if (vm->debug_pc_to_line != NULL) {
                dbg_line = vm->debug_pc_to_line(pc, &dbg_src, vm->debug_user);
            } else {
                /* Modo "todo es una línea": cada opcode dispara. */
                dbg_line = (int) pc;
            }
            if (dbg_line > 0 && dbg_line != tc->last_debug_line) {
                tc->last_debug_line = dbg_line;
                /* Sincronizar registros antes del hook para que el
                 * back-end pueda inspeccionar tc.pc/sp/bp/cs. */
                tc->pc = pc; tc->sp = sp; tc->bp = bp; tc->cs = cs;
                vm->debug_hook(vm, tc, pc, dbg_line, dbg_src, vm->debug_user);
            }
        }

        /* H6.b — Pausa del debugger POR PC (breakpoint / pausa pedida /
         * single-step). Regla de oro: el core sólo compara pc; el host
         * traduce línea→pc. Coste cuando NO hay pause_cb: un null-check.
         * Cuando lo hay pero no hay step/pausa/breakpoints: dos lecturas.
         * El pause_cb BLOQUEA (lo provee el embedder) y devuelve la acción;
         * `break` rompe el for(;;) → cae en `done:` (status TERMINATED). */
        if (vm->pause_cb != NULL) {
            int hit = tc->dbg_step || vm->pause_requested;
            if (!hit && vm->bp_active > 0) {
                for (int i = 0; i < BPVM_MAX_BREAKPOINTS; i++)
                    if (vm->breakpoints[i].id != 0 && vm->breakpoints[i].pc == pc) { hit = 1; break; }
            }
            if (hit) {
                vm->pause_requested = 0;
                tc->dbg_step = 0;
                tc->pc = pc; tc->sp = sp; tc->bp = bp; tc->cs = cs;   /* sync para inspección */
                bpvm_dbg_action_t act = vm->pause_cb(vm, tc, pc, vm->pause_user);
                /* #634 (3-oct): con un KILL pedido, KILLED —si se pidió parar, se paró (#462)—; si no, el STOP del
                 * depurador. */
                if (act == BPVM_DBG_STOP) { exit_status = bpvm_kill_pedido(vm) ? BPVM_KILLED : BPVM_DBG_STOPPED; break; }
                if (act == BPVM_DBG_STEP) tc->dbg_step = 1;
            }
        }

        /* V8 #740 (29-oct, la b) — EL TOPE, ANTES DE CADA INSTRUCCIÓN (Eduardo: «b) si una excepción»; «b) OK»). El
         * muro del ENTER (#605) deja a cada función su zona roja, 256 B, para lo que apile hasta la llamada siguiente, y
         * en el corpus ninguna pasa de 84 (medido); pero nada impedía que una pasara —una expresión muy anidada, una
         * llamada con muchos argumentos—, y entonces escribía más allá del tope: en el bloque del heap de al lado, desde
         * que las pilas de los hilos salen de él. Ahora, si lo que puede escribir la instrucción no cabe, la misma
         * excepción que el muro, antes de escribir nada. Una comparación por instrucción: en el PC no se nota (medido,
         * con una copia compilada igual). La misma cuenta, en el mismo punto, que miVM. */
        if (sp > pila_lim) {
            char em[64];
            snprintf(em, sizeof em, "desbordamiento de pila (el hilo tiene %u B)",
                     (unsigned) (tc->stack_top - tc->stack_base));
            if (interp_throw_rt(vm, tc, &sp, &bp, &pc, &cs, &mem, BPVM_CLASE_RUNTIME, em)) continue;   /* atrapada: sigue en su catch; la pila, RuntimeError */
            exit_status = BPVM_ERR_RUNTIME;
            if (yielded) *yielded = 1;
            goto done;
        }

        uint8_t op = mem[pc++];
        int ancho = 0;   /* V9 #781: tras WIDE (abajo), los doff de la instruccion, en 32 bits (LEE_DOFF) */
    redespacha:
        switch (op) {

        case OP_WIDE: {
            /* V9 #781 — el prefijo: la instruccion que sigue lleva sus desplazamientos de dato en 32 bits. Se vuelve a
             * despachar sin pasar por lo de arriba (el depurador, el tope de la pila): el par es UNA instruccion. Solo
             * delante de una que lleve un dato; lo demas es un .mod roto, como un opcode desconocido. */
            op = mem[pc++];
            if (!op_lleva_dato(op)) {
                bpvm_diag_urgente("[bpvm-c] WIDE delante de un opcode sin dato: 0x%02X en PC %" PRIu32, op, pc - 2u);
                exit_status = BPVM_ERR_BAD_OPCODE;
                goto done;
            }
            ancho = 1;
            goto redespacha;
        }

        case OP_HALT:
            /* HALT: termina el thread y la VM si es el main. */
            /* V8 H9 (#786) — el HALT de un __startup al que LLAMARON (Overlay.tryExe): vuelve como un RET, con el valor
             * del builtin. El de un programa que arrancó tiene el bp en el fondo de la pila. */
            if (tc->id == 0 && bp != tc->stack_base) {
                pc = bpvm_read_u32_be(mem + bp - 12);
                cs = bpvm_read_u32_be(mem + bp - 4);
                sp = bp - 12;
                bp = bpvm_read_u32_be(mem + bp - 8);
                bpvm_write_i32_be(mem + sp, 0); sp += 4;   /* void → dummy */
                if (vm->overlay != NULL) vm->overlay->bp = 0u;
                break;
            }
            if (tc->id != 0) {
                bpvm_diag_urgente("[bpvm-c] HALT en thread no-main (tid=%" PRId32 ")", tc->id);
                exit_status = BPVM_ERR_RUNTIME;
            } else {
                exit_status = BPVM_OK;
            }
            tc->status = BPVM_THREAD_TERMINATED;
            if (yielded) *yielded = 1;
            goto done;

        case OP_THREAD_EXIT:
            /* THREAD_EXIT: termina sólo este thread. */
            tc->status = BPVM_THREAD_TERMINATED;
            if (yielded) *yielded = 1;
            goto done;

        case OP_EVENT_RETURN: {
            /* H5.c — sentinela de vuelta de un handler de EVENTO. El scheduler
             * inyectó el frame con saved_pc = esta celda; al hacer RET el
             * handler, el RET ya restauró bp y cs (le pasamos los buenos) y
             * dejó en la pila su valor de retorno. Aquí tiramos ese valor y
             * las 4 bytes del PC de reanudación que la inyección guardó DEBAJO
             * de los argumentos, y seguimos donde estábamos. El código
             * interrumpido no se entera de nada. */
            sp -= 8;
            pc = (uint32_t) bpvm_read_i32_be(mem + sp);
            if (tc->ev_depth > 0) tc->ev_depth--;
            break;
        }

        case OP_NATIVE_RETURN:
            /* P-aot-call-bp — sentinela del puente native→BP. Se alcanza
             * cuando la función BP llamada por bpvm_aot_call_bp_* hace RET:
             * su saved_pc falso = BPVM_SENTINEL_NATIVE_RETURN_ADDR, así que
             * pc cae aquí con el valor de retorno ya empujado en el top.
             * NO terminamos el thread: salimos del quantum con un status
             * dedicado para que el helper rompa su bucle anidado y lea el
             * resultado. El thread queda RUNNABLE (sigue vivo). */
            tc->status = BPVM_THREAD_RUNNABLE;
            tc->pc = pc; tc->sp = sp; tc->bp = bp; tc->cs = cs;
            exit_status = BPVM_NATIVE_RETURN;
            if (yielded) *yielded = 1;
            goto done;

        /* ---- Push de inmediatos ---- */
        case OP_PUSH: {
            int32_t v = bpvm_read_i32_be(mem + pc); pc += 4;
            bpvm_write_i32_be(mem + sp, v); sp += 4;
            break;
        }
        case OP_PUSH_0:    bpvm_write_i32_be(mem + sp, 0);   sp += 4; break;
        case OP_PUSH_1:    bpvm_write_i32_be(mem + sp, 1);   sp += 4; break;
        case OP_PUSH_2:    bpvm_write_i32_be(mem + sp, 2);   sp += 4; break;
        case OP_PUSH_3:    bpvm_write_i32_be(mem + sp, 3);   sp += 4; break;
        case OP_PUSH_4:    bpvm_write_i32_be(mem + sp, 4);   sp += 4; break;
        case OP_PUSH_NEG1: bpvm_write_i32_be(mem + sp, -1);  sp += 4; break;

        /* ---- Aritmética entera ---- */
        case OP_ADD: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a + b); sp += 4; break; }
        case OP_SUB: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a - b); sp += 4; break; }
        case OP_MUL: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a * b); sp += 4; break; }
        case OP_DIV: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       if (b == 0) {
                           tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
                           bpref_t ref = bpvm_throw_error_clase(vm, tc, BPVM_CLASE_ARITMETICA, "División por cero");
                           if (!bpref_is_null(ref) && bpvm_eh_unwind(vm, tc, ref)) {
                               pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
                               mem = vm->memory;
                               break;
                           }
                           exit_status = BPVM_ERR_RUNTIME;
                           if (yielded) *yielded = 1;
                           goto done;
                       }
                       /* #791 — el mínimo entre -1 da la vuelta, como en la VM-Java. En C no está definido, y
                        * el idiv de x86 lo convierte en una excepción que mata el proceso. */
                       bpvm_write_i32_be(mem+sp, b == -1 ? (int32_t) (0u - (uint32_t) a) : a / b); sp += 4; break; }
        case OP_MOD: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       if (b == 0) {
                           tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
                           bpref_t ref = bpvm_throw_error_clase(vm, tc, BPVM_CLASE_ARITMETICA, "Módulo por cero");
                           if (!bpref_is_null(ref) && bpvm_eh_unwind(vm, tc, ref)) {
                               pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
                               mem = vm->memory;
                               break;
                           }
                           exit_status = BPVM_ERR_RUNTIME;
                           if (yielded) *yielded = 1;
                           goto done;
                       }
                       bpvm_write_i32_be(mem+sp, b == -1 ? 0 : a % b); sp += 4; break; }   /* #791 */
        case OP_NEG: { sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, -a); sp += 4; break; }

        /* ---- Comparaciones ---- */
        case OP_EQ:  { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a == b ? 1 : 0); sp += 4; break; }
        case OP_NEQ: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a != b ? 1 : 0); sp += 4; break; }
        case OP_LT:  { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a <  b ? 1 : 0); sp += 4; break; }
        case OP_LE:  { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a <= b ? 1 : 0); sp += 4; break; }
        case OP_GT:  { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a >  b ? 1 : 0); sp += 4; break; }
        case OP_GE:  { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a >= b ? 1 : 0); sp += 4; break; }

        /* ---- Lógico booleano (no bitwise) ---- */
        case OP_AND: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, (a && b) ? 1 : 0); sp += 4; break; }
        case OP_OR:  { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                       sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, (a || b) ? 1 : 0); sp += 4; break; }
        case OP_NOT: { sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, !a ? 1 : 0); sp += 4; break; }

        /* ---- Bitwise ---- */
        case OP_BAND: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                        sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                        bpvm_write_i32_be(mem+sp, a & b); sp += 4; break; }
        case OP_BOR:  { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                        sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                        bpvm_write_i32_be(mem+sp, a | b); sp += 4; break; }
        case OP_BXOR: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                        sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                        bpvm_write_i32_be(mem+sp, a ^ b); sp += 4; break; }
        case OP_BNOT: { sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                        bpvm_write_i32_be(mem+sp, ~a); sp += 4; break; }
        case OP_SHL:   { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                         sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                         bpvm_write_i32_be(mem+sp, a << (b & 31)); sp += 4; break; }
        case OP_SHR_S: { sp -= 4; int32_t b = bpvm_read_i32_be(mem+sp);
                         sp -= 4; int32_t a = bpvm_read_i32_be(mem+sp);
                         bpvm_write_i32_be(mem+sp, a >> (b & 31)); sp += 4; break; }
        case OP_SHR_U: { sp -= 4; uint32_t b = bpvm_read_u32_be(mem+sp);
                         sp -= 4; uint32_t a = bpvm_read_u32_be(mem+sp);
                         bpvm_write_u32_be(mem+sp, a >> (b & 31)); sp += 4; break; }

        /* ---- Locales y globales ---- */
        case OP_GET_LOCAL: {
            int16_t soff = bpvm_read_i16_be(mem + pc); pc += 2;
            int32_t v = bpvm_read_i32_be(mem + (uint32_t)((int32_t)bp + soff));
            bpvm_write_i32_be(mem + sp, v); sp += 4; break;
        }
        case OP_SET_LOCAL: {
            int16_t soff = bpvm_read_i16_be(mem + pc); pc += 2;
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            bpvm_write_i32_be(mem + (uint32_t)((int32_t)bp + soff), v);
            break;
        }
        case OP_GET_LOCAL_S8: {
            int8_t soff = (int8_t) mem[pc++];
            int32_t v = bpvm_read_i32_be(mem + (uint32_t)((int32_t)bp + soff));
            bpvm_write_i32_be(mem + sp, v); sp += 4; break;
        }
        case OP_SET_LOCAL_S8: {
            int8_t soff = (int8_t) mem[pc++];
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            bpvm_write_i32_be(mem + (uint32_t)((int32_t)bp + soff), v);
            break;
        }
        case OP_LEA_LOCAL: {   /* H1.2a: dirección de local (array inline) = ref 8 bytes */
            int16_t soff = bpvm_read_i16_be(mem + pc); pc += 2;
            bpvm_write_i64_be(mem + sp, (int64_t)(uint32_t)((int32_t)bp + soff));
            sp += 8; break;
        }
        case OP_LEA_LOCAL_S8: {
            int8_t soff = (int8_t) mem[pc++];
            bpvm_write_i64_be(mem + sp, (int64_t)(uint32_t)((int32_t)bp + soff));
            sp += 8; break;
        }
        case OP_GET_GLOBAL: {
            int32_t soff = LEE_DOFF();
            int32_t v = bpvm_read_i32_be(mem + (uint32_t)((int32_t)cs + soff));
            bpvm_write_i32_be(mem + sp, v); sp += 4; break;
        }
        case OP_SET_GLOBAL: {
            int32_t soff = LEE_DOFF();
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            bpvm_write_i32_be(mem + (uint32_t)((int32_t)cs + soff), v);
            break;
        }
        case OP_GET_GLOBAL_S8: {
            int8_t soff = (int8_t) mem[pc++];
            int32_t v = bpvm_read_i32_be(mem + (uint32_t)((int32_t)cs + soff));
            bpvm_write_i32_be(mem + sp, v); sp += 4; break;
        }
        case OP_SET_GLOBAL_S8: {
            int8_t soff = (int8_t) mem[pc++];
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            bpvm_write_i32_be(mem + (uint32_t)((int32_t)cs + soff), v);
            break;
        }
        /* #441 — GLOBALES ESTRECHAS (byte/short). Estaban DECLARADAS en
         * `bpvm_opcodes.h` y sin `case` aquí, mientras `VirtualMachine.java` sí las
         * implementaba: una violación del invariante sagrado, viva en el formato y
         * muerta en una de las dos VMs. No mordía porque ningún sample tiene una
         * global `byte` o `short` y el compilador de hoy tampoco las emite — o sea
         * que el arnés no podía verlo, y por eso el test hay que escribirlo aparte.
         *
         * Calcadas de la VM-Java (líneas 2939-2976): el offset es i16 big-endian, la
         * carga extiende signo (I*) o rellena con ceros (U*), y el almacenamiento
         * trunca a los bytes bajos. Big-endian también dentro del dato, como todo
         * aquí. */
        case OP_GET_GLOBAL_I8: {
            int32_t soff = LEE_DOFF();
            int8_t v = (int8_t) mem[(uint32_t)((int32_t)cs + soff)];
            bpvm_write_i32_be(mem + sp, (int32_t) v); sp += 4; break;
        }
        case OP_GET_GLOBAL_U8: {
            int32_t soff = LEE_DOFF();
            uint8_t v = mem[(uint32_t)((int32_t)cs + soff)];
            bpvm_write_i32_be(mem + sp, (int32_t) v); sp += 4; break;
        }
        case OP_GET_GLOBAL_I16: {
            int32_t soff = LEE_DOFF();
            uint32_t addr = (uint32_t)((int32_t)cs + soff);
            int32_t raw = ((int32_t) mem[addr] << 8) | (int32_t) mem[addr + 1];
            bpvm_write_i32_be(mem + sp, (int32_t)(int16_t) raw); sp += 4; break;
        }
        case OP_GET_GLOBAL_U16: {
            int32_t soff = LEE_DOFF();
            uint32_t addr = (uint32_t)((int32_t)cs + soff);
            int32_t raw = ((int32_t) mem[addr] << 8) | (int32_t) mem[addr + 1];
            bpvm_write_i32_be(mem + sp, raw); sp += 4; break;
        }
        case OP_SET_GLOBAL_I8: {
            int32_t soff = LEE_DOFF();
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            mem[(uint32_t)((int32_t)cs + soff)] = (uint8_t)(v & 0xFF);
            break;
        }
        case OP_SET_GLOBAL_I16: {
            int32_t soff = LEE_DOFF();
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            uint32_t addr = (uint32_t)((int32_t)cs + soff);
            mem[addr]     = (uint8_t)((v >> 8) & 0xFF);
            mem[addr + 1] = (uint8_t)( v       & 0xFF);
            break;
        }
        case OP_LEA_STR:        /* V8 H9.1 (#786): un literal de cadena; fuera de un overlay, lo mismo que LEA_GLOBAL */
        case OP_LEA_STR_S8: {
            int32_t soff;
            if (op == OP_LEA_STR) { soff = LEE_DOFF(); }
            else                  { soff = (int8_t) mem[pc++]; }
            if (cs >= vm->overlay_cs && bpvm_sabotaje_overlay != 1) {   /* en un módulo de un overlay, un string del heap: sobrevive a la descarga */
                tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;   /* SAFEPOINT GC */
                if (!bpvm_literal_al_heap(vm, tc, (uint32_t)((int32_t)cs + soff))) BPVM_RT_THROW("No space in heap");
                sp = tc->sp;
                break;
            }
            bpvm_write_i64_be(mem + sp, (int64_t)(uint32_t)((int32_t)cs + soff));
            sp += 8; break;
        }
        case OP_LEA_GLOBAL: {   /* H1.2a: dirección de global (string-const/array fijo) = ref 8 bytes */
            int32_t soff = LEE_DOFF();
            bpvm_write_i64_be(mem + sp, (int64_t)(uint32_t)((int32_t)cs + soff));
            sp += 8; break;
        }
        case OP_LEA_GLOBAL_S8: {
            int8_t soff = (int8_t) mem[pc++];
            bpvm_write_i64_be(mem + sp, (int64_t)(uint32_t)((int32_t)cs + soff));
            sp += 8; break;
        }

        /* ---- Control flow ----
         *
         * Convención CRÍTICA (que difiere del estilo JVM): los offsets de
         * los jumps son RELATIVOS AL INSTRUCTION ADDRESS (= pc del byte
         * opcode), no al pc post-operando. La VM Java los implementa así
         * desde el principio y los .mod ya emitidos asumen esta
         * convención. Ver VirtualMachine.java case 0x0D para referencia.
         */
        case OP_JUMP: {
            uint32_t instr_addr = pc - 1;
            int32_t rel = bpvm_read_i32_be(mem + pc);  /* pc NO avanza */
            pc = (uint32_t)((int32_t) instr_addr + rel);
            break;
        }
        case OP_JUMP_IF_FALSE: {
            uint32_t instr_addr = pc - 1;
            int32_t rel = bpvm_read_i32_be(mem + pc); pc += 4;
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            if (v == 0) pc = (uint32_t)((int32_t) instr_addr + rel);
            break;
        }
        case OP_JUMP8: {
            uint32_t instr_addr = pc - 1;
            int8_t rel = (int8_t) mem[pc];   /* pc NO avanza */
            pc = (uint32_t)((int32_t) instr_addr + rel);
            break;
        }
        case OP_JUMP_IF_FALSE8: {
            uint32_t instr_addr = pc - 1;
            int8_t rel = (int8_t) mem[pc++];
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            if (v == 0) pc = (uint32_t)((int32_t) instr_addr + rel);
            break;
        }
        case OP_JUMP16: {
            uint32_t instr_addr = pc - 1;
            int16_t rel = bpvm_read_i16_be(mem + pc);  /* pc NO avanza */
            pc = (uint32_t)((int32_t) instr_addr + rel);
            break;
        }
        case OP_JUMP_IF_FALSE16: {
            uint32_t instr_addr = pc - 1;
            int16_t rel = bpvm_read_i16_be(mem + pc); pc += 2;
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            if (v == 0) pc = (uint32_t)((int32_t) instr_addr + rel);
            break;
        }

        /* ---- Calls + frame setup ---- */
        case OP_CALL: {
            int32_t target_rel = bpvm_read_i32_be(mem + pc); pc += 4;
            /* H3.c — el offset del CALL local es CS-relativo en el .mod; la
             * DIRECCIÓN real sale de la base de CÓDIGO del módulo (cb): RAM →
             * cb==cs (idéntico a siempre, caché 1-entrada); XIP → flash.
             * Transitoria hasta CALL_REL (#307). */
            uint32_t target_abs = bpvm_cb_for_cs(vm, tc, cs) + (uint32_t) target_rel;
            /* H3 #160 — AOT hijack. Si el target tiene un thunk
             * registrado, divertir SIN crear frame BP. */
            uint32_t aot_flags;   /* V7/H5 P2b.3: ¿directa o a un ejecutor? */
            bpvm_aot_thunk_t aot = bpvm_aot_lookup_flags(target_abs, &aot_flags);
            if (aot) {
                /* #186 — boundary de fault. Si el native lanza, el wrapper
                 * propaga al try/catch BP que envuelva la llamada. */
                tc->cs = cs;
                int r = bpvm_nativa_llamar(vm, tc, aot, aot_flags, &sp, &bp, pc, cs);   /* P2b.3: ejecutor o directa */
                if (r == BPVM_NATIVA_SUSPENDIDA_R) {
                    /* P2b.1.c — el hilo se queda DENTRO de la native, suspendido: su estado (el del
                     * intérprete anidado, si lo hay) ya está en tc. No se pasa por `done`, que lo pisaría
                     * con los registros de aquí; al reanudarse, sigue en pc (tras este CALL). */
                    if (yielded) *yielded = 1;
                    return BPVM_OK;
                }
                if (r != 0) {
                    /* Fault: recargamos regs desde tc (eh_unwind los fijó
                     * al handler en r==1; en r==2 el thread está muerto). */
                    pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
                    if (r == 2) {
                        exit_status = BPVM_ERR_RUNTIME;
                        if (yielded) *yielded = 1;
                        goto done;
                    }
                }
                break;
            }
            /* BP estándar: push saved pc/bp/cs, fija bp = sp, salta */
            bpvm_write_i32_be(mem + sp, (int32_t) pc); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) bp); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) cs); sp += 4;
            bp = sp;
            pc = target_abs;
            break;
        }
        case OP_RET: {
            uint8_t params_count = mem[pc++];
            /* Convención: el return value lo dejó el callee POPEABLE en el
             * top del stack del callee (no en [bp + 0] como sugería un
             * comentario obsoleto). Mi RET hace POP, restaura cs/bp/pc,
             * ajusta sp al pre-args del caller y push del ret_val. Mismo
             * comportamiento que VirtualMachine.java case 0x08. */
            sp -= 4; int32_t ret_val = bpvm_read_i32_be(mem + sp);
            int32_t saved_pc = bpvm_read_i32_be(mem + bp - 12);
            int32_t saved_bp = bpvm_read_i32_be(mem + bp - 8);
            int32_t saved_cs = bpvm_read_i32_be(mem + bp - 4);
            uint32_t target_caller_sp = bp - 12 - (uint32_t) params_count * 4;
            pc = (uint32_t) saved_pc;
            bp = (uint32_t) saved_bp;
            cs = (uint32_t) saved_cs;
            sp = target_caller_sp;
            bpvm_write_i32_be(mem + sp, ret_val);
            sp += 4;
            break;
        }
        case OP_LRET: {  /* H1.2 (V2): RET con return value de 8 bytes (long). */
            uint8_t params_count = mem[pc++];   /* slot-count de params */
            sp -= 8; int64_t ret_val = bpvm_read_i64_be(mem + sp);
            int32_t saved_pc = bpvm_read_i32_be(mem + bp - 12);
            int32_t saved_bp = bpvm_read_i32_be(mem + bp - 8);
            int32_t saved_cs = bpvm_read_i32_be(mem + bp - 4);
            uint32_t target_caller_sp = bp - 12 - (uint32_t) params_count * 4;
            pc = (uint32_t) saved_pc;
            bp = (uint32_t) saved_bp;
            cs = (uint32_t) saved_cs;
            sp = target_caller_sp;
            bpvm_write_i64_be(mem + sp, ret_val);
            sp += 8;
            break;
        }
        case OP_ENTER: {
            uint16_t bytes = bpvm_read_u16_be(mem + pc); pc += 2;
            /* V7/H7 #605 (29-sep) — EL MURO DE LA PILA (Eduardo: «excepción stack overflow, sí»). Toda función empieza
             * por aquí (el prólogo de ModWriter, también con cero locales), así que una comparación por llamada basta: si
             * con sus locales y la zona roja no cabe en el tope de SU hilo, RuntimeError atrapable. Antes nadie lo
             * miraba: un hilo que recursaba pisaba en silencio la pila del vecino, y el main se comía la región entera.
             * La misma cuenta que miVM: la excepción sale en la misma instrucción en las dos. */
            if (sp + bytes + BPVM_PILA_ZONA_ROJA > tc->stack_top)
                BPVM_RT_THROW("desbordamiento de pila (el hilo tiene %u B)", (unsigned) (tc->stack_top - tc->stack_base));
            /* V8 #799 (13-nov; Eduardo: «OK») — LAS LOCALES, A CERO. Las reservaba con lo que hubiera: hasta escribirlas,
             * un hueco guardaba lo que dejó la llamada anterior, y si era una referencia de verdad (con su marca y su
             * generación), el GC la tomaba por viva y el objeto no se destruía en ese gc(). Medido: un File muerto en
             * sinCerrar() se retenía si la función que llamaba a gc() tenía un parámetro entero (su hueco de trabajo
             * caía sobre la vieja `f`), y no sin él. Ahora una local empieza a cero (null). miVM, lo mismo (ENTER). */
            memset(mem + sp, 0, bytes);   /* medido: fib(27), de 31 a 33,6 ms (un bucle de palabras, lo mismo) */
            sp += bytes;
            if (sp > tc->pila_max) tc->pila_max = sp;   /* la marca: cuánta pila llegó a usar (sin los operandos) */
            break;
        }

        /* ---- Output ---- */
        case OP_PRINT: {
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            emit_int(vm, tc, v, /*newline=*/1);
            break;
        }
        case OP_PRINT_NONL: {
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            emit_int(vm, tc, v, /*newline=*/0);
            break;
        }
        case OP_PRINT_NL:
            bpvm_linea_fin(vm, tc, NULL, 0);   /* V7/H7 #600: la línea del `print`, entera, con su salto */
            break;
        case OP_PRINT_CHAR: {
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            char c = (char)(v & 0xFF);
            bpvm_linea_pieza(vm, tc, &c, 1);   /* V7/H7 #600 */
            break;
        }

        /* ---- Float ops (0x28..0x37, 0x57) — paridad con VM Java. ---- */
        case OP_FPUSH: {
            int32_t bits = bpvm_read_i32_be(mem + pc); pc += 4;
            bpvm_write_i32_be(mem + sp, bits); sp += 4;
            break;
        }
        case OP_FADD: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, float_to_bits(a + b)); sp += 4;
            break;
        }
        case OP_FSUB: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, float_to_bits(a - b)); sp += 4;
            break;
        }
        case OP_FMUL: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, float_to_bits(a * b)); sp += 4;
            break;
        }
        case OP_FDIV: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, float_to_bits(a / b)); sp += 4;
            break;
        }
        case OP_FMOD: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, float_to_bits(fmodf(a, b))); sp += 4;
            break;
        }
        case OP_FNEG: {
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, float_to_bits(-a)); sp += 4;
            break;
        }
        case OP_FEQ: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, a == b ? 1 : 0); sp += 4;
            break;
        }
        case OP_FNEQ: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, a != b ? 1 : 0); sp += 4;
            break;
        }
        case OP_FLT: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, a <  b ? 1 : 0); sp += 4;
            break;
        }
        case OP_FLE: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, a <= b ? 1 : 0); sp += 4;
            break;
        }
        case OP_FGT: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, a >  b ? 1 : 0); sp += 4;
            break;
        }
        case OP_FGE: {
            sp -= 4; float b = bits_to_float(bpvm_read_i32_be(mem + sp));
            sp -= 4; float a = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, a >= b ? 1 : 0); sp += 4;
            break;
        }
        case OP_FPRINT: {
            sp -= 4; float v = bits_to_float(bpvm_read_i32_be(mem + sp));
            emit_float(vm, tc, v, /*newline=*/1);
            break;
        }
        case OP_FPRINT_NONL: {
            sp -= 4; float v = bits_to_float(bpvm_read_i32_be(mem + sp));
            emit_float(vm, tc, v, /*newline=*/0);
            break;
        }
        case OP_I2F: {
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            bpvm_write_i32_be(mem + sp, float_to_bits((float) v)); sp += 4;
            break;
        }
        case OP_F2I: {
            sp -= 4; float fv = bits_to_float(bpvm_read_i32_be(mem + sp));
            bpvm_write_i32_be(mem + sp, (int32_t) fv); sp += 4;
            break;
        }

        /* ---- Casts narrow (sin runtime check para no RuntimeError-ear
                en F1; F5 lo añade) ---- */
        case OP_I32_TO_I8: {
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            if (v < -128 || v > 127) BPVM_RT_THROW_DE(BPVM_CLASE_ARITMETICA, "I32_TO_I8: valor fuera de rango %" PRId32, v);
            int32_t r = (int32_t)(int8_t)(v & 0xFF);
            bpvm_write_i32_be(mem + sp, r); sp += 4; break;
        }
        case OP_I32_TO_U8: {
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            if (v < 0 || v > 255) BPVM_RT_THROW_DE(BPVM_CLASE_ARITMETICA, "I32_TO_U8: valor fuera de rango %" PRId32 "", v);
            bpvm_write_i32_be(mem + sp, v & 0xFF); sp += 4; break;
        }
        case OP_I32_TO_I16: {
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            if (v < -32768 || v > 32767) BPVM_RT_THROW_DE(BPVM_CLASE_ARITMETICA, "I32_TO_I16: valor fuera de rango %" PRId32 "", v);
            int32_t r = (int32_t)(int16_t)(v & 0xFFFF);
            bpvm_write_i32_be(mem + sp, r); sp += 4; break;
        }
        case OP_I32_TO_U16: {
            sp -= 4; int32_t v = bpvm_read_i32_be(mem + sp);
            if (v < 0 || v > 65535) BPVM_RT_THROW_DE(BPVM_CLASE_ARITMETICA, "I32_TO_U16: valor fuera de rango %" PRId32 "", v);
            bpvm_write_i32_be(mem + sp, v & 0xFFFF); sp += 4; break;
        }

        /* ---- H1.2 (V2): long (i64). 8 bytes / 2 slots; paridad VM Java. ---- */
        case OP_LPUSH: {
            int64_t v = bpvm_read_i64_be(mem + pc); pc += 8;
            bpvm_write_i64_be(mem + sp, v); sp += 8; break;
        }
        case OP_LADD: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                        sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                        bpvm_write_i64_be(mem+sp, a + b); sp += 8; break; }
        case OP_LSUB: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                        sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                        bpvm_write_i64_be(mem+sp, a - b); sp += 8; break; }
        case OP_LMUL: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                        sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                        bpvm_write_i64_be(mem+sp, a * b); sp += 8; break; }
        case OP_LDIV: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                        sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                        if (b == 0) {
                            tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
                            bpref_t ref = bpvm_throw_error_clase(vm, tc, BPVM_CLASE_ARITMETICA, "División por cero");
                            if (!bpref_is_null(ref) && bpvm_eh_unwind(vm, tc, ref)) {
                                pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
                                mem = vm->memory; break;
                            }
                            exit_status = BPVM_ERR_RUNTIME;
                            if (yielded) *yielded = 1;
                            goto done;
                        }
                        /* #791 — lo de OP_DIV */
                        bpvm_write_i64_be(mem+sp, b == -1 ? (int64_t) (0u - (uint64_t) a) : a / b); sp += 8; break; }
        case OP_LMOD: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                        sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                        if (b == 0) {
                            tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
                            bpref_t ref = bpvm_throw_error_clase(vm, tc, BPVM_CLASE_ARITMETICA, "Módulo por cero");
                            if (!bpref_is_null(ref) && bpvm_eh_unwind(vm, tc, ref)) {
                                pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
                                mem = vm->memory; break;
                            }
                            exit_status = BPVM_ERR_RUNTIME;
                            if (yielded) *yielded = 1;
                            goto done;
                        }
                        bpvm_write_i64_be(mem+sp, b == -1 ? 0 : a % b); sp += 8; break; }   /* #791 */
        case OP_LNEG: { sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                        bpvm_write_i64_be(mem+sp, -a); sp += 8; break; }
        case OP_LBAND: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                         sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                         bpvm_write_i64_be(mem+sp, a & b); sp += 8; break; }
        case OP_LBOR: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                        sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                        bpvm_write_i64_be(mem+sp, a | b); sp += 8; break; }
        case OP_LBXOR: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                         sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                         bpvm_write_i64_be(mem+sp, a ^ b); sp += 8; break; }
        case OP_LBNOT: { sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                         bpvm_write_i64_be(mem+sp, ~a); sp += 8; break; }
        case OP_LSHL: { sp -= 8; int64_t n = bpvm_read_i64_be(mem+sp);
                        sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                        bpvm_write_i64_be(mem+sp, (int64_t)((uint64_t) a << (n & 63))); sp += 8; break; }
        case OP_LSHR_S: { sp -= 8; int64_t n = bpvm_read_i64_be(mem+sp);
                          sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                          bpvm_write_i64_be(mem+sp, a >> (n & 63)); sp += 8; break; }
        case OP_LSHR_U: { sp -= 8; int64_t n = bpvm_read_i64_be(mem+sp);
                          sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                          bpvm_write_i64_be(mem+sp, (int64_t)((uint64_t) a >> (n & 63))); sp += 8; break; }
        case OP_LEQ: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                       sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a == b ? 1 : 0); sp += 4; break; }
        case OP_LNEQ: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                        sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                        bpvm_write_i32_be(mem+sp, a != b ? 1 : 0); sp += 4; break; }
        case OP_LLT: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                       sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a <  b ? 1 : 0); sp += 4; break; }
        case OP_LLE: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                       sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a <= b ? 1 : 0); sp += 4; break; }
        case OP_LGT: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                       sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a >  b ? 1 : 0); sp += 4; break; }
        case OP_LGE: { sp -= 8; int64_t b = bpvm_read_i64_be(mem+sp);
                       sp -= 8; int64_t a = bpvm_read_i64_be(mem+sp);
                       bpvm_write_i32_be(mem+sp, a >= b ? 1 : 0); sp += 4; break; }
        case OP_LPRINT: { sp -= 8; int64_t v = bpvm_read_i64_be(mem+sp);
                          emit_long(vm, tc, v, 1); break; }
        case OP_LPRINT_NONL: { sp -= 8; int64_t v = bpvm_read_i64_be(mem+sp);
                               emit_long(vm, tc, v, 0); break; }
        case OP_I32_TO_I64: { sp -= 4; int32_t v = bpvm_read_i32_be(mem+sp);
                              bpvm_write_i64_be(mem+sp, (int64_t) v); sp += 8; break; }
        case OP_I64_TO_I32: { sp -= 8; int64_t v = bpvm_read_i64_be(mem+sp);
                              bpvm_write_i32_be(mem+sp, (int32_t) v); sp += 4; break; }
        case OP_GET_LOCAL_L: {
            int16_t soff = bpvm_read_i16_be(mem + pc); pc += 2;
            int64_t v = bpvm_read_i64_be(mem + (uint32_t)((int32_t) bp + soff));
            bpvm_write_i64_be(mem + sp, v); sp += 8; break;
        }
        case OP_SET_LOCAL_L: {
            int16_t soff = bpvm_read_i16_be(mem + pc); pc += 2;
            sp -= 8; int64_t v = bpvm_read_i64_be(mem + sp);
            bpvm_write_i64_be(mem + (uint32_t)((int32_t) bp + soff), v); break;
        }
        case OP_GET_GLOBAL_L: {
            int32_t soff = LEE_DOFF();
            int64_t v = bpvm_read_i64_be(mem + (uint32_t)((int32_t) cs + soff));
            bpvm_write_i64_be(mem + sp, v); sp += 8; break;
        }
        case OP_SET_GLOBAL_L: {
            int32_t soff = LEE_DOFF();
            sp -= 8; int64_t v = bpvm_read_i64_be(mem + sp);
            bpvm_write_i64_be(mem + (uint32_t)((int32_t) cs + soff), v); break;
        }
        case OP_NEWARRAY_I64: {
            sp -= 4; int32_t size = bpvm_read_i32_be(mem + sp);
            tc->sp = sp;   /* SAFEPOINT GC */
            {   /* P2b: la primitiva compartida (con los builtins y el helper del AOT) */
                bpref_t h; char em[80];
                if (bpvm_prim_nuevo_array(vm, size, 8u, BPVM_TYPE_ARRAY_I64, "NEWARRAY_I64: tamaño negativo (", ")",
                                          &h, em, sizeof em) != 0)
                    BPVM_RT_THROW_TEXTO(em);
                bpref_store(vm, sp, h); sp += BPVM_REF_SIZE;
                mem = vm->memory;
                break;
            }
        }
        case OP_ALOAD_I64: {
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length) BPVM_RT_INDICE(arr, OP_ALOAD_I64, idx, length);
            int64_t v = bpvm_read_i64_be(bpref_arr_elem(vm, arr, (uint32_t) idx, 8));
            bpvm_write_i64_be(mem + sp, v); sp += 8;
            break;
        }
        case OP_ASTORE_I64: {
            sp -= 8; int64_t v   = bpvm_read_i64_be(mem + sp);
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length) BPVM_RT_INDICE(arr, OP_ASTORE_I64, idx, length);
            bpvm_write_i64_be(bpref_arr_elem(vm, arr, (uint32_t) idx, 8), v);
            break;
        }

        /* ---- H1.3 (V2): double (f64). Aritmética + conversiones; paridad VM Java. ---- */
        case OP_DPUSH: {
            int64_t bits = bpvm_read_i64_be(mem + pc); pc += 8;
            bpvm_write_i64_be(mem + sp, bits); sp += 8; break;
        }
        case OP_DADD: { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i64_be(mem+sp, double_to_bits(a + b)); sp += 8; break; }
        case OP_DSUB: { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i64_be(mem+sp, double_to_bits(a - b)); sp += 8; break; }
        case OP_DMUL: { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i64_be(mem+sp, double_to_bits(a * b)); sp += 8; break; }
        case OP_IPOW: { sp -= 4; int32_t e = bpvm_read_i32_be(mem+sp);
                        sp -= 4; int32_t base = bpvm_read_i32_be(mem+sp);
                        if (e < 0) {
                            tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
                            bpref_t ref = bpvm_throw_error_clase(vm, tc, BPVM_CLASE_ARITMETICA, "exponente negativo en potencia entera");
                            if (!bpref_is_null(ref) && bpvm_eh_unwind(vm, tc, ref)) { pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs; mem = vm->memory; break; }
                            exit_status = BPVM_ERR_RUNTIME; if (yielded) *yielded = 1; goto done;
                        }
                        int32_t r = 1, bb = base;
                        while (e > 0) { if (e & 1) r *= bb; bb *= bb; e >>= 1; }
                        bpvm_write_i32_be(mem+sp, r); sp += 4; break; }
        case OP_LPOW: { sp -= 8; int64_t e = bpvm_read_i64_be(mem+sp);
                        sp -= 8; int64_t base = bpvm_read_i64_be(mem+sp);
                        if (e < 0) {
                            tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
                            bpref_t ref = bpvm_throw_error_clase(vm, tc, BPVM_CLASE_ARITMETICA, "exponente negativo en potencia entera");
                            if (!bpref_is_null(ref) && bpvm_eh_unwind(vm, tc, ref)) { pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs; mem = vm->memory; break; }
                            exit_status = BPVM_ERR_RUNTIME; if (yielded) *yielded = 1; goto done;
                        }
                        int64_t r = 1, bb = base;
                        while (e > 0) { if (e & 1) r *= bb; bb *= bb; e >>= 1; }
                        bpvm_write_i64_be(mem+sp, r); sp += 8; break; }
        case OP_DPOW: { sp -= 8; double e = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double base = bits_to_double(bpvm_read_i64_be(mem+sp));
                        /* #426 — la logica vive ahora en bpvm_dpow (una sola copia:
                         * la comparte el helper `dpow` del AOT). Sigue siendo la
                         * MISMA byte-a-byte que VirtualMachine.java case 0xAE. */
                        double res = bpvm_dpow(base, e);
                        bpvm_write_i64_be(mem+sp, double_to_bits(res)); sp += 8; break; }
        case OP_DDIV: { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i64_be(mem+sp, double_to_bits(a / b)); sp += 8; break; }
        case OP_DMOD: { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i64_be(mem+sp, double_to_bits(fmod(a, b))); sp += 8; break; }
        case OP_DNEG: { sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i64_be(mem+sp, double_to_bits(-a)); sp += 8; break; }
        case OP_DEQ:  { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i32_be(mem+sp, a == b ? 1 : 0); sp += 4; break; }
        case OP_DNEQ: { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i32_be(mem+sp, a != b ? 1 : 0); sp += 4; break; }
        case OP_DLT:  { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i32_be(mem+sp, a <  b ? 1 : 0); sp += 4; break; }
        case OP_DLE:  { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i32_be(mem+sp, a <= b ? 1 : 0); sp += 4; break; }
        case OP_DGT:  { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i32_be(mem+sp, a >  b ? 1 : 0); sp += 4; break; }
        case OP_DGE:  { sp -= 8; double b = bits_to_double(bpvm_read_i64_be(mem+sp));
                        sp -= 8; double a = bits_to_double(bpvm_read_i64_be(mem+sp));
                        bpvm_write_i32_be(mem+sp, a >= b ? 1 : 0); sp += 4; break; }
        case OP_DPRINT:      { sp -= 8; double v = bits_to_double(bpvm_read_i64_be(mem+sp)); emit_double(vm, tc, v, 1); break; }
        case OP_DPRINT_NONL: { sp -= 8; double v = bits_to_double(bpvm_read_i64_be(mem+sp)); emit_double(vm, tc, v, 0); break; }
        case OP_I2D: { sp -= 4; int32_t v = bpvm_read_i32_be(mem+sp); bpvm_write_i64_be(mem+sp, double_to_bits((double) v)); sp += 8; break; }
        case OP_D2I: { sp -= 8; double d = bits_to_double(bpvm_read_i64_be(mem+sp)); bpvm_write_i32_be(mem+sp, (int32_t) d); sp += 4; break; }
        case OP_L2D: { sp -= 8; int64_t v = bpvm_read_i64_be(mem+sp); bpvm_write_i64_be(mem+sp, double_to_bits((double) v)); sp += 8; break; }
        case OP_D2L: { sp -= 8; double d = bits_to_double(bpvm_read_i64_be(mem+sp)); bpvm_write_i64_be(mem+sp, (int64_t) d); sp += 8; break; }
        case OP_F2D: { sp -= 4; float f = bits_to_float(bpvm_read_i32_be(mem+sp)); bpvm_write_i64_be(mem+sp, double_to_bits((double) f)); sp += 8; break; }
        case OP_D2F: { sp -= 8; double d = bits_to_double(bpvm_read_i64_be(mem+sp)); bpvm_write_i32_be(mem+sp, float_to_bits((float) d)); sp += 4; break; }
        case OP_L2F: { sp -= 8; int64_t v = bpvm_read_i64_be(mem+sp); bpvm_write_i32_be(mem+sp, float_to_bits((float) v)); sp += 4; break; }
        case OP_F2L: { sp -= 4; float f = bits_to_float(bpvm_read_i32_be(mem+sp)); bpvm_write_i64_be(mem+sp, (int64_t) f); sp += 8; break; }

        /* ---- F2: arrays ---- */
        case OP_NEWARRAY: {
            sp -= 4; int32_t size = bpvm_read_i32_be(mem + sp);
            tc->sp = sp;   /* SAFEPOINT GC */
            {   /* P2b: la primitiva compartida (con los builtins y el helper del AOT) */
                bpref_t h; char em[80];
                if (bpvm_prim_nuevo_array(vm, size, 4u, BPVM_TYPE_ARRAY_I32, "NEWARRAY: tamaño negativo (", ")",
                                          &h, em, sizeof em) != 0)
                    BPVM_RT_THROW_TEXTO(em);
                bpref_store(vm, sp, h); sp += BPVM_REF_SIZE;
                mem = vm->memory;
                break;
            }
        }
        case OP_NEWARRAY_I8: {
            sp -= 4; int32_t size = bpvm_read_i32_be(mem + sp);
            tc->sp = sp;   /* SAFEPOINT GC */
            {   /* P2b: la primitiva compartida (con los builtins y el helper del AOT) */
                bpref_t h; char em[80];
                if (bpvm_prim_nuevo_array(vm, size, 1u, BPVM_TYPE_ARRAY_I8, "NEWARRAY_I8: tamaño negativo (", ")",
                                          &h, em, sizeof em) != 0)
                    BPVM_RT_THROW_TEXTO(em);
                bpref_store(vm, sp, h); sp += BPVM_REF_SIZE;
                mem = vm->memory;
                break;
            }
        }
        case OP_NEWARRAY_I16: {
            sp -= 4; int32_t size = bpvm_read_i32_be(mem + sp);
            tc->sp = sp;   /* SAFEPOINT GC */
            {   /* P2b: la primitiva compartida (con los builtins y el helper del AOT) */
                bpref_t h; char em[80];
                if (bpvm_prim_nuevo_array(vm, size, 2u, BPVM_TYPE_ARRAY_I16, "NEWARRAY_I16: tamaño negativo (", ")",
                                          &h, em, sizeof em) != 0)
                    BPVM_RT_THROW_TEXTO(em);
                bpref_store(vm, sp, h); sp += BPVM_REF_SIZE;
                mem = vm->memory;
                break;
            }
        }
        case OP_ALOAD: {
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length)
                BPVM_RT_INDICE(arr, OP_ALOAD, idx, length);
            int32_t v = bpvm_read_i32_be(bpref_arr_elem(vm, arr, (uint32_t) idx, 4));
            bpvm_write_i32_be(mem + sp, v); sp += 4;
            break;
        }
        case OP_ASTORE: {
            sp -= 4; int32_t v   = bpvm_read_i32_be(mem + sp);
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length)
                BPVM_RT_INDICE(arr, OP_ASTORE, idx, length);
            bpvm_write_i32_be(bpref_arr_elem(vm, arr, (uint32_t) idx, 4), v);
            break;
        }
        case OP_ALEN: {
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            bpvm_write_i32_be(mem + sp, (int32_t) length); sp += 4;
            break;
        }
        case OP_ALOAD_I8: {
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length) BPVM_RT_INDICE(arr, OP_ALOAD_I8, idx, length);
            int8_t v = (int8_t) *bpref_arr_elem(vm, arr, (uint32_t) idx, 1);
            bpvm_write_i32_be(mem + sp, (int32_t) v); sp += 4;
            break;
        }
        case OP_ALOAD_U8: {
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length) BPVM_RT_INDICE(arr, OP_ALOAD_U8, idx, length);
            uint8_t v = *bpref_arr_elem(vm, arr, (uint32_t) idx, 1);
            bpvm_write_i32_be(mem + sp, (int32_t) v); sp += 4;
            break;
        }
        case OP_ALOAD_I16: {
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length) BPVM_RT_INDICE(arr, OP_ALOAD_I16, idx, length);
            int16_t v = bpvm_read_i16_be(bpref_arr_elem(vm, arr, (uint32_t) idx, 2));
            bpvm_write_i32_be(mem + sp, (int32_t) v); sp += 4;
            break;
        }
        case OP_ALOAD_U16: {
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length) BPVM_RT_INDICE(arr, OP_ALOAD_U16, idx, length);
            uint16_t v = bpvm_read_u16_be(bpref_arr_elem(vm, arr, (uint32_t) idx, 2));
            bpvm_write_i32_be(mem + sp, (int32_t) v); sp += 4;
            break;
        }
        case OP_ASTORE_I8: {
            sp -= 4; int32_t v   = bpvm_read_i32_be(mem + sp);
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length) BPVM_RT_INDICE(arr, OP_ASTORE_I8, idx, length);
            *bpref_arr_elem(vm, arr, (uint32_t) idx, 1) = (uint8_t)(v & 0xFF);
            break;
        }
        case OP_ASTORE_I16: {
            sp -= 4; int32_t v   = bpvm_read_i32_be(mem + sp);
            sp -= 4; int32_t idx = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t arr = bpref_load(vm, sp);
            if (bpvm_ref_dead(vm, arr)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t length = bpref_arr_len(vm, arr);
            if (idx < 0 || (uint32_t) idx >= length) BPVM_RT_INDICE(arr, OP_ASTORE_I16, idx, length);
            int16_t v16 = (int16_t)(v & 0xFFFF);
            uint8_t* e = bpref_arr_elem(vm, arr, (uint32_t) idx, 2);
            /* [24-ago-2026] AQUI HABIA UN `bpvm_write_u32_be(e, 0)` con el
             * comentario «unused (preservado de la versión previa)». No era
             * unused: escribia CUATRO bytes de ceros en una casilla de DOS, o
             * sea que guardar v[i] ponia a cero v[i+1] — y en el ultimo
             * elemento se salia dos bytes del array.
             *
             * Silencioso y solo en la VM-C: miVM daba `111 2000 3000 4000` y la
             * VM-C `111 0 3000 4000`. Justo lo que el invariante existe para
             * cazar. Salio de un `word[4]` de tres lineas escrito para
             * comprobar OTRA cosa (los helpers de 16 bits del AOT, V6/N1.5). */
            e[0] = (uint8_t)((v16 >> 8) & 0xFF);
            e[1] = (uint8_t)(v16 & 0xFF);
            break;
        }

        /* ---- F2: print strings ---- */
        case OP_PRINT_STRING:
        case OP_PRINT_STR_NONL: {
            sp -= BPVM_REF_SIZE; bpref_t s = bpref_load(vm, sp);
            /* V7/H12 (#660) — el contrato B también aquí: era el único opcode que recorre un objeto sin mirarlo antes, y
             * una cadena soltada (o una referencia a medio escribir por otro run) se resolvía a la dirección 0, cuya
             * «longitud» son los bytes del principio de la memoria: cientos de millones que recorrer. */
            if (bpvm_ref_dead(vm, s)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");
            const char* txt = NULL;
            uint32_t nbytes = 0;
            if (!bpref_is_null(s)) {
                /* H2 (V2): strings son byte[] UTF-8 → emitimos los bytes
                 * directamente, sin truncar (Unicode completo). */
                nbytes = bpref_arr_len(vm, s);
                txt = (const char*) bpref_arr_elem(vm, s, 0, 1);
            }
            /* V7/H7 #600 — con salto (PRINT_STRING, lo que emite el compilador para un `print` de UNA
             * cadena) la línea sale entera con ella; sin él, es una pieza de la línea del hilo. */
            if (op == OP_PRINT_STRING) bpvm_linea_fin(vm, tc, txt, nbytes);
            else                       bpvm_linea_pieza(vm, tc, txt, nbytes);
            break;
        }

        /* ---- F2: GC trigger manual ---- */
        case OP_GC_COLLECT: {
            tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
            bpvm_heap_gc(vm);
            mem = vm->memory;
            break;
        }

        /* ---- F2: builtins ---- */
        case OP_CALL_BUILTIN: {
            uint16_t id = bpvm_read_u16_be(mem + pc); pc += 2;
            /* V7/H12 — LA GUI, SÓLO EN EL RUN 0 (docs/V7_IDEAS.md §H12 «LVGL con dos runs»): LVGL y gui.c no son
             * reentrantes, y la ventana del PC sólo la atiende el hilo que la creó. Con varios runs, un hilo que llega
             * a un builtin de la GUI en otro run VIAJA: la instrucción sin hacer (sus argumentos siguen en la pila), el
             * hilo listo para el run 0 y el cuanto acabado; el 0 lo elige y la repite. Con un run (vm->smp NULL),
             * nada. (El sabotaje, SÓLO PRUEBAS: se ejecuta aquí mismo, como antes.) */
            if (vm->smp != NULL && tc->sched_owner != 0 && bpvm_builtin_de_la_gui(id)
                && !bpvm_la_cola.sabotaje_gui) {
                pc -= 3;                              /* el opcode y su id: se repite entera */
                tc->al_run0 = 1;
                tc->status = BPVM_THREAD_RUNNABLE;
                __atomic_fetch_add(&vm->smp->gui_viajes, 1u, __ATOMIC_RELAXED);
                if (yielded) *yielded = 1;
                goto done;
            }
            tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
            bpvm_status_t bs = bpvm_call_builtin(vm, tc, id);
            sp = tc->sp; bp = tc->bp; pc = tc->pc; cs = tc->cs;
            mem = vm->memory;
            if (bs != BPVM_OK) { exit_status = bs; goto done; }
            /* F4: si el builtin cambió status a BLOCKED_* o RUNNABLE
             * (yield), salimos del quantum para que el scheduler
             * decida. */
            if (tc->status != BPVM_THREAD_RUNNING) {
                if (yielded) *yielded = 1;
                goto done;
            }
            break;
        }

        /* ---- F3: clases ---- */
        /* V7/H2 (#523) — los opcodes _REF (MOD9): el operando `idx u16` es una entrada de
         * la ext-table del modulo actual que el enlazador rellenó al cargar (ranura de
         * vtable, ranura de campo, o direccion absoluta de un descriptor). Leido el
         * valor, cada uno sigue por el MISMO camino que su hermano sin _REF: por eso
         * comparten `case`. Nada del codigo se parchea: vale para XIP. */
#define BPVM_REF_LEE(dst) do { uint16_t idx_ = bpvm_read_u16_be(mem + pc); pc += 2; \
        (dst) = bpvm_read_u32_be(mem + bpvm_get_ext_table_addr(vm, cs) + (uint32_t) idx_ * 4u); } while (0)
        case OP_PUSH_REF: {   /* push i32 ext[idx]: la ranura del handler de un evento */
            uint32_t v_; BPVM_REF_LEE(v_);
            bpvm_write_i32_be(mem + sp, (int32_t) v_); sp += 4;
            break;
        }
        case OP_NEW_OBJECT: case OP_NEW_OBJECT_REF: {
            uint32_t class_ptr;
            if (op == OP_NEW_OBJECT) { int32_t cs_off = LEE_DOFF(); class_ptr = (uint32_t)((int32_t) cs + cs_off); }
            else BPVM_REF_LEE(class_ptr);
            uint16_t num_fields = bpvm_read_u16_be(mem + class_ptr
                                                    + BPVM_CLS_OFF_NUM_FIELDS);
            tc->sp = sp;   /* SAFEPOINT GC */
            /* V7/H7 #593 — el método único: la clase en la cabecera, los campos a cero y el handle, al nacer. Nulo = sin
             * sitio en el heap o en la tabla (#430): el mismo OOM, atrapable. */
            { bpref_t h = bpvm_heap_nuevo(vm, BPVM_TYPE_OBJECT, class_ptr, (uint32_t) num_fields * 4);
              if (h.v == 0u) BPVM_RT_THROW("No space in heap");   /* H1: OOM = RuntimeError ATRAPABLE, nunca colgar */
              bpref_store(vm, sp, h);
              bpvm_destruir_al_nacer(vm, h, class_ptr); } sp += BPVM_REF_SIZE;   /* V7 #668: con destructor, se destruirá */
            mem = vm->memory;
            break;
        }
        case OP_GET_FIELD: case OP_GET_FIELD_REF: {
            uint32_t slot; if (op == OP_GET_FIELD) slot = mem[pc++]; else BPVM_REF_LEE(slot);
            sp -= BPVM_REF_SIZE; bpref_t obj = bpref_load(vm, sp);
            if (bpref_is_null(obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia nula: acceso a un campo de un objeto null");   /* #525: atrapable, mismo texto que miVM */
            if (bpvm_ref_dead(vm, obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            int32_t v = bpvm_read_i32_be(bpref_field(vm, obj, slot));
            bpvm_write_i32_be(mem + sp, v); sp += 4;
            break;
        }
        case OP_LEA_FIELD: case OP_LEA_FIELD_REF: {   /* V7/H1 #19: direccion del campo (array fijo en el objeto) = ref sin TAG */
            uint32_t slot; if (op == OP_LEA_FIELD) slot = mem[pc++]; else BPVM_REF_LEE(slot);
            sp -= BPVM_REF_SIZE; bpref_t obj = bpref_load(vm, sp);
            if (bpref_is_null(obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia nula: acceso a un campo de un objeto null");
            if (bpvm_ref_dead(vm, obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");
            bpvm_write_i64_be(mem + sp, (int64_t) (uint32_t) (bpref_field(vm, obj, slot) - vm->memory));   /* offset en memory[], no puntero */
            sp += BPVM_REF_SIZE;
            break;
        }
        case OP_SET_FIELD: case OP_SET_FIELD_REF: {
            uint32_t slot; if (op == OP_SET_FIELD) slot = mem[pc++]; else BPVM_REF_LEE(slot);
            sp -= 4; int32_t v   = bpvm_read_i32_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t obj = bpref_load(vm, sp);
            if (bpref_is_null(obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia nula: acceso a un campo de un objeto null");   /* #525: atrapable, mismo texto que miVM */
            if (bpvm_ref_dead(vm, obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            bpvm_write_i32_be(bpref_field(vm, obj, slot), v);
            break;
        }
        /* BUG-6: campos de instancia de 8 bytes (long/double/ref). slot = índice de
         * slot de 4 bytes; el valor ocupa 2 slots consecutivos en el campo. */
        case OP_GET_FIELD_LONG: case OP_GET_FIELD_LONG_REF: {
            uint32_t slot; if (op == OP_GET_FIELD_LONG) slot = mem[pc++]; else BPVM_REF_LEE(slot);
            sp -= BPVM_REF_SIZE; bpref_t obj = bpref_load(vm, sp);
            if (bpref_is_null(obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia nula: acceso a un campo de un objeto null");   /* #525: atrapable, mismo texto que miVM */
            if (bpvm_ref_dead(vm, obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            int64_t v = bpvm_read_i64_be(bpref_field(vm, obj, slot));
            bpvm_write_i64_be(mem + sp, v); sp += 8;
            break;
        }
        case OP_SET_FIELD_LONG: case OP_SET_FIELD_LONG_REF: {
            uint32_t slot; if (op == OP_SET_FIELD_LONG) slot = mem[pc++]; else BPVM_REF_LEE(slot);
            sp -= 8; int64_t v   = bpvm_read_i64_be(mem + sp);
            sp -= BPVM_REF_SIZE; bpref_t obj = bpref_load(vm, sp);
            if (bpref_is_null(obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia nula: acceso a un campo de un objeto null");   /* #525: atrapable, mismo texto que miVM */
            if (bpvm_ref_dead(vm, obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            bpvm_write_i64_be(bpref_field(vm, obj, slot), v);
            break;
        }

        case OP_INVOKE_VIRTUAL: case OP_INVOKE_VIRTUAL_REF: {
            uint32_t vt_slot; uint8_t num_args;
            if (op == OP_INVOKE_VIRTUAL) { vt_slot = mem[pc++]; num_args = mem[pc++]; }
            else { BPVM_REF_LEE(vt_slot); num_args = mem[pc++]; }
            uint32_t this_addr = sp - BPVM_REF_SIZE - (uint32_t) num_args * 4;   /* receptor ref */
            bpref_t this_obj = bpref_load(vm, this_addr);
            if (bpref_is_null(this_obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia nula: llamada a un método de un objeto null");   /* #525: atrapable, mismo texto que miVM */
            if (bpvm_ref_dead(vm, this_obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B: método sobre objeto liberado */
            /* #389 — el "hermano" del cast: despachar un método sobre un Object
             * que lleva una CADENA leía su longitud como class_ptr y el error
             * salía después, disfrazado (el 504). El helper valida el tipo de
             * bloque; si no es un objeto, se dice AQUÍ y atrapable. */
            uint32_t class_ptr = class_ptr_of_ref_or0(vm, this_obj);
            if (class_ptr == 0) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "el receptor no es un objeto (una cadena o un array no despachan metodos)");

            /* L2 v3: fall-back al parent si vt[slot] == -1 o slot >= num_methods
             * (bpvm_vt_resolver, la regla de las dos VMs). */
            int32_t method_off = -1;
            uint32_t target_cs = 0;
            if (bpvm_vt_resolver(vm, class_ptr, vt_slot, &method_off, &target_cs) != 0) {
                bpvm_diag_urgente(
                        "[bpvm-c] INVOKE_VIRTUAL slot %u no resoluble en cadena de herencia",
                        (unsigned) vt_slot);
                exit_status = BPVM_ERR_RUNTIME;
                goto done;
            }

            /* H3.c — method_off (vtable) es CS-relativo; la dirección real va
             * por la base de CÓDIGO del módulo dueño (cb; RAM → cb==cs). */
            uint32_t target_pc = bpvm_cb_for_cs(vm, tc, target_cs) + (uint32_t) method_off;
            /* push saved pc/bp/cs, bp = sp, salta */
            bpvm_write_i32_be(mem + sp, (int32_t) pc); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) bp); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) cs); sp += 4;
            bp = sp;
            pc = target_pc;
            cs = target_cs;
            break;
        }

        /* V7/H7 #607 (30-sep) — INVOKE_SLOT: INVOKE_VIRTUAL con la RANURA en la pila (arriba), no en el código.
         * ( this ...args slot -- ): el setter que Forms resuelve por nombre al cargar (Gui.bindMember). Antes lo
         * llamaba ANIDADO un builtin (__guiInvokeBySlot, el puente bpvm_call_bp_from_builtin): un setter que cedía
         * se cortaba en silencio, y uno que lanzaba dejaba divergir a las dos VMs. Así es una llamada normal en el
         * hilo. Los textos, los de INVOKE_VIRTUAL; la ranura que no existe, atrapable (viene de datos del programa,
         * no del compilador). Espejo del 0xBE de miVM. */
        case OP_INVOKE_SLOT: {
            uint8_t num_args = mem[pc++];
            sp -= 4;
            int32_t vt_slot = bpvm_read_i32_be(mem + sp);
            bpref_t this_obj = bpref_load(vm, sp - BPVM_REF_SIZE - (uint32_t) num_args * 4);
            if (bpref_is_null(this_obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia nula: llamada a un método de un objeto null");
            if (bpvm_ref_dead(vm, this_obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");
            uint32_t class_ptr = class_ptr_of_ref_or0(vm, this_obj);
            if (class_ptr == 0) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "el receptor no es un objeto (una cadena o un array no despachan metodos)");
            int32_t method_off = -1;
            uint32_t target_cs = 0;
            if (vt_slot < 0 || bpvm_vt_resolver(vm, class_ptr, (uint32_t) vt_slot, &method_off, &target_cs) != 0)
                BPVM_RT_THROW("INVOKE_SLOT: la ranura %d no existe en la clase del receptor", (int) vt_slot);
            uint32_t target_pc = bpvm_cb_for_cs(vm, tc, target_cs) + (uint32_t) method_off;
            bpvm_write_i32_be(mem + sp, (int32_t) pc); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) bp); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) cs); sp += 4;
            bp = sp;
            pc = target_pc;
            cs = target_cs;
            break;
        }

        /* V8 H7.3 (#756) — LA LLAMADA POR UNA INTERFAZ. ext[idxI] = el bloque de la interfaz; ext[idxM] = la posicion
         * del metodo en ella. La ranura, de la tabla de esa interfaz en la clase del objeto (bpvm_ifaz_tabla); y desde
         * ahi, INVOKE_VIRTUAL con sus mismos textos. Espejo de 0xBF en miVM. */
        case OP_INVOKE_IFAZ_REF: {
            uint32_t ifaz, pos;
            BPVM_REF_LEE(ifaz);
            BPVM_REF_LEE(pos);
            uint8_t num_args = mem[pc++];
            bpref_t this_obj = bpref_load(vm, sp - BPVM_REF_SIZE - (uint32_t) num_args * 4);
            if (bpref_is_null(this_obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia nula: llamada a un método de un objeto null");
            if (bpvm_ref_dead(vm, this_obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");
            uint32_t class_ptr = class_ptr_of_ref_or0(vm, this_obj);
            if (class_ptr == 0) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "el receptor no es un objeto (una cadena o un array no despachan metodos)");
            uint32_t tabla = bpvm_ifaz_tabla(vm, bpvm_ifaz_lista(vm, class_ptr), ifaz);
            if (tabla == 0) BPVM_RT_THROW("INVOKE_IFAZ: la clase del objeto no implementa la interfaz");   /* sólo un valor que no pasó por el compilador */
            uint32_t vt_slot = bpvm_read_u16_be(mem + tabla + 2u * pos);
            int32_t method_off = -1;
            uint32_t target_cs = 0;
            if (bpvm_vt_resolver(vm, class_ptr, vt_slot, &method_off, &target_cs) != 0)
                BPVM_RT_THROW("INVOKE_IFAZ: la ranura %u no se resuelve en la cadena de herencia", (unsigned) vt_slot);
            uint32_t target_pc = bpvm_cb_for_cs(vm, tc, target_cs) + (uint32_t) method_off;
            bpvm_write_i32_be(mem + sp, (int32_t) pc); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) bp); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) cs); sp += 4;
            bp = sp;
            pc = target_pc;
            cs = target_cs;
            break;
        }

        /* V8 H7.3 — `x is I`: ¿la clase del objeto tiene esa interfaz en su lista? */
        case OP_INSTANCEOF_IFAZ_REF: {
            uint32_t ifaz;
            BPVM_REF_LEE(ifaz);
            sp -= BPVM_REF_SIZE; bpref_t obj = bpref_load(vm, sp);
            uint32_t cls = class_ptr_of_ref_or0(vm, obj);
            int32_t result = (cls != 0 && bpvm_ifaz_tabla(vm, bpvm_ifaz_lista(vm, cls), ifaz) != 0) ? 1 : 0;
            bpvm_write_i32_be(mem + sp, result); sp += 4;
            break;
        }

        /* V8 H7.3 — `I(x)`: como CHECKCAST_REF, contra la lista de interfaces; el mismo mensaje, byte a byte. */
        case OP_CHECKCAST_IFAZ_REF: {
            uint32_t ifaz;
            BPVM_REF_LEE(ifaz);
            int32_t name_off = LEE_DOFF();
            bpref_t obj = bpref_load(vm, sp - BPVM_REF_SIZE);   /* peek */
            int ok = 1;
            if (!bpref_is_null(obj)) {
                uint32_t cls = class_ptr_of_ref_or0(vm, obj);
                ok = (cls != 0 && bpvm_ifaz_tabla(vm, bpvm_ifaz_lista(vm, cls), ifaz) != 0);
            }
            if (!ok) {
                char msg[96];
                uint32_t naddr = (uint32_t)((int32_t) cs + name_off);
                uint32_t nlen  = (uint32_t) bpvm_read_i32_be(mem + naddr);
                if (nlen > 40u) nlen = 40u;
                snprintf(msg, sizeof msg, "conversion invalida: el valor no es un '%.*s'", (int) nlen, (const char*) (mem + naddr + 4));
                tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
                bpref_t ref = bpvm_throw_error_clase(vm, tc, BPVM_CLASE_CONVERSION, msg);   /* V8/H7.5 */
                if (!bpref_is_null(ref) && bpvm_eh_unwind(vm, tc, ref)) {
                    pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
                    mem = vm->memory; break;
                }
                exit_status = BPVM_ERR_RUNTIME;
                if (yielded) *yielded = 1;
                goto done;
            }
            break;
        }

        case OP_INSTANCEOF: case OP_INSTANCEOF_REF: {
            uint32_t expected;
            if (op == OP_INSTANCEOF) { int32_t cs_off = LEE_DOFF(); expected = (uint32_t)((int32_t) cs + cs_off); }
            else BPVM_REF_LEE(expected);
            sp -= BPVM_REF_SIZE; bpref_t obj = bpref_load(vm, sp);
            int32_t result = 0;
            {   /* #389 — el class_ptr, VALIDADO: una cadena o un array dentro de
                 * un Object daba aquí una lectura ciega (la longitud como
                 * descriptor). miVM ya validaba; ahora las dos igual. */
                uint32_t cur = class_ptr_of_ref_or0(vm, obj);
                while (cur != 0) {
                    if (cur == expected) { result = 1; break; }
                    int32_t parent_off = bpvm_read_i32_be(mem + cur
                                                            + BPVM_CLS_OFF_PARENT_OFF);
                    if (parent_off == 0) break;
                    uint32_t cur_cs = bpvm_get_cs_for_data_addr(vm, cur);
                    cur = (uint32_t)((int32_t) cur_cs + parent_off);
                }
            }
            bpvm_write_i32_be(mem + sp, result); sp += 4;
            break;
        }

        /* #389 — LA MITAD DINÁMICA del estrechamiento de Object (ver el .h del
         * opcode). Mira SIN CONSUMIR: si pasa, el valor sigue su camino con el
         * tipo nuevo; si no, RuntimeError atrapable que NOMBRA el tipo. */
        case OP_CHECKCAST: {
            int32_t cls_off  = LEE_DOFF();
            int32_t name_off = LEE_DOFF();
            bpref_t obj = bpref_load(vm, sp - BPVM_REF_SIZE);   /* peek */
            int ok = 1;
            if (!bpref_is_null(obj)) {
                if (cls_off == 0) {
                    ok = ref_es_cadena(vm, obj);
                } else {
                    uint32_t expected = (uint32_t)((int32_t) cs + cls_off);
                    uint32_t cur = class_ptr_of_ref_or0(vm, obj);
                    ok = 0;
                    while (cur != 0) {
                        if (cur == expected) { ok = 1; break; }
                        int32_t parent_off = bpvm_read_i32_be(mem + cur
                                                                + BPVM_CLS_OFF_PARENT_OFF);
                        if (parent_off == 0) break;
                        uint32_t cur_cs = bpvm_get_cs_for_data_addr(vm, cur);
                        cur = (uint32_t)((int32_t) cur_cs + parent_off);
                    }
                }
            }
            if (!ok) {
                char msg[96];
                uint32_t naddr = (uint32_t)((int32_t) cs + name_off);
                uint32_t nlen  = (uint32_t) bpvm_read_i32_be(mem + naddr);
                if (nlen > 40u) nlen = 40u;
                snprintf(msg, sizeof msg,
                         "conversion invalida: el valor no es un '%.*s'",
                         (int) nlen, (const char*) (mem + naddr + 4));
                tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;
                bpref_t ref = bpvm_throw_error_clase(vm, tc, BPVM_CLASE_CONVERSION, msg);   /* V8/H7.5 */
                if (!bpref_is_null(ref) && bpvm_eh_unwind(vm, tc, ref)) {
                    pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
                    mem = vm->memory; break;
                }
                exit_status = BPVM_ERR_RUNTIME;
                if (yielded) *yielded = 1;
                goto done;
            }
            break;
        }

        case OP_CHECKCAST_EXT: case OP_CHECKCAST_REF: {
            /* #444 — como OP_CHECKCAST pero el cls_off es i32 y viene PARCHEADO
             * por el enlazador (nombre cualificado → dirección cs-relativa de la
             * clase de otro módulo). Misma via que OP_TRY_BEGIN_EXT, incluido el
             * camino frío de XIP: en un módulo que corre desde FLASH el operando
             * no se pudo escribir y el valor vive en la tabla lateral.
             * V7/H2 (#523) — CHECKCAST_REF: el descriptor (absoluto) sale de ext[idx]. */
            uint32_t instr_addr   = pc - 1;
            uint32_t operand_addr = pc;
            uint32_t expected_abs = 0;
            if (op == OP_CHECKCAST_REF) {
                BPVM_REF_LEE(expected_abs);
            } else {
                int32_t cls_off  = bpvm_read_i32_be(mem + pc); pc += 4;
                {
                    const bpvm_module_t* xm = bpvm_module_for_code_addr(vm, instr_addr);
                    if (xm && xm->cb != xm->code_start) {
                        int32_t rel = (int32_t)(operand_addr - xm->cb);
                        for (int fi = 0; fi < xm->eh_class_fixup_count; fi++) {
                            const bpvm_eh_class_fixup_t* fx = &xm->eh_class_fixups[fi];
                            if (fx->code_off == rel && fx->resolved) {
                                cls_off = fx->resolved_cls_off;
                                break;
                            }
                        }
                    }
                }
                expected_abs = (uint32_t)((int32_t) cs + cls_off);
            }
            int32_t name_off = LEE_DOFF();
            bpref_t obj = bpref_load(vm, sp - BPVM_REF_SIZE);   /* peek */
            int ok = 1;
            if (!bpref_is_null(obj)) {
                /* Aqui cls_off == 0 NO es el centinela de cadena (una cadena no
                 * vive en otro modulo): `string(o)` sigue por OP_CHECKCAST. */
                uint32_t expected = expected_abs;
                uint32_t cur = class_ptr_of_ref_or0(vm, obj);
                ok = 0;
                while (cur != 0) {
                    if (cur == expected) { ok = 1; break; }
                    int32_t parent_off = bpvm_read_i32_be(mem + cur
                                                            + BPVM_CLS_OFF_PARENT_OFF);
                    if (parent_off == 0) break;
                    uint32_t cur_cs = bpvm_get_cs_for_data_addr(vm, cur);
                    cur = (uint32_t)((int32_t) cur_cs + parent_off);
                }
            }
            if (!ok) {
                char msg[96];
                uint32_t naddr = (uint32_t)((int32_t) cs + name_off);
                uint32_t nlen  = (uint32_t) bpvm_read_i32_be(mem + naddr);
                if (nlen > 40u) nlen = 40u;
                /* MISMO mensaje, byte a byte, que miVM y que OP_CHECKCAST. */
                snprintf(msg, sizeof msg,
                         "conversion invalida: el valor no es un '%.*s'",
                         (int) nlen, (const char*) (mem + naddr + 4));
                tc->sp = sp; tc->bp = bp; tc->pc = pc; tc->cs = cs;

                bpref_t ref = bpvm_throw_error_clase(vm, tc, BPVM_CLASE_CONVERSION, msg);   /* V8/H7.5 */
                if (!bpref_is_null(ref) && bpvm_eh_unwind(vm, tc, ref)) {
                    pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
                    mem = vm->memory; break;
                }
                exit_status = BPVM_ERR_RUNTIME;
                if (yielded) *yielded = 1;
                goto done;
            }
            break;
        }

        case OP_FREE_REF: {
            sp -= BPVM_REF_SIZE; bpref_t obj = bpref_load(vm, sp);
            /* V4/H-006: cascada recursiva (owners + arrays de refs + cualquier tipo).
             * Antes era root-only y solo objetos → divergía de miVM y dejaba leaks. */
            bpvm_free_owned(vm, obj);
            break;
        }

        case OP_SET_FIELD_OWNER: case OP_SET_FIELD_OWNER_REF: {
            uint32_t slot; if (op == OP_SET_FIELD_OWNER) slot = mem[pc++]; else BPVM_REF_LEE(slot);
            sp -= BPVM_REF_SIZE; bpref_t val = bpref_load(vm, sp);   /* V4: valor = ref nueva (8B; era 4B → drift + high-word) */
            sp -= BPVM_REF_SIZE; bpref_t obj = bpref_load(vm, sp);
            if (bpref_is_null(obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia nula: acceso a un campo de un objeto null");   /* #525: atrapable, mismo texto que miVM */
            if (bpvm_ref_dead(vm, obj)) BPVM_RT_THROW_DE(BPVM_CLASE_NULA, "referencia a objeto eliminado (use-after-free)");   /* contrato B */
            uint32_t field_addr = bpref_deref(vm, obj) + BPVM_ARR_DATA_OFF + (uint32_t) slot * 4u;
            bpref_t old = bpref_load(vm, field_addr);               /* V4: ref vieja (8B flat; era readi32=high-word=0 → leak) */
            bpvm_free_owned(vm, old);   /* V4/H-006: cascada recursiva; era root-only + solo objetos */
            bpref_store(vm, field_addr, val);   /* V4: escribe ref plana 8B */
            break;
        }

        /* ---- F3: CALL_EXT ---- */
        case OP_CALL_EXT: {
            uint16_t idx = bpvm_read_u16_be(mem + pc); pc += 2;
            /* La ext-table del módulo actual vive al inicio del módulo.
             * Lo encontramos buscando el módulo cuyo code_start == cs. */
            uint32_t ext_table_addr = bpvm_get_ext_table_addr(vm, cs);
            if (ext_table_addr == 0) {
                bpvm_diag_urgente("[bpvm-c] CALL_EXT sin ext-table en cs=%" PRIu32 "", cs);
                exit_status = BPVM_ERR_RUNTIME; goto done;
            }
            uint32_t target = (uint32_t) bpvm_read_i32_be(mem
                                + ext_table_addr + (uint32_t) idx * 4);
            if (target == 0) {
                bpvm_diag_urgente("[bpvm-c] CALL_EXT idx=%u no resuelto", idx);
                exit_status = BPVM_ERR_RUNTIME; goto done;
            }
            /* H3 #160 — AOT hijack para CALL_EXT (mismo patrón que CALL). */
            {
                uint32_t aot_ext_flags;   /* V7/H5 P2b.3 */
                bpvm_aot_thunk_t aot_ext = bpvm_aot_lookup_flags(target, &aot_ext_flags);
                if (aot_ext) {
                    /* #186 — mismo boundary de fault que OP_CALL. */
                    tc->cs = cs;
                    int r = bpvm_nativa_llamar(vm, tc, aot_ext, aot_ext_flags, &sp, &bp, pc, cs);   /* P2b.3 */
                    if (r == BPVM_NATIVA_SUSPENDIDA_R) {
                        /* P2b.1.c — el hilo se queda DENTRO de la native, suspendido: su estado (el del
                         * intérprete anidado, si lo hay) ya está en tc. No se pasa por `done`, que lo pisaría
                         * con los registros de aquí; al reanudarse, sigue en pc (tras este CALL). */
                        if (yielded) *yielded = 1;
                        return BPVM_OK;
                    }
                    if (r != 0) {
                        pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
                        if (r == 2) {
                            exit_status = BPVM_ERR_RUNTIME;
                            if (yielded) *yielded = 1;
                            goto done;
                        }
                    }
                    break;
                }
            }
            /* Determinar el CS del módulo destino para que el frame
             * tenga el cs correcto al ejecutar el target. */
            uint32_t target_cs = bpvm_get_cs_for_code_addr(vm, target);
            bpvm_write_i32_be(mem + sp, (int32_t) pc); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) bp); sp += 4;
            bpvm_write_i32_be(mem + sp, (int32_t) cs); sp += 4;
            bp = sp;
            pc = target;
            cs = target_cs;
            break;
        }

        /* ---- F5: exception handling ---- */
        case OP_TRY_BEGIN: {
            /* Operando: handler_rel:i32 + cls_off:i16. handler_pc es
             * RELATIVO al instruction address del TRY_BEGIN (= pc-1).
             * Misma convención que JUMP. V9 #781: tras WIDE, el del prefijo (el
             * par es UNA instruccion), como en miVM (currentPC) y el compilador. */
            uint32_t instr_addr = pc - 1u - (uint32_t) ancho;
            int32_t handler_rel = bpvm_read_i32_be(mem + pc); pc += 4;
            int32_t cls_off     = LEE_DOFF();
            int32_t handler_pc  = (int32_t) instr_addr + handler_rel;
            int32_t expected_cls = (cls_off == 0) ? 0
                                   : (int32_t)((int32_t) cs + cls_off);
            bpvm_eh_push(tc, handler_pc, (int32_t) sp, (int32_t) bp,
                         (int32_t) cs, expected_cls);
            break;
        }
        case OP_TRY_BEGIN_EXT: case OP_TRY_BEGIN_REF: {
            /* BUG-2 — como TRY_BEGIN pero cls_off es i32 (catch cross-module).
             * V7/H2 (#523) — TRY_BEGIN_REF: handler i32 + idx u16; la clase, absoluta, de ext[idx]. */
            uint32_t instr_addr = pc - 1;
            int32_t handler_rel = bpvm_read_i32_be(mem + pc); pc += 4;
            if (op == OP_TRY_BEGIN_REF) {
                uint32_t cls_abs; BPVM_REF_LEE(cls_abs);
                bpvm_eh_push(tc, (int32_t) instr_addr + handler_rel, (int32_t) sp, (int32_t) bp,
                             (int32_t) cs, (int32_t) cls_abs);
                break;
            }
            uint32_t operand_addr = pc;
            int32_t cls_off     = bpvm_read_i32_be(mem + pc); pc += 4;
            /* H3.c — en un módulo XIP el operando cls_off vive en FLASH y el
             * link no pudo parchearlo → el valor resuelto está en la tabla
             * lateral del módulo (por code_off). Camino frío (entrar al try). */
            {
                const bpvm_module_t* xm = bpvm_module_for_code_addr(vm, instr_addr);
                if (xm && xm->cb != xm->code_start) {
                    int32_t rel = (int32_t)(operand_addr - xm->cb);
                    for (int fi = 0; fi < xm->eh_class_fixup_count; fi++) {
                        const bpvm_eh_class_fixup_t* fx = &xm->eh_class_fixups[fi];
                        if (fx->code_off == rel && fx->resolved) {
                            cls_off = fx->resolved_cls_off;
                            break;
                        }
                    }
                }
            }
            int32_t handler_pc  = (int32_t) instr_addr + handler_rel;
            int32_t expected_cls = (cls_off == 0) ? 0
                                   : (int32_t)((int32_t) cs + cls_off);
            bpvm_eh_push(tc, handler_pc, (int32_t) sp, (int32_t) bp,
                         (int32_t) cs, expected_cls);
            break;
        }
        case OP_TRY_END: {
            bpvm_eh_pop(tc);
            break;
        }
        case OP_THROW: {
            sp -= 8; bpref_t ref; ref.v = (uint64_t) bpvm_read_i64_be(mem + sp);   /* V4: excepción ref = handle 64b completo (gen) */
            /* V8 #806 (Eduardo, 7-nov: el throw «se empieza a ejecutar pero no acaba», y la excepción por la referencia
             * nula salta «dentro de la rutina que ejecuta el opCode throw») — un null no se lanza: el THROW falla aquí, como
             * un campo de un objeto null. El espejo, el 0x5D de miVM; y en una native, h_throw_ref. */
            if (bpref_is_null(ref)) BPVM_RT_THROW_TEXTO_DE(BPVM_CLASE_NULA, "referencia nula: throw de un objeto null");
            tc->pc = pc; tc->sp = sp; tc->bp = bp; tc->cs = cs;
            int caught = bpvm_eh_unwind(vm, tc, ref);
            if (!caught) {
                exit_status = BPVM_ERR_RUNTIME;
                if (yielded) *yielded = 1;
                /* tc ya marcado TERMINATED por eh_unwind. */
                goto done;
            }
            /* Recargar registros tras unwind. */
            pc = tc->pc; sp = tc->sp; bp = tc->bp; cs = tc->cs;
            break;
        }

        default: {
            /* #442 — SITUAR el PC, que solo no dice nada.
             *
             * Con varios modulos enlazados en un espacio comun, un PC absoluto
             * obliga a hacer a mano la aritmetica de las bases (`cb` de cada
             * modulo + sus tamanos) para saber siquiera EN CUAL revento. El
             * 27-ago eso costo buena parte de una tarde. Aqui esa cuenta la
             * hace quien la tiene delante.
             *
             * Y los bytes de alrededor, porque contestan la pregunta que viene
             * despues: si coinciden con el `.mod` en disco, el PC llego mal
             * (salto a sitio equivocado); si no coinciden, el codigo esta
             * PISADO — y son dos investigaciones distintas. */
            uint32_t bad = pc - 1;
            const char* mod = NULL; uint32_t off = 0;
            for (int mi = 0; mi < vm->module_count; mi++) {
                bpvm_module_t* m = &vm->modules[mi];
                if (bad >= m->cb && bad < m->cb + m->code_size) {
                    mod = m->name; off = bad - m->cb; break;
                }
            }
            if (mod) {
                bpvm_diag_urgente("[bpvm-c] opcode 0x%02X desconocido en PC %" PRIu32
                                  " = %s+%" PRIu32 "",
                                  op, bad, mod, off);
            } else {
                bpvm_diag_urgente("[bpvm-c] opcode 0x%02X desconocido en PC %" PRIu32
                                  " — FUERA del codigo de todo modulo cargado",
                                  op, bad);
            }
            /* Los 8 bytes de alrededor, para cotejar con el .mod en disco. */
            {
                uint32_t a = (bad >= 4u) ? bad - 4u : 0u;
                bpvm_diag_urgente("[bpvm-c]   bytes @%" PRIu32 ": %02X %02X %02X %02X "
                                  "[%02X] %02X %02X %02X", a,
                                  mem[a], mem[a+1], mem[a+2], mem[a+3],
                                  mem[bad], mem[bad+1], mem[bad+2], mem[bad+3]);
            }
            exit_status = BPVM_ERR_BAD_OPCODE;
            goto done;
        }
        }
    }

done:
    /* Persistir registros al ThreadContext. El status ya lo seteó cada
     * case (RUNNABLE si quantum, TERMINATED si HALT/THREAD_EXIT,
     * BLOCKED_* si yield builtin, RUNNING si nada — defensivo). */
    tc->pc = pc; tc->sp = sp; tc->bp = bp; tc->cs = cs;
    if (exit_status != BPVM_OK) {
        tc->status = BPVM_THREAD_TERMINATED;
        if (yielded) *yielded = 1;
    }
    /* V7/H7 #600 — un hilo que acaba a mitad de un `print` (una excepción al calcular una pieza): lo que
     * llevaba sale tal cual, sin salto, como salía antes. */
    if (tc->status == BPVM_THREAD_TERMINATED) {
        /* SÓLO PRUEBAS (test_cola, H12 2b): la ventana entre TERMINATED y su última línea, ensanchada (en la placa,
         * soltarla puede esperar a `io` con la cola llena) */
        if (bpvm_la_cola.ensayo_linea_ms > 0 && tc->linea_len) bpvm_platform_thread_sleep_ms(bpvm_la_cola.ensayo_linea_ms);
        bpvm_linea_vaciar(vm, tc);
    }
    return exit_status;
}
