"""wire_serie.py — cliente del wire v1 POR SERIE, y que NO es el IDE.

POR QUE EXISTE (#379). La ficha decia que el wire «se desincroniza tras el Stop»
y su paso 1 era: *¿esta colgado el device o el IDE?* — y nunca se hizo, porque no
habia forma de preguntarle a la placa sin el IDE por medio. Con esto, un cuelgue
se parte en dos en diez segundos: si la placa contesta, lo colgado es el IDE.

No pretende ser un cliente completo: son los verbos que hacen falta para
diagnosticar (HELLO, PING, LIST, INFO, RUN, KILL, LOG_DUMP; y la SD: `sd` y `sdmount`, V7/H3).

    python tools/wire_serie.py COM3 info
    python tools/wire_serie.py COM3 log
    python tools/wire_serie.py COM3 ciclo /app/Bench.mod 8

⚠️ Desde Git Bash, un argumento que empieza por "/" lo convierte MSYS en una ruta
de Windows y la placa contesta NOT_FOUND. Usa `MSYS_NO_PATHCONV=1` o cmd.

⚠️ EL PUERTO YA NO REINICIA LA PLACA (23-sep). Hasta hoy, cada invocacion era un
arranque nuevo: el puente USB-UART del P4 y de la S3 lleva DTR/RTS al EN del chip
(como espera esptool), y el USB-Serial-JTAG de la C5 tiene la misma logica por
dentro; pyserial abre con DTR y RTS ACTIVOS y Windows los suelta al cerrar. En la
C5 el reinicio llegaba AL CERRAR (medido: dos `info` separados 10 s dan 142 s y
luego 9,5 s de uptime) —o sea que un `run` dejaba el programa en marcha mientras
escuchaba y lo MATABA al terminar, con la pantalla aun pintada—; eso costo una
tarde persiguiendo un «tactil que se cuelga tras horas» que no existia.
Ahora el puerto se abre con DTR y RTS APAGADOS (se fijan ANTES de abrir: no se
mueven ni al abrir ni al cerrar), y la placa solo se reinicia cuando se pide:
`reset` (el verbo del wire) o `resetcable` (RTS 200 ms, como esptool: vale aunque
corra un programa —durante un RUN el wire no atiende— o la placa no conteste).
Consecuencia: lo que se hace «una vez por arranque» —cargar los packs, leer el
ENV— necesita un reset explicito tras `pack`/`packdel`/`env` (como ya pasaba con
el P4 por COM15).

POR LA RED (V8/H3, 6-nov): donde va el puerto, la direccion de la placa. Los verbos son los mismos.

    python tools/wire_serie.py 192.168.1.53 info
    python tools/wire_serie.py 192.168.1.53:3333 run /app/Bench.mod
    python tools/wire_serie.py buscar            las placas de la red, las que contesten en 1,5 s

Verbos de packs y env (F1, 12-sep): `packs` (PACK_LS), `pack <f.pack> [arm|riscv]`
(graba; con arch PODA y SELLA como el panel del IDE, via toolchain/tools/packtool/PackTool),
`packfmt` (PACK_FORMAT: pide OK a Eduardo), `env [clave valor | clave -]`, `reset`,
`resetcable`.
"""
import json, select, socket, sys, time

try:
    import serial
except ImportError:
    serial = None        # por la red no hace falta; por el puerto, lo dice Wire

PUERTO_RED = 3333


class CableRed:
    """Un socket con la cara de serial.Serial que usa Wire: read y write, in_waiting, y lo demas, que no hace nada."""
    dtr = rts = False

    def __init__(self, destino, plazo=0.2):
        host, _, puerto = destino.partition(":")
        self.k = socket.create_connection((host, int(puerto or PUERTO_RED)), timeout=5)
        self.k.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.k.settimeout(plazo)

    def write(self, datos):
        self.k.sendall(datos)

    def read(self, n=1):
        try:
            return self.k.recv(n)
        except socket.timeout:
            return b""

    @property
    def in_waiting(self):
        if not select.select([self.k], [], [], 0)[0]:
            return 0
        return 4096      # no se sabe cuanto, y read devuelve lo que haya

    def reset_input_buffer(self):
        while self.in_waiting and self.read(4096):
            pass

    def close(self):
        self.k.close()


def es_puerto_serie(nombre):
    return nombre.upper().startswith("COM") or nombre.startswith("/dev/")


