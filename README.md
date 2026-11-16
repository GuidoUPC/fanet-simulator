# Entorno de simulación FANET (NS-3 + LXC + ArduPilot SITL)

Framework para simular una FANET (red ad hoc de drones) con **nodos reales en contenedores LXC** conectados a una **red Wi-Fi 7 simulada en NS-3** mediante `TapBridge`. El número de UAVs y de estaciones de tierra se elige al arrancar.

- **1 GCS** (`gcs1`): estación de control, punto de acceso (AP) de la red de backhaul y broker MQTT. Desde aquí se gestiona la red.
- **N UAVs** (`uav1` … `uavN`): cada uno ejecuta ArduPilot SITL y un agente Python (`uav_sdn_agent.py`). Tienen dos interfaces: estación (STA) en el backhaul y AP de su propia red de acceso.
- **M STAs** (`sta1` … `staM`): estaciones de tierra, cada una asociada a un UAV. Ejecutan `sta_sdn_agent.py`.

## 1. Arquitectura

```
                         Backhaul 10.0.0.0/24  (Wi-Fi 7, SSID FANET-GCS-Control)
        ┌──────────────────────────────────────────────────────────┐
        │                    gcs1 (AP, 10.0.0.1)                   │
        │                    broker MQTT :1883                     │
        └───────────────┬──────────────────────────┬───────────────┘
                        │ STA                      │ STA
                 uav1 (10.0.0.2)            uav2 (10.0.0.3)
                 AP acceso 10.0.1.1         AP acceso 10.0.2.1
                 SSID UAV1-Access           SSID UAV2-Access
                        │                          │
                  sta1, sta3 …               sta2, sta4 …
                (10.0.1.0/24)              (10.0.2.0/24)
```

Cada interfaz de un contenedor LXC es un `veth` unido a un bridge del host (`br-<nodo>`), que a su vez contiene un `tap-<nodo>` al que se engancha NS-3 con `TapBridge` en modo `UseLocal`. NS-3 corre en **tiempo real** (`RealtimeSimulatorImpl`).

| Elemento | Detalle |
|---|---|
| Red de control / backhaul | GCS = AP, cada UAV = STA. Wi-Fi 7 (802.11be), opcionalmente con MLO (3 enlaces) |
| Redes de acceso | Cada UAV = AP, SSID `UAV<i>-Access`. Wi-Fi 7, un solo enlace |
| Reparto STA → UAV | Round-robin: la STA `i` se asocia al UAV `((i-1) mod N) + 1` |
| Enrutamiento | Rutas estáticas + ARP estático inyectado por el script de despliegue |
| Sincronización con NS-3 | Ficheros compartidos `nodes_coords.txt` y `topology.txt` (ver §6) |

## 2. Requisitos

**Host (Linux, ejecución como root):**
`lxc`, `bridge-utils` (`brctl`), `tunctl` (uml-utilities), `iproute2`, `iptables`, `firewalld` (`firewall-cmd`) y **cgroup v2** (los límites de las STA usan `lxc.cgroup2.*`).

**NS-3 3.46.1** con:
- El `.cc` de la simulación en `scratch/fanet_simulation_infra_dev.cc`.
- El parche en `StaWifiMac`: `void SetNewAssociation (Mac48Address bssid, Ssid ssid)` (handover forzado, declarado en `sta-wifi-mac.h` e implementado en `sta-wifi-mac.cc`).

**Imágenes LXC base** (se clonan en cada despliegue):

| Imagen | Debe incluir |
|---|---|
| `gcs_base` | Broker MQTT (`mosquitto`) escuchando en el puerto 1883. **El script no lo arranca**: configúralo como servicio de la imagen. Opcional: `mosquitto-clients` para publicar a mano |
| `uav_base` | `python3`, `paho-mqtt`, `pymavlink`, ArduPilot compilado en `ARDUPILOT_DIR` (por defecto `/home/uavsim/ardupilot`) y el entorno virtual `/home/uavsim/venv-ardupilot` |
| `sta_base` | `python3` y `paho-mqtt` |

## 3. Estructura esperada

