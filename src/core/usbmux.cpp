#include "carplay/usbmux.hpp"

#include <cstring>
#include <sstream>

namespace carplay {
namespace usbmux {

namespace {

static const size_t kOptionalPaddingBytes = 4U;
static const uint8_t kDiagnosticTextSubtype = 4U;
static const size_t kMaxDiagnosticPayloadBytes = 1024U;

uint16_t readU16Be(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) |
                                 static_cast<uint16_t>(p[1]));
}

uint32_t readU32Be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void writeU16Be(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xffU);
    p[1] = static_cast<uint8_t>(v & 0xffU);
}

void writeU32Be(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xffU);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xffU);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xffU);
    p[3] = static_cast<uint8_t>(v & 0xffU);
}

bool isDiagnosticTextPayload(const uint8_t* data, size_t len) {
    if (len < 2U || len > kMaxDiagnosticPayloadBytes) {
        return false;
    }
    if (data[0] != kDiagnosticTextSubtype) {
        return false;
    }
    for (size_t i = 1U; i < len; ++i) {
        if (data[i] < 0x20U || data[i] > 0x7eU) {
            return false;
        }
    }
    return true;
}

}  // namespace

// ------------------------------------------------------------------------------------------------
// UsbmuxFrameBuffer
// ------------------------------------------------------------------------------------------------

UsbmuxFrameBuffer::UsbmuxFrameBuffer()
    : has_prev_padding_candidate_(false),
      padding_skipped_(0U) {}

void UsbmuxFrameBuffer::reset() {
    buffer_.clear();
    has_prev_padding_candidate_ = false;
    prev_padding_candidate_ = UsbmuxFrame();
    padding_skipped_ = 0U;
}

void UsbmuxFrameBuffer::append(const uint8_t* data, size_t len) {
    if (data != NULL && len > 0U) {
        buffer_.insert(buffer_.end(), data, data + len);
    }
}

bool UsbmuxFrameBuffer::canHaveOptionalReplyPadding(const UsbmuxFrame& frame) const {
    if (frame.protocol == kProtoVersion &&
        frame.length == kVersionMessageBytes &&
        frame.word8 == kUsbmuxVersion) {
        return true;
    }
    if (frame.protocol == kProtoDiagnostic && frame.word8 == kRxMagic) {
        return !frame.payload.empty() &&
               isDiagnosticTextPayload(&frame.payload[0], frame.payload.size());
    }
    if (frame.protocol != kProtoTcp ||
        frame.word8 != kRxMagic ||
        frame.payload.size() < kTcpHeaderBytes) {
        return false;
    }
    const size_t tcp_hdr_bytes = static_cast<size_t>((frame.payload[12] >> 4) & 0x0fU) * 4U;
    if (tcp_hdr_bytes < kTcpHeaderBytes || tcp_hdr_bytes > frame.payload.size()) {
        return false;
    }
    const uint16_t src_port = readU16Be(&frame.payload[0]);
    const uint16_t dst_port = readU16Be(&frame.payload[2]);
    return src_port != 0U && dst_port != 0U;
}

