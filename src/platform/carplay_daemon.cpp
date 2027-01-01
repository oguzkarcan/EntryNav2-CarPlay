#include "carplay/platform/carplay_daemon.hpp"

#include <stdio.h>
#include <string.h>
#include <time.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#include <direct.h>
#include <process.h>
#endif

#include "carplay/platform/cluster_map_screen.hpp"
#include "carplay/platform/cluster_map_view.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/kept_log.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"

namespace carplay {
namespace platform {

namespace {

/// How long the phone may take to open its screen stream again before CarPlay counts as gone.
const int64_t kStreamRestartMs = 4000;

/// The gear as the car reports it, in the command queue: 1 is reverse.
const char kCarGearVerb[] = "cargear";

bool isHexDigit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/// Length of the MAC address starting at `at` (6 hex pairs, joined by ':' or '-' or nothing), or 0.
size_t macLengthAt(const std::string& s, size_t at) {
    if (at > 0U && isHexDigit(s[at - 1U])) {
        return 0U;
    }
    const char sep = (at + 2U < s.size() && (s[at + 2U] == ':' || s[at + 2U] == '-')) ? s[at + 2U] : '\0';
    size_t p = at;
    for (int pair = 0; pair < 6; ++pair) {
        if (pair > 0 && sep != '\0') {
            if (p >= s.size() || s[p] != sep) {
                return 0U;
            }
            ++p;
        }
        if (p + 1U >= s.size() || !isHexDigit(s[p]) || !isHexDigit(s[p + 1U])) {
            return 0U;
        }
        p += 2U;
    }
    return (p < s.size() && isHexDigit(s[p])) ? 0U : p - at;
}

/// Users post these logs in public issues: no MAC address stays readable.
std::string maskMacs(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        const size_t n = macLengthAt(s, i);
        if (n > 0U) {
            out += "<mac>";
            i += n;
        } else {
            out += s[i++];
        }
    }
    return out;
}

/// Compact text of a command's params for the log: raw bytes only as their length.
void appendValue(const bplist::Value& v, int depth, std::string& out) {
    static const size_t kMaxText = 2048U;
    if (out.size() > kMaxText || depth > 6) {
        out += "...";
        return;
    }
    char buf[48];
    if (v.isDict()) {
        const bplist::Value::Dict& d = v.asDict();
        out += '{';
        for (size_t i = 0; i < d.size() && out.size() <= kMaxText; ++i) {
            out += (i > 0U) ? ", " : "";
            out += d[i].first;
            out += '=';
            appendValue(d[i].second, depth + 1, out);
        }
        out += '}';
    } else if (v.isArray()) {
        const bplist::Value::Array& a = v.asArray();
        out += '[';
        for (size_t i = 0; i < a.size() && out.size() <= kMaxText; ++i) {
            out += (i > 0U) ? ", " : "";
            appendValue(a[i], depth + 1, out);
        }
        out += ']';
    } else if (v.isString()) {
        out += v.asString();
    } else if (v.isBool()) {
        out += v.asBool() ? "true" : "false";
    } else if (v.isInt()) {
        snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v.asInt()));
        out += buf;
    } else if (v.isReal()) {
        snprintf(buf, sizeof(buf), "%g", v.asReal());
        out += buf;
    } else if (v.isData()) {
        snprintf(buf, sizeof(buf), "<%u bytes>", static_cast<unsigned>(v.asData().size()));
        out += buf;
    } else {
        out += '?';
    }
}

std::string commandText(const bplist::Value& params) {
    static const size_t kMaxLogged = 440U;  // of kLogMaxMessage
    std::string raw;
    appendValue(params, 0, raw);
    std::string out = maskMacs(raw);
    for (size_t i = 0; i < out.size(); ++i) {
        if (static_cast<unsigned char>(out[i]) < 0x20U || out[i] == 0x7f) {
            out[i] = '?';
        }
    }
    if (out.size() > kMaxLogged) {
        out.resize(kMaxLogged);
        out += "...";
    }
    return out;
}

int daemonPid() {
#ifndef _WIN32
    return static_cast<int>(getpid());
#else
    return static_cast<int>(_getpid());
#endif
}

bool ensureDirExists(const std::string& path) {
    if (path.empty()) {
        return false;
    }
#ifndef _WIN32
    struct stat st;
    if (stat(path.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    return mkdir(path.c_str(), 0700) == 0;
#else
    return _mkdir(path.c_str()) == 0;
#endif
}

bool readSmallTextFile(const std::string& path, std::string& out, size_t max_bytes) {
    std::vector<uint8_t> bytes;
    if (readFileBounded(path, max_bytes, bytes) != kFileReadOk || bytes.empty()) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(&bytes[0]), bytes.size());
    return true;
}

/// One setting for both kinds of cluster: the same switch and the same files.
KombiEthernetConfig ethernetKombiConfig(KombiEthernetConfig cfg, const KombiMostConfig& most) {
    cfg.enabled = most.enabled;
    cfg.off_file = most.off_file;
    cfg.marker_file = most.marker_file;
    cfg.navigation_file = most.navigation_file;
    return cfg;
}

}  // namespace

CarPlayDaemon::CarPlayDaemon(const CarPlayDaemonConfig& config)
    : config_(config),
      reactor_(),
      rng_(),
      identity_(),
      pairing_store_(NULL),
      display_width_(config.fallback_width),
      display_height_(config.fallback_height),
      airplay_config_(info::bmwEntryNav2_800x480(config.touch_enabled)),
      video_(),
      video_sink_(video_, 110, false),
      audio_sink_(config.audio_config),
      mic_(config.mic_config),
      media_sink_(audio_sink_, mic_, this),
      media_engine_(NULL),
      mfi_backend_override_(NULL),
      ddp_ops_override_(NULL),
      audio_route_runner_override_(NULL),
      audio_routes_(NULL),
      audio_source_(NULL),
      speakers_worked_(false),
      speakers_off_(false),
      ddp_handoff_(NULL),
      mfi_auth_(NULL),
      server_(NULL),
      connectivity_(reactor_, rng_),
      bt_music_(),
      bt_music_asked_(false),
      knob_(),
      touch_(),
      input_bridge_(NULL),
      route_guidance_(),
      cluster_decoder_(),
      kombi_hud_(config.kombi_config),
      kombi_eth_(ethernetKombiConfig(config.kombi_ethernet_config, config.kombi_config)),
      kombi_attached_(false),
      guidance_log_window_ms_(-1),
      guidance_log_lines_(0U),
      guidance_log_skipped_(0U),
      guidance_seen_(false),
      guidance_asks_(0U),
      guidance_next_ask_ms_(-1),
      guidance_watch_(),
      last_log_trim_ms_(0),
      last_stall_report_ms_(-1),
      control_(),
      peek_(),
      volume_state_(),
      pill_(),
      splash_(),
      splash_shown_once_(false),
      media_press_(),
      plugin_spoke_(false),
      recall_pending_(false),
      recall_since_ms_(0U),
      cmd_mu_(),
      cmd_queue_(),
      cmd_post_pending_(false),
      tick_timer_(Reactor::kNoTimer),
      started_(false),
      stopping_(false),
      startup_failure_(false),
      ddp_was_stopped_(false),
      ddp_needs_reboot_(false),
      video_running_(false),
      video_stopped_at_ms_(0),
      session_focus_initialized_(false),
      focus_(true),
      await_show_(false),
      asking_(false),
      gear_sources_(config.camera_hold_ms),
      reverse_gear_(false),
      pdc_active_(false),
      in_call_(false),
      night_mode_(false),
      picture_shown_(false),
      peer_on_screen_(false),
      peer_check_ms_(-10000),
      stream_started_ms_(0),
      last_modes_text_(),
      last_keyframe_req_ms_(0),
      ddp_down_(false),
      ddp_reacquiring_(false),
      ddp_restarted_(false),
      ddp_holds_i2c_(false),
      ddp_ceiling_fired_(false),
      mfi_probe_done_(false),
      ddp_windows_(0U),
      ddp_restart_failures_(0U),
      ddp_down_since_ms_(0),
      ddp_down_total_ms_(0),
      ddp_next_restart_ms_(0),
      session_active_since_ms_(-1),
      breadcrumb_state_(-1),
      breadcrumb_ms_(0),
      breadcrumb_writes_(0U),
      picture_opacity_(1.0f) {}

CarPlayDaemon::~CarPlayDaemon() {
    stop();
}

