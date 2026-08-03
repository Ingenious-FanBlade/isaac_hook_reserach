#include "isaac_sync/handshake.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace isaac_sync::v1 {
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

bool IsNonzeroSession(const SessionId& session) {
    for (const auto byte : session) {
        if (byte != 0) return true;
    }
    return false;
}

} // namespace

SessionHandshake::SessionHandshake(IHandshakeTransport& transport) : transport_(transport) {}

void SessionHandshake::Reset() {
    config_ = {};
    session_.fill(0);
    state_ = RuntimeState::Dormant;
    error_ = ErrorCode::None;
    error_text_.clear();
    coordinator_ = false;
    session_bound_ = false;
    local_record_ready_ = false;
    remote_record_ready_ = false;
    activate_ack_received_ = false;
    activate_ack_sent_ = false;
    remote_hello_frame_ = 0;
    activation_frame_ = 0;
    next_send_sequence_ = 1;
    next_receive_sequence_ = 1;
    sent_packets_ = 0;
    received_packets_ = 0;
}

bool SessionHandshake::Start(const HandshakeConfig& config, const SessionId& coordinator_session) {
    Reset();
    if (!config.local_steam_id || !config.remote_steam_id ||
        config.local_steam_id == config.remote_steam_id || config.lead_frames != kLeadFrames ||
        config.max_batch_records != kMaxBatchRecords) {
        return Fail(ErrorCode::HandshakeMismatch, "invalid local handshake configuration");
    }
    config_ = config;
    coordinator_ = config.local_steam_id < config.remote_steam_id;
    state_ = RuntimeState::Discovering;
    if (!coordinator_) return true;
    if (!IsNonzeroSession(coordinator_session)) {
        return Fail(ErrorCode::HandshakeMismatch, "coordinator requires a nonzero session");
    }
    session_ = coordinator_session;
    session_bound_ = true;
    if (!SendHello(MessageKind::Hello, config.local_online_frame)) return false;
    state_ = RuntimeState::Hello;
    return true;
}

bool SessionHandshake::Fail(ErrorCode code, const char* text) {
    state_ = RuntimeState::FailedPreActive;
    error_ = code;
    error_text_ = text ? text : "handshake failed";
    return false;
}

bool SessionHandshake::SendHello(MessageKind kind, std::uint32_t online_frame) {
    HelloPayloadV1 payload{};
    std::memcpy(payload.build_hash, config_.build_hash.data(), config_.build_hash.size());
    std::memcpy(payload.roster_hash, config_.roster_hash.data(), config_.roster_hash.size());
    std::memcpy(payload.manifest_hash, config_.manifest_hash.data(), config_.manifest_hash.size());
    payload.online_frame = online_frame;
    payload.lead_frames = config_.lead_frames;
    payload.max_batch_records = config_.max_batch_records;
    payload.capabilities = 0;
    PacketBuffer packet;
    if (!EncodePacket(kind, session_, config_.local_steam_id, next_send_sequence_,
                      &payload, sizeof(payload), packet) || !transport_.Send(packet)) {
        return Fail(ErrorCode::TransportFailure, "failed to send HELLO packet");
    }
    ++next_send_sequence_;
    ++sent_packets_;
    return true;
}