bool UsbmuxFrameBuffer::tryRecoverOptionalPadding(size_t& out_skip) {
    out_skip = 0U;
    if (!has_prev_padding_candidate_) {
        return false;
    }
    if (readU32Be(&buffer_[0]) == kProtoTcp) {
        return false;
    }
    if (buffer_.size() < kOptionalPaddingBytes + kMuxHeaderBytes) {
        return false;
    }
    const uint32_t next_proto = readU32Be(&buffer_[kOptionalPaddingBytes]);
    const uint32_t next_len = readU32Be(&buffer_[kOptionalPaddingBytes + 4U]);
    const uint32_t next_word8 = readU32Be(&buffer_[kOptionalPaddingBytes + 8U]);

    if (next_proto == kProtoVersion &&
        next_len == kVersionMessageBytes &&
        next_word8 == kUsbmuxVersion) {
        out_skip = kOptionalPaddingBytes;
        return true;
    }
    if (next_word8 != kRxMagic) {
        return false;
    }
    if (next_proto == kProtoTcp &&
        next_len >= kMuxHeaderBytes + kTcpHeaderBytes &&
        next_len <= kMaxFrameBytes) {
        if (buffer_.size() < kOptionalPaddingBytes + kMuxHeaderBytes + kTcpHeaderBytes) {
            return false;
        }
        const uint8_t* tcp = &buffer_[kOptionalPaddingBytes + kMuxHeaderBytes];
        const size_t tcp_hdr_bytes = static_cast<size_t>((tcp[12] >> 4) & 0x0fU) * 4U;
        if (tcp_hdr_bytes >= kTcpHeaderBytes &&
            tcp_hdr_bytes <= static_cast<size_t>(next_len) - kMuxHeaderBytes &&
            readU16Be(tcp) != 0U &&
            readU16Be(tcp + 2) != 0U) {
            out_skip = kOptionalPaddingBytes;
            return true;
        }
        return false;
    }
    if (next_proto == kProtoDiagnostic &&
        next_len >= kMuxHeaderBytes + 2U &&
        next_len <= kMuxHeaderBytes + kMaxDiagnosticPayloadBytes) {
        if (buffer_.size() < kOptionalPaddingBytes + next_len) {
            return false;
        }
        const uint8_t* diag = &buffer_[kOptionalPaddingBytes + kMuxHeaderBytes];
        if (isDiagnosticTextPayload(diag, static_cast<size_t>(next_len) - kMuxHeaderBytes)) {
            out_skip = kOptionalPaddingBytes;
            return true;
        }
    }
    return false;
}

bool UsbmuxFrameBuffer::popFrame(UsbmuxFrame& out, bool& fatal_error, std::string& error_out) {
    fatal_error = false;
    error_out.clear();

    if (buffer_.size() < kMuxHeaderBytes) {
        return false;
    }

    uint32_t length = readU32Be(&buffer_[4]);
    if (length < kMuxHeaderBytes || length > kMaxFrameBytes) {
        // Wait if we might be mid-transfer on an optional 4-byte reply trailer.
        if (has_prev_padding_candidate_ &&
            readU32Be(&buffer_[0]) != kProtoTcp &&
            buffer_.size() < kOptionalPaddingBytes + kMuxHeaderBytes) {
            return false;
        }
        if (has_prev_padding_candidate_ &&
            readU32Be(&buffer_[0]) != kProtoTcp &&
            buffer_.size() >= kOptionalPaddingBytes + kMuxHeaderBytes) {
            const uint32_t cand_proto = readU32Be(&buffer_[kOptionalPaddingBytes]);
            const uint32_t cand_len = readU32Be(&buffer_[kOptionalPaddingBytes + 4U]);
            const uint32_t cand_word8 = readU32Be(&buffer_[kOptionalPaddingBytes + 8U]);
            if (cand_word8 == kRxMagic &&
                ((cand_proto == kProtoTcp && cand_len >= kMuxHeaderBytes + kTcpHeaderBytes &&
                  cand_len <= kMaxFrameBytes &&
                  buffer_.size() < kOptionalPaddingBytes + kMuxHeaderBytes + kTcpHeaderBytes) ||
                 (cand_proto == kProtoDiagnostic && cand_len >= kMuxHeaderBytes + 2U &&
                  cand_len <= kMuxHeaderBytes + kMaxDiagnosticPayloadBytes &&
                  buffer_.size() < kOptionalPaddingBytes + cand_len))) {
                return false;
            }
        }
        size_t skip = 0U;
        if (tryRecoverOptionalPadding(skip)) {
            buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<ptrdiff_t>(skip));
            has_prev_padding_candidate_ = false;
            ++padding_skipped_;
            if (buffer_.size() < kMuxHeaderBytes) {
                return false;
            }
            length = readU32Be(&buffer_[4]);
        } else {
            std::ostringstream oss;
            oss << "invalid USBMUX frame length " << length;
            error_out = oss.str();
            fatal_error = true;
            return false;
        }
    }

    if (buffer_.size() < length) {
        return false;
    }

    out.protocol = readU32Be(&buffer_[0]);
    out.length = length;
    out.word8 = readU32Be(&buffer_[8]);
    out.sequence = readU16Be(&buffer_[12]);
    out.ack = readU16Be(&buffer_[14]);
    out.payload.assign(buffer_.begin() + static_cast<ptrdiff_t>(kMuxHeaderBytes),
                       buffer_.begin() + static_cast<ptrdiff_t>(length));
    buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<ptrdiff_t>(length));

    has_prev_padding_candidate_ = canHaveOptionalReplyPadding(out);
    if (has_prev_padding_candidate_) {
        prev_padding_candidate_ = out;
    }
    return true;
}

