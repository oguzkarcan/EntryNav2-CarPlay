#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>
#endif

#include "carplay/platform/evo_audio.hpp"

#include <string.h>

#include <algorithm>
#include <string>
#include <vector>

#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/thread.hpp"

namespace carplay {
namespace platform {

namespace {

static const char* const kTag = "evo_audio";
static const int32_t kUnityGainQ15 = 32768;

std::string toLowerAscii(const std::string& s) {
    std::string out(s);
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i] >= 'A' && out[i] <= 'Z') {
            out[i] = static_cast<char>(out[i] - 'A' + 'a');
        }
    }
    return out;
}

enum StreamRole {
    kRoleMedia = 0,
    kRoleAlt = 1,
    kRoleTelephony = 2
};

StreamRole classifyStreamRole(const AudioStreamId& id) {
    if (id.type == audio::kStreamTypeAltAudio) {
        return kRoleAlt;
    }
    const std::string lower = toLowerAscii(id.audio_type);
    if (lower == "telephony" || lower == "speechrecognition") {
        return kRoleTelephony;
    }
    return kRoleMedia;
}

#ifndef _WIN32
template <typename Fn>
bool resolveSymbol(void* lib, const char* name, Fn& out, std::string& error_out) {
    typedef char CheckFnSize[sizeof(Fn) == sizeof(void*) ? 1 : -1];
    (void)sizeof(CheckFnSize);
    (void)dlerror();
    void* sym = dlsym(lib, name);
    const char* err = dlerror();
    if (sym == NULL || err != NULL) {
        error_out = std::string("missing ALSA symbol ") + name +
                    (err != NULL ? (std::string(": ") + err) : std::string());
        out = NULL;
        return false;
    }
    memcpy(&out, &sym, sizeof(out));
    return true;
}
#endif

// Portable mutex + condition variable pair (pthread on POSIX, Win32 CRITICAL_SECTION +
// CONDITION_VARIABLE on Windows).
struct SyncLockCond {
#ifdef _WIN32
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    SyncLockCond() {
        InitializeCriticalSection(&cs);
        InitializeConditionVariable(&cv);
    }
    ~SyncLockCond() { DeleteCriticalSection(&cs); }
    void lock() { EnterCriticalSection(&cs); }
    void unlock() { LeaveCriticalSection(&cs); }
    void wait() { SleepConditionVariableCS(&cv, &cs, INFINITE); }
    void waitMs(uint32_t ms) { SleepConditionVariableCS(&cv, &cs, ms); }
    void signal() { WakeConditionVariable(&cv); }
    void broadcast() { WakeAllConditionVariable(&cv); }
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
    SyncLockCond() {
        pthread_mutex_init(&mu, NULL);
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
#ifdef __linux__
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
        pthread_cond_init(&cv, &attr);
        pthread_condattr_destroy(&attr);
    }
    ~SyncLockCond() {
        pthread_cond_destroy(&cv);
        pthread_mutex_destroy(&mu);
    }
    void lock() { pthread_mutex_lock(&mu); }
    void unlock() { pthread_mutex_unlock(&mu); }
    void wait() { pthread_cond_wait(&cv, &mu); }
    void waitMs(uint32_t ms) {
        struct timespec ts;
#ifdef __linux__
        clock_gettime(CLOCK_MONOTONIC, &ts);
#else
        clock_gettime(CLOCK_REALTIME, &ts);
#endif
        ts.tv_sec += static_cast<time_t>(ms / 1000U);
        ts.tv_nsec += static_cast<long>(ms % 1000U) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&cv, &mu, &ts);
    }
    void signal() { pthread_cond_signal(&cv); }
    void broadcast() { pthread_cond_broadcast(&cv); }
#endif

private:
    SyncLockCond(const SyncLockCond&) = delete;
    SyncLockCond& operator=(const SyncLockCond&) = delete;
};

struct ScopedSyncLock {
    explicit ScopedSyncLock(SyncLockCond& s) : s_(s) { s_.lock(); }
    ~ScopedSyncLock() { s_.unlock(); }

private:
    ScopedSyncLock(const ScopedSyncLock&) = delete;
    ScopedSyncLock& operator=(const ScopedSyncLock&) = delete;
    SyncLockCond& s_;
};

// Bounded frame-aligned ring buffer for interleaved int16 PCM samples.
struct PcmRingBuffer {
    std::vector<int16_t> buf;
    size_t head;
    size_t count;

    PcmRingBuffer() : head(0), count(0) {}

    void reset(size_t capacity_samples) {
        buf.assign(capacity_samples, 0);
        head = 0;
        count = 0;
    }

    void clear() {
        head = 0;
        count = 0;
    }

    bool empty() const { return count == 0; }

    // Drops oldest whole frames on overflow; returns number of dropped frames.
    size_t pushFrames(const int16_t* samples, size_t frame_count, unsigned int channels) {
        if (samples == NULL || frame_count == 0 || channels == 0 || buf.empty()) {
            return 0;
        }
        const size_t cap = buf.size();
        const size_t cap_frames = cap / channels;
        if (cap_frames == 0) {
            return frame_count;
        }
        size_t dropped_frames = 0;
        size_t to_write_frames = frame_count;
        const int16_t* src = samples;
        if (to_write_frames > cap_frames) {
            dropped_frames += (to_write_frames - cap_frames);
            src += (to_write_frames - cap_frames) * channels;
            to_write_frames = cap_frames;
        }
        const size_t incoming_samples = to_write_frames * channels;
        const size_t max_usable_samples = cap_frames * channels;
        if (count + incoming_samples > max_usable_samples) {
            const size_t need_drop_samples = (count + incoming_samples) - max_usable_samples;
            const size_t drop_frames = (need_drop_samples + channels - 1U) / channels;
            const size_t drop_samples = drop_frames * channels;
            if (drop_samples >= count) {
                dropped_frames += count / channels;
                head = 0;
                count = 0;
            } else {
                dropped_frames += drop_frames;
                head = (head + drop_samples) % cap;
                count -= drop_samples;
            }
        }
        const size_t tail = (head + count) % cap;
        size_t first = cap - tail;
        if (first > incoming_samples) {
            first = incoming_samples;
        }
        memcpy(&buf[tail], src, first * sizeof(int16_t));
        if (incoming_samples > first) {
            memcpy(&buf[0], src + first, (incoming_samples - first) * sizeof(int16_t));
        }
        count += incoming_samples;
        return dropped_frames;
    }

