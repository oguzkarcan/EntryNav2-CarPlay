#ifndef CARPLAY_PLATFORM_CARPLAY_DAEMON_HPP
#define CARPLAY_PLATFORM_CARPLAY_DAEMON_HPP

// BMW HU_ENTRYNAV2 CarPlay daemon orchestrator (`carplayd`).
//
// Integrates:
//   * Reactor + SessionServer + MediaEngine (AirPlay control :7000, event, timing, screen, audio, mic, iAP2)
//   * Persistent accessory identity (`identity.bin`) & controller pairings (`controllers.bin`)
//   * Dynamic display resolution discovery via EvoIlm::screenSize() -> info::bmwEntryNav2ForDisplay()
//   * EvoVideo (`libxsvideo.so.4` + OMAP dma-buf + LayerManager)
//   * EvoAudioSink + EvoMic (`libasound.so.2`: `entertainment`, `carplay_alt`, `tel_out1`, `mic1`)
//   * EvoKnob (`libvmostclient.so.1`) + EvoTouch (UDP 30567) + EvoInputBridge (-> EventChannel HID/Siri)
//   * EvoControl abstract Unix datagram socket (`\0entry-carplayd-control`) & atomic state file
//   * PeekTiming (volume dim/peek, driving mode peek, iDrive popup step-aside) & MediaDoublePress recall

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/airplay_info.hpp"
#include "carplay/airplay_session.hpp"
#include "carplay/iap2_route_guidance.hpp"
#include "carplay/pairing.hpp"
#include "carplay/platform/audio_route.hpp"
#include "carplay/platform/audio_source_helper.hpp"
#include "carplay/platform/bt_music_release.hpp"
#include "carplay/platform/carplay_connectivity.hpp"
#include "carplay/platform/ddp_handoff.hpp"
#include "carplay/platform/evo_audio.hpp"
#include "carplay/platform/evo_control.hpp"
#include "carplay/platform/evo_ilm.hpp"
#include "carplay/platform/evo_input_bridge.hpp"
#include "carplay/platform/evo_knob.hpp"
#include "carplay/platform/evo_mic.hpp"
#include "carplay/platform/evo_pill.hpp"
#include "carplay/platform/evo_splash.hpp"
#include "carplay/platform/evo_touch.hpp"
#include "carplay/platform/evo_video.hpp"
#include "carplay/platform/kombi_most.hpp"
#include "carplay/platform/kombi_nav.hpp"
#include "carplay/platform/media_engine.hpp"
#include "carplay/platform/mfi_i2c.hpp"
#include "carplay/platform/now_playing_log.hpp"
#include "carplay/platform/oem_icon.hpp"
#include "carplay/platform/os_random.hpp"
#include "carplay/platform/pairing_storage.hpp"
#include "carplay/platform/peek_timing.hpp"
#include "carplay/platform/reactor.hpp"
#include "carplay/platform/reverse_gear.hpp"
#include "carplay/platform/service_contract.hpp"
#include "carplay/platform/session_server.hpp"
#include "carplay/platform/thread.hpp"
#include "carplay/platform/vehicle_coding.hpp"
#include "carplay/platform/volume_state.hpp"
#include "carplay/platform/wired_firewall.hpp"

namespace carplay {
namespace platform {

struct CarPlayDaemonConfig {
    uint16_t control_port;
    bool bind_loopback_only;

    std::string data_dir;
    std::string control_name;
    std::string state_file;
    std::string app_key_file;
    std::string day_night_file;
    std::string media_recall_file;
    std::string ddp_needs_reboot_file;
    std::string stop_file;
    /// Read-only peer projection state file (default `/tmp/entry-aad-state` for EntryNav2-AA
    /// coexistence). When a live peer holds overlay=1 on screen, CarPlay yields cleanly.
    std::string peer_state_file;
    /// Optional iDrive vehicle coding files written by libEntryCarPlay.so on HmiMain3D startup.
    std::string controller_coding_file;
    std::string brand_coding_file;
    std::string driver_side_coding_file;
    std::string series_coding_file;
    /// Optional explicit overrides from carplay.conf (take precedence over auto-detected coding).
    bool has_right_hand_drive;
    bool right_hand_drive;
    std::string vehicle_model;
    /// Wireless back-to-back video frame pacing (ms; 0 = disabled, default 25 ms).
    uint32_t wireless_frame_pacing_ms;
    /// F-series 6WA MOST HUD_Terminal navigation arrow config.
    KombiMostConfig kombi_config;
    /// The same arrows on a cluster that is on Ethernet. The switch and the files come from kombi_config.
    KombiEthernetConfig kombi_ethernet_config;
    /// Optional flag set by a signal handler; polled on every tick (NULL = unused).
    const volatile sig_atomic_t* stop_flag;

