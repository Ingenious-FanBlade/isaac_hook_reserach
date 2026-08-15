#![deny(unsafe_op_in_unsafe_fn)]

pub mod analyzer;
pub mod desync_analyzer;
pub mod error_code;
pub mod goodtrip_trace;
pub mod helper_protocol;
pub mod ipc;
pub mod payload;
pub mod pe;
pub mod state;
pub mod version;

#[doc(hidden)]
pub use analyzer::write_synthetic_passing_group;
pub use analyzer::{
    AnalyzeError, AnalyzeOutcome, GroupAnalyzeOptions, analyze_group, analyze_group_with_options,
    analyze_pair,
};
pub use desync_analyzer::{
    DESYNC_REPORT_SCHEMA_VERSION, DesyncAnalyzeError, DesyncAnalyzeOptions, DesyncBatchReport,
    DesyncCluster, DesyncReport, DesyncSource, DesyncSummary, EndpointReport, EntityClass,
    EntityDifference, EntityObservation, EntityType, Evidence, Finding, FindingConfidence,
    FindingSeverity, FrameStateSummary, GameLogSummary, RngFrameCount, RngHistorySummary,
    RngStackFingerprint, SkippedIncident, SyncCorrelation, SyncCorrelationStatus, SyncGateEvent,
    SyncGateSummary, SyncOperation, TimelineEvent, Vector2, analyze_desync, analyze_desync_root,
};
pub use error_code::NativeErrorCode;
pub use goodtrip_trace::{
    GOODTRIP_TRACE_REPORT_SCHEMA_VERSION, GoodTripTraceAnalyzeError, GoodTripTraceAnalyzeOptions,
    GoodTripTraceEndpoint, GoodTripTraceFinding, GoodTripTraceOperationReport, GoodTripTraceReport,
    analyze_goodtrip_trace,
};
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
pub use version::{APPLICATION_TITLE, IPC_MAPPING_PREFIX, PRODUCT_VERSION};