class Wire:
    def __init__(self, port, baud=115200):
        self.buf = b""
        self.id = 0
        self.otros = []
        self.basura = []
        self.pend = []
        self.trozo = 0       # #495: el trozo y la ventana que anuncia la placa en el HELLO (0 = no los anuncia)
        self.ventana = 0
        self.roto = None     # #841: la excepcion del puerto, si se cayo con lineas ya recibidas (lines la entrega despues)
        if not es_puerto_serie(port):
            self.s = CableRed(port)
            return
        if serial is None:
            sys.exit("falta pyserial — usa el python del ESP-IDF, que ya lo trae")
        # DTR y RTS apagados ANTES de abrir: ni el EN del puente ni la logica del
        # USB-Serial-JTAG ven un flanco, al abrir ni al cerrar (ver la cabecera).
        self.s = serial.Serial()
        self.s.port, self.s.baudrate, self.s.timeout = port, baud, 0.2
        self.s.dtr = False
        self.s.rts = False
        self.s.open()
        # 24-sep: la Pico/Metro (CDC de TinyUSB, VID 2E8A) no transmite sin DTR: con él apagado,
        # info/log/reset no le llegaban. A ella se le enciende ya abierta (no la reinicia).
        from serial.tools import list_ports   # sin ligar `serial` como local de __init__
        if any(p.device == port and p.vid == 0x2E8A for p in list_ports.comports()):
            self.s.dtr = True
        time.sleep(0.3)
        self.s.reset_input_buffer()

    def send(self, typ, **f):
        self.id += 1
        f.update(type=typ, id=self.id)
        self.s.write((json.dumps(f) + "\n").encode())
        return self.id

    def lines(self, secs):
        """Los mensajes que llegan en `secs`. #841 (18-nov): lee LO QUE HAYA (in_waiting, o 1). Un read(4096) con plazo
        no vuelve hasta agotarlo, y si mientras tanto el puerto se va (la Pico al reiniciarse: su USB desaparece a los
        ~0,19 s de un RESET), pyserial lanza y tira lo que ya había llegado: el RESET_REPLY de la Pico, a los 0,08 s, no
        se veía nunca. Y si el puerto se cae, lo ya recibido se entrega en esta llamada y la siguiente lanza la excepción
        (como la tanda, su «hallazgo 5»)."""
        if self.roto is not None and not self.pend:
            e, self.roto = self.roto, None
            raise e
        out, t0 = self.pend, time.time()
        self.pend = []
        while time.time() - t0 < secs:
            try:
                c = self.s.read(self.s.in_waiting or 1)
            except (EOFError, OSError) as e:
                if not out:
                    raise
                self.roto = e
                break
            if c:
                self.buf += c
            while b"\n" in self.buf:
                ln, self.buf = self.buf.split(b"\n", 1)
                ln = ln.strip()
                if ln.startswith(b"{"):
                    try:
                        out.append(json.loads(ln.decode("utf-8", "replace")))
                    except Exception:
                        self.basura.append(ln[:200])
                else:
                    self.basura.append(ln[:200])
        return out

    def _bocado(self):
        """Lo que haya en el puerto EN CUANTO haya algo (o a los 0,2 s del plazo si no llega nada), en mensajes."""
        c = self.s.read(self.s.in_waiting or 1)
        if c:
            self.buf += c
        out = []
        while b"\n" in self.buf:
            ln, self.buf = self.buf.split(b"\n", 1)
            ln = ln.strip()
            if ln.startswith(b"{"):
                try:
                    out.append(json.loads(ln.decode("utf-8", "replace")))
                except Exception:
                    self.basura.append(ln[:200])
            else:
                self.basura.append(ln[:200])
        return out

    def esperar(self, typ, secs):
        """Espera un tipo. GUARDA lo demas en self.otros: tirar la respuesta que
        no encaja es como se pierden los diagnosticos (me paso escribiendo esto:
        la placa contestaba ERROR/NOT_FOUND y yo veia 'sin respuesta').
        #495 (1-oct): vuelve EN CUANTO llega la respuesta. Antes leía el puerto a vueltas de lines(0.2), y un
        read(4096) con plazo de 0,2 s no vuelve hasta tener 4096 bytes o agotarlo: cada respuesta costaba 0,2 s
        aunque llegara en un milisegundo, y una medida hecha con esto medía su propia espera."""
        self.otros = []
        t0 = time.time()
        lote, self.pend = self.pend, []
        while True:
            for n, m in enumerate(lote):
                if m.get("type") == typ:
                    # la COLA del lote es respuesta tambien: tirarla fue el bug
                    self.pend = lote[n+1:]
                    return m
                self.otros.append(m)
            if time.time() - t0 >= secs:
                return None
            lote = self._bocado()

    def hola(self):
        self.send("HELLO", client="wire_serie", version=1)
        r = self.esperar("HELLO_REPLY", 3)
        if r:   # #495: el trozo y la ventana de la subida, si la placa los anuncia
            self.trozo, self.ventana = int(r.get("putChunk", 0) or 0), int(r.get("putWindow", 0) or 0)
        return r

    def close(self):
        try:
            self.s.close()
        except Exception:        # tras un resetcable el USB-Serial-JTAG se va y vuelve
            pass


def cmd_info(w, _):
    print(json.dumps(w.esperar("INFO_REPLY", 5) if w.send("INFO") else None, indent=2,
                     ensure_ascii=False))


def cmd_log(w, _):
    w.send("LOG_DUMP")
    r = w.esperar("LOG_DUMP_REPLY", 10)
    print(r.get("text", "") if r else "sin respuesta")


def cmd_list(w, _):
    w.send("LIST")
    r = w.esperar("LIST_REPLY", 10)
    for e in (r.get("entries") or []) if r else []:
        print("  %8s  %s" % (e.get("size"), e.get("name")))


def cmd_put(w, args):
    """Sube un fichero local a la placa. `put <local> [/ruta/remota]`."""
    import os
    local = args[0]
    remoto = args[1] if len(args) > 1 else ("/app/" + os.path.basename(local))
    data = open(local, "rb").read()
    w.id += 1
    cab = json.dumps({"type": "PUT", "id": w.id, "path": remoto, "bulk": len(data)})
    w.s.write((cab + "\n").encode() + data)        # cabecera + bytes CRUDOS detras

    r = w.esperar("PUT_REPLY", 20)
    print("put %s -> %s : %s" % (local, remoto,
          "ok (%d B)" % len(data) if r else "FALLO %s" % [m.get("message") for m in w.otros][:2]))
    return r is not None


