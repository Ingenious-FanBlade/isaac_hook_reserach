#include "isaac_sync/session.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace isaac_sync::v2 {
namespace {

void AppendU16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value));
    bytes.push_back(static_cast<std::uint8_t>(value >> 8));
}

void AppendU32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        bytes.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

void AppendU64(std::vector<std::uint8_t>& bytes, std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
        bytes.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

bool IsNonzeroSession(const SessionId& session) {
    for (const auto byte : session) {
        if (byte != 0) return true;
    }
    return false;
}

ErrorCode PacketErrorCode(PacketError error) {
    switch (error) {
    case PacketError::Size:
    case PacketError::PayloadSize: return ErrorCode::PacketSize;
    case PacketError::Session: return ErrorCode::PacketSession;
    case PacketError::Sender: return ErrorCode::PacketSender;
    case PacketError::Sequence: return ErrorCode::PacketSequence;
    case PacketError::Crc: return ErrorCode::PacketCrc;
    default: return ErrorCode::PacketHeader;
    }
}

} // namespace

void RetiredSessionPacketFilter::Reset() {
    session_.fill(0);
    remote_steam_id_ = 0;
    next_receive_sequence_ = 0;
    active_ = false;
}

void RetiredSessionPacketFilter::Retire(const SessionId& session,
                                        std::uint64_t remote_steam_id,
                                        std::uint64_t next_receive_sequence) {
    Reset();
    if (!IsNonzeroSession(session) || !remote_steam_id || !next_receive_sequence) return;
    session_ = session;
    remote_steam_id_ = remote_steam_id;
    next_receive_sequence_ = next_receive_sequence;
    active_ = true;
}

RetiredPacketResult RetiredSessionPacketFilter::Consume(
        const void* packet, std::size_t packet_size, std::uint64_t remote_steam_id,
        DecodedPacket& decoded) {
    decoded = {};
    if (!active_ || remote_steam_id != remote_steam_id_ ||
        !packet || packet_size < sizeof(SidecarHeaderV1)) {
        return RetiredPacketResult::NotRetired;
    }
    SidecarHeaderV1 header{};
    std::memcpy(&header, packet, sizeof(header));
    if (std::memcmp(header.session_id, session_.data(), session_.size()) != 0) {
        return RetiredPacketResult::NotRetired;
    }
    const PacketExpectations expected{&session_, remote_steam_id_,
                                      next_receive_sequence_, false};
    if (DecodePacket(packet, packet_size, expected, decoded) != PacketError::None) {
        return RetiredPacketResult::Invalid;
    }
    if (next_receive_sequence_ != UINT64_MAX) ++next_receive_sequence_;
    return RetiredPacketResult::Discarded;
}

SessionProtocolEngine::SessionProtocolEngine(ISessionTransport& transport,
                                             ISessionCallbacks& callbacks)
    : transport_(transport), callbacks_(callbacks) {}

void SessionProtocolEngine::Reset() {
    config_ = {};
    session_.fill(0);
    state_ = RuntimeState::Dormant;
    error_ = ErrorCode::None;
    error_text_.clear();
    coordinator_ = false;
    session_bound_ = false;
    local_record_ready_ = false;
    remote_record_ready_ = false;
    responder_ack_sent_ = false;
    peer_prepared_ = false;
    coordinator_echo_sent_ = false;
    committed_ = false;
    abort_sent_ = false;
    goodbye_sent_ = false;
    remote_hello_frame_ = 0;
    activation_frame_ = 0;
    state_enter_ms_ = 0;
    next_send_sequence_ = 1;
    next_receive_sequence_ = 1;
    sent_packets_ = 0;
    received_packets_ = 0;
}