    size_t popFrames(size_t max_frames, unsigned int channels, std::vector<int16_t>& out) {
        out.clear();
        if (channels == 0 || count < channels || max_frames == 0) {
            return 0;
        }
        const size_t avail_frames = count / channels;
        const size_t take_frames = (max_frames < avail_frames) ? max_frames : avail_frames;
        const size_t take_samples = take_frames * channels;
        const size_t cap = buf.size();
        out.resize(take_samples);
        size_t first = cap - head;
        if (first > take_samples) {
            first = take_samples;
        }
        memcpy(&out[0], &buf[head], first * sizeof(int16_t));
        if (take_samples > first) {
            memcpy(&out[first], &buf[0], (take_samples - first) * sizeof(int16_t));
        }
        head = (head + take_samples) % cap;
        count -= take_samples;
        return take_frames;
    }
};

}  // namespace

// =================================================================================================
// AlsaApi / AlsaLoader
// =================================================================================================

AlsaApi::AlsaApi()
    : snd_pcm_open(NULL),
      snd_pcm_set_params(NULL),
      snd_pcm_writei(NULL),
      snd_pcm_readi(NULL),
      snd_pcm_recover(NULL),
      snd_pcm_prepare(NULL),
      snd_pcm_drop(NULL),
      snd_pcm_drain(NULL),
      snd_pcm_close(NULL),
      snd_strerror(NULL) {}

bool AlsaApi::isCompletePlayback() const {
    return snd_pcm_open != NULL && snd_pcm_set_params != NULL && snd_pcm_writei != NULL &&
           snd_pcm_recover != NULL && snd_pcm_drop != NULL && snd_pcm_close != NULL &&
           snd_strerror != NULL;
}

bool AlsaApi::isCompleteCapture() const {
    return snd_pcm_open != NULL && snd_pcm_set_params != NULL && snd_pcm_readi != NULL &&
           snd_pcm_recover != NULL && snd_pcm_close != NULL && snd_strerror != NULL;
}

bool AlsaApi::isComplete() const {
    return isCompletePlayback() && isCompleteCapture() && snd_pcm_prepare != NULL &&
           snd_pcm_drain != NULL;
}

const char* const AlsaLoader::kDefaultLibrary = "libasound.so.2";

AlsaLoader::AlsaLoader() : lib_(NULL), loaded_(false) {}

AlsaLoader::~AlsaLoader() { unload(); }

bool AlsaLoader::load(const char* library_path, std::string* error_out) {
    unload();
    if (library_path == NULL || library_path[0] == '\0') {
        last_error_ = "empty ALSA library path";
        if (error_out != NULL) {
            *error_out = last_error_;
        }
        return false;
    }
#ifdef _WIN32
    (void)library_path;
    last_error_ = "ALSA is not supported on Windows";
    if (error_out != NULL) {
        *error_out = last_error_;
    }
    return false;
#else
    (void)dlerror();
    lib_ = dlopen(library_path, RTLD_NOW | RTLD_LOCAL);
    if (lib_ == NULL) {
        const char* err = dlerror();
        last_error_ = std::string("dlopen(") + library_path + ") failed" +
                      (err != NULL ? (std::string(": ") + err) : std::string());
        if (error_out != NULL) {
            *error_out = last_error_;
        }
        return false;
    }

    AlsaApi resolved;
    std::string sym_err;
    const bool ok =
        resolveSymbol(lib_, "snd_pcm_open", resolved.snd_pcm_open, sym_err) &&
        resolveSymbol(lib_, "snd_pcm_set_params", resolved.snd_pcm_set_params, sym_err) &&
        resolveSymbol(lib_, "snd_pcm_writei", resolved.snd_pcm_writei, sym_err) &&
        resolveSymbol(lib_, "snd_pcm_readi", resolved.snd_pcm_readi, sym_err) &&
        resolveSymbol(lib_, "snd_pcm_recover", resolved.snd_pcm_recover, sym_err) &&
        resolveSymbol(lib_, "snd_pcm_prepare", resolved.snd_pcm_prepare, sym_err) &&
        resolveSymbol(lib_, "snd_pcm_drop", resolved.snd_pcm_drop, sym_err) &&
        resolveSymbol(lib_, "snd_pcm_drain", resolved.snd_pcm_drain, sym_err) &&
        resolveSymbol(lib_, "snd_pcm_close", resolved.snd_pcm_close, sym_err) &&
        resolveSymbol(lib_, "snd_strerror", resolved.snd_strerror, sym_err);
    if (!ok) {
        dlclose(lib_);
        lib_ = NULL;
        last_error_ = sym_err;
        if (error_out != NULL) {
            *error_out = last_error_;
        }
        return false;
    }

    api_ = resolved;
    loaded_ = true;
    last_error_.clear();
    if (error_out != NULL) {
        error_out->clear();
    }
    return true;
#endif
}

void AlsaLoader::unload() {
#ifndef _WIN32
    if (lib_ != NULL) {
        dlclose(lib_);
        lib_ = NULL;
    }
#endif
    api_ = AlsaApi();
    loaded_ = false;
}

// =================================================================================================
// Config & Helpers
// =================================================================================================

EvoAudioConfig::EvoAudioConfig()
    : media_device("entertainment"),
      alt_device("carplay_alt"),
      telephony_device("tel_out1"),
      media_channels(2U),
      alt_channels(1U),
      telephony_channels(1U),
      latency_us(100000U),
      soft_resample(1),
      max_queue_ms(500U),
      duck_gain_q15(8192),
      duck_on_alt_stream(false),
      duck_ramp_ms(15U),
      conceal_packet_loss(false),
      media_fallback_devices(1U, std::string("plug:7ch")),
      alt_fallback_devices(),
      route_open_retry_ms(6000U),
      alt_route_hold_ms(2000U),
      media_route_hold_ms(0U) {}

std::string selectAlsaDevice(const AudioStreamId& id, const EvoAudioConfig& cfg) {
    switch (classifyStreamRole(id)) {
        case kRoleAlt:
            return cfg.alt_device;
        case kRoleTelephony:
            return cfg.telephony_device;
        case kRoleMedia:
        default:
            return cfg.media_device;
    }
}

unsigned int selectAlsaChannels(const AudioStreamId& id,
                                const audio::AudioFormat& format,
                                const EvoAudioConfig& cfg) {
    unsigned int configured = 0;
    switch (classifyStreamRole(id)) {
        case kRoleAlt:
            configured = cfg.alt_channels;
            break;
        case kRoleTelephony:
            configured = cfg.telephony_channels;
            break;
        case kRoleMedia:
        default:
            configured = cfg.media_channels;
            break;
    }
    if (configured > 0) {
        return configured;
    }
    return format.channels > 0 ? format.channels : 2U;
}

