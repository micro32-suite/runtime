"""check_mods_embebidos.py — ¿la stdlib EMBEBIDA en las imágenes es la de bpstdlib? (8-oct-2026)

POR QUÉ EXISTE. La imagen de cada familia lleva su stdlib de fábrica en un C GENERADO (pico/pico_mods.c,
esp32/common/esp32_mods.c, stm32/port/stm32_mods.c: scripts/regen_mods.sh con el envoltorio de cada familia), y al
arrancar REPONE en /lib su copia cuando la de la placa es de la misma generación con otro CRC (src/bpvm_mods.c, #466).
El 8-oct, al preparar el lote de placas de #668 y #667, los tres generados eran del 2-oct: una placa grabada con ellos
habría vuelto en cada arranque a un Core sin __destruye y a unas clases sin destructores —#668 y #667 apagados en la
placa sin decirlo más que en el log—. Nada lo miraba: los generados cachean por fuente, como los .mod de las pruebas.

QUÉ MIRA. Cada módulo de la tabla de cada generado (`{ "/lib/X.mod", x_mod, sizeof x_mod }`) contra bpstdlib/X.mod,
byte a byte. Los que no van a /lib (el Hello.mod de muestra de la Pico, en /app) no son de la stdlib: no se miran.

Y las IMÁGENES ya construidas (V9 #910, 25-nov), con --imagenes <carpeta>: las de un paquete, por su nombre
(bpvm_pico.uf2, bpvm_esp32*_merged.bin, bpvm_stm32_*.bin). El ZIP de prueba de la V8.5 llevaba las nueve de la V8.1
—dist/firmware no se toca hasta publicar—, y nadie lo dijo: una placa grabada con ellas repone en cada arranque la I2c de
antes, delante de la del Stdlib.pack, y los programas del H3 no enlazan.

Y LA VERSIÓN (V9 #907, 25-nov): la que dice la imagen en el HELLO (BPVM_VERSION, en include/bpvm_version.h) es la del
producto, el <version> de toolchain/BpIde/pom.xml —están en dos repositorios, y son la misma—; y con --imagenes, que cada
imagen lleve esa dentro.

    python bpgenvm-c/scripts/check_mods_embebidos.py      # 0: todo igual; 1: alguno distinto (y cómo regenerarlo)
    python bpgenvm-c/scripts/check_mods_embebidos.py --imagenes dist/firmware
"""
import os
import re
import struct
import sys

AQUI = os.path.dirname(os.path.abspath(__file__))
BPGEN = os.path.dirname(AQUI)
RAIZ = os.path.dirname(BPGEN)
STDLIB = os.path.join(RAIZ, "bpstdlib")
FAMILIAS = [
    ("pico", os.path.join(BPGEN, "pico", "pico_mods.c"), "bash bpgenvm-c/pico/scripts/regen_pico_mods.sh"),
    ("esp32", os.path.join(BPGEN, "esp32", "common", "esp32_mods.c"), "bash bpgenvm-c/esp32/scripts/regen_esp32_mods.sh"),
    ("stm32", os.path.join(BPGEN, "stm32", "port", "stm32_mods.c"), "bash bpgenvm-c/stm32/scripts/regen_stm32_mods.sh"),
]
BLOB = re.compile(r"static const unsigned char (\w+)\[\] = \{(.*?)\};", re.S)
TABLA = re.compile(r'\{\s*"(/lib/[^"]+\.mod)",\s*(\w+),\s*sizeof\s+\w+\s*\}')


def blobs(texto):
    out = {}
    for nombre, cuerpo in BLOB.findall(texto):
        out[nombre] = bytes(int(h, 16) for h in re.findall(r"0x([0-9a-fA-F]{2})", cuerpo))
    return out


def carga_de(fichero):
    """Los bytes que van a la flash: los de un .uf2, sin sus cabeceras (bloques de 512 con hasta 476 dentro)."""
    datos = open(fichero, "rb").read()
    if not fichero.endswith(".uf2"):
        return datos
    out = bytearray()
    for i in range(0, len(datos) - 511, 512):
        magia, _, _, _, n = struct.unpack_from("<IIIII", datos, i)
        if magia == 0x0A324655 and n <= 476:
            out += datos[i + 32:i + 32 + n]
    return bytes(out)


