/*
 * bpvm_opcodes.h — códigos de opcode estables.
 *
 * Generado MANUALMENTE a partir de docs/OPCODES.md. Si la spec cambia,
 * actualizar también este header. Idealmente sería generado, pero la
 * lista es estática.
 */
#ifndef BPVM_OPCODES_H
#define BPVM_OPCODES_H

/* 0x00..0x0F — núcleo */
#define OP_HALT            0x00
#define OP_PUSH            0x01
#define OP_ADD             0x02
#define OP_PRINT           0x03
#define OP_GET_GLOBAL      0x04
#define OP_SET_GLOBAL      0x05
#define OP_CALL_EXT        0x06
#define OP_CALL            0x07
#define OP_RET             0x08
#define OP_GET_LOCAL       0x09
#define OP_SET_LOCAL       0x0A
#define OP_EQ              0x0B
#define OP_LT              0x0C
#define OP_JUMP            0x0D
#define OP_JUMP_IF_FALSE   0x0E
#define OP_ENTER           0x0F

/* 0x10..0x1F */
#define OP_SUB             0x10
#define OP_MUL             0x11
#define OP_DIV             0x12
#define OP_MOD             0x13
#define OP_NEG             0x14
#define OP_AND             0x15
#define OP_OR              0x16
#define OP_NOT             0x17
#define OP_GT              0x18
#define OP_GE              0x19
#define OP_LE              0x1A
#define OP_NEQ             0x1B
#define OP_LEA_GLOBAL      0x1C
#define OP_NEWARRAY        0x1D
#define OP_ALOAD           0x1E
#define OP_ASTORE          0x1F

/* 0x20..0x2F */
#define OP_ALEN            0x20
#define OP_PRINT_CHAR      0x21
#define OP_PRINT_STRING    0x22
#define OP_LEA_LOCAL       0x23
#define OP_JUMP8           0x24
#define OP_JUMP16          0x25
#define OP_JUMP_IF_FALSE8  0x26
#define OP_JUMP_IF_FALSE16 0x27
#define OP_FPUSH           0x28
#define OP_FADD            0x29
#define OP_FSUB            0x2A
#define OP_FMUL            0x2B
#define OP_FDIV            0x2C
#define OP_FMOD            0x2D
#define OP_FNEG            0x2E
#define OP_FEQ             0x2F

/* 0x30..0x3F */
#define OP_FNEQ            0x30
#define OP_FLT             0x31
#define OP_FLE             0x32
#define OP_FGT             0x33
#define OP_FGE             0x34
#define OP_FPRINT          0x35
#define OP_I2F             0x36
#define OP_F2I             0x37
#define OP_NEWARRAY_I8     0x38
#define OP_NEWARRAY_I16    0x39
#define OP_ALOAD_I8        0x3A
#define OP_ALOAD_U8        0x3B
#define OP_ALOAD_I16       0x3C
#define OP_ALOAD_U16       0x3D
#define OP_ASTORE_I8       0x3E
#define OP_ASTORE_I16      0x3F

/* 0x40..0x4F */
#define OP_GET_GLOBAL_I8   0x40
#define OP_GET_GLOBAL_U8   0x41
#define OP_GET_GLOBAL_I16  0x42
#define OP_GET_GLOBAL_U16  0x43
#define OP_SET_GLOBAL_I8   0x44
#define OP_SET_GLOBAL_I16  0x45
#define OP_BAND            0x46
#define OP_BOR             0x47
#define OP_BXOR            0x48
#define OP_BNOT            0x49
#define OP_SHL             0x4A
#define OP_SHR_S           0x4B
#define OP_SHR_U           0x4C
#define OP_I32_TO_I8       0x4D
#define OP_I32_TO_U8       0x4E
#define OP_I32_TO_I16      0x4F

/* 0x50..0x5F */
#define OP_I32_TO_U16      0x50
#define OP_GC_COLLECT      0x51
#define OP_NEW_OBJECT      0x52
#define OP_GET_FIELD       0x53
#define OP_SET_FIELD       0x54
#define OP_INVOKE_VIRTUAL  0x55
#define OP_PRINT_NONL      0x56
#define OP_FPRINT_NONL     0x57
#define OP_PRINT_STR_NONL  0x58
#define OP_PRINT_NL        0x59
#define OP_CALL_BUILTIN    0x5A
#define OP_TRY_BEGIN       0x5B
#define OP_TRY_END         0x5C
#define OP_THROW           0x5D
#define OP_INSTANCEOF      0x5E
#define OP_FREE_REF        0x5F

