#ifndef CARPLAY_PLATFORM_AUDIO_ROUTE_HPP
#define CARPLAY_PLATFORM_AUDIO_ROUTE_HPP

// BMW HU_ENTRYNAV2 OEM CarPlay audio routes, requested from vMOST ConnectionMaster (v0.1.0-alpha.9).
//
// Writing PCM into an ALSA dshare slot ("entertainment", "carplay_alt") is only audible once the
// car's audio manager has connected that TDM slot to the Dirana amplifier. BMW's own CARPLAY asks
// for it on vMOST:
//   ConnectionMaster (FBlock 0x03, instance 0x00)
//     0x053 BuildHighSyncConnection   StartResultAck (OpType 6) [sender handle u16 BE][route u16 BE]
//     0x054 RemoveHighSyncConnection  same payload
//   The car answers ProcessingAck (0xA) roughly once a second, then ResultAck (0xD) or an error
//   (Error 0x9 / ErrorAck 0xF). Replies are matched by FBlock/instance/function and the echoed
//   handle (ours: 0xA5nn, apart from BMW CARPLAY's 0xC3nn).
//   Route 0x315: CarPlay main media -> pcm.entertainment (unselects BT audio so `auxbt` releases
//                the 01ch slot, routes to the speakers, binds the volume knob).
//   Route 0x31A: CarPlay alternate audio (prompts) -> pcm.carplay_alt (ducks the radio).
// Reference: CallMeLewis/AA-EntryNav platform/audio_route.{hpp,cpp} (verified on an F-series car,
// 14 Nov 2026). Visit 10 showed that opening ALSA "entertainment" without the route is silent.
//
// libvmostclient keeps one connection per process and carplayd's own belongs to EvoKnob, so every
// request runs in a short helper process: `carplayd --audio-route build|remove <hex>`
// (audioRouteHelperMain), spawned without a shell through runCommand() with a hard timeout.
// AudioRouteManager serialises those requests on one worker thread, in the order they were made,
// so a remove never overtakes the build before it.

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/platform/thread.hpp"
#include "carplay/platform/vmost_client.hpp"

namespace carplay {
namespace platform {

static const uint16_t kAudioRouteMedia = 0x315U;  // CarPlay main media -> pcm.entertainment
static const uint16_t kAudioRouteAlt = 0x31AU;    // CarPlay alt audio  -> pcm.carplay_alt
static const uint8_t kConnectionMasterFblock = 0x03U;
static const uint8_t kConnectionMasterInst = 0x00U;
static const uint16_t kFktBuildHighSyncConnection = 0x053U;
static const uint16_t kFktRemoveHighSyncConnection = 0x054U;
static const uint16_t kAudioRouteHandleBase = 0xA500U;

/// Helper wait for the car's final answer (ms). The car answers within a few seconds.
static const uint32_t kAudioRouteBuildWaitMs = 12000U;
static const uint32_t kAudioRouteRemoveWaitMs = 6000U;
/// Subprocess wall-clock bound = helper wait + this margin (load, connect, register).
static const uint32_t kAudioRouteHelperMarginMs = 3000U;

/// Helper process exit codes (`carplayd --audio-route ...`).
enum AudioRouteExit {
    kAudioRouteExitGranted = 0,      // ResultAck
    kAudioRouteExitBadArgs = 2,      // verb/route invalid
    kAudioRouteExitRefused = 3,      // Error / ErrorAck
    kAudioRouteExitNoAnswer = 4,     // no final answer within the wait
    kAudioRouteExitUnavailable = 5   // vmostd/libvmostclient missing, connect/register/send refused
};

enum AudioRouteResult {
    kAudioRouteGranted = 0,
    kAudioRouteRefused,
    kAudioRouteNoAnswer,
    kAudioRouteUnavailable,
    kAudioRouteHelperFailed  // spawn error, timeout, signal, bad args, unknown exit code
};

const char* audioRouteResultName(AudioRouteResult r);

/// `[handle u16 BE][route u16 BE]`.
void buildAudioRoutePayload(uint8_t out[4], uint16_t handle, uint16_t route);

/// Parses a route number in hex ("315", "0x31a"): 1..0xffff. False leaves `route` untouched.
bool parseAudioRouteHex(const char* text, uint16_t& route);

/// Reply matcher for one Build/Remove request (pure; driven from the vMOST callback).
struct AudioRouteExchange {
    uint16_t fkt;
    uint16_t handle;
    int answer;           // final OpType (0xD ResultAck, 0x9 ErrorAck, 0xF Error), -1 while pending
    unsigned processing;  // ProcessingAck count
    unsigned ignored;     // messages for other FBlocks / handles
    std::vector<uint8_t> answer_data;  // raw payload of the final answer (<= kMaxAnswerBytes)

    static const size_t kMaxAnswerBytes = 32U;

    AudioRouteExchange(bool build, uint16_t h)
        : fkt(build ? kFktBuildHighSyncConnection : kFktRemoveHighSyncConnection),
          handle(h),
          answer(-1),
          processing(0U),
          ignored(0U),
          answer_data() {}