def version_de_la_vm():
    """La de include/bpvm_version.h: el rótulo que la lleva delante en la imagen, y el número."""
    h = open(os.path.join(BPGEN, "include", "bpvm_version.h"), encoding="utf-8").read()
    return (re.search(r'#define\s+BPVM_VERSION_ROTULO\s+"([^"]+)"', h).group(1),
            re.search(r'#define\s+BPVM_VERSION\s+"([^"]+)"', h).group(1))


def version_del_pom():
    pom = open(os.path.join(RAIZ, "toolchain", "BpIde", "pom.xml"), encoding="utf-8").read()
    return re.search(r"<version>([^<]+)</version>", pom).group(1)


def version_de_la_imagen(datos, rotulo):
    """La que lleva dentro ("": ninguna, es anterior a la 8.5). La del .uf2 de la Pico lleva dos firmwares: las dos."""
    suyas = sorted(set(re.findall(re.escape(rotulo.encode()) + rb"([0-9.]+)\x00", datos)))
    return " y la ".join(v.decode() for v in suyas)


def imagenes(carpeta):
    malas = 0
    rotulo, _ = version_de_la_vm()
    la_mia = version_del_pom()
    for f in sorted(os.listdir(carpeta)):
        m = re.match(r"bpvm_(pico|esp32|stm32)\w*\.(uf2|bin)$", f)
        if not m:
            continue
        ruta = [r for fam, r, _ in FAMILIAS if fam == m.group(1)][0]
        tabla = TABLA.findall(open(ruta, "r", encoding="utf-8", errors="replace").read())
        datos = carga_de(os.path.join(carpeta, f))
        faltan = []
        for destino, _ in tabla:
            nombre = os.path.basename(destino)
            if open(os.path.join(STDLIB, nombre), "rb").read() not in datos:
                faltan.append(nombre)
        suya = version_de_la_imagen(datos, rotulo)
        mal = []
        if suya != la_mia:
            mal.append(("dice que es la " + suya if suya else "no dice su versión (es anterior a la 8.5)")
                       + ", y el producto es la " + la_mia)
        if faltan:
            mal.append("no lleva la de hoy de %s" % ", ".join(faltan))
        if mal:
            malas += 1
            print("FALLO %s: %s" % (f, "; ".join(mal)))
        else:
            print("ok  %s: la %s, y sus %d módulos son los de bpstdlib" % (f, suya, len(tabla)))
    return 1 if malas else 0


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--imagenes":
        return imagenes(sys.argv[2])
    malas = 0
    vm, producto = version_de_la_vm()[1], version_del_pom()
    if vm != producto:
        malas += 1
        print("FALLO la versión: las imágenes dirían la %s (bpgenvm-c/include/bpvm_version.h) y el producto es la %s"
              " (toolchain/BpIde/pom.xml)" % (vm, producto))
    else:
        print("ok  la versión: la de las imágenes y la del producto, la misma (%s)" % vm)
    for fam, ruta, regen in FAMILIAS:
        if not os.path.exists(ruta):
            print("FALLO %s: no existe %s" % (fam, ruta))
            malas += 1
            continue
        texto = open(ruta, "r", encoding="utf-8", errors="replace").read()
        b = blobs(texto)
        tabla = TABLA.findall(texto)
        distintos = []
        for destino, var in tabla:
            nombre = os.path.basename(destino)
            fuente = os.path.join(STDLIB, nombre)
            if not os.path.exists(fuente):
                distintos.append("%s (no está en bpstdlib)" % nombre)
                continue
            if b.get(var) != open(fuente, "rb").read():
                distintos.append(nombre)
        if distintos:
            malas += 1
            print("FALLO %s: %d de %d módulos embebidos NO son los de bpstdlib: %s — regenerar con: %s"
                  % (fam, len(distintos), len(tabla), ", ".join(distintos), regen))
        else:
            print("ok  %s: los %d módulos embebidos son los de bpstdlib" % (fam, len(tabla)))
    return 1 if malas else 0


if __name__ == "__main__":
    sys.exit(main())
