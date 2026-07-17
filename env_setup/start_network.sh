#!/bin/bash

# ==============================================================================
# Script de Despliegue Dinámico FANET (B.A.T.M.A.N. adv Mesh L2)
# ==============================================================================

if [ "$EUID" -ne 0 ]; then
  echo "❌ Ejecuta este script como root (sudo ./start_network.sh)"
  exit 1
fi

# Cargar módulo batman-adv en el host (por si acaso)
modprobe batman-adv 2>/dev/null || true

# --- CONFIGURACIÓN GENERAL ---
NODES=("gcs1" "uav1" "uav2" "sta1" "sta2")

NUM_UAVS=0
for N in "${NODES[@]}"; do [[ "$N" == uav* ]] && ((NUM_UAVS++)); done

# Función para calcular la MAC según el orden de NS-3
get_ns3_mac() {
    local node=$1
    local type=$2
    local id=$(echo "$node" | grep -o -E '[0-9]+')
    [ -z "$id" ] && id=1
    
    local mac_int=0
    if [[ "$node" == gcs* ]]; then
        mac_int=1
    elif [[ "$node" == uav* ]]; then
        if [ "$type" == "ctrl" ]; then
            mac_int=$((1 + id))
        else
            mac_int=$((1 + NUM_UAVS + (id-1)*2 + 1))
        fi
    elif [[ "$node" == sta* ]]; then
        mac_int=$((1 + NUM_UAVS + (id-1)*2 + 2))
    fi
    printf "00:00:00:00:00:%02x" $mac_int
}

echo "🚀 Iniciando despliegue B.A.T.M.A.N. MESH..."

mkdir -p /opt/fanet_shared
touch /opt/fanet_shared/nodes_coords.txt
touch /opt/fanet_shared/topology.txt
chmod -R 777 /opt/fanet_shared

for NODE in "${NODES[@]}"; do
    echo "==================================================="
    ID=$(echo "$NODE" | grep -o -E '[0-9]+')
    [ -z "$ID" ] && ID=1
    HEX_ID=$(printf "%02x" $ID)
    IS_UAV=0

    # 1. Determinar Configuración (Todo en la misma subred 10.0.0.0/24)
    if [[ "$NODE" == uav* ]]; then
        BASE_CONTAINER="uav_base"
        IP_ADDR="10.0.0.$((10 + ID))" # uav1=10.0.0.11
        TAP_MAC="00:00:00:00:20:$HEX_ID"
        MAC_ADDR_ACC=$(get_ns3_mac "$NODE" "acc")
        TAP_MAC_ACC="00:00:00:00:21:$HEX_ID"
        IS_UAV=1
    elif [[ "$NODE" == sta* ]]; then
        BASE_CONTAINER="sta_base"
        IP_ADDR="10.0.0.$((100 + ID))" # sta1=10.0.0.101
        TAP_MAC="00:00:00:00:30:$HEX_ID"
    elif [[ "$NODE" == gcs* ]]; then
        BASE_CONTAINER="gcs_base"
        IP_ADDR="10.0.0.$((250 + ID))" # gcs1=10.0.0.251
        TAP_MAC="00:00:00:00:10:$HEX_ID"
    else
        continue
    fi

    MAC_ADDR=$(get_ns3_mac "$NODE" "ctrl")
    BR_NAME="br-$NODE"
    TAP_NAME="tap-$NODE"

    echo "=== Desplegando Nodo: $NODE ==="
    echo "    IP Mesh B.A.T.M.A.N. -> $IP_ADDR"
    echo "    MAC eth0 (NS3) -> $MAC_ADDR"
    [ $IS_UAV -eq 1 ] && echo "    MAC eth1 (NS3 AP) -> $MAC_ADDR_ACC"

    # 2. LIMPIEZA
    if lxc-info -n "$NODE" > /dev/null 2>&1; then
        lxc-stop -n "$NODE" -k 2>/dev/null
        lxc-destroy -n "$NODE" 2>/dev/null
        rm -rf "/var/lib/lxc/$NODE"
    fi

    # 3. CONFIGURAR BRIDGES DEL HOST (NS-3 TapBridge)
    ip link delete $TAP_NAME 2>/dev/null || true; ip link delete $BR_NAME 2>/dev/null || true
    brctl addbr $BR_NAME; tunctl -t $TAP_NAME; ifconfig $TAP_NAME 0.0.0.0 promisc up
    brctl addif $BR_NAME $TAP_NAME; sleep 0.5; ifconfig $BR_NAME up

    if [ $IS_UAV -eq 1 ]; then
        BR_NAME_ACC="br-$NODE-a"; TAP_NAME_ACC="tap-$NODE-a"
        ip link delete $TAP_NAME_ACC 2>/dev/null || true; ip link delete $BR_NAME_ACC 2>/dev/null || true
        brctl addbr $BR_NAME_ACC; tunctl -t $TAP_NAME_ACC; ifconfig $TAP_NAME_ACC 0.0.0.0 promisc up
        brctl addif $BR_NAME_ACC $TAP_NAME_ACC; sleep 0.5; ifconfig $BR_NAME_ACC up
    fi

    # 4. CLONAR CONTENEDOR
    lxc-copy -n "$BASE_CONTAINER" -N "$NODE"
    mkdir -p "/var/lib/lxc/$NODE/rootfs"
    CONFIG_FILE="/var/lib/lxc/$NODE/config"

    # 5. CONFIGURACIÓN LXC (¡SIN DIRECCIONES IPv4!)
    echo "lxc.rootfs.path = dir:/var/lib/lxc/$NODE/rootfs
