use thiserror::Error;

#[derive(Clone, Copy, Debug, Eq, Hash, Ord, PartialEq, PartialOrd)]
#[repr(i32)]
pub enum NativeErrorCode {
    None = 0,
    MappingMissing = 1,
    AbiMismatch = 2,
    TargetImageMismatch = 3,
    UnsupportedArchitecture = 4,
    BuildFingerprintFailed = 5,
    CallsiteMismatch = 6,
    BackendMismatch = 7,
    SteamContextMismatch = 8,
    SteamVtableOwnerMismatch = 9,
    SteamExportsMissing = 10,
    RosterUnavailable = 11,
    RosterShape = 12,
    LocalIdentityMismatch = 13,
    ThirdPartyHook = 14,
    HookInstallFailed = 15,
    ShutdownUnsafe = 16,
    PacketSize = 100,
    PacketHeader = 101,
    PacketSession = 102,
    PacketSender = 103,
    PacketSequence = 104,
    PacketCrc = 105,
    HandshakeMismatch = 106,
    HandshakeState = 107,
    HandshakeActivationFrame = 108,
    TransportFailure = 109,
    HandshakeTimeout = 110,
    ActivationBarrierTimeout = 111,
    ActivationCommitMismatch = 112,
    FrameBatchSize = 120,
    FrameWindow = 121,
    FrameConflict = 122,
    NonEmptyOperationUnsupported = 123,
    FrameStoreCapacity = 124,
    FrameReadyTimeout = 125,
    FrameStateViolation = 126,
    LuaRuntimeUnavailable = 200,
    LuaRegistrationFailed = 201,
    LuaArgumentInvalid = 202,
    ManifestFrozen = 203,
    LuaStateChanged = 204,
    LuaCleanupUnsafe = 205,
    HandlerInvokedUnexpectedly = 206,
    SteamFunctionsChanged = 300,
    LuaSendInactive = 301,
    LuaSendArgument = 302,
    LuaSendPort = 303,
    LuaSendFrameOccupied = 304,
    LuaSendFrameOverflow = 305,
    FrameUnknownPort = 306,
    DispatchStateViolation = 307,
    DispatchLuaFailure = 308,
    DispatchRefInvalid = 309,
    GroupPeerCountMismatch = 310,
    GroupHandshakeMismatch = 311,
    GroupActivationMismatch = 312,
    GroupFanoutTimeout = 313,
    GroupCoordinatorLost = 314,
    ManifestDerivedPortCollision = 315,
    FramePayloadInvalid = 316,
}

impl NativeErrorCode {
    #[must_use]
    pub const fn value(self) -> i32 {
        self as i32
    }

    #[must_use]
    pub const fn name(self) -> &'static str {
        match self {
            Self::None => "None",
            Self::MappingMissing => "MappingMissing",
            Self::AbiMismatch => "AbiMismatch",
            Self::TargetImageMismatch => "TargetImageMismatch",
            Self::UnsupportedArchitecture => "UnsupportedArchitecture",
            Self::BuildFingerprintFailed => "BuildFingerprintFailed",
            Self::CallsiteMismatch => "CallsiteMismatch",
            Self::BackendMismatch => "BackendMismatch",
            Self::SteamContextMismatch => "SteamContextMismatch",
            Self::SteamVtableOwnerMismatch => "SteamVtableOwnerMismatch",
            Self::SteamExportsMissing => "SteamExportsMissing",
            Self::RosterUnavailable => "RosterUnavailable",
            Self::RosterShape => "RosterShape",
            Self::LocalIdentityMismatch => "LocalIdentityMismatch",
            Self::ThirdPartyHook => "ThirdPartyHook",
            Self::HookInstallFailed => "HookInstallFailed",
            Self::ShutdownUnsafe => "ShutdownUnsafe",
            Self::PacketSize => "PacketSize",
            Self::PacketHeader => "PacketHeader",
            Self::PacketSession => "PacketSession",
            Self::PacketSender => "PacketSender",
            Self::PacketSequence => "PacketSequence",
            Self::PacketCrc => "PacketCrc",
            Self::HandshakeMismatch => "HandshakeMismatch",
            Self::HandshakeState => "HandshakeState",
            Self::HandshakeActivationFrame => "HandshakeActivationFrame",
            Self::TransportFailure => "TransportFailure",
            Self::HandshakeTimeout => "HandshakeTimeout",
            Self::ActivationBarrierTimeout => "ActivationBarrierTimeout",
            Self::ActivationCommitMismatch => "ActivationCommitMismatch",
            Self::FrameBatchSize => "FrameBatchSize",
            Self::FrameWindow => "FrameWindow",
            Self::FrameConflict => "FrameConflict",
            Self::NonEmptyOperationUnsupported => "NonEmptyOperationUnsupported",
            Self::FrameStoreCapacity => "FrameStoreCapacity",
            Self::FrameReadyTimeout => "FrameReadyTimeout",
            Self::FrameStateViolation => "FrameStateViolation",
            Self::LuaRuntimeUnavailable => "LuaRuntimeUnavailable",
            Self::LuaRegistrationFailed => "LuaRegistrationFailed",
            Self::LuaArgumentInvalid => "LuaArgumentInvalid",
            Self::ManifestFrozen => "ManifestFrozen",
            Self::LuaStateChanged => "LuaStateChanged",
            Self::LuaCleanupUnsafe => "LuaCleanupUnsafe",
            Self::HandlerInvokedUnexpectedly => "HandlerInvokedUnexpectedly",
            Self::SteamFunctionsChanged => "SteamFunctionsChanged",
            Self::LuaSendInactive => "LuaSendInactive",
            Self::LuaSendArgument => "LuaSendArgument",
            Self::LuaSendPort => "LuaSendPort",
            Self::LuaSendFrameOccupied => "LuaSendFrameOccupied",
            Self::LuaSendFrameOverflow => "LuaSendFrameOverflow",
            Self::FrameUnknownPort => "FrameUnknownPort",
            Self::DispatchStateViolation => "DispatchStateViolation",
            Self::DispatchLuaFailure => "DispatchLuaFailure",
            Self::DispatchRefInvalid => "DispatchRefInvalid",
            Self::GroupPeerCountMismatch => "GroupPeerCountMismatch",
            Self::GroupHandshakeMismatch => "GroupHandshakeMismatch",
            Self::GroupActivationMismatch => "GroupActivationMismatch",
            Self::GroupFanoutTimeout => "GroupFanoutTimeout",
            Self::GroupCoordinatorLost => "GroupCoordinatorLost",
            Self::ManifestDerivedPortCollision => "ManifestDerivedPortCollision",
            Self::FramePayloadInvalid => "FramePayloadInvalid",
        }
    }
}

