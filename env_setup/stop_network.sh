#!/bin/bash

# ==============================================================================
# Script de Limpieza y Destrucción para FANET (NS-3 + LXC)
# ==============================================================================

if [ "$EUID" -ne 0 ]; then
  echo "❌ Ejecuta este script como root (sudo ./stop_network.sh)"
  exit 1
fi

NODES=("uav1" "uav2" "sta1" "gcs1")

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

    # 2. Eliminar TAP y Bridge
    ip link delete "$TAP" 2>/dev/null || true
    echo "   ✅ Interfaz $TAP eliminada."
    
    ip link set dev "$BRIDGE" down 2>/dev/null || true
    ip link delete "$BRIDGE" 2>/dev/null || true
    echo "   ✅ Puente $BRIDGE eliminado."

    # 3. Limpiar reglas de firewall
    firewall-cmd --permanent --zone=trusted --remove-interface="$BRIDGE" > /dev/null 2>&1

done

echo "---------------------------------------------------"
echo "🔥 Restaurando seguridad de Firewalld..."
firewall-cmd --reload > /dev/null

rm -rf /opt/fanet_shared 2>/dev/null || true

echo "✨ ¡Entorno purgado y listo para la próxima misión!"