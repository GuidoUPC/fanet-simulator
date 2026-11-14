import paho.mqtt.client as mqtt
import json
import os
import time
import sys

# ==========================================
# CONFIGURACIÓN DE RUTAS
# ==========================================
# Usamos /mnt/shared porque el script corre dentro del contenedor LXC
SHARED_DIR = "/mnt/shared"
COORDS_FILE = os.path.join(SHARED_DIR, "nodes_coords.txt")
TOPOLOGY_FILE = os.path.join(SHARED_DIR, "topology.txt")

# Diccionario en memoria para no saturar el archivo de coordenadas
# Guarda la última posición conocida de cada nodo para reescribir el archivo de una vez.
ultimas_coordenadas = {}

# ==========================================
# CONFIGURACIÓN DEL AGENTE
# ==========================================
# Cambiar este ID para cada contenedor (0 para STA1, 1 para STA2...)
STA_ID = sys.argv[1] 

# La IP del servidor MQTT (habitualmente la GCS)
BROKER_IP = "10.0.0.1" 

# Topic específico para esta STA
MQTT_TOPIC = f"fanet/sdn/handover/sta/{STA_ID}" 


# ==========================================
# FUNCIONES DE ESCRITURA
# ==========================================

def registrar_movimiento(tipo, node_id, x, y, z):
    """
    Actualiza la posición del nodo. 
    Usamos el modo 'w' para sobreescribir el archivo con el estado actual de la red.
    Si usáramos 'a' (append), el archivo crecería infinitamente y ns-3 se colapsaría 
    leyéndolo cada 100 milisegundos.
    """
    global ultimas_coordenadas
    
    # Clave única, ej: "STA_0" o "UAV_1"
    clave = f"{tipo}_{node_id}"
    ultimas_coordenadas[clave] = f"{tipo},{node_id},{x:.2f},{y:.2f},{z:.2f}\n"
    
    try:
        with open(COORDS_FILE, "w") as f:
            f.write("# TIPO,ID,X,Y,Z\n")
            for linea in ultimas_coordenadas.values():
                f.write(linea)
    except IOError as e:
        print(f"[Error] No se pudo escribir en {COORDS_FILE}: {e}")


def forzar_handover(sta_id, uav_id):
    """
    Escribe el comando para ns-3 y cambia la ruta IP en Linux.
    """
    uav_ip = f"10.0.{uav_id}.1"
    # 1. Avisar a ns-3 (Capa 2: Cambio de BSSID)
    # Aquí sí usamos 'a' (append) porque son eventos puntuales y queremos dejar un registro.
    try:
        with open(TOPOLOGY_FILE, "a") as f:
            f.write(f"HANDOVER,{sta_id},{uav_id}\n")
        print(f"[SDN] Handover notificado a ns-3: STA {sta_id} -> UAV {uav_id}")
    except IOError as e:
        print(f"[Error] No se pudo escribir en {TOPOLOGY_FILE}: {e}")

    # 2. Avisar a Linux (Capa 3: Cambio de Gateway)
    # Cambia la ruta por defecto en el contenedor para que el tráfico vaya por el nuevo UAV
    print(f"[SDN] Actualizando ip...")
    os.system(f"ip addr flush dev eth0")
    os.system(f"ip addr add 10.0.{uav_id}.{str(int(sta_id) + 1)}/24 dev eth0")
    print(f"[SDN] Actualizando tabla de enrutamiento hacia {uav_ip}...")
    os.system(f"ip route add {uav_ip} dev eth0")
    os.system(f"ip route replace default via {uav_ip}")


# ==========================================
# LÓGICA DEL HANDOVER
# ==========================================
def on_connect(client, userdata, flags, rc):
    if rc == 0:
        print(f"[STA {STA_ID}] Conectado al controlador SDN (GCS).")
        client.subscribe(MQTT_TOPIC)
        print(f"[STA {STA_ID}] Escuchando en el topic: {MQTT_TOPIC}")
    else:
        print(f"[STA {STA_ID}] Error al conectar al Broker MQTT. Código: {rc}")

def on_message(client, userdata, msg):
    """
    Se espera que el payload sea un JSON con este formato:
    {"target_uav_id": 1, "target_uav_ip": "10.0.2.1"}
    """
    try:
        payload = json.loads(msg.payload.decode('utf-8'))
        target_uav_id = payload.get("target_uav_id")
        target_uav_ip = f"10.0.{target_uav_id}.1"
        
        print(f"\n[STA {STA_ID}] ORDEN RECIBIDA: Migrar al UAV {target_uav_id} (IP: {target_uav_ip})")
        
        # Registrar el handover en ns-3 y cambiar la ruta IP
        forzar_handover(STA_ID, target_uav_id)

    except json.JSONDecodeError:
        print(f"[STA {STA_ID}] Error: Payload MQTT inválido. Se esperaba JSON.")
    except Exception as e:
        print(f"[STA {STA_ID}] Error durante el handover: {e}")

# ==========================================
# EJECUCIÓN PRINCIPAL
# ==========================================
if __name__ == "__main__":
    print(f"--- Iniciando Agente SDN en STA {STA_ID} ---")
    print(f"[STA {STA_ID}] Conectando al Broker MQTT en {BROKER_IP}...")
    # Configuración del cliente MQTT
    client = mqtt.Client(client_id=f"STA_{STA_ID}")
    client.on_connect = on_connect
    client.on_message = on_message

    # Bucle de reconexión automática por si el Broker tarda en arrancar
    while True:
        try:
            client.connect(BROKER_IP, 1883, 60)
            break
        except (ConnectionRefusedError, TimeoutError, OSError) as e:
            print(f"[STA {STA_ID}] Broker no disponible en {BROKER_IP}. Reintentando en 5s...")
            time.sleep(5)

    # Mantener el script corriendo a la escucha (bloqueante)
    client.loop_forever()