#!/bin/bash

# ==============================================================================
# Script de Limpieza y Destrucción para FANET (NS-3 + LXC)
# ==============================================================================

if [ "$EUID" -ne 0 ]; then
  echo "❌ Ejecuta este script como root (sudo ./stop_network.sh)"
  exit 1
fi

# --- DESCUBRIMIENTO DINAMICO DE NODOS ---
# En vez de una lista fija, se toman todos los contenedores LXC existentes
# cuyo nombre siga el patron (gcs|uav|sta)<numero>, sin importar cuantos
# UAVs/STAs se hayan desplegado.
mapfile -t NODES < <(lxc-ls -1 2>/dev/null | grep -E '^(gcs|uav|sta)[0-9]+$' | sort -V)

if [ ${#NODES[@]} -eq 0 ]; then
    echo "ℹ️  No se encontraron contenedores activos que coincidan con (gcs|uav|sta)[0-9]+."
else
    echo "🔎 Nodos detectados: ${NODES[*]}"
fi

echo "🧹 Iniciando apagado y destrucción de clones efímeros..."

for NODE in "${NODES[@]}"; do
    echo "---------------------------------------------------"
    echo "🛑 Desmontando y destruyendo: $NODE"

    BRIDGE="br-$NODE"
    TAP="tap-$NODE"

    # 1. Apagar y destruir el contenedor clonado
    if lxc-info -n "$NODE" > /dev/null 2>&1; then
        lxc-stop -n "$NODE" 2>/dev/null || true
        lxc-destroy -n "$NODE"
        echo "   🗑️  Clon '$NODE' destruido exitosamente."
    fi

    # 2. Eliminar TAP y Bridge (interfaz de control/backhaul)
    ip link delete "$TAP" 2>/dev/null || true
    echo "   ✅ Interfaz $TAP eliminada."

    ip link set dev "$BRIDGE" down 2>/dev/null || true
    ip link delete "$BRIDGE" 2>/dev/null || true
    echo "   ✅ Puente $BRIDGE eliminado."

    # 3. Limpiar reglas de firewall (interfaz de control/backhaul)
    firewall-cmd --permanent --zone=trusted --remove-interface="$BRIDGE" > /dev/null 2>&1

    # 4. Los UAV tienen una segunda interfaz (red de acceso: br-<uav>-a / tap-<uav>-a)
    if [[ "$NODE" == uav* ]]; then
        BRIDGE_ACC="br-$NODE-a"
        TAP_ACC="tap-$NODE-a"

        ip link delete "$TAP_ACC" 2>/dev/null || true
        echo "   ✅ Interfaz $TAP_ACC eliminada."

        ip link set dev "$BRIDGE_ACC" down 2>/dev/null || true
        ip link delete "$BRIDGE_ACC" 2>/dev/null || true
        echo "   ✅ Puente $BRIDGE_ACC eliminado."

        firewall-cmd --permanent --zone=trusted --remove-interface="$BRIDGE_ACC" > /dev/null 2>&1
    fi

done

echo "---------------------------------------------------"
echo "🔥 Restaurando seguridad de Firewalld..."
firewall-cmd --reload > /dev/null

rm -rf /opt/fanet_shared 2>/dev/null || true

echo "✨ ¡Entorno purgado y listo para la próxima misión!"