    bool enable_video;
    bool enable_audio;
    bool enable_input;
    bool enable_control;
    /// alpha.12 (conf `volume_pill`, default 1): Wayland/IVI volume pill overlay on
    /// surface 0x7ec00002 above CarPlay video. Falls back to PeekTiming dim when unavailable.
    bool enable_volume_pill;
    /// alpha.12: OEM ("Return to Car") icon advertised in AirPlay `/info`.
    bool oem_icon_visible;
    std::string oem_icon_path;
    std::string oem_label;
    /// Safe defaults: both wireless and wired transports are disabled by default so `carplayd`
    /// never borrows ALPS SPP slot 5, toggles car-native Wi-Fi AP, or touches Apple USB devices
    /// alongside BMW MediaPlayer/CARPLAY unless explicitly enabled (or passed --wireless / --wired).
    bool enable_wireless;
    bool enable_wired;

    bool query_display_from_ilm;
    uint32_t fallback_width;
    uint32_t fallback_height;
    int32_t display_width_mm;   // 0 = auto from display profile
    int32_t display_height_mm;  // 0 = auto from display profile
    bool touch_enabled;
    bool controller_touch;  // the iDrive controller's touch surface moves lists and maps (#54)
    /// When true (default on vehicle), pressing physical MENU / OPTION while CarPlay is on
    /// screen steps the CarPlay surface aside and returns focus to iDrive (while BACK, MEDIA, NAV,
    /// MAP, COM stay in CarPlay and write `kAppKeyFile`).
    bool menu_exits_to_idrive;

    /// Test hook: start EvoTouch on a localhost UDP socket instead of AF_PACKET.
    bool use_test_touch_udp;
    uint16_t test_touch_udp_port;

    int64_t tick_interval_ms;
    /// RAM log (used when "keep logs" is off) bounded by the 5 s log check when stderr is that file;
    /// its one `.old` generation sits next to it. Empty = do not check.
    std::string ram_log_path;
    /// Cap for carplayd.log and the RAM log (kept_log.hpp).
    int64_t log_max_bytes;
    /// How often the longest reactor callback is considered for an INFO line (only if over 20 ms).
    int64_t stall_report_interval_ms;
    /// Without the plugin: how long CarPlay stays aside after the car left reverse (reverse_gear.hpp).
    int64_t camera_hold_ms;
    int64_t request_ui_settle_ms;      // "requestUI" is ignored until the screen stream is open this long

    StorageOptions storage_options;
    EvoVideoConfig video_config;
    EvoAudioConfig audio_config;
    /// Visit 10 (conf `audio_output=bluetooth`): offer no CarPlay audio so the iPhone keeps its
    /// audio on the car's Bluetooth link, like Android Auto on this unit.
    bool audio_over_bluetooth;
    /// alpha.9 (conf `vmost_audio_route`, default 1): with audio_output=carplay, ask BMW's vMOST
    /// ConnectionMaster for the OEM CarPlay routes 0x315 (main -> "entertainment") / 0x31A
    /// (alt -> "carplay_alt") before opening those PCMs, and give them back on teardown.
    bool vmost_audio_route;
    /// Menu "Car speakers": be the audio source 24.70 ourselves (audio_source_helper.hpp) and play
    /// calls and Siri on the media route too. Needs audio_over_bluetooth = false.
    bool own_audio_source;
    /// Menu "Wireless dongle": offer calls at call rates only (8, 16, 24 and 32 kHz). From the full
    /// list a dongle took 8 kHz for every call, from this one 32 kHz (car logs of 2026-12-26, #72).
    bool dongle_calls;
    /// Issue #47 (conf `release_bt_music`, default 0): with own_audio_source, drop every Bluetooth
    /// link of the car once per session when the iPhone asks for it (bt_music_release.hpp). Off
    /// since #51 is handled where it happens (sem_guard.hpp, evo_audio.hpp route_settle_ms).
    bool release_bt_music;
    std::string settings_restart_file;
    EvoMicConfig mic_config;
    EvoKnobConfig knob_config;
    /// Keeps the touchscreen from iDrive while CarPlay has the screen (makeTouchFirewallConfig); off unless enabled.
    WiredFirewallConfig touch_firewall_config;
    SessionServerConfig server_config;
    MediaEngineConfig media_config;
    CarPlayConnectivityConfig connectivity_config;
    MfiI2cConfig mfi_i2c_config;
    DdpHandoffConfig ddp_handoff_config;