bool CarPlayDaemon::start() {
    if (started_) {
        return true;
    }
    if (!EvoSplash::verifyIntegrity()) {
        CARPLAY_LOG_ERROR("daemon", "CarPlayDaemon: embedded splash integrity check failed");
        startup_failure_ = true;
        return false;
    }
    stopping_ = false;
    startup_failure_ = false;
    ddp_was_stopped_ = false;
    ddp_needs_reboot_ = false;
    session_focus_initialized_ = false;

    if (!reactor_.init()) {
        CARPLAY_LOG_ERROR("daemon", "CarPlayDaemon: Reactor::init() failed");
        return false;
    }

    ensureDirExists(config_.data_dir);
    ensurePrivateDirectory(config_.data_dir);

    const StorageStatus id_status =
        loadOrCreateIdentity(config_.data_dir, rng_, identity_, config_.storage_options);
    if (!storageUsable(id_status)) {
        CARPLAY_LOG_ERROR("daemon", "CarPlayDaemon: failed to load or create identity in %s (%s)",
                          config_.data_dir.c_str(), storageStatusName(id_status));
        return false;
    }

    pairing_store_ = new FilePairingStore(config_.storage_options);
    const StorageStatus pair_status = pairing_store_->open(config_.data_dir);
    if (!storageUsable(pair_status)) {
        CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: failed to open pairings in %s (%s)",
                         config_.data_dir.c_str(), storageStatusName(pair_status));
    }

    // Read optional vehicle coding exported by libEntryCarPlay.so on HmiMain3D startup
    // (controller layout, BMW/MINI brand, LHD/RHD driver side, BAUREIHE series; never VIN).
    if (!config_.knob_config.controller_coding.known && !config_.controller_coding_file.empty()) {
        std::string coding_text;
        if (readSmallTextFile(config_.controller_coding_file, coding_text, 256U)) {
            ControllerCoding parsed;
            if (parseControllerCoding(coding_text.c_str(), parsed)) {
                config_.knob_config.controller_coding = parsed;
                CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: vehicle controller coding %s",
                                 coding_text.c_str());
            }
        }
    }
    VehicleBrand brand = kVehicleBrandBmw;
    if (!config_.brand_coding_file.empty()) {
        std::string brand_text;
        if (readSmallTextFile(config_.brand_coding_file, brand_text, 64U)) {
            if (parseVehicleBrand(brand_text.c_str(), brand)) {
                CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: vehicle brand=%s",
                                 vehicleBrandName(brand));
            }
        }
    }
    bool coded_rhd = false;
    bool has_coded_rhd = false;
    if (!config_.driver_side_coding_file.empty()) {
        std::string side_text;
        if (readSmallTextFile(config_.driver_side_coding_file, side_text, 64U)) {
            if (parseDriverSide(side_text.c_str(), coded_rhd)) {
                has_coded_rhd = true;
            }
        }
    }
    std::string coded_series;
    if (!config_.series_coding_file.empty()) {
        std::string series_text;
        if (readSmallTextFile(config_.series_coding_file, series_text, 64U)) {
            parseVehicleSeries(series_text.c_str(), coded_series);
        }
    }

    // Discover display dimensions dynamically from LayerManager when enabled.
    uint32_t panel_w = config_.fallback_width;
    uint32_t panel_h = config_.fallback_height;
    if (config_.query_display_from_ilm) {
        EvoIlm ilm(config_.video_config.ilm_ctl_path,
                   config_.video_config.compositor_conf_path);
        uint32_t ilm_w = 0U;
        uint32_t ilm_h = 0U;
        if (ilm.screenSize(ilm_w, ilm_h) && ilm_w > 0U && ilm_h > 0U) {
            panel_w = ilm_w;
            panel_h = ilm_h;
            CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: LayerManager reported screen %ux%u",
                             panel_w, panel_h);
        }
    }
    const uint32_t bezel_margin = miniRoundBezelMarginPx(brand, panel_w);
    uint32_t w = (panel_w > 2U * bezel_margin) ? (panel_w - 2U * bezel_margin) : panel_w;
    uint32_t h = panel_h;
    if (bezel_margin > 0U) {
        CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: MINI round bezel margin=%u px -> canvas %ux%u on %ux%u",
                         bezel_margin, w, h, panel_w, panel_h);
    }
    if (!info::bmwEntryNav2ForDisplay(
            static_cast<int32_t>(w), static_cast<int32_t>(h),
            config_.touch_enabled, airplay_config_)) {
        w = 800U;
        h = 480U;
        panel_w = 800U;
        panel_h = 480U;
        info::bmwEntryNav2ForDisplay(800, 480, config_.touch_enabled, airplay_config_);
    }
    if (config_.display_width_mm > 0) {
        airplay_config_.main.has_width_physical_mm = true;
        airplay_config_.main.width_physical_mm =
            info::sanitizeReportedPhysicalMm(config_.display_width_mm);
    }
    if (config_.display_height_mm > 0) {
        airplay_config_.main.has_height_physical_mm = true;
        airplay_config_.main.height_physical_mm =
            info::sanitizeReportedPhysicalMm(config_.display_height_mm);
    }
    if (config_.has_right_hand_drive) {
        airplay_config_.right_hand_drive = config_.right_hand_drive;
    } else if (has_coded_rhd) {
        airplay_config_.right_hand_drive = coded_rhd;
    }
    if (!config_.vehicle_model.empty()) {
        airplay_config_.model = config_.vehicle_model;
        airplay_config_.device_name = config_.vehicle_model;
    } else if (!coded_series.empty()) {
        const std::string display_model = formatVehicleDisplayModel(brand, coded_series);
        if (!display_model.empty()) {
            airplay_config_.model = display_model;
            airplay_config_.device_name = display_model;
        }
    }
    if (!config_.oem_label.empty()) {
        airplay_config_.oem_label = config_.oem_label;
    } else if (brand == kVehicleBrandMini) {
        airplay_config_.oem_label = "MINI";
    }
    CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: vehicle model=\"%s\" rhd=%d oem_label=\"%s\"",
                     airplay_config_.model.c_str(),
                     airplay_config_.right_hand_drive ? 1 : 0,
                     airplay_config_.oem_label.c_str());
    {
        std::string icon_warn;
        const std::string icon_src = resolveOemIcons(config_.data_dir,
                                                     config_.oem_icon_path,
                                                     config_.oem_icon_visible,
                                                     airplay_config_.icons,
                                                     icon_warn);
        if (!icon_warn.empty()) {
            CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: %s", icon_warn.c_str());
        }
        size_t icon_bytes = 0U;
        for (size_t i = 0; i < airplay_config_.icons.size(); ++i) {
            icon_bytes += airplay_config_.icons[i].data.size();
        }
        CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: OEM icon source=%s label=\"%s\" count=%u bytes=%zu",
                         icon_src.c_str(),
                         airplay_config_.oem_label.c_str(),
                         static_cast<unsigned>(airplay_config_.icons.size()),
                         icon_bytes);
    }
    // Visit 10: route CarPlay audio like Android Auto on this unit. With audio_over_bluetooth the
    // receiver offers no CarPlay audio (DiPlay disableAudioOutput: audio feature bits cleared, no
    // audioFormats/audioLatencies), so the iPhone keeps media and calls on its Bluetooth link and
    // BMW's own Bluetooth source plays them.
    airplay_config_.disable_audio_output = config_.audio_over_bluetooth;
    airplay_config_.call_at_call_rate = config_.dongle_calls;
    airplay_config_.without_8khz = config_.dongle_calls;
    askForMap();
    if (config_.audio_over_bluetooth) {
        CARPLAY_LOG_INFO("audio", "audio route: audio_output=bluetooth: CarPlay audio not offered; "
                         "the iPhone keeps audio on Bluetooth (BMW BT source; the wired iAP2 "
                         "identification declares no BluetoothTransportComponent, so iOS does not "
                         "tie BMW's A2DP link to this CarPlay accessory)%s",
                         (config_.ddp_handoff_config.enabled && config_.mfi_i2c_config.enabled)
                             ? "; WARNING: ddp_handoff=1 stops DDPServer, which ends BMW Bluetooth "
                               "audio until a reboot"
                             : "");
    } else {
        std::string chain = config_.audio_config.media_device;
        for (size_t i = 0; i < config_.audio_config.media_fallback_devices.size(); ++i) {
            chain += "," + config_.audio_config.media_fallback_devices[i];
        }
        CARPLAY_LOG_INFO("audio", "audio route: audio_output=carplay: main ALSA chain %s, alt %s, "
                         "telephony %s, vmost_audio_route=%d, call_gain_db=%u", chain.c_str(),
                         config_.audio_config.alt_device.c_str(),
                         config_.audio_config.telephony_device.c_str(),
                         config_.vmost_audio_route ? 1 : 0, config_.audio_config.call_gain_db);
    }
    display_width_ = w;
    display_height_ = h;
    const uint32_t video_dst_x = (panel_w >= display_width_) ? ((panel_w - display_width_) / 2U) : 0U;
    config_.video_config.setDisplay(display_width_, display_height_, panel_w, panel_h, video_dst_x);

    if (config_.enable_control) {
        if (!control_.start(config_.control_name.c_str(),
                            config_.state_file.c_str(),
                            &CarPlayDaemon::controlThunk,
                            this)) {
            CARPLAY_LOG_ERROR("daemon", "CarPlayDaemon: EvoControl failed to bind \"%s\"",
                              config_.control_name.c_str());
            delete pairing_store_;
            pairing_store_ = NULL;
            return false;
        }
    }

    media_engine_ = new MediaEngine(reactor_, media_sink_, config_.media_config);

    config_.server_config.control_port = config_.control_port;
    server_ = new SessionServer(reactor_,
                                airplay_config_,
                                identity_,
                                *pairing_store_,
                                rng_,
                                *this,
                                *media_engine_,
                                NULL,
                                config_.server_config);

    const bool server_ok = config_.bind_loopback_only
                               ? server_->start(Address::ipv4Loopback(config_.control_port))
                               : server_->start();
    if (!server_ok) {
        CARPLAY_LOG_ERROR("daemon", "CarPlayDaemon: SessionServer failed to listen on port %u",
                          static_cast<unsigned>(config_.control_port));
        stop();
        return false;
    }

    // Defer libxsvideo + dma-buf + IVI surface 0x7ec00001 acquisition until an iPhone
    // session actually starts (ensureVideoStarted()), so an idle carplayd holds zero
    // video decoder/surface resources and coexists cleanly with EntryNav2-Android-Auto.
    video_running_ = false;

    if (config_.enable_audio) {
        // alpha.9: OEM CarPlay audio routes via vMOST ConnectionMaster (0x315 / 0x31A).
        if (!config_.audio_over_bluetooth && config_.vmost_audio_route) {
            const uint16_t media_route =
                config_.audio_config.media_device == "entertainment" ? kAudioRouteMedia : 0U;
            const uint16_t alt_route =
                config_.audio_config.alt_device == "carplay_alt" ? kAudioRouteAlt : 0U;
            if (media_route != 0U || alt_route != 0U) {
                AudioRouteRunner* runner = audio_route_runner_override_;
                if (config_.own_audio_source) {
                    if (runner == NULL) {
                        audio_source_ = new SourceAudioRouteRunner();
                        audio_source_->start();
                        runner = audio_source_;
                    }
                    audio_sink_.setTelephonyOnMediaRoute(true);
                }
                audio_routes_ = new AudioRouteManager(runner);
                if (audio_routes_->start()) {
                    audio_sink_.setRouteManager(audio_routes_, media_route, alt_route);
                    CARPLAY_LOG_INFO("audio", "audio route: vMOST ConnectionMaster routes enabled: main "
                                     "0x%x, alt 0x%x (0 = none; helper `carplayd --audio-route`)",
                                     static_cast<unsigned>(media_route),
                                     static_cast<unsigned>(alt_route));
                } else {
                    delete audio_routes_;
                    audio_routes_ = NULL;
                    CARPLAY_LOG_WARN("audio", "audio route: vMOST route thread unavailable; "
                                     "CarPlay audio may stay silent");
                }
            } else {
                CARPLAY_LOG_INFO("audio", "audio route: vmost_audio_route=1 but main %s / alt %s have "
                                 "no OEM route (needs entertainment / carplay_alt)",
                                 config_.audio_config.media_device.c_str(),
                                 config_.audio_config.alt_device.c_str());
            }
        } else if (!config_.audio_over_bluetooth) {
            CARPLAY_LOG_WARN("audio", "audio route: vmost_audio_route=0: no OEM route requested; ALSA "
                             "output is silent unless the car already routes the PCM (Visit 10)");
        }
        if (!audio_sink_.start()) {
            CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: EvoAudioSink unavailable");
        }
        if (!mic_.start(*media_engine_)) {
            CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: EvoMic unavailable");
        }
    }

    if (config_.enable_input) {
        EvoInputBridgeConfig br_cfg;
        br_cfg.display_width = static_cast<int32_t>(display_width_);
        br_cfg.display_height = static_cast<int32_t>(display_height_);
        br_cfg.menu_to_carplay = !config_.menu_exits_to_idrive;
        br_cfg.phone_to_idrive = in_call_;
        br_cfg.controller_touch = config_.touch_enabled && config_.controller_touch;
        input_bridge_ = new EvoInputBridge(reactor_, *server_, br_cfg, this);
        touch_.setDisplaySize(display_width_, display_height_);
        if (video_dst_x > 0U) {
            touch_.setScaleOffset(1.0, 1.0, -static_cast<double>(video_dst_x), 0.0);
        }
        input_bridge_->attach(&knob_, &touch_);

        if (config_.kombi_config.enabled) {
            knob_.setPeer(&kombi_hud_);
            kombi_attached_ = true;
            kombi_eth_.attachMost(&kombi_hud_);
            if (airplay_config_.has_cluster && cluster_decoder_.start()) {
                kombi_eth_.setMap(&cluster_decoder_);
            }
            kombi_eth_.start();
        }
        knob_.setGearCallback(&CarPlayDaemon::gearThunk, this);
        if (!knob_.start(config_.knob_config, NULL, NULL)) {
            CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: EvoKnob unavailable");
        }
        knob_.setAppKeyCallback(&CarPlayDaemon::appKeyThunk, this);
        const bool touch_ok =
            config_.use_test_touch_udp
                ? touch_.startUdpForTest(config_.test_touch_udp_port, kInputForward, NULL, NULL)
                : touch_.start(kInputForward, NULL, NULL);
        if (!touch_ok) {
            CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: EvoTouch unavailable");
        }
    }

    if (config_.enable_video && config_.enable_input && config_.enable_volume_pill) {
        EvoPillConfig pill_cfg;
        pill_cfg.surface_id = kDefaultOverlaySurfaceId;
        pill_cfg.layer_id = config_.video_config.layer_id;
        pill_cfg.screen_w = panel_w;
        pill_cfg.screen_h = panel_h;
        pill_cfg.ilm_ctl_path = config_.video_config.ilm_ctl_path;
        pill_cfg.compositor_conf_path = config_.video_config.compositor_conf_path;
        if (!pill_.start(pill_cfg)) {
            CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: EvoPill worker unavailable (using dim/peek)");
        }
    }

    if (config_.enable_video) {
        EvoSplashConfig splash_cfg;
        splash_cfg.surface_id = kDefaultSplashSurfaceId;
        splash_cfg.layer_id = config_.video_config.layer_id;
        splash_cfg.screen_w = panel_w;
        splash_cfg.screen_h = panel_h;
        splash_cfg.ilm_ctl_path = config_.video_config.ilm_ctl_path;
        splash_cfg.compositor_conf_path = config_.video_config.compositor_conf_path;
        splash_.start(splash_cfg);
    }

    if (!config_.day_night_file.empty()) {
        int dn = 0;
        if (readDayNightFile(config_.day_night_file.c_str(), dn)) {
            applyDayNight(dn);
        }
    }

    if (config_.tick_interval_ms > 0) {
        tick_timer_ = reactor_.startTimer(config_.tick_interval_ms, config_.tick_interval_ms, this);
    }

    started_ = true;

    if (config_.mfi_i2c_config.enabled && config_.ddp_handoff_config.enabled) {
        if (config_.enable_wireless) {
            CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: ddp_handoff=1 with wireless=1 stops DDPServer: "
                             "BMW Bluetooth audio ends and ResetMgr resets the unit after ~5.5-6.5 min "
                             "(Visit 10, CoreDump 26). Wireless does not need it: set ddp_handoff=0");
        }
        DdpHandoffConfig ddp_cfg = config_.ddp_handoff_config;
        if (ddp_cfg.i2c_device_path == "/dev/i2c-0" && !config_.mfi_i2c_config.device_path.empty()) {
            ddp_cfg.i2c_device_path = config_.mfi_i2c_config.device_path;
        }
        ddp_handoff_ = new DdpHandoff(reactor_, ddp_cfg, ddp_ops_override_);
        if (!ddp_handoff_->begin(this) || startup_failure_) {
            stop();
            return false;
        }
    } else {
        if (config_.mfi_i2c_config.enabled) {
            CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: DDPServer left running (ddp_handoff=0): MFi on "
                             "%s shared with DDPServer (Visit 10: probe ok, 0 resets)%s",
                             config_.mfi_i2c_config.device_path.c_str(),
                             config_.enable_wireless ? "; wireless keeps BMW BT/AA intact" : "");
        }
        if (config_.ddp_handoff_config.enabled && !config_.mfi_i2c_config.enabled) {
            CARPLAY_LOG_INFO("daemon",
                             "CarPlayDaemon: ddp_handoff enabled but mfi_i2c is off; skipping DDPServer stop");
        }
        if (!startMfiAndConnectivity()) {
            stop();
            return false;
        }
    }

    stepVisibility();
    return true;
}

