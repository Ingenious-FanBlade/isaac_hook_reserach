#pragma once

#include "protocol.hpp"

namespace isaac_sync::v1 {

struct HandshakeConfig {
    Hash256 build_hash{};
    Hash256 roster_hash{};
    Hash256 manifest_hash{};
    std::uint64_t local_steam_id = 0;
    std::uint64_t remote_steam_id = 0;
    std::uint32_t local_online_frame = 0;
    std::uint16_t lead_frames = kLeadFrames;
    std::uint16_t max_batch_records = kMaxBatchRecords;
};

class IHandshakeTransport {
public:
    virtual ~IHandshakeTransport() = default;
    virtual bool Send(const PacketBuffer& packet) = 0;
};

class SessionHandshake {
public:
    explicit SessionHandshake(IHandshakeTransport& transport);

    bool Start(const HandshakeConfig& config, const SessionId& coordinator_session);
    bool Receive(const void* packet, std::size_t packet_size, std::uint32_t local_online_frame);
    bool MarkActivationFrameReady(bool local_record_ready, bool remote_record_ready);
    void Reset();

    RuntimeState State() const { return state_; }
    ErrorCode Error() const { return error_; }
    const char* ErrorText() const { return error_text_.c_str(); }
    bool IsCoordinator() const { return coordinator_; }
    bool Committed() const;
    std::uint32_t ActivationFrame() const { return activation_frame_; }
    std::uint64_t SentPackets() const { return sent_packets_; }
    std::uint64_t ReceivedPackets() const { return received_packets_; }

private:
    bool SendHello(MessageKind kind, std::uint32_t online_frame);
    bool SendActivate(MessageKind kind);
    bool ValidateHello(const HelloPayloadV1& payload);
    bool Fail(ErrorCode code, const char* text);
    bool ComputeHandshakeHash(Hash256& output) const;

    IHandshakeTransport& transport_;
    HandshakeConfig config_{};
    SessionId session_{};
    RuntimeState state_ = RuntimeState::Dormant;
    ErrorCode error_ = ErrorCode::None;
    std::string error_text_;
    bool coordinator_ = false;
    bool session_bound_ = false;
    bool local_record_ready_ = false;
    bool remote_record_ready_ = false;
    bool activate_ack_received_ = false;
    bool activate_ack_sent_ = false;
    std::uint32_t remote_hello_frame_ = 0;
    std::uint32_t activation_frame_ = 0;
    std::uint64_t next_send_sequence_ = 1;
    std::uint64_t next_receive_sequence_ = 1;
    std::uint64_t sent_packets_ = 0;
    std::uint64_t received_packets_ = 0;
};

} // namespace isaac_sync::v1