size_t adaptChannelsS16(const int16_t* samples,
                        size_t frame_count,
                        unsigned int src_channels,
                        unsigned int dst_channels,
                        std::vector<int16_t>& out) {
    out.clear();
    if (samples == NULL || frame_count == 0 || src_channels == 0 || dst_channels == 0) {
        return 0;
    }
    if (src_channels == dst_channels) {
        const size_t total = frame_count * src_channels;
        out.assign(samples, samples + total);
        return frame_count;
    }
    if (src_channels == 2U && dst_channels == 1U) {
        out.resize(frame_count);
        for (size_t i = 0; i < frame_count; ++i) {
            const int32_t l = samples[i * 2U];
            const int32_t r = samples[i * 2U + 1U];
            out[i] = static_cast<int16_t>((l + r) / 2);
        }
        return frame_count;
    }
    if (src_channels == 1U && dst_channels == 2U) {
        out.resize(frame_count * 2U);
        for (size_t i = 0; i < frame_count; ++i) {
            const int16_t m = samples[i];
            out[i * 2U] = m;
            out[i * 2U + 1U] = m;
        }
        return frame_count;
    }
    // Generic fallback for >2 channels: copy up to min(src, dst), zero-pad remaining channels.
    out.assign(frame_count * dst_channels, 0);
    const unsigned int copy_ch = (src_channels < dst_channels) ? src_channels : dst_channels;
    for (size_t f = 0; f < frame_count; ++f) {
        for (unsigned int c = 0; c < copy_ch; ++c) {
            out[f * dst_channels + c] = samples[f * src_channels + c];
        }
    }
    return frame_count;
}

void applyGainQ15S16(int16_t* samples, size_t sample_count, int32_t gain_q15) {
    if (samples == NULL || sample_count == 0 || gain_q15 == kUnityGainQ15) {
        return;
    }
    for (size_t i = 0; i < sample_count; ++i) {
        // 64-bit product: INT16_MIN * gain overflows int32 once |gain| > 65536.
        int64_t v = (static_cast<int64_t>(samples[i]) * gain_q15) / kUnityGainQ15;
        if (v > 32767) {
            v = 32767;
        } else if (v < -32768) {
            v = -32768;
        }
        samples[i] = static_cast<int16_t>(v);
    }
}

// =================================================================================================
// EvoAudioSink
// =================================================================================================

struct EvoAudioSink::Impl {
    enum EntryState {
        kNeedOpen = 0,
        kOpening,
        kOpen,
        kParked,
        kFailed
    };

    struct StreamEntry {
        AudioStreamId id;
        audio::AudioFormat format;
        StreamRole role;
        std::string device_name;
        unsigned int src_channels;
        unsigned int target_channels;
        unsigned int target_rate;
        EntryState state;
        bool closing;
        uint64_t start_seq;
        void* pcm;
        PcmRingBuffer ring;

        // alpha.9 vMOST route wait: primary PCM retries while the route is being built.
        int64_t retry_at_ms;        // 0 = open now
        int64_t route_deadline_ms;  // 0 = not started
        unsigned route_retries;

        // Per-stream ducking ramp state (accessed only by the worker thread after creation).
        int32_t duck_gain_cur_q15;
        int32_t ramp_start_q15;
        int32_t ramp_target_q15;
        size_t ramp_step;
        size_t ramp_total_frames;

        StreamEntry(const AudioStreamId& sid,
                    const audio::AudioFormat& fmt,
                    StreamRole r,
                    const std::string& dev,
                    unsigned int src_ch,
                    unsigned int dst_ch,
                    unsigned int rate,
                    size_t ring_samples,
                    uint64_t seq,
                    int32_t initial_gain_q15)
            : id(sid),
              format(fmt),
              role(r),
              device_name(dev),
              src_channels(src_ch),
              target_channels(dst_ch),
              target_rate(rate),
              state(kNeedOpen),
              closing(false),
              start_seq(seq),
              pcm(NULL),
              retry_at_ms(0),
              route_deadline_ms(0),
              route_retries(0U),
              duck_gain_cur_q15(initial_gain_q15),
              ramp_start_q15(initial_gain_q15),
              ramp_target_q15(initial_gain_q15),
              ramp_step(0U),
              ramp_total_frames(0U) {
            ring.reset(ring_samples);
        }

        void resetGain(int32_t gain_q15) {
            duck_gain_cur_q15 = gain_q15;
            ramp_start_q15 = gain_q15;
            ramp_target_q15 = gain_q15;
            ramp_step = 0U;
            ramp_total_frames = 0U;
        }
    };

    EvoAudioConfig config;
    AlsaLoader loader;
    AlsaApi api;
    bool has_injected_api;

    SyncLockCond sync;
    Thread worker;
    bool started;
    bool quit;
    bool ducked;
    size_t rr_cursor;
    uint64_t next_start_seq;
    std::vector<StreamEntry*> active_streams;
    std::vector<StreamEntry*> closing_streams;
    std::vector<void*> pending_close_pcms;
    Stats stats;

    // alpha.9 vMOST routes (non-owning; NULL = none).
    AudioRouteManager* routes;
    uint16_t media_route;
    uint16_t alt_route;
    int64_t route_release_at_ms[2];  // per kRoleMedia / kRoleAlt, 0 = none scheduled
    bool release_all_routes;         // stopAll(): give back every route after the closes

    explicit Impl(const EvoAudioConfig& cfg)
        : config(cfg),
          has_injected_api(false),
          started(false),
          quit(false),
          ducked(false),
          rr_cursor(0),
          next_start_seq(0),
          routes(NULL),
          media_route(0U),
          alt_route(0U),
          release_all_routes(false) {
        route_release_at_ms[0] = 0;
        route_release_at_ms[1] = 0;
    }

    uint16_t routeForRole(StreamRole role) const {
        if (routes == NULL) {
            return 0U;
        }
        if (role == kRoleMedia) {
            return media_route;
        }
        if (role == kRoleAlt) {
            return alt_route;
        }
        return 0U;
    }

    bool roleLiveLocked(StreamRole role) const {
        for (size_t i = 0; i < active_streams.size(); ++i) {
            const StreamEntry* e = active_streams[i];
            if (!e->closing && e->role == role && e->state != kFailed) {
                return true;
            }
        }
        return false;
    }