bool CarPlayDaemon::startMfiAndConnectivity() {
    if (config_.mfi_i2c_config.enabled) {
        mfi_auth_ = new I2cMfiAuthProvider(reactor_, config_.mfi_i2c_config, mfi_backend_override_);
        std::string mfi_err;
        if (!mfi_auth_->start(this, &mfi_err)) {
            CARPLAY_LOG_ERROR("daemon", "CarPlayDaemon: MFi I2C provider failed to start: %s",
                              mfi_err.c_str());
            delete mfi_auth_;
            mfi_auth_ = NULL;
            startup_failure_ = true;
            return false;
        }
        connectivity_.setIap2AuthProvider(mfi_auth_);
        if (server_ != NULL) {
            server_->setAuthProvider(static_cast<session::AuthProvider*>(mfi_auth_));
        }
    }

    CarPlayConnectivityConfig conn_cfg = config_.connectivity_config;
    if (conn_cfg.data_dir.empty()) {
        conn_cfg.data_dir = config_.data_dir;
    }
    if (config_.enable_wireless) {
        conn_cfg.enable_wireless = true;
    }
    if (config_.enable_wired) {
        conn_cfg.enable_wired = true;
    }
    connectivity_.setListener(this);
    if (!connectivity_.start(*server_, airplay_config_, identity_, conn_cfg)) {
        CARPLAY_LOG_ERROR("daemon", "CarPlayDaemon: CarPlayConnectivity failed to start");
        startup_failure_ = true;
        return false;
    }
    return !startup_failure_;
}

void CarPlayDaemon::recordDdpNeedsReboot(const char* reason) {
    if (!ddp_was_stopped_) {
        return;
    }
    ddp_needs_reboot_ = true;
    if (config_.ddp_handoff_config.restore_mode != kDdpRestoreRebootPrompt) {
        return;
    }
    CARPLAY_LOG_WARN("daemon",
                     "DDPServer remains stopped (%s); headunit requires `systemctl reboot` to restore BT audio",
                     (reason != NULL) ? reason : "session_end");
    if (!config_.ddp_needs_reboot_file.empty()) {
        writeDdpNeedsRebootFile(config_.ddp_needs_reboot_file,
                                (reason != NULL) ? std::string(reason) : std::string("session_end"));
    }
}

void CarPlayDaemon::onDdpHandoffFinished(bool ok,
                                         bool did_stop_ddp,
                                         const std::string& detail) {
    const int64_t now_ms = reactor_.now() / 1000000LL;
    if (did_stop_ddp) {
        ddp_was_stopped_ = true;
        if (!ddp_down_) {
            ddp_down_ = true;
            ddp_down_since_ms_ = now_ms;
            ddp_ceiling_fired_ = false;
            ++ddp_windows_;
            CARPLAY_LOG_INFO("ddp", "DDPServer stopped: window %u starts at t=%lld ms (%s; total "
                             "stopped before: %lld ms)",
                             ddp_windows_, static_cast<long long>(now_ms),
                             ddp_reacquiring_ ? "re-acquire for MFi" : "initial handoff",
                             static_cast<long long>(ddp_down_total_ms_));
        }
        recordDdpNeedsReboot("ddp_stopped");
        writeBreadcrumb("DDPServer stopped");
    }
    if (ddp_reacquiring_) {
        ddp_reacquiring_ = false;
        if (!ok) {
            CARPLAY_LOG_ERROR("ddp", "re-acquiring %s from DDPServer failed (%s); MFi signing may "
                              "collide with DDPServer",
                              config_.mfi_i2c_config.device_path.c_str(), detail.c_str());
        }
        return;  // the MFi provider and connectivity are already running
    }
    if (stopping_) {
        return;
    }
    if (!ok) {
        CARPLAY_LOG_ERROR("daemon",
                          "CarPlayDaemon: DDPServer handoff failed (%s); aborting session without opening %s",
                          detail.c_str(),
                          config_.mfi_i2c_config.device_path.c_str());
        startup_failure_ = true;
        requestStop();
        return;
    }
    if (!startMfiAndConnectivity()) {
        startup_failure_ = true;
        requestStop();
        return;
    }
    stepVisibility();
}

void CarPlayDaemon::onProbeComplete(bool ok, const MfiChipInfo& info) {
    mfi_probe_done_ = true;
    if (ok) {
        CARPLAY_LOG_INFO("daemon",
                         "CarPlayDaemon: MFi coprocessor ready (addr=0x%02x dev_ver=0x%02x fw=0x%02x proto=%u.%u id=0x%08x)",
                         static_cast<unsigned>(info.address7),
                         static_cast<unsigned>(info.device_version),
                         static_cast<unsigned>(info.firmware_version),
                         static_cast<unsigned>(info.protocol_major),
                         static_cast<unsigned>(info.protocol_minor),
                         static_cast<unsigned>(info.device_id));
        return;
    }

    const std::string err = (mfi_auth_ != NULL) ? mfi_auth_->stats().last_error : std::string();
    CARPLAY_LOG_ERROR("daemon",
                      "CarPlayDaemon: MFi coprocessor probe failed (%s); closing I2C bus cleanly and aborting",
                      err.empty() ? "unknown error" : err.c_str());
    connectivity_.setListener(NULL);
    connectivity_.stop();
    connectivity_.setIap2AuthProvider(NULL);
    if (server_ != NULL) {
        server_->setAuthProvider(NULL);
    }
    if (mfi_auth_ != NULL) {
        mfi_auth_->stop();
    }
    recordDdpNeedsReboot("mfi_probe_failed");
    startup_failure_ = true;
    requestStop();
}