bool SessionProtocolEngine::Start(const SessionConfig& config,
                                  const SessionId& coordinator_session,
                                  std::uint64_t now_ms) {
    Reset();
    if (!config.local_steam_id || !config.remote_steam_id ||
        config.local_steam_id == config.remote_steam_id ||
        config.lead_frames != kLeadFrames ||
        config.max_batch_records != kMaxBatchRecords) {
        return Fail(ErrorCode::HandshakeMismatch, "invalid local session configuration", false);
    }
    config_ = config;
    coordinator_ = config.local_steam_id < config.remote_steam_id;
    state_ = RuntimeState::Discovering;
    state_enter_ms_ = now_ms;
    if (!coordinator_) return true;
    if (!IsNonzeroSession(coordinator_session)) {
        return Fail(ErrorCode::HandshakeMismatch, "coordinator requires a nonzero session", false);
    }
    session_ = coordinator_session;
    session_bound_ = true;
    if (!SendHello(MessageKind::Hello, config.local_online_frame)) return false;
    state_ = RuntimeState::Hello;
    return true;
}

bool SessionProtocolEngine::Fail(ErrorCode code, const char* text, bool notify_remote) {
    const bool fatal = state_ == RuntimeState::Active || state_ == RuntimeState::FailedFatal;
    if (notify_remote && session_bound_ && !abort_sent_) SendAbort();
    state_ = fatal ? RuntimeState::FailedFatal : RuntimeState::FailedPreActive;
    error_ = code;
    error_text_ = text ? text : "session failed";
    return false;
}

bool SessionProtocolEngine::SendAbort() {
    if (abort_sent_ || !session_bound_) return true;
    PacketBuffer packet{};
    if (!EncodePacket(MessageKind::Abort, session_, config_.local_steam_id,
                      next_send_sequence_, nullptr, 0, packet) || !transport_.Send(packet)) {
        return false;
    }
    ++next_send_sequence_;
    ++sent_packets_;
    abort_sent_ = true;
    return true;
}

bool SessionProtocolEngine::SendGoodbye() {
    if (goodbye_sent_ || !session_bound_) return true;
    PacketBuffer packet{};
    if (!EncodePacket(MessageKind::Goodbye, session_, config_.local_steam_id,
                      next_send_sequence_, nullptr, 0, packet) || !transport_.Send(packet)) {
        return false;
    }
    ++next_send_sequence_;
    ++sent_packets_;
    goodbye_sent_ = true;
    return true;
}

bool SessionProtocolEngine::EndGracefully() {
    if (state_ == RuntimeState::Stopping || state_ == RuntimeState::Stopped ||
        state_ == RuntimeState::Dormant) {
        return true;
    }
    if (state_ == RuntimeState::FailedFatal) return false;
    const bool sent = !session_bound_ || SendGoodbye();
    state_ = RuntimeState::Stopping;
    error_ = ErrorCode::None;
    error_text_ = "sidecar session ended normally";
    return sent;
}

bool SessionProtocolEngine::SendHello(MessageKind kind, std::uint32_t online_frame) {
    HelloPayloadV1 payload{};
    std::memcpy(payload.build_hash, config_.build_hash.data(), config_.build_hash.size());
    std::memcpy(payload.roster_hash, config_.roster_hash.data(), config_.roster_hash.size());
    std::memcpy(payload.manifest_hash, config_.manifest_hash.data(), config_.manifest_hash.size());
    payload.online_frame = online_frame;
    payload.lead_frames = config_.lead_frames;
    payload.max_batch_records = config_.max_batch_records;
    PacketBuffer packet{};
    if (!EncodePacket(kind, session_, config_.local_steam_id, next_send_sequence_,
                      &payload, sizeof(payload), packet) || !transport_.Send(packet)) {
        return Fail(ErrorCode::TransportFailure, "failed to send HELLO packet", false);
    }
    ++next_send_sequence_;
    ++sent_packets_;
    return true;
}

bool SessionProtocolEngine::ComputeHandshakeHash(Hash256& output) const {
    std::uint64_t first = config_.local_steam_id;
    std::uint64_t second = config_.remote_steam_id;
    if (second < first) std::swap(first, second);
    std::vector<std::uint8_t> bytes;
    AppendU16(bytes, kProtocolVersion);
    bytes.insert(bytes.end(), session_.begin(), session_.end());
    AppendU64(bytes, first);
    AppendU64(bytes, second);
    bytes.insert(bytes.end(), config_.build_hash.begin(), config_.build_hash.end());
    bytes.insert(bytes.end(), config_.roster_hash.begin(), config_.roster_hash.end());
    bytes.insert(bytes.end(), config_.manifest_hash.begin(), config_.manifest_hash.end());
    AppendU16(bytes, config_.lead_frames);
    AppendU16(bytes, config_.max_batch_records);
    AppendU32(bytes, activation_frame_);
    return Sha256(bytes.data(), bytes.size(), output);
}

