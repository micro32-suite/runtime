#!/usr/bin/env python3
# sim_packs_fichero_smoke.py — V9 #809: la zona de packs del micro simulado, PERMANENTE (`--packs-file=F`).
# Hasta V9 la zona era RAM: se rellenaba al arrancar con los --pack= y lo que se grababa por el cable (el panel de Packs
# del IDE) se perdía al cerrar. Ahora el fichero es un espejo de la zona, byte a byte: se carga al arrancar y cada
# borrado o escritura de la zona va también al fichero. Lo que se comprueba, con el simulador muerto como lo para el
# IDE (terminate) entre paso y paso:
#   1. sin el fichero: la zona, virgen (0 packs), y el fichero, creado: toda la zona, a 0xFF;
#   2. un pack grabado por el cable (BEGIN → DATA×n → END): al volver con el mismo fichero, sigue ahí, válido y activo;
#   3. PACK_FORMAT: al volver, 0 packs (lo que se borra también se queda);
#   4. un --pack= con el fichero virgen: queda en el fichero, y al volver SIN el --pack=, sigue;
#   5. un fichero de otro tamaño (de otra versión, roto…): la zona, virgen, y el fichero, rehecho.
# No necesita placa ni el IDE. Sale 0 si todo pasa.
#
#   python tools/sim_packs_fichero_smoke.py
import json, os, shutil, socket, subprocess, sys, tempfile, time

try: sys.stdout.reconfigure(encoding="utf-8")   # consola Windows cp1252 → UTF-8
except Exception: pass

PORT = 5113
HERE = os.path.dirname(os.path.abspath(__file__))
SIM  = os.path.join(HERE, "..", "build", "bpvm-sim.exe")
if not os.path.exists(SIM):
    SIM = SIM[:-4]  # sin .exe (Linux/mac)
SIM  = os.environ.get("BPVM_SIM") or SIM   # compat.sh: el sim que construye la red
FIX  = os.path.join(HERE, "..", "samples", "PackFixB.pack")
ZONA = 1024 * 1024                         # PACKS_REGION_SIZE de bpvm_sim.c

fails = 0
def check(cond, msg):
    global fails
    print(("  ok  : " if cond else "  FAIL: ") + msg)
    if not cond: fails += 1

class Wire:
    def __init__(self, sock):
        self.s = sock; self.buf = b""; self.id = 0
    def _reply(self):
        while b"\n" not in self.buf:
            chunk = self.s.recv(4096)
            if not chunk: raise EOFError("el sim cerró la conexión")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode())
    def call(self, typ, **fields):
        self.id += 1
        fields.update(type=typ, id=self.id)
        self.s.sendall((json.dumps(fields) + "\n").encode())
        return self._reply()
    def call_bulk(self, typ, data, **fields):
        self.id += 1
        fields.update(type=typ, id=self.id, bulk=len(data))
        self.s.sendall((json.dumps(fields) + "\n").encode() + data)
        return self._reply()

def main():
    dir_ = tempfile.mkdtemp(prefix="simpacks_")
    flash = os.path.join(dir_, "micro.flash")
    packs = os.path.join(dir_, "micro.packs")
    vivo = {"proc": None, "sock": None}

    def arranca(extra=()):
        vivo["proc"] = subprocess.Popen([SIM, "--port=%d" % PORT, "--flash-file=" + flash,
                                         "--packs-file=" + packs] + list(extra),
                                        stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        for _ in range(50):          # esperar a que escuche
            try:
                vivo["sock"] = socket.create_connection(("127.0.0.1", PORT), timeout=1.0)
                w = Wire(vivo["sock"])
                w.call("HELLO", protoVersion=1, clientName="smoke809")
                return w
            except OSError:
                time.sleep(0.1)
        return None

    def mata():
        """Como lo para el IDE (SimRunner.stop: destroy): sin despedirse."""
        try: vivo["sock"].close()
        except Exception: pass
        vivo["proc"].terminate()
        try: vivo["proc"].wait(timeout=3)
        except subprocess.TimeoutExpired: vivo["proc"].kill()

    def lista(w):
        r = w.call("PACK_LS")
        return r.get("count"), [p.get("name") for p in r.get("packs", [])], r.get("chainOk")

    try:
        # 1. Sin el fichero: zona virgen, y el fichero creado, todo a 0xFF.
        w = arranca()
        if w is None:
            print("FAIL: el sim no aceptó conexión"); return 1
        n, nombres, sana = lista(w)
        check(n == 0 and sana is True, "1. sin el fichero: zona virgen (0 packs, cadena sana)")
        datos = open(packs, "rb").read() if os.path.exists(packs) else b""
        check(len(datos) == ZONA and datos.count(b"\xff") == ZONA, "1. el fichero, creado: %d bytes a 0xFF" % ZONA)

        # 2. Un pack por el cable; muerto y vuelta: sigue.
        img = open(FIX, "rb").read()
        r = w.call("PACK_BURN_BEGIN", size=len(img))
        okb = r.get("type") == "PACK_BURN_BEGIN_REPLY"
        for o in range(0, len(img), 1024):
            r = w.call_bulk("PACK_BURN_DATA", img[o:o+1024])
            okb = okb and r.get("type") == "PACK_BURN_DATA_REPLY"
        r = w.call("PACK_BURN_END")
        okb = okb and r.get("type") == "PACK_BURN_END_REPLY"
        check(okb and lista(w)[1] == ["PackFixB"], "2. PackFixB, grabado por el cable")
        mata()
        w = arranca()
        r = w.call("PACK_LS")
        p = (r.get("packs") or [{}])[0]
        check(r.get("count") == 1 and p.get("name") == "PackFixB" and p.get("crcOk") is True and p.get("active") is True,
              "2. al volver con el mismo fichero: PackFixB sigue, válido y activo")

        # 3. PACK_FORMAT; muerto y vuelta: 0 packs.
        r = w.call("PACK_FORMAT", confirm="YES")
        check(r.get("type") == "PACK_FORMAT_REPLY", "3. PACK_FORMAT")
        mata()
        w = arranca()
        n, nombres, sana = lista(w)
        check(n == 0 and sana is True, "3. al volver: 0 packs (el borrado también se queda)")
        mata()

        # 4. --pack= con el fichero virgen: queda en el fichero; al volver sin el --pack=, sigue.
        os.remove(packs)
        w = arranca(["--pack=" + FIX])
        check(w is not None and lista(w)[1] == ["PackFixB"], "4. con --pack= y el fichero virgen: grabado")
        mata()
        w = arranca()
        check(lista(w)[1] == ["PackFixB"], "4. al volver SIN el --pack=: sigue")
        mata()

        # 5. Un fichero de otro tamaño: zona virgen, y el fichero rehecho.
        open(packs, "wb").write(b"no soy una zona")
        w = arranca()
        n, nombres, sana = lista(w)
        check(n == 0 and sana is True, "5. un fichero de otro tamaño: zona virgen")
        check(os.path.getsize(packs) == ZONA, "5. y el fichero, rehecho (%d bytes)" % ZONA)
        mata()
    finally:
        try: mata()
        except Exception: pass
        shutil.rmtree(dir_, ignore_errors=True)

    print("sim packs fichero (#809): %s" % ("OK" if fails == 0 else "%d FALLOS" % fails))
    print("[status=%s]" % ("OK" if fails == 0 else "FAIL"))   # la señal de verde de check_sim (compat.sh)
    return 0 if fails == 0 else 1

if __name__ == "__main__":
    sys.exit(main())