void CarPlayDaemon::stop() {
    stopping_ = true;
    kombi_eth_.requestStop();  // its cancel runs while the rest stops
    media_press_.cancel();
    if (!config_.media_recall_file.empty()) {
        removeFile(config_.media_recall_file);
    }

    if (tick_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(tick_timer_);
        tick_timer_ = Reactor::kNoTimer;
        if (started_) {
            writeBreadcrumb("clean stop");
        }
    }
    if (ddp_handoff_ != NULL) {
        ddp_handoff_->cancel();
        if (ddp_down_ && config_.ddp_handoff_config.lend_back) {
            ddp_handoff_->startServiceDetached();  // never leave DDPServer down after we exit
            ddp_down_total_ms_ = ddpStoppedTotalMs();
            ddp_down_ = false;
        }
        delete ddp_handoff_;
        ddp_handoff_ = NULL;
    }
    // Join the control thread first and wait for the gear callback: both post
    // onPostedCommands(this), and Reactor::cancelPosted requires posting threads to have stopped.
    control_.stop();
    knob_.setGearCallback(NULL, NULL);
    reactor_.cancelPosted(&CarPlayDaemon::onPostedCommands, this);
    {
        LockGuard lock(cmd_mu_);
        cmd_queue_.clear();
        cmd_post_pending_ = false;
    }

    touch_.setOwned(false);
    knob_.setOwned(false);
    knob_.setAppKeyCallback(NULL, NULL);
    touch_.stop();
    knob_.stop();
    if (kombi_attached_) {
        knob_.setPeer(NULL);
        kombi_attached_ = false;
    }
    kombi_eth_.stop();
    cluster_decoder_.stop();
    route_guidance_.reset();
    kombi_hud_.onSessionEnded();
    kombi_eth_.onSessionEnded();

    if (input_bridge_ != NULL) {
        input_bridge_->setOwned(false);
        input_bridge_->detach();
        delete input_bridge_;
        input_bridge_ = NULL;
    }

    pill_.stop();
    splash_.stop();

    connectivity_.setListener(NULL);
    connectivity_.stop();
    connectivity_.setIap2AuthProvider(NULL);

    if (server_ != NULL) {
        server_->stop();
        delete server_;
        server_ = NULL;
    }

    if (mfi_auth_ != NULL) {
        mfi_auth_->stop();
        delete mfi_auth_;
        mfi_auth_ = NULL;
    }
    if (ddp_was_stopped_) {
        recordDdpNeedsReboot("daemon_stop");
    }

    // Join the capture thread before the engine goes away: the worker calls
    // MediaEngine::submitMicrophonePcm() outside its own lock.
    mic_.stop();

    if (media_engine_ != NULL) {
        delete media_engine_;
        media_engine_ = NULL;
    }

    audio_sink_.stop();
    if (audio_routes_ != NULL) {
        // Give every held route back so BMW FM/BT/Android Auto audio returns without a reboot.
        const std::vector<uint16_t> held = audio_routes_->askedRoutes();
        if (audio_source_ != NULL) {
            audio_source_->beginStop();
        }
        const bool drained = audio_routes_->shutdown(kAudioRouteRemoveWaitMs + kAudioRouteHelperMarginMs +
                                                     1000U);
        const AudioRouteManager::Stats st = audio_routes_->stats();
        CARPLAY_LOG_INFO("audio", "audio route: vMOST routes shut down (%s; %u still asked at stop; "
                         "builds=%u removes=%u granted=%u refused=%u failed=%u cancelled=%u)",
                         drained ? "drained" : "TIMED OUT", static_cast<unsigned>(held.size()),
                         st.builds, st.removes, st.granted, st.refused, st.failed, st.cancelled);
        audio_sink_.setRouteManager(NULL, 0U, 0U);
        delete audio_routes_;
        audio_routes_ = NULL;
    }
    delete audio_source_;
    audio_source_ = NULL;
    bt_music_.stop();
    video_.stop();
    video_running_ = false;
    video_stopped_at_ms_ = 0;

    if (pairing_store_ != NULL) {
        delete pairing_store_;
        pairing_store_ = NULL;
    }

    started_ = false;
    session_focus_initialized_ = false;
    picture_shown_ = false;
    picture_opacity_ = 1.0f;
}

int CarPlayDaemon::run() {
    if (!started_ && !start()) {
        return 1;
    }
    reactor_.run();
    stop();
    return 0;
}

void CarPlayDaemon::requestStop() {
    stopping_ = true;
    reactor_.stop();
}

uint16_t CarPlayDaemon::controlPort() const {
    return server_ != NULL ? server_->controlPort() : 0U;
}

bool CarPlayDaemon::hasActiveSession() const {
    return server_ != NULL && server_->hasActiveSession();
}

void CarPlayDaemon::stepVisibility() {
    if ((config_.stop_flag != NULL && *config_.stop_flag != 0) ||
        (!config_.stop_file.empty() && pathExists(config_.stop_file))) {
        requestStop();
        return;
    }

    const int64_t now_mono_ms = monotonicMillis();
    const uint32_t now_ms = static_cast<uint32_t>(now_mono_ms);
    stepReverseGear(now_mono_ms);  // the wait for the camera ends here
    const bool active = hasActiveSession();
    const bool peer_busy = peerProjectionOnScreen(now_mono_ms);
    const bool video_grace =
        (video_stopped_at_ms_ > 0 && now_mono_ms - video_stopped_at_ms_ < kStreamRestartMs);
    if (video_running_ && video_stopped_at_ms_ > 0 && !video_grace) {
        // The phone closed the screen stream and did not open it again: the splash takes over.
        video_sink_.onScreenStreamActive(110, false);
        video_running_ = false;
        video_stopped_at_ms_ = now_mono_ms;
    }
    const bool video_ok =
        !config_.enable_video || video_running_ || splash_.visible() || video_grace;
    const bool wanted = active && focus_ && !pdc_active_ && !peer_busy && video_ok;
    const bool on_screen = wanted && !reverse_gear_;
    const bool asks = active && asking_ && !focus_ && !peer_busy;

    PeekTiming::Picture pic = peek_.turn(now_ms, on_screen);
    picture_shown_ = pic.shown;
    picture_opacity_ = pic.opacity;

    bool picture_up = pic.shown;
    bool picture_started = active;
    const bool has_picture = !config_.enable_video || (video_running_ && video_.hasPicture());

    if (config_.enable_video && video_running_) {
        video_.setVisible(pic.shown);
        const bool opacity_refused =
            pic.shown && !video_.setOpacity(pic.opacity) && pic.opacity < 1.0f;
        picture_up = video_.isVisible();
        picture_started = video_.isReady();
        if (opacity_refused) {
            CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: compositor refused opacity %.2f; stepping surface aside",
                             static_cast<double>(pic.opacity));
            peek_.refuseOpacity(now_ms, now_ms);
            pic = peek_.turn(now_ms, on_screen);
            picture_shown_ = pic.shown;
            picture_opacity_ = pic.opacity;
            video_.setVisible(pic.shown);
            picture_up = video_.isVisible();
        }
    }

    if (stopping_ || reverse_gear_ ||
        !splashAllowed(on_screen, pic.shown, !config_.enable_video || video_running_)) {
        splash_.hide(true);
    } else {
        if (!has_picture) {
            splash_.show(splash_shown_once_ ? 0U : kSplashMinShowMs);
            splash_shown_once_ = true;
        }
        splash_.setVideoReady(has_picture && pic.shown && picture_up);
    }

    if (!pic.shown) {
        pill_.hide();
    }

    if (input_bridge_ != NULL) {
        const bool owned = pic.shown && picture_up;
        input_bridge_->setPictureStarted(picture_started);
        input_bridge_->setOwned(owned);
    }

    if (config_.enable_control && control_.running()) {
        const bool reported = wanted && !gear_sources_.asideForStateFile(now_mono_ms);
        const int overlay = reported ? 1 : (asks ? 2 : 0);
        const char* state_str = active
                                    ? "connected"
                                    : (connectivity_.wiredTrustPromptActive()
                                           ? "trust_iphone"
                                           : (connectivity_.wiredGaveUp()
                                                  ? "usb_error"
                                                  : (connectivity_.wirelessWifiFailed()
                                                         ? "wifi_error"
                                                         : "connecting")));
        control_.writeState(state_str, overlay, on_screen && pic.shown);
    }
}

void CarPlayDaemon::onWiredTrustPromptChanged(bool /*required*/) {
    if (started_ && !stopping_) {
        stepVisibility();
    }
}

void CarPlayDaemon::controlThunk(const ControlCommand& cmd, void* user) {
    static_cast<CarPlayDaemon*>(user)->submitControlCommand(cmd);
}

/// vMOST receive thread. Queued like the plugin's commands, so the order is kept; the control channel
/// itself does not accept this verb.
void CarPlayDaemon::gearThunk(bool reverse, void* user) {
    ControlCommand cmd;
    cmd.verb = kCarGearVerb;
    cmd.arg = reverse ? 1 : 0;
    cmd.has_arg = true;
    static_cast<CarPlayDaemon*>(user)->submitControlCommand(cmd);
}

void CarPlayDaemon::submitControlCommand(const ControlCommand& cmd) {
    bool need_post = false;
    {
        LockGuard lock(cmd_mu_);
        cmd_queue_.push_back(cmd);
        if (!cmd_post_pending_) {
            cmd_post_pending_ = true;
            need_post = true;
        }
    }
    if (need_post && !reactor_.post(&CarPlayDaemon::onPostedCommands, this)) {
        LockGuard lock(cmd_mu_);
        cmd_post_pending_ = false;
    }
}

void CarPlayDaemon::onPostedCommands(void* ctx) {
    static_cast<CarPlayDaemon*>(ctx)->drainControlQueue();
}

void CarPlayDaemon::drainControlQueue() {
    std::vector<ControlCommand> local;
    {
        LockGuard lock(cmd_mu_);
        local.swap(cmd_queue_);
        cmd_post_pending_ = false;
    }
    for (size_t i = 0; i < local.size(); ++i) {
        handleControlCommand(local[i]);
    }
}

