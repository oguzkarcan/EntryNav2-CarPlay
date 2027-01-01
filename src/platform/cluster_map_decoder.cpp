#include "carplay/platform/cluster_map_decoder.hpp"

#include <string.h>

#include <algorithm>
#include <deque>

#ifdef __linux__
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "codec_api.h"
#endif

#include "carplay/platform/log.hpp"

namespace carplay {
namespace platform {

namespace {

const double kLoadEveryS = 60.0;

}  // namespace

YuvPicture ClusterFrame::view() const {
    YuvPicture p;
    p.y = y.empty() ? NULL : &y[0];
    p.u = u.empty() ? NULL : &u[0];
    p.v = v.empty() ? NULL : &v[0];
    p.width = width;
    p.height = height;
    p.stride_y = width;
    p.stride_uv = (width + 1) / 2;
    return p;
}

bool holdsKeyFrame(const uint8_t* annexb, size_t len) {
    for (size_t i = 0; annexb != NULL && i + 3U < len; ++i) {
        if (annexb[i] == 0U && annexb[i + 1U] == 0U && annexb[i + 2U] == 1U) {
            const uint8_t type = annexb[i + 3U] & 0x1FU;
            if (type == 5U) return true;
            if (type >= 1U && type <= 4U) return false;
            i += 2U;
        }
    }
    return false;
}

#ifdef __linux__

struct ClusterMapDecoder::Impl {
    pthread_mutex_t mu;
    pthread_cond_t cond;
    pthread_t tid;
    bool started;

    // Under mu
    bool quit;
    bool wanted;
    bool broken;       // the stream goes on from the next key frame only
    bool restart;      // the decoder is to forget what it had
    int64_t asked_ms;  // the last key frame asked for; negative: none yet
    std::vector<uint8_t> config;
    std::deque<std::vector<uint8_t> > waiting;
    size_t waiting_bytes;
    ClusterFrame latest;
    unsigned age;  // a picture decoded across a change of it is not given out

    Impl() : started(false), quit(false), wanted(false), broken(true), restart(false), asked_ms(-1), waiting_bytes(0U),
             age(0U) {
        pthread_mutex_init(&mu, NULL);
        pthread_cond_init(&cond, NULL);
    }
    ~Impl() {
        pthread_cond_destroy(&cond);
        pthread_mutex_destroy(&mu);
    }

    void forget() {
        waiting.clear();
        waiting_bytes = 0U;
        broken = true;
    }

    /// No picture of an earlier time is given out.
    void forgetPicture() {
        latest = ClusterFrame();
        ++age;
    }

    static double clockS(clockid_t clock) {
        struct timespec t;
        return clock_gettime(clock, &t) == 0 ? static_cast<double>(t.tv_sec) + t.tv_nsec / 1e9 : 0.0;
    }
    static double threadCpuS() { return clockS(CLOCK_THREAD_CPUTIME_ID); }

    static ISVCDecoder* open() {
        ISVCDecoder* d = NULL;
        if (WelsCreateDecoder(&d) != 0 || d == NULL) return NULL;
        int quiet = WELS_LOG_QUIET;
        d->SetOption(DECODER_OPTION_TRACE_LEVEL, &quiet);
        SDecodingParam p;
        memset(&p, 0, sizeof(p));
        p.uiTargetDqLayer = 255U;
        p.eEcActiveIdc = ERROR_CON_DISABLE;
        p.sVideoProperty.size = sizeof(p.sVideoProperty);
        p.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
        if (d->Initialize(&p) != 0) {
            WelsDestroyDecoder(d);
            return NULL;
        }
        return d;
    }

    static void close(ISVCDecoder*& d) {
        if (d != NULL) {
            d->Uninitialize();
            WelsDestroyDecoder(d);
            d = NULL;
        }
    }

    static void copyPlane(const uint8_t* from, int stride, int w, int h, std::vector<uint8_t>& to) {
        to.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
        for (int r = 0; r < h; ++r) {
            memcpy(&to[static_cast<size_t>(r) * static_cast<size_t>(w)], from + static_cast<ptrdiff_t>(r) * stride,
                   static_cast<size_t>(w));
        }
    }