def cmd_puts(w, args):
    """#294 - PUT por TROZOS, para ficheros que no caben en el scratch de la placa
    (Gui.mod son 44 KB y el PUT de un tiron los rechaza con «demasiado grande»).
    `puts <local> [/ruta/remota] [trozo]`.
    #495: sin `trozo`, el trozo y la VENTANA que anuncia la placa en el HELLO (hasta `ventana` trozos sin acuse);
    con `trozo`, o si la placa no anuncia nada, un acuse por trozo (4096 B por defecto)."""
    import os
    local = args[0]
    remoto = args[1] if len(args) > 1 else ("/app/" + os.path.basename(local))
    if len(args) > 2:
        trozo, ventana = int(args[2]), 1
    else:
        if not w.trozo:
            w.hola()
        trozo, ventana = (w.trozo, w.ventana) if w.trozo and w.ventana else (4096, 1)
    data = open(local, "rb").read()
    w.send("PUT_BEGIN", path=remoto, size=len(data))
    if w.esperar("PUT_BEGIN_REPLY", 15) is None:
        print("PUT_BEGIN fallo:", [(m.get("code"), m.get("message")) for m in w.otros][:2]); return
    enviados, en_vuelo, acusados = 0, 0, 0
    while enviados < len(data) or en_vuelo:
        while enviados < len(data) and en_vuelo < ventana:
            cacho = data[enviados:enviados + trozo]
            w.id += 1
            cab = json.dumps({"type": "PUT_DATA", "id": w.id, "bulk": len(cacho)})
            w.s.write((cab + chr(10)).encode() + cacho)
            enviados += len(cacho)
            en_vuelo += 1
        if w.esperar("PUT_DATA_REPLY", 15) is None:
            print("PUT_DATA fallo tras %d B acusados: %s" % (acusados, [(m.get("code"), m.get("message"))
                                                                     for m in w.otros][:2])); return
        en_vuelo -= 1
        acusados = min(len(data), acusados + trozo)
    w.send("PUT_END")
    r = w.esperar("PUT_END_REPLY", 20)
    print("puts %s -> %s : %s" % (local, remoto,
          ("ok (%s B)" % r.get("size")) if r else "FALLO al cerrar"))

def cmd_run(w, args):
    """Ejecuta un modulo y vuelca su salida hasta el EXITED."""
    mod = args[0]
    w.send("RUN", path=mod)
    if w.esperar("RUN_REPLY", 10) is None:
        print("el RUN no arranco:", [(m.get("code"), m.get("message")) for m in w.otros][:2]); return
    t0 = time.time(); otros = []
    while time.time() - t0 < (float(args[1]) if len(args) > 1 else 30):
        for m in w.lines(0.3):
            if m.get("type") == "OUTPUT": print(m.get("data", ""), end="")
            elif m.get("type") == "EXITED":
                # el POR QUE: tirarlo es como se pierden los diagnosticos.
                print("\n[EXITED %s exit=%s %s ms] %s" % (m.get("status"),
                      m.get("exitCode"), m.get("elapsedMs"),
                      m.get("errorMessage") or ""))
                if m.get("stackTrace"):      # V8 #582: dónde, en posiciones (tools/traza_dbg.py las hace líneas)
                    print("   traza: " + m["stackTrace"])
                return
            else:
                otros.append(m.get("type"))
    # el POR QUE: callar aqui es no distinguir "no ha pasado nada" de "se colgo".
    print("")
    print("[sin EXITED tras %s s] tipos que llegaron: %s" % (
          args[1] if len(args) > 1 else 30, sorted(set(otros)) or "ninguno"))
    for b in w.basura[-5:]:
        print("   basura:", b)


def cmd_get(w, args):
    """Baja un fichero y CRONOMETRA (V6/#473 punto 4: ¿abre una vez o una por trozo?).
    `get <remoto> [local]`: con segundo argumento, lo guarda (V6/C1).

    OJO, y me costo una medida invalida: NO se puede usar esperar() aqui. Ese trocea
    por lineas, asi que se COMIA el bulk crudo y lo tiraba a la basura — el control
    (littlefs, que si tiene read_stream) salia peor que el caso sospechoso, que es
    la senal de que el instrumento miente. Aqui se lee el byte crudo a mano."""
    import json as _json
    remoto = args[0]
    w.s.reset_input_buffer(); w.buf = b""
    t0 = time.time()
    w.send("GET", path=remoto)
    # 1. la linea de cabecera, byte a byte hasta el salto
    linea = b""
    tope = time.time() + 15
    while time.time() < tope:
        c = w.s.read(1)
        if not c: continue
        if c == b"\n":
            if linea.strip().startswith(b"{"): break
            linea = b""; continue
        linea += c
    try:
        r = _json.loads(linea.strip().decode("utf-8", "replace"))
    except Exception:
        print("GET %s: sin cabecera valida (%r)" % (remoto, linea[:120])); return
    if r.get("type") != "GET_REPLY":
        print("GET %s: %s %s" % (remoto, r.get("type"), r.get("message", ""))); return
    n = int(r.get("bulk", 0))
    # 2. exactamente n bytes crudos, sin interpretar nada
    datos = b""
    tope = time.time() + 120
    while len(datos) < n and time.time() < tope:
        c = w.s.read(min(4096, n - len(datos)))
        if c: datos += c
    ms = (time.time() - t0) * 1000.0
    kbs = (len(datos) / 1024.0) / (ms / 1000.0) if ms > 0 else 0
    estado = "completo" if len(datos) >= n else ("INCOMPLETO %d/%d" % (len(datos), n))
    print("GET %-22s %7d B  %8.0f ms  %6.1f KB/s  %s" % (remoto, n, ms, kbs, estado))
    # V6/C1 — `get <remoto> <local>` ademas GUARDA (la captura .shot se baja asi).
    # Solo si llego completo: un fichero corto con nombre bueno es el verde falso.
    if len(args) > 1:
        if len(datos) >= n:
            open(args[1], "wb").write(datos)
            print("   guardado en %s" % args[1])
        else:
            print("   NO guardado: incompleto")