/// True: CarPlay has to step aside for the camera now, or no longer has to.
bool CarPlayDaemon::stepReverseGear(int64_t now_ms) {
    const bool aside = gear_sources_.aside(now_ms);
    if (aside == reverse_gear_) {
        return false;
    }
    reverse_gear_ = aside;
    media_press_.cancel();
    if (!config_.media_recall_file.empty()) {
        removeFile(config_.media_recall_file);
    }
    return true;
}

void CarPlayDaemon::showCarPlay() {
    focus_ = true;
    asking_ = false;
    stepVisibility();
    if (server_ != NULL && server_->hasActiveSession()) {
        server_->requestKeyFrame(110);
    }
}

/// On units where the iDrive plugin does not load nobody takes the request of a double MEDIA press
/// (#58). With a plugin that has spoken in this run everything stays with the plugin.
void CarPlayDaemon::stepMediaRecall() {
    if (!recall_pending_) {
        return;
    }
    const int64_t now_mono_ms = monotonicMillis();
    if (static_cast<uint32_t>(now_mono_ms) - recall_since_ms_ < kMediaRecallUnclaimedMs) {
        return;
    }
    recall_pending_ = false;
    if (plugin_spoke_ ||
        !takeMediaRecall(config_.media_recall_file.c_str(), daemonPid(), recall_since_ms_)) {
        return;
    }
    if (pdc_active_ || peerProjectionOnScreen(now_mono_ms) ||
        !mediaRecallAllowed(hasActiveSession(), focus_, stopping_, in_call_, reverse_gear_)) {
        return;
    }
    CARPLAY_LOG_INFO("input", "double MEDIA: no iDrive plugin took it, showing CarPlay");
    showCarPlay();
}

void CarPlayDaemon::handleControlCommand(const ControlCommand& cmd) {
    const int64_t now_mono_ms = monotonicMillis();
    if (cmd.verb == "gear" || cmd.verb == "call" || cmd.verb == "pdc" || cmd.verb == "popup" ||
        cmd.verb == "drivemode" || cmd.verb == "daynight" || cmd.verb == "await") {
        plugin_spoke_ = true;  // not "show" and "hide": people send those from their own scripts
    }
    const uint32_t now_ms = static_cast<uint32_t>(now_mono_ms);
    if (cmd.verb == "show" || cmd.verb == "hide" || cmd.verb == "await" || cmd.verb == "quit" ||
        (cmd.verb == "call" && (cmd.arg != 0) != in_call_) ||
        (cmd.verb == "pdc" && (cmd.arg != 0) != pdc_active_)) {
        media_press_.cancel();
        if (!config_.media_recall_file.empty()) {
            removeFile(config_.media_recall_file);
        }
    }

    if (cmd.verb == "show") {
        showCarPlay();
    } else if (cmd.verb == "hide") {
        focus_ = false;
        asking_ = false;
        stepVisibility();
    } else if (cmd.verb == "await") {
        await_show_ = true;
    } else if (cmd.verb == "drivemode") {
        if (peek_.driveMode(now_ms)) {
            stepVisibility();
        }
    } else if (cmd.verb == "popup") {
        const PeekTiming::Popup p = peek_.popup(now_ms, cmd.arg != 0);
        if (p != PeekTiming::kPopupIgnored) {
            stepVisibility();
        }
    } else if (cmd.verb == "gear") {
        const bool reported = gear_sources_.asideForStateFile(now_mono_ms);
        gear_sources_.plugin(cmd.arg == 2);
        if (stepReverseGear(now_mono_ms) ||
            reported != gear_sources_.asideForStateFile(now_mono_ms)) {
            stepVisibility();
        }
    } else if (cmd.verb == kCarGearVerb) {
        gear_sources_.car(cmd.arg != 0, now_mono_ms);
        if (stepReverseGear(now_mono_ms)) {
            stepVisibility();
        }
    } else if (cmd.verb == "pdc") {
        const bool pdc = (cmd.arg != 0);
        if (pdc != pdc_active_) {
            pdc_active_ = pdc;
            stepVisibility();
        }
    } else if (cmd.verb == "call") {
        in_call_ = (cmd.arg != 0);
        volume_state_.call(in_call_);
        if (input_bridge_ != NULL) {
            input_bridge_->setPhoneToIdrive(in_call_);
        } else {
            knob_.setPhoneToIdrive(in_call_);
        }
    } else if (cmd.verb == "daynight") {
        applyDayNight(cmd.arg);
    } else if (cmd.verb == "heading") {
        kombi_eth_.updateHeading(cmd.arg);
    } else if (cmd.verb == "quit") {
        requestStop();
    }
}

void CarPlayDaemon::applyDayNight(int val) {
    if (val != 1 && val != 2) {
        return;
    }
    night_mode_ = (val == 2);
    if (server_ != NULL) {
        server_->setNightMode(night_mode_);
    }
}

void CarPlayDaemon::stepAudioSource() {
    if (audio_routes_ == NULL || !config_.own_audio_source || speakers_off_) {
        return;
    }
    if (audio_source_ != NULL) {
        std::vector<AudioRouteEvent> events;
        audio_source_->poll(events);
        for (size_t i = 0; i < events.size(); ++i) {
            if (events[i].kind == AudioRouteEvent::kPaused) {
                audio_sink_.onRoutePaused(events[i].route);
            } else if (events[i].kind == AudioRouteEvent::kResumed) {
                audio_sink_.onRouteResumed(events[i].route);
            } else if (events[i].kind == AudioRouteEvent::kTaken) {
                audio_routes_->onTaken(events[i].route);
                audio_sink_.onRouteTaken(events[i].route);
                if (events[i].route == kAudioRouteMedia && server_ != NULL) {
                    // Like pulling out headphones: the phone must not play on unheard.
                    hid::ReportSequence pause;
                    pause.push_back(hid::mediaReport(hid::MEDIA_PAUSE));
                    pause.push_back(hid::mediaReport(hid::MEDIA_NONE));
                    server_->sendHidReports(hid::kUidMedia, pause);
                }
            } else {
                audio_routes_->onBack(events[i].route);
                audio_sink_.onRouteBack(events[i].route);
            }
        }
    }
    const AudioRouteState st = audio_routes_->state(kAudioRouteMedia);
    if (input_bridge_ != NULL) {
        input_bridge_->setMediaSkipEnabled(st == kRouteHeld);
    }
    if (st == kRouteHeld) {
        speakers_worked_ = true;
    } else if (!speakers_worked_ && (st == kRouteRefused || st == kRouteFailed)) {
        // This car does not give us its speakers: untick the setting and start again with
        // Bluetooth audio. The iDrive plugin does the restart (not during a call or in reverse).
        speakers_off_ = true;
        CARPLAY_LOG_WARN("audio", "audio route: the car refused its speakers (%s); turning \"Car "
                         "speakers\" off and going back to Bluetooth audio",
                         audioRouteStateName(st));
        if (!config_.data_dir.empty()) {
            removeFile(joinPath(config_.data_dir, contract::kSpeakersFlagName));
            // Without this a wireless dongle would turn them on again at the next start.
            writeFileAtomic(joinPath(config_.data_dir, contract::kSpeakersRefusedName), NULL, 0U);
        }
        static const uint8_t kOne[2] = {'1', '\n'};
        writeFileAtomic(config_.settings_restart_file, kOne, sizeof(kOne));
    }
}

/// In some sessions the phone answers nothing to the first route guidance subscription, although a
/// route is active. Until the first guidance message, the subscription is repeated.
void CarPlayDaemon::stepGuidanceAsk(int64_t now_ms) {
    static const int64_t kFirstAskMs = 20000;
    static const int64_t kSecondAskMs = 40000;
    static const int64_t kLaterAsksMs = 120000;
    static const unsigned kAsksLogged = 5U;
    if (!config_.kombi_config.enabled || session_active_since_ms_ < 0) {
        guidance_seen_ = false;
        guidance_asks_ = 0U;
        guidance_next_ask_ms_ = -1;
        guidance_watch_.reset();
        return;
    }
    if (guidance_seen_) {
        stepGuidanceWatch(now_ms);
        return;
    }
    if (guidance_next_ask_ms_ < 0) {
        guidance_next_ask_ms_ = session_active_since_ms_ + kFirstAskMs;
    }
    if (now_ms < guidance_next_ask_ms_) {
        return;
    }
    const bool sent = connectivity_.resubscribeRouteGuidance();
    ++guidance_asks_;
    guidance_next_ask_ms_ = now_ms + (guidance_asks_ == 1U ? kSecondAskMs : kLaterAsksMs);
    if (guidance_asks_ <= kAsksLogged) {
        CARPLAY_LOG_INFO("kombi", "no route guidance from the phone yet: subscription %s (%u)",
                         sent ? "repeated" : "not repeated, no iAP2 session", guidance_asks_);
    }
}

/// Car log of 2026-12-21: with a wireless dongle every iAP2 message stopped in the middle of a route
/// while the picture went on, and the cluster showed "30 m" for nine minutes.
void CarPlayDaemon::stepGuidanceWatch(int64_t now_ms) {
    const iap2::GuidanceWatchdog::Action action =
        guidance_watch_.step(now_ms, route_guidance_.snapshot().active);
    if (action == iap2::GuidanceWatchdog::kNothing) {
        return;
    }
    const bool sent = connectivity_.resubscribeRouteGuidance();
    const bool hide = action == iap2::GuidanceWatchdog::kHide;
    CARPLAY_LOG_WARN("kombi", "the phone is silent during a route: %ssubscription %s",
                     hide ? "old guidance taken off the cluster, " : "",
                     sent ? "repeated" : "not repeated, no iAP2 session");
    if (hide) {
        // The tracker keeps its maneuvers: the phone sends each of them only once.
        kombi_hud_.updateGuidance(iap2::RouteGuidanceSnapshot());
        kombi_eth_.updateGuidance(iap2::RouteGuidanceSnapshot());
    }
}

/// The phone's map for the cluster (cluster_map_view.hpp), when the driver switched it on. The phone reads what it is
/// asked for only as a session begins: the menu starts CarPlay again after a change.
void CarPlayDaemon::askForMap() {
    const ClusterMapConfig& map = config_.kombi_ethernet_config.map;
    if (!config_.kombi_config.enabled || pathExists(config_.kombi_config.off_file) || !pathExists(map.on_file)) {
        return;
    }
    const int bad_ends = clusterMapBadEnds(map.up_file);
    if (bad_ends < kClusterMapBadEnds) {
        askForClusterMap(airplay_config_);
    }
    CARPLAY_LOG_INFO("cluster-map", "map for the cluster: %s (%d end(s) without a word while it had just come up)",
                     airplay_config_.has_cluster ? "asking the phone" : "off", bad_ends);
}