/* 0x60..0x70 */
#define OP_SET_FIELD_OWNER 0x60
#define OP_PUSH_0          0x61
#define OP_PUSH_1          0x62
#define OP_PUSH_2          0x63
#define OP_PUSH_3          0x64
#define OP_PUSH_4          0x65
#define OP_PUSH_NEG1       0x66
#define OP_GET_LOCAL_S8    0x67
#define OP_SET_LOCAL_S8    0x68
#define OP_LEA_LOCAL_S8    0x69
#define OP_GET_GLOBAL_S8   0x6A
#define OP_SET_GLOBAL_S8   0x6B
#define OP_LEA_GLOBAL_S8   0x6C
/* 0x6F — H5.c: vuelta de un handler de EVENTO. Opcode-SENTINELA: NUNCA lo
 * emite el compilador. Vive en BPVM_SENTINEL_EVENT_RETURN_ADDR y se alcanza
 * cuando el handler que el scheduler inyectó hace RET (su saved_pc apunta
 * ahí). Tira el valor de retorno que la convención dejó en la pila y salta al
 * PC real, que la inyección guardó DEBAJO de los argumentos. Mismo patrón que
 * THREAD_EXIT (0x70) y NATIVE_RETURN (0xAA), pero éste va en las DOS VMs: el
 * drenaje de eventos es dual. */
#define OP_EVENT_RETURN    0x6F
#define OP_THREAD_EXIT     0x70

/* 0x71..0x90 — H1.2 (V2): long (i64). 8 bytes / 2 slots. */
#define OP_LPUSH           0x71
#define OP_LADD            0x72
#define OP_LSUB            0x73
#define OP_LMUL            0x74
#define OP_LDIV            0x75
#define OP_LMOD            0x76
#define OP_LNEG            0x77
#define OP_LBAND           0x78
#define OP_LBOR            0x79
#define OP_LBXOR           0x7A
#define OP_LBNOT           0x7B
#define OP_LSHL            0x7C
#define OP_LSHR_S          0x7D
#define OP_LSHR_U          0x7E
#define OP_LEQ             0x7F
#define OP_LNEQ            0x80
#define OP_LLT             0x81
#define OP_LLE             0x82
#define OP_LGT             0x83
#define OP_LGE             0x84
#define OP_LPRINT          0x85
#define OP_LPRINT_NONL     0x86
#define OP_I32_TO_I64      0x87
#define OP_I64_TO_I32      0x88
#define OP_GET_LOCAL_L     0x89
#define OP_SET_LOCAL_L     0x8A
#define OP_GET_GLOBAL_L    0x8B
#define OP_SET_GLOBAL_L    0x8C
#define OP_NEWARRAY_I64    0x8D
#define OP_ALOAD_I64       0x8E
#define OP_ASTORE_I64      0x8F
#define OP_LRET            0x90

/* 0x91..0xA7 — H1.3 (V2): double (f64). Aritmética + conversiones; el
 * almacenamiento de 8 bytes se reusa de long. */
#define OP_DPUSH           0x91
#define OP_DADD            0x92
#define OP_DSUB            0x93
#define OP_DMUL            0x94
#define OP_DDIV            0x95
#define OP_DMOD            0x96
#define OP_DNEG            0x97
#define OP_DEQ             0x98
#define OP_DNEQ            0x99
#define OP_DLT             0x9A
#define OP_DLE             0x9B
#define OP_DGT             0x9C
#define OP_DGE             0x9D
#define OP_DPRINT          0x9E
#define OP_DPRINT_NONL     0x9F
#define OP_I2D             0xA0
#define OP_D2I             0xA1
#define OP_L2D             0xA2
#define OP_D2L             0xA3
#define OP_F2D             0xA4
#define OP_D2F             0xA5
#define OP_L2F             0xA6
#define OP_F2L             0xA7

/* 0xA8..0xA9 — BUG-6 (V2): campos de instancia de 8 bytes (long/double).
 * slot(u8) = índice de slot de 4 bytes; el valor ocupa 2 slots consecutivos
 * en ref+4+slot*4. Aditivos sobre la VM congelada (no cambian el .mod). */
#define OP_GET_FIELD_LONG  0xA8
#define OP_SET_FIELD_LONG  0xA9