bool SessionHandshake::ComputeHandshakeHash(Hash256& output) const {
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

bool SessionHandshake::SendActivate(MessageKind kind) {
    ActivatePayloadV1 payload{};
    payload.activation_frame = activation_frame_;
    payload.lead_frames = config_.lead_frames;
    payload.reserved = 0;
    Hash256 hash{};
    if (!ComputeHandshakeHash(hash)) return Fail(ErrorCode::HandshakeMismatch, "hash calculation failed");
    std::memcpy(payload.handshake_hash, hash.data(), hash.size());
    PacketBuffer packet;
    if (!EncodePacket(kind, session_, config_.local_steam_id, next_send_sequence_,
                      &payload, sizeof(payload), packet) || !transport_.Send(packet)) {
        return Fail(ErrorCode::TransportFailure, "failed to send ACTIVATE packet");
    }
    ++next_send_sequence_;
    ++sent_packets_;
    return true;
}

bool SessionHandshake::ValidateHello(const HelloPayloadV1& payload) {
    return std::memcmp(payload.build_hash, config_.build_hash.data(), config_.build_hash.size()) == 0 &&
           std::memcmp(payload.roster_hash, config_.roster_hash.data(), config_.roster_hash.size()) == 0 &&
           std::memcmp(payload.manifest_hash, config_.manifest_hash.data(), config_.manifest_hash.size()) == 0 &&
           payload.lead_frames == config_.lead_frames &&
           payload.max_batch_records == config_.max_batch_records && payload.capabilities == 0;
}

bool SessionHandshake::Receive(const void* packet, std::size_t packet_size,
                               std::uint32_t local_online_frame) {
    if (state_ == RuntimeState::Dormant || state_ == RuntimeState::FailedPreActive) {
        return Fail(ErrorCode::HandshakeState, "packet received outside an active handshake");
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
        std::memcpy(session_.data(), decoded.header.session_id, session_.size());
        session_bound_ = true;
    }
    ++next_receive_sequence_;
    ++received_packets_;
    const auto kind = static_cast<MessageKind>(decoded.header.kind);

    if (kind == MessageKind::Abort) {
        return Fail(ErrorCode::HandshakeState, "remote aborted before activation");
    }

    if (kind == MessageKind::Hello && !coordinator_ && state_ == RuntimeState::Discovering) {
        if (decoded.payload_size != sizeof(HelloPayloadV1)) {
            return Fail(ErrorCode::PacketSize, "HELLO payload size mismatch");
        }
        HelloPayloadV1 payload{};
        std::memcpy(&payload, decoded.payload, sizeof(payload));
        if (!ValidateHello(payload)) return Fail(ErrorCode::HandshakeMismatch, "HELLO mismatch");
        remote_hello_frame_ = payload.online_frame;
        if (!SendHello(MessageKind::HelloAck, local_online_frame)) return false;
        state_ = RuntimeState::Hello;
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
        activation_frame_ = (std::max)(local_online_frame, remote_hello_frame_) + 60;
        if (!SendActivate(MessageKind::Activate)) return false;
        state_ = RuntimeState::Warmup;
        return true;
    }

    if (kind == MessageKind::Activate && !coordinator_ && state_ == RuntimeState::Hello) {
        if (decoded.payload_size != sizeof(ActivatePayloadV1)) {
            return Fail(ErrorCode::PacketSize, "ACTIVATE payload size mismatch");
        }
        ActivatePayloadV1 payload{};
        std::memcpy(&payload, decoded.payload, sizeof(payload));
        if (payload.lead_frames != config_.lead_frames || payload.reserved != 0 ||
            payload.activation_frame < local_online_frame + config_.lead_frames) {
            return Fail(ErrorCode::HandshakeActivationFrame, "ACTIVATE frame is too early");
        }
        activation_frame_ = payload.activation_frame;
        Hash256 expected_hash{};
        if (!ComputeHandshakeHash(expected_hash) ||
            std::memcmp(payload.handshake_hash, expected_hash.data(), expected_hash.size()) != 0) {
            return Fail(ErrorCode::HandshakeMismatch, "ACTIVATE hash mismatch");
        }
        state_ = RuntimeState::Warmup;
        return true;
    }

    if (kind == MessageKind::ActivateAck && coordinator_ && state_ == RuntimeState::Warmup) {
        if (decoded.payload_size != sizeof(ActivatePayloadV1)) {
            return Fail(ErrorCode::PacketSize, "ACTIVATE_ACK payload size mismatch");
        }
        ActivatePayloadV1 payload{};
        std::memcpy(&payload, decoded.payload, sizeof(payload));
        Hash256 expected_hash{};
        if (payload.activation_frame != activation_frame_ ||
            payload.lead_frames != config_.lead_frames || payload.reserved != 0 ||
            !ComputeHandshakeHash(expected_hash) ||
            std::memcmp(payload.handshake_hash, expected_hash.data(), expected_hash.size()) != 0) {
            return Fail(ErrorCode::HandshakeMismatch, "ACTIVATE_ACK mismatch");
        }
        activate_ack_received_ = true;
        return true;
    }

    return Fail(ErrorCode::HandshakeState, "unexpected packet for handshake state");
}

bool SessionHandshake::MarkActivationFrameReady(bool local_record_ready,
                                                bool remote_record_ready) {
    if (state_ != RuntimeState::Warmup) {
        return Fail(ErrorCode::HandshakeState, "activation records supplied outside WARMUP");
    }
    local_record_ready_ = local_record_ready_ || local_record_ready;
    remote_record_ready_ = remote_record_ready_ || remote_record_ready;
    if (!coordinator_ && local_record_ready_ && remote_record_ready_ && !activate_ack_sent_) {
        if (!SendActivate(MessageKind::ActivateAck)) return false;
        activate_ack_sent_ = true;
    }
    return true;
}

bool SessionHandshake::Committed() const {
    if (state_ != RuntimeState::Warmup || !local_record_ready_ || !remote_record_ready_) return false;
    return coordinator_ ? activate_ack_received_ : activate_ack_sent_;
}

} // namespace isaac_sync::v1