void CarPlayDaemon::onTimer(uint32_t /*timer_id*/) {
    stepMediaRecall();
    if (server_ != NULL && server_->hasActiveSession() && cluster_decoder_.needsKeyFrame(monotonicMillis())) {
        server_->requestKeyFrame(info::kStreamTypeAltScreen);
    }
    stepVisibility();
    stepAudioSource();
    const int st = static_cast<int>(connectivity_.state());
    const int64_t now_ms = reactor_.now() / 1000000LL;
    if (st == static_cast<int>(kConnActiveSession)) {
        if (session_active_since_ms_ < 0) {
            session_active_since_ms_ = now_ms;
        }
    } else {
        session_active_since_ms_ = -1;
        now_playing_log_.reset();
    }
    stepGuidanceAsk(now_ms);
    stepDdp(now_ms);
    if (!started_ || stopping_) {
        return;
    }
#ifndef _WIN32
    if (now_ms - last_log_trim_ms_ >= 5000 &&
        (!config_.data_dir.empty() || !config_.ram_log_path.empty())) {
        last_log_trim_ms_ = now_ms;
        KeptLogRotateResult rotated = kKeptLogNotKept;
        if (!config_.data_dir.empty()) {
            const std::string kept = config_.data_dir + "/carplayd.log";
            const std::string kept_old = config_.data_dir + "/carplayd.old.log";
            rotated = rotateKeptLogIfNeeded(STDERR_FILENO, kept.c_str(), kept_old.c_str(),
                                            static_cast<off_t>(config_.log_max_bytes));
        }
        if (input_bridge_ != NULL) {
            input_bridge_->setKeyLog(rotated != kKeptLogNotKept);
        }
        if (rotated == kKeptLogNotKept && !config_.ram_log_path.empty()) {
            // stderr is the RAM log only if it is the very file at ram_log_path; a pipe, a
            // terminal or any other file is left alone (rotateKeptLogIfNeeded checks the inode).
            const std::string& ram = config_.ram_log_path;
            const std::string ram_old =
                (ram.size() > 4U && ram.compare(ram.size() - 4U, 4U, ".log") == 0)
                    ? ram.substr(0, ram.size() - 4U) + ".old.log"
                    : ram + ".old";
            rotateKeptLogIfNeeded(STDERR_FILENO, ram.c_str(), ram_old.c_str(),
                                  static_cast<off_t>(config_.log_max_bytes));
        }
    }
#endif
    reportReactorStall(now_ms);
    if (st != breadcrumb_state_ || now_ms - breadcrumb_ms_ >= 30000) {
        const bool changed = (st != breadcrumb_state_);
        writeBreadcrumb(changed ? "state change" : "periodic", changed);
    }
}

void CarPlayDaemon::reportReactorStall(int64_t now_ms) {
    int64_t ns = 0;
    Reactor::CallbackKind kind = Reactor::kCallbackSocket;
    if (last_stall_report_ms_ < 0) {
        last_stall_report_ms_ = now_ms;
        reactor_.takeLongestCallback(ns, kind);  // start-up work is not steady-state
        return;
    }
    if (now_ms - last_stall_report_ms_ < config_.stall_report_interval_ms) {
        return;
    }
    const int64_t window_s = (now_ms - last_stall_report_ms_ + 500) / 1000;
    last_stall_report_ms_ = now_ms;
    if (!reactor_.takeLongestCallback(ns, kind) || ns < 20LL * 1000000LL) {
        return;
    }
    CARPLAY_LOG_INFO("daemon", "reactor: longest callback %lld ms (%s) in the last %lld s",
                     static_cast<long long>(ns / 1000000LL),
                     kind == Reactor::kCallbackSocket ? "socket"
                                                      : (kind == Reactor::kCallbackTimer ? "timer" : "task"),
                     static_cast<long long>(window_s));
}

int64_t CarPlayDaemon::ddpStoppedTotalMs() const {
    int64_t total = ddp_down_total_ms_;
    if (ddp_down_) {
        total += reactor_.now() / 1000000LL - ddp_down_since_ms_;
    }
    return total;
}

void CarPlayDaemon::stepDdp(int64_t now_ms) {
    const DdpHandoffConfig& c = config_.ddp_handoff_config;
    if (ddp_handoff_ == NULL || !c.lend_back || stopping_ || ddp_handoff_->isRunning()) {
        return;
    }
    const ConnectivityState st = connectivity_.state();
    const bool wired_busy = (st == kConnWiredConfiguring || st == kConnWiredIap2 ||
                             st == kConnWiredWaitingAirPlay);
    if (ddp_down_) {
        if (now_ms < ddp_next_restart_ms_ || ddp_restart_failures_ >= 3U) {
            return;
        }
        const int64_t down_ms = now_ms - ddp_down_since_ms_;
        if (c.max_stopped_ms > 0 && down_ms >= c.max_stopped_ms && !ddp_ceiling_fired_) {
            ddp_ceiling_fired_ = true;
            CARPLAY_LOG_WARN("ddp", "DDPServer stopped for %lld ms (ceiling %lld ms): ending the "
                             "wired session and restarting DDPServer",
                             static_cast<long long>(down_ms),
                             static_cast<long long>(c.max_stopped_ms));
            connectivity_.abandonWiredSession("DDPServer downtime ceiling reached");
            beginDdpRestart("downtime ceiling", now_ms);
            return;
        }
        if (mfi_auth_ != NULL && (mfi_auth_->isBusy() || !mfi_probe_done_)) {
            return;  // an I2C operation is running or the certificate is not cached yet
        }
        if (st == kConnActiveSession) {
            if (session_active_since_ms_ >= 0 && now_ms - session_active_since_ms_ >= c.active_lend_ms) {
                beginDdpRestart("AirPlay session active", now_ms);
            }
        } else if (!wired_busy && down_ms >= c.idle_lend_ms) {
            beginDdpRestart("no wired session in progress", now_ms);
        }
        return;
    }
    // DDPServer runs again. If it re-opened the I2C device, take it back before the next MFi use.
    if (ddp_restarted_ && ddp_holds_i2c_ && st == kConnWiredConfiguring) {
        CARPLAY_LOG_INFO("ddp", "wired session starting and DDPServer holds %s: stopping it again",
                         config_.mfi_i2c_config.device_path.c_str());
        ddp_reacquiring_ = true;
        ddp_holds_i2c_ = false;
        if (!ddp_handoff_->begin(this)) {
            ddp_reacquiring_ = false;
        }
    }
}

void CarPlayDaemon::beginDdpRestart(const char* reason, int64_t now_ms) {
    CARPLAY_LOG_INFO("ddp", "restarting DDPServer (%s) after %lld ms stopped in window %u",
                     reason, static_cast<long long>(now_ms - ddp_down_since_ms_), ddp_windows_);
    if (!ddp_handoff_->beginRestart(this, config_.ddp_handoff_config.restart_timeout_ms)) {
        ddp_next_restart_ms_ = now_ms + 30000;
    }
}

void CarPlayDaemon::onDdpRestartFinished(bool ok,
                                         size_t ddp_pids,
                                         bool ddp_holds_i2c,
                                         const std::string& detail) {
    const int64_t now_ms = reactor_.now() / 1000000LL;
    if (!ok) {
        ++ddp_restart_failures_;
        ddp_next_restart_ms_ = now_ms + 30000;
        CARPLAY_LOG_ERROR("ddp", "DDPServer restart attempt %u failed (%s)%s",
                          ddp_restart_failures_, detail.c_str(),
                          ddp_restart_failures_ >= 3U ? "; no further attempts" : "; retry in 30 s");
        writeBreadcrumb("DDPServer restart failed");
        return;
    }
    const int64_t window_ms = now_ms - ddp_down_since_ms_;
    ddp_down_total_ms_ += window_ms;
    ddp_down_ = false;
    ddp_restarted_ = true;
    ddp_holds_i2c_ = ddp_holds_i2c;
    ddp_restart_failures_ = 0U;
    CARPLAY_LOG_INFO("ddp", "DDPServer running again at t=%lld ms: window %u lasted %lld ms, total "
                     "stopped %lld ms, %u process(es), holds %s: %s",
                     static_cast<long long>(now_ms), ddp_windows_,
                     static_cast<long long>(window_ms),
                     static_cast<long long>(ddp_down_total_ms_),
                     static_cast<unsigned>(ddp_pids), ddp_holds_i2c ? "the I2C device" : "no I2C fd",
                     detail.c_str());
    writeBreadcrumb("DDPServer restarted");
}

void CarPlayDaemon::writeBreadcrumb(const char* note, bool durable) {
    if (config_.data_dir.empty()) {
        return;
    }
    const int st = static_cast<int>(connectivity_.state());
    const int64_t now_ms = reactor_.now() / 1000000LL;
    breadcrumb_state_ = st;
    breadcrumb_ms_ = now_ms;
    ++breadcrumb_writes_;
    char utc[32] = "unknown";
#ifndef _WIN32
    const time_t t = time(NULL);
    struct tm tmv;
    if (gmtime_r(&t, &tmv) != NULL) {
        strftime(utc, sizeof(utc), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    }
    const long pid = static_cast<long>(getpid());
#else
    const long pid = static_cast<long>(_getpid());
#endif
    char buf[512];
    const int n = snprintf(buf, sizeof(buf),
                           "# carplayd breadcrumb: rewritten every 30 s and on each state change\n"
                           "utc=%s\nmonotonic_s=%lld\npid=%ld\nconn_state=%s\nnote=%s\n"
                           "ddp_stopped=%d\nddp_windows=%u\nddp_stopped_total_s=%lld\n"
                           "ddp_ever_stopped=%d\nwrites=%llu\n",
                           utc, static_cast<long long>(now_ms / 1000LL), pid,
                           connectivityStateName(connectivity_.state()),
                           note != NULL ? note : "", ddp_down_ ? 1 : 0, ddp_windows_,
                           static_cast<long long>(ddpStoppedTotalMs() / 1000LL),
                           ddp_was_stopped_ ? 1 : 0,
                           static_cast<unsigned long long>(breadcrumb_writes_));
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) {
        return;
    }
    const std::string last_run = config_.data_dir + "/last_run.txt";
    if (durable) {
        writeFileAtomic(last_run, reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n));
    } else {
        writeFileAtomicNoSync(last_run, reinterpret_cast<const uint8_t*>(buf),
                              static_cast<size_t>(n));
    }
}

