use std::collections::{BTreeMap, BTreeSet};
use std::fs::{self, File};
use std::io::{BufRead, BufReader};
use std::path::{Path, PathBuf};
use std::time::{Duration, SystemTime};

use serde::{Deserialize, Serialize};
use serde_json::Value;
use thiserror::Error;

pub const DESYNC_REPORT_SCHEMA_VERSION: u32 = 1;
const SYNC_WINDOW_FRAMES: u32 = 16;
const GAME_TIMELINE_WINDOW_FRAMES: u32 = 120;
const GOODTRIP_PORT: u16 = 30_940;
const GOODTRIP_OPCODE_TELEPORT: u16 = 1;
const GOODTRIP_OPCODE_MAP_HELD: u16 = 2;
const PLAYER_MICRO_DRIFT_LIMIT: f64 = 1.0e-6;

#[derive(Clone, Debug, Default)]
pub struct DesyncAnalyzeOptions {
    pub sync_log: Option<PathBuf>,
    pub sync_log_directory: Option<PathBuf>,
    pub include_identifiers: bool,
}

#[derive(Debug, Error)]
pub enum DesyncAnalyzeError {
    #[error("{0}")]
    Input(String),
}

impl DesyncAnalyzeError {
    #[must_use]
    pub fn exit_code(&self) -> i32 {
        2
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum FindingSeverity {
    Info,
    Warning,
    Critical,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum FindingConfidence {
    Low,
    Medium,
    High,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Evidence {
    pub source: String,
    pub line: Option<usize>,
    pub detail: String,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Finding {
    pub code: String,
    pub severity: FindingSeverity,
    pub confidence: FindingConfidence,
    pub title: String,
    pub summary: String,
    pub evidence: Vec<Evidence>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub recommendation: Option<String>,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct DesyncSource {
    pub incident_id: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub directory: Option<String>,
    pub files: Vec<String>,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct DesyncSummary {
    pub frame: u32,
    pub player_count: usize,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub local_endpoint: Option<u32>,
    pub checksums_diverged: bool,
    pub global_rng_diverged: bool,
    pub one_update_offset_count: usize,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct EndpointReport {
    pub endpoint: u32,
    pub alias: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub is_local: Option<bool>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub username: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub steam_id: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub checksum: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub global_rng_checksum: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub source_line: Option<usize>,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Vector2 {
    pub x: f64,
    pub y: f64,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum EntityClass {
    Player,
    Pickup,
    Effect,
    Unknown,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct EntityType {
    #[serde(rename = "type")]
    pub type_id: u32,
    pub variant: u32,
    pub subtype: u32,
    pub class: EntityClass,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub name: Option<String>,
}

impl EntityType {
    fn numeric_name(&self) -> String {
        format!("{}.{}.{}", self.type_id, self.variant, self.subtype)
    }

    fn display_name(&self) -> String {
        match &self.name {
            Some(name) => format!("{} ({})", name, self.numeric_name()),
            None => self.numeric_name(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct EntityObservation {
    pub endpoint: u32,
    pub entity_type: EntityType,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub pre_position: Option<Vector2>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub pre_velocity: Option<Vector2>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub post_position: Option<Vector2>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub post_velocity: Option<Vector2>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub global_seed: Option<String>,
    pub source_line: usize,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct EntityDifference {
    pub entity_index: u32,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub entity_type: Option<EntityType>,
    pub observations: Vec<EntityObservation>,
}

#[derive(Clone, Debug, Default, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct FrameStateSummary {
    pub present: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub frame: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub checksum: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub global_rng_checksum: Option<String>,
    pub entity_count: usize,
}

#[derive(Clone, Debug, Default, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct GameLogSummary {
    pub present: bool,
    pub loaded_mods: Vec<String>,
    pub executed_scripts: Vec<String>,
    pub goodtrip_executed: bool,
    pub error_count: usize,
    pub warning_count: usize,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RngFrameCount {
    pub frame: u32,
    pub count: usize,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RngStackFingerprint {
    pub fingerprint: String,
    pub count: usize,
}

#[derive(Clone, Debug, Default, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RngHistorySummary {
    pub present: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub current_frame: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub desync_frame: Option<u32>,
    pub event_count: usize,
    pub frames: Vec<RngFrameCount>,
    pub unresolved_symbol_count: usize,
    pub stack_fingerprints: Vec<RngStackFingerprint>,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct TimelineEvent {
    #[serde(skip_serializing_if = "Option::is_none")]
    pub frame: Option<u32>,
    pub source: String,
    pub kind: String,
    pub detail: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub line: Option<usize>,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum SyncCorrelationStatus {
    Explicit,
    Matched,
    Missing,
    Ambiguous,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SyncOperation {
    pub frame: u32,
    pub frame_offset: i32,
    pub sender_slot: u32,
    pub port: u16,
    pub opcode: u16,
    pub payload_kind: u32,
    pub payload_bits: String,
    pub payload: Value,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub decoded: Option<String>,
    pub source_line: usize,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SyncGateEvent {
    pub event_type: u32,
    pub frame: u32,
    pub message: String,
    pub source_line: usize,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SyncGateSummary {
    pub stall_begin_count: usize,
    pub stall_end_count: usize,
    pub failure_count: usize,
    pub no_custom_gate_failure_evidence: bool,
    pub events: Vec<SyncGateEvent>,
}

impl Default for SyncGateSummary {
    fn default() -> Self {
        Self {
            stall_begin_count: 0,
            stall_end_count: 0,
            failure_count: 0,
            no_custom_gate_failure_evidence: true,
            events: Vec::new(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SyncCorrelation {
    pub status: SyncCorrelationStatus,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub log: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub session_token: Option<String>,
    pub candidate_sessions: usize,
    pub operations: Vec<SyncOperation>,
    pub gate: SyncGateSummary,
}

impl Default for SyncCorrelation {
    fn default() -> Self {
        Self {
            status: SyncCorrelationStatus::Missing,
            log: None,
            session_token: None,
            candidate_sessions: 0,
            operations: Vec::new(),
            gate: SyncGateSummary::default(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct DesyncReport {
    pub schema_version: u32,
    pub source: DesyncSource,
    pub desync: DesyncSummary,
    pub endpoints: Vec<EndpointReport>,
    pub entities: Vec<EntityDifference>,
    pub frame_state: FrameStateSummary,
    pub game_log: GameLogSummary,
    pub rng_history: RngHistorySummary,
    pub sync: SyncCorrelation,
    pub timeline: Vec<TimelineEvent>,
    pub findings: Vec<Finding>,
    pub warnings: Vec<String>,
    pub artifacts: Vec<String>,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SkippedIncident {
    pub incident_id: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub directory: Option<String>,
    pub reason: String,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct DesyncCluster {
    pub signature: String,
    pub primary_finding: String,
    pub count: usize,
    pub incidents: Vec<String>,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct DesyncBatchReport {
    pub schema_version: u32,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub root: Option<String>,
    pub total_candidates: usize,
    pub analyzed: usize,
    pub skipped: Vec<SkippedIncident>,
    pub clusters: Vec<DesyncCluster>,
    pub reports: Vec<DesyncReport>,
}

#[derive(Clone)]
struct EndpointInfo {
    username: String,
    steam_id: String,
    line: usize,
}

#[derive(Clone)]
struct EndpointChecksum {
    checksum: String,
    global_rng_checksum: String,
    line: usize,
}

struct ParsedDiff {
    frame: u32,
    frame_line: usize,
    player_count: usize,
    infos: BTreeMap<u32, EndpointInfo>,
    checksums: BTreeMap<u32, EndpointChecksum>,
    entities: Vec<EntityDifference>,
    warnings: Vec<String>,
}

struct ParsedFrameState {
    summary: FrameStateSummary,
    header_line: Option<usize>,
}

struct ParsedGameLog {
    summary: GameLogSummary,
    timeline: Vec<TimelineEvent>,
    goodtrip_line: Option<usize>,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(default)]
struct RawSyncEvent {
    sequence: i64,
    qpc: i64,
    #[serde(rename = "eventType")]
    event_type: u32,
    state: u32,
    error: u32,
    #[serde(rename = "onlineFrame")]
    online_frame: u32,
    #[serde(rename = "sessionToken")]
    session_token: u64,
    #[serde(rename = "frameFirst")]
    frame_first: u64,
    #[serde(rename = "operationFrame")]
    operation_frame: u32,
    #[serde(rename = "senderSlot")]
    sender_slot: u32,
    port: u16,
    opcode: u16,
    #[serde(rename = "payloadKind")]
    payload_kind: u32,
    #[serde(rename = "payloadBits")]
    payload_bits: String,
    payload: Value,
    message: String,
}

#[derive(Clone)]
struct LocatedSyncEvent {
    event: RawSyncEvent,
    line: usize,
}

struct ParsedSyncLog {
    path: PathBuf,
    created: Option<SystemTime>,
    modified: Option<SystemTime>,
    events: Vec<LocatedSyncEvent>,
    warnings: Vec<String>,
}

#[derive(Clone, Copy, Debug, Eq, Ord, PartialEq, PartialOrd)]
struct SessionCandidate {
    log_index: usize,
    session_token: u64,
}

pub fn analyze_desync(
    directory: &Path,
    options: &DesyncAnalyzeOptions,
) -> Result<DesyncReport, DesyncAnalyzeError> {
    if options.sync_log.is_some() && options.sync_log_directory.is_some() {
        return Err(DesyncAnalyzeError::Input(
            "sync_log 与 sync_log_directory 不能同时指定。".into(),
        ));
    }
    if !directory.is_dir() {
        return Err(DesyncAnalyzeError::Input(format!(
            "desync 目录不存在或不是目录：{}",
            display_input_path(directory, options.include_identifiers)
        )));
    }

    let diff_path = directory.join("desync_diff.txt");
    if !diff_path.is_file() {
        return Err(DesyncAnalyzeError::Input(
            "缺少必需文件 desync_diff.txt。".into(),
        ));
    }
    let parsed_diff = parse_diff(&diff_path)?;
    let incident_id = sanitized_incident_id(directory);
    let mut warnings = parsed_diff.warnings.clone();

    let frame_state_path = directory.join("desync_framestate.txt");
    let parsed_frame_state = if frame_state_path.is_file() {
        match parse_frame_state(&frame_state_path) {
            Ok(value) => value,
            Err(error) => {
                warnings.push(format!("desync_framestate.txt 无法完整解析：{error}"));
                ParsedFrameState {
                    summary: FrameStateSummary {
                        present: true,
                        ..FrameStateSummary::default()
                    },
                    header_line: None,
                }
            }
        }
    } else {
        warnings.push("缺少可选文件 desync_framestate.txt；无法反查本机端点。".into());
        ParsedFrameState {
            summary: FrameStateSummary::default(),
            header_line: None,
        }
    };

    if parsed_frame_state
        .summary
        .frame
        .is_some_and(|frame| frame != parsed_diff.frame)
    {
        warnings.push("framestate 帧号与 desync_diff 帧号不一致。".into());
    }

    let local_endpoint = identify_local_endpoint(&parsed_diff, &parsed_frame_state.summary);
    if parsed_frame_state.summary.present && local_endpoint.is_none() {
        warnings.push("framestate checksum 无法唯一映射到端点；本机端点保持未知。".into());
    }

    let mut endpoints = Vec::with_capacity(parsed_diff.player_count);
    for endpoint in 0..parsed_diff.player_count as u32 {
        let info = parsed_diff.infos.get(&endpoint);
        let checksum = parsed_diff.checksums.get(&endpoint);
        endpoints.push(EndpointReport {
            endpoint,
            alias: format!("Endpoint {endpoint}"),
            is_local: local_endpoint.map(|local| local == endpoint),
            username: options
                .include_identifiers
                .then(|| info.map(|value| value.username.clone()))
                .flatten(),
            steam_id: options
                .include_identifiers
                .then(|| info.map(|value| value.steam_id.clone()))
                .flatten(),
            checksum: checksum.map(|value| value.checksum.clone()),
            global_rng_checksum: checksum.map(|value| value.global_rng_checksum.clone()),
            source_line: checksum
                .map(|value| value.line)
                .or_else(|| info.map(|value| value.line)),
        });
    }

    let checksum_values = parsed_diff
        .checksums
        .values()
        .map(|value| value.checksum.as_str())
        .collect::<BTreeSet<_>>();
    let rng_values = parsed_diff
        .checksums
        .values()
        .map(|value| value.global_rng_checksum.as_str())
        .collect::<BTreeSet<_>>();
    let checksums_diverged = checksum_values.len() > 1;
    let global_rng_diverged = rng_values.len() > 1;

    let game_log_path = directory.join("desync_log.txt");
    let parsed_game_log = if game_log_path.is_file() {
        match parse_game_log(
            &game_log_path,
            parsed_diff.frame,
            options.include_identifiers,
        ) {
            Ok(value) => value,
            Err(error) => {
                warnings.push(format!("desync_log.txt 无法完整解析：{error}"));
                ParsedGameLog {
                    summary: GameLogSummary {
                        present: true,
                        ..GameLogSummary::default()
                    },
                    timeline: Vec::new(),
                    goodtrip_line: None,
                }
            }
        }
    } else {
        warnings.push("缺少可选文件 desync_log.txt；无法区分 Mod 加载与 Lua 实际执行。".into());
        ParsedGameLog {
            summary: GameLogSummary::default(),
            timeline: Vec::new(),
            goodtrip_line: None,
        }
    };

    let rng_path = directory.join("desync_rng_history.txt");
    let rng_history = if rng_path.is_file() {
        match parse_rng_history(&rng_path) {
            Ok(value) => value,
            Err(error) => {
                warnings.push(format!("desync_rng_history.txt 无法完整解析：{error}"));
                RngHistorySummary {
                    present: true,
                    ..RngHistorySummary::default()
                }
            }
        }
    } else {
        warnings.push("缺少可选文件 desync_rng_history.txt。".into());
        RngHistorySummary::default()
    };

    let diff_source = source_label(&diff_path, options.include_identifiers);
    let game_source = source_label(&game_log_path, options.include_identifiers);
    let rng_source = source_label(&rng_path, options.include_identifiers);
    let incident_time = file_incident_time(&diff_path);
    let mut sync = correlate_sync(
        parsed_diff.frame,
        incident_time,
        directory,
        options,
        &mut warnings,
    )?;

    let mut findings = generic_findings(
        &parsed_diff,
        checksums_diverged,
        global_rng_diverged,
        &diff_source,
        &rng_history,
        &rng_source,
    );
    add_sync_findings(
        &sync,
        &parsed_game_log,
        global_rng_diverged,
        findings
            .iter()
            .any(|finding| finding.code == "ENTITY_ONE_UPDATE_OFFSET"),
        &game_source,
        &mut findings,
    );
    sort_findings(&mut findings);
    let one_update_offset_count = findings
        .iter()
        .find(|finding| finding.code == "ENTITY_ONE_UPDATE_OFFSET")
        .map_or(0, |finding| finding.evidence.len() / 2);

    let mut timeline = parsed_game_log.timeline.clone();
    if let Some(sync_source) = sync.log.clone() {
        for operation in &sync.operations {
            timeline.push(TimelineEvent {
                frame: Some(operation.frame),
                source: sync_source.clone(),
                kind: "sync_dispatch".into(),
                detail: operation.decoded.clone().unwrap_or_else(|| {
                    format!(
                        "port {} opcode {} payload {}",
                        operation.port, operation.opcode, operation.payload
                    )
                }),
                line: Some(operation.source_line),
            });
        }
        for event in &sync.gate.events {
            timeline.push(TimelineEvent {
                frame: Some(event.frame),
                source: sync_source.clone(),
                kind: "sync_gate".into(),
                detail: event.message.clone(),
                line: Some(event.source_line),
            });
        }
    }
    timeline.sort_by_key(|event| (event.frame.unwrap_or(u32::MAX), event.line.unwrap_or(0)));

    let mut artifacts = Vec::new();
    for name in [
        "desync_diff.txt",
        "desync_framestate.txt",
        "desync_log.txt",
        "desync_rng_history.txt",
        "desync_screenshot.png",
        "desync_shared_save.dat",
    ] {
        let path = directory.join(name);
        if path.is_file() {
            artifacts.push(source_label(&path, options.include_identifiers));
        }
    }

    if parsed_frame_state.header_line.is_none() && parsed_frame_state.summary.present {
        warnings.push("framestate 存在但没有可识别的 Frame checksum 头。".into());
    }
    sync.operations.sort_by_key(|operation| {
        (
            operation.frame,
            operation.sender_slot,
            operation.port,
            operation.opcode,
        )
    });

    Ok(DesyncReport {
        schema_version: DESYNC_REPORT_SCHEMA_VERSION,
        source: DesyncSource {
            incident_id,
            directory: options
                .include_identifiers
                .then(|| directory.display().to_string()),
            files: artifacts.clone(),
        },
        desync: DesyncSummary {
            frame: parsed_diff.frame,
            player_count: parsed_diff.player_count,
            local_endpoint,
            checksums_diverged,
            global_rng_diverged,
            one_update_offset_count,
        },
        endpoints,
        entities: parsed_diff.entities,
        frame_state: parsed_frame_state.summary,
        game_log: parsed_game_log.summary,
        rng_history,
        sync,
        timeline,
        findings,
        warnings,
        artifacts,
    })
}

pub fn analyze_desync_root(
    root: &Path,
    options: &DesyncAnalyzeOptions,
) -> Result<DesyncBatchReport, DesyncAnalyzeError> {
    if options.sync_log.is_some() {
        return Err(DesyncAnalyzeError::Input(
            "批量分析不接受单个 sync_log；请使用 sync_log_directory。".into(),
        ));
    }
    if !root.is_dir() {
        return Err(DesyncAnalyzeError::Input(format!(
            "desyncs 根目录不存在或不是目录：{}",
            display_input_path(root, options.include_identifiers)
        )));
    }

    let mut directories = fs::read_dir(root)
        .map_err(|error| DesyncAnalyzeError::Input(format!("无法读取 desyncs 根目录：{error}")))?
        .filter_map(Result::ok)
        .map(|entry| entry.path())
        .filter(|path| path.is_dir() && looks_like_incident_directory(path))
        .collect::<Vec<_>>();
    directories.sort();

    let mut reports = Vec::new();
    let mut skipped = Vec::new();
    for directory in &directories {
        let incident_id = sanitized_incident_id(directory);
        if !directory.join("desync_diff.txt").is_file() {
            skipped.push(SkippedIncident {
                incident_id,
                directory: options
                    .include_identifiers
                    .then(|| directory.display().to_string()),
                reason: "缺少必需文件 desync_diff.txt。".into(),
            });
            continue;
        }
        match analyze_desync(directory, options) {
            Ok(report) => reports.push(report),
            Err(error) => skipped.push(SkippedIncident {
                incident_id,
                directory: options
                    .include_identifiers
                    .then(|| directory.display().to_string()),
                reason: error.to_string(),
            }),
        }
    }

    if reports.is_empty() {
        return Err(DesyncAnalyzeError::Input(
            "根目录中没有可成功分析的 desync 事件。".into(),
        ));
    }

    let mut grouped = BTreeMap::<String, (String, Vec<String>)>::new();
    for report in &reports {
        let primary = primary_finding_code(report);
        let signature = cluster_signature(report, &primary);
        grouped
            .entry(signature)
            .or_insert_with(|| (primary.clone(), Vec::new()))
            .1
            .push(report.source.incident_id.clone());
    }
    let mut clusters = grouped
        .into_iter()
        .map(|(signature, (primary_finding, mut incidents))| {
            incidents.sort();
            DesyncCluster {
                count: incidents.len(),
                signature,
                primary_finding,
                incidents,
            }
        })
        .collect::<Vec<_>>();
    clusters.sort_by(|left, right| {
        right
            .count
            .cmp(&left.count)
            .then_with(|| left.signature.cmp(&right.signature))
    });

    Ok(DesyncBatchReport {
        schema_version: DESYNC_REPORT_SCHEMA_VERSION,
        root: options
            .include_identifiers
            .then(|| root.display().to_string()),
        total_candidates: directories.len(),
        analyzed: reports.len(),
        skipped,
        clusters,
        reports,
    })
}

#[derive(Clone, Copy, Eq, PartialEq)]
enum DiffSection {
    Header,
    PlayerInfo,
    Checksums,
    Entities,
}

fn parse_diff(path: &Path) -> Result<ParsedDiff, DesyncAnalyzeError> {
    let text = read_text(path, "desync_diff.txt")?;
    let mut frame = None;
    let mut frame_line = 0;
    let mut player_count = None;
    let mut infos = BTreeMap::new();
    let mut checksums = BTreeMap::new();
    let mut entities = Vec::new();
    let mut current_entity: Option<(u32, Vec<EntityObservation>)> = None;
    let mut section = DiffSection::Header;
    let mut warnings = Vec::new();

    for (index, raw_line) in text.lines().enumerate() {
        let line_number = index + 1;
        let line = raw_line.trim().trim_start_matches('\u{feff}').trim();
        if let Some(value) = line.strip_prefix("Desync detected on frame:") {
            frame = parse_first_u32(value);
            frame_line = line_number;
            continue;
        }
        if let Some(value) = line.strip_prefix("Number of players:") {
            player_count = parse_first_usize(value);
            continue;
        }
        match line {
            "Player Info:" => {
                section = DiffSection::PlayerInfo;
                continue;
            }
            "Checksums:" => {
                section = DiffSection::Checksums;
                continue;
            }
            "Desyncd Entities:" => {
                section = DiffSection::Entities;
                continue;
            }
            _ => {}
        }
        if line.is_empty() || line.chars().all(|character| character == '-') {
            continue;
        }

        match section {
            DiffSection::PlayerInfo => {
                if let Some((endpoint, username, steam_id)) = parse_player_info_line(line) {
                    infos.insert(
                        endpoint,
                        EndpointInfo {
                            username,
                            steam_id,
                            line: line_number,
                        },
                    );
                }
            }
            DiffSection::Checksums => {
                if let Some((endpoint, checksum, global_rng_checksum)) = parse_checksum_line(line) {
                    checksums.insert(
                        endpoint,
                        EndpointChecksum {
                            checksum,
                            global_rng_checksum,
                            line: line_number,
                        },
                    );
                }
            }
            DiffSection::Entities => {
                if let Some(value) = line
                    .strip_prefix("Entity ")
                    .and_then(|value| value.strip_suffix(':'))
                    .and_then(|value| value.trim().parse::<u32>().ok())
                {
                    if let Some((entity_index, observations)) = current_entity.take() {
                        entities.push(build_entity_difference(entity_index, observations));
                    }
                    current_entity = Some((value, Vec::new()));
                } else if line.starts_with("- Player ") {
                    match parse_entity_observation(line, line_number) {
                        Some(observation) => {
                            if let Some((_, observations)) = current_entity.as_mut() {
                                observations.push(observation);
                            } else {
                                warnings.push(format!(
                                    "desync_diff.txt:{line_number} 的实体端点行没有 Entity 头。"
                                ));
                            }
                        }
                        None => warnings.push(format!(
                            "desync_diff.txt:{line_number} 的实体端点行无法解析。"
                        )),
                    }
                }
            }
            DiffSection::Header => {}
        }
    }
    if let Some((entity_index, observations)) = current_entity.take() {
        entities.push(build_entity_difference(entity_index, observations));
    }

    let frame = frame
        .ok_or_else(|| DesyncAnalyzeError::Input("desync_diff.txt 缺少 desync frame。".into()))?;
    let player_count = player_count.ok_or_else(|| {
        DesyncAnalyzeError::Input("desync_diff.txt 缺少 Number of players。".into())
    })?;
    if !(2..=4).contains(&player_count) {
        return Err(DesyncAnalyzeError::Input(format!(
            "desync_diff.txt 的 player count {player_count} 不在 2–4。"
        )));
    }
    for endpoint in 0..player_count as u32 {
        if !infos.contains_key(&endpoint) {
            warnings.push(format!(
                "desync_diff.txt 缺少 Endpoint {endpoint} 的玩家信息。"
            ));
        }
        if !checksums.contains_key(&endpoint) {
            warnings.push(format!(
                "desync_diff.txt 缺少 Endpoint {endpoint} 的 checksum。"
            ));
        }
    }
    for entity in &entities {
        if entity.observations.len() != player_count {
            warnings.push(format!(
                "实体 {} 有 {} 个端点快照，期望 {player_count}。",
                entity.entity_index,
                entity.observations.len()
            ));
        }
    }

    Ok(ParsedDiff {
        frame,
        frame_line,
        player_count,
        infos,
        checksums,
        entities,
        warnings,
    })
}

fn parse_player_info_line(line: &str) -> Option<(u32, String, String)> {
    let rest = line.trim().strip_prefix("- Player ")?;
    let (endpoint, values) = rest.split_once(':')?;
    let endpoint = endpoint.trim().parse().ok()?;
    let values = values.trim().strip_prefix("Username = ")?;
    let (username, steam_id) = values.rsplit_once(", ID = ")?;
    Some((
        endpoint,
        username.trim().to_owned(),
        steam_id.trim().to_owned(),
    ))
}

fn parse_checksum_line(line: &str) -> Option<(u32, String, String)> {
    let rest = line.trim().strip_prefix("- Player")?;
    let (endpoint, values) = rest.split_once(':')?;
    let endpoint = endpoint.trim().parse().ok()?;
    let checksum = extract_parenthesized(values, "Checksum")?;
    let global_rng_checksum = extract_parenthesized(values, "Global RNG checksum")?;
    if !is_hex_word(&checksum) || !is_hex_word(&global_rng_checksum) {
        return None;
    }
    Some((
        endpoint,
        checksum.to_ascii_lowercase(),
        global_rng_checksum.to_ascii_lowercase(),
    ))
}

fn parse_entity_observation(line: &str, source_line: usize) -> Option<EntityObservation> {
    let rest = line.trim().strip_prefix("- Player ")?;
    let (endpoint, fields) = rest.split_once(':')?;
    let endpoint = endpoint.trim().parse().ok()?;
    let entity_type = parse_entity_type(&extract_parenthesized(fields, "Type")?)?;
    Some(EntityObservation {
        endpoint,
        entity_type,
        pre_position: extract_parenthesized(fields, "PrePosition")
            .and_then(|value| parse_vector2(&value)),
        pre_velocity: extract_parenthesized(fields, "PreVelocity")
            .and_then(|value| parse_vector2(&value)),
        post_position: extract_parenthesized(fields, "PostPosition")
            .and_then(|value| parse_vector2(&value)),
        post_velocity: extract_parenthesized(fields, "PostVelocity")
            .and_then(|value| parse_vector2(&value)),
        global_seed: extract_parenthesized(fields, "GlobalSeed")
            .filter(|value| is_hex_word(value))
            .map(|value| value.to_ascii_lowercase()),
        source_line,
    })
}

fn parse_entity_type(value: &str) -> Option<EntityType> {
    let mut parts = value.split('.');
    let type_id = parts.next()?.trim().parse().ok()?;
    let variant = parts.next()?.trim().parse().ok()?;
    let subtype = parts.next()?.trim().parse().ok()?;
    if parts.next().is_some() {
        return None;
    }
    let class = match type_id {
        1 => EntityClass::Player,
        5 => EntityClass::Pickup,
        1000 => EntityClass::Effect,
        _ => EntityClass::Unknown,
    };
    let name = match (type_id, variant) {
        (1, _) => Some("PLAYER"),
        (1000, 7) => Some("BLOOD_SPLAT"),
        (1000, 33) => Some("TINY_FLY"),
        _ => None,
    }
    .map(str::to_owned);
    Some(EntityType {
        type_id,
        variant,
        subtype,
        class,
        name,
    })
}

fn build_entity_difference(
    entity_index: u32,
    mut observations: Vec<EntityObservation>,
) -> EntityDifference {
    observations.sort_by_key(|observation| observation.endpoint);
    let entity_type = observations.first().map(|value| value.entity_type.clone());
    let entity_type = entity_type.filter(|candidate| {
        observations
            .iter()
            .all(|observation| observation.entity_type == *candidate)
    });
    EntityDifference {
        entity_index,
        entity_type,
        observations,
    }
}

fn parse_frame_state(path: &Path) -> Result<ParsedFrameState, DesyncAnalyzeError> {
    let text = read_text(path, "desync_framestate.txt")?;
    let mut summary = FrameStateSummary {
        present: true,
        ..FrameStateSummary::default()
    };
    let mut header_line = None;
    for (index, raw_line) in text.lines().enumerate() {
        let line_number = index + 1;
        let line = raw_line.trim();
        if line.starts_with("Frame ") && line.contains("global RNG checksum") {
            let frame_text = line.strip_prefix("Frame ").unwrap_or_default();
            summary.frame = parse_first_u32(frame_text);
            summary.checksum = word_after(line, "checksum ")
                .filter(|value| is_hex_word(value))
                .map(|value| value.to_ascii_lowercase());
            summary.global_rng_checksum = word_after(line, "global RNG checksum ")
                .filter(|value| is_hex_word(value))
                .map(|value| value.to_ascii_lowercase());
            header_line = Some(line_number);
        } else if is_framestate_entity_line(line) {
            summary.entity_count += 1;
        }
    }
    Ok(ParsedFrameState {
        summary,
        header_line,
    })
}

fn identify_local_endpoint(diff: &ParsedDiff, frame_state: &FrameStateSummary) -> Option<u32> {
    let mut candidates = diff
        .checksums
        .iter()
        .filter(|(_, value)| frame_state.checksum.as_ref() == Some(&value.checksum))
        .map(|(endpoint, _)| *endpoint)
        .collect::<Vec<_>>();
    if candidates.len() > 1 {
        candidates.retain(|endpoint| {
            diff.checksums.get(endpoint).is_some_and(|value| {
                frame_state.global_rng_checksum.as_ref() == Some(&value.global_rng_checksum)
            })
        });
    }
    if candidates.len() == 1 {
        return candidates.first().copied();
    }
    if frame_state.checksum.is_none() {
        let rng_candidates = diff
            .checksums
            .iter()
            .filter(|(_, value)| {
                frame_state.global_rng_checksum.as_ref() == Some(&value.global_rng_checksum)
            })
            .map(|(endpoint, _)| *endpoint)
            .collect::<Vec<_>>();
        if rng_candidates.len() == 1 {
            return rng_candidates.first().copied();
        }
    }
    None
}

fn parse_game_log(
    path: &Path,
    desync_frame: u32,
    include_identifiers: bool,
) -> Result<ParsedGameLog, DesyncAnalyzeError> {
    let text = read_text(path, "desync_log.txt")?;
    let mut summary = GameLogSummary {
        present: true,
        ..GameLogSummary::default()
    };
    let mut timeline = Vec::new();
    let mut goodtrip_line = None;
    let mut last_seen_frame = None;
    for (index, raw_line) in text.lines().enumerate() {
        let line_number = index + 1;
        let line = raw_line.trim();
        if line.contains("[ERROR]") {
            summary.error_count += 1;
        }
        if line.contains("[WARN]") {
            summary.warning_count += 1;
        }
        if let Some(path_value) = value_after(line, "LOADED MOD ") {
            summary
                .loaded_mods
                .push(sanitize_mod_path(path_value, include_identifiers, true));
        }
        if let Some(path_value) = value_after(line, "Running Lua Script: ") {
            let normalized = path_value.replace('\\', "/").to_ascii_lowercase();
            if normalized.contains("/mods/goodtrip for online/") {
                summary.goodtrip_executed = true;
                goodtrip_line.get_or_insert(line_number);
            }
            summary.executed_scripts.push(sanitize_mod_path(
                path_value,
                include_identifiers,
                false,
            ));
        }

        let frame = parse_game_log_frame(line);
        if frame.is_some() {
            last_seen_frame = frame;
        }
        let trace_frame = trace_v2_i32_field(line, "gameFrame")
            .filter(|value| *value >= 0)
            .and_then(|value| value.try_into().ok());
        let timeline_frame = frame.or(trace_frame).or_else(|| {
            (line.contains("CURRENT ROOM INDEX") || strip_log_prefix(line).starts_with("Room "))
                .then_some(last_seen_frame)
                .flatten()
        });
        let in_window = timeline_frame.is_some_and(|value| {
            value >= desync_frame.saturating_sub(GAME_TIMELINE_WINDOW_FRAMES)
                && value <= desync_frame.saturating_add(1)
        });
        let kind = if line.contains("GT_SYNC_TRACE_V2 ") {
            Some("goodtrip_trace")
        } else if line.contains("Starting room transition") {
            Some("room_transition")
        } else if line.contains("CURRENT ROOM INDEX") || line.contains("] - Room ") {
            Some("room")
        } else if line.contains("SpawnRNG seed") {
            Some("spawn_rng")
        } else if line.contains("Entity ") && line.contains("Initialized") {
            Some("entity_initialized")
        } else if line.contains("Checksum mismatch") {
            Some("checksum_mismatch")
        } else if line.contains("Desync detected") {
            Some("desync")
        } else {
            None
        };
        if let Some(kind) = kind.filter(|_| in_window) {
            timeline.push(TimelineEvent {
                frame: timeline_frame,
                source: source_label(path, include_identifiers),
                kind: kind.into(),
                detail: strip_log_prefix(line).to_owned(),
                line: Some(line_number),
            });
        }
    }
    summary.loaded_mods.sort();
    summary.loaded_mods.dedup();
    summary.executed_scripts.sort();
    summary.executed_scripts.dedup();
    Ok(ParsedGameLog {
        summary,
        timeline,
        goodtrip_line,
    })
}

fn trace_v2_i32_field(line: &str, name: &str) -> Option<i32> {
    let marker = format!("{name}=");
    line.find("GT_SYNC_TRACE_V2 ")?
        .checked_add("GT_SYNC_TRACE_V2 ".len())
        .and_then(|offset| line.get(offset..))?
        .split_ascii_whitespace()
        .find_map(|token| token.strip_prefix(&marker)?.parse::<i32>().ok())
}

fn parse_rng_history(path: &Path) -> Result<RngHistorySummary, DesyncAnalyzeError> {
    let text = read_text(path, "desync_rng_history.txt")?;
    let mut summary = RngHistorySummary {
        present: true,
        ..RngHistorySummary::default()
    };
    let mut frame_counts = BTreeMap::<u32, usize>::new();
    let mut fingerprints = BTreeMap::<u64, usize>::new();
    let mut current_stack = Vec::<String>::new();
    let mut collecting_stack = false;

    for raw_line in text.lines() {
        let line = raw_line.trim();
        if let Some(value) = line.strip_prefix("Current Frame =") {
            summary.current_frame = parse_first_u32(value);
        } else if let Some(value) = line.strip_prefix("Desync Frame =") {
            summary.desync_frame = parse_first_u32(value);
        }
        if line.contains("Generated random number") && line.contains(" on frame ") {
            if collecting_stack && !current_stack.is_empty() {
                *fingerprints.entry(fnv1a_stack(&current_stack)).or_default() += 1;
            }
            current_stack.clear();
            collecting_stack = true;
            if let Some(frame) = value_after(line, " on frame ").and_then(parse_first_u32) {
                *frame_counts.entry(frame).or_default() += 1;
                summary.event_count += 1;
            }
            continue;
        }
        if collecting_stack {
            if line.contains("End") {
                if !current_stack.is_empty() {
                    *fingerprints.entry(fnv1a_stack(&current_stack)).or_default() += 1;
                }
                current_stack.clear();
                collecting_stack = false;
            } else if !line.is_empty() && !line.chars().all(|character| character == '*') {
                if line.starts_with("epoxy_") {
                    summary.unresolved_symbol_count += 1;
                }
                current_stack.push(line.to_owned());
            }
        }
    }
    if collecting_stack && !current_stack.is_empty() {
        *fingerprints.entry(fnv1a_stack(&current_stack)).or_default() += 1;
    }
    summary.frames = frame_counts
        .into_iter()
        .map(|(frame, count)| RngFrameCount { frame, count })
        .collect();
    summary.stack_fingerprints = fingerprints
        .into_iter()
        .map(|(fingerprint, count)| RngStackFingerprint {
            fingerprint: format!("{fingerprint:016x}"),
            count,
        })
        .collect();
    summary
        .stack_fingerprints
        .sort_by_key(|value| std::cmp::Reverse(value.count));
    Ok(summary)
}

fn correlate_sync(
    desync_frame: u32,
    incident_time: Option<SystemTime>,
    _incident_directory: &Path,
    options: &DesyncAnalyzeOptions,
    warnings: &mut Vec<String>,
) -> Result<SyncCorrelation, DesyncAnalyzeError> {
    let explicit = options.sync_log.is_some();
    let mut paths = if let Some(path) = &options.sync_log {
        if !path.is_file() {
            return Err(DesyncAnalyzeError::Input(format!(
                "指定的 Sync JSONL 不存在：{}",
                display_input_path(path, options.include_identifiers)
            )));
        }
        vec![path.clone()]
    } else if let Some(directory) = &options.sync_log_directory {
        if !directory.is_dir() {
            return Err(DesyncAnalyzeError::Input(format!(
                "Sync 日志目录不存在：{}",
                display_input_path(directory, options.include_identifiers)
            )));
        }
        fs::read_dir(directory)
            .map_err(|error| DesyncAnalyzeError::Input(format!("无法读取 Sync 日志目录：{error}")))?
            .filter_map(Result::ok)
            .map(|entry| entry.path())
            .filter(|path| {
                path.is_file()
                    && path
                        .file_name()
                        .and_then(|name| name.to_str())
                        .is_some_and(|name| {
                            name.starts_with("isaac-sync-") && name.ends_with(".jsonl")
                        })
            })
            .collect::<Vec<_>>()
    } else {
        Vec::new()
    };
    paths.sort();

    if paths.is_empty() {
        warnings.push("没有发现可关联的 Isaac Sync JSONL；仅执行游戏日志分析。".into());
        return Ok(SyncCorrelation::default());
    }

    if !explicit && let Some(incident_time) = incident_time {
        let interval_matches = paths
            .iter()
            .filter(|path| sync_log_contains_time(path, incident_time))
            .cloned()
            .collect::<Vec<_>>();
        if !interval_matches.is_empty() {
            paths = interval_matches;
        } else {
            warnings.push(
                "没有 Sync JSONL 的文件时间区间覆盖 desync；未跨磁盘或跨日期猜测日志。".into(),
            );
            return Ok(SyncCorrelation::default());
        }
    }

    let mut logs = Vec::new();
    for path in paths {
        match parse_sync_log(&path) {
            Ok(log) => logs.push(log),
            Err(error) if explicit => return Err(error),
            Err(error) => warnings.push(format!(
                "跳过无法解析的 Sync JSONL {}：{error}",
                source_label(&path, options.include_identifiers)
            )),
        }
    }
    if logs.is_empty() {
        return Ok(SyncCorrelation::default());
    }

    let mut candidates = BTreeSet::new();
    for (log_index, log) in logs.iter().enumerate() {
        for located in &log.events {
            let event = &located.event;
            if event.session_token != 0
                && (event.online_frame == desync_frame || event.operation_frame == desync_frame)
            {
                candidates.insert(SessionCandidate {
                    log_index,
                    session_token: event.session_token,
                });
            }
        }
    }
    if candidates.is_empty() {
        warnings.push(format!(
            "候选 Sync JSONL 中没有 session 覆盖 desync frame {desync_frame}。"
        ));
        return Ok(SyncCorrelation::default());
    }

    let candidate_count = candidates.len();
    let selected = select_session_candidate(
        &logs,
        &candidates.iter().copied().collect::<Vec<_>>(),
        desync_frame,
        incident_time,
    );
    let Some(selected) = selected else {
        warnings.push(format!(
            "发现 {candidate_count} 个覆盖 frame {desync_frame} 的 Sync session，无法唯一关联。"
        ));
        return Ok(SyncCorrelation {
            status: SyncCorrelationStatus::Ambiguous,
            candidate_sessions: candidate_count,
            ..SyncCorrelation::default()
        });
    };

    let log = &logs[selected.log_index];
    warnings.extend(log.warnings.iter().cloned());
    let source = source_label(&log.path, options.include_identifiers);
    let window_start = desync_frame.saturating_sub(SYNC_WINDOW_FRAMES);
    let mut operations = Vec::new();
    for located in &log.events {
        let event = &located.event;
        if event.session_token == selected.session_token
            && event.event_type == 45
            && event.operation_frame >= window_start
            && event.operation_frame <= desync_frame
        {
            operations.push(SyncOperation {
                frame: event.operation_frame,
                frame_offset: (event.operation_frame as i64)
                    .saturating_sub(desync_frame as i64)
                    .clamp(i32::MIN as i64, i32::MAX as i64) as i32,
                sender_slot: event.sender_slot,
                port: event.port,
                opcode: event.opcode,
                payload_kind: event.payload_kind,
                payload_bits: event.payload_bits.clone(),
                payload: event.payload.clone(),
                decoded: decode_operation(event),
                source_line: located.line,
            });
        }
    }

    let session_qpc_range = log
        .events
        .iter()
        .filter(|located| located.event.session_token == selected.session_token)
        .map(|located| located.event.qpc)
        .fold(None, |range: Option<(i64, i64)>, qpc| {
            Some(match range {
                Some((minimum, maximum)) => (minimum.min(qpc), maximum.max(qpc)),
                None => (qpc, qpc),
            })
        });
    let mut gate = SyncGateSummary::default();
    for located in &log.events {
        let event = &located.event;
        if !matches!(event.event_type, 34 | 35 | 36 | 46) {
            continue;
        }
        let event_frame =
            if matches!(event.event_type, 34 | 35) && event.frame_first <= u32::MAX as u64 {
                event.frame_first as u32
            } else {
                event.online_frame
            };
        let belongs_to_session = event.session_token == selected.session_token
            || session_qpc_range
                .is_some_and(|(minimum, maximum)| event.qpc >= minimum && event.qpc <= maximum);
        if !belongs_to_session || event_frame < window_start || event_frame > desync_frame {
            continue;
        }
        match event.event_type {
            34 => gate.stall_begin_count += 1,
            35 => gate.stall_end_count += 1,
            36 | 46 => gate.failure_count += 1,
            _ => {}
        }
        let message = if event.error == 0 {
            event.message.clone()
        } else {
            format!("{} (error {})", event.message, event.error)
        };
        gate.events.push(SyncGateEvent {
            event_type: event.event_type,
            frame: event_frame,
            message,
            source_line: located.line,
        });
    }
    gate.no_custom_gate_failure_evidence =
        gate.stall_begin_count == 0 && gate.stall_end_count == 0 && gate.failure_count == 0;

    Ok(SyncCorrelation {
        status: if explicit {
            SyncCorrelationStatus::Explicit
        } else {
            SyncCorrelationStatus::Matched
        },
        log: Some(source),
        session_token: Some(format!("{:016x}", selected.session_token)),
        candidate_sessions: candidate_count,
        operations,
        gate,
    })
}

fn parse_sync_log(path: &Path) -> Result<ParsedSyncLog, DesyncAnalyzeError> {
    let file = File::open(path).map_err(|error| {
        DesyncAnalyzeError::Input(format!(
            "无法打开 {}：{error}",
            path.file_name()
                .and_then(|name| name.to_str())
                .unwrap_or("Sync JSONL")
        ))
    })?;
    let metadata = file.metadata().ok();
    let mut events = Vec::new();
    let mut warnings = Vec::new();
    let mut malformed = 0usize;
    for (index, line) in BufReader::new(file).lines().enumerate() {
        let line_number = index + 1;
        let line = match line {
            Ok(line) => line,
            Err(error) => {
                malformed += 1;
                if warnings.len() < 5 {
                    warnings.push(format!(
                        "{}:{line_number} 读取失败：{error}",
                        path.file_name()
                            .and_then(|name| name.to_str())
                            .unwrap_or("Sync JSONL")
                    ));
                }
                continue;
            }
        };
        if line.trim().is_empty() {
            continue;
        }
        match serde_json::from_str::<RawSyncEvent>(&line) {
            Ok(event) => events.push(LocatedSyncEvent {
                event,
                line: line_number,
            }),
            Err(error) => {
                malformed += 1;
                if warnings.len() < 5 {
                    warnings.push(format!(
                        "{}:{line_number} JSON 无效：{error}",
                        path.file_name()
                            .and_then(|name| name.to_str())
                            .unwrap_or("Sync JSONL")
                    ));
                }
            }
        }
    }
    if malformed > warnings.len() {
        warnings.push(format!(
            "另有 {} 行 Sync JSONL 无法解析。",
            malformed - warnings.len()
        ));
    }
    if events.is_empty() {
        return Err(DesyncAnalyzeError::Input(
            "Sync JSONL 没有可解析的事件。".into(),
        ));
    }
    Ok(ParsedSyncLog {
        path: path.to_path_buf(),
        created: metadata.as_ref().and_then(|value| value.created().ok()),
        modified: metadata.as_ref().and_then(|value| value.modified().ok()),
        events,
        warnings,
    })
}

fn select_session_candidate(
    logs: &[ParsedSyncLog],
    candidates: &[SessionCandidate],
    desync_frame: u32,
    incident_time: Option<SystemTime>,
) -> Option<SessionCandidate> {
    if candidates.len() == 1 {
        return candidates.first().copied();
    }
    let incident_time = incident_time?;
    let mut scored = candidates
        .iter()
        .filter_map(|candidate| {
            let log = &logs[candidate.log_index];
            let qpc = log
                .events
                .iter()
                .filter(|located| {
                    located.event.session_token == candidate.session_token
                        && located.event.online_frame == desync_frame
                })
                .map(|located| located.event.qpc)
                .next()?;
            let estimated = estimate_event_time(log, qpc)?;
            Some((*candidate, absolute_time_distance(estimated, incident_time)))
        })
        .collect::<Vec<_>>();
    scored.sort_by_key(|(_, score)| *score);
    let (best, best_score) = *scored.first()?;
    if best_score > Duration::from_secs(30) {
        return None;
    }
    if let Some((_, second_score)) = scored.get(1)
        && second_score.checked_sub(best_score).unwrap_or_default() < Duration::from_secs(1)
    {
        return None;
    }
    Some(best)
}

fn estimate_event_time(log: &ParsedSyncLog, qpc: i64) -> Option<SystemTime> {
    let created = log.created?;
    let modified = log.modified?;
    let first_qpc = log.events.first()?.event.qpc;
    let last_qpc = log.events.last()?.event.qpc;
    if last_qpc <= first_qpc || qpc < first_qpc {
        return Some(created);
    }
    let duration = modified.duration_since(created).ok()?;
    let numerator = (qpc - first_qpc) as u128;
    let denominator = (last_qpc - first_qpc) as u128;
    let offset_nanos = duration.as_nanos().saturating_mul(numerator) / denominator;
    let offset_nanos = offset_nanos.min(u64::MAX as u128) as u64;
    created.checked_add(Duration::from_nanos(offset_nanos))
}

fn sync_log_contains_time(path: &Path, incident_time: SystemTime) -> bool {
    let Ok(metadata) = path.metadata() else {
        return false;
    };
    let Some(created) = metadata.created().ok() else {
        return false;
    };
    let modified = metadata.modified().unwrap_or(created);
    let tolerance = Duration::from_secs(5);
    let lower = created.checked_sub(tolerance).unwrap_or(created);
    let upper = modified.checked_add(tolerance).unwrap_or(modified);
    incident_time >= lower && incident_time <= upper
}

fn decode_operation(event: &RawSyncEvent) -> Option<String> {
    if event.port != GOODTRIP_PORT || event.payload_kind != 1 {
        return None;
    }
    let payload = event.payload.as_i64()?;
    match event.opcode {
        GOODTRIP_OPCODE_MAP_HELD if matches!(payload, 0 | 1) => {
            Some(format!("GoodTrip map-held={}", payload == 1))
        }
        GOODTRIP_OPCODE_TELEPORT if (0..=i32::MAX as i64).contains(&payload) => {
            let payload = payload as u32;
            let gid = payload & 0xff;
            let flags = payload >> 8;
            if gid > 168 || flags & !0x7 != 0 {
                return Some(format!("GoodTrip teleport payload 无效 ({payload})"));
            }
            let mut enabled = Vec::new();
            if flags & 1 != 0 {
                enabled.push("fast-transition");
            }
            if flags & 2 != 0 {
                enabled.push("teleport-animation");
            }
            if flags & 4 != 0 {
                enabled.push("fair-trip-time");
            }
            let flags = if enabled.is_empty() {
                "none".into()
            } else {
                enabled.join(",")
            };
            Some(format!("GoodTrip teleport gid={gid} flags={flags}"))
        }
        _ => Some(format!(
            "GoodTrip unknown opcode={} payload={payload}",
            event.opcode
        )),
    }
}

#[derive(Clone)]
struct EntityLagMatch {
    entity_index: u32,
    entity_type: EntityType,
    leading_endpoint: u32,
    lagging_endpoint: u32,
    leading_line: usize,
    lagging_line: usize,
    compared_vectors: usize,
}

fn generic_findings(
    diff: &ParsedDiff,
    checksums_diverged: bool,
    global_rng_diverged: bool,
    diff_source: &str,
    rng_history: &RngHistorySummary,
    rng_source: &str,
) -> Vec<Finding> {
    let mut findings = Vec::new();
    if checksums_diverged {
        findings.push(Finding {
            code: "ENDPOINT_CHECKSUM_DIVERGED".into(),
            severity: FindingSeverity::Info,
            confidence: FindingConfidence::High,
            title: "端点帧状态 checksum 不一致".into(),
            summary: format!(
                "frame {} 的端点状态 checksum 已分歧；这是 desync 的直接检测事实。",
                diff.frame
            ),
            evidence: std::iter::once(Evidence {
                source: diff_source.into(),
                line: Some(diff.frame_line),
                detail: format!("desync frame {}", diff.frame),
            })
            .chain(diff.checksums.iter().map(|(endpoint, checksum)| Evidence {
                source: diff_source.into(),
                line: Some(checksum.line),
                detail: format!("Endpoint {endpoint}: checksum {}", checksum.checksum),
            }))
            .collect(),
            recommendation: None,
        });
    }
    if global_rng_diverged {
        findings.push(Finding {
            code: "GLOBAL_RNG_DIVERGED".into(),
            severity: FindingSeverity::Warning,
            confidence: FindingConfidence::High,
            title: "全局 RNG 状态已经分歧".into(),
            summary: "各端点的 Global RNG checksum 不同；随机调用次数或调用时机已不一致。".into(),
            evidence: diff
                .checksums
                .iter()
                .map(|(endpoint, checksum)| Evidence {
                    source: diff_source.into(),
                    line: Some(checksum.line),
                    detail: format!(
                        "Endpoint {endpoint}: global RNG {}",
                        checksum.global_rng_checksum
                    ),
                })
                .collect(),
            recommendation: Some(
                "结合紧邻 desync 的同步操作和实体更新偏移定位首次额外/缺失的随机调用。".into(),
            ),
        });
    }

    let lag_matches = find_entity_lag_matches(&diff.entities);
    if !lag_matches.is_empty() {
        let confidence = if lag_matches
            .iter()
            .all(|lag_match| lag_match.compared_vectors >= 2)
        {
            FindingConfidence::High
        } else {
            FindingConfidence::Medium
        };
        let mut evidence = Vec::new();
        for lag_match in &lag_matches {
            evidence.push(Evidence {
                source: diff_source.into(),
                line: Some(lag_match.lagging_line),
                detail: format!(
                    "实体 {} {}：Endpoint {} 的 post 等于 Endpoint {} 的 pre",
                    lag_match.entity_index,
                    lag_match.entity_type.display_name(),
                    lag_match.lagging_endpoint,
                    lag_match.leading_endpoint
                ),
            });
            evidence.push(Evidence {
                source: diff_source.into(),
                line: Some(lag_match.leading_line),
                detail: format!(
                    "Endpoint {} 在同一实体上已推进到下一 post 状态",
                    lag_match.leading_endpoint
                ),
            });
        }
        findings.push(Finding {
            code: "ENTITY_ONE_UPDATE_OFFSET".into(),
            severity: FindingSeverity::Warning,
            confidence,
            title: "检测到实体一更新偏移".into(),
            summary: format!(
                "{} 组运动实体满足“落后端 post == 领先端 pre”；这是实体更新次数相差一次的证据，不是玩家角色状态标签。",
                lag_matches.len()
            ),
            evidence,
            recommendation: Some(
                "检查该实体生成/更新前后的房间切换、handler 副作用和 RNG 调用是否在所有端点同阶段执行。"
                    .into(),
            ),
        });
    }

    let zero_sign_entities = diff
        .entities
        .iter()
        .filter(|entity| {
            entity
                .entity_type
                .as_ref()
                .is_some_and(|entity_type| entity_type.class == EntityClass::Player)
                && entity_has_zero_sign_only_difference(entity)
        })
        .collect::<Vec<_>>();
    if !zero_sign_entities.is_empty() {
        findings.push(Finding {
            code: "PLAYER_ZERO_SIGN_ONLY".into(),
            severity: FindingSeverity::Info,
            confidence: FindingConfidence::High,
            title: "玩家快照仅存在零符号差异".into(),
            summary: "部分玩家向量只在 +0.0/-0.0 的符号位上不同；数值比较时已规范化，但原始 checksum 仍可能包含该位差异。".into(),
            evidence: zero_sign_entities
                .iter()
                .flat_map(|entity| {
                    entity.observations.iter().map(|observation| Evidence {
                        source: diff_source.into(),
                        line: Some(observation.source_line),
                        detail: format!(
                            "实体 {} Endpoint {} 的玩家向量包含 signed zero",
                            entity.entity_index, observation.endpoint
                        ),
                    })
                })
                .collect(),
            recommendation: None,
        });
    }

    let micro_drift_entities = diff
        .entities
        .iter()
        .filter(|entity| {
            entity
                .entity_type
                .as_ref()
                .is_some_and(|entity_type| entity_type.class == EntityClass::Player)
                && entity_has_submicro_velocity_drift(entity)
        })
        .collect::<Vec<_>>();
    if !micro_drift_entities.is_empty() {
        findings.push(Finding {
            code: "PLAYER_SUBMICRO_VELOCITY_DRIFT".into(),
            severity: FindingSeverity::Info,
            confidence: FindingConfidence::High,
            title: "玩家速度存在亚微量残差".into(),
            summary: format!(
                "{} 个玩家实体的非零速度分量绝对值不超过 {:.0e}；保留为证据，但不把它单独提升为主要原因。",
                micro_drift_entities.len(),
                PLAYER_MICRO_DRIFT_LIMIT
            ),
            evidence: micro_drift_entities
                .iter()
                .flat_map(|entity| {
                    entity.observations.iter().map(|observation| Evidence {
                        source: diff_source.into(),
                        line: Some(observation.source_line),
                        detail: format!(
                            "实体 {} Endpoint {} 玩家速度为亚微量值",
                            entity.entity_index, observation.endpoint
                        ),
                    })
                })
                .collect(),
            recommendation: None,
        });
    }

    if rng_history.unresolved_symbol_count > 0 {
        findings.push(Finding {
            code: "RNG_STACK_SYMBOLS_UNRESOLVED".into(),
            severity: FindingSeverity::Info,
            confidence: FindingConfidence::High,
            title: "RNG 调用栈符号未正确解析".into(),
            summary: format!(
                "RNG 历史包含 {} 个 epoxy_* 标签；这些是地址误符号化结果，不能据此归因 OpenGL。",
                rng_history.unresolved_symbol_count
            ),
            evidence: vec![Evidence {
                source: rng_source.into(),
                line: None,
                detail: format!(
                    "{} 次 RNG 记录，{} 个未解析栈标签",
                    rng_history.event_count, rng_history.unresolved_symbol_count
                ),
            }],
            recommendation: Some("需要正确的 J460 符号或地址映射后再解释调用栈。".into()),
        });
    }
    findings
}

fn add_sync_findings(
    sync: &SyncCorrelation,
    game_log: &ParsedGameLog,
    global_rng_diverged: bool,
    entity_lag_detected: bool,
    game_source: &str,
    findings: &mut Vec<Finding>,
) {
    if !matches!(
        sync.status,
        SyncCorrelationStatus::Matched | SyncCorrelationStatus::Explicit
    ) {
        return;
    }
    let sync_source = sync.log.clone().unwrap_or_else(|| "Sync JSONL".into());
    if sync.gate.failure_count > 0 {
        findings.push(Finding {
            code: "SYNC_GATE_FAILURE".into(),
            severity: FindingSeverity::Critical,
            confidence: FindingConfidence::High,
            title: "Isaac Sync 在 desync 前记录了门控/分发失败".into(),
            summary: format!(
                "相关帧窗口内有 {} 个 SyncFailure 或 SyncDispatchFailure。",
                sync.gate.failure_count
            ),
            evidence: sync
                .gate
                .events
                .iter()
                .filter(|event| matches!(event.event_type, 36 | 46))
                .map(|event| Evidence {
                    source: sync_source.clone(),
                    line: Some(event.source_line),
                    detail: format!("frame {}: {}", event.frame, event.message),
                })
                .collect(),
            recommendation: Some(
                "先修复对应 Native error/dispatch failure，再判断 Mod 逻辑。".into(),
            ),
        });
    } else if sync.gate.stall_begin_count > sync.gate.stall_end_count {
        findings.push(Finding {
            code: "SYNC_GATE_STALL".into(),
            severity: FindingSeverity::Warning,
            confidence: FindingConfidence::High,
            title: "Isaac Sync 自定义 ready gate 存在未恢复停顿".into(),
            summary: "desync 前窗口中出现 stall begin，但没有对应 stall end。".into(),
            evidence: sync
                .gate
                .events
                .iter()
                .map(|event| Evidence {
                    source: sync_source.clone(),
                    line: Some(event.source_line),
                    detail: format!(
                        "frame {} eventType {}: {}",
                        event.frame, event.event_type, event.message
                    ),
                })
                .collect(),
            recommendation: Some("检查缺失的 all-slot frame record 与 sidecar 接收链路。".into()),
        });
    } else if sync.gate.stall_begin_count > 0 {
        findings.push(Finding {
            code: "SYNC_GATE_RECOVERED_STALL".into(),
            severity: FindingSeverity::Info,
            confidence: FindingConfidence::High,
            title: "Isaac Sync ready gate 曾停顿但已恢复".into(),
            summary: "相关窗口存在成对的 custom ready stall begin/end。".into(),
            evidence: sync
                .gate
                .events
                .iter()
                .map(|event| Evidence {
                    source: sync_source.clone(),
                    line: Some(event.source_line),
                    detail: format!("frame {}: {}", event.frame, event.message),
                })
                .collect(),
            recommendation: None,
        });
    } else {
        findings.push(Finding {
            code: "SYNC_GATE_NO_STALL_EVIDENCE".into(),
            severity: FindingSeverity::Info,
            confidence: FindingConfidence::High,
            title: "未发现 Isaac Sync 自定义门控停顿或失败证据".into(),
            summary: "相关 16 帧内没有 eventType 34/35/36/46；这只排除已记录的自定义门控/分发异常，不证明原版帧更新从未停顿。".into(),
            evidence: vec![Evidence {
                source: sync_source.clone(),
                line: None,
                detail: "相关 session 的 custom ready stall/failure 事件计数为 0".into(),
            }],
            recommendation: None,
        });
    }

    let teleport = sync.operations.iter().find(|operation| {
        operation.frame_offset == -1
            && operation.port == GOODTRIP_PORT
            && operation.opcode == GOODTRIP_OPCODE_TELEPORT
    });
    let Some(teleport) = teleport else {
        return;
    };
    let map_held = sync.operations.iter().find(|operation| {
        operation.frame_offset == -2
            && operation.sender_slot == teleport.sender_slot
            && operation.port == GOODTRIP_PORT
            && operation.opcode == GOODTRIP_OPCODE_MAP_HELD
    });
    let strong_divergence = global_rng_diverged || entity_lag_detected;
    let high_confidence =
        map_held.is_some() && game_log.summary.goodtrip_executed && strong_divergence;
    let mut evidence = Vec::new();
    if let Some(map_held) = map_held {
        evidence.push(Evidence {
            source: sync_source.clone(),
            line: Some(map_held.source_line),
            detail: format!(
                "F-2 dispatch: {}",
                map_held
                    .decoded
                    .clone()
                    .unwrap_or_else(|| "GoodTrip map-held".into())
            ),
        });
    }
    evidence.push(Evidence {
        source: sync_source,
        line: Some(teleport.source_line),
        detail: format!(
            "F-1 dispatch: {}",
            teleport
                .decoded
                .clone()
                .unwrap_or_else(|| "GoodTrip teleport".into())
        ),
    });
    if let Some(line) = game_log.goodtrip_line {
        evidence.push(Evidence {
            source: game_source.into(),
            line: Some(line),
            detail: "Running Lua Script 确认 GoodTrip for Online 实际执行".into(),
        });
    }
    findings.push(Finding {
        code: "GOODTRIP_TELEPORT_PRECEDES_DESYNC".into(),
        severity: FindingSeverity::Warning,
        confidence: if high_confidence {
            FindingConfidence::High
        } else {
            FindingConfidence::Medium
        },
        title: "GoodTrip 房间切换紧邻 desync".into(),
        summary: if high_confidence {
            "检测到同一 sender 的 F-2 map-held、F-1 teleport、F desync，并伴随 RNG 或实体更新分歧；GoodTrip handler/房间切换阶段是高置信度触发点，但日志本身仍不是形式证明。".into()
        } else {
            "检测到 F-1 GoodTrip teleport，但缺少完整的 map-held、Lua 执行或状态分歧证据；仅作为中等置信度时序关联。".into()
        },
        evidence,
        recommendation: Some(
            "检查 GoodTrip handler 是否传播 executor 的拒绝结果，并确保 StartRoomTransition 在所有端点的同一模拟阶段成功执行。"
                .into(),
        ),
    });
}

fn find_entity_lag_matches(entities: &[EntityDifference]) -> Vec<EntityLagMatch> {
    let mut matches = Vec::new();
    for entity in entities {
        for leading in &entity.observations {
            if !observation_moved(leading) {
                continue;
            }
            for lagging in &entity.observations {
                if leading.endpoint == lagging.endpoint
                    || leading.entity_type != lagging.entity_type
                {
                    continue;
                }
                let compared_vectors = post_matches_pre(lagging, leading);
                if compared_vectors > 0 {
                    matches.push(EntityLagMatch {
                        entity_index: entity.entity_index,
                        entity_type: leading.entity_type.clone(),
                        leading_endpoint: leading.endpoint,
                        lagging_endpoint: lagging.endpoint,
                        leading_line: leading.source_line,
                        lagging_line: lagging.source_line,
                        compared_vectors,
                    });
                }
            }
        }
    }
    matches
}

fn post_matches_pre(lagging: &EntityObservation, leading: &EntityObservation) -> usize {
    let pairs = [
        (lagging.post_position, leading.pre_position),
        (lagging.post_velocity, leading.pre_velocity),
    ];
    let mut compared = 0;
    for (post, pre) in pairs {
        match (post, pre) {
            (Some(post), Some(pre)) if vectors_equal(post, pre) => compared += 1,
            (Some(_), Some(_)) => return 0,
            _ => {}
        }
    }
    compared
}

fn observation_moved(observation: &EntityObservation) -> bool {
    [
        (observation.pre_position, observation.post_position),
        (observation.pre_velocity, observation.post_velocity),
    ]
    .into_iter()
    .any(|(pre, post)| matches!((pre, post), (Some(pre), Some(post)) if !vectors_equal(pre, post)))
}

fn entity_has_zero_sign_only_difference(entity: &EntityDifference) -> bool {
    let vector_sets = [
        entity
            .observations
            .iter()
            .map(|observation| observation.pre_position)
            .collect::<Vec<_>>(),
        entity
            .observations
            .iter()
            .map(|observation| observation.pre_velocity)
            .collect::<Vec<_>>(),
        entity
            .observations
            .iter()
            .map(|observation| observation.post_position)
            .collect::<Vec<_>>(),
        entity
            .observations
            .iter()
            .map(|observation| observation.post_velocity)
            .collect::<Vec<_>>(),
    ];
    vector_sets.iter().any(|vectors| {
        let Some(first) = vectors.first().copied().flatten() else {
            return false;
        };
        if vectors
            .iter()
            .any(|vector| vector.is_none_or(|vector| !vectors_equal(first, vector)))
        {
            return false;
        }
        vectors
            .iter()
            .filter_map(|vector| *vector)
            .any(|vector| zero_sign_diff(first.x, vector.x) || zero_sign_diff(first.y, vector.y))
    })
}

fn entity_has_submicro_velocity_drift(entity: &EntityDifference) -> bool {
    let values = entity
        .observations
        .iter()
        .flat_map(|observation| [observation.pre_velocity, observation.post_velocity])
        .flatten()
        .flat_map(|vector| [vector.x, vector.y])
        .collect::<Vec<_>>();
    values.iter().any(|value| *value != 0.0)
        && values
            .iter()
            .all(|value| value.abs() <= PLAYER_MICRO_DRIFT_LIMIT)
}

fn sort_findings(findings: &mut [Finding]) {
    findings.sort_by(|left, right| {
        finding_priority(&right.code)
            .cmp(&finding_priority(&left.code))
            .then_with(|| left.code.cmp(&right.code))
    });
}

fn finding_priority(code: &str) -> u32 {
    match code {
        "SYNC_GATE_FAILURE" => 100,
        "SYNC_GATE_STALL" => 95,
        "GOODTRIP_TELEPORT_PRECEDES_DESYNC" => 90,
        "ENTITY_ONE_UPDATE_OFFSET" => 80,
        "GLOBAL_RNG_DIVERGED" => 70,
        "ENDPOINT_CHECKSUM_DIVERGED" => 60,
        "SYNC_GATE_RECOVERED_STALL" => 50,
        "SYNC_GATE_NO_STALL_EVIDENCE" => 40,
        "PLAYER_SUBMICRO_VELOCITY_DRIFT" => 30,
        "PLAYER_ZERO_SIGN_ONLY" => 20,
        "RNG_STACK_SYMBOLS_UNRESOLVED" => 10,
        _ => 0,
    }
}

fn primary_finding_code(report: &DesyncReport) -> String {
    report
        .findings
        .iter()
        .max_by_key(|finding| finding_priority(&finding.code))
        .map(|finding| finding.code.clone())
        .unwrap_or_else(|| "UNCLASSIFIED".into())
}

fn cluster_signature(report: &DesyncReport, primary: &str) -> String {
    let mut operations = report
        .sync
        .operations
        .iter()
        .filter(|operation| operation.frame_offset >= -3 && operation.frame_offset <= 0)
        .map(|operation| {
            format!(
                "{:+}:{}/{}",
                operation.frame_offset, operation.port, operation.opcode
            )
        })
        .collect::<Vec<_>>();
    operations.sort();
    operations.dedup();
    format!(
        "{primary}|ops={}|rng={}|lag={}",
        if operations.is_empty() {
            "none".into()
        } else {
            operations.join(",")
        },
        u8::from(report.desync.global_rng_diverged),
        u8::from(report.desync.one_update_offset_count > 0)
    )
}

fn read_text(path: &Path, label: &str) -> Result<String, DesyncAnalyzeError> {
    fs::read_to_string(path)
        .map(|value| value.trim_start_matches('\u{feff}').to_owned())
        .map_err(|error| DesyncAnalyzeError::Input(format!("无法读取 {label}：{error}")))
}

fn extract_parenthesized(text: &str, label: &str) -> Option<String> {
    let label_index = text.find(label)?;
    let rest = &text[label_index + label.len()..];
    let open = rest.find('(')?;
    let after_open = &rest[open + 1..];
    let close = after_open.find(')')?;
    Some(after_open[..close].trim().to_owned())
}

fn parse_vector2(value: &str) -> Option<Vector2> {
    let (x, y) = value.split_once(',')?;
    let x = x.trim().parse::<f64>().ok()?;
    let y = y.trim().parse::<f64>().ok()?;
    if !x.is_finite() || !y.is_finite() {
        return None;
    }
    Some(Vector2 { x, y })
}

fn parse_first_u32(value: &str) -> Option<u32> {
    value
        .trim_start()
        .chars()
        .take_while(char::is_ascii_digit)
        .collect::<String>()
        .parse()
        .ok()
}

fn parse_first_usize(value: &str) -> Option<usize> {
    value
        .trim_start()
        .chars()
        .take_while(char::is_ascii_digit)
        .collect::<String>()
        .parse()
        .ok()
}

fn word_after<'a>(text: &'a str, marker: &str) -> Option<&'a str> {
    value_after(text, marker)?
        .split_whitespace()
        .next()
        .map(|value| value.trim_matches(|character: char| !character.is_ascii_hexdigit()))
}

fn value_after<'a>(text: &'a str, marker: &str) -> Option<&'a str> {
    let index = text.find(marker)?;
    Some(text[index + marker.len()..].trim())
}

fn is_hex_word(value: &str) -> bool {
    value.len() == 8 && value.chars().all(|character| character.is_ascii_hexdigit())
}

fn is_framestate_entity_line(line: &str) -> bool {
    let Some((index, rest)) = line.split_once(':') else {
        return false;
    };
    !index.is_empty()
        && index.chars().all(|character| character.is_ascii_digit())
        && rest.split_whitespace().next().is_some_and(|kind| {
            let mut parts = kind.split('.');
            parts.next().is_some_and(|part| part.parse::<u32>().is_ok())
                && parts.next().is_some_and(|part| part.parse::<u32>().is_ok())
                && parts.next().is_some_and(|part| part.parse::<u32>().is_ok())
        })
}

fn parse_game_log_frame(line: &str) -> Option<u32> {
    if let Some(index) = line.find("[Frame") {
        let rest = &line[index + "[Frame".len()..];
        let rest = rest
            .trim_start()
            .strip_prefix(':')
            .unwrap_or(rest.trim_start());
        return parse_first_u32(rest);
    }
    value_after(line, "Desync detected on frame:").and_then(parse_first_u32)
}

fn strip_log_prefix(line: &str) -> &str {
    line.split_once("] - ").map_or(line, |(_, message)| message)
}

fn sanitize_mod_path(value: &str, include_identifiers: bool, loaded: bool) -> String {
    let value = value.trim();
    if include_identifiers {
        return value.to_owned();
    }
    let normalized = value.replace('\\', "/");
    let lower = normalized.to_ascii_lowercase();
    if let Some(index) = lower.find("/mods/") {
        let relative = &normalized[index + "/mods/".len()..];
        if loaded {
            return relative.split('/').next().unwrap_or(relative).to_owned();
        }
        return relative.to_owned();
    }
    if lower.starts_with("resources/") {
        return normalized;
    }
    Path::new(&normalized)
        .file_name()
        .and_then(|name| name.to_str())
        .unwrap_or("script")
        .to_owned()
}

fn fnv1a_stack(stack: &[String]) -> u64 {
    let mut hash = 0xcbf2_9ce4_8422_2325_u64;
    for line in stack {
        for byte in line.as_bytes().iter().copied().chain([b'\n']) {
            hash ^= u64::from(byte);
            hash = hash.wrapping_mul(0x0000_0100_0000_01b3);
        }
    }
    hash
}

fn vectors_equal(left: Vector2, right: Vector2) -> bool {
    scalar_equal(left.x, right.x) && scalar_equal(left.y, right.y)
}

fn scalar_equal(left: f64, right: f64) -> bool {
    left == right || (left == 0.0 && right == 0.0)
}

fn zero_sign_diff(left: f64, right: f64) -> bool {
    left == 0.0 && right == 0.0 && left.is_sign_negative() != right.is_sign_negative()
}

fn source_label(path: &Path, include_identifiers: bool) -> String {
    if include_identifiers {
        path.display().to_string()
    } else {
        path.file_name()
            .and_then(|name| name.to_str())
            .unwrap_or("artifact")
            .to_owned()
    }
}

fn display_input_path(path: &Path, include_identifiers: bool) -> String {
    if include_identifiers {
        path.display().to_string()
    } else {
        path.file_name()
            .and_then(|name| name.to_str())
            .unwrap_or("<redacted>")
            .to_owned()
    }
}

fn sanitized_incident_id(directory: &Path) -> String {
    let name = directory
        .file_name()
        .and_then(|name| name.to_str())
        .unwrap_or("incident");
    let parts = name.split("__").collect::<Vec<_>>();
    if parts.len() >= 2 {
        return format!("{}__{}", parts[0], parts[1]);
    }
    name.chars()
        .filter(|character| character.is_ascii_alphanumeric() || "_-.".contains(*character))
        .take(32)
        .collect()
}

fn looks_like_incident_directory(path: &Path) -> bool {
    [
        "desync_diff.txt",
        "desync_framestate.txt",
        "desync_log.txt",
        "desync_rng_history.txt",
        "desync_screenshot.png",
        "desync_shared_save.dat",
    ]
    .iter()
    .any(|name| path.join(name).is_file())
}

fn file_incident_time(path: &Path) -> Option<SystemTime> {
    let metadata = path.metadata().ok()?;
    metadata.created().ok().or_else(|| metadata.modified().ok())
}

fn absolute_time_distance(left: SystemTime, right: SystemTime) -> Duration {
    left.duration_since(right)
        .or_else(|_| right.duration_since(left))
        .unwrap_or_default()
}

fn severity_text(severity: FindingSeverity) -> &'static str {
    match severity {
        FindingSeverity::Info => "信息",
        FindingSeverity::Warning => "警告",
        FindingSeverity::Critical => "严重",
    }
}

fn confidence_text(confidence: FindingConfidence) -> &'static str {
    match confidence {
        FindingConfidence::Low => "低",
        FindingConfidence::Medium => "中",
        FindingConfidence::High => "高",
    }
}

impl std::fmt::Display for DesyncReport {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        writeln!(formatter, "Isaac Desync 分析报告")?;
        writeln!(
            formatter,
            "事件: {} | frame {} | {} 个端点 | 本机 {}",
            self.source.incident_id,
            self.desync.frame,
            self.desync.player_count,
            self.desync
                .local_endpoint
                .map_or_else(|| "未知".into(), |value| format!("Endpoint {value}"))
        )?;
        if let Some(primary) = self.findings.first() {
            writeln!(
                formatter,
                "首要发现: [{}置信度] {} ({})",
                confidence_text(primary.confidence),
                primary.title,
                primary.code
            )?;
        }
        writeln!(formatter)?;
        writeln!(formatter, "端点 checksum:")?;
        for endpoint in &self.endpoints {
            writeln!(
                formatter,
                "  - {}{}: state={}, globalRng={}",
                endpoint.alias,
                if endpoint.is_local == Some(true) {
                    " [本机]"
                } else {
                    ""
                },
                endpoint.checksum.as_deref().unwrap_or("unknown"),
                endpoint.global_rng_checksum.as_deref().unwrap_or("unknown")
            )?;
        }
        writeln!(formatter)?;
        writeln!(
            formatter,
            "Isaac Sync: {:?} | 候选 session {} | dispatch {} 条",
            self.sync.status,
            self.sync.candidate_sessions,
            self.sync.operations.len()
        )?;
        if let Some(log) = &self.sync.log {
            writeln!(formatter, "  日志: {log}")?;
        }
        for operation in &self.sync.operations {
            writeln!(
                formatter,
                "  - F{:+} (frame {}), slot {}, port/opcode {}/{}: {}",
                operation.frame_offset,
                operation.frame,
                operation.sender_slot,
                operation.port,
                operation.opcode,
                operation.decoded.as_deref().unwrap_or("未识别操作")
            )?;
        }
        writeln!(
            formatter,
            "  gate: stall begin/end={}/{}, failure={}, 无已记录异常证据={}",
            self.sync.gate.stall_begin_count,
            self.sync.gate.stall_end_count,
            self.sync.gate.failure_count,
            self.sync.gate.no_custom_gate_failure_evidence
        )?;

        writeln!(formatter)?;
        writeln!(formatter, "差异实体: {}", self.entities.len())?;
        for entity in &self.entities {
            writeln!(
                formatter,
                "  - Entity {}: {}",
                entity.entity_index,
                entity
                    .entity_type
                    .as_ref()
                    .map_or_else(|| "端点类型不一致".into(), EntityType::display_name)
            )?;
        }

        writeln!(formatter)?;
        writeln!(formatter, "发现:")?;
        for finding in &self.findings {
            writeln!(
                formatter,
                "  [{} / {}置信度] {} — {}",
                severity_text(finding.severity),
                confidence_text(finding.confidence),
                finding.code,
                finding.summary
            )?;
            for evidence in finding.evidence.iter().take(8) {
                writeln!(
                    formatter,
                    "    证据: {}{} — {}",
                    evidence.source,
                    evidence
                        .line
                        .map_or_else(String::new, |line| format!(":{line}")),
                    evidence.detail
                )?;
            }
            if finding.evidence.len() > 8 {
                writeln!(formatter, "    …另有 {} 条证据", finding.evidence.len() - 8)?;
            }
            if let Some(recommendation) = &finding.recommendation {
                writeln!(formatter, "    建议: {recommendation}")?;
            }
        }
        if !self.warnings.is_empty() {
            writeln!(formatter)?;
            writeln!(formatter, "解析/关联警告:")?;
            for warning in &self.warnings {
                writeln!(formatter, "  - {warning}")?;
            }
        }
        Ok(())
    }
}

impl std::fmt::Display for DesyncBatchReport {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        writeln!(formatter, "Isaac Desync 批量分析")?;
        writeln!(
            formatter,
            "候选 {} | 已分析 {} | 跳过 {} | 聚类 {}",
            self.total_candidates,
            self.analyzed,
            self.skipped.len(),
            self.clusters.len()
        )?;
        writeln!(formatter)?;
        writeln!(formatter, "重复模式:")?;
        for (index, cluster) in self.clusters.iter().enumerate() {
            writeln!(
                formatter,
                "  {}. {} 次 | {}",
                index + 1,
                cluster.count,
                cluster.primary_finding
            )?;
            writeln!(formatter, "     signature: {}", cluster.signature)?;
            writeln!(
                formatter,
                "     incidents: {}",
                cluster.incidents.join(", ")
            )?;
        }
        if !self.skipped.is_empty() {
            writeln!(formatter)?;
            writeln!(formatter, "跳过:")?;
            for skipped in &self.skipped {
                writeln!(formatter, "  - {}: {}", skipped.incident_id, skipped.reason)?;
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    use std::fmt::Write as _;

    const DIFF: &str = r#"Desync detected on frame: 10

--------------------------------------------------------------------------------------------

Number of players: 2
Player Info:
 - Player 0: Username = Player Alpha, ID = 10000000000000001
 - Player 1: Username = Player Beta, ID = 10000000000000002

Checksums:
 - Player0: Checksum (aaaaaaaa), Global RNG checksum (11111111)
 - Player1: Checksum (bbbbbbbb), Global RNG checksum (22222222)

Desyncd Entities:

Entity 1:
 - Player 0: Type: (1.0.0) PostVelocity: (-0.0000000000000000, 0.0000000000000000)
 - Player 1: Type: (1.0.0) PostVelocity: (0.0000000000000000, 0.0000000000000000)
Entity 7:
 - Player 0: Type: (1000.33.0) PrePosition: (2.0, 2.0) PreVelocity: (1.0, 1.0) PostPosition: (3.0, 3.0) PostVelocity: (2.0, 2.0) GlobalSeed: (11111111)
 - Player 1: Type: (1000.33.0) PrePosition: (1.0, 1.0) PreVelocity: (0.0, 0.0) PostPosition: (2.0, 2.0) PostVelocity: (1.0, 1.0) GlobalSeed: (22222222)
"#;

    const FRAMESTATE_LOCAL_ZERO: &str = r#"
========== DESYNCED (at frame 10), dumping frame information
----------
Frame 10, checksum aaaaaaaa, global RNG checksum 11111111 !!DESYNCED!!
0000: 1.0.0 pre(0, 0, 0, 0) post(0, 0, 0, 0) deadbeef G:11111111
"#;

    const GAME_LOG_EXECUTED: &str = r#"[INFO] - LOADED MOD C:\game\mods\other-loaded\content\
[INFO] - LOADED MOD C:\game\mods\goodtrip for online\content\
[INFO] - Running Lua Script: C:\game\mods\goodtrip for online\main.lua
[INFO] - [Frame 9] Starting room transition (type 1)
[INFO] - [Frame: 11] Checksum mismatch (frame 10): local aaaaaaaa, remote bbbbbbbb
"#;

    const RNG: &str = r#"Current Frame = 11
Desync Frame = 10
****** Generated random number 123 on frame 10 ******
epoxy_handle_external_wglMakeCurrent (0x1234)
*************************** End ****************************
"#;

    fn write_bundle(directory: &Path, frame_state: Option<&str>, game_log: Option<&str>) {
        fs::create_dir_all(directory).unwrap();
        fs::write(directory.join("desync_diff.txt"), DIFF).unwrap();
        if let Some(frame_state) = frame_state {
            fs::write(directory.join("desync_framestate.txt"), frame_state).unwrap();
        }
        if let Some(game_log) = game_log {
            fs::write(directory.join("desync_log.txt"), game_log).unwrap();
        }
        fs::write(directory.join("desync_rng_history.txt"), RNG).unwrap();
    }

    fn sync_event(
        qpc: i64,
        event_type: u32,
        online_frame: u32,
        operation_frame: u32,
        session: u64,
        opcode: u16,
        payload: Value,
    ) -> Value {
        json!({
            "sequence": qpc,
            "qpc": qpc,
            "eventType": event_type,
            "state": 6,
            "error": 0,
            "onlineFrame": online_frame,
            "sessionToken": session,
            "frameFirst": 0,
            "operationFrame": operation_frame,
            "senderSlot": if event_type == 45 { 1 } else { 0 },
            "port": if event_type == 45 { GOODTRIP_PORT } else { 0 },
            "opcode": opcode,
            "payloadKind": if event_type == 45 { 1 } else { 0 },
            "payloadBits": "0000000000000000",
            "payload": payload,
            "message": if event_type == 45 { "Lua handler dispatched" } else { "frame marker" }
        })
    }

    fn write_sync_log(path: &Path, events: &[Value]) {
        let text = events
            .iter()
            .map(Value::to_string)
            .collect::<Vec<_>>()
            .join("\n");
        fs::write(path, format!("{text}\n")).unwrap();
    }

    fn goodtrip_sync_log(path: &Path) {
        write_sync_log(
            path,
            &[
                sync_event(100, 45, 8, 8, 9, GOODTRIP_OPCODE_MAP_HELD, json!(0)),
                sync_event(200, 45, 9, 9, 9, GOODTRIP_OPCODE_TELEPORT, json!(84)),
                sync_event(300, 33, 10, 0, 9, 0, Value::Null),
            ],
        );
    }

    #[test]
    fn current_shape_maps_local_endpoint_and_reports_goodtrip_lag() {
        let temp = tempfile::tempdir().unwrap();
        let bundle = temp.path().join("08_10_2026__13_25_51__Player");
        write_bundle(
            &bundle,
            Some(FRAMESTATE_LOCAL_ZERO),
            Some(GAME_LOG_EXECUTED),
        );
        let sync = temp.path().join("isaac-sync-test.jsonl");
        goodtrip_sync_log(&sync);
        let report = analyze_desync(
            &bundle,
            &DesyncAnalyzeOptions {
                sync_log: Some(sync),
                ..DesyncAnalyzeOptions::default()
            },
        )
        .unwrap();

        assert_eq!(report.desync.local_endpoint, Some(0));
        assert_eq!(report.desync.one_update_offset_count, 1);
        assert_eq!(
            report.entities[1]
                .entity_type
                .as_ref()
                .unwrap()
                .name
                .as_deref(),
            Some("TINY_FLY")
        );
        assert!(report.findings.iter().any(|finding| {
            finding.code == "GOODTRIP_TELEPORT_PRECEDES_DESYNC"
                && finding.confidence == FindingConfidence::High
        }));
        assert!(
            report
                .findings
                .iter()
                .any(|finding| { finding.code == "SYNC_GATE_NO_STALL_EVIDENCE" })
        );
        let lag = report
            .findings
            .iter()
            .find(|finding| finding.code == "ENTITY_ONE_UPDATE_OFFSET")
            .unwrap();
        assert!(lag.summary.contains("不是玩家角色状态标签"));
        assert!(
            lag.evidence[0]
                .detail
                .contains("Endpoint 1 的 post 等于 Endpoint 0 的 pre")
        );
    }

    #[test]
    fn framestate_can_map_endpoint_one() {
        let temp = tempfile::tempdir().unwrap();
        let bundle = temp.path().join("incident");
        let frame_state = FRAMESTATE_LOCAL_ZERO
            .replace("checksum aaaaaaaa", "checksum bbbbbbbb")
            .replace("checksum 11111111", "checksum 22222222");
        write_bundle(&bundle, Some(&frame_state), None);
        let report = analyze_desync(&bundle, &DesyncAnalyzeOptions::default()).unwrap();
        assert_eq!(report.desync.local_endpoint, Some(1));
        assert_eq!(report.endpoints[1].is_local, Some(true));
    }

    #[test]
    fn loaded_mod_is_not_execution_evidence() {
        let temp = tempfile::tempdir().unwrap();
        let bundle = temp.path().join("incident");
        write_bundle(
            &bundle,
            Some(FRAMESTATE_LOCAL_ZERO),
            Some("[INFO] - LOADED MOD C:\\game\\mods\\goodtrip for online\\content\\\n"),
        );
        let sync = temp.path().join("isaac-sync-test.jsonl");
        goodtrip_sync_log(&sync);
        let report = analyze_desync(
            &bundle,
            &DesyncAnalyzeOptions {
                sync_log: Some(sync),
                ..DesyncAnalyzeOptions::default()
            },
        )
        .unwrap();
        assert!(!report.game_log.goodtrip_executed);
        let finding = report
            .findings
            .iter()
            .find(|finding| finding.code == "GOODTRIP_TELEPORT_PRECEDES_DESYNC")
            .unwrap();
        assert_eq!(finding.confidence, FindingConfidence::Medium);
        assert!(
            !finding
                .evidence
                .iter()
                .any(|evidence| evidence.detail.contains("Running Lua Script"))
        );
    }

    #[test]
    fn parser_accepts_four_endpoints_scientific_notation_and_sparse_entities() {
        let temp = tempfile::tempdir().unwrap();
        let bundle = temp.path().join("incident");
        fs::create_dir_all(&bundle).unwrap();
        let mut diff =
            String::from("Desync detected on frame: 99\nNumber of players: 4\nPlayer Info:\n");
        for endpoint in 0..4 {
            writeln!(
                diff,
                " - Player {endpoint}: Username = P{endpoint}, ID = 1000000000000000{endpoint}"
            )
            .unwrap();
        }
        diff.push_str("Checksums:\n");
        for endpoint in 0..4 {
            writeln!(
                diff,
                " - Player{endpoint}: Checksum ({endpoint}{endpoint}{endpoint}{endpoint}{endpoint}{endpoint}{endpoint}{endpoint}), Global RNG checksum (aaaaaaaa)"
            )
            .unwrap();
        }
        diff.push_str("Desyncd Entities:\nEntity 17:\n");
        for endpoint in 0..4 {
            writeln!(
                diff,
                " - Player {endpoint}: Type: (5.100.131) PrePosition: (1e-7, -0.0) PostPosition: (2e-7, 0.0)"
            )
            .unwrap();
        }
        fs::write(bundle.join("desync_diff.txt"), diff).unwrap();
        let report = analyze_desync(&bundle, &DesyncAnalyzeOptions::default()).unwrap();
        assert_eq!(report.desync.player_count, 4);
        assert_eq!(report.entities[0].entity_index, 17);
        assert_eq!(
            report.entities[0].observations[0].pre_position.unwrap().x,
            1e-7
        );
    }

    #[test]
    fn approximate_state_is_not_a_one_update_match() {
        let temp = tempfile::tempdir().unwrap();
        let bundle = temp.path().join("incident");
        let diff = DIFF.replace("PostPosition: (2.0, 2.0)", "PostPosition: (2.0000001, 2.0)");
        fs::create_dir_all(&bundle).unwrap();
        fs::write(bundle.join("desync_diff.txt"), diff).unwrap();
        let report = analyze_desync(&bundle, &DesyncAnalyzeOptions::default()).unwrap();
        assert_eq!(report.desync.one_update_offset_count, 0);
        assert!(
            !report
                .findings
                .iter()
                .any(|finding| finding.code == "ENTITY_ONE_UPDATE_OFFSET")
        );
    }

    #[test]
    fn one_update_match_reports_the_reverse_direction() {
        let entity_type = parse_entity_type("1000.7.0").unwrap();
        let observation = |endpoint, pre, post, source_line| EntityObservation {
            endpoint,
            entity_type: entity_type.clone(),
            pre_position: Some(Vector2 { x: pre, y: pre }),
            pre_velocity: Some(Vector2 { x: pre, y: pre }),
            post_position: Some(Vector2 { x: post, y: post }),
            post_velocity: Some(Vector2 { x: post, y: post }),
            global_seed: None,
            source_line,
        };
        let entity = build_entity_difference(
            9,
            vec![observation(0, 1.0, 2.0, 20), observation(1, 2.0, 3.0, 21)],
        );
        let matches = find_entity_lag_matches(&[entity]);
        assert_eq!(matches.len(), 1);
        assert_eq!(matches[0].leading_endpoint, 1);
        assert_eq!(matches[0].lagging_endpoint, 0);
        assert_eq!(matches[0].entity_type.name.as_deref(), Some("BLOOD_SPLAT"));
    }

    #[test]
    fn missing_optional_files_warn_but_missing_diff_is_fatal() {
        let temp = tempfile::tempdir().unwrap();
        let bundle = temp.path().join("incident");
        fs::create_dir_all(&bundle).unwrap();
        fs::write(bundle.join("desync_diff.txt"), DIFF).unwrap();
        let report = analyze_desync(&bundle, &DesyncAnalyzeOptions::default()).unwrap();
        assert!(
            report
                .warnings
                .iter()
                .any(|warning| warning.contains("framestate"))
        );
        assert!(
            report
                .warnings
                .iter()
                .any(|warning| warning.contains("desync_log"))
        );

        let missing = temp.path().join("missing");
        fs::create_dir_all(&missing).unwrap();
        assert!(matches!(
            analyze_desync(&missing, &DesyncAnalyzeOptions::default()),
            Err(DesyncAnalyzeError::Input(_))
        ));
    }

    #[test]
    fn duplicate_frame_sessions_are_ambiguous_and_do_not_trigger_goodtrip() {
        let temp = tempfile::tempdir().unwrap();
        let bundle = temp.path().join("incident");
        write_bundle(
            &bundle,
            Some(FRAMESTATE_LOCAL_ZERO),
            Some(GAME_LOG_EXECUTED),
        );
        let sync = temp.path().join("isaac-sync-test.jsonl");
        write_sync_log(
            &sync,
            &[
                sync_event(100, 33, 10, 0, 9, 0, Value::Null),
                sync_event(100, 33, 10, 0, 10, 0, Value::Null),
            ],
        );
        let report = analyze_desync(
            &bundle,
            &DesyncAnalyzeOptions {
                sync_log: Some(sync),
                ..DesyncAnalyzeOptions::default()
            },
        )
        .unwrap();
        assert_eq!(report.sync.status, SyncCorrelationStatus::Ambiguous);
        assert!(
            !report
                .findings
                .iter()
                .any(|finding| finding.code == "GOODTRIP_TELEPORT_PRECEDES_DESYNC")
        );
    }

    #[test]
    fn sync_dispatch_failure_is_reported() {
        let temp = tempfile::tempdir().unwrap();
        let bundle = temp.path().join("incident");
        write_bundle(&bundle, Some(FRAMESTATE_LOCAL_ZERO), None);
        let sync = temp.path().join("isaac-sync-test.jsonl");
        let mut failure = sync_event(200, 46, 9, 0, 9, 0, Value::Null);
        failure["error"] = json!(308);
        failure["message"] = json!("deterministic dispatch failed");
        write_sync_log(
            &sync,
            &[
                sync_event(100, 33, 8, 0, 9, 0, Value::Null),
                failure,
                sync_event(300, 33, 10, 0, 9, 0, Value::Null),
            ],
        );
        let report = analyze_desync(
            &bundle,
            &DesyncAnalyzeOptions {
                sync_log: Some(sync),
                ..DesyncAnalyzeOptions::default()
            },
        )
        .unwrap();
        assert_eq!(report.sync.gate.failure_count, 1);
        assert_eq!(report.findings[0].code, "SYNC_GATE_FAILURE");
    }

    #[test]
    fn batch_skips_incomplete_bundle_and_clusters_repeated_pattern() {
        let temp = tempfile::tempdir().unwrap();
        write_bundle(&temp.path().join("01_01_2026__00_00_01__A"), None, None);
        write_bundle(&temp.path().join("01_01_2026__00_00_02__B"), None, None);
        let incomplete = temp.path().join("01_01_2026__00_00_03__C");
        fs::create_dir_all(&incomplete).unwrap();
        fs::write(incomplete.join("desync_log.txt"), "log").unwrap();
        fs::create_dir_all(temp.path().join("sessions")).unwrap();

        let report = analyze_desync_root(temp.path(), &DesyncAnalyzeOptions::default()).unwrap();
        assert_eq!(report.total_candidates, 3);
        assert_eq!(report.analyzed, 2);
        assert_eq!(report.skipped.len(), 1);
        assert_eq!(report.clusters[0].count, 2);
        assert!(report.clusters[0].signature.contains("lag=1"));
    }

    #[test]
    fn text_and_json_contract_are_private_by_default() {
        let temp = tempfile::tempdir().unwrap();
        let bundle = temp.path().join("08_10_2026__13_25_51__SensitiveName");
        write_bundle(
            &bundle,
            Some(FRAMESTATE_LOCAL_ZERO),
            Some(GAME_LOG_EXECUTED),
        );
        let report = analyze_desync(&bundle, &DesyncAnalyzeOptions::default()).unwrap();
        let text = report.to_string();
        let json = serde_json::to_string_pretty(&report).unwrap();
        assert!(text.starts_with("Isaac Desync 分析报告\n事件: 08_10_2026__13_25_51"));
        assert!(json.contains("\"schemaVersion\": 1"));
        assert!(!json.contains("Player Alpha"));
        assert!(!json.contains("10000000000000001"));
        assert!(!json.contains("SensitiveName"));
        assert!(!json.contains(&temp.path().display().to_string()));

        let identified = analyze_desync(
            &bundle,
            &DesyncAnalyzeOptions {
                include_identifiers: true,
                ..DesyncAnalyzeOptions::default()
            },
        )
        .unwrap();
        let identified_json = serde_json::to_string(&identified).unwrap();
        assert!(identified_json.contains("Player Alpha"));
        assert!(identified_json.contains("10000000000000001"));
        assert!(identified_json.contains("SensitiveName"));
    }
}