bool SessionProtocolEngine::SendActivate(MessageKind kind) {
    ActivatePayloadV1 payload{};
    payload.activation_frame = activation_frame_;
    payload.lead_frames = config_.lead_frames;
    Hash256 hash{};
    if (!ComputeHandshakeHash(hash)) {
        return Fail(ErrorCode::HandshakeMismatch, "handshake hash calculation failed", false);
    }
    std::memcpy(payload.handshake_hash, hash.data(), hash.size());
    PacketBuffer packet{};
    if (!EncodePacket(kind, session_, config_.local_steam_id, next_send_sequence_,
                      &payload, sizeof(payload), packet) || !transport_.Send(packet)) {
        return Fail(ErrorCode::TransportFailure, "failed to send activation packet", false);
    }
    ++next_send_sequence_;
    ++sent_packets_;
    return true;
}

bool SessionProtocolEngine::ValidateHello(const HelloPayloadV1& payload) const {
    return std::memcmp(payload.build_hash, config_.build_hash.data(), config_.build_hash.size()) == 0 &&
           std::memcmp(payload.roster_hash, config_.roster_hash.data(), config_.roster_hash.size()) == 0 &&
           std::memcmp(payload.manifest_hash, config_.manifest_hash.data(), config_.manifest_hash.size()) == 0 &&
           payload.lead_frames == config_.lead_frames &&
           payload.max_batch_records == config_.max_batch_records && payload.capabilities == 0;
}

bool SessionProtocolEngine::ValidateActivate(const ActivatePayloadV1& payload) const {
    Hash256 expected{};
    return payload.activation_frame == activation_frame_ &&
           payload.lead_frames == config_.lead_frames && payload.reserved == 0 &&
           ComputeHandshakeHash(expected) &&
           std::memcmp(payload.handshake_hash, expected.data(), expected.size()) == 0;
}

void SessionProtocolEngine::EnterWarmup(std::uint64_t now_ms) {
    state_ = RuntimeState::Warmup;
    state_enter_ms_ = now_ms;
}