bool CarPlayDaemon::ensureVideoStarted() {
    if (!config_.enable_video) {
        return false;
    }
    if (video_running_ && video_.isStarted()) {
        return true;
    }
    if (!video_.init(config_.video_config)) {
        CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: EvoVideo init unavailable (continuing without hardware surface)");
        video_running_ = false;
        return false;
    }
    if (!video_.start()) {
        CARPLAY_LOG_WARN("daemon", "CarPlayDaemon: EvoVideo start unavailable (continuing without hardware surface)");
        video_.stop();
        video_running_ = false;
        return false;
    }
    video_running_ = true;
    return true;
}

bool CarPlayDaemon::peerProjectionOnScreen(int64_t now_ms) {
    if (config_.peer_state_file.empty()) {
        return false;
    }
    if (now_ms - peer_check_ms_ < 250 && peer_check_ms_ >= 0) {
        return peer_on_screen_;
    }
    peer_check_ms_ = now_ms;
    const ServiceState peer = readServiceStateFile(config_.peer_state_file.c_str(), NULL);
    const bool busy = (peer.pid > 1 && peer.onScreen());
    if (busy != peer_on_screen_) {
        peer_on_screen_ = busy;
        CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: peer projection (%s pid=%d) %s",
                         config_.peer_state_file.c_str(), peer.pid,
                         busy ? "active on screen; yielding" : "left screen");
    }
    return peer_on_screen_;
}

void CarPlayDaemon::activateSessionFocus() {
    if (session_focus_initialized_) {
        return;
    }
    session_focus_initialized_ = true;
    ensureVideoStarted();
    media_press_.cancel();
    if (!config_.media_recall_file.empty()) {
        removeFile(config_.media_recall_file);
    }
    focus_ = !await_show_;
    asking_ = await_show_;
    if (server_ != NULL) {
        server_->setNightMode(night_mode_);
    }
    stepVisibility();
}

// ---- session::SessionListener ----

void CarPlayDaemon::onSessionActive(session::Session& /*session*/) {
    connectivity_.onAirPlaySessionStarted();
    video_.setFramePacingMs(connectivity_.activeTransport() == kActiveWireless
                                ? config_.wireless_frame_pacing_ms
                                : 0U);
    activateSessionFocus();
}

void CarPlayDaemon::onDeviceInfo(session::Session& /*session*/, const session::DeviceInfo& info) {
    CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: device connected name=\"%s\" model=\"%s\"",
                     info.name.c_str(), info.model.c_str());
    connectivity_.onAirPlaySessionStarted();
    activateSessionFocus();
}

void CarPlayDaemon::onHostUiRequested(session::Session& /*session*/) {
    const int64_t now_ms = monotonicMillis();
    const int64_t press_ms =
        input_bridge_ != NULL ? static_cast<int64_t>(input_bridge_->lastPressMs()) : 0;
    if (!requestUiCounts(now_ms, stream_started_ms_, press_ms, config_.request_ui_settle_ms)) {
        CARPLAY_LOG_INFO("daemon", "requestUI ignored: no press before it and the screen stream %s "
                         "(%lld ms)",
                         stream_started_ms_ > 0 ? "has only just started" : "is not open",
                         static_cast<long long>(stream_started_ms_ > 0 ? now_ms - stream_started_ms_
                                                                       : 0));
        return;
    }
    CARPLAY_LOG_INFO("daemon", "CarPlay OEM icon tapped: returning to iDrive");
    focus_ = false;
    asking_ = false;
    peek_.hardKey();
    media_press_.cancel();
    if (!config_.media_recall_file.empty()) {
        removeFile(config_.media_recall_file);
    }
    if (!config_.app_key_file.empty()) {
        removeFile(config_.app_key_file);
    }
    stepVisibility();
}

bool callAnswered(const bplist::Value& modes) {
    const bplist::Value* states = modes.find("appStates");
    if (states == NULL || !states->isArray()) {
        return false;
    }
    bool phone_call = false;
    bool speech = false;
    for (size_t i = 0; i < states->asArray().size(); ++i) {
        const bplist::Value& state = states->asArray()[i];
        const bplist::Value* id = state.find("appStateID");
        const bplist::Value* entity = state.find("entity");
        if (id == NULL || !id->isInt() || entity == NULL || !entity->isInt() || entity->asInt() != 1) {
            continue;  // 1: the iPhone has it, 0: nobody
        }
        if (id->asInt() == 2) {
            phone_call = true;
        } else if (id->asInt() == 1) {
            const bplist::Value* mode = state.find("speechMode");
            speech = mode != NULL && mode->isInt() && mode->asInt() == 1;
        }
    }
    return phone_call && speech;
}

void CarPlayDaemon::onCommand(session::Session& /*session*/,
                              const std::string& type,
                              const bplist::Value& params) {
    // Note: "requestUI" is handled exclusively by onHostUiRequested() above.
    // Issue #12: who owns the screen, the speakers and a call, and whether the phone asks us to
    // drop its Bluetooth link. Logged; the call state also tells the wheel's telephone key what to do.
    if (type == "modesChanged") {
        if (input_bridge_ != NULL) {
            input_bridge_->setCallAnswered(callAnswered(params));
        }
        const std::string text = commandText(params);
        if (text != last_modes_text_) {
            last_modes_text_ = text;
            CARPLAY_LOG_INFO("airplay", "modesChanged %s", text.c_str());
        }
    } else if (type == "disableBluetooth") {
        CARPLAY_LOG_INFO("airplay", "disableBluetooth %s", commandText(params).c_str());
        // Our own wireless session has its iAP2 link on the same Bluetooth stack: not dropped there.
        // Once per session: the iPhone may say it again when Bluetooth has come back.
        if (config_.own_audio_source && config_.release_bt_music && !speakers_off_ &&
            !bt_music_asked_ && connectivity_.activeTransport() != kActiveWireless) {
            bt_music_asked_ = true;
            bt_music_.release();
        }
    }
}

// Visit 9b: Session close reasons and every RTSP request/response were dropped (empty default).
void CarPlayDaemon::onDebugLog(const std::string& message) {
    static const char kRtspPrefix[] = "airplay rtsp ";
    if (message.compare(0, sizeof(kRtspPrefix) - 1U, kRtspPrefix) == 0 ||
        message == "airplay control encryption enabled") {
        CARPLAY_LOG_INFO("airplay", "%s", message.c_str());
    } else {
        CARPLAY_LOG_WARN("airplay", "%s", message.c_str());
    }
}

void CarPlayDaemon::onSessionEnded(session::Session& /*session*/) {
    connectivity_.onAirPlaySessionEnded();
    route_guidance_.reset();
    kombi_hud_.onSessionEnded();
    kombi_eth_.onSessionEnded();
    session_focus_initialized_ = false;
    bt_music_asked_ = false;
    last_modes_text_.clear();
    stream_started_ms_ = 0;
    last_keyframe_req_ms_ = 0;
    mic_.stopCapture();
    audio_sink_.stopAll();
    if (input_bridge_ != NULL) {
        input_bridge_->onSessionEnded();
    }
    if (video_running_) {
        video_.stop();
        video_running_ = false;
    }
    video_stopped_at_ms_ = 0;
    focus_ = false;
    asking_ = false;
    media_press_.cancel();
    if (!config_.media_recall_file.empty()) {
        removeFile(config_.media_recall_file);
    }
    if (ddp_was_stopped_) {
        recordDdpNeedsReboot("session_ended");
    }
    stepVisibility();
}

// ---- MediaSink (delegated from EvoAudioMediaSink) ----

void CarPlayDaemon::onScreenStreamActive(int32_t type, bool active) {
    if (type == info::kStreamTypeAltScreen) {
        CARPLAY_LOG_INFO("cluster-map", "the phone %s its cluster screen", active ? "opened" : "closed");
        if (!active) {
            cluster_decoder_.onClosed();
        }
        return;
    }
    if (active) {
        activateSessionFocus();
        ensureVideoStarted();
        if (type == 110) {
            video_.setFramePacingMs(connectivity_.activeTransport() == kActiveWireless
                                        ? config_.wireless_frame_pacing_ms
                                        : 0U);
            stream_started_ms_ = monotonicMillis();
            last_keyframe_req_ms_ = 0;
            video_stopped_at_ms_ = 0;
        }
    } else if (type == 110) {
        stream_started_ms_ = 0;
        last_keyframe_req_ms_ = 0;
        video_stopped_at_ms_ = monotonicMillis();
        if (video_running_ && hasActiveSession()) {
            // Dongles and iOS close and reopen the screen stream shortly after connecting. The
            // decoder takes 2-3 s to set up again, so it stays with the last picture on screen;
            // stepVisibility() stops it when the stream does not return.
            CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: screen stream closed by the phone; keeping the picture");
            stepVisibility();
            return;
        }
    }
    video_sink_.onScreenStreamActive(type, active);
    if (type == 110 && !active) {
        video_running_ = false;
    }
    stepVisibility();
}

void CarPlayDaemon::onVideoConfig(int32_t type,
                                  stream::VideoCodecType codec,
                                  const uint8_t* annexb_data,
                                  size_t annexb_len,
                                  const uint8_t* raw_config,
                                  size_t raw_len,
                                  float width_px,
                                  float height_px) {
    if (type == info::kStreamTypeAltScreen) {
        cluster_decoder_.onConfig(annexb_data, annexb_len);
        return;
    }
    video_sink_.onVideoConfig(type, codec, annexb_data, annexb_len,
                              raw_config, raw_len, width_px, height_px);
}

void CarPlayDaemon::onVideoFrame(int32_t type,
                                 const uint8_t* annexb_data,
                                 size_t len,
                                 uint64_t sender_nanos,
                                 int64_t arrival_mono_nanos) {
    if (type == info::kStreamTypeAltScreen) {
        cluster_decoder_.onFrame(annexb_data, len);
        return;
    }
    const bool was_ready = video_.isReady();
    const VideoFrameFate fate =
        video_.onVideoFrameDetailed(type, annexb_data, len, sender_nanos, arrival_mono_nanos);
    if (!was_ready && video_.isReady()) {
        stepVisibility();
    }
    if (type != 110 || server_ == NULL || !server_->hasActiveSession()) {
        return;
    }
    const int64_t now_ms = monotonicMillis();
    if (fate == kFrameStalled) {
        CARPLAY_LOG_ERROR("daemon", "CarPlayDaemon: hardware video decoder stalled; restarting decoder");
        video_.stop();
        video_running_ = false;
        if (ensureVideoStarted()) {
            stream_started_ms_ = now_ms;
            last_keyframe_req_ms_ = now_ms;
            stepVisibility();
            server_->requestKeyFrame(110);
        } else {
            server_->closeActiveSession("video decoder stalled and failed to restart");
        }
    } else if (fate == kFrameLost && stream_started_ms_ > 0 &&
               now_ms - stream_started_ms_ >= 5000 &&
               (last_keyframe_req_ms_ == 0 || now_ms - last_keyframe_req_ms_ >= 10000)) {
        last_keyframe_req_ms_ = now_ms;
        CARPLAY_LOG_INFO("daemon", "CarPlayDaemon: video frame dropped; requesting fresh keyframe");
        server_->requestKeyFrame(110);
    }
}