El script de despliegue usa rutas relativas: **ejecútalo desde la raíz de NS-3** (donde está `./ns3`).

```
ns-3.46.1/
├── ns3
├── start_network_infra.sh
├── stop_network.sh
├── lxc_scripts/
│   ├── uav_sdn_agent.py
│   └── sta_sdn_agent.py
└── scratch/
    └── fanet_simulation_infra_dev.cc
```

## 4. Uso

### Arrancar

```bash
sudo ./start_network_infra.sh <N_UAVS> <M_STAS> [CONTROL_MLO]
```

| Parámetro | Descripción |
|---|---|
| `N_UAVS` | Número de UAVs (entero ≥ 1) |
| `M_STAS` | Número de STAs (entero ≥ 0) |
| `CONTROL_MLO` | `1` = backhaul GCS↔UAV con Wi-Fi 7 Multi-Link (3 enlaces); `0` = un enlace (por defecto) |

Ejemplos:

```bash
sudo ./start_network_infra.sh 2 2        # 2 UAVs, 2 STAs, backhaul de un enlace
sudo ./start_network_infra.sh 3 5 1      # 3 UAVs, 5 STAs, backhaul MLO
```

El script, por este orden:
1. Crea `/opt/fanet_shared` (carpeta compartida con los contenedores, montada en `/mnt/shared`) y copia ahí los agentes.
2. Por cada nodo: crea el `tap`/bridge del host, clona la imagen base, escribe la configuración LXC (IPs, MACs, límites) y arranca el contenedor.
3. Inyecta las tablas ARP estáticas y las rutas.
4. Arranca en cada UAV **ArduPilot SITL** (`sim_vehicle.py`) y `uav_sdn_agent.py`; en cada STA, `sta_sdn_agent.py`.
5. Lanza NS-3 (`./ns3 run ... --mode=UseLocal --controlMlo=<true|false> --numUAVs=N --numSTAs=M`) **como el usuario que invocó `sudo`**, porque `./ns3` se niega a ejecutarse como root. Puede pedirte la contraseña de sudo. Si el script no detecta ese usuario, imprime el comando para lanzarlo a mano.

La simulación se detiene sola a los 3600 s simulados (en tiempo real).

### Parar y limpiar

```bash
sudo ./stop_network.sh
```

Detecta todos los contenedores que coincidan con `(gcs|uav|sta)[0-9]+`, los destruye y elimina sus bridges, taps y reglas de firewall. **También borra `/opt/fanet_shared`**, así que copia antes los logs que quieras conservar. Ejecútalo siempre antes de relanzar, también tras un fallo de la simulación.

## 5. Direccionamiento

### IPs

| Nodo | Interfaz | IP |
|---|---|---|
| `gcs1` | `eth0` | `10.0.0.1/24` |
| `uav<i>` | `eth0` (backhaul) | `10.0.0.<i+1>/24` |
| `uav<i>` | `eth1` (acceso, AP) | `10.0.<i>.1/24` |
| `sta<j>` | `eth0` | `10.0.<uav>.<20+j>/24`, con `uav = ((j-1) mod N) + 1` |

Rutas: el GCS y cada UAV conocen las subredes de acceso de los demás UAVs (vía su IP de backhaul); cada STA tiene como gateway por defecto la `10.0.<uav>.1` de su UAV. Los UAV tienen `ip_forward` activado.

### MACs

Los contenedores llevan **la misma MAC que NS-3 asigna al dispositivo**. NS-3 las reparte de forma secuencial en el orden de creación, y `get_ns3_mac()` del script reproduce ese orden. Con `K = 1` (sin MLO) o `K = 4` (con MLO, 1 MLD + 3 enlaces por dispositivo de control):

| Dispositivo | Última parte de la MAC (`00:00:00:00:00:XX`) |
|---|---|
| GCS | `1` |
| UAV `i`, backhaul | `1 + K·i` |
| UAV `i`, AP de acceso | `K·(N+1) + i` |
| STA `j` | `K·(N+1) + N + j` |

Ejemplo con N=2, M=2:

| | gcs1 | uav1 ctrl | uav2 ctrl | uav1 acc | uav2 acc | sta1 | sta2 |
|---|---|---|---|---|---|---|---|
| Sin MLO | 01 | 02 | 03 | 04 | 05 | 06 | 07 |
| Con MLO | 01 | 05 | 09 | 0d | 0e | 0f | 10 |

> **Importante:** el argumento `CONTROL_MLO` del script y el flag `--controlMlo` de NS-3 deben ir siempre juntos. El script ya se encarga de pasarlos coherentes; si lanzas NS-3 a mano, usa el mismo valor.

## 6. Interacción con la simulación

El **GCS** (broker MQTT, `10.0.0.1:1883`) gestiona la red publicando mensajes JSON.

### Mover un UAV (`goto`)

```bash
mosquitto_pub -h 10.0.0.1 -t fanet/sdn/goto/uav/1 \
  -m '{"cmd": "goto", "x": 10.0, "y": 5.0, "z": 15.0}'
```

`x, y, z` en metros en el frame local de SITL (el origen es el *home* del vehículo; `z` positiva hacia arriba). El agente pone el autopiloto en `GUIDED` y envía `SET_POSITION_TARGET_LOCAL_NED`.

### Reasociar una STA con otro UAV (handover)

```bash
mosquitto_pub -h 10.0.0.1 -t fanet/sdn/handover/sta/1 -m '{"target_uav_id": 2}'
```

Esto reasocia la `sta1` con el `uav2`. El agente de la STA:
1. Escribe `HANDOVER,1,2` en `topology.txt`; el watchdog de NS-3 (cada 100 ms) llama a `SetNewAssociation` con el BSSID y el SSID del AP de destino.
2. Cambia la IP de la STA a `10.0.2.<sta_id+1>/24` y su gateway por defecto a `10.0.2.1`.

Tras el cambio, la conexión MQTT de esa STA se corta unos segundos y se reconecta sola. En la salida de NS-3 deben verse `[SDN] Procesando Handover: STA=1, UAV=2` y `[SDN] SSID destino: UAV2-Access`.

### Ficheros compartidos (`/opt/fanet_shared` en el host, `/mnt/shared` en los contenedores)

| Fichero | Quién escribe | Quién lee | Contenido |
|---|---|---|---|
| `nodes_coords.txt` | Agentes de los UAV (telemetría, 10 Hz, como máximo 1 escritura/100 ms) | Watchdog de NS-3 | Líneas `TIPO,ID,X,Y,Z` |
| `topology.txt` | Agentes de las STA | Watchdog de NS-3 | Líneas `HANDOVER,ID_STA,ID_UAV` |

El agente del UAV pide `LOCAL_POSITION_NED` al autopiloto y actualiza solo su propia línea con un bloqueo (`flock`), para que varios contenedores escriban a la vez sin pisarse.

## 7. Wi-Fi 7 y MLO

La simulación usa 802.11be en todas las redes (requiere NS-3 ≥ 3.40). Opciones del `.cc`:

| Opción | Por defecto | Descripción |
|---|---|---|
| `--mode` | `UseBridge` | Modo del `TapBridge`. **El script usa `UseLocal`** |
| `--numUAVs`, `--numSTAs` | 2, 2 | Nodos de cada tipo |
| `--controlMlo` | `false` | MLO en el backhaul: 3 enlaces con `SpectrumWifiPhyHelper` (2,4 GHz/20 MHz, 5 GHz/80 MHz, 6 GHz/160 MHz) |
| `--printMacs` | `true` | Al arrancar, imprime las MACs de cada dispositivo (MLD y de cada enlace) |

### Cómo comprobar que se usa Wi-Fi 7 / MLO

1. En la salida de NS-3, las líneas `[MAC] ...` deben mostrar `enlaces=3` en los dispositivos de control si hay MLO.
2. En las capturas `.pcap` (Wireshark), los beacons y las asociaciones deben llevar EHT Capabilities (`wlan.ext_tag.number == 108`), EHT Operation (`== 106`) y, con MLO, Multi-Link Element (`== 107`).
3. Las tramas de datos van agregadas (A-MPDU): las capturas sin radiotap llevan un delimitador de 4 bytes delante de cada MPDU, y Wireshark puede no decodificarlas igual que un frame suelto.