    CarPlayDaemonConfig()
        : control_port(7000U),
          bind_loopback_only(false),
          data_dir(contract::kDataDir),
          control_name(contract::kControlName),
          state_file(contract::kStateFile),
          app_key_file(contract::kAppKeyFile),
          day_night_file(contract::kDayNightFile),
          media_recall_file(contract::kMediaRecallFile),
          ddp_needs_reboot_file(contract::kDdpNeedsRebootFile),
          stop_file(contract::kServiceStop),
          peer_state_file(contract::kPeerAaStateFile),
          controller_coding_file(contract::kControllerFile),
          brand_coding_file(contract::kBrandFile),
          driver_side_coding_file(contract::kDriverSideFile),
          series_coding_file(contract::kSeriesFile),
          has_right_hand_drive(false),
          right_hand_drive(false),
          vehicle_model(),
          wireless_frame_pacing_ms(WirelessFramePacer::kDefaultIntervalMs),
          kombi_config(),
          kombi_ethernet_config(),
          stop_flag(NULL),
          enable_video(true),
          enable_audio(true),
          enable_input(true),
          enable_control(true),
          enable_volume_pill(true),
          oem_icon_visible(true),
          oem_icon_path(),
          oem_label(),
          enable_wireless(false),
          enable_wired(false),
          query_display_from_ilm(true),
          fallback_width(800U),
          fallback_height(480U),
          display_width_mm(0),
          display_height_mm(0),
          touch_enabled(true),
          controller_touch(true),
          menu_exits_to_idrive(true),
          use_test_touch_udp(false),
          test_touch_udp_port(0U),
          tick_interval_ms(100),
          ram_log_path(contract::kServiceLog),
          log_max_bytes(512 * 1024),
          stall_report_interval_ms(60000),
          camera_hold_ms(ReverseGear::kCameraHoldMs),
          request_ui_settle_ms(3000),
          storage_options(),
          video_config(),
          audio_config(),
          audio_over_bluetooth(false),
          vmost_audio_route(true),
          own_audio_source(false),
          dongle_calls(false),
          release_bt_music(false),
          settings_restart_file(contract::kSettingsRestartFile),
          mic_config(),
          knob_config(),
          touch_firewall_config(),
          server_config(),
          media_config(),
          connectivity_config(),
          mfi_i2c_config(),
          ddp_handoff_config() {}
};

/// Bring the phone's Bluetooth music back by itself (bt_music_return.hpp): always, except with the car's
/// own speakers (menu "Car speakers"), where that is the wrong source. Only wireless CarPlay uses it.
bool btMusicReturnWanted(const CarPlayDaemonConfig& config);

/// The iPhone's "modesChanged": true while it has an answered call. F20 log of 2026-12-22: it owns
/// the phone call (2) from the first ring, and speech (1) with speechMode 1 only once answered.
bool callAnswered(const bplist::Value& modes);

class CarPlayDaemon : public session::SessionListener,
                      public MediaSink,
                      public EvoInputListener,
                      public TimerHandler,
                      public DdpHandoff::Callback,
                      public I2cMfiAuthProvider::ProbeCallback,
                      public CarPlayConnectivityListener {
public:
    explicit CarPlayDaemon(const CarPlayDaemonConfig& config = CarPlayDaemonConfig());
    virtual ~CarPlayDaemon();

    /// Initializes Reactor, persistent identity/pairings, display resolution, and subcomponents,
    /// and starts listening on the control port and control channel.
    bool start();
    /// Stops all workers, closes active sessions, and removes the runtime state file.
    void stop();

    /// Runs the Reactor loop until `requestStop()`, the `"quit"` control command, `stop_file`
    /// or `stop_flag`.
    int run();
    /// Thread-safe stop request. NOT async-signal-safe (Reactor::stop() takes a mutex):
    /// signal handlers must set `CarPlayDaemonConfig::stop_flag` instead.
    void requestStop();

    bool isStarted() const { return started_; }
    uint16_t controlPort() const;
    uint32_t displayWidth() const { return display_width_; }
    uint32_t displayHeight() const { return display_height_; }
    const info::AirPlayConfig& airplayConfig() const { return airplay_config_; }
    const pairing::Identity& accessoryIdentity() const { return identity_; }

    // Visibility & focus state inspection
    bool hasActiveSession() const;
    bool isFocusOwned() const { return focus_; }
    bool isAskingToShow() const { return asking_; }
    bool isReverseGear() const { return reverse_gear_; }
    bool isPdcActive() const { return pdc_active_; }
    bool isInCall() const { return in_call_; }
    bool isNightMode() const { return night_mode_; }
    bool isPictureShown() const { return picture_shown_; }
    float pictureOpacity() const { return picture_opacity_; }

    /// Whether a "requestUI" from the phone is a driver leaving CarPlay. Dongles send one by
    /// themselves right after the first picture (issue #12), so it counts only once the screen
    /// stream has been open for `settle_ms`, or right after a touch or controller press went to
    /// the phone. `stream_started_ms` 0 = no stream, `last_press_ms` 0 = never.
    static bool requestUiCounts(int64_t now_ms,
                                int64_t stream_started_ms,
                                int64_t last_press_ms,
                                int64_t settle_ms) {
        return (last_press_ms > 0 && now_ms - last_press_ms <= kRequestUiPressMs) ||
               (stream_started_ms > 0 && now_ms - stream_started_ms >= settle_ms);
    }
    static const int64_t kRequestUiPressMs = 1500;

    /// Evaluates one visibility/peek/ownership/state-file turn immediately on the Reactor thread.
    void stepVisibility();
    // Visit 9: <data_dir>/last_run.txt survives a head-unit reset, so an unexpected reboot can be
    // timed against carplayd's last state (rewritten every 30 s and on each state change).
    // `durable` false (periodic 30 s update): same atomic rename, no fsync on the reactor thread.
    void writeBreadcrumb(const char* note, bool durable = true);
    void reportReactorStall(int64_t now_ms);
    // Visit 10: DDPServer lend-back policy (see DdpHandoffConfig::lend_back).
    void stepAudioSource();
    void stepDdp(int64_t now_ms);
    void beginDdpRestart(const char* reason, int64_t now_ms);
    virtual void onDdpRestartFinished(bool ok,
                                      size_t ddp_pids,
                                      bool ddp_holds_i2c,
                                      const std::string& detail);

    /// Injects a control command directly on the Reactor thread (or via submitControlCommand).
    void handleControlCommand(const ControlCommand& cmd);
    void submitControlCommand(const ControlCommand& cmd);

    // Component accessors (for pre-start test API injection and post-run assertions)
    Reactor& reactor() { return reactor_; }
    EvoVideo& video() { return video_; }
    EvoAudioSink& audioSink() { return audio_sink_; }
    EvoMic& mic() { return mic_; }
    EvoKnob& knob() { return knob_; }
    EvoTouch& touch() { return touch_; }
    EvoPill& pill() { return pill_; }
    const VolumeState& volumeState() const { return volume_state_; }
    EvoControl& control() { return control_; }
    EvoInputBridge* inputBridge() { return input_bridge_; }
    SessionServer* server() { return server_; }
    MediaEngine* mediaEngine() { return media_engine_; }
    FilePairingStore* pairingStore() { return pairing_store_; }
    CarPlayConnectivity& connectivity() { return connectivity_; }
    const CarPlayConnectivity& connectivity() const { return connectivity_; }
    I2cMfiAuthProvider* mfiAuth() { return mfi_auth_; }
    const I2cMfiAuthProvider* mfiAuth() const { return mfi_auth_; }

    /// Test hook: inject a non-owning fake I2cBackend before start() when mfi_i2c_config.enabled is true.
    void setMfiI2cBackendForTest(I2cBackend* backend) { mfi_backend_override_ = backend; }
    /// Test hook: inject a non-owning fake DdpHandoffOps before start().
    void setDdpHandoffOpsForTest(DdpHandoffOps* ops) { ddp_ops_override_ = ops; }
    /// Test hook: inject a non-owning vMOST route runner before start() (instead of the
    /// `carplayd --audio-route` helper subprocess).
    void setAudioRouteRunnerForTest(AudioRouteRunner* runner) { audio_route_runner_override_ = runner; }
    /// Test hook: a fake D-Bus table for the car's Bluetooth stack.
    void setBtMusicDbusForTest(const DbusApi* api) { bt_music_.setApiForTest(api); }
    /// alpha.9: the vMOST route manager (NULL unless audio_output=carplay + vmost_audio_route).
    AudioRouteManager* audioRoutes() { return audio_routes_; }
    bool hasStartupFailure() const { return startup_failure_; }
    bool ddpNeedsReboot() const { return ddp_needs_reboot_; }
    /// Visit 10: DDPServer currently stopped by us / number of stop windows / total stopped ms.
    bool ddpStopped() const { return ddp_down_; }
    unsigned ddpStopWindows() const { return ddp_windows_; }
    int64_t ddpStoppedTotalMs() const;

    // ---- TimerHandler (Reactor thread) ----
    virtual void onTimer(uint32_t timer_id);

    // ---- DdpHandoff::Callback (Reactor thread) ----
    virtual void onDdpHandoffFinished(bool ok, bool did_stop_ddp, const std::string& detail);

    // ---- I2cMfiAuthProvider::ProbeCallback (Reactor thread) ----
    virtual void onProbeComplete(bool ok, const MfiChipInfo& info);

    // ---- session::SessionListener (Reactor thread) ----
    virtual void onSessionActive(session::Session& session);
    virtual void onSessionEnded(session::Session& session);
    virtual void onDebugLog(const std::string& message);
    virtual void onDeviceInfo(session::Session& session, const session::DeviceInfo& info);
    virtual void onHostUiRequested(session::Session& session);
    virtual void onCommand(session::Session& session,
                           const std::string& type,
                           const bplist::Value& params);

    // ---- MediaSink (Reactor thread, delegated from EvoAudioMediaSink) ----
    virtual void onScreenStreamActive(int32_t type, bool active);
    virtual void onVideoConfig(int32_t type,
                               stream::VideoCodecType codec,
                               const uint8_t* annexb_data,
                               size_t annexb_len,
                               const uint8_t* raw_config,
                               size_t raw_len,
                               float width_px,
                               float height_px);
    virtual void onVideoFrame(int32_t type,
                              const uint8_t* annexb_data,
                              size_t len,
                              uint64_t sender_nanos,
                              int64_t arrival_mono_nanos);
    virtual void onIapMessage(const uint8_t* data, size_t len);

    // ---- EvoInputListener (Reactor thread) ----
    virtual void onUiKey(CcsKey key, bool pressed, const char* name);
    virtual void onTelephoneKey();
    virtual void onVolumeStep(unsigned steps, uint8_t direction);
    virtual void onVolumeLevel(const VolumeLevel& level);
    virtual void onAudioButton();

    // ---- CarPlayConnectivityListener (Reactor thread) ----
    virtual void onConnectivityStateChanged(ConnectivityState old_state,
                                            ConnectivityState new_state,
                                            ActiveTransportMode mode);
    virtual void onConnectivityError(const std::string& reason);
    virtual void onWiredTrustPromptChanged(bool required);
    virtual void onIap2Frame(const iap2::Frame& frame);

private:
    CarPlayDaemon(const CarPlayDaemon&) = delete;
    CarPlayDaemon& operator=(const CarPlayDaemon&) = delete;

    static void controlThunk(const ControlCommand& cmd, void* user);
    static void onPostedCommands(void* ctx);
    static void gearThunk(bool reverse, void* user);
    static void appKeyThunk(CcsKey key, bool keep_carplay, const char* name, void* user);

    void drainControlQueue();
    bool stepReverseGear(int64_t now_ms);
    void showCarPlay();
    void stepMediaRecall();
    void applyDayNight(int val);
    void activateSessionFocus();
    bool ensureVideoStarted();
    bool peerProjectionOnScreen(int64_t now_ms);
    bool startMfiAndConnectivity();
    void recordDdpNeedsReboot(const char* reason);

    CarPlayDaemonConfig config_;
    Reactor reactor_;
    OsRandomSource rng_;
    pairing::Identity identity_;
    FilePairingStore* pairing_store_;

    uint32_t display_width_;
    uint32_t display_height_;
    info::AirPlayConfig airplay_config_;

    EvoVideo video_;
    EvoVideoSink video_sink_;
    EvoAudioSink audio_sink_;
    EvoMic mic_;
    EvoAudioMediaSink media_sink_;

    MediaEngine* media_engine_;
    I2cBackend* mfi_backend_override_;
    DdpHandoffOps* ddp_ops_override_;
    AudioRouteRunner* audio_route_runner_override_;
    AudioRouteManager* audio_routes_;
    SourceAudioRouteRunner* audio_source_;
    bool speakers_worked_;
    bool speakers_off_;
    DdpHandoff* ddp_handoff_;
    I2cMfiAuthProvider* mfi_auth_;
    SessionServer* server_;
    CarPlayConnectivity connectivity_;
    BtMusicRelease bt_music_;
    bool bt_music_asked_;  // in this session

    EvoKnob knob_;
    EvoTouch touch_;
    WiredFirewall* touch_firewall_;  // NULL: iDrive's touch is left alone
    EvoInputBridge* input_bridge_;
    void logGuidanceFrame(const iap2::Frame& frame, bool changed);
    NowPlayingLog now_playing_log_;  // issue #49: what the iPhone says is playing
    iap2::RouteGuidanceTracker route_guidance_;
    KombiMostHud kombi_hud_;
    KombiEthernetHud kombi_eth_;  // after kombi_hud_: its worker tells kombi_hud_ about the cluster
    bool kombi_attached_;
    int64_t guidance_log_window_ms_;
    unsigned guidance_log_lines_;
    unsigned guidance_log_skipped_;
    void stepGuidanceAsk(int64_t now_ms);
    bool guidance_seen_;              // the phone sent route guidance in this session
    unsigned guidance_asks_;          // subscriptions repeated in this session
    int64_t guidance_next_ask_ms_;
    void stepGuidanceWatch(int64_t now_ms);
    iap2::GuidanceWatchdog guidance_watch_;
    int64_t last_log_trim_ms_;
    int64_t last_stall_report_ms_;

    EvoControl control_;
    PeekTiming peek_;
    VolumeState volume_state_;
    EvoPill pill_;
    EvoSplash splash_;
    bool splash_shown_once_;
    MediaDoublePress media_press_;
    bool plugin_spoke_;        // the iDrive plugin sent something only it sends
    bool recall_pending_;      // a double MEDIA press was written for the plugin ...
    uint32_t recall_since_ms_;  // ... at this time

    Mutex cmd_mu_;
    std::vector<ControlCommand> cmd_queue_;
    bool cmd_post_pending_;

    uint32_t tick_timer_;
    bool started_;
    bool stopping_;
    bool startup_failure_;
    bool ddp_was_stopped_;
    bool ddp_needs_reboot_;
    bool video_running_;
    int64_t video_stopped_at_ms_;  ///< the phone closed the screen stream; 0 = open
    bool session_focus_initialized_;
    bool focus_;
    bool await_show_;
    bool asking_;
    ReverseGear gear_sources_;
    bool reverse_gear_;  // gear_sources_.aside() as of the last stepReverseGear()
    bool pdc_active_;
    bool in_call_;
    bool night_mode_;
    bool picture_shown_;
    bool peer_on_screen_;
    int64_t peer_check_ms_;
    int64_t stream_started_ms_;
    std::string last_modes_text_;  ///< the last modesChanged logged in this session
    int64_t last_keyframe_req_ms_;
    bool ddp_down_;
    bool ddp_reacquiring_;
    bool ddp_restarted_;
    bool ddp_holds_i2c_;
    bool ddp_ceiling_fired_;
    bool mfi_probe_done_;
    unsigned ddp_windows_;
    unsigned ddp_restart_failures_;
    int64_t ddp_down_since_ms_;
    int64_t ddp_down_total_ms_;
    int64_t ddp_next_restart_ms_;
    int64_t session_active_since_ms_;
    int breadcrumb_state_;
    int64_t breadcrumb_ms_;
    uint64_t breadcrumb_writes_;
    float picture_opacity_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_CARPLAY_DAEMON_HPP
