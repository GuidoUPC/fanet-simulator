import paho.mqtt.client as mqtt
import json
import sys
import time
import os
import fcntl
import threading
from pymavlink import mavutil

# ==========================================
# CONFIGURACION DEL AGENTE
# ==========================================
# Cambiar este ID para cada contenedor (1 para UAV1, 2 para UAV2...)
UAV_ID = sys.argv[1]

# La IP del servidor MQTT (habitualmente la GCS)
BROKER_IP = "10.0.0.1"

# Topic especifico para este UAV (ajusta si ya tienes otro esquema de topics)
MQTT_TOPIC = f"fanet/sdn/goto/uav/{UAV_ID}"

# Conexion MAVLink hacia ArduPilot SITL.
# Este script actua como "GCS": arranca SITL enviando sus paquetes hacia aqui, ej.:
#   sim_vehicle.py -v ArduCopter -I <UAV_ID-1> -A "--serial0=udpclient:127.0.0.1:14550" --no-mavproxy
MAVLINK_CONN = "udpin:0.0.0.0:14550"

# ==========================================
# TELEMETRIA -> FICHERO COMPARTIDO CON ns-3
# ==========================================
# Carpeta compartida montada desde el host (lxc.mount.entry en start_network_infra.sh)
SHARED_DIR = "/mnt/shared"
COORDS_FILE = os.path.join(SHARED_DIR, "nodes_coords.txt")

# A que frecuencia pedimos posicion al autopiloto y cada cuanto, como maximo,
# reescribimos el fichero. ns-3 solo relee el fichero cada 100ms (ver el
# watchdog SincronizarSimulador en el .cc), asi que no tiene sentido escribir
# mas rapido que eso.
POSITION_STREAM_HZ = 10
MIN_WRITE_INTERVAL_S = 0.1
_ultima_escritura = 0.0


# ==========================================
# CONEXION AL AUTOPILOTO
# ==========================================
def conectar_autopiloto():
    print(f"[UAV {UAV_ID}] Conectando al autopiloto ArduPilot ({MAVLINK_CONN})...")
    master = mavutil.mavlink_connection(MAVLINK_CONN)
    master.wait_heartbeat()
    print(f"[UAV {UAV_ID}] Heartbeat recibido (sysid={master.target_system}, "
          f"compid={master.target_component}). Autopiloto conectado.")
    return master


def asegurar_modo_guided(master):
    """Cambia el autopiloto a modo GUIDED si no lo esta ya (necesario para aceptar goto)."""
    mode_id = master.mode_mapping().get("GUIDED")
    if mode_id is None:
        print(f"[UAV {UAV_ID}] ⚠️  No se encontro el modo GUIDED en este vehiculo.")
        return
    master.mav.set_mode_send(
        master.target_system,
        mavutil.mavlink.MAV_MODE_FLAG_CUSTOM_MODE_ENABLED,
        mode_id
    )


def solicitar_stream_posicion(master, hz=POSITION_STREAM_HZ):
    """Pide al autopiloto que empiece a mandar LOCAL_POSITION_NED a la frecuencia indicada."""
    intervalo_us = int(1e6 / hz)
    master.mav.command_long_send(
        master.target_system,
        master.target_component,
        mavutil.mavlink.MAV_CMD_SET_MESSAGE_INTERVAL,
        0,
        mavutil.mavlink.MAVLINK_MSG_ID_LOCAL_POSITION_NED,
        intervalo_us,
        0, 0, 0, 0, 0
    )
    print(f"[UAV {UAV_ID}] Solicitado stream de posicion a {hz} Hz.")


# ==========================================
# TELEMETRIA: ESCRITURA EN nodes_coords.txt
# ==========================================
def actualizar_coordenada(tipo, node_id, x, y, z):
    """
    Actualiza (o inserta) la linea de este nodo en el fichero compartido de
    coordenadas, SIN pisar las lineas de los demas nodos.

    Varios contenedores (cada UAV/STA) escriben en el mismo fichero a la vez,
    asi que en vez de reescribirlo entero solo con lo que este proceso conoce
    (lo que borraria a los demas), se hace un read-modify-write con bloqueo
    exclusivo (fcntl.flock): se lee el contenido actual, se sustituye/añade
    solo la linea de este nodo, y se vuelve a escribir todo.
    """
    global _ultima_escritura

    ahora = time.time()
    if ahora - _ultima_escritura < MIN_WRITE_INTERVAL_S:
        return
    _ultima_escritura = ahora

    clave = f"{tipo},{node_id}"
    nueva_linea = f"{tipo},{node_id},{x:.2f},{y:.2f},{z:.2f}\n"

    try:
        # "a+" crea el fichero si no existe, y permite leer+escribir sin truncar antes de tener el lock
        with open(COORDS_FILE, "a+") as f:
            fcntl.flock(f, fcntl.LOCK_EX)
            try:
                f.seek(0)
                lineas = f.readlines()

                encontrado = False
                resultado = []
                for linea in lineas:
                    if not linea.strip() or linea.startswith("#"):
                        resultado.append(linea)
                        continue
                    partes = linea.strip().split(",")
                    if len(partes) >= 2 and f"{partes[0]},{partes[1]}" == clave:
                        resultado.append(nueva_linea)
                        encontrado = True
                    else:
                        resultado.append(linea)

                if not resultado:
                    resultado.append("# TIPO,ID,X,Y,Z\n")
                if not encontrado:
                    resultado.append(nueva_linea)

                f.seek(0)
                f.truncate()
                f.writelines(resultado)
            finally:
                fcntl.flock(f, fcntl.LOCK_UN)
    except IOError as e:
        print(f"[UAV {UAV_ID}] Error escribiendo en {COORDS_FILE}: {e}")


