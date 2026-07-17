#!/bin/bash

# ==============================================================================
# Script de Despliegue Dinámico FANET (Dual-Link con Subredes Independientes)
# ==============================================================================

if [ "$EUID" -ne 0 ]; then
  echo "❌ Ejecuta este script como root (sudo ./start_network.sh)"
  exit 1
fi

# --- CONFIGURACIÓN GENERAL ---
# Puedes añadir "uav3", "sta3", "gcs2", etc. El script se adaptará automáticamente.
NODES=("gcs1" "uav1" "uav2" "sta1" "sta2")

# 1. PRE-CÁLCULO DINÁMICO DE OFFSETS PARA MACs (Lógica NS-3)
# Contamos cuántos UAVs hay para saber dónde empieza el bloque de red de acceso
NUM_UAVS=0
for N in "${NODES[@]}"; do [[ "$N" == uav* ]] && ((NUM_UAVS++)); done

# Función para calcular la MAC según el orden de NS-3
# $1: nombre del nodo, $2: tipo ("ctrl" para eth0, "acc" para eth1)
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
            mac_int=$((1 + id)) # Bloque control UAVs: MAC 2, 3...
        else
            # Bloque Acceso: Empieza después de GCS(1) + UAVs_Ctrl(NUM_UAVS)
            # Cada par (UAV_i, STA_i) consume 2 MACs. El UAV es la primera (AP).
            mac_int=$((1 + NUM_UAVS + (id-1)*2 + 1))
        fi
    elif [[ "$node" == sta* ]]; then
        # La STA es la segunda del par en el bloque de acceso
        mac_int=$((1 + NUM_UAVS + (id-1)*2 + 2))
    fi
    printf "00:00:00:00:00:%02x" $mac_int
}

echo "🚀 Iniciando despliegue de la red FANET (Dual-Link enrutado)..."

for NODE in "${NODES[@]}"; do
    echo "==================================================="
    
    # Extraer el ID numérico
    ID=$(echo "$NODE" | grep -o -E '[0-9]+')
    if [ -z "$ID" ]; then ID=1; fi
    HEX_ID=$(printf "%02x" $ID)

    IS_UAV=0

    # 1. Determinar Configuración según el Rol
    if [[ "$NODE" == uav* ]]; then
        BASE_CONTAINER="uav_base"
        IP_ADDR="10.0.0.$((10 + ID))"
        IP_ADDR_ACC="10.0.${ID}.1"
        
        TAP_MAC="00:00:00:00:20:$HEX_ID"
        
        MAC_ADDR_ACC=$(get_ns3_mac "$NODE" "acc")
        TAP_MAC_ACC="00:00:00:00:21:$HEX_ID"
        IS_UAV=1
        
    elif [[ "$NODE" == sta* ]]; then
        BASE_CONTAINER="sta_base"
        IP_ADDR="10.0.${ID}.20"
        
        TAP_MAC="00:00:00:00:30:$HEX_ID"
        
    elif [[ "$NODE" == gcs* ]]; then
        BASE_CONTAINER="gcs_base"
        IP_ADDR="10.0.0.$((250 + ID))"
        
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

    # 1. LIMPIEZA PREVIA
    if lxc-info -n "$NODE" > /dev/null 2>&1; then
        echo "    🧹 Eliminando instancia anterior..."
        lxc-stop -n "$NODE" -k 2>/dev/null
        lxc-destroy -n "$NODE" 2>/dev/null
        rm -rf "/var/lib/lxc/$NODE"
    fi

    # 2. CONFIGURAR RED EN FEDORA (HOST) - INTERFAZ 0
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

    # 4. CONSTRUIR EL ARCHIVO DE CONFIGURACIÓN LXC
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
lxc.net.0.hwaddr = $MAC_ADDR" > "$CONFIG_FILE"

    # Interfaz 1 (Solo si es UAV)
    if [ $IS_UAV -eq 1 ]; then
        echo "
lxc.net.1.type = veth
lxc.net.1.flags = up
lxc.net.1.link = $BR_NAME_ACC
lxc.net.1.ipv4.address = $IP_ADDR_ACC/24
lxc.net.1.hwaddr = $MAC_ADDR_ACC" >> "$CONFIG_FILE"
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
        
        # Activar IP Forwarding
        lxc-attach -n $NODE -- sysctl -w net.ipv4.ip_forward=1 > /dev/null 2>&1
    fi

    echo "    ✅ Nodo $NODE listo."
done

# ==============================================================================
# 6. INYECCIÓN DE TABLAS ARP (Totalmente Dinámica)
# ==============================================================================
echo "==================================================="
echo "🗺️  Esperando a que las interfaces asienten (2s)..."
sleep 2
echo "🗺️  Inyectando tablas ARP estáticas dinámicamente..."

