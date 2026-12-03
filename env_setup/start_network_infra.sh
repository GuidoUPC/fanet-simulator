#!/bin/bash

# ==============================================================================
# Script de Despliegue Dinamico FANET (Dual-Link con Subredes Independientes)
# Topologia: estrella enrutada.
#   - GCS es el AP de la red de control/backhaul (10.0.0.0/24)
#   - Cada UAV es STA en el backhaul y AP de su propia red de acceso
#     (10.0.<uav_id>.0/24)
#   - Cada STA se reparte en round-robin entre los UAVs:
#       STA i -> UAV ((i-1) % N_UAVS) + 1
# ==============================================================================

if [ "$EUID" -ne 0 ]; then
  echo "❌ Ejecuta este script como root (sudo ./start_network.sh <N_UAVS> <M_STAS>)"
  exit 1
fi

# --- ARGUMENTOS ---
if [ $# -lt 2 ]; then
  echo "Uso: sudo ./start_network.sh <N_UAVS> <M_STAS> [CTRL_LINKS] [CTRL_WIDTHS] [CTRL_BANDS]"
  echo "  N_UAVS      : numero de UAVs a desplegar (entero >= 1)"
  echo "  M_STAS      : numero de STAs a desplegar (entero >= 0)"
  echo "  CTRL_LINKS  : enlaces Wi-Fi 7 Multi-Link de la red de control GCS<->UAV: 1, 2 o 3."
  echo "                0 = sin MLO (un enlace Yans, como antes). Por defecto 0."
  echo "  CTRL_WIDTHS : solo con MLO, anchos en MHz de cada enlace, en el orden de CTRL_BANDS"
  echo "                (por defecto 2.4 GHz=20, 5 GHz=80, 6 GHz=160)."
  echo "                Usa 20,20,20 para que ns-3 aguante el tiempo real con trafico alto (iperf)."
  echo "  CTRL_BANDS  : solo con MLO, bandas de los enlaces (2.4, 5, 6), p.ej. 5,6."
  echo "                Por defecto las primeras CTRL_LINKS de 2.4,5,6."
  exit 1
fi

N_UAVS=$1
M_STAS=$2
CTRL_LINKS=${3:-0}
CTRL_WIDTHS=${4:-}
CTRL_BANDS=${5:-}

if ! [[ "$N_UAVS" =~ ^[0-9]+$ ]] || [ "$N_UAVS" -lt 1 ]; then
  echo "❌ N_UAVS debe ser un entero >= 1"
  exit 1
fi
if ! [[ "$M_STAS" =~ ^[0-9]+$ ]]; then
  echo "❌ M_STAS debe ser un entero >= 0"
  exit 1
fi
if ! [[ "$CTRL_LINKS" =~ ^[0-3]$ ]]; then
  echo "❌ CTRL_LINKS debe ser 0 (sin MLO), 1, 2 o 3"
  exit 1
fi
if [ -n "$CTRL_WIDTHS" ]; then
  if ! [[ "$CTRL_WIDTHS" =~ ^[0-9]+(,[0-9]+)*$ ]] || [ "$(tr ',' '\n' <<< "$CTRL_WIDTHS" | wc -l)" -ne "$CTRL_LINKS" ]; then
    echo "❌ CTRL_WIDTHS debe tener $CTRL_LINKS ancho(s) separados por comas (p.ej. 20,20,20)"
    exit 1
  fi
fi
if [ -n "$CTRL_BANDS" ]; then
  if ! [[ "$CTRL_BANDS" =~ ^(2\.4|5|6)(,(2\.4|5|6))*$ ]] || [ "$(tr ',' '\n' <<< "$CTRL_BANDS" | wc -l)" -ne "$CTRL_LINKS" ]; then
    echo "❌ CTRL_BANDS debe tener $CTRL_LINKS banda(s) de entre 2.4, 5, 6 separadas por comas (p.ej. 5,6)"
    exit 1
  fi
fi

# Direcciones MAC que consume cada dispositivo de la red de control en NS-3:
#   sin MLO o MLO con 1 enlace: 1 (la del dispositivo; el enlace la reutiliza)
#   con MLO de K>=2 enlaces: 1+K (1 de MLD + 1 por cada enlace). La del MLD es la
#   PRIMERA de cada bloque (ver WifiMacHelper::Create y el volcado --printMacs).
if [ "$CTRL_LINKS" -ge 1 ]; then
  if [ "$CTRL_LINKS" -ge 2 ]; then
    CTRL_BLOCK=$((1 + CTRL_LINKS))
  else
    CTRL_BLOCK=1
  fi
  NS3_MLO_FLAG="--controlMlo=true --ctrlLinks=$CTRL_LINKS"
  [ -n "$CTRL_WIDTHS" ] && NS3_MLO_FLAG="$NS3_MLO_FLAG --ctrlWidths=$CTRL_WIDTHS"
  [ -n "$CTRL_BANDS" ] && NS3_MLO_FLAG="$NS3_MLO_FLAG --ctrlBands=$CTRL_BANDS"
else
  CTRL_BLOCK=1
  NS3_MLO_FLAG="--controlMlo=false"
fi

# --- RUTA DEL PROYECTO NS-3 (AJUSTA ESTO A TU ENTORNO) ---
NS3_DIR="./"
NS3_SCRIPT="fanet_simulation_infra_dev"

# --- LIMITES DE RECURSOS PARA LAS STA ---
# Las STA solo corren sta_sdn_agent.py: un cliente MQTT casi siempre inactivo,
# que como mucho procesa 1 mensaje/seg y escribe unas decenas de bytes. No
# necesitan mas de un par de decenas de MB reales; se deja margen para el
# arranque del contenedor y picos puntuales.
STA_MEM_MAX="96M"          # limite duro (hard limit) de RAM
STA_MEM_HIGH="64M"         # umbral "soft": por encima de esto el kernel empieza a reclamar memoria antes de matar el proceso
STA_CPU_QUOTA="10000 100000"  # 10% de una CPU (periodo 100ms, cuota 10ms)
STA_PIDS_MAX="64"          # limite de procesos/hilos (python + hilo de red de paho-mqtt)

# --- CONFIGURACION DEL AUTOPILOTO (ArduPilot SITL) EN CADA UAV ---
ARDUPILOT_DIR="/home/uavsim/ardupilot"                  # ruta del repo/build de ardupilot DENTRO del contenedor uav_base
SITL_HOME="-35.363261,149.165230,584,353"       # lat,lon,alt,heading de home (formato de sim_vehicle.py -l)
SITL_SPEEDUP=1                                  # factor de velocidad de la simulacion (1 = tiempo real)
SITL_BOOT_STAGGER=2                             # segundos de espera entre el arranque de cada SITL (evita saturar CPU al lanzar varios a la vez)


# --- CONFIGURACION GENERAL ---
NODES=("gcs1")
for ((i = 1; i <= N_UAVS; i++)); do NODES+=("uav$i"); done
for ((i = 1; i <= M_STAS; i++)); do NODES+=("sta$i"); done

# Devuelve el UAV (1..N_UAVS) asignado a una STA dada (round-robin),
# con el MISMO criterio que usa el .cc para elegir el SSID de cada STA.
get_assigned_uav() {
    local sta_id=$1
    echo $(( (sta_id - 1) % N_UAVS + 1 ))
}

# Funcion para calcular la MAC segun el orden EXACTO de Install() en NS-3.
# Cada dispositivo de la red de control consume CTRL_BLOCK direcciones (1 sin MLO o con 1 enlace, 1+K con K>=2 enlaces);
# los dispositivos de acceso son de un solo enlace (1 direccion cada uno):
#   1) AP de control del GCS                   -> MAC 1 (MLD)
#   2) STA de control de cada UAV (uav1..uavN)  -> MAC 1 + CTRL_BLOCK*id
#   3) AP de acceso de cada UAV   (uav1..uavN)  -> MAC CTRL_BLOCK*(N+1) + id
#   4) STA de acceso de cada STA  (sta1..staM)  -> MAC CTRL_BLOCK*(N+1) + N + id
# $1: nombre del nodo, $2: tipo ("ctrl" para eth0 de gcs/uav, "acc" para eth1 de uav / eth0 de sta)
get_ns3_mac() {
    local node=$1
    local type=$2
    local id=$(echo "$node" | grep -o -E '[0-9]+')
    [ -z "$id" ] && id=1

    local mac_int=0
    if [[ "$node" == gcs* ]]; then
        mac_int=1  # GCS es el primero en Install()
    elif [[ "$node" == uav* ]]; then
        if [ "$type" == "ctrl" ]; then
            mac_int=$((1 + CTRL_BLOCK * id))                    # Bloque control UAVs
        else
            mac_int=$((CTRL_BLOCK * (N_UAVS + 1) + id))          # Bloque APs de acceso
        fi
    elif [[ "$node" == sta* ]]; then
        mac_int=$((CTRL_BLOCK * (N_UAVS + 1) + N_UAVS + id))    # Bloque STAs de acceso
    fi
    printf "00:00:00:00:%02x:%02x" $((mac_int >> 8)) $((mac_int & 255))
}

echo "🚀 Iniciando despliegue de la red FANET (Dual-Link enrutado): $N_UAVS UAV(s), $M_STAS STA(s)..."

mkdir -p /opt/fanet_shared
touch /opt/fanet_shared/nodes_coords.txt
touch /opt/fanet_shared/topology.txt
chmod -R 777 /opt/fanet_shared
cp ./lxc_scripts/sta_sdn_agent.py /opt/fanet_shared/
cp ./lxc_scripts/uav_sdn_agent.py /opt/fanet_shared/

for NODE in "${NODES[@]}"; do
    echo "==================================================="

    # Extraer el ID numerico
    ID=$(echo "$NODE" | grep -o -E '[0-9]+')
    if [ -z "$ID" ]; then ID=1; fi
    HEX_ID=$(printf "%02x" $ID)

    IS_UAV=0

    # 1. Determinar Configuracion segun el Rol
    if [[ "$NODE" == uav* ]]; then
        BASE_CONTAINER="uav_base"
        IP_ADDR="10.0.0.$((ID + 1))"      # eth0: STA en el backhaul 10.0.0.0/24
        IP_ADDR_ACC="10.0.${ID}.1"        # eth1: AP de su propia red de acceso 10.0.<id>.0/24

        TAP_MAC="00:00:00:00:20:$HEX_ID"

        MAC_ADDR_ACC=$(get_ns3_mac "$NODE" "acc")
        TAP_MAC_ACC="00:00:00:00:21:$HEX_ID"
        IS_UAV=1

    elif [[ "$NODE" == sta* ]]; then
        BASE_CONTAINER="sta_base"
        ASSIGNED_UAV=$(get_assigned_uav "$ID")
        IP_ADDR="10.0.${ASSIGNED_UAV}.$((1 + ID))"   # subred de acceso del UAV asignado, host unico por ID global

        TAP_MAC="00:00:00:00:30:$HEX_ID"

    elif [[ "$NODE" == gcs* ]]; then
        BASE_CONTAINER="gcs_base"
        IP_ADDR="10.0.0.1"    # AP del backhaul

        TAP_MAC="00:00:00:00:10:$HEX_ID"
    else
        echo "   ⚠️  Tipo de nodo desconocido: $NODE. Saltando..."
        continue
    fi

    MAC_ADDR=$(get_ns3_mac "$NODE" "ctrl")

    BR_NAME="br-$NODE"
    TAP_NAME="tap-$NODE"

    echo "=== Desplegando Nodo: $NODE ==="
    echo "    Red Primaria -> IP: $IP_ADDR | MAC: $MAC_ADDR"
    if [ $IS_UAV -eq 1 ]; then
        echo "    Red Acceso   -> IP: $IP_ADDR_ACC | MAC: $MAC_ADDR_ACC (AP)"
    fi
    [[ "$NODE" == sta* ]] && echo "    Asociada al UAV -> uav${ASSIGNED_UAV}"

    # 1. LIMPIEZA PREVIA
    if lxc-info -n "$NODE" > /dev/null 2>&1; then
        echo "    🧹 Eliminando instancia anterior..."
        lxc-stop -n "$NODE" -k 2>/dev/null
        lxc-destroy -n "$NODE" 2>/dev/null
        rm -rf "/var/lib/lxc/$NODE"
    fi

    # 2. CONFIGURAR RED EN EL HOST - INTERFAZ 0
    echo "    ⚙️  Configurando Bridge $BR_NAME y TAP $TAP_NAME..."
    ip link delete $TAP_NAME 2>/dev/null || true
    ip link delete $BR_NAME 2>/dev/null || true

    brctl addbr $BR_NAME
    tunctl -t $TAP_NAME
    ifconfig $TAP_NAME 0.0.0.0 promisc up
    brctl addif $BR_NAME $TAP_NAME
    sleep 1
    ifconfig $BR_NAME up

    # Si es UAV, configuramos la SEGUNDA interfaz (Acceso)
    if [ $IS_UAV -eq 1 ]; then
        BR_NAME_ACC="br-$NODE-a"
        TAP_NAME_ACC="tap-$NODE-a"

        echo "    ⚙️  [DUAL] Configurando 2º Bridge $BR_NAME_ACC y TAP $TAP_NAME_ACC..."
        ip link delete $TAP_NAME_ACC 2>/dev/null || true
        ip link delete $BR_NAME_ACC 2>/dev/null || true

        brctl addbr $BR_NAME_ACC
        tunctl -t $TAP_NAME_ACC
        ifconfig $TAP_NAME_ACC 0.0.0.0 promisc up
        brctl addif $BR_NAME_ACC $TAP_NAME_ACC
        sleep 1
        ifconfig $BR_NAME_ACC up
    fi

    # 3. CLONAR CONTENEDOR
    echo "    📦 Clonando $BASE_CONTAINER -> $NODE..."
    lxc-copy -n "$BASE_CONTAINER" -N "$NODE"

    # 4. CONSTRUIR EL ARCHIVO DE CONFIGURACION LXC
    mkdir -p "/var/lib/lxc/$NODE/rootfs"
    CONFIG_FILE="/var/lib/lxc/$NODE/config"

    # Bloque base e Interfaz 0
    echo "lxc.rootfs.path = dir:/var/lib/lxc/$NODE/rootfs
lxc.uts.name = $NODE
lxc.sysctl.net.ipv6.conf.all.disable_ipv6 = 1
lxc.sysctl.net.ipv6.conf.default.disable_ipv6 = 1

lxc.net.0.type = veth
lxc.net.0.flags = up
lxc.net.0.link = $BR_NAME
lxc.net.0.ipv4.address = $IP_ADDR/24
lxc.net.0.hwaddr = $MAC_ADDR

# Carpeta compartida con el host
lxc.mount.entry = /opt/fanet_shared mnt/shared none bind,create=dir 0 0" > "$CONFIG_FILE"

    # Interfaz 1 (Solo si es UAV)
    if [ $IS_UAV -eq 1 ]; then
        echo "
lxc.net.1.type = veth
lxc.net.1.flags = up
lxc.net.1.link = $BR_NAME_ACC
lxc.net.1.ipv4.address = $IP_ADDR_ACC/24
lxc.net.1.hwaddr = $MAC_ADDR_ACC" >> "$CONFIG_FILE"
    fi

    # Limites de recursos (cgroup2) solo para las STA: solo corren un cliente
    # MQTT ligero (sta_sdn_agent.py), asi que se les recorta memoria/CPU/PIDs
    # para poder desplegar muchas mas sin quedarse sin RAM en el host.
    if [[ "$NODE" == sta* ]]; then
        echo "
lxc.cgroup2.memory.max = $STA_MEM_MAX
lxc.cgroup2.memory.high = $STA_MEM_HIGH
lxc.cgroup2.memory.swap.max = 0
lxc.cgroup2.pids.max = $STA_PIDS_MAX
lxc.cgroup2.cpu.max = $STA_CPU_QUOTA" >> "$CONFIG_FILE"
    fi

    # 5. ARRANCAR CONTENEDOR
    echo "    🚀 Iniciando contenedor $NODE..."
    lxc-start -n "$NODE" -d

    # Configuraciones de Firewall, MACs y Anti-IPv6 (Interfaz 0)
    firewall-cmd --permanent --zone=trusted --add-interface="$BR_NAME" > /dev/null 2>&1
    sysctl -w net.ipv6.conf.$TAP_NAME.disable_ipv6=1 > /dev/null 2>&1
    sysctl -w net.ipv6.conf.$BR_NAME.disable_ipv6=1 > /dev/null 2>&1
    lxc-attach -n $NODE -- sysctl -w net.ipv6.conf.all.disable_ipv6=1 > /dev/null 2>&1

    ip link set dev $TAP_NAME address $TAP_MAC
    ip link set $TAP_NAME master $BR_NAME
    ip link set dev $TAP_NAME promisc on
    ip link set dev $BR_NAME promisc on
    ip link set dev $TAP_NAME up

    # Configuraciones extra si es UAV (Interfaz 1)
    if [ $IS_UAV -eq 1 ]; then
        firewall-cmd --permanent --zone=trusted --add-interface="$BR_NAME_ACC" > /dev/null 2>&1
        sysctl -w net.ipv6.conf.$TAP_NAME_ACC.disable_ipv6=1 > /dev/null 2>&1
        sysctl -w net.ipv6.conf.$BR_NAME_ACC.disable_ipv6=1 > /dev/null 2>&1

        ip link set dev $TAP_NAME_ACC address $TAP_MAC_ACC
        ip link set $TAP_NAME_ACC master $BR_NAME_ACC
        ip link set dev $TAP_NAME_ACC promisc on
        ip link set dev $BR_NAME_ACC promisc on
        ip link set dev $TAP_NAME_ACC up

        # Activar IP Forwarding (el UAV enruta entre backhaul y su red de acceso)
        lxc-attach -n $NODE -- sysctl -w net.ipv4.ip_forward=1 > /dev/null 2>&1
    fi

    echo "    ✅ Nodo $NODE listo."
done

# ==============================================================================
# 6. INYECCION DE TABLAS ARP (Totalmente Dinamica)
# ==============================================================================
echo "==================================================="
echo "🗺️  Esperando a que las interfaces asienten (2s)..."
sleep 2
echo "🗺️  Inyectando tablas ARP estaticas dinamicamente..."

# A. Agrupar los nodos que pertenecen a la Red de Control (GCS y UAVs)
CONTROL_NODES=()
for NODE in "${NODES[@]}"; do
    if [[ "$NODE" == gcs* ]] || [[ "$NODE" == uav* ]]; then
        CONTROL_NODES+=("$NODE")
    fi
done

# B. Malla de la Red de Control (Todos los nodos de control se conocen entre si)
for SRC_NODE in "${CONTROL_NODES[@]}"; do
    for DEST_NODE in "${CONTROL_NODES[@]}"; do
        if [ "$SRC_NODE" != "$DEST_NODE" ]; then
            DEST_ID=$(echo "$DEST_NODE" | grep -o -E '[0-9]+')
            if [ -z "$DEST_ID" ]; then DEST_ID=1; fi

            if [[ "$DEST_NODE" == gcs* ]]; then
                DEST_IP="10.0.0.1"
            elif [[ "$DEST_NODE" == uav* ]]; then
                DEST_IP="10.0.0.$((DEST_ID + 1))"
            fi

            DEST_MAC=$(get_ns3_mac "$DEST_NODE" "ctrl")
            lxc-attach -n "$SRC_NODE" -- ip neigh replace "$DEST_IP" lladdr "$DEST_MAC" dev eth0 2>/dev/null
        fi
    done
done
echo "    ✅ Red de Control (GCS <-> UAVs): Malla ARP completada."

# C. Enlaces de la Red de Acceso (UAV <-> STAs asociadas, round-robin)
for NODE in "${NODES[@]}"; do
    if [[ "$NODE" == sta* ]]; then
        STA_ID=$(echo "$NODE" | grep -o -E '[0-9]+')
        [ -z "$STA_ID" ] && STA_ID=1
        ASSIGNED_UAV=$(get_assigned_uav "$STA_ID")
        UAV_NODE="uav${ASSIGNED_UAV}"

        UAV_ACC_IP="10.0.${ASSIGNED_UAV}.1"
        UAV_ACC_MAC=$(get_ns3_mac "$UAV_NODE" "acc")

        STA_ACC_IP="10.0.${ASSIGNED_UAV}.$((20 + STA_ID))"
        STA_ACC_MAC=$(get_ns3_mac "$NODE" "acc")

        # El dron conoce a la estacion
        lxc-attach -n "$UAV_NODE" -- ip neigh replace "$STA_ACC_IP" lladdr "$STA_ACC_MAC" dev eth1 2>/dev/null
        # La estacion conoce al dron
        lxc-attach -n "$NODE" -- ip neigh replace "$UAV_ACC_IP" lladdr "$UAV_ACC_MAC" dev eth0 2>/dev/null
    fi
done
echo "    ✅ Redes de Acceso (UAVs <-> STAs): Pares ARP completados."

# ==============================================================================
# 7. ENRUTAMIENTO ESTATICO (IP ROUTE)
# ==============================================================================
echo "==================================================="
echo "🛤️  Configurando Tablas de Enrutamiento (Ping Inter-Subred)..."

for NODE in "${NODES[@]}"; do
    if [[ "$NODE" == sta* ]]; then
        # A. Configurar Default Gateway para las STAs (via el UAV que tienen asignado)
        STA_ID=$(echo "$NODE" | grep -o -E '[0-9]+')
        [ -z "$STA_ID" ] && STA_ID=1
        ASSIGNED_UAV=$(get_assigned_uav "$STA_ID")
        lxc-attach -n "$NODE" -- ip route add default via "10.0.${ASSIGNED_UAV}.1" 2>/dev/null
    elif [[ "$NODE" == uav* ]]; then
        # B. Enseñar a la Red de Control como llegar a la subred de acceso de este UAV
        DST_ID=$(echo "$NODE" | grep -o -E '[0-9]+')
        [ -z "$DST_ID" ] && DST_ID=1

        SUBNET="10.0.${DST_ID}.0/24"
        GATEWAY="10.0.0.$((DST_ID + 1))"

        for SRC_NODE in "${CONTROL_NODES[@]}"; do
            if [ "$SRC_NODE" != "$NODE" ]; then
                lxc-attach -n "$SRC_NODE" -- ip route add "$SUBNET" via "$GATEWAY" 2>/dev/null
            fi
        done
    fi
done
echo "    ✅ Enrutamiento dinamico configurado correctamente."

# ==============================================================================
# 8. REGLAS FINALES Y FIREWALL
# ==============================================================================
iptables -I FORWARD -m physdev --physdev-is-bridged -j ACCEPT 2>/dev/null || true

echo "==================================================="
echo "🔥 Recargando Firewalld y Netfilter..."
modprobe br_netfilter
sysctl -w net.bridge.bridge-nf-call-iptables=0 > /dev/null 2>&1
sysctl -w net.bridge.bridge-nf-call-arptables=0 > /dev/null 2>&1
sysctl -w net.bridge.bridge-nf-call-ip6tables=0 > /dev/null 2>&1
sleep 1
firewall-cmd --reload > /dev/null

echo "🎉 Enjambre dinamico completado con exito ($N_UAVS UAV(s), $M_STAS STA(s))."

# ==============================================================================
# 8b. ARRANCAR AUTOPILOTO (ArduPilot SITL) Y AGENTE SDN EN CADA UAV
# ==============================================================================
for UAV in $(seq 1 $N_UAVS); do
    echo "==================================================="
    echo "🛩️  Iniciando ArduPilot SITL en uav$UAV..."

    # Arranca ArduCopter SITL con sim_vehicle.py, mandando su MAVLink por UDP
    # a 127.0.0.1:14550 dentro del PROPIO contenedor (cada uav* tiene su propia
    # red de namespaces, asi que no hay colision de puertos entre UAVs).
    # uav_sdn_agent.py escucha justo ahi (MAVLINK_CONN = "udpin:0.0.0.0:14550").
    lxc-attach -n "uav$UAV" -- bash -c "cd '$ARDUPILOT_DIR' && exec ./Tools/autotest/sim_vehicle.py -v ArduCopter -I $((UAV - 1)) -A "--serial0=udpclient:127.0.0.1:14550" --no-mavproxy --speedup=$SITL_SPEEDUP -l '$SITL_HOME'" > "/opt/fanet_shared/sitl_uav${UAV}.log" 2>&1 &

    sleep "$SITL_BOOT_STAGGER"

    echo "📡 Iniciando agente SDN/autopiloto en uav$UAV..."
    # uav_sdn_agent.py se queda esperando el heartbeat de SITL (wait_heartbeat),
    # asi que no hace falta esperar a que ArduPilot termine de arrancar del todo.
    lxc-attach -n "uav$UAV" -- bash -c "source /home/uavsim/venv-ardupilot/bin/activate && python3 /mnt/shared/uav_sdn_agent.py $UAV" > "/opt/fanet_shared/uav_sdn_agent_${UAV}.log" 2>&1 &
done
echo "    ✅ SITL + agente SDN lanzados en los $N_UAVS UAV(s) (logs en /opt/fanet_shared/)."

for STA in $(seq 1 $M_STAS); do
    echo "==================================================="
    echo "📡 Iniciando agente SDN en sta$STA..."
    lxc-attach -n "sta$STA" -- python3 /mnt/shared/sta_sdn_agent.py $STA > /dev/null 2>&1 &
done 

# ==============================================================================
# 9. LANZAR NS-3 CON EL MISMO NUMERO DE UAVs / STAs
#    Ajusta NS3_DIR / NS3_SCRIPT / el comando de build (./ns3, waf, etc.) a tu entorno.
#
#    ./ns3 se niega a ejecutarse como root ("Refusing to run as root"), asi que
#    aunque este script corre como root (lo necesita para LXC/bridges), el
#    lanzamiento de ns3 se hace como el usuario normal que invoco sudo, con
#    --enable-sudo para que ns3 pida (o use, si hay regla NOPASSWD, ver mas
#    abajo) sudo internamente solo para el helper que si necesita privilegios
#    (tap-creator).
# ==============================================================================


echo "==================================================="
echo "🌐 Lanzando simulacion NS-3..."
if [ ! -d "$NS3_DIR" ]; then
    echo "❌ No se encuentra NS3_DIR=$NS3_DIR, ajusta la variable al inicio del script"
    exit 1
fi
 
NS3_USER="${SUDO_USER:-}"
if [ -z "$NS3_USER" ] || [ "$NS3_USER" == "root" ]; then
    echo "⚠️  No se pudo determinar un usuario no-root (SUDO_USER vacio o root)."
    echo "    Ejecuta manualmente, como tu usuario normal (NO root):"
    echo "      cd \"$NS3_DIR\" && ./ns3 run \"$NS3_SCRIPT --mode=UseLocal $NS3_MLO_FLAG --numUAVs=$N_UAVS --numSTAs=$M_STAS\""
    exit 0
fi
 
echo "    Ejecutando como usuario '$NS3_USER' (--enable-sudo puede pedir su contraseña)..."
sudo -u "$NS3_USER" -H bash -c "cd '$NS3_DIR' && ./ns3 run '$NS3_SCRIPT --mode=UseLocal $NS3_MLO_FLAG --numUAVs=$N_UAVS --numSTAs=$M_STAS'"