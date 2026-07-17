#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/mobility-module.h"
#include "ns3/wifi-module.h"
#include "ns3/tap-bridge-module.h"
#include "ns3/wifi-net-device.h"
#include "ns3/wifi-mac.h"
#include <iomanip>
#include <sstream>
#include "ns3/mac48-address.h"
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
  NodeContainer gcsNode;    gcsNode.Create (1);  
  NodeContainer uavNodes;   uavNodes.Create (numUAVs); 
  NodeContainer staNodes;   staNodes.Create (numSTAs); 

  // ==========================================
  // 2. CONFIGURACIÓN DE MOVILIDAD
  // ==========================================
  MobilityHelper mobility;
  Ptr<ListPositionAllocator> positionAlloc = CreateObject<ListPositionAllocator> ();
  positionAlloc->Add (Vector (0.0, 0.0, 0.0));    
  for (uint32_t i = 0; i < numUAVs; ++i) { positionAlloc->Add (Vector (rand() % 20 - 10, rand() % 20 - 10, 10.0)); }
  for (uint32_t i = 0; i < numSTAs; ++i) { positionAlloc->Add (Vector (rand() % 20 - 10, rand() % 20 - 10, 0.0)); }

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

  // --- SOLUCIÓN DE ESTABILIDAD: ESTÁNDAR 802.11a ---
  WifiHelper wifi;
  wifi.SetStandard (WIFI_STANDARD_80211a);
  wifi.SetRemoteStationManager ("ns3::IdealWifiManager");

 // ==========================================
  // 4. RED 1: ENLACE DE CONTROL 
  // ==========================================
  WifiMacHelper macControl;
  // OcbWifiMac: Tráfico en bruto, sin Beacons, sin filtro BSSID
  macControl.SetType ("ns3::OcbWifiMac"); 
  
  NetDeviceContainer gcsDevice = wifi.Install (phyControl, macControl, gcsNode.Get (0));
  // 🟢 FORZAR MAC GCS (Asumiendo ID=1 -> 00:00:00:00:10:01)
  gcsDevice.Get(0)->SetAddress(Mac48Address("00:00:00:00:10:01"));

  NetDeviceContainer uavControlDevices = wifi.Install (phyControl, macControl, uavNodes);
  
  // 🟢 FORZAR MACs UAV CONTROL (Bucle dinámico para 20:01, 20:02...)
  for (uint32_t i = 0; i < uavControlDevices.GetN(); ++i) {
      std::ostringstream macStr;
      macStr << "00:00:00:00:20:" << std::hex << std::setw(2) << std::setfill('0') << (i + 1);
      uavControlDevices.Get(i)->SetAddress(Mac48Address(macStr.str().c_str()));
  }

  // ==========================================
  // 5. RED 2: ENLACES DE ACCESO LOCAL 
  // ==========================================
  WifiMacHelper macAccess;
  macAccess.SetType ("ns3::OcbWifiMac"); // OcbWifiMac soluciona el filtro BSSID

  NetDeviceContainer uavAccessDevices;
  NetDeviceContainer staAccessDevices;
  
  // -- Par 1 (UAV1 <-> STA1) --
  uavAccessDevices.Add (wifi.Install (phyAccess, macAccess, uavNodes.Get (0))); 
  staAccessDevices.Add (wifi.Install (phyAccess, macAccess, staNodes.Get (0))); 
  
  // 🟢 FORZAR MACs ACCESO PAR 1 (ID=1)
  uavAccessDevices.Get(0)->SetAddress(Mac48Address("00:00:00:00:21:01"));
  staAccessDevices.Get(0)->SetAddress(Mac48Address("00:00:00:00:30:01"));

  // -- Par 2 (UAV2 <-> STA2) --
  uavAccessDevices.Add (wifi.Install (phyAccess, macAccess, uavNodes.Get (1))); 
  staAccessDevices.Add (wifi.Install (phyAccess, macAccess, staNodes.Get (1))); 
  
  // 🟢 FORZAR MACs ACCESO PAR 2 (ID=2)
  uavAccessDevices.Get(1)->SetAddress(Mac48Address("00:00:00:00:21:02"));
  staAccessDevices.Get(1)->SetAddress(Mac48Address("00:00:00:00:30:02"));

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
  // 7. INICIO DE LA SIMULACIÓN
  // ==========================================
  std::cout << "🌐 Iniciando FANET Dual-Link en NS-3 (802.11a / Ad-Hoc / Tiempo real)..." << std::endl;
  Simulator::Stop (Seconds (3600.0)); 
  Simulator::Run ();
  Simulator::Destroy ();

  return 0;
}