def cmd_ciclo(w, args):
    """#379 — run -> stop -> INFO, N veces. Si el wire se desincronizara tras el
    Stop, el INFO de despues no llegaria."""
    mod = args[0] if args else "/app/Bench.mod"
    n = int(args[1]) if len(args) > 1 else 5
    w.send("KILL"); w.lines(1.5)          # por si quedo algo de una prueba anterior
    malos = 0
    for i in range(1, n + 1):
        w.send("RUN", path=mod)
        if w.esperar("RUN_REPLY", 6) is None:
            print("ciclo %d: el RUN no arranco. Llego: %s" % (
                i, [(m.get("type"), m.get("code"), m.get("message")) for m in w.otros][:3]))
            malos += 1
            continue
        time.sleep(0.6)                    # que este calculando de verdad
        t0 = time.time(); w.send("KILL"); ex = w.esperar("EXITED", 12)
        t_kill = (time.time() - t0) * 1000
        t1 = time.time(); w.send("INFO"); inf = w.esperar("INFO_REPLY", 6)
        t_info = (time.time() - t1) * 1000
        if ex is None or inf is None:
            malos += 1
        print("ciclo %d: EXITED %-8s (%4.0f ms)  INFO %-3s (%4.0f ms)  uptime=%s" % (
            i, (ex.get("status") if ex else "SIN RESPUESTA"), t_kill,
            ("ok" if inf else "NO"), t_info, (inf.get("uptimeMs") if inf else "-")))
    print("--- %d ciclos, %d con fallo ---" % (n, malos))


def listado_incompleto(r):
    """#539 — lo que el PACK_LS NO lista, dicho en una linea (None si lo lista todo).
    La placa lista como mucho 16: los vivos primero y, en el hueco, los borrados mas
    recientes; lo que no cabe lo cuenta en `omitted` y, de eso, lo vivo en
    `activeOmitted`. Una imagen anterior a #539 no manda esos campos y listaba los
    16 PRIMEROS de la cadena, que en una placa con historia son borrados."""
    filas, total = r.get("packs") or [], r.get("count") or 0
    if "omitted" not in r:
        if total > len(filas):
            return ("AVISO: se listan %d de %d y esta imagen no dice cuales faltan: pueden ser"
                    " packs VIVOS (#539: la imagen es anterior; regrabala)" % (len(filas), total))
        return None
    if r.get("activeOmitted"):
        return ("AVISO: %d pack(s) sin listar, %d de ellos VIVOS: hay mas vivos de los que caben"
                " en la respuesta (16)" % (r.get("omitted"), r.get("activeOmitted")))
    if r.get("omitted"):
        return "(y %d borrado(s) mas antiguos sin listar)" % r.get("omitted")
    return None


def cmd_packs(w, _):
    """Que packs hay grabados (PACK_LS)."""
    w.send("PACK_LS")
    r = w.esperar("PACK_LS_REPLY", 10)
    if r is None:
        print("PACK_LS:", [(m.get("code"), m.get("message")) for m in w.otros][:2]); return
    filas = r.get("packs") or []
    vivos = sum(1 for pk in filas if pk.get("active", True))
    if "omitted" in r:      # #539: con la cuenta de la placa, los vivos son TODOS
        vivos = "%d vivo(s)" % (vivos + (r.get("activeOmitted") or 0))
    else:                   # imagen anterior: sólo se sabe de los listados
        vivos = "%d vivo(s) listado(s)" % vivos
    print("zona %s B, libres %s, cadena %s, %s pack(s), %s" % (r.get("regionSize"), r.get("free"),
          "ok" if r.get("chainOk") else "ROTA", r.get("count"), vivos))
    for pk in filas:
        # V7/H6.c G2: un pack borrado sigue en la cadena (ocupa flash, y su RAM es
        # hueco) hasta formatear; decirlo es contar la verdad de la zona.
        print("  %-12s v%-8s %8s B  %s ficheros%s" % (pk.get("name"), pk.get("version"), pk.get("size"),
              pk.get("files"), "" if pk.get("active", True) else "   (BORRADO)"))
    falta = listado_incompleto(r)
    if falta:
        print("  " + falta)