bool SessionProtocolEngine::Receive(const void* packet, std::size_t packet_size,
                                    std::uint32_t local_online_frame,
                                    std::uint64_t now_ms) {
    if (state_ == RuntimeState::Dormant || state_ == RuntimeState::FailedPreActive ||
        state_ == RuntimeState::FailedFatal) {
        return Fail(ErrorCode::HandshakeState, "packet received outside a live session", false);
    }
    PacketExpectations expectations{};
    expectations.session = session_bound_ ? &session_ : nullptr;
    expectations.sender_steam_id = config_.remote_steam_id;
    expectations.next_sequence = next_receive_sequence_;
    expectations.allow_unbound_hello = !session_bound_ && !coordinator_ &&
                                        state_ == RuntimeState::Discovering;
    DecodedPacket decoded{};
    const PacketError packet_error = DecodePacket(packet, packet_size, expectations, decoded);
    if (packet_error != PacketError::None) {
        return Fail(PacketErrorCode(packet_error), "packet validation failed");
    }
    if (!session_bound_) {
        SessionId received_session{};
        std::memcpy(received_session.data(), decoded.header.session_id,
                    received_session.size());
        if (!IsNonzeroSession(received_session)) {
            return Fail(ErrorCode::PacketSession, "unbound HELLO used a zero session ID");
        }
        std::memcpy(session_.data(), decoded.header.session_id, session_.size());
        session_bound_ = true;
    }
    ++next_receive_sequence_;
    ++received_packets_;
    const auto kind = static_cast<MessageKind>(decoded.header.kind);

    if (kind == MessageKind::Abort) {
        if (decoded.payload_size != 0) {
            return Fail(ErrorCode::PacketSize, "ABORT payload must be empty", false);
        }
        return Fail(state_ == RuntimeState::Active ? ErrorCode::FrameStateViolation
                                                   : ErrorCode::HandshakeState,
                    "remote aborted the sidecar session", false);
    }
    if (kind == MessageKind::Goodbye) {
        if (decoded.payload_size != 0) {
            return Fail(ErrorCode::PacketSize, "GOODBYE payload must be empty", false);
        }
        state_ = RuntimeState::Stopping;
        error_ = ErrorCode::None;
        error_text_ = "remote ended the sidecar session";
        return true;
    }
    if (kind == MessageKind::FrameBatch) {
        if (state_ != RuntimeState::Warmup && state_ != RuntimeState::Active) {
            return Fail(ErrorCode::HandshakeState, "FRAME_BATCH arrived before WARMUP");
        }
        DecodedFrameBatch batch{};
        const auto batch_error = DecodeFrameBatch(decoded, batch);
        if (batch_error != FrameBatchError::None) {
            return Fail(batch_error == FrameBatchError::Overflow
                            ? ErrorCode::FrameWindow : ErrorCode::FrameBatchSize,
                        "FRAME_BATCH payload validation failed");
        }
        const ErrorCode callback_error = callbacks_.OnFrameBatch(batch, local_online_frame);
        if (callback_error != ErrorCode::None) {
            return Fail(callback_error, "FRAME_BATCH was rejected by the frame store");
        }
        return true;
    }
    if (kind == MessageKind::Hello && !coordinator_ &&
        state_ == RuntimeState::Discovering) {
        if (decoded.payload_size != sizeof(HelloPayloadV1)) {
            return Fail(ErrorCode::PacketSize, "HELLO payload size mismatch");
        }
        HelloPayloadV1 payload{};
        std::memcpy(&payload, decoded.payload, sizeof(payload));
        if (!ValidateHello(payload)) return Fail(ErrorCode::HandshakeMismatch, "HELLO mismatch");
        remote_hello_frame_ = payload.online_frame;
        if (!SendHello(MessageKind::HelloAck, local_online_frame)) return false;
        state_ = RuntimeState::Hello;
        state_enter_ms_ = now_ms;
        return true;
    }
    if (kind == MessageKind::HelloAck && coordinator_ && state_ == RuntimeState::Hello) {
        if (decoded.payload_size != sizeof(HelloPayloadV1)) {
            return Fail(ErrorCode::PacketSize, "HELLO_ACK payload size mismatch");
        }
        HelloPayloadV1 payload{};
        std::memcpy(&payload, decoded.payload, sizeof(payload));
        if (!ValidateHello(payload)) return Fail(ErrorCode::HandshakeMismatch, "HELLO_ACK mismatch");
        remote_hello_frame_ = payload.online_frame;
        const std::uint32_t latest = (std::max)(local_online_frame, remote_hello_frame_);
        if (latest > UINT32_MAX - 60u) {
            return Fail(ErrorCode::HandshakeActivationFrame, "activation frame overflow");
        }
        activation_frame_ = latest + 60u;
        if (!SendActivate(MessageKind::Activate)) return false;
        EnterWarmup(now_ms);
        return true;
    }
    if (kind == MessageKind::Activate && !coordinator_ && state_ == RuntimeState::Hello) {
        if (decoded.payload_size != sizeof(ActivatePayloadV1)) {
            return Fail(ErrorCode::PacketSize, "ACTIVATE payload size mismatch");
        }
        ActivatePayloadV1 payload{};
        std::memcpy(&payload, decoded.payload, sizeof(payload));
        if (local_online_frame > UINT32_MAX - config_.lead_frames ||
            payload.activation_frame < local_online_frame + config_.lead_frames) {
            return Fail(ErrorCode::HandshakeActivationFrame, "ACTIVATE frame is too early");
        }
        activation_frame_ = payload.activation_frame;
        if (!ValidateActivate(payload)) {
            return Fail(ErrorCode::HandshakeMismatch, "ACTIVATE mismatch");
        }
        EnterWarmup(now_ms);
        return true;
    }
    if (kind == MessageKind::ActivateAck && state_ == RuntimeState::Warmup) {
        if (decoded.payload_size != sizeof(ActivatePayloadV1)) {
            return Fail(ErrorCode::PacketSize, "ACTIVATE_ACK payload size mismatch");
        }
        ActivatePayloadV1 payload{};
        std::memcpy(&payload, decoded.payload, sizeof(payload));
        if (!ValidateActivate(payload)) {
            return Fail(ErrorCode::ActivationCommitMismatch, "ACTIVATE_ACK mismatch");
        }
        if (coordinator_) {
            peer_prepared_ = true;
            return TryAdvanceCommit();
        }
        if (!responder_ack_sent_) {
            return Fail(ErrorCode::ActivationCommitMismatch,
                        "coordinator ACK echo arrived before responder preparation");
        }
        committed_ = true;
        return true;
    }
    return Fail(ErrorCode::HandshakeState, "unexpected packet for current session state");
}