# A. Agrupar los nodos que pertenecen a la Red de Control (GCS y UAVs)
CONTROL_NODES=()
for NODE in "${NODES[@]}"; do
    if [[ "$NODE" == gcs* ]] || [[ "$NODE" == uav* ]]; then
        CONTROL_NODES+=("$NODE")
    fi
done

# B. Malla de la Red de Control (Todos los nodos de control se conocen entre sí)
for SRC_NODE in "${CONTROL_NODES[@]}"; do
    for DEST_NODE in "${CONTROL_NODES[@]}"; do
        if [ "$SRC_NODE" != "$DEST_NODE" ]; then
            # Calcular la IP y MAC del destino
            DEST_ID=$(echo "$DEST_NODE" | grep -o -E '[0-9]+')
            if [ -z "$DEST_ID" ]; then DEST_ID=1; fi
            DEST_HEX_ID=$(printf "%02x" $DEST_ID)

            if [[ "$DEST_NODE" == gcs* ]]; then
                DEST_IP="10.0.0.$((250 + DEST_ID))"
            elif [[ "$DEST_NODE" == uav* ]]; then
                DEST_IP="10.0.0.$((10 + DEST_ID))"
            fi

            DEST_MAC=$(get_ns3_mac "$DEST_NODE" "ctrl")
            # Inyectar regla ARP en el nodo origen apuntando al nodo destino
            lxc-attach -n "$SRC_NODE" -- ip neigh replace "$DEST_IP" lladdr "$DEST_MAC" dev eth0 2>/dev/null
        fi
    done
done
echo "    ✅ Red de Control (GCS <-> UAVs): Malla ARP completada."

# C. Enlaces de la Red de Acceso (UAV_x <-> STA_x)
for NODE in "${NODES[@]}"; do
    if [[ "$NODE" == uav* ]]; then
        ID=$(echo "$NODE" | grep -o -E '[0-9]+')
        if [ -z "$ID" ]; then ID=1; fi
        HEX_ID=$(printf "%02x" $ID)
        
        STA_NODE="sta$ID"

        # Verificar si la estación (staX) asociada al dron (uavX) está en la lista de despliegue
        if [[ " ${NODES[*]} " =~ " ${STA_NODE} " ]]; then
            UAV_ACC_IP="10.0.${ID}.1"
            UAV_ACC_MAC=$(get_ns3_mac "$NODE" "acc")
            
            STA_ACC_IP="10.0.${ID}.20"
            STA_ACC_MAC=$(get_ns3_mac "$STA_NODE" "acc")

            # El dron conoce a la estación
            lxc-attach -n "$NODE" -- ip neigh replace "$STA_ACC_IP" lladdr "$STA_ACC_MAC" dev eth1 2>/dev/null
            # La estación conoce al dron
            lxc-attach -n "$STA_NODE" -- ip neigh replace "$UAV_ACC_IP" lladdr "$UAV_ACC_MAC" dev eth0 2>/dev/null
        fi
    fi
done
echo "    ✅ Redes de Acceso (UAVs <-> STAs): Pares ARP completados."

# ==============================================================================
# 7. ENRUTAMIENTO ESTÁTICO (IP ROUTE)
# ==============================================================================
echo "==================================================="
echo "🛤️  Configurando Tablas de Enrutamiento (Ping Inter-Subred)..."


for NODE in "${NODES[@]}"; do
    if [[ "$NODE" == sta* ]]; then
        # A. Configurar Default Gateway para las STAs
        ID=$(echo "$NODE" | grep -o -E '[0-9]+')
        [ -z "$ID" ] && ID=1
        # Todo el tráfico desconocido sale por el UAV
        lxc-attach -n "$NODE" -- ip route add default via "10.0.${ID}.1" 2>/dev/null
    elif [[ "$NODE" == uav* ]]; then
        # B. Enseñar a la Red de Control cómo llegar a las subredes de las STAs
        DST_ID=$(echo "$NODE" | grep -o -E '[0-9]+')
        [ -z "$DST_ID" ] && DST_ID=1
        
        SUBNET="10.0.${DST_ID}.0/24"
        GATEWAY="10.0.0.$((10 + DST_ID))"

        # Inyectar ruta en GCS y resto de UAVs
        for SRC_NODE in "${CONTROL_NODES[@]}"; do
            if [ "$SRC_NODE" != "$NODE" ]; then
                lxc-attach -n "$SRC_NODE" -- ip route add "$SUBNET" via "$GATEWAY" 2>/dev/null
            fi
        done
    fi
done
echo "    ✅ Enrutamiento dinámico configurado correctamente."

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

echo "🎉 Enjambre dinámico completado con éxito. ¡Todo listo para NS-3!"