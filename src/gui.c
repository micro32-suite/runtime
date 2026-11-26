/*
 * gui.c — backend GUI de la VM-C, V3 / H4.
 *
 * H4.1: MODELO de comportamiento (espejo del GuiBackend de miVM). Cada widget BP
 * es un handle → nodo (type, text, w, h, align, dx, dy, parent, objptr). dump_tree
 * produce el MISMO texto byte-a-byte que miVM → paridad (sobre el árbol, no
 * píxeles). Es la espina dorsal; siempre presente con BPVM_GUI.
 *
 * H4.2: bajo BPVM_LVGL, además, cada op del modelo crea/actualiza su lv_obj
 * (render real con LVGL v9 + ventana SDL en host). El modelo sigue siendo la
 * fuente de verdad del dump_tree → la paridad NO depende de LVGL. Sin BPVM_LVGL
 * (build modelo-only / headless / arnés), todo lo de LVGL desaparece.
 *
 * V7/H6 G5.b (26-sep) — Y CON BPVM_GUI_PACK NO EXISTE: la GUI la pone entonces el pack (gui_pack.c son sus
 * trampolines, y este mismo fichero va DENTRO del pack, compilado con BPVM_EN_PACK). Es el espejo de la guarda
 * de gui_pack.c: los proyectos del STM32 compilan TODO src/, y sin las dos, con el pack las funciones bpvm_gui_*
 * estarían dos veces (chocó el 23-sep al revés; los demás builds listan sus ficheros).
 */
#if !defined(BPVM_GUI_PACK)
#include "bpvm_gui.h"
#include "bpvm_gui_host.h"   /* #813: bpvm_gui_get_screen_size, que sólo llama la ventana del PC */
#include "bpvm_fs.h"     /* lectura de PNG portable (host libc + device RAM-FS) */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "bpvm_alloc.h"   /* #339: reservas del nucleo con guardian */
#include "bpvm.h"       /* V6/#489: bpvm_diag — los descartes hacen ruido */

#ifdef BPVM_LVGL
#include "lvgl.h"
#include <stdint.h>     /* intptr_t (lvgl_click_cb) */
/* El backend de display (ventana/tick/cierre) lo provee la plataforma vía
 * bpvm_gui_disp_* — host = SDL (src/gui_display_sdl.c), micro = LTDC (port/).
 * Aquí no se toca SDL: el render de widgets es portable. */
#endif

/* V7/H6.b — los nodos del modelo son una PERILLA del build: 512 (≈ 96 KB) donde sobra la RAM, 256 en el pack
 * de LVGL para pantallas pequeñas (`GuiMini`, la C6: Eduardo, 25-sep, «256 parece un número razonable para una
 * pantalla tan pequeña»). Llena, la tabla lo DICE (#568): ver create_node. */
#ifndef GUI_MAX_NODES
#define GUI_MAX_NODES 512
#endif
#define GUI_SCREEN_W  480
#define GUI_SCREEN_H  320

/* Aspecto lógico del screen del MODELO (paridad con screenW/H de miVM): setRotation
 * con 90/270 lo intercambia — funcione antes o después de crear el screen, igual que
 * GuiBackend.setRotation en la VM Java.
 * H10: dejan de ser constantes de compilación. El micro simulado del IDE tiene que
 * poder decir "soy una DK2 de 480x320" o "soy una P4 de 1024x600", porque un layout
 * se ve distinto según la pantalla y ahí está media gracia de simular la placa. Los
 * #define siguen siendo el DEFAULT. */
static int g_screen_w0 = GUI_SCREEN_W;
static int g_screen_h0 = GUI_SCREEN_H;

/* Fija el tamaño del panel simulado. Sólo tiene efecto ANTES de crear el screen
 * (después, el display ya está montado a ese tamaño) → el host la llama al
 * arrancar, con lo que venga de la línea de comandos. */
static int g_screen_size_explicit = 0;   /* V6/P2.3: lo fijó el host/simulador → gana */
static int g_screen_size_resolved = 0;   /* ya se le preguntó al display (una vez) */

void bpvm_gui_set_screen_size(int w, int h) {
    if (w <= 0 || h <= 0) return;
    g_screen_w0 = w;
    g_screen_h0 = h;
    g_screen_size_explicit = 1;
}

/* #813 (11-nov) — el tamaño de la pantalla del modelo, ya girado. La ventana del PC (gui_display_sdl.c) mide siempre lo
 * que ella: cuando el programa gira la pantalla, la ventana gira con ella. Sólo la usa el PC (bpvm_gui_host.h); en el
 * pack de la GUI de las placas nadie la llama, y --gc-sections la quita. */
void bpvm_gui_get_screen_size(int* w, int* h) {
    if (w) *w = g_screen_w0;
    if (h) *h = g_screen_h0;
}

/* V6/P2.3 — decisión de Eduardo (4-sep-2026): *«la resolución ha de ser la que tenga
 * la pantalla, no hay otra. No tiene sentido que tenga más ni menos»*. Hasta aquí el
 * modelo se quedaba con el #define (480×320) en TODAS las placas y LVGL alineaba
 * contra el panel real: el `align` salía bien y el dump y `scr.width` mentían. Ahora,
 * la primera vez que hace falta el tamaño (crear el screen o rotar antes de crearlo),
 * el modelo se lo pregunta al display: en firmware el backend lo sabe (C6 240×240,
 * DK2 800×480, P4 lo que diga el ENV) y en host no (ventana → --screen= o default).
 * Un tamaño fijado explícitamente (host, simulador del IDE) gana siempre: así el
 * host puede decir «soy una C6» y el dump sale byte-idéntico al de la placa. */
static void resolve_screen_size(void) {
    if (g_screen_size_resolved) return;
    g_screen_size_resolved = 1;
#ifdef BPVM_LVGL
    if (!g_screen_size_explicit) {
        int w = 0, h = 0;
        if (bpvm_gui_disp_native_size(&w, &h) && w > 0 && h > 0) {
            g_screen_w0 = w;
            g_screen_h0 = h;
        }
    }
#endif
}

/* H7 — tope de series por chart (el modelo es estático por nodo; los puntos sí
 * son dinámicos). 8 sobra para un panel de sensores y no infla el nodo. */
#define GUI_CHART_MAX_SERIES 8

typedef struct {
    int         used;       /* 0 = libre/muerto */
    int         handle;
    const char* type;       /* "screen" | "panel" | "label" | "button" */
    int         parent;     /* handle del padre (0 = raíz) */
    int         w, h;       /* -1 = auto */
    int         x, y;       /* posición explícita (cuando pos_set) */
    int         pos_set;    /* 1 → x,y mandan; 0 → align manda */
    int         align, dx, dy;
    int         scroll;     /* ScrollDir: 0=NONE 1=HOR 2=VER 3=BOTH (default NONE) */
    int         has_value;  /* 1 en value-widgets (checkbox, switch, slider, bar, ...) */
    int         value;      /* estado del value-widget (checkbox/switch: 0/1; slider/bar: entero) */
    int         rmin, rmax; /* rango de value-widgets enteros (clamp); default 0..100 */
    int         trows, tcols; /* table: dimensiones de la rejilla */
    char**      cells;      /* table: celdas row-major (trows*tcols), cada una malloc o NULL */
    /* H7 — chart: el MODELO vive aquí (lo usa el dump y el host sin LVGL); el
     * eje Y reusa rmin/rmax. cpoints = muestras por serie; cnser = nº de series;
     * cdata = matriz [serie][punto] plana (malloc, cnser*cpoints). */
    int         cpoints, cnser, ctype;
    int*        cdata;
    int         cser_rgb[GUI_CHART_MAX_SERIES];
    int         img_asset;  /* imageview: id del asset Image asignado (0 = ninguno) */
    int         rendered_version; /* imageview: versión del asset ya renderizada (version-stamp) */
    int         reloads;    /* imageview: nº de recargas reales (prueba la optimización) */
    int         font_size;  /* tamaño de fuente en px (0 = por defecto); el dump lo refleja */
    int         readonly;   /* textarea: solo lectura (sin cursor, no editable) */
    char*       text;       /* malloc; NULL/"" = sin texto */
    uint32_t    objptr;     /* objeto BP dueño (bind_click), 0 = ninguno */
#ifdef BPVM_LVGL
    lv_obj_t*   lv;         /* widget LVGL asociado (NULL si aún sin crear) */
    lv_chart_series_t* cser_lv[GUI_CHART_MAX_SERIES];  /* H7: índice BP → serie LVGL */
#endif
} gui_node;

static gui_node g_nodes[GUI_MAX_NODES];
static int      g_node_count = 0;
static int      g_screen = 0;
static int      g_next_handle = 1;

/* Cola circular de eventos {objptr, kind}: la alimentan __guiClick/__guiChange
 * (sintéticos) y, bajo LVGL, los callbacks reales; la drena el bombeo de GUI_RUN.
 * kind: 0=CLICK 1=CHANGE (paridad con GuiBackend.KIND_* de miVM). */
static uint32_t g_ev_obj[GUI_MAX_NODES];
static int      g_ev_kind[GUI_MAX_NODES];
static int      g_ev_head = 0, g_ev_tail = 0;
/* V6/#489 — los que NO cupieron. Un evento de entrada perdido en silencio es
 * de los que cuesta una tarde encontrar, asi que se cuentan y se dicen. */
static uint32_t g_ev_perdidos = 0;

/* Registro de assets Image (bitmap cargado de archivo). NO son nodos: viven
 * aparte y se comparten entre ImageView. En host el modelo solo guarda ruta +
 * dimensiones (del header PNG); el decode real (lodepng) es del device. */
#define GUI_MAX_IMAGES 64
typedef struct {
    int   used;
    char* path;     /* malloc; NULL/"" = sin ruta */
    int   w, h;     /* dimensiones intrínsecas del PNG (0 si no cargado) */
    int   loaded;
    int   version;  /* sube en cada load_file: el ImageView recarga si cambió */
#ifdef BPVM_LVGL
    uint8_t*       png_data;  /* fichero PNG completo en RAM (malloc) para el decoder */
    lv_image_dsc_t dsc;       /* descriptor LVGL (src VARIABLE) → lv_image_set_src */
#endif
} gui_image;
static gui_image g_images[GUI_MAX_IMAGES];
static int       g_image_count = 0;

static gui_image* image_for(int id) {
    if (id <= 0 || id > g_image_count) return NULL;
    gui_image* a = &g_images[id - 1];
    return a->used ? a : NULL;
}

static gui_node* node_for(int handle) {
    if (handle <= 0) return NULL;
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].used && g_nodes[i].handle == handle) return &g_nodes[i];
    return NULL;
}

/* ¿es `parent` un contenedor vivo? Un widget (todo lo que no sea la pantalla
 * raíz) se crea SIEMPRE bajo un contenedor existente; crear con un handle
 * 0/no-vivo es el error "widget sin contenedor" que lanza el builtin. La misma
 * regla y el mismo mensaje viven en miVM (GuiBackend) -> paridad. */
int bpvm_gui_parent_alive(int parent) {
    return node_for(parent) != NULL;
}