    // Decides which routes go back now (appended to `out`) and when the next one is due
    // (`next_due_ms`, 0 = none). A role with live streams keeps its route; the media route is kept
    // for the session unless media_route_hold_ms > 0.
    void reconcileRoutesLocked(int64_t now, std::vector<uint16_t>& out, int64_t& next_due_ms) {
        next_due_ms = 0;
        if (routes == NULL) {
            return;
        }
        for (int r = 0; r < 2; ++r) {
            const StreamRole role = (r == 0) ? kRoleMedia : kRoleAlt;
            const uint16_t route = routeForRole(role);
            if (route == 0U) {
                continue;
            }
            const uint32_t hold = (role == kRoleMedia) ? config.media_route_hold_ms
                                                       : config.alt_route_hold_ms;
            if (roleLiveLocked(role) || (role == kRoleMedia && hold == 0U) ||
                !routes->isAsked(route)) {
                route_release_at_ms[r] = 0;
                continue;
            }
            if (route_release_at_ms[r] == 0) {
                route_release_at_ms[r] = now + static_cast<int64_t>(hold);
            }
            if (now >= route_release_at_ms[r]) {
                route_release_at_ms[r] = 0;
                out.push_back(route);
            } else if (next_due_ms == 0 || route_release_at_ms[r] < next_due_ms) {
                next_due_ms = route_release_at_ms[r];
            }
        }
    }

    void releaseRoutes(const std::vector<uint16_t>& list, const char* why) {
        for (size_t i = 0; i < list.size(); ++i) {
            CARPLAY_LOG_INFO(kTag, "audio route: giving back vMOST route 0x%x (%s)",
                             static_cast<unsigned>(list[i]), why);
            routes->release(list[i]);
            ScopedSyncLock lock(sync);
            stats.route_releases += 1U;
        }
    }

    // Every route the sink can hold that the manager still counts as asked.
    void collectAskedRoutesLocked(std::vector<uint16_t>& out) {
        route_release_at_ms[0] = 0;
        route_release_at_ms[1] = 0;
        if (routes == NULL) {
            return;
        }
        const uint16_t list[2] = {media_route, alt_route};
        for (int i = 0; i < 2; ++i) {
            if (list[i] != 0U && routes->isAsked(list[i])) {
                out.push_back(list[i]);
            }
        }
    }

    ~Impl() {
        stop();
        // Clean up any entries created when worker was never started (or already joined).
        for (size_t i = 0; i < closing_streams.size(); ++i) {
            delete closing_streams[i];
        }
        closing_streams.clear();
        for (size_t i = 0; i < active_streams.size(); ++i) {
            delete active_streams[i];
        }
        active_streams.clear();
    }

    static void workerEntry(void* arg) { static_cast<Impl*>(arg)->workerLoop(); }

    bool start() {
        ScopedSyncLock lock(sync);
        if (started) {
            return true;
        }
        if (!has_injected_api) {
            std::string err;
            if (!loader.load(AlsaLoader::kDefaultLibrary, &err)) {
                CARPLAY_LOG_ERROR(kTag, "cannot load ALSA: %s", err.c_str());
                return false;
            }
            api = loader.api();
        }
        if (!api.isCompletePlayback()) {
            CARPLAY_LOG_ERROR(kTag, "ALSA playback API incomplete");
            return false;
        }
        quit = false;
        if (!worker.start(&Impl::workerEntry, this)) {
            CARPLAY_LOG_ERROR(kTag, "cannot start audio playback thread");
            return false;
        }
        started = true;
        return true;
    }

    void stop() {
        {
            ScopedSyncLock lock(sync);
            if (!started) {
                return;
            }
            quit = true;
            moveAllToClosingLocked();
            sync.broadcast();
        }
        worker.join();
        std::vector<uint16_t> give_back;
        {
            ScopedSyncLock lock(sync);
            started = false;
            release_all_routes = false;
            collectAskedRoutesLocked(give_back);
        }
        if (!give_back.empty()) {
            releaseRoutes(give_back, "audio stopped");
        }
    }

    StreamEntry* findActiveLocked(const AudioStreamId& id) {
        for (size_t i = 0; i < active_streams.size(); ++i) {
            if (active_streams[i]->id == id && !active_streams[i]->closing) {
                return active_streams[i];
            }
        }
        return NULL;
    }

    bool hasActiveAltStreamLocked() const {
        for (size_t i = 0; i < active_streams.size(); ++i) {
            const StreamEntry* e = active_streams[i];
            // A parked alt stream is inaudible and does not duck media.
            if (!e->closing && e->role == kRoleAlt && e->state != kFailed &&
                e->state != kParked) {
                return true;
            }
        }
        return false;
    }

    bool isMediaDuckedLocked() const {
        return ducked || (config.duck_on_alt_stream && hasActiveAltStreamLocked());
    }

    void moveAllToClosingLocked() {
        for (size_t i = 0; i < active_streams.size(); ++i) {
            StreamEntry* e = active_streams[i];
            e->closing = true;
            e->ring.clear();
            closing_streams.push_back(e);
        }
        active_streams.clear();
    }

    void retireActiveByIndexLocked(size_t idx) {
        StreamEntry* e = active_streams[idx];
        active_streams.erase(active_streams.begin() + static_cast<ptrdiff_t>(idx));
        e->closing = true;
        e->ring.clear();
        closing_streams.push_back(e);
    }

    void parkDeviceOwnersLocked(const std::string& dev) {
        for (size_t i = 0; i < active_streams.size(); ++i) {
            StreamEntry* e = active_streams[i];
            if (e->closing || e->device_name != dev ||
                e->state == kFailed || e->state == kParked) {
                continue;
            }
            if (e->pcm != NULL) {
                pending_close_pcms.push_back(e->pcm);
                e->pcm = NULL;
            }
            e->ring.clear();
            e->state = kParked;
        }
    }

    void promoteParkedOwnerLocked(const std::string& dev) {
        StreamEntry* best = NULL;
        for (size_t i = 0; i < active_streams.size(); ++i) {
            StreamEntry* e = active_streams[i];
            if (e->closing || e->device_name != dev || e->state == kFailed) {
                continue;
            }
            if (e->state != kParked) {
                return;
            }
            if (best == NULL || e->start_seq > best->start_seq) {
                best = e;
            }
        }
        if (best != NULL) {
            best->ring.clear();
            best->state = kNeedOpen;
            best->retry_at_ms = 0;
            best->route_deadline_ms = 0;
            best->route_retries = 0U;
            const int32_t resume_gain =
                (best->role == kRoleMedia && isMediaDuckedLocked()) ? config.duck_gain_q15
                                                                    : kUnityGainQ15;
            best->resetGain(resume_gain);
        }
    }

