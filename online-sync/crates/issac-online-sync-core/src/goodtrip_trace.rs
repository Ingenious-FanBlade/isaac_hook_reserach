use std::collections::{BTreeMap, BTreeSet};
use std::fs::File;
use std::io::{BufRead, BufReader};
use std::path::Path;

use serde::Serialize;
use serde_json::Value;
use thiserror::Error;

use crate::{AnalyzeError, GroupAnalyzeOptions, analyze_group_with_options};

pub const GOODTRIP_TRACE_REPORT_SCHEMA_VERSION: u32 = 1;
const GOODTRIP_PORT: u16 = 30_940;
const GOODTRIP_TELEPORT_OPCODE: u16 = 1;
const TRACE_PREFIX: &str = "GT_SYNC_TRACE_V2 ";
const TRACE_FIELDS: [&str; 21] = [
    "phase",
    "operationFrame",
    "gameFrame",
    "senderSlot",
    "localSlot",
    "gid",
    "flags",
    "playerIndex",
    "currentRoom",
    "targetRoom",
    "ok",
    "reason",
    "planHash",
    "transitionGid",
    "route",
    "curseDamageCount",
    "removeMaze",
    "addTime",
    "animationId",
    "cooldown",
    "playMusic",
];

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct GoodTripTraceAnalyzeOptions {
    pub session: u64,
    pub through_frame: u32,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct GoodTripTraceEndpoint {
    pub label: String,
    pub sync_log: String,
    pub game_log: String,
    pub local_slot: u32,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct GoodTripTraceOperationReport {
    pub operation_frame: u32,
    pub sender_slot: u32,
    pub gid: i32,
    pub flags: u32,
    pub endpoint_phase_counts: Vec<usize>,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct GoodTripTraceFinding {
    pub code: String,
    pub operation_frame: u32,
    pub sender_slot: u32,
    pub gid: i32,
    pub detail: String,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct GoodTripTraceReport {
    pub schema_version: u32,
    pub session: u64,
    pub through_frame: u32,
    pub endpoints: Vec<GoodTripTraceEndpoint>,
    pub operations: Vec<GoodTripTraceOperationReport>,
    pub findings: Vec<GoodTripTraceFinding>,
}

impl GoodTripTraceReport {
    #[must_use]
    pub fn is_pass(&self) -> bool {
        self.findings.is_empty()
    }
}

impl std::fmt::Display for GoodTripTraceReport {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        writeln!(
            formatter,
            "GoodTrip Trace V2 双端报告 [session={}, through-frame={}]",
            self.session, self.through_frame
        )?;
        writeln!(
            formatter,
            "{}: {} 个 teleport operation；{} 个 finding。",
            if self.is_pass() { "PASS" } else { "FAIL" },
            self.operations.len(),
            self.findings.len()
        )?;
        for operation in &self.operations {
            writeln!(
                formatter,
                "  F{}/S{} gid={} flags={} phases={:?}",
                operation.operation_frame,
                operation.sender_slot,
                operation.gid,
                operation.flags,
                operation.endpoint_phase_counts
            )?;
        }
        for finding in &self.findings {
            writeln!(
                formatter,
                "  [{}] F{}/S{} gid={}: {}",
                finding.code,
                finding.operation_frame,
                finding.sender_slot,
                finding.gid,
                finding.detail
            )?;
        }
        Ok(())
    }
}

#[derive(Debug, Error)]
pub enum GoodTripTraceAnalyzeError {
    #[error("{0}")]
    Acceptance(String),
    #[error("{0}")]
    Input(String),
}

impl GoodTripTraceAnalyzeError {
    #[must_use]
    pub fn exit_code(&self) -> i32 {
        match self {
            Self::Acceptance(_) => 1,
            Self::Input(_) => 2,
        }
    }
}

impl From<AnalyzeError> for GoodTripTraceAnalyzeError {
    fn from(error: AnalyzeError) -> Self {
        match error {
            AnalyzeError::Acceptance(message) => Self::Acceptance(message),
            AnalyzeError::Input(message) => Self::Input(message),
        }
    }
}

#[derive(Clone, Copy, Debug, Eq, Ord, PartialEq, PartialOrd)]
struct OperationKey {
    frame: u32,
    sender_slot: u32,
    gid: i32,
    flags: u32,
}

#[derive(Clone, Copy)]
struct DispatchEvent {
    sequence: i64,
}

#[derive(Clone, Copy)]
struct OriginalDispatchEvent {
    sequence: i64,
    count: u16,
    line: usize,
}

struct ParsedSyncLog {
    local_slot: u32,
    teleport_operations: BTreeMap<OperationKey, DispatchEvent>,
    dispatches_by_frame: BTreeMap<u32, Vec<DispatchEvent>>,
    originals_by_frame: BTreeMap<u32, Vec<OriginalDispatchEvent>>,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum TriState {
    NotAvailable,
    False,
    True,
}

impl TriState {
    fn canonical(self) -> Option<u8> {
        match self {
            Self::NotAvailable => None,
            Self::False => Some(0),
            Self::True => Some(1),
        }
    }
}

#[derive(Clone, Debug, Eq, PartialEq)]
struct TraceRecord {
    phase: String,
    operation_frame: u32,
    game_frame: i32,
    sender_slot: i32,
    local_slot: i32,
    gid: i32,
    flags: u32,
    player_index: i32,
    current_room: i32,
    target_room: i32,
    ok: TriState,
    reason: String,
    plan_hash: String,
    transition_gid: i32,
    route: Vec<i32>,
    curse_damage_count: i32,
    remove_maze: TriState,
    add_time: i32,
    animation_id: i32,
    cooldown: i32,
    play_music: TriState,
    line: usize,
}

impl TraceRecord {
    fn key(&self) -> Result<OperationKey, GoodTripTraceAnalyzeError> {
        Ok(OperationKey {
            frame: self.operation_frame,
            sender_slot: self.sender_slot.try_into().map_err(|_| {
                GoodTripTraceAnalyzeError::Input(format!(
                    "trace line {} 的 senderSlot 不是非负 u32。",
                    self.line
                ))
            })?,
            gid: self.gid,
            flags: self.flags,
        })
    }

    fn canonical_plan(&self) -> Result<String, GoodTripTraceAnalyzeError> {
        let remove_maze = self.remove_maze.canonical().ok_or_else(|| {
            GoodTripTraceAnalyzeError::Input(format!(
                "trace line {} 的成功计划缺少 removeMaze。",
                self.line
            ))
        })?;
        let play_music = self.play_music.canonical().ok_or_else(|| {
            GoodTripTraceAnalyzeError::Input(format!(
                "trace line {} 的成功计划缺少 playMusic。",
                self.line
            ))
        })?;
        let route = self
            .route
            .iter()
            .map(i32::to_string)
            .collect::<Vec<_>>()
            .join(",");
        Ok(format!(
            "{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
            self.gid,
            self.player_index,
            self.transition_gid,
            route,
            self.curse_damage_count,
            remove_maze,
            self.add_time,
            self.animation_id,
            self.cooldown,
            play_music
        ))
    }
}

type TraceOperations = BTreeMap<OperationKey, Vec<TraceRecord>>;

pub fn analyze_goodtrip_trace(
    sync_logs: [&Path; 2],
    game_logs: [&Path; 2],
    options: GoodTripTraceAnalyzeOptions,
) -> Result<GoodTripTraceReport, GoodTripTraceAnalyzeError> {
    if options.session == 0 {
        return Err(GoodTripTraceAnalyzeError::Input(
            "--session 必须是非零十进制 u64。".into(),
        ));
    }
    let sync_paths = sync_logs
        .iter()
        .map(|path| path.to_path_buf())
        .collect::<Vec<_>>();
    analyze_group_with_options(
        &sync_paths,
        GroupAnalyzeOptions {
            session: Some(options.session),
            through_frame: Some(options.through_frame),
        },
    )?;

    let parsed_sync = sync_logs
        .iter()
        .map(|path| parse_sync_log(path, options))
        .collect::<Result<Vec<_>, _>>()?;
    for (index, parsed) in parsed_sync.iter().enumerate() {
        validate_original_dispatch_contract(parsed, sync_logs[index])?;
    }
    if parsed_sync[0]
        .teleport_operations
        .keys()
        .collect::<Vec<_>>()
        != parsed_sync[1]
            .teleport_operations
            .keys()
            .collect::<Vec<_>>()
    {
        return Err(GoodTripTraceAnalyzeError::Acceptance(
            "双方 GoodTrip teleport dispatch identity 不一致。".into(),
        ));
    }

    let parsed_trace = game_logs
        .iter()
        .enumerate()
        .map(|(index, path)| {
            parse_game_trace(
                path,
                options.through_frame,
                parsed_sync[index].local_slot,
                &parsed_sync[index].teleport_operations,
            )
        })
        .collect::<Result<Vec<_>, _>>()?;

    let mut operations = Vec::new();
    let mut findings = Vec::new();
    for key in parsed_sync[0].teleport_operations.keys().copied() {
        let left = parsed_trace[0]
            .get(&key)
            .map(Vec::as_slice)
            .unwrap_or_default();
        let right = parsed_trace[1]
            .get(&key)
            .map(Vec::as_slice)
            .unwrap_or_default();
        operations.push(GoodTripTraceOperationReport {
            operation_frame: key.frame,
            sender_slot: key.sender_slot,
            gid: key.gid,
            flags: key.flags,
            endpoint_phase_counts: vec![left.len(), right.len()],
        });
        compare_operation(key, left, right, &mut findings)?;
    }

    Ok(GoodTripTraceReport {
        schema_version: GOODTRIP_TRACE_REPORT_SCHEMA_VERSION,
        session: options.session,
        through_frame: options.through_frame,
        endpoints: (0..2)
            .map(|index| GoodTripTraceEndpoint {
                label: format!("Endpoint {}", index),
                sync_log: basename(sync_logs[index]),
                game_log: basename(game_logs[index]),
                local_slot: parsed_sync[index].local_slot,
            })
            .collect(),
        operations,
        findings,
    })
}

fn parse_sync_log(
    path: &Path,
    options: GoodTripTraceAnalyzeOptions,
) -> Result<ParsedSyncLog, GoodTripTraceAnalyzeError> {
    let file = File::open(path).map_err(|error| {
        GoodTripTraceAnalyzeError::Input(format!("无法打开 {}：{error}", path.display()))
    })?;
    let mut local_slots = BTreeSet::new();
    let mut teleport_operations = BTreeMap::new();
    let mut dispatches_by_frame = BTreeMap::<u32, Vec<DispatchEvent>>::new();
    let mut originals_by_frame = BTreeMap::<u32, Vec<OriginalDispatchEvent>>::new();
    for (index, line) in BufReader::new(file).lines().enumerate() {
        let line_number = index + 1;
        let line = line.map_err(|error| {
            GoodTripTraceAnalyzeError::Input(format!(
                "读取 {}:{line_number} 失败：{error}",
                path.display()
            ))
        })?;
        if line.trim().is_empty() {
            continue;
        }
        let root: Value = serde_json::from_str(&line).map_err(|error| {
            GoodTripTraceAnalyzeError::Input(format!(
                "{}:{line_number} JSON 无效：{error}",
                path.display()
            ))
        })?;
        let session = json_u64(&root, "sessionToken", path, line_number)?;
        let event_type = json_u32(&root, "eventType", path, line_number)?;
        if event_type == 47 && session == options.session {
            local_slots.insert(json_u32(&root, "senderSlot", path, line_number)?);
        }
        if session != options.session {
            continue;
        }
        let operation_frame = json_u32(&root, "operationFrame", path, line_number)?;
        if operation_frame > options.through_frame {
            continue;
        }
        let sequence = json_i64(&root, "sequence", path, line_number)?;
        if event_type == 45 {
            let dispatch = DispatchEvent { sequence };
            dispatches_by_frame
                .entry(operation_frame)
                .or_default()
                .push(dispatch);
            let port = json_u32(&root, "port", path, line_number)?;
            let opcode = json_u32(&root, "opcode", path, line_number)?;
            let payload_kind = json_u32(&root, "payloadKind", path, line_number)?;
            if port == u32::from(GOODTRIP_PORT)
                && opcode == u32::from(GOODTRIP_TELEPORT_OPCODE)
                && payload_kind == 1
            {
                let payload = root.get("payload").and_then(Value::as_i64).ok_or_else(|| {
                    GoodTripTraceAnalyzeError::Input(format!(
                        "{}:{line_number} GoodTrip payload 不是 Int32。",
                        path.display()
                    ))
                })?;
                let payload: i32 = payload.try_into().map_err(|_| {
                    GoodTripTraceAnalyzeError::Input(format!(
                        "{}:{line_number} GoodTrip payload 越界。",
                        path.display()
                    ))
                })?;
                if payload < 0 {
                    return Err(GoodTripTraceAnalyzeError::Input(format!(
                        "{}:{line_number} GoodTrip payload 为负数。",
                        path.display()
                    )));
                }
                let raw = payload as u32;
                let key = OperationKey {
                    frame: operation_frame,
                    sender_slot: json_u32(&root, "senderSlot", path, line_number)?,
                    gid: (raw & 0xff) as i32,
                    flags: raw >> 8,
                };
                if key.gid > 168 || key.flags & !0x7 != 0 {
                    return Err(GoodTripTraceAnalyzeError::Input(format!(
                        "{}:{line_number} GoodTrip payload gid/flags 无效。",
                        path.display()
                    )));
                }
                if teleport_operations.insert(key, dispatch).is_some() {
                    return Err(GoodTripTraceAnalyzeError::Acceptance(format!(
                        "{} 的 F{}/S{} teleport dispatch 重复。",
                        path.display(),
                        key.frame,
                        key.sender_slot
                    )));
                }
            }
        } else if event_type == 53 {
            let online_frame = json_u32(&root, "onlineFrame", path, line_number)?;
            let sender_slot = json_u32(&root, "senderSlot", path, line_number)?;
            let port = json_u32(&root, "port", path, line_number)?;
            let opcode = json_u32(&root, "opcode", path, line_number)?;
            let payload_kind = json_u32(&root, "payloadKind", path, line_number)?;
            if online_frame != operation_frame
                || sender_slot != u32::MAX
                || port != 0
                || opcode != 0
                || payload_kind != 0
            {
                return Err(GoodTripTraceAnalyzeError::Acceptance(format!(
                    "{}:{line_number} 的 event 53 identity/frame 契约无效。",
                    path.display()
                )));
            }
            let count = json_u32(&root, "recordCount", path, line_number)?
                .try_into()
                .map_err(|_| {
                    GoodTripTraceAnalyzeError::Input(format!(
                        "{}:{line_number} recordCount 越界。",
                        path.display()
                    ))
                })?;
            originals_by_frame
                .entry(operation_frame)
                .or_default()
                .push(OriginalDispatchEvent {
                    sequence,
                    count,
                    line: line_number,
                });
        }
    }
    if local_slots.len() != 1 {
        return Err(GoodTripTraceAnalyzeError::Acceptance(format!(
            "{} 在 session {} 没有唯一 local slot。",
            path.display(),
            options.session
        )));
    }
    Ok(ParsedSyncLog {
        local_slot: *local_slots.first().expect("checked singleton"),
        teleport_operations,
        dispatches_by_frame,
        originals_by_frame,
    })
}

fn validate_original_dispatch_contract(
    log: &ParsedSyncLog,
    path: &Path,
) -> Result<(), GoodTripTraceAnalyzeError> {
    for (frame, dispatches) in &log.dispatches_by_frame {
        let originals = log
            .originals_by_frame
            .get(frame)
            .map(Vec::as_slice)
            .unwrap_or_default();
        if originals.len() != 1 {
            return Err(GoodTripTraceAnalyzeError::Acceptance(format!(
                "{} 的 frame {frame} 需要恰好一个 event 53，实际为 {}。",
                path.display(),
                originals.len()
            )));
        }
        let original = originals[0];
        let last_dispatch = dispatches
            .iter()
            .map(|event| event.sequence)
            .max()
            .expect("non-empty dispatch group");
        if original.sequence <= last_dispatch || usize::from(original.count) != dispatches.len() {
            return Err(GoodTripTraceAnalyzeError::Acceptance(format!(
                "{}:{} 的 event 53 顺序或成功 handler 数无效。",
                path.display(),
                original.line
            )));
        }
    }
    if let Some((frame, originals)) = log
        .originals_by_frame
        .iter()
        .find(|(frame, _)| !log.dispatches_by_frame.contains_key(frame))
    {
        return Err(GoodTripTraceAnalyzeError::Acceptance(format!(
            "{} 的 frame {frame} 有 event 53 但没有成功 handler dispatch（首行 {}）。",
            path.display(),
            originals[0].line
        )));
    }
    Ok(())
}

fn parse_game_trace(
    path: &Path,
    through_frame: u32,
    local_slot: u32,
    native_operations: &BTreeMap<OperationKey, DispatchEvent>,
) -> Result<TraceOperations, GoodTripTraceAnalyzeError> {
    let file = File::open(path).map_err(|error| {
        GoodTripTraceAnalyzeError::Input(format!("无法打开 {}：{error}", path.display()))
    })?;
    let mut operations = TraceOperations::new();
    for (index, line) in BufReader::new(file).lines().enumerate() {
        let line_number = index + 1;
        let line = line.map_err(|error| {
            GoodTripTraceAnalyzeError::Input(format!(
                "读取 {}:{line_number} 失败：{error}",
                path.display()
            ))
        })?;
        let Some(offset) = line.find(TRACE_PREFIX) else {
            continue;
        };
        let record = parse_trace_line(&line[offset..], path, line_number)?;
        if record.operation_frame > through_frame {
            continue;
        }
        if record.local_slot != local_slot as i32 {
            return Err(GoodTripTraceAnalyzeError::Acceptance(format!(
                "{}:{line_number} trace localSlot={}，roster local slot={}。",
                path.display(),
                record.local_slot,
                local_slot
            )));
        }
        let key = record.key()?;
        if !native_operations.contains_key(&key) {
            return Err(GoodTripTraceAnalyzeError::Acceptance(format!(
                "{}:{line_number} trace 没有对应的 Native teleport dispatch。",
                path.display()
            )));
        }
        operations.entry(key).or_default().push(record);
    }
    for records in operations.values_mut() {
        records.sort_by_key(|record| record.line);
        let mut phases = BTreeSet::new();
        if let Some(duplicate) = records
            .iter()
            .find(|record| !phases.insert(record.phase.as_str()))
        {
            return Err(GoodTripTraceAnalyzeError::Input(format!(
                "{}:{} phase={} 重复。",
                path.display(),
                duplicate.line,
                duplicate.phase
            )));
        }
    }
    Ok(operations)
}

fn parse_trace_line(
    line: &str,
    path: &Path,
    line_number: usize,
) -> Result<TraceRecord, GoodTripTraceAnalyzeError> {
    let body = line.strip_prefix(TRACE_PREFIX).ok_or_else(|| {
        GoodTripTraceAnalyzeError::Input(format!(
            "{}:{line_number} Trace V2 prefix 无效。",
            path.display()
        ))
    })?;
    let tokens = body.split_ascii_whitespace().collect::<Vec<_>>();
    if tokens.len() != TRACE_FIELDS.len() {
        return Err(GoodTripTraceAnalyzeError::Input(format!(
            "{}:{line_number} Trace V2 字段数应为 {}，实际为 {}。",
            path.display(),
            TRACE_FIELDS.len(),
            tokens.len()
        )));
    }
    let mut values = Vec::with_capacity(tokens.len());
    for (token, expected) in tokens.iter().zip(TRACE_FIELDS) {
        let (name, value) = token.split_once('=').ok_or_else(|| {
            GoodTripTraceAnalyzeError::Input(format!(
                "{}:{line_number} Trace V2 token 缺少等号。",
                path.display()
            ))
        })?;
        if name != expected {
            return Err(GoodTripTraceAnalyzeError::Input(format!(
                "{}:{line_number} Trace V2 字段顺序错误：期望 {expected}，实际 {name}。",
                path.display()
            )));
        }
        values.push(value);
    }
    let phase = values[0].to_owned();
    if !matches!(
        phase.as_str(),
        "dispatch_begin"
            | "validate_result"
            | "plan_ready"
            | "transition_called"
            | "post_update"
            | "new_room"
    ) {
        return Err(trace_input(path, line_number, "phase 无效"));
    }
    let reason = values[11].to_owned();
    if reason.is_empty()
        || !reason
            .bytes()
            .all(|byte| byte.is_ascii_uppercase() || byte.is_ascii_digit() || byte == b'_')
    {
        return Err(trace_input(path, line_number, "reason 不是大写 token"));
    }
    let plan_hash = values[12].to_owned();
    if plan_hash.len() != 16
        || !plan_hash
            .bytes()
            .all(|byte| byte.is_ascii_digit() || (b'A'..=b'F').contains(&byte))
    {
        return Err(trace_input(
            path,
            line_number,
            "planHash 不是 16 位大写十六进制",
        ));
    }
    let route = if values[14] == "-" {
        Vec::new()
    } else {
        values[14]
            .split(',')
            .map(|value| parse_i32(value, path, line_number, "route"))
            .collect::<Result<Vec<_>, _>>()?
    };
    Ok(TraceRecord {
        phase,
        operation_frame: parse_u32(values[1], path, line_number, "operationFrame")?,
        game_frame: parse_i32(values[2], path, line_number, "gameFrame")?,
        sender_slot: parse_i32(values[3], path, line_number, "senderSlot")?,
        local_slot: parse_i32(values[4], path, line_number, "localSlot")?,
        gid: parse_i32(values[5], path, line_number, "gid")?,
        flags: parse_u32(values[6], path, line_number, "flags")?,
        player_index: parse_i32(values[7], path, line_number, "playerIndex")?,
        current_room: parse_i32(values[8], path, line_number, "currentRoom")?,
        target_room: parse_i32(values[9], path, line_number, "targetRoom")?,
        ok: parse_tri(values[10], path, line_number, "ok")?,
        reason,
        plan_hash,
        transition_gid: parse_i32(values[13], path, line_number, "transitionGid")?,
        route,
        curse_damage_count: parse_i32(values[15], path, line_number, "curseDamageCount")?,
        remove_maze: parse_tri(values[16], path, line_number, "removeMaze")?,
        add_time: parse_i32(values[17], path, line_number, "addTime")?,
        animation_id: parse_i32(values[18], path, line_number, "animationId")?,
        cooldown: parse_i32(values[19], path, line_number, "cooldown")?,
        play_music: parse_tri(values[20], path, line_number, "playMusic")?,
        line: line_number,
    })
}

fn compare_operation(
    key: OperationKey,
    left: &[TraceRecord],
    right: &[TraceRecord],
    findings: &mut Vec<GoodTripTraceFinding>,
) -> Result<(), GoodTripTraceAnalyzeError> {
    let left_begin = find_phase(left, "dispatch_begin");
    let right_begin = find_phase(right, "dispatch_begin");
    if left_begin.is_none() || right_begin.is_none() {
        push_finding(
            findings,
            "GOODTRIP_HANDLER_WITHOUT_TRANSITION",
            key,
            format!(
                "Native dispatch 成功，但 dispatch_begin 缺失：A={} B={}。",
                left_begin.is_some(),
                right_begin.is_some()
            ),
        );
        return Ok(());
    }
    let left_begin = left_begin.expect("checked");
    let right_begin = right_begin.expect("checked");
    if left_begin.player_index != right_begin.player_index {
        push_finding(
            findings,
            "GOODTRIP_EXECUTION_OUTCOME_MISMATCH",
            key,
            format!(
                "sender→player 映射不同：A={} B={}。",
                left_begin.player_index, right_begin.player_index
            ),
        );
        return Ok(());
    }
    let left_validation = find_phase(left, "validate_result");
    let right_validation = find_phase(right, "validate_result");
    if outcomes_differ(left_validation, right_validation) {
        push_outcome_finding(
            findings,
            key,
            "validation",
            left_validation,
            right_validation,
        );
        return Ok(());
    }
    let (Some(left_validation), Some(right_validation)) = (left_validation, right_validation)
    else {
        push_outcome_finding(
            findings,
            key,
            "validation",
            left_validation,
            right_validation,
        );
        return Ok(());
    };
    if left_validation.ok != TriState::True || right_validation.ok != TriState::True {
        return Ok(());
    }

    let left_plan = find_phase(left, "plan_ready");
    let right_plan = find_phase(right, "plan_ready");
    if outcomes_differ(left_plan, right_plan) {
        push_outcome_finding(findings, key, "prepare", left_plan, right_plan);
        return Ok(());
    }
    let (Some(left_plan), Some(right_plan)) = (left_plan, right_plan) else {
        push_outcome_finding(findings, key, "prepare", left_plan, right_plan);
        return Ok(());
    };
    if left_plan.ok != TriState::True || right_plan.ok != TriState::True {
        return Ok(());
    }
    validate_plan_hash(left_plan)?;
    validate_plan_hash(right_plan)?;
    if left_plan.plan_hash != right_plan.plan_hash {
        push_finding(
            findings,
            "GOODTRIP_PLAN_MISMATCH",
            key,
            format!(
                "planHash A={} B={}；首个不同字段：{}。",
                left_plan.plan_hash,
                right_plan.plan_hash,
                first_plan_difference(left_plan, right_plan).unwrap_or("hash")
            ),
        );
        return Ok(());
    }

    let left_transition = find_phase(left, "transition_called");
    let right_transition = find_phase(right, "transition_called");
    if left_transition.is_none() || right_transition.is_none() {
        push_finding(
            findings,
            "GOODTRIP_HANDLER_WITHOUT_TRANSITION",
            key,
            format!(
                "validation/plan 成功但 transition_called 缺失：A={} B={}。",
                left_transition.is_some(),
                right_transition.is_some()
            ),
        );
        return Ok(());
    }

    let phase_names = ["transition_called", "post_update", "new_room"];
    let mut phase_differences = Vec::new();
    for name in phase_names {
        match (find_phase(left, name), find_phase(right, name)) {
            (Some(left), Some(right)) if left.game_frame != right.game_frame => {
                phase_differences.push(format!(
                    "{name} gameFrame A={} B={}",
                    left.game_frame, right.game_frame
                ));
            }
            (Some(_), None) => phase_differences.push(format!("{name} 仅 A 存在")),
            (None, Some(_)) => phase_differences.push(format!("{name} 仅 B 存在")),
            (None, None) => phase_differences.push(format!("{name} 双方均缺失")),
            _ => {}
        }
    }
    let left_order = phase_order(left);
    let right_order = phase_order(right);
    if left_order != right_order {
        phase_differences.push(format!("phase 顺序 A={left_order:?} B={right_order:?}"));
    }
    if !phase_differences.is_empty() {
        push_finding(
            findings,
            "GOODTRIP_TRANSITION_PHASE_MISMATCH",
            key,
            phase_differences.join("；"),
        );
    }
    Ok(())
}

fn find_phase<'a>(records: &'a [TraceRecord], name: &str) -> Option<&'a TraceRecord> {
    records.iter().find(|record| record.phase == name)
}

fn outcomes_differ(left: Option<&TraceRecord>, right: Option<&TraceRecord>) -> bool {
    match (left, right) {
        (Some(left), Some(right)) => left.ok != right.ok || left.reason != right.reason,
        (None, None) => false,
        _ => true,
    }
}

fn push_outcome_finding(
    findings: &mut Vec<GoodTripTraceFinding>,
    key: OperationKey,
    stage: &str,
    left: Option<&TraceRecord>,
    right: Option<&TraceRecord>,
) {
    let describe = |record: Option<&TraceRecord>| match record {
        Some(record) => format!("{:?}/{}", record.ok, record.reason),
        None => "MISSING".into(),
    };
    push_finding(
        findings,
        "GOODTRIP_EXECUTION_OUTCOME_MISMATCH",
        key,
        format!(
            "{stage} outcome 不同：A={} B={}。",
            describe(left),
            describe(right)
        ),
    );
}

fn validate_plan_hash(record: &TraceRecord) -> Result<(), GoodTripTraceAnalyzeError> {
    let canonical = record.canonical_plan()?;
    let expected = format!("{:016X}", fnv1a64(canonical.as_bytes()));
    if record.plan_hash != expected {
        return Err(GoodTripTraceAnalyzeError::Input(format!(
            "trace line {} planHash={}，按公开字段复算应为 {}。",
            record.line, record.plan_hash, expected
        )));
    }
    Ok(())
}

fn first_plan_difference<'a>(left: &'a TraceRecord, right: &'a TraceRecord) -> Option<&'a str> {
    if left.gid != right.gid {
        Some("gid")
    } else if left.player_index != right.player_index {
        Some("playerIndex")
    } else if left.transition_gid != right.transition_gid {
        Some("transitionGid")
    } else if left.route != right.route {
        Some("route")
    } else if left.curse_damage_count != right.curse_damage_count {
        Some("curseDamageCount")
    } else if left.remove_maze != right.remove_maze {
        Some("removeMaze")
    } else if left.add_time != right.add_time {
        Some("addTime")
    } else if left.animation_id != right.animation_id {
        Some("animationId")
    } else if left.cooldown != right.cooldown {
        Some("cooldown")
    } else if left.play_music != right.play_music {
        Some("playMusic")
    } else {
        None
    }
}

fn phase_order(records: &[TraceRecord]) -> Vec<&str> {
    records
        .iter()
        .filter(|record| {
            matches!(
                record.phase.as_str(),
                "transition_called" | "post_update" | "new_room"
            )
        })
        .map(|record| record.phase.as_str())
        .collect()
}

fn push_finding(
    findings: &mut Vec<GoodTripTraceFinding>,
    code: &str,
    key: OperationKey,
    detail: String,
) {
    findings.push(GoodTripTraceFinding {
        code: code.into(),
        operation_frame: key.frame,
        sender_slot: key.sender_slot,
        gid: key.gid,
        detail,
    });
}

fn fnv1a64(bytes: &[u8]) -> u64 {
    let mut hash = 0xcbf2_9ce4_8422_2325_u64;
    for byte in bytes {
        hash ^= u64::from(*byte);
        hash = hash.wrapping_mul(0x0000_0100_0000_01b3);
    }
    hash
}

fn parse_tri(
    value: &str,
    path: &Path,
    line: usize,
    field: &str,
) -> Result<TriState, GoodTripTraceAnalyzeError> {
    match value {
        "na" => Ok(TriState::NotAvailable),
        "0" => Ok(TriState::False),
        "1" => Ok(TriState::True),
        _ => Err(trace_input(path, line, &format!("{field} 只接受 0/1/na"))),
    }
}

fn parse_u32(
    value: &str,
    path: &Path,
    line: usize,
    field: &str,
) -> Result<u32, GoodTripTraceAnalyzeError> {
    value
        .parse::<u32>()
        .map_err(|_| trace_input(path, line, &format!("{field} 不是 u32")))
}

fn parse_i32(
    value: &str,
    path: &Path,
    line: usize,
    field: &str,
) -> Result<i32, GoodTripTraceAnalyzeError> {
    value
        .parse::<i32>()
        .map_err(|_| trace_input(path, line, &format!("{field} 不是 i32")))
}

fn trace_input(path: &Path, line: usize, detail: &str) -> GoodTripTraceAnalyzeError {
    GoodTripTraceAnalyzeError::Input(format!("{}:{line} Trace V2 {detail}。", path.display()))
}

fn json_u64(
    root: &Value,
    field: &str,
    path: &Path,
    line: usize,
) -> Result<u64, GoodTripTraceAnalyzeError> {
    root.get(field).and_then(Value::as_u64).ok_or_else(|| {
        GoodTripTraceAnalyzeError::Input(format!(
            "{}:{line} 字段 {field} 不是 u64。",
            path.display()
        ))
    })
}

fn json_u32(
    root: &Value,
    field: &str,
    path: &Path,
    line: usize,
) -> Result<u32, GoodTripTraceAnalyzeError> {
    json_u64(root, field, path, line)?.try_into().map_err(|_| {
        GoodTripTraceAnalyzeError::Input(format!("{}:{line} 字段 {field} 越界。", path.display()))
    })
}

fn json_i64(
    root: &Value,
    field: &str,
    path: &Path,
    line: usize,
) -> Result<i64, GoodTripTraceAnalyzeError> {
    root.get(field).and_then(Value::as_i64).ok_or_else(|| {
        GoodTripTraceAnalyzeError::Input(format!(
            "{}:{line} 字段 {field} 不是 i64。",
            path.display()
        ))
    })
}

fn basename(path: &Path) -> String {
    path.file_name()
        .map(|value| value.to_string_lossy().into_owned())
        .unwrap_or_else(|| "unknown".into())
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    use std::io::Write;

    fn sync_event(
        sequence: i64,
        event_type: u32,
        local_slot: u32,
        sender_slot: u32,
        frame: u32,
        payload: Option<i32>,
        count: u16,
    ) -> Value {
        let operation = payload.is_some();
        json!({
            "sequence": sequence, "qpc": sequence * 10, "eventType": event_type,
            "state": 6, "error": 0, "onlineFrame": frame,
            "messageSequence": 0, "sessionToken": 9, "peerToken": 0,
            "frameFirst": if event_type == 47 { 12345 } else { 0 },
            "packetBytes": if event_type == 47 { 3 } else { 0 },
            "crc32": 0, "messageKind": 0,
            "recordCount": if event_type == 47 { 2 } else { count },
            "operationFrame": frame,
            "senderSlot": if event_type == 47 { local_slot } else { sender_slot },
            "recipientSlot": u32::MAX,
            "port": if operation { GOODTRIP_PORT } else { 0 },
            "opcode": if operation { GOODTRIP_TELEPORT_OPCODE } else { 0 },
            "payloadKind": if operation { 1 } else { 0 },
            "payloadBits": if let Some(value) = payload { format!("{:016X}", value as u32) } else { "0000000000000000".into() },
            "payload": payload,
            "message": if event_type == 53 { "original dispatch completed after custom operations" } else { "fixture" }
        })
    }

    fn write_sync(path: &Path, local_slot: u32) {
        let mut events = vec![sync_event(1, 47, local_slot, 0, 0, None, 0)];
        if local_slot == 0 {
            events.push(sync_event(2, 41, local_slot, 0, 100, Some(84), 1));
            events.push(sync_event(3, 43, local_slot, 0, 100, Some(84), 1));
        } else {
            events.push(sync_event(2, 44, local_slot, 0, 100, Some(84), 1));
        }
        let sequence = events.len() as i64 + 1;
        events.push(sync_event(sequence, 45, local_slot, 0, 100, Some(84), 1));
        events.push(sync_event(
            sequence + 1,
            53,
            local_slot,
            u32::MAX,
            100,
            None,
            1,
        ));
        let mut file = File::create(path).unwrap();
        for event in events {
            writeln!(file, "{event}").unwrap();
        }
    }

    fn plan_hash(player: i32, cooldown: i32) -> String {
        let canonical = format!("84|{player}|84||0|0|0|1|{cooldown}|0");
        format!("{:016X}", fnv1a64(canonical.as_bytes()))
    }

    fn trace_line(phase: &str, local_slot: i32, game_frame: i32, cooldown: i32) -> String {
        let plan = matches!(
            phase,
            "plan_ready" | "transition_called" | "post_update" | "new_room"
        );
        format!(
            "[INFO] - GT_SYNC_TRACE_V2 phase={phase} operationFrame=100 gameFrame={game_frame} senderSlot=0 localSlot={local_slot} gid=84 flags=0 playerIndex=0 currentRoom=83 targetRoom=84 ok={} reason={} planHash={} transitionGid={} route=- curseDamageCount={} removeMaze={} addTime={} animationId={} cooldown={} playMusic={}",
            if phase == "dispatch_begin" { "na" } else { "1" },
            if phase == "dispatch_begin" {
                "NA"
            } else {
                "OK"
            },
            if plan {
                plan_hash(0, cooldown)
            } else {
                "0000000000000000".into()
            },
            if plan { 84 } else { -1 },
            if plan { 0 } else { -1 },
            if plan { "0" } else { "na" },
            if plan { 0 } else { -1 },
            if plan { 1 } else { -1 },
            if plan { cooldown } else { -1 },
            if plan { "0" } else { "na" },
        )
    }

    fn write_game(path: &Path, local_slot: i32, cooldown: i32, new_room_frame: i32) {
        let phases = [
            ("dispatch_begin", 100),
            ("validate_result", 100),
            ("plan_ready", 100),
            ("transition_called", 100),
            ("post_update", 100),
            ("new_room", new_room_frame),
        ];
        let mut file = File::create(path).unwrap();
        for (phase, frame) in phases {
            writeln!(file, "{}", trace_line(phase, local_slot, frame, cooldown)).unwrap();
        }
    }

    #[test]
    fn fnv_and_matching_trace_contract_pass() {
        assert_eq!(fnv1a64(b""), 0xcbf2_9ce4_8422_2325);
        assert_eq!(fnv1a64(b"hello"), 0xa430_d846_80aa_bd0b);
        let temp = tempfile::tempdir().unwrap();
        let sync_a = temp.path().join("sync-a.jsonl");
        let sync_b = temp.path().join("sync-b.jsonl");
        let game_a = temp.path().join("game-a.log");
        let game_b = temp.path().join("game-b.log");
        write_sync(&sync_a, 0);
        write_sync(&sync_b, 1);
        write_game(&game_a, 0, 10, 101);
        write_game(&game_b, 1, 10, 101);
        let report = analyze_goodtrip_trace(
            [&sync_a, &sync_b],
            [&game_a, &game_b],
            GoodTripTraceAnalyzeOptions {
                session: 9,
                through_frame: 100,
            },
        )
        .unwrap();
        assert!(report.is_pass());
        assert_eq!(report.operations.len(), 1);
    }

    #[test]
    fn trace_reports_plan_phase_and_missing_transition_findings() {
        let temp = tempfile::tempdir().unwrap();
        let sync_a = temp.path().join("sync-a.jsonl");
        let sync_b = temp.path().join("sync-b.jsonl");
        let game_a = temp.path().join("game-a.log");
        let game_b = temp.path().join("game-b.log");
        write_sync(&sync_a, 0);
        write_sync(&sync_b, 1);
        write_game(&game_a, 0, 10, 101);
        write_game(&game_b, 1, 11, 102);
        let report = analyze_goodtrip_trace(
            [&sync_a, &sync_b],
            [&game_a, &game_b],
            GoodTripTraceAnalyzeOptions {
                session: 9,
                through_frame: 100,
            },
        )
        .unwrap();
        assert!(
            report
                .findings
                .iter()
                .any(|finding| finding.code == "GOODTRIP_PLAN_MISMATCH")
        );

        let game_b = temp.path().join("game-b-outcome.log");
        write_game(&game_b, 1, 10, 101);
        let text = std::fs::read_to_string(&game_b)
            .unwrap()
            .lines()
            .map(|line| {
                if line.contains("phase=validate_result") {
                    line.replace("ok=1 reason=OK", "ok=0 reason=NOT_ELIGIBLE")
                } else {
                    line.to_owned()
                }
            })
            .collect::<Vec<_>>()
            .join("\n");
        std::fs::write(&game_b, text).unwrap();
        let report = analyze_goodtrip_trace(
            [&sync_a, &sync_b],
            [&game_a, &game_b],
            GoodTripTraceAnalyzeOptions {
                session: 9,
                through_frame: 100,
            },
        )
        .unwrap();
        assert!(
            report
                .findings
                .iter()
                .any(|finding| finding.code == "GOODTRIP_EXECUTION_OUTCOME_MISMATCH")
        );

        let game_b = temp.path().join("game-b-missing.log");
        File::create(&game_b).unwrap();
        let report = analyze_goodtrip_trace(
            [&sync_a, &sync_b],
            [&game_a, &game_b],
            GoodTripTraceAnalyzeOptions {
                session: 9,
                through_frame: 100,
            },
        )
        .unwrap();
        assert!(
            report
                .findings
                .iter()
                .any(|finding| finding.code == "GOODTRIP_HANDLER_WITHOUT_TRANSITION")
        );

        write_game(&game_b, 1, 10, 102);
        let report = analyze_goodtrip_trace(
            [&sync_a, &sync_b],
            [&game_a, &game_b],
            GoodTripTraceAnalyzeOptions {
                session: 9,
                through_frame: 100,
            },
        )
        .unwrap();
        assert!(
            report
                .findings
                .iter()
                .any(|finding| finding.code == "GOODTRIP_TRANSITION_PHASE_MISMATCH")
        );
    }

    #[test]
    fn malformed_hash_and_event_53_are_rejected() {
        let temp = tempfile::tempdir().unwrap();
        let sync_a = temp.path().join("sync-a.jsonl");
        let sync_b = temp.path().join("sync-b.jsonl");
        let game_a = temp.path().join("game-a.log");
        let game_b = temp.path().join("game-b.log");
        write_sync(&sync_a, 0);
        write_sync(&sync_b, 1);
        write_game(&game_a, 0, 10, 101);
        write_game(&game_b, 1, 10, 101);
        let text = std::fs::read_to_string(&game_a).unwrap().replacen(
            &plan_hash(0, 10),
            "0000000000000001",
            1,
        );
        std::fs::write(&game_a, text).unwrap();
        assert!(matches!(
            analyze_goodtrip_trace(
                [&sync_a, &sync_b],
                [&game_a, &game_b],
                GoodTripTraceAnalyzeOptions {
                    session: 9,
                    through_frame: 100,
                },
            ),
            Err(GoodTripTraceAnalyzeError::Input(_))
        ));

        write_game(&game_a, 0, 10, 101);
        let mut events = std::fs::read_to_string(&sync_a)
            .unwrap()
            .lines()
            .map(|line| serde_json::from_str::<Value>(line).unwrap())
            .collect::<Vec<_>>();
        events
            .iter_mut()
            .find(|event| event["eventType"] == 53)
            .unwrap()["recordCount"] = json!(0);
        std::fs::write(
            &sync_a,
            events
                .into_iter()
                .map(|event| event.to_string())
                .collect::<Vec<_>>()
                .join("\n")
                + "\n",
        )
        .unwrap();
        assert!(matches!(
            analyze_goodtrip_trace(
                [&sync_a, &sync_b],
                [&game_a, &game_b],
                GoodTripTraceAnalyzeOptions {
                    session: 9,
                    through_frame: 100,
                },
            ),
            Err(GoodTripTraceAnalyzeError::Acceptance(_))
        ));
    }
}
