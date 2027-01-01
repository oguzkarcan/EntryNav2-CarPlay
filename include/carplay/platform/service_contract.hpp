#ifndef CARPLAY_PLATFORM_SERVICE_CONTRACT_HPP
#define CARPLAY_PLATFORM_SERVICE_CONTRACT_HPP

// Shared filesystem layout and IPC contract between the iDrive HMI plugin (libEntryCarPlay.so),
// the service supervisor, and the CarPlay daemon (carplayd) on BMW HU_ENTRYNAV2.
//
// Target partition layout on HU_ENTRYNAV2:
//   * /opt/carplay/carplayd                        (system partition, executable)
//   * /opt/hmi/data/ro/Plugins/EntryCarPlay/       (RHMI plugin .so, .manifest, .xml, text/image zips)
//   * /var/local/data/CarPlay/                     (persistent rw data partition; mounted noexec!)
//   * /tmp/                                        (tmpfs runtime state, sockets, logs)

#include <stdint.h>

namespace carplay {
namespace platform {
namespace contract {

// ---- Project version (kept in sync with VERSION and hmiapp/make_db.py) ----
static const char* const kVersion = "0.4.5-beta.4";

// ---- System partition binaries & plugin directory (/opt) ----
static const char* const kSupervisor = "/opt/carplay/carplay-supervisor";
static const char* const kService = "/opt/carplay/carplayd";
static const char* const kPluginDir = "/opt/hmi/data/ro/Plugins/EntryCarPlay";
static const char* const kPluginLibrary = "/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay";
static const char* const kPluginSharedLib = "/opt/hmi/data/ro/Plugins/EntryCarPlay/libEntryCarPlay.so";
static const char* const kPluginManifest = "/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.manifest";
static const char* const kPluginXml = "/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.xml";

// ---- Persistent data directory (/var/local/data/CarPlay, survives reboot, mounted noexec) ----
static const char* const kDataDir = "/var/local/data/CarPlay";
static const char* const kIdentityFile = "/var/local/data/CarPlay/accessory_ltpk.key";
static const char* const kPairingsFile = "/var/local/data/CarPlay/controller_pairings.tsv";
static const char* const kAutostart = "/var/local/data/CarPlay/autostart";
static const char* const kEntryDirect = "/var/local/data/CarPlay/entry-direct";
static const char* const kMaintenance = "/var/local/data/CarPlay/maintenance";
static const char* const kKeepLogs = "/var/local/data/CarPlay/keep_logs";
// Menu "Wireless dongle" and "Car speakers": on while the file exists.
static const char* const kDongleFlagName = "wireless_dongle";
static const char* const kSpeakersFlagName = "car_speakers";
// The car did not give us its speakers, or the driver unticked them with a wireless dongle. Ticking
// either setting again deletes it.
static const char* const kSpeakersRefusedName = "car_speakers.refused";
// By hand only: leaves the wheel's voice key to iDrive, should iDrive ever freeze at it. Another project
// saw that on software 201811150004; here it worked on 201804191120 (#32).
static const char* const kVoiceKeyOffName = "voice_key_off";
static const char* const kKombiOffName = "kombi-off";
static const char* const kKombiOff = "/var/local/data/CarPlay/kombi-off";
// Menu "Cluster map (experimental)": on while the file exists. The second one counts the times everything ended while the
// map had just come up (cluster_map_view.hpp).
static const char* const kClusterMapName = "cluster_map";
static const char* const kClusterMap = "/var/local/data/CarPlay/cluster_map";
static const char* const kClusterMapUpName = "cluster_map_up";
static const char* const kClusterMapUp = "/var/local/data/CarPlay/cluster_map_up";
// Left by carplayd once it has found the cluster on Ethernet: only then does the menu offer the map.
static const char* const kEthernetClusterName = "ethernet_cluster";
static const char* const kEthernetCluster = "/var/local/data/CarPlay/ethernet_cluster";
static const char* const kHomeBarEnable = "/var/local/data/CarPlay/enable-home-bar";
static const char* const kUsb = "/var/local/data/CarPlay/usb";
static const char* const kVehicle = "/var/local/data/CarPlay/vehicle";
static const char* const kAppLog = "/var/local/data/CarPlay/app.log";
static const char* const kAppLogOld = "/var/local/data/CarPlay/app.old.log";
static const char* const kServiceLogKept = "/var/local/data/CarPlay/carplayd.log";
static const char* const kServiceLogKeptOld = "/var/local/data/CarPlay/carplayd.old.log";
static const char* const kUpdatePending = "/var/local/data/CarPlay/update-pending";
static const char* const kUpdateReport = "/var/local/data/CarPlay/update-report.txt";
static const char* const kKombiMarker = "/var/local/data/CarPlay/kombi-up";
static const char* const kAppDisable = "/var/local/data/CarPlay/app.disable";
static const char* const kKillSwitch = "/var/local/data/CarPlay/killswitch";
static const char* const kConfigFile = "/var/local/data/CarPlay/carplay.conf";
static const char* const kAppGuard = "/var/local/data/CarPlay/app-guard";
static const char* const kBootGuard = "/var/local/data/CarPlay/bootguard";

// ---- Runtime files in /tmp (tmpfs, cleared across reboot) ----
static const char* const kServiceDir = "/tmp/entry-carplay-service";
static const char* const kServiceStop = "/tmp/entry-carplay-service/STOP";
static const char* const kServiceLog = "/tmp/entry-carplay-service.log";
static const char* const kServiceLogOld = "/tmp/entry-carplay-service.old.log";
static const char* const kCrashGuardFile = "/tmp/entry-carplay-crash-guard";
static const char* const kCrashDisabledFile = "/tmp/entry-carplay-disabled-until-reboot";
static const char* const kStateFile = "/tmp/entry-carplayd-state";
// carplayd turned a menu setting off by itself and wants to be started again.
static const char* const kSettingsRestartFile = "/tmp/entry-carplayd-settings-restart";
// When the car last chose CarPlay as its music source (monotonic ms), written by the audio helper.
static const char* const kCarSourceFile = "/tmp/entry-carplayd-car-source";
static const char* const kAppKeyFile = "/tmp/entry-carplayd-appkey";
static const char* const kHardKeyFile = "/tmp/entry-carplayd-hardkey";
// The wheel's telephone key went to the iPhone (iDrive gets it too).
static const char* const kTelKeyFile = "/tmp/entry-carplayd-telkey";
static const char* const kApRebuiltFile = "/tmp/entry-carplayd-ap-rebuilt";
static const char* const kDayNightFile = "/tmp/entry-carplayd-daynight";
static const char* const kWirelessLock = "/tmp/entry-carplayd-wireless.lock";
static const char* const kMediaRecallFile = "/tmp/entry-carplayd-media-recall";
static const char* const kDdpNeedsRebootFile = "/tmp/entry-carplayd-ddp-needs-reboot";
static const char* const kControllerFile = "/tmp/entry-carplayd-controller";
static const char* const kBrandFile = "/tmp/entry-carplayd-brand";
static const char* const kDriverSideFile = "/tmp/entry-carplayd-driver-side";
static const char* const kSeriesFile = "/tmp/entry-carplayd-series";
static const char* const kNavigationFile = "/tmp/entry-carplayd-navigation";

// ---- Runtime file in /run (root-only tmpfs, cleared across reboot) ----
// USB configuration hold flag tested by the installed udev override rule
// (scripts/deploy/99-ipod_entrycarplay-usbcfg.rules; see usb_config_hold.hpp).
static const char* const kUsbCfgHoldFile = "/run/entry-carplayd-usbcfg-hold";

// ---- Abstract Unix domain datagram socket name (\0entry-carplayd-control) ----
static const char* const kControlName = "entry-carplayd-control";

// ---- Read-only peer projection state (coexistence with EntryNav2-Android-Auto) ----
// Never written or removed by EntryNav2-CarPlay; checked read-only so CarPlay yields
// the display/input cleanly while Android Auto is actively shown on screen.
static const char* const kPeerAaStateFile = "/tmp/entry-aad-state";

}  // namespace contract
}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_SERVICE_CONTRACT_HPP
