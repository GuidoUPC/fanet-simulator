#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/mobility-module.h"
#include "ns3/wifi-module.h"
#include "ns3/tap-bridge-module.h"
#include "ns3/sta-wifi-mac.h"
#include "ns3/spectrum-module.h"      // MultiModelSpectrumChannel (necesario para MLO)
#include "ns3/propagation-module.h"   // modelos de perdida/retardo del canal de espectro
#include "ns3/frame-exchange-manager.h"
#include <fstream>
#include <string>
#include <sstream>
#include <vector>
#include <algorithm>
#include <cstdlib>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE ("FanetDualLink");

#include <chrono>
#include <filesystem>


static std::chrono::steady_clock::time_point g_wall0;
static std::ofstream g_lagCsv;   // registro del LAG: segundo de simulacion, retraso
void LagProbe () {
  double sim = Simulator::Now ().GetSeconds ();
  double wall = std::chrono::duration<double> (std::chrono::steady_clock::now () - g_wall0).count ();
  double lag = wall - sim;
  std::cout << "[LAG] sim=" << sim << "s wall=" << wall
            << "s retraso=" << lag << "s" << std::endl;
  if (g_lagCsv.is_open ()) {
    // flush en cada linea: la simulacion suele terminarse con Ctrl+C / kill,
    // y asi no se pierde nada de lo registrado
    g_lagCsv << sim << "," << lag << std::endl;
  }
  Simulator::Schedule (Seconds (1.0), &LagProbe);
}
// ==========================================
// CANALES DE LA RED DE ACCESO
// Cada UAV usa un canal de 80 MHz distinto en 5 GHz (los 6 no solapados).
// Ventajas: (1) los BSS de distintos UAVs no compiten por el medio y
// (2) YansWifiChannel::Send descarta los PHY de otro canal ANTES de calcular
// propagacion y programar eventos, lo que ahorra mucha CPU (sin esto el coste
// crece con (UAVs+STAs)^2). Con mas de 6 UAVs los canales se reutilizan.
// ==========================================
static const uint8_t kAccessChannels80MHz[] = {42, 58, 106, 122, 138, 155};
static bool g_accessSameChannel = false;   // --accessSameChannel=true: comportamiento antiguo

// uavIndex es 0-indexado (UAV1 -> 0)
std::string AccessChannelSettings (uint32_t uavIndex) {
    const uint32_t n = sizeof (kAccessChannels80MHz) / sizeof (kAccessChannels80MHz[0]);
    uint8_t ch = g_accessSameChannel ? kAccessChannels80MHz[0] : kAccessChannels80MHz[uavIndex % n];
    return "{" + std::to_string (ch) + ", 80, BAND_5GHZ, 0}";
}

// ==========================================
// WATCHDOG: SINCRONIZACION CON PYTHON (V2 - Archivos Separados)
// ==========================================
void cleanTopologyFile(std::string pathTopology) {
    std::ofstream ofs(pathTopology, std::ofstream::out | std::ofstream::trunc);
    ofs.close();
}