void CarPlayDaemon::onIapMessage(const uint8_t* data, size_t len) {
    connectivity_.onAirPlayIapMessage(data, len);
    if (config_.kombi_config.enabled && data != NULL && len > 0U) {
        if (route_guidance_.feedCsmBytes(data, len)) {
            guidance_seen_ = true;
            guidance_watch_.onMessage(reactor_.now() / 1000000LL, true);
            const iap2::RouteGuidanceSnapshot& snap = route_guidance_.snapshot();
            CARPLAY_LOG_INFO("kombi",
                             "route guidance (airplay): active=%d dir=%d dist='%s' unit='%s' street='%s'",
                             snap.active ? 1 : 0,
                             static_cast<int>(snap.direction),
                             snap.distance.c_str(),
                             snap.unit.c_str(),
                             snap.street.c_str());
            kombi_hud_.updateGuidance(snap);
            kombi_eth_.updateGuidance(snap);
        }
    }
}

// ---- EvoInputListener ----

void CarPlayDaemon::onUiKey(CcsKey key, bool pressed, const char* name) {
    const int64_t now_mono_ms = monotonicMillis();
    const uint32_t now_ms = static_cast<uint32_t>(now_mono_ms);
    const bool active = hasActiveSession();
    const bool video_grace =
        (video_stopped_at_ms_ > 0 && now_mono_ms - video_stopped_at_ms_ < kStreamRestartMs);
    const bool video_ok =
        !config_.enable_video || video_running_ || splash_.visible() || video_grace;
    const bool peer_busy = peerProjectionOnScreen(now_mono_ms);
    const bool on_screen = active && focus_ && !reverse_gear_ && !pdc_active_ && !peer_busy && video_ok;

    if (key == kCcsKeyMedia) {
        const bool allowed = !asking_ && !stopping_ && !peer_busy &&
                             mediaRecallAllowed(active, on_screen, stopping_, in_call_, reverse_gear_);
        if (pressed) {
            media_press_.feed(0U, now_ms, allowed);
        }
        if (media_press_.feed(pressed ? 1U : 0U, now_ms, allowed)) {
            if (!config_.media_recall_file.empty()) {
                recall_pending_ =
                    writeMediaRecall(config_.media_recall_file.c_str(), daemonPid(), now_ms);
                recall_since_ms_ = now_ms;
            }
        }
    }

    if (!pressed || !on_screen) {
        return;
    }

    // Keys that leave CarPlay and return the screen to iDrive (MENU, OPTIONS, or COM during a native call).
    // MAP stays in CarPlay alongside NAV (matching OEM BMW CarPlay and EntryNav2-AA 0.13.0-rc.1 #1).
    const bool is_leave_key =
        config_.menu_exits_to_idrive &&
        (key == kCcsKeyMenu || key == kCcsKeyOption ||
         (key == kCcsKeyCom && in_call_));
    if (is_leave_key) {
        writeAppKeyFile(contract::kHardKeyFile, name ? name : "KEY");
        if (peek_.hardKey()) {
            focus_ = false;
            asking_ = false;
            media_press_.cancel();
            if (!config_.media_recall_file.empty()) {
                removeFile(config_.media_recall_file);
            }
            if (!config_.app_key_file.empty()) {
                removeFile(config_.app_key_file);
            }
            stepVisibility();
        }
        return;
    }

    // Keys that stay in CarPlay and notify the HMI plugin to keep iDrive on blank state 13 underneath.
    const bool is_app_key =
        key == kCcsKeyBack || key == kCcsKeyLeft || key == kCcsKeyMedia ||
        key == kCcsKeyNav || key == kCcsKeyMap || (key == kCcsKeyCom && !in_call_);
    if (is_app_key && !config_.app_key_file.empty()) {
        writeAppKeyFile(config_.app_key_file.c_str(), name ? name : "KEY");
    }
}

void CarPlayDaemon::onTelephoneKey() {
    writeAppKeyFile(contract::kTelKeyFile, "TEL");
}

void CarPlayDaemon::appKeyThunk(CcsKey /*key*/, bool keep_carplay, const char* name, void* user) {
    CarPlayDaemon* self = static_cast<CarPlayDaemon*>(user);
    if (self == NULL || self->config_.app_key_file.empty()) {
        return;
    }
    if (keep_carplay) {
        writeAppKeyFile(self->config_.app_key_file.c_str(), name != NULL ? name : "KEY");
    } else if (self->config_.menu_exits_to_idrive) {
        removeFile(self->config_.app_key_file);
    }
}

void CarPlayDaemon::onVolumeStep(unsigned /*steps*/, uint8_t /*direction*/) {
    const uint32_t now_ms = static_cast<uint32_t>(monotonicMillis());
    volume_state_.volumeKey(now_ms);
    if (peek_.volumeKey(now_ms, pill_.ready())) {
        stepVisibility();
    }
}

void CarPlayDaemon::onVolumeLevel(const VolumeLevel& level) {
    const uint32_t now_ms = static_cast<uint32_t>(monotonicMillis());
    const bool ready = pill_.ready();
    audio_sink_.noteCarVolume(level.min == 0U, level.value, level.max);
    const VolumeState::Shown s = volume_state_.level(level, now_ms);
    if (s.show && peek_.volumeLevel(ready) && picture_shown_) {
        pill_.show(s.level.value, s.level.min, s.level.max);
        if (picture_opacity_ < 1.0f) {
            stepVisibility();
        }
    }
}

void CarPlayDaemon::onAudioButton() {
    const uint32_t now_ms = static_cast<uint32_t>(monotonicMillis());
    const VolumeState::Shown s = volume_state_.audioButton(now_ms);
    if (s.show && peek_.volumeLevel(pill_.ready()) && picture_shown_) {
        pill_.show(s.level.value, s.level.min, s.level.max);
        if (picture_opacity_ < 1.0f) {
            stepVisibility();
        }
    }
}

void CarPlayDaemon::onConnectivityStateChanged(ConnectivityState /*old_state*/,
                                               ConnectivityState /*new_state*/,
                                               ActiveTransportMode /*mode*/) {
    if (started_ && !stopping_) {
        stepVisibility();
    }
}

void CarPlayDaemon::onConnectivityError(const std::string& /*reason*/) {
    if (started_ && !stopping_) {
        stepVisibility();
    }
}

/// What the phone sent, field by field: at most kBurst lines in each kWindowMs. Maneuvers (0x5202)
/// come only once each and decide the picture, so they may go on to kManeuverBurst.
void CarPlayDaemon::logGuidanceFrame(const iap2::Frame& frame, bool changed) {
    static const int64_t kWindowMs = 10000;
    static const unsigned kBurst = 6U;
    static const unsigned kManeuverBurst = 24U;
    const int64_t now_ms = monotonicMillis();
    if (guidance_log_window_ms_ < 0 || now_ms - guidance_log_window_ms_ >= kWindowMs) {
        if (guidance_log_skipped_ > 0U) {
            CARPLAY_LOG_INFO("kombi", "iap2 guidance: %u more messages not logged",
                             guidance_log_skipped_);
        }
        guidance_log_window_ms_ = now_ms;
        guidance_log_lines_ = 0U;
        guidance_log_skipped_ = 0U;
    }
    const bool maneuver = frame.message_id == iap2::msg::kRouteGuidanceManeuverUpdate;
    if (guidance_log_lines_ >= (maneuver ? kManeuverBurst : kBurst)) {
        ++guidance_log_skipped_;
        return;
    }
    ++guidance_log_lines_;
    CARPLAY_LOG_INFO("kombi", "iap2 guidance: %s -> maneuver %u%s, %s",
                     iap2::RouteGuidanceTracker::describeFrame(frame).c_str(),
                     static_cast<unsigned>(route_guidance_.snapshot().active_maneuver_index),
                     route_guidance_.snapshot().maneuver_known ? "" : " (no data)",
                     changed ? "changed" : "no change");
}

void CarPlayDaemon::onIap2Frame(const iap2::Frame& frame) {
    if (frame.message_id == iap2::msg::kNowPlayingUpdate) {
        std::string line;
        if (now_playing_log_.feed(frame, line)) {
            CARPLAY_LOG_INFO("iap2", "%s", line.c_str());
        }
    }
    if (!config_.kombi_config.enabled) {
        return;
    }
    const bool guidance = frame.message_id == iap2::msg::kRouteGuidanceUpdate ||
                          frame.message_id == iap2::msg::kRouteGuidanceManeuverUpdate ||
                          frame.message_id == iap2::msg::kStopRouteGuidanceUpdates;
    kombi_hud_.noteIap2Message(guidance);
    const bool redraw = guidance_watch_.onMessage(reactor_.now() / 1000000LL, guidance);
    if (redraw) {
        CARPLAY_LOG_INFO("kombi", "route guidance is back after the phone was silent");
    }
    if (guidance) {
        if (!guidance_seen_) {
            guidance_seen_ = true;
            CARPLAY_LOG_INFO("kombi", "first route guidance message, after %u repeated subscriptions",
                             guidance_asks_);
        }
        const bool changed = route_guidance_.feedFrame(frame);
        logGuidanceFrame(frame, changed);
        if (changed || redraw) {
            const iap2::RouteGuidanceSnapshot& snap = route_guidance_.snapshot();
            CARPLAY_LOG_INFO("kombi",
                             "route guidance (iap2 0x%04x): active=%d dir=%d dist='%s' unit='%s' street='%s'",
                             static_cast<unsigned>(frame.message_id),
                             snap.active ? 1 : 0,
                             static_cast<int>(snap.direction),
                             snap.distance.c_str(),
                             snap.unit.c_str(),
                             snap.street.c_str());
            kombi_hud_.updateGuidance(snap);
            kombi_eth_.updateGuidance(snap);
        }
    }
}

}  // namespace platform
}  // namespace carplay
