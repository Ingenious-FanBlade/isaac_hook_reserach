#![deny(unsafe_op_in_unsafe_fn)]

pub mod analyzer;
pub mod error_code;
pub mod helper_protocol;
pub mod ipc;
pub mod payload;
pub mod pe;
pub mod state;

#[doc(hidden)]
pub use analyzer::write_synthetic_passing_group;
pub use analyzer::{AnalyzeError, AnalyzeOutcome, analyze_group, analyze_pair};
pub use error_code::NativeErrorCode;
pub use helper_protocol::{
    HELPER_PROTOCOL_VERSION, HelperOperation, HelperRequest, HelperResponse, RetryClass,
    validate_helper_result,
};
pub use ipc::IpcError;
pub use ipc::{
    BackendKind, CompatibilityState, DispatchGuardState, IpcEventRecord, IpcLayout, IpcMapping,
    IpcSession, IpcSnapshot, RuntimeState, TestCommandResult,
};
pub use payload::{PayloadKind, TypedPayload, TypedPayloadError};
pub use pe::{IMAGE_FILE_MACHINE_AMD64, IMAGE_FILE_MACHINE_I386, PeError, PeInfo};
pub use state::{
    DiscoveredProcess, ProcessKey, ReconcileAction, Reconciler, TargetFailure, TargetRecord,
    TargetState, retry_delay,
};