def hilo_telemetria(master):
    """
    Hilo en segundo plano: escucha continuamente los LOCAL_POSITION_NED que
    manda el autopiloto y actualiza el fichero compartido de coordenadas.
    """
    while True:
        msg = master.recv_match(type="LOCAL_POSITION_NED", blocking=True)
        if msg is None:
            continue
        x = msg.x
        y = msg.y
        z = -msg.z  # ArduPilot usa NED (Z positivo hacia abajo); ns-3 usa Z positiva hacia arriba
        actualizar_coordenada("UAV", UAV_ID, x, y, z)


# ==========================================
# COMANDO: GOTO
# ==========================================
def goto(master, x, y, z):
    """
    Envia al autopiloto la orden de dirigirse a la posicion local (x, y, z),
    en metros, relativa al origen (home) del SITL - el mismo sistema de
    coordenadas cartesiano que usa ns-3 (GCS en el origen).
    """
    asegurar_modo_guided(master)

    type_mask = (
        mavutil.mavlink.POSITION_TARGET_TYPEMASK_VX_IGNORE |
        mavutil.mavlink.POSITION_TARGET_TYPEMASK_VY_IGNORE |
        mavutil.mavlink.POSITION_TARGET_TYPEMASK_VZ_IGNORE |
        mavutil.mavlink.POSITION_TARGET_TYPEMASK_AX_IGNORE |
        mavutil.mavlink.POSITION_TARGET_TYPEMASK_AY_IGNORE |
        mavutil.mavlink.POSITION_TARGET_TYPEMASK_AZ_IGNORE |
        mavutil.mavlink.POSITION_TARGET_TYPEMASK_YAW_IGNORE |
        mavutil.mavlink.POSITION_TARGET_TYPEMASK_YAW_RATE_IGNORE
    )

    # ArduPilot usa NED (Z positivo hacia abajo), por eso se envia -z como altitud
    master.mav.set_position_target_local_ned_send(
        0,                                     # time_boot_ms (0 = no usado)
        master.target_system,
        master.target_component,
        mavutil.mavlink.MAV_FRAME_LOCAL_NED,
        type_mask,
        float(x), float(y), -float(z),         # posicion NED objetivo
        0, 0, 0,                               # velocidad (ignorada por el type_mask)
        0, 0, 0,                               # aceleracion (ignorada por el type_mask)
        0, 0                                    # yaw, yaw_rate (ignorados por el type_mask)
    )
    print(f"[UAV {UAV_ID}] ✅ GOTO enviado -> x={x}, y={y}, z={z} (frame NED local)")


# ==========================================
# LOGICA MQTT
# ==========================================
def on_connect(client, userdata, flags, rc):
    if rc == 0:
        print(f"[UAV {UAV_ID}] Conectado al controlador SDN (GCS).")
        client.subscribe(MQTT_TOPIC)
        print(f"[UAV {UAV_ID}] Escuchando en el topic: {MQTT_TOPIC}")
    else:
        print(f"[UAV {UAV_ID}] Error al conectar al Broker MQTT. Codigo: {rc}")


def on_message(client, userdata, msg):
    """
    Se espera que el payload sea un JSON con este formato:
    {"cmd": "goto", "x": 10.0, "y": 5.0, "z": 15.0}
    """
    master = userdata["master"]
    try:
        payload = json.loads(msg.payload.decode("utf-8"))
        cmd = payload.get("cmd")

        if cmd == "goto":
            x = payload["x"]
            y = payload["y"]
            z = payload["z"]
            print(f"\n[UAV {UAV_ID}] ORDEN RECIBIDA: goto x={x}, y={y}, z={z}")
            goto(master, x, y, z)
        else:
            print(f"[UAV {UAV_ID}] Comando no reconocido: {cmd}")

    except json.JSONDecodeError:
        print(f"[UAV {UAV_ID}] Error: payload MQTT invalido. Se esperaba JSON.")
    except KeyError as e:
        print(f"[UAV {UAV_ID}] Error: falta el campo {e} en el payload 'goto'.")
    except Exception as e:
        print(f"[UAV {UAV_ID}] Error procesando el mensaje: {e}")


# ==========================================
# EJECUCION PRINCIPAL
# ==========================================
if __name__ == "__main__":
    print(f"--- Iniciando Agente SDN/Autopiloto en UAV {UAV_ID} ---")

    # 1. Conectar primero al autopiloto (SITL debe estar ya arrancado)
    master = conectar_autopiloto()

    # 2. Pedir el stream de posicion y lanzar el hilo que la vuelca a nodes_coords.txt
    solicitar_stream_posicion(master)
    hilo = threading.Thread(target=hilo_telemetria, args=(master,), daemon=True)
    hilo.start()

    # 3. Configurar cliente MQTT, pasando la conexion MAVLink como userdata
    client = mqtt.Client(client_id=f"UAV_{UAV_ID}", userdata={"master": master})
    client.on_connect = on_connect
    client.on_message = on_message

    print(f"[UAV {UAV_ID}] Conectando al Broker MQTT en {BROKER_IP}...")
    while True:
        try:
            client.connect(BROKER_IP, 1883, 60)
            break
        except (ConnectionRefusedError, TimeoutError, OSError):
            print(f"[UAV {UAV_ID}] Broker no disponible en {BROKER_IP}. Reintentando en 5s...")
            time.sleep(5)

    # 4. Bucle de escucha MQTT (bloqueante)
    client.loop_forever()