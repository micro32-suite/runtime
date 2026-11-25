/* bpvm_version.h — V9 #907 (25-nov): LA VERSIÓN DE BASICPLUS de esta VM, la de cualquier imagen que se compile con ella.
 *
 * La dice el HELLO (`version`, en bpvm_repl.c), y el IDE avisa si no es la suya: una imagen repone en cada arranque sus
 * módulos de /lib, delante de los del Stdlib.pack, y con una de otra versión lo nuevo no enlaza, sin que nada dijera por qué.
 *
 * Es la misma que el <version> de toolchain/BpIde/pom.xml —otro repositorio, por eso va aquí otra vez—, y la vigila
 * scripts/check_mods_embebidos.py (en la red): si una se sube y la otra no, no está en verde. Se sube con ella
 * (docs/PUBLICAR.md); entre dos versiones, las dos dicen la última publicada. */
#ifndef BPVM_VERSION_H
#define BPVM_VERSION_H

#define BPVM_VERSION "8.1"

/* El rótulo que lleva delante, en la imagen, para encontrarla sin ejecutarla (check_mods_embebidos.py --imagenes: las de
 * un paquete, todas de la suya). Por el cable va sólo el número. */
#define BPVM_VERSION_ROTULO "BasicPlus:"

#endif /* BPVM_VERSION_H */