// ------------------------------------------------------------------------------------------------
// UsbmuxHost
// ------------------------------------------------------------------------------------------------

UsbmuxHost::UsbmuxHost()
    : sink_(NULL),
      listener_(NULL),
      state_(kMuxIdle),
      next_mux_seq_(0U),
      last_rx_mux_seq_(0U),
      next_local_port_(1U),
      stale_handshake_frames_(0U) {}

void UsbmuxHost::reset() {
    sink_ = NULL;
    listener_ = NULL;
    state_ = kMuxIdle;
    rx_buf_.reset();
    next_mux_seq_ = 0U;
    last_rx_mux_seq_ = 0U;
    next_local_port_ = 1U;
    stale_handshake_frames_ = 0U;
    conns_.clear();
}

bool UsbmuxHost::start(UsbmuxOutputSink* sink, UsbmuxHostListener* listener) {
    reset();
    if (sink == NULL) {
        return false;
    }
    sink_ = sink;
    listener_ = listener;
    state_ = kMuxAwaitingVersion;

    uint8_t ver[kVersionMessageBytes];
    std::memset(ver, 0, sizeof(ver));
    writeU32Be(ver, kProtoVersion);
    writeU32Be(ver + 4, static_cast<uint32_t>(kVersionMessageBytes));
    writeU32Be(ver + 8, kUsbmuxVersion);
    if (!sendRaw(ver, sizeof(ver))) {
        fail("failed to send USBMUX version request");
        return false;
    }
    return true;
}

bool UsbmuxHost::sendRaw(const uint8_t* data, size_t len) {
    if (sink_ == NULL || data == NULL || len == 0U) {
        return false;
    }
    return sink_->sendUsbmuxBytes(data, len);
}

bool UsbmuxHost::sendMuxFrame(uint32_t protocol, const uint8_t* payload, size_t payload_len) {
    if (kMuxHeaderBytes + payload_len > kMaxFrameBytes) {
        return false;
    }
    std::vector<uint8_t> frame(kMuxHeaderBytes + payload_len, 0U);
    writeU32Be(&frame[0], protocol);
    writeU32Be(&frame[4], static_cast<uint32_t>(frame.size()));
    writeU32Be(&frame[8], kTxMagic);
    writeU16Be(&frame[12], next_mux_seq_);
    writeU16Be(&frame[14], last_rx_mux_seq_);
    if (payload_len > 0U && payload != NULL) {
        std::memcpy(&frame[kMuxHeaderBytes], payload, payload_len);
    }
    if (!sendRaw(&frame[0], frame.size())) {
        fail("USBMUX output write failed");
        return false;
    }
    next_mux_seq_ = static_cast<uint16_t>(next_mux_seq_ + 1U);
    return true;
}

bool UsbmuxHost::sendTcpSegment(uint16_t local_port,
                                uint16_t remote_port,
                                uint32_t seq,
                                uint32_t ack,
                                uint8_t flags,
                                const uint8_t* payload,
                                size_t payload_len) {
    std::vector<uint8_t> tcp(kTcpHeaderBytes + payload_len, 0U);
    writeU16Be(&tcp[0], local_port);
    writeU16Be(&tcp[2], remote_port);
    writeU32Be(&tcp[4], seq);
    writeU32Be(&tcp[8], ack);
    tcp[12] = static_cast<uint8_t>((kTcpHeaderBytes / 4U) << 4);
    tcp[13] = flags;
    writeU16Be(&tcp[14], kTcpWindowBytes);
    if (payload_len > 0U && payload != NULL) {
        std::memcpy(&tcp[kTcpHeaderBytes], payload, payload_len);
    }
    return sendMuxFrame(kProtoTcp, &tcp[0], tcp.size());
}