lxc.uts.name = $NODE
lxc.sysctl.net.ipv6.conf.all.disable_ipv6 = 1
lxc.sysctl.net.ipv6.conf.default.disable_ipv6 = 1

lxc.net.0.type = veth
lxc.net.0.link = $BR_NAME
lxc.net.0.hwaddr = $MAC_ADDR" > "$CONFIG_FILE"

    if [ $IS_UAV -eq 1 ]; then
        echo "lxc.net.1.type = veth
lxc.net.1.link = $BR_NAME_ACC
lxc.net.1.hwaddr = $MAC_ADDR_ACC

# Carpeta compartida con el host
lxc.mount.entry = /opt/fanet_shared mnt/shared none bind,create=dir 0 0" >> "$CONFIG_FILE"
    fi

    # 6. ARRANCAR CONTENEDOR
    lxc-start -n "$NODE" -d
    
    # Configuraciones de TAPs en el host
    ip link set dev $TAP_NAME address $TAP_MAC
    ip link set dev $TAP_NAME promisc on
    ip link set dev $BR_NAME promisc on
    
    if [ $IS_UAV -eq 1 ]; then
        ip link set dev $TAP_NAME_ACC address $TAP_MAC_ACC
        ip link set dev $TAP_NAME_ACC promisc on
        ip link set dev $BR_NAME_ACC promisc on
    fi

    # 7. INICIALIZAR B.A.T.M.A.N. DENTRO DEL CONTENEDOR
    # Encendemos interfaces físicas sin IP
    lxc-attach -n "$NODE" -- ip link set dev eth0 up
    sleep 2
    # Añadimos eth0 al mesh
    lxc-attach -n "$NODE" -- batctl if add eth0
    
    if [ $IS_UAV -eq 1 ]; then
        lxc-attach -n "$NODE" -- ip link set dev eth1 up
        sleep 2
        # El UAV actúa de puente, mete también su eth1 al mesh
        lxc-attach -n "$NODE" -- batctl if add eth1
    fi
    
    # Encendemos la interfaz virtual y le asignamos la IP de la malla
    lxc-attach -n "$NODE" -- ip link set dev bat0 up
    lxc-attach -n "$NODE" -- ip addr add "$IP_ADDR/24" dev bat0
    
    # Deshabilitar IPv6 en bat0
    lxc-attach -n "$NODE" -- sysctl -w net.ipv6.conf.bat0.disable_ipv6=1 >/dev/null 2>&1

    echo "    🦇 B.A.T.M.A.N. inicializado. Interfaz bat0 -> $IP_ADDR"
done

# ==============================================================================
# 8. FIREWALL (Host)
# ==============================================================================
iptables -I FORWARD -m physdev --physdev-is-bridged -j ACCEPT 2>/dev/null || true
modprobe br_netfilter
sysctl -w net.bridge.bridge-nf-call-iptables=0 > /dev/null 2>&1
sleep 1

echo "==================================================="
echo "🎉 Enjambre B.A.T.M.A.N. completado con éxito. ¡Todo listo para el roaming en NS-3!"
echo "==================================================="