    static void* threadMain(void* self) {
        static_cast<Impl*>(self)->run();
        return NULL;
    }

    void run() {
        // This thread alone: the phone's main screen and the sound go first.
        setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
        ISVCDecoder* decoder = NULL;
        ClusterFrame made;
        uint64_t serial = 0U;
        bool failed = false, told = false;
        double cpu_at = threadCpuS(), wall_at = clockS(CLOCK_MONOTONIC);
        uint64_t counted = 0U;
        for (;;) {
            std::vector<uint8_t> unit;
            bool fresh = false;
            unsigned born = 0U;
            pthread_mutex_lock(&mu);
            while (!quit && waiting.empty() && !(decoder != NULL && !wanted)) pthread_cond_wait(&cond, &mu);
            const bool over = quit;
            const bool idle = !wanted;
            if (!over && !waiting.empty()) {
                unit.swap(waiting.front());
                waiting.pop_front();
                waiting_bytes -= unit.size();
                fresh = restart;
                restart = false;
                born = age;
            }
            pthread_mutex_unlock(&mu);
            const double wall = clockS(CLOCK_MONOTONIC);
            if (serial > counted && (over || idle || wall - wall_at >= kLoadEveryS)) {
                const double cpu = threadCpuS();
                CARPLAY_LOG_INFO("cluster-map", "decoder: %u picture(s) in %.0f s, %.0f %% of one core",
                                 static_cast<unsigned>(serial - counted), wall - wall_at,
                                 wall > wall_at ? (cpu - cpu_at) * 100.0 / (wall - wall_at) : 0.0);
                counted = serial;
                cpu_at = cpu;
                wall_at = wall;
            } else if (serial == counted) {
                cpu_at = threadCpuS();
                wall_at = wall;
            }
            if (over) break;
            if (idle || fresh) close(decoder);  // its memory is given back while nobody looks
            if (unit.empty() || failed) continue;
            if (decoder == NULL && (decoder = open()) == NULL) {
                failed = true;
                CARPLAY_LOG_WARN("cluster-map", "the picture decoder cannot be opened");
                continue;
            }
            unsigned char* planes[3] = {NULL, NULL, NULL};
            SBufferInfo info;
            memset(&info, 0, sizeof(info));
            const int state = decoder->DecodeFrameNoDelay(&unit[0], static_cast<int>(unit.size()), planes, &info);
            if (state != dsErrorFree) {
                close(decoder);
                pthread_mutex_lock(&mu);
                forget();
                pthread_mutex_unlock(&mu);
                CARPLAY_LOG_INFO("cluster-map", "decoder: state 0x%x, going on at the next key frame", static_cast<unsigned>(state));
                continue;
            }
            const SSysMEMBuffer& b = info.UsrData.sSystemBuffer;
            if (info.iBufferStatus != 1 || planes[0] == NULL || b.iWidth <= 0 || b.iHeight <= 0 || b.iWidth > 1920 ||
                b.iHeight > 1088) {
                continue;
            }
            made.width = b.iWidth;
            made.height = b.iHeight;
            made.serial = ++serial;
            copyPlane(planes[0], b.iStride[0], b.iWidth, b.iHeight, made.y);
            copyPlane(planes[1], b.iStride[1], (b.iWidth + 1) / 2, (b.iHeight + 1) / 2, made.u);
            copyPlane(planes[2], b.iStride[1], (b.iWidth + 1) / 2, (b.iHeight + 1) / 2, made.v);
            pthread_mutex_lock(&mu);
            if (born == age) {
                std::swap(latest, made);
            }
            pthread_mutex_unlock(&mu);
            if (!told) {
                told = true;
                CARPLAY_LOG_INFO("cluster-map", "decoder: first picture, %dx%d", b.iWidth, b.iHeight);
            }
        }
        close(decoder);
    }
};

ClusterMapDecoder::ClusterMapDecoder() : impl_(new Impl()) {}

ClusterMapDecoder::~ClusterMapDecoder() {
    stop();
    delete impl_;
}

bool ClusterMapDecoder::start() {
    if (impl_->started) return true;
    impl_->quit = false;
    impl_->started = pthread_create(&impl_->tid, NULL, &Impl::threadMain, impl_) == 0;
    return impl_->started;
}

void ClusterMapDecoder::stop() {
    if (!impl_->started) return;
    pthread_mutex_lock(&impl_->mu);
    impl_->quit = true;
    pthread_cond_signal(&impl_->cond);
    pthread_mutex_unlock(&impl_->mu);
    pthread_join(impl_->tid, NULL);
    impl_->started = false;
}

void ClusterMapDecoder::onConfig(const uint8_t* annexb, size_t len) {
    if (annexb == NULL || len == 0U || len > 4096U) return;
    pthread_mutex_lock(&impl_->mu);
    impl_->config.assign(annexb, annexb + len);
    impl_->forget();
    impl_->restart = true;
    pthread_mutex_unlock(&impl_->mu);
}

void ClusterMapDecoder::onFrame(const uint8_t* annexb, size_t len) {
    if (annexb == NULL || len == 0U) return;
    pthread_mutex_lock(&impl_->mu);
    Impl& p = *impl_;
    if (p.started && p.wanted && !p.config.empty()) {
        if (p.waiting.size() >= kMaxWaiting || p.waiting_bytes + len > kMaxWaitingBytes) {
            p.forget();
        }
        const bool key = holdsKeyFrame(annexb, len);
        if ((key || !p.broken) && len <= kMaxWaitingBytes) {
            std::vector<uint8_t> unit;
            unit.reserve(len + p.config.size());
            if (key) unit = p.config;
            unit.insert(unit.end(), annexb, annexb + len);
            p.waiting_bytes += unit.size();
            p.waiting.push_back(std::vector<uint8_t>());
            p.waiting.back().swap(unit);
            p.broken = false;
            pthread_cond_signal(&p.cond);
        }
    }
    pthread_mutex_unlock(&impl_->mu);
}

void ClusterMapDecoder::onClosed() {
    pthread_mutex_lock(&impl_->mu);
    impl_->config.clear();
    impl_->forget();
    impl_->forgetPicture();
    pthread_mutex_unlock(&impl_->mu);
}

bool ClusterMapDecoder::needsKeyFrame(int64_t now_ms) {
    pthread_mutex_lock(&impl_->mu);
    Impl& p = *impl_;
    const bool ask = p.started && p.wanted && p.broken && !p.config.empty() &&
                     (p.asked_ms < 0 || now_ms - p.asked_ms >= kKeyFrameEveryMs);
    if (ask) p.asked_ms = now_ms;
    pthread_mutex_unlock(&impl_->mu);
    return ask;
}

void ClusterMapDecoder::want(bool wanted) {
    pthread_mutex_lock(&impl_->mu);
    if (impl_->wanted != wanted) {
        impl_->wanted = wanted;
        impl_->forget();
        impl_->forgetPicture();
        impl_->asked_ms = -1;
        pthread_cond_signal(&impl_->cond);
    }
    pthread_mutex_unlock(&impl_->mu);
}

bool ClusterMapDecoder::newest(uint64_t after, ClusterFrame& out) {
    pthread_mutex_lock(&impl_->mu);
    const bool there = impl_->latest.serial > after;
    if (there) out = impl_->latest;
    pthread_mutex_unlock(&impl_->mu);
    return there;
}

#else

struct ClusterMapDecoder::Impl {};
ClusterMapDecoder::ClusterMapDecoder() : impl_(NULL) {}
ClusterMapDecoder::~ClusterMapDecoder() {}
bool ClusterMapDecoder::start() { return false; }
void ClusterMapDecoder::stop() {}
void ClusterMapDecoder::onConfig(const uint8_t*, size_t) {}
void ClusterMapDecoder::onFrame(const uint8_t*, size_t) {}
void ClusterMapDecoder::onClosed() {}
bool ClusterMapDecoder::needsKeyFrame(int64_t) { return false; }
void ClusterMapDecoder::want(bool) {}
bool ClusterMapDecoder::newest(uint64_t, ClusterFrame&) { return false; }

#endif

}  // namespace platform
}  // namespace carplay