def _entradas_pack(b):
    """Las entradas de un .pack por su indice (cabecera de 128 B, entradas de 48 B, big-endian: bpvm_pack.h), como
    compat/packs_abi.py: [(tipo, nombre, bytes)]. [] si no es un pack."""
    import struct
    if len(b) < 128 or b[0:4] != b"BPAK":
        return []
    total = min(struct.unpack(">I", b[8:12])[0], len(b))
    out, off = [], 128
    while off + 48 <= total and b[off:off + 4] != b"\xff\xff\xff\xff":
        nombre = b[off + 4:off + 36].split(b"\x00", 1)[0].decode("utf-8", "replace")
        largo = struct.unpack(">I", b[off + 36:off + 40])[0]
        datos = off + 48
        if largo > total - datos:
            break
        out.append((b[off:off + 4].split(b"\x00", 1)[0].decode("ascii", "replace"), nombre, b[datos:datos + largo]))
        off = datos + ((largo + 3) & ~3)
    return out


def _duenos_de_imports(mod):
    """Los duenos de lo que importa un .mod (MOD6 en adelante): `Str.toHex` -> `Str`. Como PackStep.duenosDeImports:
    la cabecera crece con la version (MOD6 8 enteros, MOD7 9, MOD8 y MOD9 11), luego `library` y luego `imports`
    (count, y por import dos UTF: el nombre y el fromPath). Un .mod que no se deje leer no aporta nada."""
    import struct
    out = []
    enteros = {b"MOD6": 8, b"MOD7": 9, b"MOD8": 11, b"MOD9": 11}.get(mod[0:4])
    if enteros is None:
        return out
    try:
        cab = struct.unpack(">%di" % enteros, mod[:4 * enteros])
        imp = mod[4 * enteros + cab[6]:4 * enteros + cab[6] + cab[3]]     # tras `library`; `importsSize` bytes
        q = 4
        for _ in range(struct.unpack(">i", imp[0:4])[0]):
            for k in (0, 1):
                n = struct.unpack(">H", imp[q:q + 2])[0]
                s = imp[q + 2:q + 2 + n].decode("utf-8", "replace")
                q += 2 + n
                p = s.rfind(".")
                if k == 0 and p > 0 and s[:p] not in out:
                    out.append(s[:p])
    except struct.error:
        pass
    return out


def stdlib_que_importa(img, stdlib_dir):
    """V7 #623 (8-oct): los modulos de la STDLIB que importan los de un pack y que el pack NO lleva -- los que tiene
    que poner la placa, del Stdlib.pack (XIP) o de /lib (a la RAM) --. La cuenta de PackStep.stdlibQueImporta (la del
    panel de Packs del IDE): desde #623 un pack LIBRERIA no lleva la stdlib. Vacia para el Stdlib.pack y para un pack
    PROGRAMA, que lo llevan todo."""
    import os
    ents = _entradas_pack(img)
    hay = set(nombre for tipo, nombre, _ in ents if tipo == "mod")
    usa = set()
    for tipo, _, datos in ents:
        if tipo == "mod":
            usa.update(d for d in _duenos_de_imports(datos) if d not in hay)
    return sorted(d for d in usa if os.path.isfile(os.path.join(stdlib_dir, d + ".mod")))


def _stat_nombre(w, fich):
    """STAT por nombre: True si la placa resuelve `fich` (/app, /lib o la zona de packs: bpvm_entry_resolve), False si
    contesta NOT_FOUND, None si no contesta. Vuelve en cuanto llega la respuesta (o el ERROR de esa peticion)."""
    mi = w.send("STAT", name=fich)
    t0 = time.time()
    while time.time() - t0 < 10:
        for m in w._bocado():
            if m.get("id") != mi:
                continue
            if m.get("type") == "STAT_REPLY":
                return bool(m.get("path"))
            if m.get("type") == "ERROR":
                return False if m.get("code") == "NOT_FOUND" else None
    return None


def avisar_stdlib(w, img):
    """V7 #623: si el pack usa modulos de la stdlib que no lleva y que la PLACA NO TIENE (STAT por nombre: ni en el FS
    ni en un pack), decirlo, como el panel de Packs del IDE. Solo esos: decir "usa Core" de cada pack en una placa sin
    el Stdlib.pack seria un aviso que salta siempre (Core esta en toda imagen). Se graba igual: es memoria, no un error."""
    import os
    faltan = []
    for m in stdlib_que_importa(img, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "bpstdlib")):
        tiene = _stat_nombre(w, m + ".mod")
        if tiene is None:
            print("AVISO: el pack usa %s de la stdlib y no lo lleva (#623), y la placa no contesta si lo tiene" % m)
        elif not tiene:
            faltan.append(m)
    if faltan:
        lo = "lo" if len(faltan) == 1 else "los"
        print("AVISO: el pack usa %s de la stdlib, no %s lleva (un pack libreria no lleva la stdlib, #623) y la placa"
              " no %s tiene: graba tambien el Stdlib.pack (wire_serie.py COMx pack packs/Stdlib.pack), o el RUN %s"
              " subira a /lib, a la RAM" % (", ".join(faltan), lo, lo, lo))