bool SessionProtocolEngine::TryAdvanceCommit() {
    if (state_ != RuntimeState::Warmup) return false;
    if (!local_record_ready_ || !remote_record_ready_) return true;
    if (!coordinator_) {
        if (!responder_ack_sent_) {
            if (!SendActivate(MessageKind::ActivateAck)) return false;
            responder_ack_sent_ = true;
        }
        return true;
    }
    if (peer_prepared_ && !coordinator_echo_sent_) {
        if (!SendActivate(MessageKind::ActivateAck)) return false;
        coordinator_echo_sent_ = true;
        committed_ = true;
    }
    return true;
}

bool SessionProtocolEngine::SetActivationRecordsReady(bool local_ready, bool remote_ready) {
    if (state_ != RuntimeState::Warmup) {
        return Fail(ErrorCode::HandshakeState, "activation readiness supplied outside WARMUP");
    }
    local_record_ready_ = local_record_ready_ || local_ready;
    remote_record_ready_ = remote_record_ready_ || remote_ready;
    return TryAdvanceCommit();
}

bool SessionProtocolEngine::SendFrameBatch(std::uint32_t first_frame,
                                           const CustomFrameOpV1* records,
                                           std::uint16_t count) {
    if (state_ != RuntimeState::Warmup && state_ != RuntimeState::Active) {
        return Fail(ErrorCode::HandshakeState, "frame send attempted outside WARMUP/ACTIVE");
    }
    PacketBuffer packet{};
    if (!EncodeFrameBatch(session_, config_.local_steam_id, next_send_sequence_, first_frame,
                          records, count, packet) || !transport_.Send(packet)) {
        return Fail(ErrorCode::TransportFailure, "failed to send FRAME_BATCH");
    }
    ++next_send_sequence_;
    ++sent_packets_;
    return true;
}

bool SessionProtocolEngine::Tick(std::uint32_t, std::uint64_t now_ms) {
    if ((state_ == RuntimeState::Discovering || state_ == RuntimeState::Hello) &&
        now_ms - state_enter_ms_ >= kHandshakeTimeoutMs) {
        return Fail(ErrorCode::HandshakeTimeout, "HELLO/ACTIVATE handshake timed out");
    }
    if (state_ == RuntimeState::Warmup && !committed_ &&
        now_ms - state_enter_ms_ >= kHandshakeTimeoutMs) {
        return Fail(ErrorCode::ActivationBarrierTimeout, "activation commit timed out");
    }
    return true;
}

bool SessionProtocolEngine::FailExternal(ErrorCode code, const char* text) {
    return Fail(code, text);
}

bool SessionProtocolEngine::BarrierRequired(std::uint32_t frame) const {
    return state_ == RuntimeState::Warmup && activation_frame_ != 0 &&
           frame >= activation_frame_ && !committed_;
}

bool SessionProtocolEngine::ActivateIfReady(std::uint32_t frame) {
    if (state_ == RuntimeState::Active) return true;
    if (state_ != RuntimeState::Warmup || !committed_ || frame < activation_frame_) return false;
    state_ = RuntimeState::Active;
    return true;
}

} // namespace isaac_sync::v2