/* V6/G2 — LA TABLA REUTILIZA RANURAS, Y JAMAS NUMEROS DE HANDLE.
 *
 * Antes era `g_nodes[g_node_count++]` a secas: `delete` marcaba used=0 y el hueco
 * no se recuperaba nunca, asi que la tabla de 512 SOLO CRECIA dentro de un RUN. Un
 * programa que abra y cierre pantallas moria a las ~500 creaciones con «no se puede
 * crear un widget sin un contenedor valido» — la muerte que #352 arreglo ENTRE
 * ejecuciones, pero dentro de una.
 *
 * 🔒 INVARIANTE: se reutiliza la RANURA, nunca el HANDLE. `g_next_handle++` es
 * monotono y `node_for` BUSCA por handle (no indexa), asi que un handle viejo en
 * manos de un wrapper BP rancio nunca casa con un nodo vivo: identidad ≠ posicion,
 * el mismo principio que los handles con generacion de V4. Eso es lo que hace
 * seguro reutilizar ranuras. Que nadie «optimice» node_for a un indice. */
static int create_node(const char* type, int parent) {
    gui_node* n = NULL;
    for (int i = 0; i < g_node_count; i++)
        if (!g_nodes[i].used) { n = &g_nodes[i]; break; }
    if (!n) {
        /* #568 — LLENA: hasta el 25-sep devolvía 0, el builtin lo metía en la pila como un handle más y el
         * widget simplemente no aparecía, sin una palabra. Ahora devuelve la capacidad EN NEGATIVO (ningún
         * handle lo es: node_for rechaza <= 0) y el builtin lanza «Gui: no caben mas widgets: esta GUI tiene
         * sitio para N». Así el número viaja sin una función nueva en la frontera con el pack (bpvm_gui.h). */
        if (g_node_count >= GUI_MAX_NODES) return -GUI_MAX_NODES;
        n = &g_nodes[g_node_count++];
    }
    /* A cero ENTERO: una ranura reutilizada trae rancios los campos que las lineas
     * de abajo no tocan (ctype, cser_rgb, cser_lv...). */
    memset(n, 0, sizeof *n);
    n->used = 1; n->handle = g_next_handle++; n->type = type; n->parent = parent;
    n->w = -1; n->h = -1; n->x = 0; n->y = 0; n->pos_set = 0;
    n->align = 0; n->dx = 0; n->dy = 0; n->scroll = 0;
    n->has_value = 0; n->value = 0; n->rmin = 0; n->rmax = 100;
    n->trows = 0; n->tcols = 0; n->cells = NULL;
    n->img_asset = 0; n->rendered_version = 0; n->reloads = 0;
    n->font_size = 0; n->readonly = 0;
    n->text = NULL; n->objptr = 0;
#ifdef BPVM_LVGL
    n->lv = NULL;
#endif
    return n->handle;
}

/* ===================== Render LVGL (solo BPVM_LVGL) ===================== */
#ifdef BPVM_LVGL

/* Nuestro Gui.Align (0..8) → constante LVGL (por NOMBRE; el orden numérico de
 * LV_ALIGN_* difiere del nuestro). */
static const lv_align_t ALIGN_MAP[9] = {
    LV_ALIGN_TOP_LEFT,    LV_ALIGN_TOP_MID,    LV_ALIGN_TOP_RIGHT,
    LV_ALIGN_LEFT_MID,    LV_ALIGN_CENTER,     LV_ALIGN_RIGHT_MID,
    LV_ALIGN_BOTTOM_LEFT, LV_ALIGN_BOTTOM_MID, LV_ALIGN_BOTTOM_RIGHT
};

static int g_lvgl_inited = 0;

static void lvgl_ensure_init(void) {
    if (g_lvgl_inited) return;
    g_lvgl_inited = 1;
    lv_init();                                       /* core LVGL (portable) */
    lv_lodepng_init();                               /* decoder PNG (image / Gui.Image) */
    bpvm_gui_disp_init(g_screen_w0, g_screen_h0);    /* tick + display + input (plataforma) */
}

/* Callback de clic LVGL: encola el objptr del objeto BP dueño (user_data). NO
 * ejecuta BP — eso lo hace el worker en GUI_RUN (modelo de interrupción). */
static void lvgl_click_cb(lv_event_t* e) {
    uint32_t objptr = (uint32_t) (intptr_t) lv_event_get_user_data(e);
    bpvm_gui_inject_click(objptr);
}

/* Callback de cambio de valor (checkbox/slider/...): refleja el estado del
 * widget en el modelo (n->value) y encola un CHANGE. Solo la interacción del
 * usuario lo dispara; los cambios programáticos (lv_obj_add_state desde
 * set_checked) NO emiten VALUE_CHANGED en LVGL — igual que la supresión de
 * miVM, así onChange se comporta idéntico en las dos VMs. */
static void lvgl_change_cb(lv_event_t* e) {
    uint32_t objptr = (uint32_t) (intptr_t) lv_event_get_user_data(e);
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].used && g_nodes[i].objptr == objptr && g_nodes[i].lv) {
            if (strcmp(g_nodes[i].type, "slider") == 0)
                g_nodes[i].value = lv_slider_get_value(g_nodes[i].lv);
            else if (strcmp(g_nodes[i].type, "spinbox") == 0)
                g_nodes[i].value = lv_spinbox_get_value(g_nodes[i].lv);
            else if (strcmp(g_nodes[i].type, "dropdown") == 0)
                g_nodes[i].value = (int) lv_dropdown_get_selected(g_nodes[i].lv);
            else if (strcmp(g_nodes[i].type, "textarea") == 0) {
                const char* t = lv_textarea_get_text(g_nodes[i].lv);   /* refleja el contenido en el modelo */
                bpvm_free(g_nodes[i].text); g_nodes[i].text = NULL;
                if (t) { size_t L = strlen(t); g_nodes[i].text = (char*) bpvm_malloc(L + 1); if (g_nodes[i].text) memcpy(g_nodes[i].text, t, L + 1); }
            }
            else if (strcmp(g_nodes[i].type, "tabview") == 0)
                g_nodes[i].value = (int) lv_tabview_get_tab_active(g_nodes[i].lv);
            else  /* checkbox, toggle: estado CHECKED (0/1) */
                g_nodes[i].value = lv_obj_has_state(g_nodes[i].lv, LV_STATE_CHECKED) ? 1 : 0;
            break;
        }
    bpvm_gui_inject_change(objptr);
}

/* Click en un botón de un lv_list: fija el índice seleccionado en el modelo de la
 * LISTA (user_data = objptr de la lista) y encola un CHANGE sobre ella. */
static void lvgl_list_btn_cb(lv_event_t* e) {
    uint32_t list_objptr = (uint32_t) (intptr_t) lv_event_get_user_data(e);
    lv_obj_t* btn = (lv_obj_t*) lv_event_get_target(e);
    int idx = (int) lv_obj_get_index(btn);
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].used && g_nodes[i].objptr == list_objptr) {
            g_nodes[i].value = idx;
            /* msgbox: pulsar un botón del footer CIERRA el diálogo (UX estándar;
             * el onChange ya recibió 'result' = idx). La LISTA no se cierra: ahí
             * el clic es selección de ítem. close_async = borrado diferido, seguro
             * desde el propio callback del botón (que se destruye con el msgbox). */
            if (strcmp(g_nodes[i].type, "msgbox") == 0 && g_nodes[i].lv) {
                lv_msgbox_close_async(g_nodes[i].lv);
                g_nodes[i].lv = NULL;
            }
            break;
        }
    bpvm_gui_inject_change(list_objptr);
}

static lv_obj_t* parent_lv(int parent) {
    gui_node* p = node_for(parent);
    if (p && p->lv) return p->lv;
    return lv_screen_active();
}

/* V9 #909 — NADA SE DESPLAZA SI EL PROGRAMA NO LO PIDE (Eduardo, 25-nov: «los scrolls es responsabilidad del programador
 * autorizarlos o no. En general en un dispositivo no son muy prácticos»). En LVGL es al revés: todo nace desplazable, con sus
 * barras, y un panel en el que algo no cabía se desplazaba con el dedo aunque su scrollDir dijera NONE. La pantalla, un panel
 * (la ventana de un formulario lo es) y la página de una pestaña nacen con lo que dice el suyo, NONE; la lista, el campo de
 * texto y la tabla conservan su desplazamiento, que es parte de lo que son. */
static void aplica_desplazamiento(gui_node* n) {
    if (!n || !n->lv) return;
    lv_dir_t d = (n->scroll == 1) ? LV_DIR_HOR : (n->scroll == 2) ? LV_DIR_VER
               : (n->scroll == 3) ? LV_DIR_ALL : LV_DIR_NONE;
    lv_obj_set_scroll_dir(n->lv, d);
    lv_obj_set_scrollbar_mode(n->lv, n->scroll != 0 ? LV_SCROLLBAR_MODE_AUTO : LV_SCROLLBAR_MODE_OFF);
}

/* Mapea px → fuente Montserrat disponible (catálogo de lv_conf.h). Sin match
 * exacto → la default (14). El catálogo lo decide BPVM_FUENTE_MAX_PX (lv_conf.h),
 * la misma perilla que enciende las fuentes allí.
 *
 * V7/H6.b — y una fuente MAYOR que la mayor del pack (pedir 48 en `GuiMini`, que llega
 * a 24) no cae a la de 14 en silencio: se usa la mayor que hay y se dice una vez por
 * programa (bpvm_gui_reset rearma el aviso). */
#if   BPVM_FUENTE_MAX_PX >= 48
# define FUENTE_MAYOR_PX 48
#elif BPVM_FUENTE_MAX_PX >= 40
# define FUENTE_MAYOR_PX 40
#elif BPVM_FUENTE_MAX_PX >= 36
# define FUENTE_MAYOR_PX 36
#elif BPVM_FUENTE_MAX_PX >= 32
# define FUENTE_MAYOR_PX 32
#elif BPVM_FUENTE_MAX_PX >= 28
# define FUENTE_MAYOR_PX 28
#else
# define FUENTE_MAYOR_PX 24
#endif
#define FUENTE_DE_(px)  lv_font_montserrat_##px
#define FUENTE_DE(px)   FUENTE_DE_(px)
static int s_fuente_avisada = 0;
static const lv_font_t* font_for_px(int px) {
    switch (px) {
        case 12: return &lv_font_montserrat_12;
        case 14: return &lv_font_montserrat_14;
        case 16: return &lv_font_montserrat_16;
        case 18: return &lv_font_montserrat_18;
        case 20: return &lv_font_montserrat_20;
        case 24: return &lv_font_montserrat_24;
#if FUENTE_MAYOR_PX >= 28
        case 28: return &lv_font_montserrat_28;
#endif
#if FUENTE_MAYOR_PX >= 32
        case 32: return &lv_font_montserrat_32;
#endif
#if FUENTE_MAYOR_PX >= 36
        case 36: return &lv_font_montserrat_36;
#endif
#if FUENTE_MAYOR_PX >= 40
        case 40: return &lv_font_montserrat_40;
#endif
#if FUENTE_MAYOR_PX >= 48
        case 48: return &lv_font_montserrat_48;
#endif
        default: break;
    }
    if (px > FUENTE_MAYOR_PX) {
        if (!s_fuente_avisada) {
            s_fuente_avisada = 1;
            bpvm_diag("[gui] la fuente de %d px no esta en esta GUI (llega hasta %d): se usa la de %d",
                      px, FUENTE_MAYOR_PX, FUENTE_MAYOR_PX);
        }
        return &FUENTE_DE(FUENTE_MAYOR_PX);
    }
    return &lv_font_montserrat_14;
}