def cmd_pack(w, args):
    """Graba un .pack en la zona de packs (F1, 12-sep) por el MISMO camino que el
    panel de Packs del IDE: `pack <fichero.pack> [arch]`. Con `arch` (arm | riscv)
    se hace lo que hace el IDE con un pack que lleva motor nativo — PODAR las
    entradas de las otras familias (el tamano final se declara en el BEGIN) y
    SELLAR el motor para la direccion que la placa elige (flashAddr/ramBase del
    BEGIN_REPLY) — llamando a PackBurn.podar/sellar del frontend via un PackTool
    de scratchpad (`java -cp toolchain/lexer-java/target/classes;toolchain/pack/target/classes`).
    Sin `arch` se graba tal cual: vale para un pack SIN nativo. Un pack universal
    con .npk grabado tal cual NO sirve: la placa lo ve «SIN realojar».
    Variables: PACKTOOL_CP y PACKTOOL_DIR (donde este PackTool.class)."""
    import os, subprocess, tempfile
    arch = args[1] if len(args) > 1 else None
    raiz = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    cp = os.environ.get("PACKTOOL_CP", os.path.join(raiz, "toolchain", "lexer-java", "target", "classes") + ";"
                        + os.path.join(raiz, "toolchain", "pack", "target", "classes"))
    # PackTool.java vive en toolchain/tools/packtool/ y se compila a bpgenvm-c/build/packtool/ si falta
    pt = os.environ.get("PACKTOOL_DIR", os.path.join(raiz, "bpgenvm-c", "build", "packtool"))
    if not os.path.isfile(os.path.join(pt, "PackTool.class")):
        os.makedirs(pt, exist_ok=True)
        jc = subprocess.run(["javac", "-cp", cp, "-d", pt,
                             os.path.join(raiz, "toolchain", "tools", "packtool", "PackTool.java")],
                            capture_output=True, text=True)
        if jc.returncode != 0: print("javac PackTool:", jc.stderr[-400:]); return
    avisar_stdlib(w, open(args[0], "rb").read())       # V7 #623: la stdlib que no lleva, si la placa no la tiene
    tmpd = tempfile.mkdtemp(prefix="pack_")
    # 31-oct: Java escribe en la codificación de la consola (cp1252) y este script corre con `-X utf8`: la raya «—»
    # de su salida (0x97) rompía la lectura y el pack no se grababa. Que escriba en UTF-8, y leerlo sin romperse.
    java = ["java", "-Dfile.encoding=UTF-8", "-Dstdout.encoding=UTF-8", "-Dstderr.encoding=UTF-8"]
    if arch:
        podado = os.path.join(tmpd, "podado.pack")
        out = subprocess.run(java + ["-cp", cp + ";" + pt, "PackTool", "podar", args[0], arch, podado],
                             capture_output=True, text=True, encoding="utf-8", errors="replace")
        print(out.stdout.strip()); 
        if out.returncode != 0: print(out.stderr[-400:]); return
        img = open(podado, "rb").read()
    else:
        img = open(args[0], "rb").read()
    w.send("PACK_BURN_BEGIN", size=len(img))
    r = w.esperar("PACK_BURN_BEGIN_REPLY", 15)
    if r is None:
        print("PACK_BURN_BEGIN:", [(m.get("code"), m.get("message")) for m in w.otros][:2]); return
    if arch:
        flash, ram = r.get("flashAddr"), r.get("ramBase")
        if not flash:
            print("la placa no dice flashAddr en el BEGIN: no se puede sellar un motor nativo"); return
        sellado = os.path.join(tmpd, "sellado.pack")
        # V7/H6.c G1: ramSize (lo que queda desde el tope) para que un motor que no
        # cabe se diga ANTES de grabar, no al cargar.
        out = subprocess.run(java + ["-cp", cp + ";" + pt, "PackTool", "sellar", args[0], arch,
                                     str(flash), str(ram or 0), sellado, str(r.get("ramSize") or 0)],
                             capture_output=True, text=True, encoding="utf-8", errors="replace")
        print(out.stdout.strip())
        if out.returncode != 0: print(out.stderr[-400:]); return
        sell = open(sellado, "rb").read()
        if len(sell) != len(img):
            print("el sellado cambio el tamano (%d -> %d): no se envia" % (len(img), len(sell))); return
        img = sell
    trozo = int(r.get("chunkMax") or 1024)
    enviados = 0
    while enviados < len(img):
        cacho = img[enviados:enviados + trozo]
        w.id += 1
        cab = json.dumps({"type": "PACK_BURN_DATA", "id": w.id, "bulk": len(cacho)})
        w.s.write((cab + chr(10)).encode() + cacho)
        if w.esperar("PACK_BURN_DATA_REPLY", 20) is None:
            print("PACK_BURN_DATA fallo en %d B:" % enviados,
                  [(m.get("code"), m.get("message")) for m in w.otros][:2]); return
        enviados += len(cacho)
    w.send("PACK_BURN_END")
    r = w.esperar("PACK_BURN_END_REPLY", 30)
    print("pack %s : %s" % (args[0], ("grabado en offset %s (%d B)" % (r.get("offset"), len(img))) if r
          else "FALLO al cerrar %s" % [(m.get("code"), m.get("message")) for m in w.otros][:2]))
    avisa_reinicio(r)


def avisa_reinicio(r):
    """V7 #671 (8-oct): con motores ya cargados, un PACK_BURN_END, PACK_DEL o PACK_FORMAT reinicia la placa (sus tablas
    apuntaban a la zona de antes). La respuesta lo dice; aqui se cuenta, para no mandarle nada en esos segundos."""
    if r and r.get("reinicia"):
        print("  la placa tenia motores cargados y se REINICIA para cargar los de la zona nueva (#671): "
              "espera unos segundos antes del siguiente comando")