    StreamEntry* createStreamLocked(const AudioStreamId& id, const audio::AudioFormat& format) {
        if (format.codec != audio::kCodecLpcm || format.sample_rate == 0 ||
            format.channels == 0 || format.channels > 2) {
            return NULL;
        }
        for (size_t i = 0; i < active_streams.size(); ++i) {
            if (active_streams[i]->id == id) {
                retireActiveByIndexLocked(i);
                break;
            }
        }
        const StreamRole role = classifyStreamRole(id);
        const std::string dev = selectAlsaDevice(id, config);
        parkDeviceOwnersLocked(dev);
        const unsigned int dst_ch = selectAlsaChannels(id, format, config);
        uint64_t cap_frames =
            (static_cast<uint64_t>(format.sample_rate) * config.max_queue_ms) / 1000ULL;
        if (cap_frames == 0) {
            cap_frames = 1ULL;
        }
        const size_t ring_samples = static_cast<size_t>(cap_frames) * format.channels;
        const int32_t init_gain =
            (role == kRoleMedia && isMediaDuckedLocked()) ? config.duck_gain_q15 : kUnityGainQ15;
        next_start_seq += 1ULL;
        StreamEntry* entry = new StreamEntry(id, format, role, dev, format.channels, dst_ch,
                                             format.sample_rate, ring_samples, next_start_seq,
                                             init_gain);
        active_streams.push_back(entry);
        return entry;
    }

    void closeAndDeleteList(std::vector<StreamEntry*>& list) {
        for (size_t i = 0; i < list.size(); ++i) {
            StreamEntry* e = list[i];
            if (e->pcm != NULL) {
                api.snd_pcm_drop(e->pcm);
                api.snd_pcm_close(e->pcm);
                e->pcm = NULL;
                ScopedSyncLock lock(sync);
                stats.streams_closed += 1;
            }
            delete e;
        }
        list.clear();
    }

    void closePcmList(std::vector<void*>& pcms) {
        for (size_t i = 0; i < pcms.size(); ++i) {
            void* pcm = pcms[i];
            if (pcm != NULL) {
                api.snd_pcm_drop(pcm);
                api.snd_pcm_close(pcm);
                ScopedSyncLock lock(sync);
                stats.streams_closed += 1;
            }
        }
        pcms.clear();
    }

    static void applyDuckGainToChunk(int16_t* samples,
                                     size_t frame_count,
                                     unsigned int channels,
                                     bool want_duck,
                                     int32_t target_duck_gain_q15,
                                     unsigned int sample_rate,
                                     uint32_t ramp_ms,
                                     StreamEntry& entry) {
        if (samples == NULL || frame_count == 0U || channels == 0U || entry.role != kRoleMedia) {
            return;
        }
        const int32_t desired_gain = want_duck ? target_duck_gain_q15 : kUnityGainQ15;

        if (ramp_ms == 0U || sample_rate == 0U) {
            entry.resetGain(desired_gain);
            applyGainQ15S16(samples, frame_count * channels, desired_gain);
            return;
        }

        const int32_t active_target =
            (entry.ramp_total_frames > 0U) ? entry.ramp_target_q15 : entry.duck_gain_cur_q15;
        if (desired_gain != active_target) {
            if (desired_gain == entry.duck_gain_cur_q15) {
                entry.resetGain(desired_gain);
            } else {
                uint64_t total = (static_cast<uint64_t>(sample_rate) * ramp_ms) / 1000ULL;
                if (total == 0ULL) {
                    total = 1ULL;
                }
                entry.ramp_start_q15 = entry.duck_gain_cur_q15;
                entry.ramp_target_q15 = desired_gain;
                entry.ramp_step = 0U;
                entry.ramp_total_frames = static_cast<size_t>(total);
            }
        }

        if (entry.ramp_total_frames == 0U) {
            applyGainQ15S16(samples, frame_count * channels, entry.duck_gain_cur_q15);
            return;
        }

        size_t f = 0U;
        while (f < frame_count && entry.ramp_total_frames > 0U) {
            entry.ramp_step += 1U;
            int32_t g = entry.ramp_target_q15;
            if (entry.ramp_step >= entry.ramp_total_frames) {
                entry.resetGain(entry.ramp_target_q15);
            } else {
                const int64_t diff =
                    static_cast<int64_t>(entry.ramp_target_q15) -
                    static_cast<int64_t>(entry.ramp_start_q15);
                g = entry.ramp_start_q15 +
                    static_cast<int32_t>((diff * static_cast<int64_t>(entry.ramp_step)) /
                                         static_cast<int64_t>(entry.ramp_total_frames));
                entry.duck_gain_cur_q15 = g;
            }
            applyGainQ15S16(samples + f * channels, channels, g);
            ++f;
        }

        if (f < frame_count) {
            applyGainQ15S16(samples + f * channels, (frame_count - f) * channels,
                            entry.duck_gain_cur_q15);
        }
    }

    // `next_retry_ms` receives the earliest future retry_at_ms of a stream waiting for its route
    // (0 = none), so the worker can sleep until then.
    bool hasWorkLocked(int64_t now, int64_t& next_retry_ms) const {
        next_retry_ms = 0;
        if (quit || !closing_streams.empty() || !pending_close_pcms.empty() || release_all_routes) {
            return true;
        }
        for (size_t i = 0; i < active_streams.size(); ++i) {
            const StreamEntry* e = active_streams[i];
            if (e->closing) {
                continue;
            }
            if (e->state == kNeedOpen) {
                if (e->retry_at_ms == 0 || e->retry_at_ms <= now) {
                    return true;
                }
                if (next_retry_ms == 0 || e->retry_at_ms < next_retry_ms) {
                    next_retry_ms = e->retry_at_ms;
                }
                continue;
            }
            if (e->state == kOpen && !e->ring.empty()) {
                return true;
            }
        }
        return false;
    }