uint32_t bpvm_gui_lvgl_pump(void)    { return bpvm_gui_disp_pump(); }
int  bpvm_gui_lvgl_window_open(void) { return g_lvgl_inited && bpvm_gui_disp_is_open(); }

#endif /* BPVM_LVGL */

/* ===================== API del modelo (siempre) ======================= */

/* V7/H6 — con gui.c dentro de la imagen (o del pack) la GUI siempre está. */
int  bpvm_gui_disponible(const char** motivo) { if (motivo) *motivo = ""; return 1; }
void bpvm_gui_dump_free(char* p) { bpvm_free(p); }

int bpvm_gui_screen_active(void) {
    if (g_screen != 0) return g_screen;
    resolve_screen_size();               /* V6/P2.3: el screen mide lo que mide el panel */
    int h = create_node("screen", 0);
    if (h < 0) return h;                 /* #568: sin sitio (no pasa: la pantalla es el primer nodo) */
    gui_node* n = node_for(h);
    if (n) { n->w = g_screen_w0; n->h = g_screen_h0; }
    g_screen = h;
#ifdef BPVM_LVGL
    lvgl_ensure_init();
    if (n) { n->lv = lv_screen_active(); aplica_desplazamiento(n); }   /* #909 */
#endif
    return h;
}

/* Orientación del display: 0/90/180/270 (grados); otros valores se IGNORAN (misma
 * regla que miVM → paridad). El giro real lo hace el display (costura disp_set_rotation:
 * en las placas, el panel, que gira el dibujo en su flush, y el táctil se transforma solo
 * en lv_indev; en el PC, #813, no gira nada: la ventana toma el tamaño del modelo, como
 * en la VM-Java). El MODELO solo refleja el aspecto en el screen. */
static int g_rotation = 0;

void bpvm_gui_set_rotation(int deg) {
    if (deg != 0 && deg != 90 && deg != 180 && deg != 270) return;
    resolve_screen_size();               /* V6/P2.3: rotar ANTES del screen también parte del panel */
    int was90 = (g_rotation == 90 || g_rotation == 270);
    int is90  = (deg == 90  || deg == 270);
    g_rotation = deg;
    if (was90 != is90) {
        int t = g_screen_w0; g_screen_w0 = g_screen_h0; g_screen_h0 = t;
        gui_node* n = (g_screen != 0) ? node_for(g_screen) : NULL;
        if (n) { n->w = g_screen_w0; n->h = g_screen_h0; }
    }
#ifdef BPVM_LVGL
    lvgl_ensure_init();                  /* rotar implica display: init si aún no lo está */
    bpvm_gui_disp_set_rotation(deg);
#endif
}