def cmd_env(w, args):
    """`env` lista el entorno de la placa; `env clave valor` fija una; `env clave -` la borra."""
    if not args:
        w.send("ENV_LS")
        r = w.esperar("ENV_LS_REPLY", 10)
        for e in (r.get("entries") or r.get("vars") or []) if r else []:
            print("  %s=%s" % (e.get("key"), e.get("value")))
        return
    if len(args) == 2 and args[1] == "-":
        w.send("ENV_DEL", key=args[0]); typ = "ENV_DEL_REPLY"
    else:
        w.send("ENV_SET", key=args[0], value=" ".join(args[1:])); typ = "ENV_SET_REPLY"
    r = w.esperar(typ, 10)
    print("%s %s: %s" % (typ[:-6], args[0], "ok" if r else "FALLO %s" % [(m.get("code"), m.get("message")) for m in w.otros][:2]))


def cmd_packdel(w, args):
    """V7/H6.c G2 — BORRA (tombstone) los packs VIVOS con ese nombre: PACK_LS para
    saber su offset y PACK_DEL. No libera flash —eso es formatear o compactar—,
    pero el pack deja de cargarse y, si era el de arriba, su RAM se reaprovecha
    (el tope de G1). Es lo que se hace antes de grabar la version nueva de un
    pack que ya esta, cuando no caben los dos."""
    if not args:
        print("uso: packdel <nombre del pack>"); return
    w.send("PACK_LS")
    r = w.esperar("PACK_LS_REPLY", 10)
    if r is None:
        print("PACK_LS:", [(m.get("code"), m.get("message")) for m in w.otros][:2]); return
    vivos = [pk for pk in (r.get("packs") or []) if pk.get("name") == args[0] and pk.get("active", True)]
    # #539 — si el listado deja VIVOS fuera (o la imagen no lo cuenta), un vivo con
    # ese nombre puede no estar en `vivos`: se dice, no se da por hecho que no hay.
    falta = listado_incompleto(r)
    dudoso = bool(falta) and ("omitted" not in r or bool(r.get("activeOmitted")))
    if dudoso:
        print("packdel: " + falta)
    if not vivos:
        print("packdel: no hay ningun pack VIVO llamado '%s'%s" % (args[0],
              " entre los listados" if dudoso else "")); return
    for pk in vivos:
        w.send("PACK_DEL", offset=int(pk.get("offset")))
        d = w.esperar("PACK_DEL_REPLY", 30)
        print("packdel %s @%s: %s" % (args[0], pk.get("offset"),
              "borrado" if d else "FALLO %s" % [(m.get("code"), m.get("message")) for m in w.otros][:2]))
        if d and d.get("reinicia"):   # V7 #671: la placa se reinicia; lo demas, tras volver
            avisa_reinicio(d)
            if len(vivos) > 1:
                print("  (los demas '%s', cuando vuelva: lanza packdel otra vez)" % args[0])
            break


def cmd_packformat(w, _):
    """PACK_FORMAT: deja la zona de packs VACIA (borra todo lo grabado). Pide
    confirm=YES en el wire; aqui la confirmacion es haberlo tecleado."""
    w.send("PACK_FORMAT", confirm="YES")
    r = w.esperar("PACK_FORMAT_REPLY", 120)
    print("packformat:", "zona vacia" if r else "FALLO %s" % [(m.get("code"), m.get("message")) for m in w.otros][:2])


def cmd_part(w, args):
    """V7/H11 (21-sep) — las particiones de la zona de datos, para APROVISIONAR una placa
    VIRGEN sin el IDE: `part` (PART_LS), `part defaults` (lo que la placa propone) y
    `part apply [fs_bytes]` (PART_APPLY con el FS propuesto, o el que se diga; packs = el
    resto). Hasta hoy solo lo hacia el BoardMgr del IDE, y una placa nueva arrancaba
    «DEGRADADO: falta algun tamano» sin forma de contestarle desde aqui."""
    if not args:
        w.send("PART_LS")
        r = w.esperar("PART_LS_REPLY", 10)
        print(json.dumps(r, indent=2) if r else "sin PART_LS_REPLY %s" % [(m.get("code"), m.get("message")) for m in w.otros][:2])
        return
    w.send("PART_DEFAULTS")
    d = w.esperar("PART_DEFAULTS_REPLY", 10)
    if not d:
        print("sin PART_DEFAULTS_REPLY", [(m.get("code"), m.get("message")) for m in w.otros][:2]); return
    parts = {e.get("name"): int(e.get("size") or 0) for e in d.get("parts") or []}
    print("propone:", parts)
    if args[0] == "defaults":
        return
    if args[0] != "apply":
        print("uso: part | part defaults | part apply [fs_bytes]"); return
    fs = int(args[1]) if len(args) > 1 else parts.get("fs", 0)
    w.send("PART_APPLY", fs=fs)
    r = w.esperar("PART_APPLY_REPLY", 30)
    print("apply fs=%d:" % fs, "ok %s" % json.dumps(r) if r else "FALLO %s" % [(m.get("code"), m.get("message")) for m in w.otros][:2])