    void workerLoop() {
        std::vector<StreamEntry*> to_close;
        std::vector<void*> to_close_pcms;
        std::vector<int16_t> pop_buf;
        std::vector<int16_t> out_buf;

        for (;;) {
            StreamEntry* to_open = NULL;
            std::string open_dev;
            unsigned int open_ch = 0;
            StreamRole open_role = kRoleMedia;
            unsigned int open_rate = 0;
            int64_t open_deadline_ms = 0;
            unsigned open_retries = 0U;

            std::vector<uint16_t> give_back;
            const char* give_back_why = "";

            StreamEntry* to_write = NULL;
            void* write_pcm = NULL;
            std::string write_dev;
            unsigned int write_src_ch = 0;
            unsigned int write_dst_ch = 0;
            unsigned int write_rate = 0;
            bool apply_duck = false;
            int32_t duck_gain = config.duck_gain_q15;
            uint32_t ramp_ms = config.duck_ramp_ms;
            size_t popped_frames = 0;

            {
                ScopedSyncLock lock(sync);
                int64_t now = monotonicMillis();
                for (;;) {
                    now = monotonicMillis();
                    int64_t next_retry = 0;
                    int64_t next_release = 0;
                    reconcileRoutesLocked(now, give_back, next_release);
                    if (!give_back.empty()) {
                        give_back_why = "no stream left on the role";
                        break;
                    }
                    if (hasWorkLocked(now, next_retry)) {
                        break;
                    }
                    int64_t due = next_retry;
                    if (next_release != 0 && (due == 0 || next_release < due)) {
                        due = next_release;
                    }
                    if (due == 0) {
                        sync.wait();
                    } else {
                        sync.waitMs(due > now ? static_cast<uint32_t>(due - now) : 1U);
                    }
                }

                // 1. Always drain closing streams & parked handles first so old ALSA handles close
                //    before any new handle on the same device is opened.
                if (!give_back.empty()) {
                    // Handled below, outside the lock.
                } else if (!closing_streams.empty() || !pending_close_pcms.empty()) {
                    to_close.swap(closing_streams);
                    to_close_pcms.swap(pending_close_pcms);
                } else if (quit) {
                    moveAllToClosingLocked();
                    to_close.swap(closing_streams);
                } else if (release_all_routes) {
                    // stopAll(): the handles are closed (step 1 ran first), now the routes.
                    release_all_routes = false;
                    collectAskedRoutesLocked(give_back);
                    give_back_why = "session ended";
                } else {
                    // 2. Open any stream waiting to be opened (and due, when waiting for a route).
                    for (size_t i = 0; i < active_streams.size(); ++i) {
                        StreamEntry* e = active_streams[i];
                        if (!e->closing && e->state == kNeedOpen &&
                            (e->retry_at_ms == 0 || e->retry_at_ms <= now)) {
                            e->state = kOpening;
                            to_open = e;
                            open_role = e->role;
                            open_dev = e->device_name;
                            open_ch = e->target_channels;
                            open_rate = e->target_rate;
                            if (routeForRole(e->role) != 0U && e->route_deadline_ms == 0) {
                                e->route_deadline_ms =
                                    now + static_cast<int64_t>(config.route_open_retry_ms);
                            }
                            open_deadline_ms = e->route_deadline_ms;
                            open_retries = e->route_retries;
                            break;
                        }
                    }

                    // 3. Otherwise round-robin across open streams with queued PCM frames.
                    if (to_open == NULL && !active_streams.empty()) {
                        const size_t n = active_streams.size();
                        if (rr_cursor >= n) {
                            rr_cursor = 0;
                        }
                        for (size_t off = 0; off < n; ++off) {
                            const size_t idx = (rr_cursor + off) % n;
                            StreamEntry* e = active_streams[idx];
                            if (!e->closing && e->state == kOpen && e->pcm != NULL &&
                                !e->ring.empty()) {
                                size_t chunk_frames = e->target_rate / 50U;
                                if (chunk_frames < 64U) {
                                    chunk_frames = 64U;
                                }
                                popped_frames =
                                    e->ring.popFrames(chunk_frames, e->src_channels, pop_buf);
                                if (popped_frames > 0) {
                                    to_write = e;
                                    write_pcm = e->pcm;
                                    write_dev = e->device_name;
                                    write_src_ch = e->src_channels;
                                    write_dst_ch = e->target_channels;
                                    write_rate = e->target_rate;
                                    apply_duck = (e->role == kRoleMedia) && isMediaDuckedLocked();
                                    rr_cursor = (idx + 1U) % n;
                                    break;
                                }
                            }
                        }
                    }
                }
            }

            if (!give_back.empty()) {
                releaseRoutes(give_back, give_back_why);
                continue;
            }

            if (!to_close.empty() || !to_close_pcms.empty()) {
                closeAndDeleteList(to_close);
                closePcmList(to_close_pcms);
                ScopedSyncLock lock(sync);
                if (quit && active_streams.empty() && closing_streams.empty() &&
                    pending_close_pcms.empty()) {
                    return;
                }
                continue;
            }

            {
                ScopedSyncLock lock(sync);
                if (quit && active_streams.empty() && closing_streams.empty() &&
                    pending_close_pcms.empty()) {
                    return;
                }
            }

            if (to_open != NULL) {
                void* pcm = NULL;
                int err = -1;
                // alpha.9: ask the car for the role's vMOST route before the first open. While
                // it is being built (and not refused), only the primary PCM is tried: `auxbt`
                // releases 01ch once the car has switched source.
                const uint16_t route = routeForRole(open_role);
                bool route_wait = false;
                AudioRouteState route_state = kRouteIdle;
                if (route != 0U) {
                    if (open_retries == 0U) {
                        CARPLAY_LOG_INFO(kTag, "audio route: %s stream needs vMOST route 0x%x before "
                                         "ALSA %s", open_role == kRoleMedia ? "main" : "alt",
                                         static_cast<unsigned>(route), open_dev.c_str());
                    }
                    routes->acquire(route);  // no-op while asked
                    route_state = routes->state(route);
                    route_wait = monotonicMillis() < open_deadline_ms &&
                                 route_state != kRouteRefused && route_state != kRouteFailed;
                }
                // Visit 10: primary device, then the role's fallback chain; 2ch then 1ch.
                std::vector<std::string> candidates(1U, open_dev);
                const std::vector<std::string>* extra =
                    route_wait                ? NULL
                    : (open_role == kRoleMedia) ? &config.media_fallback_devices
                    : (open_role == kRoleAlt)   ? &config.alt_fallback_devices
                                                : NULL;
                if (extra != NULL) {
                    for (size_t c = 0; c < extra->size(); ++c) {
                        if ((*extra)[c] != open_dev && !(*extra)[c].empty()) {
                            candidates.push_back((*extra)[c]);
                        }
                    }
                }
                for (size_t c = 0; c < candidates.size() && pcm == NULL; ++c) {
                    const unsigned int tries = (open_ch == 2U) ? 2U : 1U;
                    for (unsigned int t = 0; t < tries && pcm == NULL; ++t) {
                        const unsigned int ch = (t == 0U) ? open_ch : 1U;
                        err = api.snd_pcm_open(&pcm, candidates[c].c_str(), alsa::kStreamPlayback,
                                               alsa::kOpenBlock);
                        if (err >= 0) {
                            err = api.snd_pcm_set_params(pcm, alsa::kFormatS16Le,
                                                         alsa::kAccessRwInterleaved, ch, open_rate,
                                                         config.soft_resample, config.latency_us);
                            if (err < 0 && pcm != NULL) {
                                api.snd_pcm_close(pcm);
                                pcm = NULL;
                            }
                        } else {
                            pcm = NULL;
                        }
                        if (pcm != NULL) {
                            if (c > 0U || ch != open_ch) {
                                CARPLAY_LOG_WARN(kTag, "audio route: %s stream -> fallback ALSA %s "
                                                 "(%u ch, primary %s unavailable)",
                                                 open_role == kRoleMedia ? "main" : "alt",
                                                 candidates[c].c_str(), ch, open_dev.c_str());
                            }
                            open_dev = candidates[c];
                            open_ch = ch;
                        } else if (route_wait && open_retries > 0U) {
                            CARPLAY_LOG_DEBUG(kTag, "audio route: open ALSA %s (%u Hz, %u ch) retry %u "
                                              "failed: %s", candidates[c].c_str(), open_rate, ch,
                                              open_retries, api.snd_strerror(err));
                        } else {
                            CARPLAY_LOG_WARN(kTag, "audio route: open ALSA %s (%u Hz, %u ch) failed: %s",
                                             candidates[c].c_str(), open_rate, ch,
                                             api.snd_strerror(err));
                        }
                    }
                }

                ScopedSyncLock lock(sync);
                if (to_open->closing || quit) {
                    if (pcm != NULL) {
                        stats.streams_opened += 1;
                        // Store on entry so the closing pass drops & closes it cleanly.
                        to_open->pcm = pcm;
                    }
                } else if (to_open->state != kOpening) {
                    // Parked (or parked and re-promoted) while snd_pcm_open was running.
                    if (pcm != NULL) {
                        stats.streams_opened += 1;
                        pending_close_pcms.push_back(pcm);
                    } else if (err < 0) {
                        stats.open_failures += 1;
                    }
                } else if ((err < 0 || pcm == NULL) && route_wait) {
                    // Retry the primary PCM while the car builds the route (bounded by
                    // route_open_retry_ms, then the fallback chain runs once).
                    to_open->state = kNeedOpen;
                    to_open->route_retries += 1U;
                    const unsigned shift = to_open->route_retries < 3U ? to_open->route_retries - 1U : 2U;
                    to_open->retry_at_ms = monotonicMillis() + static_cast<int64_t>(250U << shift);
                    stats.route_open_retries += 1;
                    if (to_open->route_retries == 1U) {
                        CARPLAY_LOG_WARN(kTag, "audio route: ALSA %s busy (%s); retrying for up to %u ms "
                                         "while vMOST route 0x%x is %s", open_dev.c_str(),
                                         api.snd_strerror(err),
                                         static_cast<unsigned>(config.route_open_retry_ms),
                                         static_cast<unsigned>(route),
                                         audioRouteStateName(route_state));
                    }
                } else if (err < 0 || pcm == NULL) {
                    CARPLAY_LOG_ERROR(kTag, "cannot open ALSA playback %s (%u Hz, %u ch): %s",
                                      open_dev.c_str(), open_rate, open_ch, api.snd_strerror(err));
                    to_open->state = kFailed;
                    to_open->ring.clear();
                    stats.open_failures += 1;
                    promoteParkedOwnerLocked(to_open->device_name);
                } else {
                    to_open->pcm = pcm;
                    to_open->state = kOpen;
                    to_open->device_name = open_dev;
                    to_open->target_channels = open_ch;
                    stats.streams_opened += 1;
                    if (route != 0U) {
                        CARPLAY_LOG_INFO(kTag, "opened ALSA playback %s (%u Hz, %u ch) under vMOST "
                                         "route 0x%x (%s, %u retries)", open_dev.c_str(), open_rate,
                                         open_ch, static_cast<unsigned>(route),
                                         audioRouteStateName(route_state), open_retries);
                    } else {
                        CARPLAY_LOG_INFO(kTag, "opened ALSA playback %s (%u Hz, %u ch)",
                                         open_dev.c_str(), open_rate, open_ch);
                    }
                }
                continue;
            }

            if (to_write != NULL && popped_frames > 0) {
                const size_t out_frames = adaptChannelsS16(
                    &pop_buf[0], popped_frames, write_src_ch, write_dst_ch, out_buf);
                if (out_frames > 0) {
                    applyDuckGainToChunk(&out_buf[0], out_frames, write_dst_ch, apply_duck,
                                         duck_gain, write_rate, ramp_ms, *to_write);
                }

                size_t written_frames = 0;
                uint64_t chunk_written = 0;
                uint64_t chunk_recoveries = 0;
                bool fatal = false;
                int zero_writes = 0;

                while (written_frames < out_frames) {
                    {
                        ScopedSyncLock lock(sync);
                        if (to_write->closing || to_write->state != kOpen ||
                            to_write->pcm != write_pcm || quit) {
                            break;
                        }
                    }
                    const int16_t* ptr = &out_buf[written_frames * write_dst_ch];
                    const unsigned long rem =
                        static_cast<unsigned long>(out_frames - written_frames);
                    const long n = api.snd_pcm_writei(write_pcm, ptr, rem);
                    if (n > 0) {
                        written_frames += static_cast<size_t>(n);
                        chunk_written += static_cast<uint64_t>(n);
                        zero_writes = 0;
                        continue;
                    }
                    if (n == 0) {
                        if (++zero_writes > 8) {
                            fatal = true;
                            break;
                        }
                        continue;
                    }
                    const int err = static_cast<int>(n);
                    const int rec = api.snd_pcm_recover(write_pcm, err, 1);
                    if (rec < 0) {
                        CARPLAY_LOG_ERROR(kTag, "ALSA write/recover failed on %s: %s",
                                          write_dev.c_str(), api.snd_strerror(rec));
                        fatal = true;
                        break;
                    }
                    chunk_recoveries += 1;
                }

                void* drop_pcm = NULL;
                {
                    ScopedSyncLock lock(sync);
                    stats.frames_written += chunk_written;
                    stats.underrun_recoveries += chunk_recoveries;
                    if (fatal) {
                        stats.write_errors += 1;
                        if (!to_write->closing && to_write->pcm == write_pcm) {
                            drop_pcm = to_write->pcm;
                            to_write->pcm = NULL;
                            to_write->state = kFailed;
                            to_write->ring.clear();
                            promoteParkedOwnerLocked(to_write->device_name);
                        }
                    }
                }
                if (drop_pcm != NULL) {
                    api.snd_pcm_drop(drop_pcm);
                    api.snd_pcm_close(drop_pcm);
                    ScopedSyncLock lock(sync);
                    stats.streams_closed += 1;
                }
            }
        }
    }
};