/* 0xAA — Puente native→BP (P-aot-call-bp, docs/AOT_CROSS_MODULE.md §8).
 * Opcode-SENTINELA: NUNCA lo emite el compilador en código de usuario. Vive
 * en una celda conocida (BPVM_SENTINEL_NATIVE_RETURN_ADDR) y se alcanza solo
 * cuando una función BP llamada vía bpvm_aot_call_bp_* hace RET: su saved_pc
 * falso apunta a esta celda, el dispatch encuentra OP_NATIVE_RETURN y rompe
 * el bucle de intérprete anidado para devolver el control al helper C. Mismo
 * patrón que THREAD_EXIT (0x70). Solo VM-C (el mundo AOT); la VM-Java
 * interpreta los cuerpos `function native` como BP normal. */
#define OP_NATIVE_RETURN   0xAA

/* 0xAB — BUG-2 (V2): TRY_BEGIN_EXT. Variante cross-module de TRY_BEGIN: el
 * operando es handler_rel:i32 + cls_off:i32 (en vez de i16). El cls_off lo
 * parchea el linker (eh_class_fixups) con la dirección CS-relative del
 * descriptor de la clase de excepción definida en OTRO módulo. Aditivo: el
 * TRY_BEGIN local (i16) NO cambia, así que los .mod existentes siguen válidos. */
#define OP_TRY_BEGIN_EXT   0xAB

/* 0xAC-0xAE — H7: operador potencia '^'. IPOW/LPOW: exponenciación por cuadrados
 * en i32/i64 (exacto; exponente < 0 -> RuntimeError). DPOW: exponente entero ->
 * cuadrados en f64 (parity-safe, incl. x^2 float); fraccionario -> exp(e*ln base).
 * Ids 0xAC-0xAE: libres en AMBAS VMs (0xAA=NATIVE_RETURN solo VM-C, 0xAB=TRY_EXT). */
#define OP_IPOW            0xAC
#define OP_LPOW            0xAD
#define OP_DPOW            0xAE

/* 0xAF — #389 (V5): la mitad DINÁMICA del estrechamiento de `Object`.
 * `Cosa(o)` / `string(o)` compilaban a NADA: el cast solo fijaba el tipo
 * estático, y si el objeto no era un `Cosa` el error aparecía después,
 * disfrazado (el 504 del despacho). CHECKCAST mira (sin consumir) la ref en
 * la cima: null pasa; si no, el bloque tiene que ser un OBJETO descendiente
 * de la clase destino — o, con cls_off==0 (centinela: en cs+0 empieza el
 * código, nunca hay un descriptor), una CADENA (ARRAY_I8). Si no cuadra,
 * RuntimeError atrapable cuyo mensaje NOMBRA el tipo esperado: el segundo
 * operando apunta al literal [u32 len][utf8] del nombre en la región de
 * datos. Operandos: cls_off:i16 + name_off:i16, cs-relativos. */
#define OP_CHECKCAST       0xAF

/* 0xB0 — #444: CHECKCAST_EXT. Variante cross-module de CHECKCAST, hermana de
 * TRY_BEGIN_EXT (0xAB) y con su MISMA maquinaria: el cls_off es i32 y se emite
 * a 0, y el enlazador lo parcha resolviendo el nombre CUALIFICADO de la clase
 * (subseccion §4.4 del .mod, la de eh-class fixups — que no tiene nada de
 * excepciones: parchea un i32 en una direccion de codigo).
 *
 * Por que hace falta: CHECKCAST busca el descriptor en la tabla de simbolos
 * LOCAL, y una clase importada no esta ahi (construirla si funciona, porque eso
 * va por el modulo de origen). Sin esto, `Collections.Integer(o)` —o sea el
 * downcast que exige usar `Object` de comodin con la stdlib— REVENTABA EL
 * COMPILADOR con una traza de Java.
 *
 * Operandos: cls_off i32 (parcheado) + name_off i16 (literal del mensaje,
 * cs-relativo, LOCAL: el texto del error es nuestro). 7 bytes.
 * A diferencia de CHECKCAST, cls_off == 0 NO es el centinela de cadena: una
 * cadena no vive en otro modulo, asi que `string(o)` sigue usando 0xAF. */
#define OP_CHECKCAST_EXT   0xB0

/* 0xB1-0xBB — V7/H2 (#523): ENLACE TARDIO, los opcodes _REF (MOD9).
 * Donde hoy el operando es un NUMERO que depende de otro modulo (ranura de
 * vtable, ranura de campo, descriptor ajeno) aqui va `idx u16`: la entrada de la
 * ext-table del modulo actual (la misma de CALL_EXT) que el enlazador rellena
 * UNA vez resolviendo la referencia simbolica (clase, miembro, firma con
 * retorno) de la subtabla 3.3 del .mod. Despues cada uno es identico a su
 * hermano sin _REF. Nada del codigo se parchea: vale para XIP. Quien los usa lo
 * dice la regla R2 (V7_IDEAS §H2.7): clases de otro modulo y clases ABIERTAS.
 * Misma numeracion que OpCode.java (compat.sh la compara). */
