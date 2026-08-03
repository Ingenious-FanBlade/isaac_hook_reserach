#pragma once

#include "protocol.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace isaac_sync::v2 {

constexpr std::uint64_t kHandshakeTimeoutMs = 10000;
constexpr std::uint32_t kRosterEndConfirmations = 2;

class RosterEndTracker {
public:
    bool ObserveMissing() {
        if (observations_ < kRosterEndConfirmations) ++observations_;
        return observations_ >= kRosterEndConfirmations;
    }
    void ObserveReady() { observations_ = 0; }
    void Reset() { observations_ = 0; }
    std::uint32_t Observations() const { return observations_; }

private:
    std::uint32_t observations_ = 0;
};

enum class RetiredPacketResult {
    NotRetired,
    Discarded,
    Invalid,
};

class RetiredSessionPacketFilter {
public:
    void Reset();
    void Retire(const SessionId& session, std::uint64_t remote_steam_id,
                std::uint64_t next_receive_sequence);
    RetiredPacketResult Consume(const void* packet, std::size_t packet_size,
                                std::uint64_t remote_steam_id,
                                DecodedPacket& decoded);
    bool Active() const { return active_; }
    const SessionId& Session() const { return session_; }
    std::uint64_t NextReceiveSequence() const { return next_receive_sequence_; }

private:
    SessionId session_{};
    std::uint64_t remote_steam_id_ = 0;
    std::uint64_t next_receive_sequence_ = 0;
    bool active_ = false;
};

struct SessionConfig {
    Hash256 build_hash{};
    Hash256 roster_hash{};
    Hash256 manifest_hash{};
    std::uint64_t local_steam_id = 0;
    std::uint64_t remote_steam_id = 0;
    std::uint32_t local_online_frame = 0;
    std::uint16_t lead_frames = kLeadFrames;
    std::uint16_t max_batch_records = kMaxBatchRecords;
};

class ISessionTransport {
public:
    virtual ~ISessionTransport() = default;
    virtual bool Send(const PacketBuffer& packet) = 0;
};

class ISessionCallbacks {
public:
    virtual ~ISessionCallbacks() = default;
    virtual ErrorCode OnFrameBatch(const DecodedFrameBatch& batch,
                                   std::uint32_t local_online_frame) = 0;
};

class SessionProtocolEngine {
public:
    SessionProtocolEngine(ISessionTransport& transport, ISessionCallbacks& callbacks);

    bool Start(const SessionConfig& config, const SessionId& coordinator_session,
               std::uint64_t now_ms);
    bool Receive(const void* packet, std::size_t packet_size,
                 std::uint32_t local_online_frame, std::uint64_t now_ms);
    bool SetActivationRecordsReady(bool local_ready, bool remote_ready);
    bool SendFrameBatch(std::uint32_t first_frame, const CustomFrameOpV1* records,
                        std::uint16_t count);
    bool EndGracefully();
    bool Tick(std::uint32_t local_online_frame, std::uint64_t now_ms);
    bool FailExternal(ErrorCode code, const char* text);
    void Reset();

    RuntimeState State() const { return state_; }
    ErrorCode Error() const { return error_; }
    const char* ErrorText() const { return error_text_.c_str(); }
    bool IsCoordinator() const { return coordinator_; }
    bool SessionBound() const { return session_bound_; }
    bool Committed() const { return committed_; }
    bool BarrierRequired(std::uint32_t frame) const;
    bool ActivateIfReady(std::uint32_t frame);
    std::uint32_t ActivationFrame() const { return activation_frame_; }
    const SessionId& Session() const { return session_; }
    std::uint64_t NextSendSequence() const { return next_send_sequence_; }
    std::uint64_t NextReceiveSequence() const { return next_receive_sequence_; }
    std::uint64_t SentPackets() const { return sent_packets_; }
    std::uint64_t ReceivedPackets() const { return received_packets_; }

private:
    bool SendHello(MessageKind kind, std::uint32_t online_frame);
    bool SendActivate(MessageKind kind);
    bool SendAbort();
    bool SendGoodbye();
    bool ValidateHello(const HelloPayloadV1& payload) const;
    bool ValidateActivate(const ActivatePayloadV1& payload) const;
    bool ComputeHandshakeHash(Hash256& output) const;
    bool TryAdvanceCommit();
    bool Fail(ErrorCode code, const char* text, bool notify_remote = true);
    void EnterWarmup(std::uint64_t now_ms);

    ISessionTransport& transport_;
    ISessionCallbacks& callbacks_;
    SessionConfig config_{};
    SessionId session_{};
    RuntimeState state_ = RuntimeState::Dormant;
    ErrorCode error_ = ErrorCode::None;
    std::string error_text_;
    bool coordinator_ = false;
    bool session_bound_ = false;
    bool local_record_ready_ = false;
    bool remote_record_ready_ = false;
    bool responder_ack_sent_ = false;
    bool peer_prepared_ = false;
    bool coordinator_echo_sent_ = false;
    bool committed_ = false;
    bool abort_sent_ = false;
    bool goodbye_sent_ = false;
    std::uint32_t remote_hello_frame_ = 0;
    std::uint32_t activation_frame_ = 0;
    std::uint64_t state_enter_ms_ = 0;
    std::uint64_t next_send_sequence_ = 1;
    std::uint64_t next_receive_sequence_ = 1;
    std::uint64_t sent_packets_ = 0;
    std::uint64_t received_packets_ = 0;
};

} // namespace isaac_sync::v2