EvoAudioSink::EvoAudioSink(const EvoAudioConfig& config)
    : config_(config), impl_(new Impl(config)) {}

EvoAudioSink::EvoAudioSink(const AlsaApi& api, const EvoAudioConfig& config)
    : config_(config), impl_(new Impl(config)) {
    impl_->api = api;
    impl_->has_injected_api = true;
}

EvoAudioSink::~EvoAudioSink() {
    stop();
    delete impl_;
    impl_ = NULL;
}

void EvoAudioSink::setRouteManager(AudioRouteManager* routes,
                                   uint16_t media_route,
                                   uint16_t alt_route) {
    ScopedSyncLock lock(impl_->sync);
    impl_->routes = routes;
    impl_->media_route = routes != NULL ? media_route : 0U;
    impl_->alt_route = routes != NULL ? alt_route : 0U;
}

void EvoAudioSink::setAlsaApi(const AlsaApi& api) {
    ScopedSyncLock lock(impl_->sync);
    impl_->api = api;
    impl_->has_injected_api = true;
}

bool EvoAudioSink::start() { return impl_->start(); }

void EvoAudioSink::stop() { impl_->stop(); }

bool EvoAudioSink::running() const {
    ScopedSyncLock lock(impl_->sync);
    return impl_->started;
}