def cmd_reset(w, _):
    """El verbo RESET del wire (reinicia la placa; el USB puede irse y volver)."""
    w.send("RESET")
    r = w.esperar("RESET_REPLY", 5)
    print("reset:", "aceptado" if r else "sin RESET_REPLY (la placa puede haber reiniciado antes de contestar)")


def cmd_resetcable(w, _):
    """Reinicio POR EL CABLE, como esptool: RTS 200 ms con DTR apagado (el EN del puente
    USB-UART, o la logica del USB-Serial-JTAG). Vale aunque corra un programa o la placa
    no conteste; `reset` es el verbo del wire y necesita que el wire atienda."""
    def rts(v):
        w.s.rts = v
        w.s.dtr = w.s.dtr    # usbser.sys (Windows) no manda el RTS nuevo sin tocar DTR (esptool)
    w.s.dtr = False
    rts(True)
    time.sleep(0.2)          # 200 ms, como esptool con el USB-Serial-JTAG
    rts(False)
    time.sleep(0.2)
    print("resetcable: RTS 200 ms (la placa arranca de nuevo; el USB puede irse y volver)")


def cmd_sd(w, _):
    """V7/H3 — SD_INFO: la tarjeta de la placa, el DIAGNOSTICO (no monta nada). Lo que enseña el
    explorador del IDE con `sd`, en crudo: `ok`, `motivo`, `medio`, la identidad y el sector 0."""
    w.send("SD_INFO")
    r = w.esperar("SD_INFO_REPLY", 20)
    print(json.dumps(r, indent=2, ensure_ascii=False) if r
          else "sin respuesta %s" % [(m.get("code"), m.get("message")) for m in w.otros][:2])


def cmd_sdmount(w, _):
    """V7/H3 — SD_MOUNT: monta la tarjeta en /sd a mano (el arranque ya monta si la hay)."""
    w.send("SD_MOUNT")
    r = w.esperar("SD_MOUNT_REPLY", 30)
    print(json.dumps(r, indent=2, ensure_ascii=False) if r
          else "sin respuesta %s" % [(m.get("code"), m.get("message")) for m in w.otros][:2])


def cmd_packfmt(w, _):
    """PACK_FORMAT: deja la zona de packs VACIA (borra todos). Pide OK a Eduardo antes."""
    w.send("PACK_FORMAT", confirm="YES")
    r = w.esperar("PACK_FORMAT_REPLY", 60)
    print("PACK_FORMAT:", "ok" if r else "FALLO %s" % [(m.get("code"), m.get("message")) for m in w.otros][:2])
    avisa_reinicio(r)


COMANDOS = {"info": cmd_info, "log": cmd_log, "list": cmd_list, "ciclo": cmd_ciclo,
            "put": cmd_put, "puts": cmd_puts, "run": cmd_run, "get": cmd_get,
            "packs": cmd_packs, "pack": cmd_pack, "packfmt": cmd_packfmt, "packdel": cmd_packdel,
            "env": cmd_env, "part": cmd_part, "reset": cmd_reset, "resetcable": cmd_resetcable,
            "sd": cmd_sd, "sdmount": cmd_sdmount}

def buscar(segundos=1.5):
    """V8/H3 — las placas de la red: un FIND a toda la red, por UDP, y contesta cada una. Devuelve sus respuestas.
    Se pregunta varias veces: por la WiFi una difusion no lleva acuse, y se pierde."""
    k = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    k.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    k.settimeout(0.2)
    placas, t0, proxima = {}, time.time(), 0.0
    while time.time() - t0 < segundos:
        if time.time() >= proxima:
            k.sendto(b'{"type":"FIND"}\n', ("255.255.255.255", PUERTO_RED))
            proxima = time.time() + 0.4
        try:
            datos, de = k.recvfrom(512)
        except socket.timeout:
            continue
        try:
            m = json.loads(datos.decode("utf-8", "replace"))
        except ValueError:
            continue
        if m.get("type") == "FIND_REPLY":
            placas[m.get("uniqueId")] = m
    k.close()
    return list(placas.values())


if __name__ == "__main__":
    if len(sys.argv) >= 2 and sys.argv[1] == "buscar":
        hay = buscar()
        for m in hay:
            print("%-16s %-22s %-10s %s" % ("%s:%s" % (m.get("ip"), m.get("port")), m.get("name"), m.get("micro"), m.get("uniqueId")))
        print("%d placa(s)" % len(hay))
        sys.exit(0)
    if len(sys.argv) < 3 or sys.argv[2] not in COMANDOS:
        sys.exit(__doc__ + "\ncomandos: " + " ".join(COMANDOS))
    w = Wire(sys.argv[1])
    h = w.hola()
    if h is None:
        print("(sin HELLO_REPLY — la placa no contesta o no es el puerto del wire)")
    elif sys.argv[2] == "info":
        # 30-sep: el HELLO dice qué firmware es (serverBuild) y qué declara saber hacer (capabilities); V9 #907: y de qué
        # versión de BasicPlus (una imagen que no la dice es anterior a la 8.5).
        print("HELLO: %s %s version=%s capabilities=%s" % (h.get("serverName"), h.get("serverBuild"), h.get("version") or "?",
                                                           json.dumps(h.get("capabilities"))))
    COMANDOS[sys.argv[2]](w, sys.argv[3:])
    w.close()