#define OP_INVOKE_VIRTUAL_REF  0xB1   /* idx u16, nargs u8 : slot = ext[idx] */
#define OP_GET_FIELD_REF       0xB2   /* idx u16           : slot = ext[idx], 4 B */
#define OP_SET_FIELD_REF       0xB3
#define OP_GET_FIELD_LONG_REF  0xB4   /* 8 B */
#define OP_SET_FIELD_LONG_REF  0xB5
#define OP_SET_FIELD_OWNER_REF 0xB6
#define OP_NEW_OBJECT_REF      0xB7   /* idx u16           : desc = ext[idx] (absoluto) */
#define OP_INSTANCEOF_REF      0xB8
#define OP_CHECKCAST_REF       0xB9   /* idx u16, name_off i16 (literal local del mensaje) */
#define OP_TRY_BEGIN_REF       0xBA   /* handler i32, idx u16 */
#define OP_PUSH_REF            0xBB   /* idx u16           : push i32 ext[idx] */
/* 0xBC — V7/H1 #19 (21-sep): array fijo como campo private de clase. ( obj -- addr ): la
 * direccion del campo `slot` dentro del objeto, como ref SIN TAG (identidad), para que
 * ALOAD/ASTORE/ALEN trabajen sobre el [len][elems] que vive en el objeto. Gemelo de LEA_LOCAL. */
#define OP_LEA_FIELD           0xBC   /* slot u8           : ( obj -- addr ) (clase cerrada) */
#define OP_LEA_FIELD_REF       0xBD   /* idx u16           : ( obj -- addr ), slot = ext[idx] (clase abierta) */
/* 0xBE — V7/H7 #607 (30-sep): el despacho virtual con la RANURA en la pila (arriba), no en el codigo: el setter
 * que Forms resuelve por nombre al cargar (Gui.bindMember). Antes lo llamaba ANIDADO un builtin
 * (__guiInvokeBySlot, el puente) y no podia ceder; asi es una llamada normal en el hilo. */
#define OP_INVOKE_SLOT         0xBE   /* numArgs u8        : ( this ...args slot -- ) */
/* 0xBF-0xC1 — V8 H7.3 (#756): LAS INTERFACES DE CLASE. La llamada por una interfaz lleva dos refs: la interfaz (su
 * bloque en la arena, que es su identidad) y el metodo (su posicion en la lista aplanada de la interfaz); la ranura la
 * da la tabla de esa interfaz en la clase del objeto (vm->ifaz_tabla), y desde ahi es INVOKE_VIRTUAL. `is` y la
 * conversion a una interfaz miran la lista de la clase del objeto. Espejo de OpCode.java. */
#define OP_INVOKE_IFAZ_REF     0xBF   /* idxI u16, idxM u16, numArgs u8 : ( this ...args -- ret ) */
#define OP_INSTANCEOF_IFAZ_REF 0xC0   /* idx u16           : ( obj -- int ) */
#define OP_CHECKCAST_IFAZ_REF  0xC1   /* idx u16, name_off i16 : ( obj -- obj ), si no, RuntimeError que nombra el tipo */
/* 0xC2-0xC3 — V8 H9.1 (#786): UN LITERAL DE CADENA. Hace lo mismo que LEA_GLOBAL, salvo en un modulo cargado por un
 * overlay: ahi crea el string en el heap, para que siga vivo cuando el modulo se descargue. Los dos tamaños, como
 * LEA_GLOBAL: un .mod mide lo mismo que antes. Espejo de OpCode.java. */
#define OP_LEA_STR             0xC2   /* soff i16 : ( -- ref ) */
#define OP_LEA_STR_S8          0xC3   /* soff i8  : ( -- ref ) */
/* 0xC4 — V9 #781: EL PREFIJO DE LOS DATOS LEJANOS, como el `wide` de la JVM. Delante de una instruccion que lleva el
 * desplazamiento de un DATO del modulo (las 19 de la marca «doff» de OPCODES.md), cada uno de sus desplazamientos de dato
 * va en 32 bits con signo, en vez de los 16 que solo llegan a 64 KB por debajo del CS. Lo pone el compilador, y solo
 * cuando un dato no llega. El par es UNA instruccion (el depurador, el cuanto). Espejo de OpCode.java. */
#define OP_WIDE                0xC4   /* prefijo : la instruccion de dato que sigue, con sus doff en i32 */

#endif /* BPVM_OPCODES_H */