void UsbmuxHost::feed(const uint8_t* data, size_t len) {
    if (state_ == kMuxIdle || state_ == kMuxFailed) {
        return;
    }
    rx_buf_.append(data, len);
    while (state_ == kMuxAwaitingVersion || state_ == kMuxReady) {
        UsbmuxFrame frame;
        bool fatal = false;
        std::string err;
        if (!rx_buf_.popFrame(frame, fatal, err)) {
            if (fatal) {
                fail(err);
            }
            break;
        }
        last_rx_mux_seq_ = frame.sequence;

        if (state_ == kMuxAwaitingVersion) {
            handleHandshakeFrame(frame);
        } else {
            if (frame.protocol == kProtoTcp) {
                handleTcpFrame(frame);
            } else if (frame.protocol == kProtoDiagnostic) {
                if (listener_ != NULL && frame.payload.size() >= 2U &&
                    isDiagnosticTextPayload(&frame.payload[0], frame.payload.size())) {
                    const std::string text(
                        reinterpret_cast<const char*>(&frame.payload[1]),
                        frame.payload.size() - 1U);
                    listener_->onUsbmuxDiagnostic(text);
                }
            }
        }
    }
}

void UsbmuxHost::handleHandshakeFrame(const UsbmuxFrame& frame) {
    if (frame.protocol == kProtoVersion &&
        frame.length == kVersionMessageBytes &&
        frame.word8 == kUsbmuxVersion) {
        const uint8_t setup_byte = kSetupValue;
        if (!sendMuxFrame(kProtoSetup, &setup_byte, 1U)) {
            return;
        }
        state_ = kMuxReady;
        if (listener_ != NULL) {
            listener_->onUsbmuxReady();
        }
        return;
    }

    if (frame.protocol == kProtoTcp && stale_handshake_frames_ < kMaxStaleHandshakeFrames) {
        ++stale_handshake_frames_;
        return;
    }

    std::ostringstream oss;
    oss << "invalid USBMUX version reply: proto=" << frame.protocol
        << " length=" << frame.length << " word8=0x" << std::hex << frame.word8;
    fail(oss.str());
}

void UsbmuxHost::handleTcpFrame(const UsbmuxFrame& frame) {
    if (frame.payload.size() < kTcpHeaderBytes) {
        fail("USBMUX TCP frame shorter than 20-byte header");
        return;
    }
    const uint8_t* p = &frame.payload[0];
    const size_t hdr_len = static_cast<size_t>((p[12] >> 4) & 0x0fU) * 4U;
    if (hdr_len < kTcpHeaderBytes || hdr_len > frame.payload.size()) {
        fail("invalid USBMUX TCP header length");
        return;
    }

    const uint16_t remote_port = readU16Be(p);
    const uint16_t local_port = readU16Be(p + 2);
    const uint32_t peer_seq = readU32Be(p + 4);
    const uint8_t flags = p[13];
    const uint8_t* tcp_data = (frame.payload.size() > hdr_len) ? (p + hdr_len) : NULL;
    const size_t tcp_data_len = frame.payload.size() - hdr_len;

    std::map<uint16_t, TcpConn>::iterator it = conns_.find(local_port);
    if (it == conns_.end() || it->second.remote_port != remote_port) {
        return;
    }

    if ((flags & kTcpRst) != 0U) {
        conns_.erase(it);
        if (listener_ != NULL) {
            listener_->onUsbmuxTcpClosed(local_port, true);
        }
        return;
    }

    TcpConn& conn = it->second;
    if (conn.closed) {
        return;
    }

    if (!conn.connected && (flags & kTcpSyn) != 0U && (flags & kTcpAck) != 0U) {
        conn.next_seq += 1U;
        conn.next_ack = peer_seq + 1U;
        conn.connected = true;
        if (!sendTcpSegment(conn.local_port, conn.remote_port, conn.next_seq, conn.next_ack,
                            kTcpAck, NULL, 0U)) {
            return;
        }
        if (listener_ != NULL) {
            listener_->onUsbmuxTcpConnected(conn.local_port, conn.remote_port);
        }
        // Handle piggybacked payload or FIN if present on SYN-ACK.
        if (conns_.find(local_port) == conns_.end()) {
            return;
        }
    }

    // Re-lookup in case onUsbmuxTcpConnected closed/replaced the connection.
    it = conns_.find(local_port);
    if (it == conns_.end() || !it->second.connected) {
        return;
    }
    TcpConn& active = it->second;

    if (tcp_data != NULL && tcp_data_len > 0U) {
        active.next_ack += static_cast<uint32_t>(tcp_data_len);
        if (!sendTcpSegment(active.local_port, active.remote_port, active.next_seq, active.next_ack,
                            kTcpAck, NULL, 0U)) {
            return;
        }
        if (listener_ != NULL) {
            listener_->onUsbmuxTcpData(local_port, tcp_data, tcp_data_len);
        }
        if (conns_.find(local_port) == conns_.end()) {
            return;
        }
    }

    if ((flags & kTcpFin) != 0U) {
        it = conns_.find(local_port);
        if (it != conns_.end()) {
            const uint16_t rport = it->second.remote_port;
            const uint32_t seq = it->second.next_seq;
            const uint32_t ack = it->second.next_ack + 1U;
            conns_.erase(it);
            (void)sendTcpSegment(local_port, rport, seq, ack, kTcpAck, NULL, 0U);
            if (listener_ != NULL) {
                listener_->onUsbmuxTcpClosed(local_port, false);
            }
        }
    }
}