void EvoAudioSink::onAudioStarted(const AudioStreamId& id,
                                  const audio::AudioFormat& format,
                                  uint32_t /*first_sample*/) {
    ScopedSyncLock lock(impl_->sync);
    if (!impl_->started || impl_->quit) {
        return;
    }
    if (impl_->createStreamLocked(id, format) != NULL) {
        impl_->sync.signal();
    }
}

void EvoAudioSink::onAudioPcm(const AudioStreamId& id,
                              const audio::AudioFormat& format,
                              const int16_t* samples,
                              size_t sample_count,
                              uint16_t /*sequence*/,
                              uint32_t /*rtp_timestamp*/) {
    if (samples == NULL || sample_count == 0 || format.channels == 0) {
        return;
    }
    const size_t frame_count = sample_count / format.channels;
    if (frame_count == 0) {
        return;
    }

    ScopedSyncLock lock(impl_->sync);
    if (!impl_->started || impl_->quit) {
        return;
    }
    Impl::StreamEntry* e = impl_->findActiveLocked(id);
    if (e != NULL && e->state == Impl::kParked) {
        // Parked streams discard incoming PCM and never trigger reopen or ownership changes.
        impl_->stats.parked_frames_discarded += static_cast<uint64_t>(frame_count);
        return;
    }
    // A format change without a fresh onAudioStarted must reopen the stream:
    // pushFrames() sizes its copy from the entry's channel count, not `format`.
    if (e == NULL || e->src_channels != format.channels || e->target_rate != format.sample_rate) {
        e = impl_->createStreamLocked(id, format);
        if (e == NULL) {
            return;
        }
    }
    if (e->state == Impl::kFailed) {
        return;
    }
    const size_t dropped = e->ring.pushFrames(samples, frame_count, e->src_channels);
    impl_->stats.overrun_frames += static_cast<uint64_t>(dropped);
    impl_->sync.signal();
}

void EvoAudioSink::onAudioPacketLost(const AudioStreamId& id,
                                     const audio::AudioFormat& format,
                                     uint16_t /*lost_sequence*/) {
    ScopedSyncLock lock(impl_->sync);
    impl_->stats.packet_loss_events += 1;
    if (!impl_->started || impl_->quit || !impl_->config.conceal_packet_loss) {
        return;
    }
    if (format.channels == 0 || format.sample_rate == 0) {
        return;
    }
    Impl::StreamEntry* e = impl_->findActiveLocked(id);
    if (e == NULL || e->state == Impl::kFailed || e->state == Impl::kParked) {
        return;
    }
    size_t conceal_frames = format.sample_rate / 50U;
    if (conceal_frames == 0) {
        conceal_frames = 1U;
    }
    std::vector<int16_t> zeros(conceal_frames * e->src_channels, 0);
    const size_t dropped = e->ring.pushFrames(&zeros[0], conceal_frames, e->src_channels);
    impl_->stats.overrun_frames += static_cast<uint64_t>(dropped);
    impl_->sync.signal();
}

void EvoAudioSink::onAudioStopped(const AudioStreamId& id) {
    ScopedSyncLock lock(impl_->sync);
    for (size_t i = 0; i < impl_->active_streams.size(); ++i) {
        if (impl_->active_streams[i]->id == id) {
            const std::string dev = impl_->active_streams[i]->device_name;
            impl_->retireActiveByIndexLocked(i);
            impl_->promoteParkedOwnerLocked(dev);
            impl_->sync.signal();
            break;
        }
    }
}

void EvoAudioSink::onAudioDuck(bool ducked) { setDucked(ducked); }

void EvoAudioSink::setDucked(bool ducked) {
    ScopedSyncLock lock(impl_->sync);
    impl_->ducked = ducked;
}

bool EvoAudioSink::isDucked() const {
    ScopedSyncLock lock(impl_->sync);
    return impl_->isMediaDuckedLocked();
}

void EvoAudioSink::stopAll() {
    ScopedSyncLock lock(impl_->sync);
    if (!impl_->active_streams.empty()) {
        impl_->moveAllToClosingLocked();
        impl_->sync.signal();
    }
    if (impl_->routes != NULL && impl_->started && !impl_->quit) {
        impl_->release_all_routes = true;
        impl_->sync.signal();
    }
}

EvoAudioSink::Stats EvoAudioSink::stats() const {
    ScopedSyncLock lock(impl_->sync);
    Stats copy = impl_->stats;
    copy.active_streams = impl_->active_streams.size();
    size_t parked = 0U;
    for (size_t i = 0; i < impl_->active_streams.size(); ++i) {
        if (impl_->active_streams[i]->state == Impl::kParked) {
            ++parked;
        }
    }
    copy.parked_streams = parked;
    return copy;
}

}  // namespace platform
}  // namespace carplay