### Capturas y logs

| Fichero | Contenido |
|---|---|
| `captura-uav<i>-*.pcap`, `captura-sta<j>-*.pcap` | Redes de acceso. El nombre es `<prefijo>-<nodo>-<dispositivo>.pcap` |
| `captura-ctrl-*.pcap` | Red de control, si se habilita `EnablePcap`. Con MLO se genera un fichero por enlace (sufijo `-0`, `-1`, `-2`) |
| `/opt/fanet_shared/sitl_uav<i>.log` | Salida de ArduPilot SITL |
| `/opt/fanet_shared/uav_sdn_agent_<i>.log` | Salida del agente de cada UAV |

Las STA no generan log (su salida va a `/dev/null`).

## 8. Recursos

Las **STA** tienen límites de cgroup2 porque solo ejecutan un cliente MQTT: 96 MB de RAM (umbral blando de 64 MB), sin swap, 10 % de una CPU y 64 procesos. Se cambian con `STA_MEM_MAX`, `STA_MEM_HIGH`, `STA_CPU_QUOTA` y `STA_PIDS_MAX` al principio del script. **Los UAV no tienen límites** y cada instancia de ArduPilot SITL consume bastante más (decenas de MB de RAM y CPU apreciable), así que el número de UAVs es lo que más limita el tamaño de la simulación.

Otras variables del script: `ARDUPILOT_DIR`, `SITL_HOME` (posición *home*), `SITL_SPEEDUP` y `SITL_BOOT_STAGGER` (pausa entre arranques de SITL).

## 9. Problemas frecuentes

| Síntoma | Causa y solución |
|---|---|
| `Refusing to run as root` al lanzar NS-3 | `./ns3` no debe ejecutarse como root. El script lo lanza con el usuario de `sudo`; si no lo detecta, lanza el comando que imprime, a mano, como usuario normal |
| `NS_ASSERT failed ... address != m_wifiMac->GetAddress()` | Las MACs de los contenedores no coinciden con las de NS-3. Comprueba que `CONTROL_MLO` y `--controlMlo` coinciden, y compara con el volcado `[MAC]` |
| Los agentes repiten «Broker no disponible» | Mosquitto no está escuchando en `10.0.0.1:1883` dentro de `gcs1` |
| El agente del UAV se queda en «Conectando al autopiloto» | SITL no está enviando MAVLink: revisa `sitl_uav<i>.log` |
| Se agota la RAM al subir el número de contenedores | Reduce `N_UAVS` o `SITL_SPEEDUP`; los límites de las STA ya están aplicados |
| Tras un fallo quedan bridges o contenedores | Ejecuta `sudo ./stop_network.sh` antes de relanzar |

## 10. Limitaciones conocidas

- **Índices de movimiento desalineados.** El watchdog de NS-3 interpreta el ID de `nodes_coords.txt` empezando en 0, pero `uav_sdn_agent.py` escribe el número del UAV empezando en 1. Hay un desfase de uno entre la posición escrita y el nodo que se mueve en NS-3.
- **`goto` no arma ni despega.** El agente no envía órdenes de armado ni de despegue: el dron debe estar ya volando en `GUIDED`.
- **Canal de acceso compartido.** Todas las redes de acceso (todos los UAV↔STA) usan el mismo canal Yans, así que todos los AP y STA se oyen entre sí en la capa física.
- **MLO solo en el backhaul.** Las redes de acceso siguen siendo de un solo enlace.
- **Handover forzado ("hard").** `SetNewAssociation` fuerza el estado de asociación. Por ahora se ha usado con STA de un solo enlace.
- **Esquema de IPs tras un handover.** La STA pasa a `10.0.<uav>.<sta_id+1>`, que no coincide con el esquema de despliegue inicial (`<20+sta_id>`). No hay conflictos, pero conviene saberlo.
- **`Link ID real: 1`.** En algunas llamadas a `SetNewAssociation`, el identificador de enlace es 1 en vez de 0. Pendiente de investigar.