int bpvm_gui_create_obj(int parent) {
    int h = create_node("panel", parent);
#ifdef BPVM_LVGL
    gui_node* n = node_for(h); if (n) { n->lv = lv_obj_create(parent_lv(parent)); aplica_desplazamiento(n); }   /* #909 */
#endif
    return h;
}
int bpvm_gui_create_label(int parent) {
    int h = create_node("label", parent);
#ifdef BPVM_LVGL
    gui_node* n = node_for(h); if (n) n->lv = lv_label_create(parent_lv(parent));
#endif
    return h;
}
int bpvm_gui_create_button(int parent) {
    int h = create_node("button", parent);
#ifdef BPVM_LVGL
    gui_node* n = node_for(h); if (n) n->lv = lv_button_create(parent_lv(parent));
#endif
    return h;
}
int bpvm_gui_create_checkbox(int parent) {
    int h = create_node("checkbox", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;
#ifdef BPVM_LVGL
    if (n) n->lv = lv_checkbox_create(parent_lv(parent));
#endif
    return h;
}
int bpvm_gui_create_switch(int parent) {
    int h = create_node("toggle", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;
#ifdef BPVM_LVGL
    if (n) n->lv = lv_switch_create(parent_lv(parent));
#endif
    return h;
}
int bpvm_gui_create_slider(int parent) {
    int h = create_node("slider", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;
#ifdef BPVM_LVGL
    if (n) { n->lv = lv_slider_create(parent_lv(parent)); lv_slider_set_range(n->lv, n->rmin, n->rmax); }
#endif
    return h;
}
int bpvm_gui_create_bar(int parent) {
    int h = create_node("bar", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;
#ifdef BPVM_LVGL
    if (n) { n->lv = lv_bar_create(parent_lv(parent)); lv_bar_set_range(n->lv, n->rmin, n->rmax); }
#endif
    return h;
}
int bpvm_gui_create_spinbox(int parent) {
    int h = create_node("spinbox", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;
#ifdef BPVM_LVGL
    if (n) { n->lv = lv_spinbox_create(parent_lv(parent)); lv_spinbox_set_range(n->lv, n->rmin, n->rmax); }
#endif
    return h;
}
int bpvm_gui_create_led(int parent) {
    int h = create_node("led", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;
#ifdef BPVM_LVGL
    if (n) {
        n->lv = lv_led_create(parent_lv(parent));
        /* lv_led pinta un "glow" (shadow escalado por el brillo, ver lv_led.c);
         * shadow_width=0 en el estilo lo anula (0*brillo=0) → LED de borde nítido. */
        lv_obj_set_style_shadow_width(n->lv, 0, 0);
    }
#endif
    return h;
}
int bpvm_gui_create_dropdown(int parent) {
    int h = create_node("dropdown", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;   /* value = índice seleccionado */
#ifdef BPVM_LVGL
    if (n) n->lv = lv_dropdown_create(parent_lv(parent));
#endif
    return h;
}
int bpvm_gui_create_textarea(int parent) {
    int h = create_node("textarea", parent);   /* texto editable: NO value-widget (sin val=) */
#ifdef BPVM_LVGL
    gui_node* n = node_for(h); if (n) n->lv = lv_textarea_create(parent_lv(parent));
#endif
    return h;
}
int bpvm_gui_create_list(int parent) {
    int h = create_node("list", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;   /* value = índice seleccionado */
#ifdef BPVM_LVGL
    if (n) n->lv = lv_list_create(parent_lv(parent));
#endif
    return h;
}
int bpvm_gui_create_keyboard(int parent) {
    int h = create_node("keyboard", parent);   /* sin estado en el modelo (se ata a un textarea) */
#ifdef BPVM_LVGL
    gui_node* n = node_for(h); if (n) n->lv = lv_keyboard_create(parent_lv(parent));
#endif
    return h;
}
void bpvm_gui_keyboard_set_textarea(int handle, int ta_handle) {
#ifdef BPVM_LVGL
    gui_node* n = node_for(handle); gui_node* ta = node_for(ta_handle);
    if (n && n->lv && ta && ta->lv) lv_keyboard_set_textarea(n->lv, ta->lv);
#else
    (void) handle; (void) ta_handle;   /* render-only: el teclado físico edita el textarea */
#endif
}
int bpvm_gui_create_msgbox(int parent) {
    int h = create_node("msgbox", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;   /* value = botón pulsado */
#ifdef BPVM_LVGL
    if (n) n->lv = lv_msgbox_create(parent_lv(parent));
#endif
    return h;
}
int bpvm_gui_create_tabview(int parent) {
    int h = create_node("tabview", parent);
    gui_node* n = node_for(h); if (n) n->has_value = 1;   /* value = pestaña activa */
#ifdef BPVM_LVGL
    if (n) n->lv = lv_tabview_create(parent_lv(parent));
#endif
    return h;
}
/* añade una pestaña; la página es un nodo hijo (nombre en text) cuyo handle se
 * devuelve para envolverlo en un TabPage (BP) y usarlo como parent. */
int bpvm_gui_tabview_add_tab(int handle, const char* name) {
    int h = create_node("tabpage", handle);
    gui_node* n = node_for(h); if (!n) return h;
    if (name) { size_t L = strlen(name); n->text = (char*) bpvm_malloc(L + 1); if (n->text) memcpy(n->text, name, L + 1); }
#ifdef BPVM_LVGL
    gui_node* tv = node_for(handle);
    if (tv && tv->lv) { n->lv = lv_tabview_add_tab(tv->lv, name ? name : ""); aplica_desplazamiento(n); }   /* #909 */
#endif
    return h;
}
/* ---- Table — rejilla de celdas de texto (filas×columnas). ---- */
int bpvm_gui_create_table(int parent) {
    int h = create_node("table", parent);
#ifdef BPVM_LVGL
    gui_node* n = node_for(h); if (n) n->lv = lv_table_create(parent_lv(parent));
#endif
    return h;
}
void bpvm_gui_table_set_grid(int handle, int rows, int cols) {
    gui_node* n = node_for(handle); if (!n) return;
    if (rows < 0) rows = 0;
    if (cols < 0) cols = 0;
    int total = rows * cols; if (total < 1) total = 1;
    char** nc = (char**) bpvm_calloc((size_t) total, sizeof(char*));
    if (!nc) return;
    if (n->cells) {   /* conserva las celdas que sigan en rango y libera el resto */
        for (int r = 0; r < n->trows; r++) {
            for (int c = 0; c < n->tcols; c++) {
                char* old = n->cells[r * n->tcols + c];
                if (r < rows && c < cols) nc[r * cols + c] = old;
                else bpvm_free(old);
            }
        }
        bpvm_free(n->cells);
    }
    n->trows = rows; n->tcols = cols; n->cells = nc;
#ifdef BPVM_LVGL
    if (n->lv) { lv_table_set_row_cnt(n->lv, rows); lv_table_set_col_cnt(n->lv, cols); }
#endif
}
void bpvm_gui_table_set_cell(int handle, int row, int col, const char* text) {
    gui_node* n = node_for(handle); if (!n || !n->cells) return;
    if (row < 0 || row >= n->trows || col < 0 || col >= n->tcols) return;
    int idx = row * n->tcols + col;
    bpvm_free(n->cells[idx]);
    size_t L = text ? strlen(text) : 0;
    n->cells[idx] = (char*) bpvm_malloc(L + 1);
    if (n->cells[idx]) { if (text) memcpy(n->cells[idx], text, L); n->cells[idx][L] = '\0'; }
#ifdef BPVM_LVGL
    if (n->lv) lv_table_set_cell_value(n->lv, row, col, text ? text : "");
#endif
}
const char* bpvm_gui_table_get_cell(int handle, int row, int col) {
    gui_node* n = node_for(handle); if (!n || !n->cells) return "";
    if (row < 0 || row >= n->trows || col < 0 || col >= n->tcols) return "";
    const char* s = n->cells[row * n->tcols + col];
    return s ? s : "";
}
/* ---- Image — asset (bitmap) separado del control que lo muestra. ---- */
int bpvm_gui_image_new(void) {
    if (g_image_count >= GUI_MAX_IMAGES) return 0;
    int id = g_image_count + 1;          /* id 1-based = índice+1 */
    gui_image* a = &g_images[g_image_count++];
    a->used = 1; a->path = NULL; a->w = 0; a->h = 0; a->loaded = 0; a->version = 0;
#ifdef BPVM_LVGL
    a->png_data = NULL;
    lv_memzero(&a->dsc, sizeof(a->dsc));
#endif
    return id;
}
/* Carga un PNG: saca width/height del header IHDR (sin decoder). Devuelve 1 si
 * la cabecera PNG es válida, 0 si no (no encontrado / no es PNG). */
int bpvm_gui_image_load_file(int id, const char* path) {
    gui_image* a = image_for(id); if (!a) return 0;
    bpvm_free(a->path);
    size_t L = path ? strlen(path) : 0;
    a->path = (char*) bpvm_malloc(L + 1);
    if (a->path) { if (path) memcpy(a->path, path, L); a->path[L] = '\0'; }
    a->w = 0; a->h = 0; a->loaded = 0;
    /* H19-F1 — resuelve relativo al base-dir del proyecto (si lo hay), luego
     * cwd/literal, luego /app (modo plano). Los absolutos no se tocan. El dump
     * guarda la ruta pedida (path), no la resuelta. */
    char alt[300];
    const char* rpath = bpvm_fs_resolve(path ? path : "", alt, sizeof(alt));
    /* Lee el header por el FS facade (portable): en host = libc, en placa = RAM-FS.
     * Solo el IHDR (24 bytes) para sacar dimensiones; el decode de píxeles (lodepng)
     * es aparte. */
    unsigned char b[24];
    long n = bpvm_fs_read(rpath, b, sizeof(b));
    if (n >= 24
        && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G'
        && b[4] == 0x0D && b[5] == 0x0A && b[6] == 0x1A && b[7] == 0x0A) {
        a->w = (int) (((uint32_t) b[16] << 24) | ((uint32_t) b[17] << 16)
                    | ((uint32_t) b[18] << 8)  |  (uint32_t) b[19]);
        a->h = (int) (((uint32_t) b[20] << 24) | ((uint32_t) b[21] << 16)
                    | ((uint32_t) b[22] << 8)  |  (uint32_t) b[23]);
        a->loaded = 1;
    }
#ifdef BPVM_LVGL
    /* Para renderizar: lee el PNG ENTERO a RAM y monta un lv_image_dsc_t (src
     * VARIABLE) que el decoder lodepng decodifica al asignarlo con set_src. */
    bpvm_free(a->png_data); a->png_data = NULL;
    lv_memzero(&a->dsc, sizeof(a->dsc));
    if (a->loaded) {
        uint32_t sz = 0;
        if (bpvm_fs_stat(rpath, &sz) == 0 && sz > 0
            && (a->png_data = (uint8_t*) bpvm_malloc(sz)) != NULL
            && bpvm_fs_read(rpath, a->png_data, sz) == (long) sz) {
            a->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            a->dsc.header.cf    = LV_COLOR_FORMAT_RAW;   /* encoded: el decoder resuelve el formato real */
            a->dsc.header.w     = (uint32_t) a->w;
            a->dsc.header.h     = (uint32_t) a->h;
            a->dsc.data         = a->png_data;
            a->dsc.data_size    = sz;
        } else {
            bpvm_free(a->png_data); a->png_data = NULL;
            a->loaded = 0;   /* no se pudo leer entero → no renderizable */
        }
    }
#endif
    a->version++;   /* (re)carga: el asset cambió → los ImageView lo recargarán */
    return a->loaded;
}
int bpvm_gui_image_width(int id)  { gui_image* a = image_for(id); return a ? a->w : 0; }
int bpvm_gui_image_height(int id) { gui_image* a = image_for(id); return a ? a->h : 0; }
int bpvm_gui_create_imageview(int parent) {
    int h = create_node("imageview", parent);
#ifdef BPVM_LVGL
    gui_node* n = node_for(h); if (n) n->lv = lv_image_create(parent_lv(parent));
#endif
    return h;
}
void bpvm_gui_imageview_set_image(int view, int img) {
    gui_node* n = node_for(view); if (!n) return;
    if (n->img_asset != img) {   /* cambia de imagen → forzar recarga en el próximo refresh */
        n->img_asset = img;
        n->rendered_version = 0;
    }
    /* El src real LVGL (lv_image_set_src con un lv_image_dsc_t decodificado por
     * lodepng) es trabajo del lote de dispositivo; en host el modelo (img_asset)
     * es la verdad del dump. */
}
/* refresh: recarga solo si el asset cambió desde la última vez (version-stamp).
 * Si no cambió, no hace nada (no re-decodifica). reloads cuenta las recargas
 * reales — es el observable que prueba la optimización en el dump. */
void bpvm_gui_imageview_refresh(int view) {
    gui_node* n = node_for(view); if (!n) return;
    gui_image* a = image_for(n->img_asset);
    int cur = a ? a->version : 0;
    if (cur != n->rendered_version) {
        n->rendered_version = cur;
        n->reloads++;
#ifdef BPVM_LVGL
        /* recarga real: el decoder lodepng decodifica el PNG del descriptor. */
        if (n->lv && a && a->loaded) lv_image_set_src(n->lv, &a->dsc);
#endif
    }
}
/* ---- Fuente: tamaño de texto por componente (catálogo). El modelo guarda el px
 *      pedido (lo refleja el dump); bajo LVGL aplica la fuente del catálogo. ---- */
void bpvm_gui_set_font_size(int handle, int px) {
    gui_node* n = node_for(handle); if (!n) return;
    n->font_size = px;
#ifdef BPVM_LVGL
    if (n->lv && px > 0) lv_obj_set_style_text_font(n->lv, font_for_px(px), 0);
#endif
}
int bpvm_gui_get_font_size(int handle) {
    gui_node* n = node_for(handle);
    return n ? n->font_size : 0;
}
/* ---- Textarea read-only: sin cursor, no editable (display de solo lectura). ---- */
void bpvm_gui_textarea_set_readonly(int handle, int ro) {
    gui_node* n = node_for(handle); if (!n) return;
    n->readonly = ro ? 1 : 0;
#ifdef BPVM_LVGL
    if (n->lv) {
        if (n->readonly) {
            lv_obj_remove_flag(n->lv, LV_OBJ_FLAG_CLICKABLE);          /* no foco → no edita */
            lv_obj_set_style_opa(n->lv, LV_OPA_TRANSP, LV_PART_CURSOR); /* oculta el cursor */
        } else {
            lv_obj_add_flag(n->lv, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_opa(n->lv, LV_OPA_COVER, LV_PART_CURSOR);
        }
    }
#endif
}
int bpvm_gui_textarea_get_readonly(int handle) {
    gui_node* n = node_for(handle);
    return n ? n->readonly : 0;
}
/* botones del msgbox \n-sep: render-only (LVGL crea el footer); en el modelo no-op. */
void bpvm_gui_set_buttons(int handle, const char* labels) {
#ifdef BPVM_LVGL
    gui_node* n = node_for(handle); if (!n || !n->lv) return;
    if (strcmp(n->type, "msgbox") == 0 && labels && *labels) {
        const char* p = labels;
        while (*p) {
            const char* nl = strchr(p, '\n');
            size_t len = nl ? (size_t)(nl - p) : strlen(p);
            char lbl[64]; if (len >= sizeof(lbl)) len = sizeof(lbl) - 1;
            memcpy(lbl, p, len); lbl[len] = '\0';
            lv_obj_t* btn = lv_msgbox_add_footer_button(n->lv, lbl);
            lv_obj_add_event_cb(btn, lvgl_list_btn_cb, LV_EVENT_CLICKED, (void*) (intptr_t) n->objptr);
            if (!nl) break;
            p = nl + 1;
        }
    }
#else
    (void) handle; (void) labels;
#endif
}

void bpvm_gui_set_text(int handle, const char* s) {
    gui_node* n = node_for(handle); if (!n) return;
    bpvm_free(n->text); n->text = NULL;
    if (s) { size_t L = strlen(s); n->text = (char*) bpvm_malloc(L + 1); if (n->text) memcpy(n->text, s, L + 1); }
#ifdef BPVM_LVGL
    if (n->lv && strcmp(n->type, "label") == 0)    lv_label_set_text(n->lv, s ? s : "");
    if (n->lv && strcmp(n->type, "checkbox") == 0) lv_checkbox_set_text(n->lv, s ? s : "");
    if (n->lv && strcmp(n->type, "textarea") == 0) lv_textarea_set_text(n->lv, s ? s : "");
    if (n->lv && strcmp(n->type, "msgbox") == 0)   lv_msgbox_add_text(n->lv, s ? s : "");
#endif
}
/* dropdown: opciones \n-separadas (guardadas en n->text, igual que LVGL). */
void bpvm_gui_set_options(int handle, const char* opts) {
    gui_node* n = node_for(handle); if (!n) return;
    bpvm_free(n->text); n->text = NULL;
    if (opts) { size_t L = strlen(opts); n->text = (char*) bpvm_malloc(L + 1); if (n->text) memcpy(n->text, opts, L + 1); }
#ifdef BPVM_LVGL
    if (n->lv && strcmp(n->type, "dropdown") == 0) lv_dropdown_set_options(n->lv, opts ? opts : "");
    else if (n->lv && strcmp(n->type, "list") == 0) {
        lv_obj_clean(n->lv);   /* quita los botones previos */
        if (opts && *opts) {
            const char* p = opts;
            while (*p) {
                const char* nl = strchr(p, '\n');
                size_t len = nl ? (size_t)(nl - p) : strlen(p);
                char item[128]; if (len >= sizeof(item)) len = sizeof(item) - 1;
                memcpy(item, p, len); item[len] = '\0';
                lv_obj_t* btn = lv_list_add_button(n->lv, NULL, item);
                lv_obj_add_event_cb(btn, lvgl_list_btn_cb, LV_EVENT_CLICKED, (void*) (intptr_t) n->objptr);
                if (!nl) break;
                p = nl + 1;
            }
        }
    }
#endif
}
const char* bpvm_gui_get_text(int handle) {
    gui_node* n = node_for(handle); return (n && n->text) ? n->text : "";
}
void bpvm_gui_set_width(int handle, int w) {
    gui_node* n = node_for(handle); if (!n) return;
    n->w = w;
#ifdef BPVM_LVGL
    if (n->lv && w >= 0) lv_obj_set_width(n->lv, w);
#endif
}
void bpvm_gui_set_height(int handle, int h) {
    gui_node* n = node_for(handle); if (!n) return;
    n->h = h;
#ifdef BPVM_LVGL
    if (n->lv && h >= 0) lv_obj_set_height(n->lv, h);
#endif
}
void bpvm_gui_align(int handle, int a, int dx, int dy) {
    gui_node* n = node_for(handle); if (!n) return;
    n->align = a; n->dx = dx; n->dy = dy; n->pos_set = 0;
#ifdef BPVM_LVGL
    if (n->lv && a >= 0 && a < 9) lv_obj_align(n->lv, ALIGN_MAP[a], dx, dy);
#endif
}

/* H6 — geometría explícita (x,y) + scroll (opt-in) + refresh. El backend es la
 * verdad; el dump usa la geometría AUTORADA (pos explícita o align), nunca los
 * píxeles computados (que difieren por backend para tamaños auto). */
void bpvm_gui_set_x(int handle, int x) {
    gui_node* n = node_for(handle); if (!n) return;
    n->x = x; n->pos_set = 1;
#ifdef BPVM_LVGL
    if (n->lv) lv_obj_set_x(n->lv, x);
#endif
}
int bpvm_gui_get_x(int handle) {
    gui_node* n = node_for(handle); if (!n) return 0;
    if (n->pos_set) return n->x;
#ifdef BPVM_LVGL
    if (n->lv) return lv_obj_get_x(n->lv);
#endif
    return 0;
}
void bpvm_gui_set_y(int handle, int y) {
    gui_node* n = node_for(handle); if (!n) return;
    n->y = y; n->pos_set = 1;
#ifdef BPVM_LVGL
    if (n->lv) lv_obj_set_y(n->lv, y);
#endif
}
int bpvm_gui_get_y(int handle) {
    gui_node* n = node_for(handle); if (!n) return 0;
    if (n->pos_set) return n->y;
#ifdef BPVM_LVGL
    if (n->lv) return lv_obj_get_y(n->lv);
#endif
    return 0;
}
int bpvm_gui_get_width(int handle) {
    gui_node* n = node_for(handle); if (!n) return 0;
    if (n->w >= 0) return n->w;
#ifdef BPVM_LVGL
    if (n->lv) return lv_obj_get_width(n->lv);
#endif
    return 0;
}
int bpvm_gui_get_height(int handle) {
    gui_node* n = node_for(handle); if (!n) return 0;
    if (n->h >= 0) return n->h;
#ifdef BPVM_LVGL
    if (n->lv) return lv_obj_get_height(n->lv);
#endif
    return 0;
}
void bpvm_gui_set_scroll_dir(int handle, int dir) {
    gui_node* n = node_for(handle); if (!n) return;
    n->scroll = dir;
#ifdef BPVM_LVGL
    aplica_desplazamiento(n);
#endif
}
/* V6/G2-4 — la geometria AUTORADA, legible desde BP (la que el dump ya usa).
 * get_x/get_width devuelven el pixel COMPUTADO cuando no hay nada autorado, y
 * eso vale para leer, no para SERIALIZAR: el toJson() de Gui.bp tiene que emitir
 * `align`+desplazamientos y omitir los tamanos auto, o PC y placa divergirian.
 * get_align devuelve -1 cuando manda pos_set (x,y explicitos). w/h: -1 = auto. */
int bpvm_gui_get_align(int handle) {
    gui_node* n = node_for(handle); return (n && !n->pos_set) ? n->align : -1;
}
int bpvm_gui_get_align_dx(int handle) {
    gui_node* n = node_for(handle); return n ? n->dx : 0;
}
int bpvm_gui_get_align_dy(int handle) {
    gui_node* n = node_for(handle); return n ? n->dy : 0;
}
int bpvm_gui_get_auth_width(int handle) {
    gui_node* n = node_for(handle); return n ? n->w : -1;
}
int bpvm_gui_get_auth_height(int handle) {
    gui_node* n = node_for(handle); return n ? n->h : -1;
}
int bpvm_gui_get_scroll_dir(int handle) {
    gui_node* n = node_for(handle); return n ? n->scroll : 0;
}
void bpvm_gui_refresh(int handle) {
#ifdef BPVM_LVGL
    gui_node* n = node_for(handle); if (n && n->lv) lv_obj_invalidate(n->lv);
#else
    (void) handle;
#endif
}

/* H6 value-widgets (checkbox por ahora): el estado vive en n->value (modelo =
 * verdad). El set programático NO emite onChange (LVGL no dispara VALUE_CHANGED
 * en lv_obj_add_state) — paridad con la supresión de miVM. */
void bpvm_gui_set_checked(int handle, int v) {
    gui_node* n = node_for(handle); if (!n) return;
    n->value = v ? 1 : 0;
#ifdef BPVM_LVGL
    if (n->lv) {
        if (v) lv_obj_add_state(n->lv, LV_STATE_CHECKED);
        else   lv_obj_remove_state(n->lv, LV_STATE_CHECKED);
    }
#endif
}
int bpvm_gui_get_checked(int handle) {
    gui_node* n = node_for(handle); return n ? (n->value != 0) : 0;
}

/* Value-widgets enteros (slider/bar): n->value clampado a [rmin,rmax] (igual en
 * las 2 VMs → el dump coincide). set programático no emite onChange. */
void bpvm_gui_set_value(int handle, int v) {
    gui_node* n = node_for(handle); if (!n) return;
    int cv = v < n->rmin ? n->rmin : (v > n->rmax ? n->rmax : v);
    n->value = cv;
#ifdef BPVM_LVGL
    if (n->lv) {
        if (strcmp(n->type, "slider") == 0)       lv_slider_set_value(n->lv, cv, LV_ANIM_OFF);
        else if (strcmp(n->type, "bar") == 0)     lv_bar_set_value(n->lv, cv, LV_ANIM_OFF);
        else if (strcmp(n->type, "spinbox") == 0) lv_spinbox_set_value(n->lv, cv);
        else if (strcmp(n->type, "led") == 0)     { if (cv) lv_led_on(n->lv); else lv_led_off(n->lv); }
        else if (strcmp(n->type, "dropdown") == 0) lv_dropdown_set_selected(n->lv, (uint16_t) cv);
        else if (strcmp(n->type, "tabview") == 0)  lv_tabview_set_active(n->lv, (uint32_t) cv, LV_ANIM_OFF);
    }
#endif
}
int bpvm_gui_get_value(int handle) {
    gui_node* n = node_for(handle); return n ? n->value : 0;
}
void bpvm_gui_set_range(int handle, int mn, int mx) {
    gui_node* n = node_for(handle); if (!n) return;
    n->rmin = mn; n->rmax = mx;
    if (n->value < mn) n->value = mn; else if (n->value > mx) n->value = mx;   /* re-clampa */
#ifdef BPVM_LVGL
    if (n->lv) {
        if (strcmp(n->type, "slider") == 0) { lv_slider_set_range(n->lv, mn, mx); lv_slider_set_value(n->lv, n->value, LV_ANIM_OFF); }
        else if (strcmp(n->type, "bar") == 0) { lv_bar_set_range(n->lv, mn, mx); lv_bar_set_value(n->lv, n->value, LV_ANIM_OFF); }
        else if (strcmp(n->type, "spinbox") == 0) { lv_spinbox_set_range(n->lv, mn, mx); lv_spinbox_set_value(n->lv, n->value); }
        /* H7 — en un chart el "rango" es el del eje Y primario. */
        else if (strcmp(n->type, "chart") == 0) { lv_chart_set_range(n->lv, LV_CHART_AXIS_PRIMARY_Y, mn, mx); }
    }
#endif
}

/* ============================================================ */
/*  H7 — Chart (gráfica de series)                              */
/*  El MODELO (puntos por serie) vive en el nodo: así el dump y  */
/*  el host sin LVGL dicen la verdad, igual que hace la tabla.   */
/*  El eje Y va por bpvm_gui_set_range y el repintado por        */
/*  bpvm_gui_refresh — no hacen falta builtins propios.          */
/* ============================================================ */

#define GUI_CHART_DEF_POINTS 10

/* (Re)dimensiona la matriz de puntos conservando lo que quepa. */
static void chart_realloc(gui_node* n, int nser, int npoints) {
    if (nser < 0) nser = 0;
    if (npoints < 1) npoints = 1;
    int* nd = (int*) bpvm_calloc((size_t)(nser ? nser : 1) * (size_t) npoints, sizeof(int));
    if (!nd) return;                      /* sin memoria: deja el modelo como estaba */
    if (n->cdata) {
        for (int s = 0; s < nser && s < n->cnser; s++)
            for (int p = 0; p < npoints && p < n->cpoints; p++)
                nd[s * npoints + p] = n->cdata[s * n->cpoints + p];
        bpvm_free(n->cdata);
    }
    n->cdata = nd; n->cnser = nser; n->cpoints = npoints;
}

int bpvm_gui_create_chart(int parent) {
    int h = create_node("chart", parent);
    gui_node* n = node_for(h);
    if (n) {
        n->cpoints = GUI_CHART_DEF_POINTS; n->cnser = 0; n->ctype = 0;
        n->rmin = 0; n->rmax = 100;        /* mismo default que los value-widgets */
        chart_realloc(n, 0, GUI_CHART_DEF_POINTS);
#ifdef BPVM_LVGL
        n->lv = lv_chart_create(parent_lv(parent));
        if (n->lv) {
            lv_chart_set_point_count(n->lv, (uint32_t) n->cpoints);
            lv_chart_set_range(n->lv, LV_CHART_AXIS_PRIMARY_Y, n->rmin, n->rmax);
        }
#endif
    }
    return h;
}

void bpvm_gui_chart_set_points(int handle, int npoints) {
    gui_node* n = node_for(handle); if (!n) return;
    if (npoints < 1) npoints = 1;
    chart_realloc(n, n->cnser, npoints);
#ifdef BPVM_LVGL
    if (n->lv) lv_chart_set_point_count(n->lv, (uint32_t) npoints);
#endif
}

int bpvm_gui_chart_add_series(int handle, int rgb) {
    gui_node* n = node_for(handle); if (!n) return -1;
    if (n->cnser >= GUI_CHART_MAX_SERIES) return -1;   /* tope: -1 = no se añadió */
    int idx = n->cnser;
    chart_realloc(n, n->cnser + 1, n->cpoints);
    n->cser_rgb[idx] = rgb;
#ifdef BPVM_LVGL
    if (n->lv) {
        n->cser_lv[idx] = lv_chart_add_series(n->lv,
                lv_color_hex((uint32_t) rgb), LV_CHART_AXIS_PRIMARY_Y);
    }
#endif
    return idx;
}

/* Desplaza la serie una muestra a la izquierda y mete `value` al final: el uso
 * típico de un sensor (ventana deslizante). Es lo que hace lv_chart_set_next_value. */
void bpvm_gui_chart_push(int handle, int series, int value) {
    gui_node* n = node_for(handle); if (!n) return;
    if (series < 0 || series >= n->cnser || !n->cdata) return;
    int* row = n->cdata + (size_t) series * n->cpoints;
    for (int i = 0; i + 1 < n->cpoints; i++) row[i] = row[i + 1];
    row[n->cpoints - 1] = value;
#ifdef BPVM_LVGL
    if (n->lv && n->cser_lv[series]) lv_chart_set_next_value(n->lv, n->cser_lv[series], value);
#endif
}

void bpvm_gui_chart_set_value(int handle, int series, int idx, int value) {
    gui_node* n = node_for(handle); if (!n) return;
    if (series < 0 || series >= n->cnser || !n->cdata) return;
    if (idx < 0 || idx >= n->cpoints) return;
    n->cdata[(size_t) series * n->cpoints + idx] = value;
#ifdef BPVM_LVGL
    if (n->lv && n->cser_lv[series])
        lv_chart_set_value_by_id(n->lv, n->cser_lv[series], (uint32_t) idx, value);
#endif
}

void bpvm_gui_chart_set_type(int handle, int type) {
    gui_node* n = node_for(handle); if (!n) return;
    if (type != 0 && type != 1) return;    /* 0=línea, 1=barras; otro = se ignora */
    n->ctype = type;
#ifdef BPVM_LVGL
    if (n->lv) lv_chart_set_type(n->lv, type == 1 ? LV_CHART_TYPE_BAR : LV_CHART_TYPE_LINE);
#endif
}

/* Color/fuente: NO afectan al dump (render-only) → no-op en modelo-only; bajo
 * LVGL aplican estilo al lv_obj. */
void bpvm_gui_set_bg_color(int handle, uint32_t rgb) {
#ifdef BPVM_LVGL
    gui_node* n = node_for(handle);
    if (n && n->lv) {
        lv_obj_set_style_bg_color(n->lv, lv_color_hex(rgb & 0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(n->lv, LV_OPA_COVER, 0);
    }
#else
    (void) handle; (void) rgb;
#endif
}
void bpvm_gui_set_text_color(int handle, uint32_t rgb) {
#ifdef BPVM_LVGL
    gui_node* n = node_for(handle);
    if (n && n->lv) lv_obj_set_style_text_color(n->lv, lv_color_hex(rgb & 0xFFFFFF), 0);
#else
    (void) handle; (void) rgb;
#endif
}
/* ---- Fuentes cargadas en runtime (.bin LVGL binfont, vía loadFont). El id
 *      (1-based) se asigna SIEMPRE (con o sin LVGL) para que la VM-C y la miVM
 *      devuelvan ids idénticos (paridad dual-VM). Solo bajo LVGL se materializa el
 *      lv_font_t; sin LVGL es un contador. No se resetea entre runs, igual que
 *      g_node_count/g_image_count (estado de proceso). ---- */
#define GUI_MAX_FONTS 32
static int g_font_count = 0;
#ifdef BPVM_LVGL
static lv_font_t* g_loaded_fonts[GUI_MAX_FONTS];
#endif

/* ======================================================================
 * V6/C1 — Gui.shot(path): LA CAPTURA DE PANTALLA. Formato y decisiones en
 * docs/SHOT_FORMAT.md. En dos frases: se invalida la pantalla entera y se fuerza
 * el refresco; LVGL emite LV_EVENT_FLUSH_START antes de cada flush con el area y
 * lv_display_get_buf_active() es la banda — ahi se convierte a RGB565 (el host
 * dibuja en XRGB8888), se trocea en franjas de <= 24 filas, se comprime cada una
 * con el LZ4 de LVGL a un buffer en RAM, y al final se escribe UN fichero.
 *
 * Por que el evento y no los cuatro flush_cb de familia: cero lineas por
 * familia; llega ANTES del lv_draw_sw_rgb565_swap in situ del C6; y sirve igual
 * en PARTIAL (placas, host --no-screen) y en DIRECT (el host con ventana SDL,
 * que NO va por bandas: un solo flush de pantalla entera con el stride del
 * framebuffer). Por que franjas de 24: la banda mide distinto en cada placa
 * (24/48/120/320 filas) y asi el fichero tiene la misma estructura en las
 * cuatro, con un buffer de entrada del compresor acotado.
 *
 * Todo corre en el hilo vm (donde vive LVGL): la builtin llama a lv_refr_now y
 * los eventos llegan dentro de esa llamada. Con --smp>1 no esta soportado.
 * ====================================================================== */
#ifdef BPVM_LVGL
#include "../third_party/lvgl/src/libs/lz4/lz4.h"

#ifndef BPVM_SHOT_MAX
# ifdef BPVM_BOARD_C6
#  define BPVM_SHOT_MAX (40u * 1024u)     /* 68 KB libres medidos (chip_cfg.h) */
# else
#  define BPVM_SHOT_MAX (256u * 1024u)
# endif
#endif
#define SHOT_FRANJA 24                    /* filas por bloque */

typedef struct {
    int      activa;      /* 1 mientras dura el lv_refr_now de la captura */
    int      err;         /* 0 | -3 no cabe | -4 sin memoria */
    uint8_t* out;         /* el fichero entero, en RAM */
    uint32_t len, cap;
    uint16_t* tmp;        /* una franja en RGB565 (w * SHOT_FRANJA), para convertir/compactar */
    void*    lz4;         /* estado del compresor (LZ4_sizeofState) */
    uint32_t nblocks;
    int      hooked;      /* el event cb ya esta registrado en el display */
} shot_state_t;
static shot_state_t g_shot;

/* Dobla el buffer de salida hasta el tope. -3 si ya esta en el tope, -4 sin memoria. */
static int shot_crece(void) {
    if (g_shot.cap >= BPVM_SHOT_MAX) { g_shot.err = -3; return -1; }
    uint32_t ncap = g_shot.cap ? g_shot.cap * 2u : 4096u;   /* pequeno: en el C6 quedan ~26 KB de DRAM y el bloque mayor son 14 */
    if (ncap > BPVM_SHOT_MAX) ncap = BPVM_SHOT_MAX;
    uint8_t* n = (uint8_t*) bpvm_realloc(g_shot.out, ncap);
    if (!n) { g_shot.err = -4; return -1; }
    g_shot.out = n; g_shot.cap = ncap;
    return 0;
}
static void put_u16(uint8_t* p, uint32_t v) { p[0] = (uint8_t) v; p[1] = (uint8_t) (v >> 8); }
static void put_u32(uint8_t* p, uint32_t v) { put_u16(p, v & 0xFFFFu); put_u16(p + 2, v >> 16); }

/* Un bloque: el rectangulo [x1..x2]x[y1..y2] cuyos pixeles RGB565 estan en
 * `src`, filas contiguas. Comprime y anexa cabecera + datos. */
static void shot_bloque(int x1, int y1, int x2, int y2, const uint8_t* src) {
    if (g_shot.err) return;
    uint32_t raw = (uint32_t) (x2 - x1 + 1) * (uint32_t) (y2 - y1 + 1) * 2u;
    /* Salida LIMITADA a lo que queda libre (LZ4 devuelve 0 si no cabe): asi el
     * tope se compara con lo que la captura OCUPA, no con el compressBound de la
     * franja — que en el C6 se comia 12 de los 40 KB y hacia que la misma
     * pantalla cupiera o no segun como troceara el driver (revision del 11-sep). */
    for (;;) {
        if (g_shot.cap < g_shot.len + 16u + 1u) { if (shot_crece() != 0) return; continue; }
        uint8_t* h = g_shot.out + g_shot.len;
        int libre = (int) (g_shot.cap - g_shot.len - 16u);
        int n = LZ4_compress_fast_extState(g_shot.lz4, (const char*) src,
                                           (char*) (h + 16), (int) raw, libre, 1);
        if (n > 0) {
            put_u16(h, (uint32_t) x1); put_u16(h + 2, (uint32_t) y1);
            put_u16(h + 4, (uint32_t) x2); put_u16(h + 6, (uint32_t) y2);
            put_u32(h + 8, raw); put_u32(h + 12, (uint32_t) n);
            g_shot.len += 16u + (uint32_t) n;
            g_shot.nblocks++;
            return;
        }
        if (shot_crece() != 0) return;       /* -3 en el tope, -4 sin memoria */
    }
}

/* El gancho: una banda de LVGL (o la pantalla entera, en DIRECT). */
static void shot_flush_cb(lv_event_t* e) {
    if (!g_shot.activa || g_shot.err) return;
    lv_display_t* d = (lv_display_t*) lv_event_get_current_target(e);
    const lv_area_t* a = (const lv_area_t*) lv_event_get_param(e);
    lv_draw_buf_t* db = lv_display_get_buf_active(d);
    if (!a || !db || !db->data) return;
    int aw = (int) lv_area_get_width(a), ah = (int) lv_area_get_height(a);
    uint32_t stride = db->header.stride;
    int cf = (int) db->header.cf;
    int bpp = (cf == LV_COLOR_FORMAT_RGB565) ? 2 : 4;
    /* PARTIAL: el buffer ES la banda (origen = area). DIRECT/FULL: el buffer es
     * la pantalla entera y el area son coordenadas absolutas dentro de el. Se
     * distingue por el tamano del buffer, que lv_draw_buf_reshape deja en la
     * cabecera; no hay getter publico del render_mode. */
    const uint8_t* base = db->data;
    if (!((int) db->header.w == aw && (int) db->header.h == ah))
        base += (uint32_t) a->y1 * stride + (uint32_t) a->x1 * (uint32_t) bpp;
    for (int y0 = 0; y0 < ah && !g_shot.err; y0 += SHOT_FRANJA) {
        int rows = (ah - y0 < SHOT_FRANJA) ? (ah - y0) : SHOT_FRANJA;
        /* En placa la banda YA es RGB565 y contigua: se comprime desde ahi, sin
         * copiar ni reservar (en el C6 los 11,5 KB del tmp eran la diferencia
         * entre «sin memoria» y capturar). Solo el host (XRGB8888) o un stride
         * raro pasan por tmp, que se reserva la primera vez que hace falta. */
        if (bpp == 2 && stride == (uint32_t) aw * 2u) {
            shot_bloque(a->x1, a->y1 + y0, a->x2, a->y1 + y0 + rows - 1, base + (uint32_t) y0 * stride);
            continue;
        }
        if (!g_shot.tmp) {
            g_shot.tmp = (uint16_t*) bpvm_malloc((size_t) lv_display_get_horizontal_resolution(d) * SHOT_FRANJA * 2u);
            if (!g_shot.tmp) { g_shot.err = -4; return; }
        }
        uint16_t* dst = g_shot.tmp;
        for (int r = 0; r < rows; r++) {
            const uint8_t* src = base + (uint32_t) (y0 + r) * stride;
            if (bpp == 2) {
                memcpy(dst, src, (size_t) aw * 2u);
            } else {                 /* XRGB8888 / ARGB8888 en memoria: B,G,R,X */
                for (int x = 0; x < aw; x++) {
                    uint32_t b = src[x * 4], g = src[x * 4 + 1], rr = src[x * 4 + 2];
                    dst[x] = (uint16_t) (((rr >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
                }
            }
            dst += aw;
        }
        shot_bloque(a->x1, a->y1 + y0, a->x2, a->y1 + y0 + rows - 1, (const uint8_t*) g_shot.tmp);
    }
}

static void shot_libera(void) {
    bpvm_free(g_shot.out);  g_shot.out = NULL;
    bpvm_free(g_shot.tmp);  g_shot.tmp = NULL;
    bpvm_free(g_shot.lz4);  g_shot.lz4 = NULL;
    g_shot.len = g_shot.cap = g_shot.nblocks = 0; g_shot.err = 0; g_shot.activa = 0;
}
#endif /* BPVM_LVGL */

/* Devuelve bytes escritos (>0) o: -1 sin pantalla · -2 error de escritura ·
 * -3 no cabe en BPVM_SHOT_MAX · -4 sin memoria. Los mensajes los pone Gui.bp
 * (un solo sitio, paridad gratis). */
int bpvm_gui_shot(const char* path) {
#ifdef BPVM_LVGL
    lvgl_ensure_init();
    lv_display_t* d = lv_display_get_default();
    if (!d) return -1;
    int w = (int) lv_display_get_horizontal_resolution(d);
    int h = (int) lv_display_get_vertical_resolution(d);
    if (w <= 0 || h <= 0) return -1;
    if (!g_shot.hooked) {
        lv_display_add_event_cb(d, shot_flush_cb, LV_EVENT_FLUSH_START, NULL);
        g_shot.hooked = 1;
    }
    memset(&g_shot, 0, sizeof g_shot); g_shot.hooked = 1;
    g_shot.lz4 = bpvm_malloc((size_t) LZ4_sizeofState());
    if (!g_shot.lz4 || shot_crece() != 0) { shot_libera(); return -4; }
    /* cabecera (nblocks se rellena al final) */
    memcpy(g_shot.out, "BPSH", 4);
    g_shot.out[4] = 1; g_shot.out[5] = 1; g_shot.out[6] = 1;
    /* #477 (lo barato; 3-oct): el giro del MODELO, como la VM-Java. Era el del display de LVGL, y desde G5 en placa gira
     * el driver de pantalla y LVGL no: la cabecera decía 0 con la pantalla girada. */
    g_shot.out[7] = (uint8_t) (g_rotation / 90);
    put_u16(g_shot.out + 8, (uint32_t) w); put_u16(g_shot.out + 10, (uint32_t) h);
    put_u32(g_shot.out + 12, 0);
    g_shot.len = 16;
    /* la pantalla entera, ahora: sin invalidar todo solo llegarian las areas
     * sucias y la captura saldria a trozos — plausible y equivocada. */
    g_shot.activa = 1;
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(d);
    g_shot.activa = 0;
    int rc;
    if (g_shot.err) {
        rc = g_shot.err;
    } else if (g_shot.nblocks == 0) {
        rc = -1;                       /* ni un flush: no hay pantalla que capturar (una cabecera suelta seria un verde falso) */
    } else if (bpvm_fs_isdir(path)) {
        rc = -2;                       /* remove() borraria un directorio vacio en POSIX/FatFs; writeFile ahi falla */
    } else {
        put_u32(g_shot.out + 12, g_shot.nblocks);
        bpvm_fs_remove(path);          /* littlefs es copy-on-write: viejo+nuevo no caben (DK2, -28) */
        rc = (bpvm_fs_write(path, g_shot.out, g_shot.len, 0) == 0) ? (int) g_shot.len : -2;
    }
    shot_libera();
    return rc;
#else
    (void) path;
    return -1;
#endif
}

int bpvm_gui_load_font(const char* path) {
    if (g_font_count >= GUI_MAX_FONTS) return 0;      /* registro lleno */
    int id = ++g_font_count;                           /* 1-based; idéntico en ambas VMs */
#ifdef BPVM_LVGL
    g_loaded_fonts[id - 1] = NULL;
    /* H19-F1 — resuelve relativo al base-dir del proyecto (si lo hay), luego
     * cwd/literal, luego /app (modo plano). Los absolutos no se tocan. */
    char alt[300];
    const char* rpath = bpvm_fs_resolve(path ? path : "", alt, sizeof(alt));
    uint32_t sz = 0;
    if (bpvm_fs_stat(rpath, &sz) == 0 && sz > 0) {
        uint8_t* buf = (uint8_t*) bpvm_malloc(sz);
        if (buf && bpvm_fs_read(rpath, buf, sz) == (long) sz)
            g_loaded_fonts[id - 1] = lv_binfont_create_from_buffer(buf, sz);
        bpvm_free(buf);     /* el lv_font_t copia lo que necesita; el buffer ya no hace falta */
    }
    if (!g_loaded_fonts[id - 1]) {
        /* V7/H6: por bpvm_diag (stderr en el host, el log de la BIOS en el pack): un
         * printf a stdout aquí rompía la paridad del OUTPUT y en el pack no hay stdout. */
        bpvm_diag("[gui] loadFont('%s'): no se pudo cargar (id %d queda sin fuente)",
                  path ? path : "", id);
    }
#else
    (void) path;
#endif
    return id;
}

void bpvm_gui_set_font(int handle, int font_id) {
    /* font_id = id devuelto por loadFont (1-based). Aplica la fuente al render del
     * componente; NO afecta al dump (paridad con la miVM). id fuera de rango o sin
     * fuente cargada = no-op. */
#ifdef BPVM_LVGL
    gui_node* n = node_for(handle);
    if (n && n->lv && font_id >= 1 && font_id <= g_font_count) {
        lv_font_t* f = g_loaded_fonts[font_id - 1];
        if (f) lv_obj_set_style_text_font(n->lv, f, 0);
    }
#else
    (void) handle; (void) font_id;
#endif
}

void bpvm_gui_bind_click(int handle, uint32_t objptr) {
    gui_node* n = node_for(handle); if (!n) return;
    n->objptr = objptr;
#ifdef BPVM_LVGL
    if (n->lv) {
        if (n->has_value || strcmp(n->type, "textarea") == 0)  /* value-widget o texto: CHANGE */
            lv_obj_add_event_cb(n->lv, lvgl_change_cb, LV_EVENT_VALUE_CHANGED, (void*) (intptr_t) objptr);
        else
            lv_obj_add_event_cb(n->lv, lvgl_click_cb, LV_EVENT_CLICKED, (void*) (intptr_t) objptr);
    }
#endif
}
/* V6/G2 — LA CASCADA ES NUESTRA, Y EL ORDEN ES HIJOS ANTES QUE PADRE.
 *
 * Lo que habia: `delete` marcaba used=0 SOLO el nodo, y dejaba a todos sus
 * descendientes dentro, huerfanos con un padre muerto; `clean` marcaba used=0 a
 * los hijos DIRECTOS, sin recurrir a los nietos y sin node_release (fugaban
 * text/cells/cdata). LVGL cascadea por su cuenta, asi que en pantalla se veia
 * bien y nadie lo noto. Pero los nietos se quedaban used=1 con su `lv` apuntando
 * a un objeto que LVGL YA HABIA LIBERADO: un delete() posterior sobre uno de
 * ellos era un use-after-free.
 *
 * La regla, decidida el 11-sep (misma en miVM): la cascada baja HIJOS ANTES QUE
 * PADRE, y cada nodo borra su propio lv_obj. Asi LVGL nunca cascadea por
 * nosotros, nunca queda un `lv` colgando, y el modelo dice la verdad. Un delete
 * de algo que ya no existe es idempotente y silencioso por contrato («un pequeno
 * error que no deberia suceder pero que toleramos», Eduardo). */
static void delete_hijos(int handle) {
    /* Por indice, no por puntero: bpvm_gui_delete no crea nodos, asi que el
     * recorrido es estable aunque marque used=0 por el camino. */
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].used && g_nodes[i].parent == handle)
            bpvm_gui_delete(g_nodes[i].handle);
}

void bpvm_gui_clean(int handle) {
    gui_node* n = node_for(handle); if (!n) return;
    delete_hijos(handle);
#ifdef BPVM_LVGL
    /* Los hijos BP ya se fueron cada uno con su lv_obj; esto barre lo que LVGL
     * haya creado por dentro del widget (un dropdown, una lista) y que no es
     * nodo nuestro. */
    if (n->lv) lv_obj_clean(n->lv);
#endif
}
/* Libera lo que un nodo tenga reservado. Lo comparten delete y reset: antes
 * `delete` sólo marcaba used=0 y se dejaba dentro text/cells/cdata — o sea que
 * hasta el delete explícito del programa fugaba. */
static void node_release(gui_node* n) {
    bpvm_free(n->text); n->text = NULL;
    if (n->cells) {
        int total = n->trows * n->tcols;
        for (int c = 0; c < total; c++) bpvm_free(n->cells[c]);
        bpvm_free(n->cells); n->cells = NULL;
    }
    bpvm_free(n->cdata); n->cdata = NULL;
    n->trows = n->tcols = 0;
    n->cpoints = n->cnser = 0;
}

void bpvm_gui_delete(int handle) {
    gui_node* n = node_for(handle); if (!n) return;   /* idempotente: ya no existe */
    delete_hijos(handle);                              /* primero los hijos */
    n->used = 0;
    node_release(n);
#ifdef BPVM_LVGL
    if (n->lv) { lv_obj_delete(n->lv); n->lv = NULL; }
#endif
}

/* #352 — EL MODELO DEL GUI ES DE LA VM, NO DEL PROCESO.
 *
 * Aquí vivía en globales de fichero, así que sobrevivía al programa: en el host
 * no se notaba (cada RUN es un proceso nuevo) pero en placa y en el micro
 * simulado el proceso PERSISTE, y cada RUN encontraba los widgets del anterior.
 * No era sólo memoria: `g_node_count` sólo crece —`delete` no recupera el
 * hueco— así que la tabla de 512 se llena y `create_node` empieza a devolver 0.
 * MEDIDO: 30 ejecuciones de GuiColorDemo y la 31 muere con "no se puede crear
 * un widget sin un contenedor valido", que además le echa la culpa al programa
 * del usuario. Diseñar una interfaz son justo decenas de ciclos seguidos.
 *
 * miVM no tenía el problema: allí el modelo es un campo de instancia del
 * GuiBackend, o sea que VM nueva = modelo limpio. Aquí la convergencia va al
 * revés de la costumbre — el diseño bueno era el de Java y lo copiamos.
 *
 * Lo llama bpvm_destroy, que es UNA función portable: las 5 familias lo heredan.
 */
void bpvm_gui_reset(void) {
    const int la_uso = g_node_count > 0;     /* V7/H6.b: ¿este programa tocó la GUI? (el pico del pool, abajo) */
    (void) la_uso;
    for (int i = 0; i < g_node_count; i++) {
#ifdef BPVM_LVGL
        /* Los lv_obj se van con la pantalla (abajo): borrarlos uno a uno además
         * sería doble delete, porque el padre cascadea a los hijos. */
        g_nodes[i].lv = NULL;
#endif
        node_release(&g_nodes[i]);
        g_nodes[i].used = 0;
    }
    g_node_count = 0;
    g_screen = 0;
    g_next_handle = 1;
    g_ev_head = g_ev_tail = 0;      /* la cola de eventos también es del programa */
    if (g_ev_perdidos > 0) {        /* V6/#489 — la cuenta entera, una sola vez */
        bpvm_diag("[gui] %lu eventos de entrada descartados en esta ejecucion "
                  "(cola de %d)", (unsigned long) g_ev_perdidos, GUI_MAX_NODES);
        g_ev_perdidos = 0;
    }

    for (int i = 0; i < g_image_count; i++) {
        bpvm_free(g_images[i].path); g_images[i].path = NULL;
#ifdef BPVM_LVGL
        bpvm_free(g_images[i].png_data); g_images[i].png_data = NULL;
#endif
        g_images[i].used = 0;
    }
    g_image_count = 0;

    /* La ROTACIÓN (V7/H6, 23-sep) es del DISPLAY, no de la pantalla, y también
     * sobrevivía: tras un programa que gira a 90° y termina, el siguiente salía
     * girado (visto en la C5 con C5GiraYSale y C5Touch; en miVM cada ejecución
     * empieza a 0°). Se vuelve a 0° ANTES de estrenar la pantalla de abajo, que así
     * nace con el tamaño de 0°. Sólo si alguien giró: girar arranca LVGL y el
     * display, y el fin de un programa sin GUI no tiene por qué. */
    if (g_rotation != 0) bpvm_gui_set_rotation(0);

#ifdef BPVM_LVGL
    /* La pantalla se queda LIMPIA: los widgets eran del programa que acaba de
     * terminar. Dejarlos pintados es lo que hacía que el siguiente RUN dibujara
     * encima de los anteriores.
     *
     * Y ENTERA (V7/H6.c, 23-sep): limpiar sólo los HIJOS dejaba lo que el programa
     * le había puesto a la pantalla MISMA —la del panel, la misma para todos—: el
     * fondo de GuiFlushBench dejaba las etiquetas del siguiente programa casi sin
     * leer (visto en la C5 al correr dos programas en el mismo arranque: hasta ese
     * día cada `run` reiniciaba la placa), y un onClick en la pantalla le habría
     * mandado al siguiente clics de un objeto que ya no existe; igual una bandera
     * (oculta, sin scroll). miVM empieza cada ejecución con el modelo limpio: aquí,
     * una pantalla NUEVA —el tema, las banderas de fábrica, sin callbacks— y la del
     * programa, fuera con todo lo suyo. */
    if (bpvm_gui_lvgl_window_open()) {
        lv_obj_t* vieja = lv_screen_active();
        lv_screen_load(lv_obj_create(NULL));
        lv_obj_delete(vieja);
        /* #690 (12-oct, el F1 de V7) — y se PINTA ya. lv_screen_load sólo la marca: el repintado lo hace LVGL cuando
         * alguien lo bombea, y en la placa, con el programa parado, no lo bombea nadie. Tras un Stop el panel se
         * quedaba con lo último del programa (visto en la DK2), aunque el siguiente sí estrenaba la pantalla limpia. En
         * el PC no se notaba: su ventana se bombea siempre. Sólo si este programa tocó la GUI. */
        if (la_uso) lv_refr_now(NULL);
    }
    s_fuente_avisada = 0;                    /* V7/H6.b: el aviso de la fuente, una vez por programa */
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    /* V7/H6.b — el POOL de LVGL (el TLSF del pack: LV_MEM_SIZE de su .bss) se dimensiona con NÚMEROS, no a
     * ojo: al acabar cada programa que usó la GUI, su pico desde el arranque y lo que queda en uso. Es lo que
     * dice cuánto pool necesita el pack para pantallas pequeñas (GuiMini). Sólo existe donde LVGL trae su
     * propio malloc —el pack—: en el host y en las imágenes con LVGL dentro va la libc y no hay pool. */
    if (la_uso && g_lvgl_inited) {
        lv_mem_monitor_t mon;
        lv_mem_monitor(&mon);
        bpvm_diag("[gui] pool de LVGL: pico %u de %u KB; al acabar, %u KB en uso y el mayor hueco %u KB",
                  (unsigned) (mon.max_used / 1024u), (unsigned) (mon.total_size / 1024u),
                  (unsigned) ((mon.total_size - mon.free_size) / 1024u),
                  (unsigned) (mon.free_biggest_size / 1024u));
    }
#endif
#endif
}

/* ---- Cola de eventos {objptr, kind} ---- */
static void ev_push(uint32_t objptr, int kind) {
    int nt = (g_ev_tail + 1) % GUI_MAX_NODES;
    if (nt == g_ev_head) {
        /* V6/#489 — QUE GRITE, igual que la cola de eventos BP (events.c:34-40).
         *
         * Aqui se pierde un clic o una tecla: el camino de ENTRADA, el peor sitio
         * posible para un fallo mudo. Y hay asimetria con miVM, que usa una cola
         * SIN limite (GuiBackend.java:101): el mismo programa no pierde nada en el
         * PC y si en la placa. El comentario que habia decia «como offer() de
         * miVM» — imitaba la llamada, no la conducta.
         *
         * El primero se dice en el acto (para enterarse ya) y el total al terminar
         * el programa (bpvm_gui_reset), que es lo que evita inundar el diagnostico
         * cuando lo que desborda es un slider arrastrado. Va por bpvm_diag, o sea
         * a stderr: el stdout no se toca y la paridad dual-VM queda intacta. */
        if (++g_ev_perdidos == 1) {
            bpvm_diag("[gui] cola de eventos llena (%d): evento descartado "
                      "(kind=%d) — se cuentan los demas", GUI_MAX_NODES, kind);
        }
        return;
    }
    g_ev_obj[g_ev_tail] = objptr; g_ev_kind[g_ev_tail] = kind; g_ev_tail = nt;
}
void bpvm_gui_inject_click(uint32_t objptr)  { ev_push(objptr, 0); }
void bpvm_gui_inject_change(uint32_t objptr) { ev_push(objptr, 1); }
uint32_t bpvm_gui_next_event(int* kind_out) {
    if (g_ev_head == g_ev_tail) { if (kind_out) *kind_out = 0; return 0; }
    uint32_t v = g_ev_obj[g_ev_head];
    if (kind_out) *kind_out = g_ev_kind[g_ev_head];
    g_ev_head = (g_ev_head + 1) % GUI_MAX_NODES;
    return v;
}

/* #302 — enumera las raíces GC que este backend retiene fuera de vm->memory:
 * objptr de widgets vivos (bind_click) + eventos pendientes en la cola. Lo
 * llama gc_mark_phase (heap.c) vía visitor; se ejecuta bajo STW, así que no
 * hay mutación concurrente de g_nodes/g_ev_*. */
void bpvm_gui_visit_roots(void (*visit)(void* ctx, uint32_t objptr), void* ctx) {
    for (int i = 0; i < g_node_count; i++)
        if (g_nodes[i].used && g_nodes[i].objptr != 0)
            visit(ctx, g_nodes[i].objptr);
    for (int i = g_ev_head; i != g_ev_tail; i = (i + 1) % GUI_MAX_NODES)
        if (g_ev_obj[i] != 0)
            visit(ctx, g_ev_obj[i]);
}

/* ---- dump_tree — byte-idéntico a GuiBackend.dumpTree de miVM ---- */
static void buf_append(char** buf, size_t* len, size_t* cap, const char* s, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t nc = *cap ? *cap : 256;
        while (nc < *len + n + 1) nc *= 2;
        *buf = (char*) bpvm_realloc(*buf, nc); *cap = nc;
    }
    memcpy(*buf + *len, s, n); *len += n; (*buf)[*len] = '\0';
}
static void dump_node(char** buf, size_t* len, size_t* cap, int handle, int depth) {
    gui_node* n = node_for(handle); if (!n) return;
    for (int i = 0; i < depth; i++) buf_append(buf, len, cap, "  ", 2);
    buf_append(buf, len, cap, n->type, strlen(n->type));
    if (n->text && n->text[0]) {
        buf_append(buf, len, cap, " \"", 2);
        buf_append(buf, len, cap, n->text, strlen(n->text));
        buf_append(buf, len, cap, "\"", 1);
    }
    char tmp[96];
    int k = snprintf(tmp, sizeof(tmp), " [%dx%d", n->w, n->h);
    if (k > 0) buf_append(buf, len, cap, tmp, (size_t) k);
    if (n->pos_set) k = snprintf(tmp, sizeof(tmp), " pos=%d,%d", n->x, n->y);
    else            k = snprintf(tmp, sizeof(tmp), " align=%d +%d,%d", n->align, n->dx, n->dy);
    if (k > 0) buf_append(buf, len, cap, tmp, (size_t) k);
    if (n->scroll != 0) {
        k = snprintf(tmp, sizeof(tmp), " scroll=%d", n->scroll);
        if (k > 0) buf_append(buf, len, cap, tmp, (size_t) k);
    }
    if (n->has_value) {
        k = snprintf(tmp, sizeof(tmp), " val=%d", n->value);
        if (k > 0) buf_append(buf, len, cap, tmp, (size_t) k);
    }
    if (n->cells) {   /* table: dimensiones + celdas row-major (|-sep) */
        k = snprintf(tmp, sizeof(tmp), " grid=%dx%d \"", n->trows, n->tcols);
        if (k > 0) buf_append(buf, len, cap, tmp, (size_t) k);
        int total = n->trows * n->tcols;
        for (int i = 0; i < total; i++) {
            if (i > 0) buf_append(buf, len, cap, "|", 1);
            const char* cv = n->cells[i] ? n->cells[i] : "";
            buf_append(buf, len, cap, cv, strlen(cv));
        }
        buf_append(buf, len, cap, "\"", 1);
    }
    if (strcmp(n->type, "imageview") == 0) {   /* imageview: asset asignado (ruta + dims) + recargas */
        if (n->img_asset != 0) {
            gui_image* a = image_for(n->img_asset);
            const char* p = (a && a->path) ? a->path : "";
            int iw = a ? a->w : 0, ih = a ? a->h : 0;
            buf_append(buf, len, cap, " img=\"", 6);
            buf_append(buf, len, cap, p, strlen(p));
            k = snprintf(tmp, sizeof(tmp), "\" %dx%d", iw, ih);
            if (k > 0) buf_append(buf, len, cap, tmp, (size_t) k);
        } else {
            buf_append(buf, len, cap, " img=<none>", 11);
        }
        k = snprintf(tmp, sizeof(tmp), " reloads=%d", n->reloads);
        if (k > 0) buf_append(buf, len, cap, tmp, (size_t) k);
    }
    if (n->font_size != 0) {
        k = snprintf(tmp, sizeof(tmp), " font=%d", n->font_size);
        if (k > 0) buf_append(buf, len, cap, tmp, (size_t) k);
    }
    if (n->readonly) buf_append(buf, len, cap, " ro", 3);
    /* #477 (lo barato; 3-oct): el giro, en la línea de la pantalla y sólo si lo hay (así no cambia ningún volcado sin
     * giro). Era el hueco del oráculo: un programa que gira veía el ancho y el alto cambiados y nada más. */
    if (handle == g_screen && g_rotation != 0) {
        k = snprintf(tmp, sizeof(tmp), " rot=%d", g_rotation);
        if (k > 0) buf_append(buf, len, cap, tmp, (size_t) k);
    }
    buf_append(buf, len, cap, "]\n", 2);
    /* V7/H10 #632 (2-oct): los hijos, por ORDEN DE ALTA —handle creciente: los handles son monótonos—, no por ranura.
     * Desde G2 las ranuras se reutilizan, y un hijo nuevo en la ranura de uno borrado salía ANTES que sus hermanos
     * mayores; la VM-Java los recorre por alta: «crear A y B, borrar A, crear C» volcaba C, B aquí y B, C allí. */
    int ultimo = 0;
    for (;;) {
        int sig = 0;
        for (int i = 0; i < g_node_count; i++)
            if (g_nodes[i].used && g_nodes[i].parent == handle && g_nodes[i].handle > ultimo
                && (sig == 0 || g_nodes[i].handle < sig))
                sig = g_nodes[i].handle;
        if (sig == 0) break;
        dump_node(buf, len, cap, sig, depth + 1);
        ultimo = sig;
    }
}
size_t bpvm_gui_dump_tree(char** out) {
    char* buf = NULL; size_t len = 0, cap = 0;
    if (g_screen != 0) dump_node(&buf, &len, &cap, g_screen, 0);
    if (!buf) { buf = (char*) bpvm_malloc(1); if (buf) buf[0] = '\0'; }
    *out = buf;
    return len;
}

#endif /* !BPVM_GUI_PACK */