uint16_t UsbmuxHost::allocateLocalPort() {
    for (uint32_t tries = 0U; tries < 65535U; ++tries) {
        const uint16_t cand = next_local_port_;
        next_local_port_ = (cand == 0xffffU) ? 1U : static_cast<uint16_t>(cand + 1U);
        if (cand != 0U && conns_.find(cand) == conns_.end()) {
            return cand;
        }
    }
    return 0U;
}

uint16_t UsbmuxHost::connectTcp(uint16_t remote_port) {
    if (state_ != kMuxReady || remote_port == 0U) {
        return 0U;
    }
    const uint16_t local_port = allocateLocalPort();
    if (local_port == 0U) {
        return 0U;
    }
    TcpConn conn;
    conn.local_port = local_port;
    conn.remote_port = remote_port;
    conn.next_seq = 0U;
    conn.next_ack = 0U;
    conn.connected = false;
    conn.closed = false;
    conns_[local_port] = conn;

    if (!sendTcpSegment(local_port, remote_port, 0U, 0U, kTcpSyn, NULL, 0U)) {
        conns_.erase(local_port);
        return 0U;
    }
    return local_port;
}

bool UsbmuxHost::isTcpConnected(uint16_t local_port) const {
    std::map<uint16_t, TcpConn>::const_iterator it = conns_.find(local_port);
    return it != conns_.end() && it->second.connected && !it->second.closed;
}

bool UsbmuxHost::sendTcpData(uint16_t local_port, const uint8_t* data, size_t len) {
    if (state_ != kMuxReady) {
        return false;
    }
    std::map<uint16_t, TcpConn>::iterator it = conns_.find(local_port);
    if (it == conns_.end() || !it->second.connected || it->second.closed) {
        return false;
    }
    if (len == 0U) {
        return true;
    }
    if (data == NULL) {
        return false;
    }

    size_t offset = 0U;
    while (offset < len) {
        const size_t chunk = (len - offset > kMaxTcpPayloadBytes) ? kMaxTcpPayloadBytes : (len - offset);
        if (!sendTcpSegment(it->second.local_port,
                            it->second.remote_port,
                            it->second.next_seq,
                            it->second.next_ack,
                            kTcpAck,
                            data + offset,
                            chunk)) {
            return false;
        }
        // Re-check map after send in case sink failed synchronously.
        it = conns_.find(local_port);
        if (it == conns_.end()) {
            return false;
        }
        it->second.next_seq += static_cast<uint32_t>(chunk);
        offset += chunk;
    }
    return true;
}

void UsbmuxHost::closeTcp(uint16_t local_port, bool abort_rst) {
    std::map<uint16_t, TcpConn>::iterator it = conns_.find(local_port);
    if (it == conns_.end()) {
        return;
    }
    const uint16_t rport = it->second.remote_port;
    const uint32_t seq = it->second.next_seq;
    const uint32_t ack = it->second.next_ack;
    const bool was_connected = it->second.connected;
    conns_.erase(it);

    if (state_ == kMuxReady) {
        const uint8_t flags = (abort_rst || !was_connected)
                                  ? static_cast<uint8_t>(kTcpRst | kTcpAck)
                                  : static_cast<uint8_t>(kTcpFin | kTcpAck);
        (void)sendTcpSegment(local_port, rport, seq, ack, flags, NULL, 0U);
    }
}

void UsbmuxHost::fail(const std::string& reason) {
    if (state_ == kMuxFailed) {
        return;
    }
    state_ = kMuxFailed;
    conns_.clear();
    if (listener_ != NULL) {
        listener_->onUsbmuxError(reason);
    }
}

}  // namespace usbmux
}  // namespace carplay