void SincronizarSimulador (NodeContainer* uavs, NodeContainer* stas,
                           NetDeviceContainer* staAccessDevs, NetDeviceContainer* uavAccessDevs) {

    // Rutas absolutas hacia la carpeta compartida con LXC
    std::string pathCoords = "/opt/fanet_shared/nodes_coords.txt";
    std::string pathTopology = "/opt/fanet_shared/topology.txt";
    std::string line;

    // --- 1. PROCESAR MOVIMIENTO (nodes_coords.txt) ---
    std::ifstream fileCoords(pathCoords);
    if (fileCoords.is_open()) {
        while (std::getline(fileCoords, line)) {
            if (line.empty() || line[0] == '#') continue;

            char tipo[20];
            int id1;
            double x, y, z;

            if (sscanf(line.c_str(), "%[^,],%d,%lf,%lf,%lf", tipo, &id1, &x, &y, &z) == 5) {
                Ptr<Node> targetNode = nullptr;
                if (std::string(tipo) == "UAV" && id1 >= 0 && id1 < (int)uavs->GetN()) targetNode = uavs->Get(id1);
                else if (std::string(tipo) == "STA" && id1 >= 0 && id1 < (int)stas->GetN()) targetNode = stas->Get(id1);

                if (targetNode) {
                    Ptr<MobilityModel> mob = targetNode->GetObject<MobilityModel>();
                    if (mob) mob->SetPosition(Vector(x, y, z));
                }
            }
        }
        fileCoords.close();
    }

    // --- 2. PROCESAR COMANDOS SDN (topology.txt) ---
    std::ifstream fileTopology(pathTopology);
    if (fileTopology.is_open()) {
        while (std::getline(fileTopology, line)) {
            if (line.empty() || line[0] == '#') continue;

            int idSta, idUav;
            if (sscanf(line.c_str(), "HANDOVER,%d,%d", &idSta, &idUav) == 2) {
                std::cout << "[SDN] Procesando Handover: STA=" << idSta << ", UAV=" << idUav << std::endl;
                // idSta / idUav son 1-indexados (igual que los nombres sta1..staM / uav1..uavN)
                if (idSta >= 1 && idSta <= (int)staAccessDevs->GetN() &&
                    idUav >= 1 && idUav <= (int)uavAccessDevs->GetN()) {
                    // Extraemos la MAC del nuevo UAV desde el array de dispositivos de acceso
                    Ptr<WifiNetDevice> targetUavDev = DynamicCast<WifiNetDevice>(uavAccessDevs->Get(idUav-1));
                    Mac48Address targetBssid = targetUavDev->GetMac()->GetAddress();
                    std::cout << "New BSSID: " << targetBssid << std::endl;
                    // Obtenemos el StaWifiMac
                    Ptr<WifiNetDevice> staDev = DynamicCast<WifiNetDevice>(staAccessDevs->Get(idSta-1));
                    Ptr<StaWifiMac> staMac = DynamicCast<StaWifiMac>(staDev->GetMac());
                    Mac48Address currentBssid = staMac->GetBssid(0);
                    std::cout << "Current BSSID before: " << currentBssid << std::endl;
                    // Si el BSSID es diferente, disparamos la puerta trasera
                    if (currentBssid != targetBssid) {
                        std::cout << "[SDN] Forzando Hard Handover hacia MAC: " << targetBssid << std::endl;
                        
                        std::cout << "idSta: " << idSta << std::endl;
                        std::cout << "idUav: " << idUav << std::endl;

                        // Funcion personalizada de handover forzado
                        Ssid targetSsid = targetUavDev->GetMac()->GetSsid();
                        // ORDEN IMPORTANTE: primero SetNewAssociation (deja la STA en
                        // WAIT_ASSOC_RESP) y despues el cambio de canal en el mismo evento.
                        // Si se cambiara de canal estando ASSOCIATED, StaWifiMac llamaria a
                        // Disassociated() y lanzaria un escaneo que pisaria el handover.
                        // La Association Request queda en cola y sale tras el cambio de
                        // canal (ChannelSwitchDelay = 250 us); si se perdiera, el
                        // AssocRequestTimeout la reenvia.
                        staMac->SetNewAssociation (targetBssid, targetSsid);
                        std::string newChannel = AccessChannelSettings (idUav - 1);
                        std::cout << "[SDN] Cambiando canal de STA" << idSta << " a " << newChannel << std::endl;
                        staDev->GetPhy ()->SetAttribute ("ChannelSettings", StringValue (newChannel));
                    }
                    std::cout << "Current BSSID after: " << staMac->GetBssid(0) << std::endl;
                }
                cleanTopologyFile(pathTopology);
            }
        }
        fileTopology.close();
    }

    // Volver a comprobar en 100 ms
    Simulator::Schedule (MilliSeconds(100), &SincronizarSimulador, uavs, stas, staAccessDevs, uavAccessDevs);
}