    /// Returns true if the message belonged to this exchange.
    bool onMessage(const VmostMsgView& v);
    bool done() const { return answer >= 0; }
    bool granted() const { return answer == static_cast<int>(kMostOpResultAck); }
};

/// Visit 11: the car answered BuildHighSyncConnection 0x315 with OpType 0x9 but the payload was
/// never logged. Formats a final Error / ErrorAck answer of a ConnectionMaster request as
/// "payload <hex> (SenderHandle 0x....; ErrorCode 0x.. <MOST name>; ErrorInfo <hex|none>)".
/// The ErrorAck / Error payload is [SenderHandle u16 BE][ErrorCode u8][ErrorInfo...] (both carry
/// the handle here, because the request was an Ack operation). Short payloads are reported as
/// such instead of being decoded.
std::string formatAudioRouteErrorReply(const uint8_t* data, size_t len);

/// Runs one vMOST exchange in this process with `client` (already configured; load() is called
/// here). Appends human-readable lines to `log_out`. Linux only (Windows: unavailable).
AudioRouteResult runAudioRouteExchange(VmostClient& client,
                                       bool build,
                                       uint16_t route,
                                       uint16_t handle,
                                       uint32_t wait_ms,
                                       std::string& log_out);

/// Entry point of the helper process: `carplayd --audio-route build|remove <hex>`. Prints its
/// lines on stdout and returns an AudioRouteExit code. `client` NULL = the real libvmostclient.
int audioRouteHelperMain(const char* verb, const char* route_hex, VmostClient* client = NULL);

/// Strategy that performs one request (the helper subprocess on the car, a mock in tests).
class AudioRouteRunner {
public:
    virtual ~AudioRouteRunner() {}
    /// Blocking. `detail` receives diagnostic lines for the log.
    virtual AudioRouteResult run(bool build, uint16_t route, std::string& detail) = 0;
};

/// Spawns `<executable> --audio-route build|remove <hex>` through runCommand() (no shell),
/// bounded to the helper wait + kAudioRouteHelperMarginMs. Empty executable = /proc/self/exe,
/// which must be named carplayd* (any other binary is refused, so a host test runner never
/// re-executes itself).
class SubprocessAudioRouteRunner : public AudioRouteRunner {
public:
    explicit SubprocessAudioRouteRunner(const std::string& executable = std::string());
    virtual AudioRouteResult run(bool build, uint16_t route, std::string& detail);
    /// Maps a helper exit code to a result.
    static AudioRouteResult resultForExit(int exit_code);

private:
    std::string executable_;
};

/// Route lifecycle as seen by the manager.
enum AudioRouteState {
    kRouteIdle = 0,   // never asked, or given back
    kRouteBuilding,   // build queued or running
    kRouteHeld,       // the car answered ResultAck
    kRouteRefused,    // the car refused (Error/ErrorAck)
    kRouteFailed,     // no answer / helper failed / vMOST unavailable
    kRouteRemoving    // remove queued or running
};

const char* audioRouteStateName(AudioRouteState s);

/// Serialises Build/Remove requests on a worker thread. Thread-safe; acquire()/release() never
/// block on vMOST. A route counts as "asked" from acquire() until release(): asked routes are
/// always given back (even when the build timed out, as the car may have built it late), and an
/// asked route is not re-requested until released.
class AudioRouteManager {
public:
    struct Stats {
        unsigned builds;
        unsigned removes;
        unsigned granted;
        unsigned refused;
        unsigned failed;
        unsigned cancelled;  // build+remove pairs dropped before the build ran

        Stats() : builds(0U), removes(0U), granted(0U), refused(0U), failed(0U), cancelled(0U) {}
    };

    /// `runner` NULL = SubprocessAudioRouteRunner(/proc/self/exe). Non-owning otherwise.
    explicit AudioRouteManager(AudioRouteRunner* runner = NULL);
    ~AudioRouteManager();

    bool start();
    bool running() const;

    /// Asks for `route` (async build) unless it is already asked.
    void acquire(uint16_t route);
    /// Gives `route` back (async remove) if it was asked. A build still queued is cancelled.
    void release(uint16_t route);
    /// release() for every asked route.
    void releaseAll();
    /// releaseAll(), then waits up to `timeout_ms` for the queue to drain and joins the worker.
    /// Returns false if work was still running at the deadline (the worker is then joined anyway
    /// once its bounded subprocess ends).
    bool shutdown(uint32_t timeout_ms);

    bool isAsked(uint16_t route) const;
    AudioRouteState state(uint16_t route) const;
    /// Asked routes, for the log.
    std::vector<uint16_t> askedRoutes() const;
    Stats stats() const;
    /// Blocks until no request is queued or running, or `timeout_ms` elapses (tests).
    bool waitIdle(uint32_t timeout_ms) const;

private:
    AudioRouteManager(const AudioRouteManager&) = delete;
    AudioRouteManager& operator=(const AudioRouteManager&) = delete;

    struct Impl;
    Impl* impl_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_AUDIO_ROUTE_HPP
