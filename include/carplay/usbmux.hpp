#ifndef CARPLAY_USBMUX_HPP
#define CARPLAY_USBMUX_HPP

// USBMUX v2 framing and minimal TCP-like stream multiplexer over an iPhone USB bulk pipe.
//
// Protocol reference (GPL-3.0):
//   DiPlay-main/shared/src/main/java/com/shilapi/xcertplay/transport/{Iap2UsbMuxHost,UsbMuxFrameBuffer}.kt
// Reimplemented in pure C++11 without threads or blocking I/O for single-threaded Reactor driving.

#include <stddef.h>
#include <stdint.h>

#include <deque>
#include <map>
#include <string>
#include <vector>

namespace carplay {
namespace usbmux {

static const uint32_t kProtoVersion = 0U;
static const uint32_t kProtoDiagnostic = 1U;
static const uint32_t kProtoSetup = 2U;
static const uint32_t kProtoTcp = 6U;

static const uint32_t kUsbmuxVersion = 2U;
static const uint8_t kSetupValue = 0x07U;
static const uint32_t kTxMagic = 0xfeedfaceU;
static const uint32_t kRxMagic = 0xfacefaceU;

static const size_t kMuxHeaderBytes = 16U;
static const size_t kVersionMessageBytes = 20U;
static const size_t kSetupPayloadBytes = 1U;
static const size_t kTcpHeaderBytes = 20U;
static const size_t kMaxFrameBytes = 65536U;
static const size_t kMaxTcpPayloadBytes = 16384U;
static const size_t kMaxStaleHandshakeFrames = 32U;
static const uint16_t kLockdownPort = 62078U;
static const uint16_t kTcpWindowBytes = 512U;

static const uint8_t kTcpFin = 0x01U;
static const uint8_t kTcpSyn = 0x02U;
static const uint8_t kTcpRst = 0x04U;
static const uint8_t kTcpPsh = 0x08U;
static const uint8_t kTcpAck = 0x10U;

struct UsbmuxFrame {
    uint32_t protocol;
    uint32_t length;
    uint32_t word8;
    uint16_t sequence;
    uint16_t ack;
    std::vector<uint8_t> payload;

    UsbmuxFrame() : protocol(0U), length(0U), word8(0U), sequence(0U), ack(0U) {}
};

/// Incremental USBMUX v2 frame parser supporting split/coalesced USB transfers and
/// the optional 4-byte reply trailer observed on iOS 26/27 after VERSION, DIAGNOSTIC,
/// and 0xFACEFACE TCP replies.
class UsbmuxFrameBuffer {
public:
    UsbmuxFrameBuffer();

    void reset();
    void append(const uint8_t* data, size_t len);
    size_t bufferedBytes() const { return buffer_.size(); }
    size_t skippedPaddingCount() const { return padding_skipped_; }

    /// Attempts to pop one complete frame.
    /// Returns true if a frame was popped into `out`.
    /// Returns false with `fatal_error == false` if more bytes are needed.
    /// Returns false with `fatal_error == true` on unrecoverable framing corruption.
    bool popFrame(UsbmuxFrame& out, bool& fatal_error, std::string& error_out);

private:
    bool canHaveOptionalReplyPadding(const UsbmuxFrame& frame) const;
    bool tryRecoverOptionalPadding(size_t& out_skip);

    std::vector<uint8_t> buffer_;
    bool has_prev_padding_candidate_;
    UsbmuxFrame prev_padding_candidate_;
    size_t padding_skipped_;
};

class UsbmuxOutputSink {
public:
    virtual ~UsbmuxOutputSink() {}
    virtual bool sendUsbmuxBytes(const uint8_t* data, size_t len) = 0;
};

class UsbmuxHostListener {
public:
    virtual ~UsbmuxHostListener() {}
    virtual void onUsbmuxReady() {}
    virtual void onUsbmuxDiagnostic(const std::string& text) { (void)text; }
    virtual void onUsbmuxTcpConnected(uint16_t local_port, uint16_t remote_port) {
        (void)local_port;
        (void)remote_port;
    }
    virtual void onUsbmuxTcpData(uint16_t local_port, const uint8_t* data, size_t len) {
        (void)local_port;
        (void)data;
        (void)len;
    }
    virtual void onUsbmuxTcpClosed(uint16_t local_port, bool by_reset) {
        (void)local_port;
        (void)by_reset;
    }
    virtual void onUsbmuxError(const std::string& reason) { (void)reason; }
};

enum UsbmuxState {
    kMuxIdle = 0,
    kMuxAwaitingVersion = 1,
    kMuxReady = 2,
    kMuxFailed = 3
};

/// Non-blocking sans-I/O USBMUX v2 host and TCP stream multiplexer.
class UsbmuxHost {
public:
    UsbmuxHost();

    void reset();
    bool start(UsbmuxOutputSink* sink, UsbmuxHostListener* listener);
    void feed(const uint8_t* data, size_t len);

    UsbmuxState state() const { return state_; }
    bool isReady() const { return state_ == kMuxReady; }

    /// Initiates a TCP-like connection to `remote_port`. Returns local source port (1..65535),
    /// or 0 on failure (not ready or no free ports).
    uint16_t connectTcp(uint16_t remote_port);
    bool isTcpConnected(uint16_t local_port) const;
    bool sendTcpData(uint16_t local_port, const uint8_t* data, size_t len);
    void closeTcp(uint16_t local_port, bool abort_rst = false);

private:
    struct TcpConn {
        uint16_t local_port;
        uint16_t remote_port;
        uint32_t next_seq;
        uint32_t next_ack;
        bool connected;
        bool closed;

        TcpConn()
            : local_port(0U),
              remote_port(0U),
              next_seq(0U),
              next_ack(0U),
              connected(false),
              closed(false) {}
    };

    bool sendRaw(const uint8_t* data, size_t len);
    bool sendMuxFrame(uint32_t protocol, const uint8_t* payload, size_t payload_len);
    bool sendTcpSegment(uint16_t local_port,
                        uint16_t remote_port,
                        uint32_t seq,
                        uint32_t ack,
                        uint8_t flags,
                        const uint8_t* payload,
                        size_t payload_len);
    void handleHandshakeFrame(const UsbmuxFrame& frame);
    void handleTcpFrame(const UsbmuxFrame& frame);
    uint16_t allocateLocalPort();
    void fail(const std::string& reason);

    UsbmuxOutputSink* sink_;
    UsbmuxHostListener* listener_;
    UsbmuxState state_;
    UsbmuxFrameBuffer rx_buf_;
    uint16_t next_mux_seq_;
    uint16_t last_rx_mux_seq_;
    uint16_t next_local_port_;
    size_t stale_handshake_frames_;
    std::map<uint16_t, TcpConn> conns_;
};

}  // namespace usbmux
}  // namespace carplay

#endif  // CARPLAY_USBMUX_HPP