impl TryFrom<i32> for NativeErrorCode {
    type Error = UnknownNativeErrorCode;

    fn try_from(value: i32) -> Result<Self, Self::Error> {
        Ok(match value {
            0 => Self::None,
            1 => Self::MappingMissing,
            2 => Self::AbiMismatch,
            3 => Self::TargetImageMismatch,
            4 => Self::UnsupportedArchitecture,
            5 => Self::BuildFingerprintFailed,
            6 => Self::CallsiteMismatch,
            7 => Self::BackendMismatch,
            8 => Self::SteamContextMismatch,
            9 => Self::SteamVtableOwnerMismatch,
            10 => Self::SteamExportsMissing,
            11 => Self::RosterUnavailable,
            12 => Self::RosterShape,
            13 => Self::LocalIdentityMismatch,
            14 => Self::ThirdPartyHook,
            15 => Self::HookInstallFailed,
            16 => Self::ShutdownUnsafe,
            100 => Self::PacketSize,
            101 => Self::PacketHeader,
            102 => Self::PacketSession,
            103 => Self::PacketSender,
            104 => Self::PacketSequence,
            105 => Self::PacketCrc,
            106 => Self::HandshakeMismatch,
            107 => Self::HandshakeState,
            108 => Self::HandshakeActivationFrame,
            109 => Self::TransportFailure,
            110 => Self::HandshakeTimeout,
            111 => Self::ActivationBarrierTimeout,
            112 => Self::ActivationCommitMismatch,
            120 => Self::FrameBatchSize,
            121 => Self::FrameWindow,
            122 => Self::FrameConflict,
            123 => Self::NonEmptyOperationUnsupported,
            124 => Self::FrameStoreCapacity,
            125 => Self::FrameReadyTimeout,
            126 => Self::FrameStateViolation,
            200 => Self::LuaRuntimeUnavailable,
            201 => Self::LuaRegistrationFailed,
            202 => Self::LuaArgumentInvalid,
            203 => Self::ManifestFrozen,
            204 => Self::LuaStateChanged,
            205 => Self::LuaCleanupUnsafe,
            206 => Self::HandlerInvokedUnexpectedly,
            300 => Self::SteamFunctionsChanged,
            301 => Self::LuaSendInactive,
            302 => Self::LuaSendArgument,
            303 => Self::LuaSendPort,
            304 => Self::LuaSendFrameOccupied,
            305 => Self::LuaSendFrameOverflow,
            306 => Self::FrameUnknownPort,
            307 => Self::DispatchStateViolation,
            308 => Self::DispatchLuaFailure,
            309 => Self::DispatchRefInvalid,
            310 => Self::GroupPeerCountMismatch,
            311 => Self::GroupHandshakeMismatch,
            312 => Self::GroupActivationMismatch,
            313 => Self::GroupFanoutTimeout,
            314 => Self::GroupCoordinatorLost,
            315 => Self::ManifestDerivedPortCollision,
            316 => Self::FramePayloadInvalid,
            _ => return Err(UnknownNativeErrorCode(value)),
        })
    }
}

impl TryFrom<u32> for NativeErrorCode {
    type Error = UnknownNativeErrorCode;

    fn try_from(value: u32) -> Result<Self, Self::Error> {
        i32::try_from(value)
            .map_err(|_| UnknownNativeErrorCode(i32::MAX))
            .and_then(Self::try_from)
    }
}

#[derive(Clone, Copy, Debug, Eq, Error, PartialEq)]
#[error("未知 Native 错误码 {0}")]
pub struct UnknownNativeErrorCode(pub i32);

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn typed_payload_tail_codes_and_unknown_values_are_stable() {
        assert_eq!(
            NativeErrorCode::try_from(315).unwrap(),
            NativeErrorCode::ManifestDerivedPortCollision
        );
        assert_eq!(
            NativeErrorCode::try_from(316).unwrap().name(),
            "FramePayloadInvalid"
        );
        assert!(NativeErrorCode::try_from(317).is_err());
    }
}
