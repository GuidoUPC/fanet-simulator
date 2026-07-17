#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/mobility-module.h"
#include "ns3/wifi-module.h"
#include "ns3/tap-bridge-module.h"
#include "ns3/sta-wifi-mac.h"
#include <fstream>
#include <string>
#include <sstream>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE ("FanetDualLink");

// ==========================================
// WATCHDOG: SINCRONIZACIÓN CON PYTHON (V2 - Archivos Separados)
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
                if (std::string(tipo) == "UAV" && id1 < uavs->GetN()) targetNode = uavs->Get(id1);
                else if (std::string(tipo) == "STA" && id1 < stas->GetN()) targetNode = stas->Get(id1);
                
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
                if (idSta < staAccessDevs->GetN()+1 && idUav < uavAccessDevs->GetN()+1) {   
                    // Extraemos la MAC del nuevo UAV desde tu array de dispositivos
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
                        
                        // ¡Tu nueva función personalizada!
                        staMac->SetNewAssociation(targetBssid);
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

  CommandLine cmd;
  cmd.AddValue ("mode", "Mode setting of TapBridge", mode);
  cmd.AddValue ("numUAVs", "Number of UAVs in the FANET", numUAVs);
  cmd.AddValue ("numSTAs", "Number of ground stations (STAs) in the FANET", numSTAs);
  cmd.Parse (argc, argv);

  GlobalValue::Bind ("SimulatorImplementationType", StringValue ("ns3::RealtimeSimulatorImpl"));
  GlobalValue::Bind ("ChecksumEnabled", BooleanValue (true));

  // ==========================================
  // 1. CREACIÓN DE NODOS
  // ==========================================
  NodeContainer gcsNode;    gcsNode.Create (1);  // gcs1
  NodeContainer uavNodes;   uavNodes.Create (numUAVs); // uav1, uav2
  NodeContainer staNodes;   staNodes.Create (numSTAs); // sta1, sta2

  // ==========================================
  // 2. CONFIGURACIÓN DE MOVILIDAD
  // ==========================================
  MobilityHelper mobility;
  Ptr<ListPositionAllocator> positionAlloc = CreateObject<ListPositionAllocator> ();
  positionAlloc->Add (Vector (0.0, 0.0, 0.0));    // GCS en el origen
  
  // Posiciones iniciales temporales (luego las sobrescribe Python)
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
  // 3. CAPA FÍSICA Y CANALES
  // ==========================================
  YansWifiChannelHelper channelControl = YansWifiChannelHelper::Default ();
  YansWifiChannelHelper channelAccess = YansWifiChannelHelper::Default ();

  YansWifiPhyHelper phyControl; 
  phyControl.SetChannel (channelControl.Create ());
  
  YansWifiPhyHelper phyAccess;  
  phyAccess.SetChannel (channelAccess.Create ());

  WifiHelper wifi;
  wifi.SetStandard (WIFI_STANDARD_80211n);

  // ==========================================
  // 4. RED 1: ENLACE DE CONTROL
  // ==========================================
  WifiMacHelper macControl;
  Ssid ssidControl = Ssid ("FANET-GCS-Control");

  macControl.SetType ("ns3::ApWifiMac", "Ssid", SsidValue (ssidControl));
  NetDeviceContainer gcsDevice = wifi.Install (phyControl, macControl, gcsNode.Get (0));

  macControl.SetType ("ns3::StaWifiMac", "Ssid", SsidValue (ssidControl), "ActiveProbing", BooleanValue (false));
  NetDeviceContainer uavControlDevices = wifi.Install (phyControl, macControl, uavNodes);

  // ==========================================
  // 5. RED 2: ENLACES DE ACCESO LOCAL
  // ==========================================
  WifiMacHelper macAccess;
  NetDeviceContainer uavAccessDevices;
  NetDeviceContainer staAccessDevices;

  // UAV1 y STA1
  Ssid ssidUav1 = Ssid ("UAV1-Access");
  macAccess.SetType ("ns3::ApWifiMac", "Ssid", SsidValue (ssidUav1));
  uavAccessDevices.Add (wifi.Install (phyAccess, macAccess, uavNodes.Get (0))); 

  macAccess.SetType ("ns3::StaWifiMac", "Ssid", SsidValue (ssidUav1), "ActiveProbing", BooleanValue (true));
  staAccessDevices.Add (wifi.Install (phyAccess, macAccess, staNodes.Get (0))); 

  // UAV2 y STA2
  Ssid ssidUav2 = Ssid ("UAV2-Access");
  macAccess.SetType ("ns3::ApWifiMac", "Ssid", SsidValue (ssidUav2));
  uavAccessDevices.Add (wifi.Install (phyAccess, macAccess, uavNodes.Get (1))); 

  macAccess.SetType ("ns3::StaWifiMac", "Ssid", SsidValue (ssidUav2), "ActiveProbing", BooleanValue (true));
  staAccessDevices.Add (wifi.Install (phyAccess, macAccess, staNodes.Get (1))); 

  phyAccess.EnablePcap ("captura-uav", uavAccessDevices.Get (0));
  phyAccess.EnablePcap ("captura-sta", staAccessDevices.Get (0));

  // ==========================================
  // 6. INTEGRACIÓN CON TAP-BRIDGE (LXC)
  // ==========================================
  TapBridgeHelper tapBridge;
  tapBridge.SetAttribute ("Mode", StringValue (mode));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-gcs1"));
  tapBridge.Install (gcsNode.Get (0), gcsDevice.Get (0));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-uav1"));
  tapBridge.Install (uavNodes.Get (0), uavControlDevices.Get (0));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-uav2"));
  tapBridge.Install (uavNodes.Get (1), uavControlDevices.Get (1));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-uav1-a"));
  tapBridge.Install (uavNodes.Get (0), uavAccessDevices.Get (0));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-uav2-a"));
  tapBridge.Install (uavNodes.Get (1), uavAccessDevices.Get (1));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-sta1"));
  tapBridge.Install (staNodes.Get (0), staAccessDevices.Get (0));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-sta2"));
  tapBridge.Install (staNodes.Get (1), staAccessDevices.Get (1)); 

  // ==========================================
  // 7. LIMPIANDO DEL ENTORNO
  // ==========================================
  std::ofstream outCoords ("/opt/fanet_shared/nodes_coords.txt", std::ofstream::trunc);
  outCoords << "# TIPO,ID,X,Y,Z\n";
  outCoords.close();

  std::ofstream outTop ("/opt/fanet_shared/topology.txt", std::ofstream::trunc);
  outTop << "# HANDOVER,ID_STA,ID_UAV\n";
  outTop.close();

  // Iniciar el Watchdog a los 1.0 segundos de simulación
  Simulator::Schedule (Seconds (1.0), &SincronizarSimulador, &uavNodes, &staNodes, &staAccessDevices, &uavAccessDevices);

  std::cout << "🌐 Iniciando FANET Dual-Link en NS-3 (Tiempo real)..." << std::endl;
  Simulator::Stop (Seconds (3600.0));
  Simulator::Run ();
  Simulator::Destroy ();

  return 0;
}