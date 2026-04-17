#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/mobility-module.h"
#include "ns3/wifi-module.h"
#include "ns3/tap-bridge-module.h"

using namespace ns3;

NS_LOG_COMPONENT_DEFINE ("FanetDualLink");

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
  // 2. CONFIGURACIÓN DE MOVILIDAD (Posiciones fijas temporales)
  // ==========================================
  MobilityHelper mobility;
  Ptr<ListPositionAllocator> positionAlloc = CreateObject<ListPositionAllocator> ();
  positionAlloc->Add (Vector (0.0, 0.0, 0.0));    // GCS en el origen
  for (uint32_t i = 0; i < numUAVs; ++i)
  {
    positionAlloc->Add (Vector (rand() % 20 - 10, rand() % 20 - 10, 10.0));
  }
  for (uint32_t i = 0; i < numSTAs; ++i)
  {
    positionAlloc->Add (Vector (rand() % 20 - 10, rand() % 20 - 10, 0.0));
  }

  mobility.SetPositionAllocator (positionAlloc);
  mobility.SetMobilityModel ("ns3::ConstantPositionMobilityModel");
  
  mobility.Install (gcsNode);
  mobility.Install (uavNodes);
  mobility.Install (staNodes);

  // ==========================================
  // 3. CAPA FÍSICA Y CANALES (Dos canales separados)
  // ==========================================
  YansWifiChannelHelper channelControl = YansWifiChannelHelper::Default ();
  YansWifiChannelHelper channelAccess = YansWifiChannelHelper::Default ();

  YansWifiPhyHelper phyControl; // Para enlace GCS <-> UAV (Canal 1)
  phyControl.SetChannel (channelControl.Create ());
  
  YansWifiPhyHelper phyAccess;  // Para enlace UAV <-> STA (Canal 6)
  phyAccess.SetChannel (channelAccess.Create ());

  WifiHelper wifi;
  wifi.SetStandard (WIFI_STANDARD_80211n);

  // ==========================================
  // 4. RED 1: ENLACE DE CONTROL (GCS = AP, UAVs = STA)
  // ==========================================
  WifiMacHelper macControl;
  Ssid ssidControl = Ssid ("FANET-GCS-Control");

  // Configurar GCS como AP
  macControl.SetType ("ns3::ApWifiMac", "Ssid", SsidValue (ssidControl));
  NetDeviceContainer gcsDevice = wifi.Install (phyControl, macControl, gcsNode.Get (0));

  // Configurar UAVs como STA
  macControl.SetType ("ns3::StaWifiMac", "Ssid", SsidValue (ssidControl), "ActiveProbing", BooleanValue (false));
  NetDeviceContainer uavControlDevices = wifi.Install (phyControl, macControl, uavNodes);

  // ==========================================
  // 5. RED 2: ENLACES DE ACCESO LOCAL (UAV = AP, STA = STA)
  // ==========================================
  WifiMacHelper macAccess;
  NetDeviceContainer uavAccessDevices;
  NetDeviceContainer staAccessDevices;

  // UAV1 y STA1
  Ssid ssidUav1 = Ssid ("UAV1-Access");
  macAccess.SetType ("ns3::ApWifiMac", "Ssid", SsidValue (ssidUav1));
  uavAccessDevices.Add (wifi.Install (phyAccess, macAccess, uavNodes.Get (0))); // Tarjeta 2 del UAV1
  // uavAccessDevices.Get (0)->SetAddress (Mac48Address ("00:00:00:00:21:01"));

  macAccess.SetType ("ns3::StaWifiMac", "Ssid", SsidValue (ssidUav1), "ActiveProbing", BooleanValue (false));
  staAccessDevices.Add (wifi.Install (phyAccess, macAccess, staNodes.Get (0))); // Tarjeta 1 de STA1
  // staAccessDevices.Get (0)->SetAddress (Mac48Address ("00:00:00:00:30:01"));

  // UAV2 y STA2
  Ssid ssidUav2 = Ssid ("UAV2-Access");
  macAccess.SetType ("ns3::ApWifiMac", "Ssid", SsidValue (ssidUav2));
  uavAccessDevices.Add (wifi.Install (phyAccess, macAccess, uavNodes.Get (1))); // Tarjeta 2 del UAV2
  // uavAccessDevices.Get (1)->SetAddress (Mac48Address ("00:00:00:00:21:02"));

  macAccess.SetType ("ns3::StaWifiMac", "Ssid", SsidValue (ssidUav2), "ActiveProbing", BooleanValue (false));
  staAccessDevices.Add (wifi.Install (phyAccess, macAccess, staNodes.Get (1))); // Tarjeta 1 de STA2
  // staAccessDevices.Get (1)->SetAddress (Mac48Address ("00:00:00:00:30:02"));

  phyAccess.EnablePcap ("captura-uav", uavAccessDevices.Get (0));
  phyAccess.EnablePcap ("captura-sta", staAccessDevices.Get (0));

  // ==========================================
  // 6. INTEGRACIÓN CON TAP-BRIDGE (LXC)
  // ==========================================
  TapBridgeHelper tapBridge;
  tapBridge.SetAttribute ("Mode", StringValue (mode));

  // Conectar GCS
  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-gcs1"));
  tapBridge.Install (gcsNode.Get (0), gcsDevice.Get (0));

  // Conectar UAVs (Por ahora, asociamos el TAP de bash a la red de CONTROL)
  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-uav1"));
  tapBridge.Install (uavNodes.Get (0), uavControlDevices.Get (0));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-uav2"));
  tapBridge.Install (uavNodes.Get (1), uavControlDevices.Get (1));

    // Conectar UAVs (Por ahora, asociamos el TAP de bash a la red de ACCESO)
  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-uav1-a"));
  tapBridge.Install (uavNodes.Get (0), uavAccessDevices.Get (0));

  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-uav2-a"));
  tapBridge.Install (uavNodes.Get (1), uavAccessDevices.Get (1));

  // Conectar STAs terrestres
  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-sta1"));
  tapBridge.Install (staNodes.Get (0), staAccessDevices.Get (0));

  // Nota: STA2 está en tu script como concepto, pero no la añadiste en el array NODES 
  //    de start_network.sh. Si añades tap-sta2, descomenta esto:
  tapBridge.SetAttribute ("DeviceName", StringValue ("tap-sta2"));
  tapBridge.Install (staNodes.Get (1), staAccessDevices.Get (1)); 

  // ==========================================
  // 7. INICIO DE LA SIMULACIÓN
  // ==========================================
  std::cout << "🌐 Iniciando FANET Dual-Link en NS-3 (Tiempo real)..." << std::endl;
  Simulator::Stop (Seconds (3600.0)); // Corre por 1 hora
  Simulator::Run ();
  Simulator::Destroy ();

  return 0;
}