int main (int argc, char *argv[])
{
  std::string mode = "UseBridge";
  uint32_t numUAVs = 2;
  uint32_t numSTAs = 2;
  bool controlMlo = false;   // fase 1 de MLO: solo la red de control (backhaul)
  bool printMacs = true;
  bool lagCsv = true;                    // guardar el registro del LAG en CSV
  std::string lagDir = "lag_logs";       // carpeta del CSV (relativa al directorio de ns-3)
  bool pcap = false;                // las capturas PCAP cuestan mucha CPU en tiempo real
  bool accessSameChannel = false;   // true = todas las redes de acceso en el mismo canal
  // Numero de enlaces MLO de la red de control (1, 2 o 3) y bandas que usan.
  // Si --ctrlBands no se da, se usan las primeras ctrlLinks bandas de 2.4,5,6.
  uint32_t ctrlLinks = 3;
  std::string ctrlBands = "";
  // Anchos (MHz) de los enlaces MLO de control, uno por banda y en el mismo
  // orden que --ctrlBands. Si no se da, 2.4 GHz=20, 5 GHz=80, 6 GHz=160.
  // El coste de CPU de SpectrumWifiPhy crece con el ancho: 20/80/160 no llega a
  // tiempo real ni a 20 Mbit/s; con 20,20,20 se mantiene en tiempo real hasta ~50 Mbit/s.
  std::string ctrlWidths = "";

  CommandLine cmd;
  cmd.AddValue ("mode", "Mode setting of TapBridge", mode);
  cmd.AddValue ("numUAVs", "Number of UAVs in the FANET", numUAVs);
  cmd.AddValue ("numSTAs", "Number of ground stations (STAs) in the FANET", numSTAs);
  cmd.AddValue ("controlMlo", "Usar Wi-Fi 7 Multi-Link (1-3 enlaces en 2.4/5/6 GHz) en la red de control GCS-UAV", controlMlo);
  cmd.AddValue ("ctrlLinks", "Numero de enlaces MLO de la red de control (1, 2 o 3)", ctrlLinks);
  cmd.AddValue ("ctrlBands", "Bandas de los enlaces MLO de control, separadas por comas (2.4, 5, 6; p.ej. 5,6). "
                "Por defecto las primeras ctrlLinks de 2.4,5,6", ctrlBands);
  cmd.AddValue ("pcap", "Activar capturas PCAP (penaliza mucho el rendimiento en tiempo real)", pcap);
  cmd.AddValue ("ctrlWidths", "Anchos MHz de los enlaces MLO de control, uno por banda de ctrlBands (p.ej. 20,20,20)", ctrlWidths);
  cmd.AddValue ("accessSameChannel", "Todas las redes de acceso en el mismo canal (comportamiento antiguo, mas CPU)", accessSameChannel);
  cmd.AddValue ("lagCsv", "Guardar el registro del LAG (segundo de simulacion, retraso) en un CSV", lagCsv);
  cmd.AddValue ("lagDir", "Carpeta donde se guarda el CSV del LAG", lagDir);
  cmd.AddValue ("printMacs", "Imprimir direcciones MAC (dispositivo/MLD y por enlace) de todos los dispositivos", printMacs);
  cmd.Parse (argc, argv);
  g_accessSameChannel = accessSameChannel;

  // --- Configuracion de los enlaces MLO de control (1, 2 o 3) ---
  struct CtrlLinkCfg {
    std::string name;        // "2.4", "5" o "6"
    std::string bandStr;     // BAND_xGHZ para ChannelSettings
    FrequencyRange range;    // rango del canal de espectro
    int width;               // MHz
  };
  auto splitCsv = [] (const std::string& str) {
    std::vector<std::string> out;
    std::stringstream ss (str);
    std::string item;
    while (std::getline (ss, item, ',')) {
      if (!item.empty ()) out.push_back (item);
    }
    return out;
  };

  NS_ABORT_MSG_IF (ctrlLinks < 1 || ctrlLinks > 3, "--ctrlLinks debe ser 1, 2 o 3: " << ctrlLinks);
  std::vector<std::string> bandNames = splitCsv (ctrlBands);
  if (bandNames.empty ()) {
    const std::vector<std::string> allBands = {"2.4", "5", "6"};
    bandNames.assign (allBands.begin (), allBands.begin () + ctrlLinks);
  }
  NS_ABORT_MSG_IF (bandNames.size () != ctrlLinks,
                   "--ctrlBands tiene " << bandNames.size () << " banda(s) pero --ctrlLinks=" << ctrlLinks);
  std::vector<std::string> widthStrs = splitCsv (ctrlWidths);
  NS_ABORT_MSG_IF (!widthStrs.empty () && widthStrs.size () != ctrlLinks,
                   "--ctrlWidths tiene " << widthStrs.size () << " ancho(s) pero hay " << ctrlLinks << " enlace(s)");

  std::vector<CtrlLinkCfg> ctrlLinkCfgs;
  for (uint32_t i = 0; i < ctrlLinks; ++i) {
    CtrlLinkCfg c;
    c.name = bandNames[i];
    std::vector<int> validWidths;
    int defaultWidth = 20;
    if (c.name == "2.4") {
      c.bandStr = "BAND_2_4GHZ"; c.range = WIFI_SPECTRUM_2_4_GHZ; validWidths = {20, 40}; defaultWidth = 20;
    } else if (c.name == "5") {
      c.bandStr = "BAND_5GHZ"; c.range = WIFI_SPECTRUM_5_GHZ; validWidths = {20, 40, 80, 160}; defaultWidth = 80;
    } else if (c.name == "6") {
      c.bandStr = "BAND_6GHZ"; c.range = WIFI_SPECTRUM_6_GHZ; validWidths = {20, 40, 80, 160, 320}; defaultWidth = 160;
    } else {
      NS_ABORT_MSG ("Banda no valida en --ctrlBands (2.4, 5 o 6): " << c.name);
    }
    for (const auto& prev : ctrlLinkCfgs) {
      // Un MLD no puede tener dos enlaces en la misma banda con este modelo
      // (un canal de espectro por banda).
      NS_ABORT_MSG_IF (prev.name == c.name, "Banda repetida en --ctrlBands: " << c.name);
    }
    c.width = widthStrs.empty () ? defaultWidth : std::atoi (widthStrs[i].c_str ());
    NS_ABORT_MSG_IF (std::find (validWidths.begin (), validWidths.end (), c.width) == validWidths.end (),
                     "Ancho no valido para " << c.name << " GHz: " << c.width);
    ctrlLinkCfgs.push_back (c);
  }
  if (controlMlo) {
    std::cout << "[MLO] Red de control con " << ctrlLinks << " enlace(s):";
    for (const auto& c : ctrlLinkCfgs) {
      std::cout << " " << c.name << " GHz=" << c.width << " MHz;";
    }
    std::cout << std::endl;
  }

  NS_ASSERT_MSG (numUAVs >= 1, "Se requiere al menos 1 UAV (numUAVs >= 1)");

  GlobalValue::Bind ("SimulatorImplementationType", StringValue ("ns3::RealtimeSimulatorImpl"));
  GlobalValue::Bind ("ChecksumEnabled", BooleanValue (true));

  // ==========================================
  // 1. CREACION DE NODOS
  // ==========================================
  NodeContainer gcsNode;    gcsNode.Create (1);        // gcs1
  NodeContainer uavNodes;   uavNodes.Create (numUAVs);  // uav1..uavN
  NodeContainer staNodes;   staNodes.Create (numSTAs);  // sta1..staM

  // ==========================================
  // 2. CONFIGURACION DE MOVILIDAD
  // ==========================================
  MobilityHelper mobility;
  Ptr<ListPositionAllocator> positionAlloc = CreateObject<ListPositionAllocator> ();
  positionAlloc->Add (Vector (0.0, 0.0, 0.0));    // GCS en el origen

  // Posiciones iniciales temporales (luego las sobrescribe el watchdog)
  for (uint32_t i = 0; i < numUAVs; ++i) {
    positionAlloc->Add (Vector (rand() % 20 - 10, rand() % 20 - 10, 10.0));
  }
  for (uint32_t i = 0; i < numSTAs; ++i) {
    positionAlloc->Add (Vector (rand() % 20 - 10, rand() % 20 - 10, 0.0));
  }

  mobility.SetPositionAllocator (positionAlloc);
  mobility.SetMobilityModel ("ns3::ConstantPositionMobilityModel");

  mobility.Install (gcsNode);
  mobility.Install (uavNodes);
  mobility.Install (staNodes);

  // ==========================================
  // 3. CAPA FISICA Y CANALES
  // ==========================================
  YansWifiChannelHelper channelAccess = YansWifiChannelHelper::Default ();

  // --- Red de control (backhaul GCS <-> UAV) ---
  // Sin MLO: PHY Yans de un solo enlace (como antes).
  // Con MLO (--controlMlo=true): PHY de espectro con ctrlLinks (1-3) enlaces por dispositivo.
  YansWifiChannelHelper channelControl = YansWifiChannelHelper::Default ();
  YansWifiPhyHelper phyControlYans;
  phyControlYans.SetChannel (channelControl.Create ());

  SpectrumWifiPhyHelper phyControlMlo (ctrlLinks);
  {
    // A diferencia de YansWifiChannelHelper::Default(), el canal de espectro
    // NO trae modelos de perdida/retardo: hay que anadirlos o la distancia
    // entre nodos no tendria ningun efecto.
    // Un canal por banda (como en examples/wireless/wifi-eht-network.cc): con un
    // unico canal compartido, cada trama se entrega y convierte a los PHY de
    // todas las bandas, lo que multiplica el coste de CPU sin aportar nada al modelo.
    for (uint32_t i = 0; i < ctrlLinks; ++i) {
      const CtrlLinkCfg& c = ctrlLinkCfgs[i];
      Ptr<MultiModelSpectrumChannel> spectrumChannel = CreateObject<MultiModelSpectrumChannel> ();
      spectrumChannel->AddPropagationLossModel (CreateObject<LogDistancePropagationLossModel> ());
      spectrumChannel->SetPropagationDelayModel (CreateObject<ConstantSpeedPropagationDelayModel> ());
      phyControlMlo.AddChannel (spectrumChannel, c.range);
      phyControlMlo.Set (i, "ChannelSettings",
                         StringValue ("{0, " + std::to_string (c.width) + ", " + c.bandStr + ", 0}"));
    }
    // No procesar senales de interfaces inactivas (ahorra CPU)
    phyControlMlo.Set ("TrackSignalsFromInactiveInterfaces", BooleanValue (false));
  }
  const WifiPhyHelper& phyControl = controlMlo ? static_cast<const WifiPhyHelper&> (phyControlMlo)
                                               : static_cast<const WifiPhyHelper&> (phyControlYans);

                                               // justo despues de crear phyControlMlo
  phyControlMlo.SetPcapCaptureType (WifiPhyHelper::PcapCaptureType::PCAP_PER_LINK);


  // --- Redes de acceso (UAV <-> STA): siguen siendo de un solo enlace ---
  YansWifiPhyHelper phyAccess;
  phyAccess.SetChannel (channelAccess.Create ());

  WifiHelper wifi;
  // Wi-Fi 7 (IEEE 802.11be / EHT). Requiere ns-3 >= 3.40.
  // Por defecto (controlMlo=false) cada dispositivo tiene 1 enlace, asi que el
  // orden/numero de MACs automaticas de NS-3 no cambia. Con --controlMlo=true
  // los dispositivos de la red de control pasan a tener ctrlLinks enlaces (MLO) y
  // cambia como se asignan las MACs: ver el volcado de --printMacs.
  wifi.SetStandard (WIFI_STANDARD_80211be);

  // ==========================================
  // 4. RED 1: ENLACE DE CONTROL / BACKHAUL (GCS = AP, cada UAV = STA)
  //
  // IMPORTANTE - orden de creacion de dispositivos: NS-3 asigna las MACs de
  // forma automatica y secuencial en el orden en que se llama a wifi.Install().
  // start_network.sh reproduce EXACTAMENTE este orden para poder fijar en LXC
  // la misma MAC que NS-3 le va a asignar a cada nodo/interfaz:
  //   1) AP de control del GCS                  -> MAC ...01
  //   2) STA de control de cada UAV (uav1..uavN) -> MAC ...02 .. (N+1)
  // ==========================================
  WifiMacHelper macControl;
  Ssid ssidControl = Ssid ("FANET-GCS-Control");

  macControl.SetType ("ns3::ApWifiMac", "Ssid", SsidValue (ssidControl));
  NetDeviceContainer gcsDevice = wifi.Install (phyControl, macControl, gcsNode.Get (0));

  macControl.SetType ("ns3::StaWifiMac", "Ssid", SsidValue (ssidControl), "ActiveProbing", BooleanValue (false));
  NetDeviceContainer uavControlDevices = wifi.Install (phyControl, macControl, uavNodes);

  // ==========================================
  // 5. RED 2: ENLACES DE ACCESO LOCAL (cada UAV = AP de su propia red)
  //
  // Continua la numeracion de MACs:
  //   3) AP de acceso de cada UAV (uav1..uavN)   -> MAC ...(N+2) .. (2N+1)
  //   4) STA de acceso de cada STA (sta1..staM)  -> MAC ...(2N+2) .. (2N+M+1)
  //
  // Reparto STA -> UAV en round-robin: STA i (1-indexado) se asocia al UAV
  // ((i-1) % numUAVs) + 1. start_network.sh usa el mismo criterio para saber
  // en que subred de acceso (10.0.<uav_id>.0/24) debe vivir cada STA.
  // ==========================================
  WifiMacHelper macAccess;
  NetDeviceContainer uavAccessDevices;
  NetDeviceContainer staAccessDevices;
  std::vector<Ssid> uavAccessSsids (numUAVs);

  // 3) APs de acceso de todos los UAVs primero (mantiene el orden de MAC predecible)
  for (uint32_t i = 0; i < numUAVs; ++i) {
    std::ostringstream ssidName;
    ssidName << "UAV" << (i + 1) << "-Access";
    uavAccessSsids[i] = Ssid (ssidName.str ());

    macAccess.SetType ("ns3::ApWifiMac", "Ssid", SsidValue (uavAccessSsids[i]));
    phyAccess.Set ("ChannelSettings", StringValue (AccessChannelSettings (i)));
    uavAccessDevices.Add (wifi.Install (phyAccess, macAccess, uavNodes.Get (i)));
  }

  // 4) STAs de acceso, cada una unida al SSID del UAV que le corresponde
  for (uint32_t i = 0; i < numSTAs; ++i) {
    uint32_t uavIndex = i % numUAVs; // STA(i+1) -> UAV(uavIndex+1)

    macAccess.SetType ("ns3::StaWifiMac", "Ssid", SsidValue (uavAccessSsids[uavIndex]), "ActiveProbing", BooleanValue (true));
    phyAccess.Set ("ChannelSettings", StringValue (AccessChannelSettings (uavIndex)));
    staAccessDevices.Add (wifi.Install (phyAccess, macAccess, staNodes.Get (i)));
  }

  if (pcap) {
    for (uint32_t i = 0; i < numUAVs; ++i) {
      phyAccess.EnablePcap ("captura-uav" + std::to_string (i + 1), uavAccessDevices.Get (i));
    }
    for (uint32_t i = 0; i < numSTAs; ++i) {
      phyAccess.EnablePcap ("captura-sta" + std::to_string (i + 1), staAccessDevices.Get (i));
    }
  }

  // despues de los wifi.Install de la red de control
  if (pcap && controlMlo) {
    phyControlMlo.EnablePcap ("captura-ctrl-gcs", gcsDevice.Get (0));
    phyControlMlo.EnablePcap ("captura-ctrl-uav1", uavControlDevices.Get (0));
  }

  // ==========================================
  // DIAGNOSTICO: direcciones MAC (dispositivo/MLD y una por enlace)
  // Sirve para ajustar get_ns3_mac() de start_network_infra.sh cuando se usa MLO.
  // ==========================================
  if (printMacs) {
    auto dumpMacs = [] (const std::string& name, Ptr<NetDevice> nd) {
      Ptr<WifiNetDevice> dev = DynamicCast<WifiNetDevice> (nd);
      Ptr<WifiMac> mac = dev->GetMac ();
      std::cout << "[MAC] " << name << " | dispositivo/MLD=" << dev->GetAddress ()
                << " | enlaces=" << +mac->GetNLinks ();
      for (uint8_t l = 0; l < mac->GetNLinks (); ++l) {
        std::cout << " | link" << +l << "=" << mac->GetFrameExchangeManager (l)->GetAddress ();
      }
      std::cout << std::endl;
    };
    dumpMacs ("GCS1", gcsDevice.Get (0));
    for (uint32_t i = 0; i < numUAVs; ++i) {
      dumpMacs ("UAV" + std::to_string (i + 1) + "-ctrl", uavControlDevices.Get (i));
      dumpMacs ("UAV" + std::to_string (i + 1) + "-acc ", uavAccessDevices.Get (i));
    }
    for (uint32_t i = 0; i < numSTAs; ++i) {
      dumpMacs ("STA" + std::to_string (i + 1) + "     ", staAccessDevices.Get (i));
    }
  }

  // ==========================================
  // 6. INTEGRACION CON TAP-BRIDGE (LXC)
  // ==========================================
  TapBridgeHelper tapBridge;
  tapBridge.SetAttribute ("Mode", StringValue (mode));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-gcs1"));
  tapBridge.Install (gcsNode.Get (0), gcsDevice.Get (0));

  for (uint32_t i = 0; i < numUAVs; ++i) {
    std::ostringstream tapCtrl;
    tapCtrl << "tap-uav" << (i + 1);
    tapBridge.SetAttribute ("DeviceName", StringValue (tapCtrl.str ()));
    tapBridge.Install (uavNodes.Get (i), uavControlDevices.Get (i));

    std::ostringstream tapAcc;
    tapAcc << "tap-uav" << (i + 1) << "-a";
    tapBridge.SetAttribute ("DeviceName", StringValue (tapAcc.str ()));
    tapBridge.Install (uavNodes.Get (i), uavAccessDevices.Get (i));
  }

  for (uint32_t i = 0; i < numSTAs; ++i) {
    std::ostringstream tapSta;
    tapSta << "tap-sta" << (i + 1);
    tapBridge.SetAttribute ("DeviceName", StringValue (tapSta.str ()));
    tapBridge.Install (staNodes.Get (i), staAccessDevices.Get (i));
  }

  // ==========================================
  // 7. LIMPIANDO DEL ENTORNO
  // ==========================================
  std::ofstream outCoords ("/opt/fanet_shared/nodes_coords.txt", std::ofstream::trunc);
  outCoords << "# TIPO,ID,X,Y,Z\n";
  outCoords.close();

  std::ofstream outTop ("/opt/fanet_shared/topology.txt", std::ofstream::trunc);
  outTop << "# HANDOVER,ID_STA,ID_UAV\n";
  outTop.close();

  // Iniciar el Watchdog a los 1.0 segundos de simulacion
  Simulator::Schedule (Seconds (1.0), &SincronizarSimulador, &uavNodes, &staNodes, &staAccessDevices, &uavAccessDevices);


  std::cout << "🌐 Iniciando FANET Dual-Link en NS-3 (" << numUAVs << " UAV(s), "
            << numSTAs << " STA(s), tiempo real)..." << std::endl;
  Simulator::Stop (Seconds (3600.0));

  if (lagCsv) {
    // Nombre segun la configuracion del escenario, p.ej.
    //   2AP_2STA_3LINK_40-40-40WIDTHS_24-5-6BANDS.csv   (con MLO)
    //   2AP_2STA_NOMLO.csv                              (sin MLO)
    std::string base = std::to_string (numUAVs) + "AP_" + std::to_string (numSTAs) + "STA_";
    if (controlMlo) {
      std::string widths, bands;
      for (const auto& c : ctrlLinkCfgs) {
        if (!widths.empty ()) { widths += "-"; bands += "-"; }
        widths += std::to_string (c.width);
        bands += (c.name == "2.4") ? "24" : c.name;
      }
      base += std::to_string (ctrlLinks) + "LINK_" + widths + "WIDTHS_" + bands + "BANDS";
    } else {
      base += "NOMLO";
    }
    std::filesystem::create_directories (lagDir);
    // No sobrescribir ejecuciones anteriores del mismo escenario: _2, _3, ...
    std::filesystem::path csvPath = std::filesystem::path (lagDir) / (base + ".csv");
    for (int n = 2; std::filesystem::exists (csvPath); ++n) {
      csvPath = std::filesystem::path (lagDir) / (base + "_" + std::to_string (n) + ".csv");
    }
    g_lagCsv.open (csvPath);
    NS_ABORT_MSG_IF (!g_lagCsv.is_open (), "No se pudo crear el CSV del LAG: " << csvPath);
    g_lagCsv << "sim_s,lag_s" << std::endl;
    std::cout << "[LAG] Registrando en " << std::filesystem::absolute (csvPath) << std::endl;
  }

  g_wall0 = std::chrono::steady_clock::now ();
  Simulator::Schedule (Seconds (1.0), &LagProbe);
  
  Simulator::Run ();
  Simulator::Destroy ();
  if (g_lagCsv.is_open ()) {
    g_lagCsv.close ();
  }

  return 0;
}