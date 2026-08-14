use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::fs::File;
use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};

use serde_json::{Value, json};
use thiserror::Error;

use crate::{NativeErrorCode, PayloadKind, RuntimeState, TypedPayload};

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct AnalyzeOutcome {
    pub peer_count: usize,
    pub paired_packets: usize,
    pub dispatched_operations: usize,
    pub session_token: Option<u64>,
    pub through_frame: Option<u32>,
}

impl std::fmt::Display for AnalyzeOutcome {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        if let (Some(session), Some(frame)) = (self.session_token, self.through_frame) {
            write!(
                formatter,
                "PASS [session={session}, through-frame={frame}]: {} 个 peer；{} 个有向发送包完成配对；{} 条非空操作完成全组 exactly-once dispatch。",
                self.peer_count, self.paired_packets, self.dispatched_operations
            )
        } else {
            write!(
                formatter,
                "PASS: {} 个 peer；{} 个有向发送包完成配对；{} 条非空操作完成全组 exactly-once dispatch。",
                self.peer_count, self.paired_packets, self.dispatched_operations
            )
        }
    }
}

#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct GroupAnalyzeOptions {
    pub session: Option<u64>,
    pub through_frame: Option<u32>,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
struct AnalyzeScope {
    session: u64,
    through_frame: u32,
}

impl GroupAnalyzeOptions {
    fn scope(self) -> Result<Option<AnalyzeScope>, AnalyzeError> {
        match (self.session, self.through_frame) {
            (None, None) => Ok(None),
            (Some(session), Some(through_frame)) if session != 0 => Ok(Some(AnalyzeScope {
                session,
                through_frame,
            })),
            (Some(0), Some(_)) => Err(AnalyzeError::Input(
                "--session 必须是非零十进制 u64。".into(),
            )),
            _ => Err(AnalyzeError::Input(
                "--session 与 --through-frame 必须同时指定。".into(),
            )),
        }
    }
}

#[derive(Debug, Error)]
pub enum AnalyzeError {
    #[error("{0}")]
    Acceptance(String),
    #[error("{0}")]
    Input(String),
}

impl AnalyzeError {
    #[must_use]
    pub fn exit_code(&self) -> i32 {
        match self {
            Self::Acceptance(_) => 1,
            Self::Input(_) => 2,
        }
    }
}

#[derive(Clone)]
struct RosterEvent {
    session: u64,
    roster_hash: u64,
    peer_count: u32,
    local_slot: u32,
    frozen_mask: u32,
}

#[derive(Clone, Debug, Eq, Hash, PartialEq)]
struct PacketKey {
    session: u64,
    sender_slot: u32,
    recipient_slot: u32,
    message_sequence: u64,
    kind: u32,
    crc32: u32,
    frame_first: u64,
    record_count: u16,
}

#[derive(Clone)]
struct PacketEvent {
    key: PacketKey,
    sent: bool,
    file_index: usize,
    line: usize,
}

#[derive(Clone, Copy, Debug, Eq, Hash, Ord, PartialEq, PartialOrd)]
struct OperationKey {
    session: u64,
    frame: u32,
    sender_slot: u32,
    port: u16,
    opcode: u16,
    payload: TypedPayload,
}

#[derive(Clone)]
struct OperationEvent {
    key: OperationKey,
    event_type: u32,
    sequence: i64,
    file_index: usize,
    line: usize,
}

#[derive(Clone)]
struct ProbeRejection {
    session: u64,
    file_index: usize,
    line: usize,
}

#[derive(Clone)]
struct FailureEvent {
    session: u64,
    event_type: u32,
    state: u32,
    error: NativeErrorCode,
    online_frame: u32,
    operation_frame: u32,
    line: usize,
}

#[derive(Clone, Copy)]
struct LuaLifecycleEvent {
    event_type: u32,
    sequence: i64,
    generation: u64,
    root: u64,
    kind: u16,
    count: u16,
    line: usize,
}

struct ParsedLog {
    path: PathBuf,
    rosters: Vec<RosterEvent>,
    packets: Vec<PacketEvent>,
    operations: Vec<OperationEvent>,
    probe_rejections: Vec<ProbeRejection>,
    failures: Vec<FailureEvent>,
    lua_lifecycle: Vec<LuaLifecycleEvent>,
}

pub fn analyze_pair(first: &Path, second: &Path) -> Result<AnalyzeOutcome, AnalyzeError> {
    analyze_group(&[first.to_path_buf(), second.to_path_buf()])
}

pub fn analyze_group(paths: &[PathBuf]) -> Result<AnalyzeOutcome, AnalyzeError> {
    analyze_group_with_options(paths, GroupAnalyzeOptions::default())
}

pub fn analyze_group_with_options(
    paths: &[PathBuf],
    options: GroupAnalyzeOptions,
) -> Result<AnalyzeOutcome, AnalyzeError> {
    if !(2..=4).contains(&paths.len()) {
        return Err(AnalyzeError::Input(
            "--analyze-group 需要 2–4 个日志文件。".into(),
        ));
    }
    let full_paths = paths
        .iter()
        .map(|path| {
            path.canonicalize().map_err(|error| {
                AnalyzeError::Input(format!("无法打开 {}：{error}", path.display()))
            })
        })
        .collect::<Result<Vec<_>, _>>()?;
    let distinct = full_paths
        .iter()
        .map(|path| path.to_string_lossy().to_lowercase())
        .collect::<HashSet<_>>();
    if distinct.len() != full_paths.len() {
        return Err(AnalyzeError::Input("日志路径必须互不相同。".into()));
    }

    let scope = options.scope()?;
    let logs = full_paths
        .iter()
        .enumerate()
        .map(|(index, path)| parse(path, index))
        .collect::<Result<Vec<_>, _>>()?;
    validate_group(&logs, scope)?;
    let paired_packets = logs
        .iter()
        .flat_map(|log| &log.packets)
        .filter(|event| scope.is_none_or(|scope| event.key.session == scope.session))
        .filter(|event| event.sent)
        .count();
    let dispatched_operations = logs
        .iter()
        .flat_map(|log| &log.operations)
        .filter(|event| {
            event.event_type == 43
                && scope.is_none_or(|scope| {
                    event.key.session == scope.session && event.key.frame <= scope.through_frame
                })
        })
        .map(|event| event.key)
        .collect::<BTreeSet<_>>()
        .len();
    Ok(AnalyzeOutcome {
        peer_count: logs.len(),
        paired_packets,
        dispatched_operations,
        session_token: scope.map(|scope| scope.session),
        through_frame: scope.map(|scope| scope.through_frame),
    })
}

fn acceptance(message: impl Into<String>) -> AnalyzeError {
    AnalyzeError::Acceptance(message.into())
}

fn validate_group(logs: &[ParsedLog], scope: Option<AnalyzeScope>) -> Result<(), AnalyzeError> {
    for log in logs {
        validate_lua_lifecycle(log)?;
    }
    if logs.iter().any(|log| {
        scope.map_or_else(
            || log.rosters.is_empty(),
            |scope| {
                !log.rosters
                    .iter()
                    .any(|roster| roster.session == scope.session)
            },
        )
    }) {
        return Err(acceptance("每份日志都必须包含 GroupRosterFrozen。"));
    }
    validate_failures(logs, scope)?;
    validate_probe_rejections(logs, scope.map(|scope| scope.session))?;
    let sessions = scope.map_or_else(
        || {
            logs.iter()
                .flat_map(|log| log.rosters.iter().map(|event| event.session))
                .collect::<BTreeSet<_>>()
        },
        |scope| BTreeSet::from([scope.session]),
    );
    for session in sessions {
        let rosters = logs
            .iter()
            .map(|log| {
                log.rosters
                    .iter()
                    .find(|event| event.session == session)
                    .cloned()
                    .ok_or_else(|| {
                        acceptance(format!(
                            "{} 缺少 session {session} 的 roster。",
                            log.path.display()
                        ))
                    })
            })
            .collect::<Result<Vec<_>, _>>()?;
        let peer_count = rosters[0].peer_count;
        let expected_mask = if (2..=4).contains(&peer_count) {
            (1_u32 << peer_count) - 1
        } else {
            0
        };
        if peer_count as usize != logs.len()
            || expected_mask == 0
            || rosters.iter().any(|event| {
                event.peer_count != peer_count
                    || event.roster_hash != rosters[0].roster_hash
                    || event.frozen_mask != expected_mask
            })
        {
            return Err(acceptance(format!(
                "session {session} 的 peer count/roster/mask 不一致。"
            )));
        }
        let slots = rosters
            .iter()
            .map(|event| event.local_slot)
            .collect::<BTreeSet<_>>();
        if slots != (0..peer_count).collect::<BTreeSet<_>>() {
            return Err(acceptance(format!(
                "session {session} 的 local slot 集合不完整或重复。"
            )));
        }
        validate_packets(logs, &rosters, session)?;
        validate_operations(
            logs,
            &rosters,
            session,
            scope.map(|scope| scope.through_frame),
        )?;
    }
    Ok(())
}

fn validate_lua_lifecycle(log: &ParsedLog) -> Result<(), AnalyzeError> {
    let modern = log.lua_lifecycle.iter().any(|event| {
        matches!(event.event_type, 23..=25)
            || (matches!(event.event_type, 19 | 20)
                && event.kind == 3
                && event.generation != 0
                && event.root != 0)
    });
    if !modern {
        return Ok(());
    }

    let mut pending_bind: Option<(u64, u64)> = None;
    let mut bound: Option<(u64, u64, bool)> = None;
    let mut last_generation = 0_u64;
    let mut bound_count = 0_usize;
    let mut created = HashSet::<u64>::new();
    let mut retired = HashSet::<u64>::new();
    let mut auxiliary_closing = HashSet::<u64>::new();

    let invalid = |event: &LuaLifecycleEvent, detail: &str| {
        acceptance(format!(
            "{}:{} 的 Lua lifecycle event #{} 无效：{detail}。",
            log.path.display(),
            event.line,
            event.sequence
        ))
    };

    for event in &log.lua_lifecycle {
        match event.event_type {
            19 => {
                if event.kind != 3
                    || event.count != 0
                    || event.generation == 0
                    || event.root == 0
                    || event.generation <= last_generation
                    || pending_bind.is_some()
                    || bound.is_some()
                {
                    return Err(invalid(event, "LuaBindBegin identity/order 不合法"));
                }
                pending_bind = Some((event.generation, event.root));
            }
            20 => {
                if event.kind != 3
                    || event.count != 0
                    || pending_bind != Some((event.generation, event.root))
                    || event.generation <= last_generation
                    || bound.is_some()
                {
                    return Err(invalid(event, "LuaBound 未与唯一 BindBegin 配对"));
                }
                if (bound_count > 0 || retired.contains(&event.root))
                    && !created.contains(&event.root)
                {
                    return Err(invalid(event, "后续 bound root 缺少 LuaStateCreated"));
                }
                pending_bind = None;
                bound = Some((event.generation, event.root, false));
                last_generation = event.generation;
                bound_count += 1;
                retired.remove(&event.root);
            }
            23 => {
                if event.generation != 0
                    || event.root == 0
                    || !matches!(event.kind, 1 | 2)
                    || event.count != 0
                    || !created.insert(event.root)
                    || bound.is_some_and(|(_, root, _)| root == event.root)
                    || auxiliary_closing.contains(&event.root)
                {
                    return Err(invalid(event, "LuaStateCreated identity/地址状态不合法"));
                }
            }
            24 => match event.kind {
                3 => {
                    if event.count != 0
                        || bound != Some((event.generation, event.root, false))
                        || pending_bind.is_some()
                    {
                        return Err(invalid(event, "bound Closing 与当前 generation 不匹配"));
                    }
                    bound = Some((event.generation, event.root, true));
                }
                4 => {
                    if event.generation != 0
                        || event.root == 0
                        || event.count != 0
                        || !auxiliary_closing.insert(event.root)
                        || bound.is_some_and(|(_, root, _)| root == event.root)
                    {
                        return Err(invalid(event, "auxiliary Closing identity/顺序不合法"));
                    }
                }
                _ => return Err(invalid(event, "Closing kind 必须为 3 或 4")),
            },
            25 => match event.kind {
                3 => {
                    if event.count > 64 || bound != Some((event.generation, event.root, true)) {
                        return Err(invalid(event, "bound Retired 未与 Closing 配对"));
                    }
                    bound = None;
                    created.remove(&event.root);
                    retired.insert(event.root);
                }
                4 => {
                    if event.generation != 0
                        || event.root == 0
                        || event.count != 0
                        || !auxiliary_closing.remove(&event.root)
                    {
                        return Err(invalid(event, "auxiliary Retired 未与 Closing 配对"));
                    }
                    created.remove(&event.root);
                    retired.insert(event.root);
                }
                _ => return Err(invalid(event, "Retired kind 必须为 3 或 4")),
            },
            _ => {}
        }
    }

    if pending_bind.is_some() {
        return Err(acceptance(format!(
            "{} 的 LuaBindBegin 在日志结束前没有 LuaBound。",
            log.path.display()
        )));
    }
    if bound.is_some_and(|(_, _, closing)| closing) || !auxiliary_closing.is_empty() {
        return Err(acceptance(format!(
            "{} 的 LuaStateClosing 在日志结束前没有 Retired。",
            log.path.display()
        )));
    }
    Ok(())
}

fn validate_failures(logs: &[ParsedLog], scope: Option<AnalyzeScope>) -> Result<(), AnalyzeError> {
    for log in logs {
        if let Some(failure) = log.failures.iter().find(|failure| {
            scope.is_none_or(|scope| {
                if failure.session != scope.session {
                    return false;
                }
                let frame = if failure.operation_frame != 0 && failure.operation_frame != u32::MAX {
                    failure.operation_frame
                } else {
                    failure.online_frame
                };
                frame <= scope.through_frame
            })
        }) {
            return Err(acceptance(format!(
                "{}:{} 包含范围内 failure/rejection event（type={}, state={}, error={}）。",
                log.path.display(),
                failure.line,
                failure.event_type,
                failure.state,
                failure.error.value()
            )));
        }
    }
    Ok(())
}

fn validate_probe_rejections(
    logs: &[ParsedLog],
    selected_session: Option<u64>,
) -> Result<(), AnalyzeError> {
    for log in logs {
        let roster_sessions = log
            .rosters
            .iter()
            .map(|event| event.session)
            .collect::<BTreeSet<_>>();
        let mut counts = BTreeMap::<u64, usize>::new();
        for rejection in log
            .probe_rejections
            .iter()
            .filter(|rejection| selected_session.is_none_or(|session| rejection.session == session))
        {
            if rejection.file_index >= logs.len() || !roster_sessions.contains(&rejection.session) {
                return Err(acceptance(format!(
                    "{}:{} 的 LuaSendArgument probe 不属于已冻结 session。",
                    log.path.display(),
                    rejection.line
                )));
            }
            *counts.entry(rejection.session).or_default() += 1;
        }
        if let Some((session, count)) = counts.into_iter().find(|(_, count)| *count != 3) {
            return Err(acceptance(format!(
                "{} 的 session {session} 必须包含零次或恰好三次非法浮点 probe，实际为 {count}。",
                log.path.display()
            )));
        }
    }
    Ok(())
}

fn validate_packets(
    logs: &[ParsedLog],
    rosters: &[RosterEvent],
    session: u64,
) -> Result<(), AnalyzeError> {
    let events = logs
        .iter()
        .flat_map(|log| &log.packets)
        .filter(|event| event.key.session == session)
        .collect::<Vec<_>>();
    for event in &events {
        let local_slot = rosters[event.file_index].local_slot;
        if event.key.sender_slot >= rosters.len() as u32
            || event.key.recipient_slot >= rosters.len() as u32
            || event.key.sender_slot == event.key.recipient_slot
            || (event.sent && local_slot != event.key.sender_slot)
            || (!event.sent && local_slot != event.key.recipient_slot)
        {
            return Err(acceptance(format!(
                "{}:{} 的 sender/recipient 归属错误。",
                logs[event.file_index].path.display(),
                event.line
            )));
        }
    }

    let mut links: BTreeMap<(u32, u32), Vec<&PacketEvent>> = BTreeMap::new();
    for event in events.iter().copied().filter(|event| event.sent) {
        links
            .entry((event.key.sender_slot, event.key.recipient_slot))
            .or_default()
            .push(event);
    }
    for ((sender, recipient), mut link) in links {
        link.sort_by_key(|event| event.key.message_sequence);
        for (index, event) in link.into_iter().enumerate() {
            let expected = index as u64 + 1;
            if event.key.message_sequence != expected {
                return Err(acceptance(format!(
                    "session {session} 链路 {sender}->{recipient} sequence 期望 {expected}，实际 {}。",
                    event.key.message_sequence
                )));
            }
        }
    }

    let mut pairs: HashMap<&PacketKey, (usize, usize)> = HashMap::new();
    for event in &events {
        let counts = pairs.entry(&event.key).or_default();
        if event.sent {
            counts.0 += 1;
        } else {
            counts.1 += 1;
        }
    }
    for (key, (sent, received)) in pairs {
        let terminal_goodbye = key.kind == 7 && sent == 1 && matches!(received, 0 | 1);
        if sent != 1 || (received != 1 && !terminal_goodbye) {
            return Err(acceptance(format!(
                "packet {}->{}/seq {} 配对失败：sent={sent}, received={received}。",
                key.sender_slot, key.recipient_slot, key.message_sequence
            )));
        }
    }
    Ok(())
}

fn validate_operations(
    logs: &[ParsedLog],
    rosters: &[RosterEvent],
    session: u64,
    through_frame: Option<u32>,
) -> Result<(), AnalyzeError> {
    let events = logs
        .iter()
        .flat_map(|log| &log.operations)
        .filter(|event| {
            event.key.session == session
                && through_frame.is_none_or(|frame| event.key.frame <= frame)
        })
        .collect::<Vec<_>>();
    let keys = events
        .iter()
        .map(|event| event.key)
        .collect::<BTreeSet<_>>();
    for key in keys {
        let sender_file = rosters
            .iter()
            .position(|roster| roster.local_slot == key.sender_slot)
            .ok_or_else(|| {
                acceptance(format!(
                    "operation F{}/S{} 引用了 roster 之外的 sender slot。",
                    key.frame, key.sender_slot
                ))
            })?;
        let of_type = |event_type| {
            events
                .iter()
                .copied()
                .filter(|event| event.key == key && event.event_type == event_type)
                .collect::<Vec<_>>()
        };
        let accepted = of_type(41);
        let sealed = of_type(43);
        let received = of_type(44);
        let dispatched = of_type(45);
        if accepted.len() != 1
            || sealed.len() != 1
            || accepted[0].file_index != sender_file
            || sealed[0].file_index != sender_file
        {
            return Err(acceptance(format!(
                "operation F{}/S{} 的 accepted/sealed 不是 sender 各一次。",
                key.frame, key.sender_slot
            )));
        }
        let receive_files = received
            .iter()
            .map(|event| event.file_index)
            .collect::<BTreeSet<_>>();
        let expected_receivers = (0..rosters.len())
            .filter(|index| *index != sender_file)
            .collect::<BTreeSet<_>>();
        if received.len() != expected_receivers.len() || receive_files != expected_receivers {
            return Err(acceptance(format!(
                "operation F{}/S{} 未在其余 peer 各 receive 一次。",
                key.frame, key.sender_slot
            )));
        }
        let dispatch_files = dispatched
            .iter()
            .map(|event| event.file_index)
            .collect::<BTreeSet<_>>();
        if dispatched.len() != rosters.len()
            || dispatch_files != (0..rosters.len()).collect::<BTreeSet<_>>()
        {
            return Err(acceptance(format!(
                "operation F{}/S{} 未在全部 peer 各 dispatch 一次。",
                key.frame, key.sender_slot
            )));
        }
    }

    let mut frame_groups: BTreeMap<(usize, u64, u32), Vec<&OperationEvent>> = BTreeMap::new();
    for event in events
        .iter()
        .copied()
        .filter(|event| event.event_type == 45)
    {
        frame_groups
            .entry((event.file_index, event.key.session, event.key.frame))
            .or_default()
            .push(event);
    }
    for ((file_index, _, _), mut group) in frame_groups {
        group.sort_by_key(|event| event.sequence);
        let mut previous = None;
        let mut seen = HashSet::new();
        for event in group {
            if previous.is_some_and(|value| event.key.sender_slot < value)
                || !seen.insert(event.key.sender_slot)
            {
                return Err(acceptance(format!(
                    "{}:{} 的 dispatch slot 顺序或唯一性错误。",
                    logs[file_index].path.display(),
                    event.line
                )));
            }
            previous = Some(event.key.sender_slot);
        }
    }
    Ok(())
}

fn parse(path: &Path, file_index: usize) -> Result<ParsedLog, AnalyzeError> {
    let file = File::open(path)
        .map_err(|error| AnalyzeError::Input(format!("无法打开 {}：{error}", path.display())))?;
    let mut rosters = Vec::new();
    let mut packets = Vec::new();
    let mut operations = Vec::new();
    let mut probe_rejections = Vec::new();
    let mut failures = Vec::new();
    let mut lua_lifecycle = Vec::new();
    let mut previous_sequence = 0_i64;
    for (index, line) in BufReader::new(file).lines().enumerate() {
        let line_number = index + 1;
        let line = line.map_err(|error| {
            AnalyzeError::Input(format!(
                "读取 {}:{line_number} 失败：{error}",
                path.display()
            ))
        })?;
        if line.trim().is_empty() {
            continue;
        }
        let root: Value = serde_json::from_str(&line).map_err(|error| {
            AnalyzeError::Input(format!(
                "{}:{line_number} JSON 无效：{error}",
                path.display()
            ))
        })?;
        let sequence = i64_field(&root, "sequence", path, line_number)?;
        if previous_sequence != 0 && sequence != previous_sequence + 1 {
            return Err(acceptance(format!(
                "{}:{line_number} 存在 event ring sequence gap。",
                path.display()
            )));
        }
        previous_sequence = sequence;
        let event_type = u32_field(&root, "eventType", path, line_number)?;
        let state = u32_field(&root, "state", path, line_number)?;
        let error_value = u32_field(&root, "error", path, line_number)?;
        let error = NativeErrorCode::try_from(error_value).map_err(|_| {
            AnalyzeError::Input(format!(
                "{}:{line_number} 包含未知 Native 错误码 {error_value}。",
                path.display()
            ))
        })?;
        let session = u64_field(&root, "sessionToken", path, line_number)?;
        if matches!(event_type, 19 | 20 | 23 | 24 | 25) {
            lua_lifecycle.push(LuaLifecycleEvent {
                event_type,
                sequence,
                generation: u64_field(&root, "frameFirst", path, line_number)?,
                root: u64_field(&root, "packetBytes", path, line_number)?,
                kind: u32_field(&root, "messageKind", path, line_number)?
                    .try_into()
                    .map_err(|_| AnalyzeError::Input("messageKind 越界。".into()))?,
                count: u32_field(&root, "recordCount", path, line_number)?
                    .try_into()
                    .map_err(|_| AnalyzeError::Input("recordCount 越界。".into()))?,
                line: line_number,
            });
        }
        let online_frame = u32_field(&root, "onlineFrame", path, line_number)?;
        let sender = u32_field(&root, "senderSlot", path, line_number)?;
        let recipient = u32_field(&root, "recipientSlot", path, line_number)?;
        let operation_frame = u32_field(&root, "operationFrame", path, line_number)?;
        let port: u16 = u32_field(&root, "port", path, line_number)?
            .try_into()
            .map_err(|_| AnalyzeError::Input("port 越界。".into()))?;
        let opcode: u16 = u32_field(&root, "opcode", path, line_number)?
            .try_into()
            .map_err(|_| AnalyzeError::Input("opcode 越界。".into()))?;
        let payload_kind = u32_field(&root, "payloadKind", path, line_number)?;
        let payload_bits = str_field(&root, "payloadBits", path, line_number)?;
        let payload = TypedPayload::parse_json(
            payload_kind,
            payload_bits,
            field(&root, "payload", path, line_number)?,
        )
        .map_err(|error| {
            AnalyzeError::Input(format!(
                "{}:{line_number} typed payload 无效：{error}。",
                path.display()
            ))
        })?;
        let probe = event_type == 42
            && state == RuntimeState::Active as u32
            && error == NativeErrorCode::LuaSendArgument
            && operation_frame == u32::MAX
            && recipient == u32::MAX
            && port == 0
            && opcode == 0
            && payload == TypedPayload::none();
        if probe {
            probe_rejections.push(ProbeRejection {
                session,
                file_index,
                line: line_number,
            });
        } else if error != NativeErrorCode::None
            || matches!(
                state,
                value if value == RuntimeState::FailedPreActive as u32
                    || value == RuntimeState::FailedFatal as u32
            )
            || matches!(event_type, 7 | 36 | 42 | 46)
        {
            failures.push(FailureEvent {
                session,
                event_type,
                state,
                error,
                online_frame,
                operation_frame,
                line: line_number,
            });
        }
        if event_type == 47 {
            rosters.push(RosterEvent {
                session,
                roster_hash: u64_field(&root, "frameFirst", path, line_number)?,
                peer_count: u32_field(&root, "recordCount", path, line_number)?,
                local_slot: sender,
                frozen_mask: u64_field(&root, "packetBytes", path, line_number)?
                    .try_into()
                    .map_err(|_| AnalyzeError::Input("frozen mask 越界。".into()))?,
            });
        }
        let message = root
            .get("message")
            .and_then(Value::as_str)
            .unwrap_or_default();
        let sent = message.contains("packet sent");
        let received = message.contains("packet received");
        if sent || received {
            packets.push(PacketEvent {
                key: PacketKey {
                    session,
                    sender_slot: sender,
                    recipient_slot: recipient,
                    message_sequence: u64_field(&root, "messageSequence", path, line_number)?,
                    kind: u32_field(&root, "messageKind", path, line_number)?,
                    crc32: u32_field(&root, "crc32", path, line_number)?,
                    frame_first: u64_field(&root, "frameFirst", path, line_number)?,
                    record_count: u32_field(&root, "recordCount", path, line_number)?
                        .try_into()
                        .map_err(|_| AnalyzeError::Input("recordCount 越界。".into()))?,
                },
                sent,
                file_index,
                line: line_number,
            });
        }
        if matches!(event_type, 41 | 43 | 44 | 45) {
            if payload.kind() == PayloadKind::None || port == 0 {
                return Err(acceptance(format!(
                    "{}:{line_number} 的 operation event 没有非空 typed identity。",
                    path.display()
                )));
            }
            operations.push(OperationEvent {
                key: OperationKey {
                    session,
                    frame: operation_frame,
                    sender_slot: sender,
                    port,
                    opcode,
                    payload,
                },
                event_type,
                sequence,
                file_index,
                line: line_number,
            });
        }
    }
    Ok(ParsedLog {
        path: path.to_path_buf(),
        rosters,
        packets,
        operations,
        probe_rejections,
        failures,
        lua_lifecycle,
    })
}

fn field<'a>(
    root: &'a Value,
    name: &str,
    path: &Path,
    line: usize,
) -> Result<&'a Value, AnalyzeError> {
    root.get(name)
        .ok_or_else(|| AnalyzeError::Input(format!("{}:{line} 缺少字段 {name}。", path.display())))
}

fn u64_field(root: &Value, name: &str, path: &Path, line: usize) -> Result<u64, AnalyzeError> {
    field(root, name, path, line)?.as_u64().ok_or_else(|| {
        AnalyzeError::Input(format!("{}:{line} 字段 {name} 不是 u64。", path.display()))
    })
}

fn u32_field(root: &Value, name: &str, path: &Path, line: usize) -> Result<u32, AnalyzeError> {
    u64_field(root, name, path, line)?
        .try_into()
        .map_err(|_| AnalyzeError::Input(format!("{}:{line} 字段 {name} 越界。", path.display())))
}

fn str_field<'a>(
    root: &'a Value,
    name: &str,
    path: &Path,
    line: usize,
) -> Result<&'a str, AnalyzeError> {
    field(root, name, path, line)?.as_str().ok_or_else(|| {
        AnalyzeError::Input(format!(
            "{}:{line} 字段 {name} 不是 string。",
            path.display()
        ))
    })
}

fn i64_field(root: &Value, name: &str, path: &Path, line: usize) -> Result<i64, AnalyzeError> {
    field(root, name, path, line)?.as_i64().ok_or_else(|| {
        AnalyzeError::Input(format!("{}:{line} 字段 {name} 不是 i64。", path.display()))
    })
}

pub fn write_synthetic_passing_group(
    directory: &Path,
    peer_count: usize,
) -> Result<Vec<PathBuf>, AnalyzeError> {
    if !(2..=4).contains(&peer_count) {
        return Err(AnalyzeError::Input("peer count 必须是 2–4。".into()));
    }
    std::fs::create_dir_all(directory)
        .map_err(|error| AnalyzeError::Input(format!("创建测试目录失败：{error}")))?;
    let mut lines = vec![Vec::<String>::new(); peer_count];
    let mut sequences = vec![0_i64; peer_count];
    let mask = (1_u32 << peer_count) - 1;
    let mut push_event = |file: usize,
                          event_type: u32,
                          sender: u32,
                          recipient: u32,
                          message_sequence: u64,
                          kind: u32,
                          operation_frame: u32,
                          opcode: u16,
                          payload: TypedPayload,
                          message: &str| {
        sequences[file] += 1;
        let operation = matches!(event_type, 41 | 43 | 44 | 45);
        lines[file].push(
            json!({
                "sequence": sequences[file], "qpc": sequences[file] * 10,
                "eventType": event_type, "state": 6, "error": 0,
                "onlineFrame": 100, "messageSequence": message_sequence,
                "sessionToken": 9, "peerToken": 1,
                "frameFirst": if event_type == 47 { 12345 } else { 200 },
                "packetBytes": if event_type == 47 { mask } else { 64 },
                "crc32": if kind == 0 { 0 } else { 77 }, "messageKind": kind,
                "recordCount": if event_type == 47 { peer_count } else { 1 },
                "operationFrame": operation_frame, "senderSlot": sender,
                "recipientSlot": recipient, "port": if operation { 0x1201 } else { 0 },
                "opcode": if operation { opcode } else { 0 },
                "payloadKind": payload.kind() as u32,
                "payloadBits": payload.bits_hex(),
                "payload": payload.json_value(), "message": message
            })
            .to_string(),
        );
    };
    for file in 0..peer_count {
        push_event(
            file,
            47,
            file as u32,
            u32::MAX,
            0,
            0,
            0,
            0,
            TypedPayload::none(),
            "roster",
        );
    }
    for sender in 0..peer_count {
        for recipient in 0..peer_count {
            if sender == recipient {
                continue;
            }
            push_event(
                sender,
                32,
                sender as u32,
                recipient as u32,
                1,
                5,
                0,
                0,
                TypedPayload::none(),
                "channel 0xFD packet sent",
            );
            push_event(
                recipient,
                33,
                sender as u32,
                recipient as u32,
                1,
                5,
                0,
                0,
                TypedPayload::none(),
                "channel 0xFD packet received",
            );
        }
    }
    for (frame, opcode) in [(200_u32, 1_u16), (201, 2)] {
        for sender in 0..peer_count {
            let payload = if opcode == 1 {
                TypedPayload::int32(sender as i32 - 1)
            } else {
                TypedPayload::float64(sender as f64 + 0.5).unwrap()
            };
            push_event(
                sender,
                41,
                sender as u32,
                u32::MAX,
                0,
                0,
                frame,
                opcode,
                payload,
                "accepted",
            );
            push_event(
                sender,
                43,
                sender as u32,
                u32::MAX,
                0,
                0,
                frame,
                opcode,
                payload,
                "sealed",
            );
            for file in 0..peer_count {
                if file != sender {
                    push_event(
                        file,
                        44,
                        sender as u32,
                        u32::MAX,
                        0,
                        0,
                        frame,
                        opcode,
                        payload,
                        "received",
                    );
                }
            }
            for file in 0..peer_count {
                push_event(
                    file,
                    45,
                    sender as u32,
                    u32::MAX,
                    0,
                    0,
                    frame,
                    opcode,
                    payload,
                    "dispatch",
                );
            }
        }
    }
    let mut paths = Vec::new();
    for (file, file_lines) in lines.iter().enumerate() {
        let path = directory.join(format!("peer-{file}.jsonl"));
        let mut output = File::create(&path)
            .map_err(|error| AnalyzeError::Input(format!("创建测试日志失败：{error}")))?;
        for line in file_lines {
            writeln!(output, "{line}")
                .map_err(|error| AnalyzeError::Input(format!("写测试日志失败：{error}")))?;
        }
        paths.push(path);
    }
    Ok(paths)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mutate_first(path: &Path, predicate: impl Fn(&Value) -> bool, mutate: impl Fn(&mut Value)) {
        let mut values = std::fs::read_to_string(path)
            .unwrap()
            .lines()
            .map(|line| serde_json::from_str::<Value>(line).unwrap())
            .collect::<Vec<_>>();
        let value = values.iter_mut().find(|value| predicate(value)).unwrap();
        mutate(value);
        let output = values
            .into_iter()
            .map(|value| value.to_string())
            .collect::<Vec<_>>()
            .join("\n");
        std::fs::write(path, format!("{output}\n")).unwrap();
    }

    fn append_probes(path: &Path, count: usize) {
        let input = std::fs::read_to_string(path).unwrap();
        let mut values = input
            .lines()
            .map(|line| serde_json::from_str::<Value>(line).unwrap())
            .collect::<Vec<_>>();
        let template = values.last().unwrap().clone();
        for _ in 0..count {
            let mut probe = template.clone();
            let sequence = values.last().unwrap()["sequence"].as_i64().unwrap() + 1;
            probe["sequence"] = json!(sequence);
            probe["qpc"] = json!(sequence * 10);
            probe["eventType"] = json!(42);
            probe["state"] = json!(RuntimeState::Active as u32);
            probe["error"] = json!(NativeErrorCode::LuaSendArgument.value());
            probe["operationFrame"] = json!(u32::MAX);
            probe["recipientSlot"] = json!(u32::MAX);
            probe["port"] = json!(0);
            probe["opcode"] = json!(0);
            probe["payloadKind"] = json!(0);
            probe["payloadBits"] = json!("0000000000000000");
            probe["payload"] = Value::Null;
            probe["message"] = json!("float payload must be finite");
            values.push(probe);
        }
        let output = values
            .into_iter()
            .map(|value| value.to_string())
            .collect::<Vec<_>>()
            .join("\n");
        std::fs::write(path, format!("{output}\n")).unwrap();
    }

    fn append_failure(path: &Path, session: u64, frame: u32) {
        let input = std::fs::read_to_string(path).unwrap();
        let mut values = input
            .lines()
            .map(|line| serde_json::from_str::<Value>(line).unwrap())
            .collect::<Vec<_>>();
        let mut failure = values.last().unwrap().clone();
        let sequence = failure["sequence"].as_i64().unwrap() + 1;
        failure["sequence"] = json!(sequence);
        failure["qpc"] = json!(sequence * 10);
        failure["eventType"] = json!(36);
        failure["state"] = json!(RuntimeState::FailedFatal as u32);
        failure["error"] = json!(NativeErrorCode::DispatchLuaFailure.value());
        failure["onlineFrame"] = json!(frame);
        failure["sessionToken"] = json!(session);
        failure["operationFrame"] = json!(0);
        failure["port"] = json!(0);
        failure["opcode"] = json!(0);
        failure["payloadKind"] = json!(0);
        failure["payloadBits"] = json!("0000000000000000");
        failure["payload"] = Value::Null;
        failure["message"] = json!("synthetic failure");
        values.push(failure);
        let output = values
            .into_iter()
            .map(|value| value.to_string())
            .collect::<Vec<_>>()
            .join("\n");
        std::fs::write(path, format!("{output}\n")).unwrap();
    }

    fn prepend_lifecycle(path: &Path, specs: &[(u32, u64, u64, u32, u32)]) {
        let input = std::fs::read_to_string(path).unwrap();
        let existing = input
            .lines()
            .map(|line| serde_json::from_str::<Value>(line).unwrap())
            .collect::<Vec<_>>();
        let template = existing.first().unwrap().clone();
        let mut values = specs
            .iter()
            .map(|(event_type, generation, root, kind, count)| {
                let mut event = template.clone();
                event["eventType"] = json!(event_type);
                event["state"] = json!(RuntimeState::Dormant as u32);
                event["error"] = json!(0);
                event["sessionToken"] = json!(0);
                event["frameFirst"] = json!(generation);
                event["packetBytes"] = json!(root);
                event["messageKind"] = json!(kind);
                event["recordCount"] = json!(count);
                event["operationFrame"] = json!(0);
                event["senderSlot"] = json!(0);
                event["recipientSlot"] = json!(u32::MAX);
                event["port"] = json!(0);
                event["opcode"] = json!(0);
                event["payloadKind"] = json!(0);
                event["payloadBits"] = json!("0000000000000000");
                event["payload"] = Value::Null;
                event["message"] = json!("lua lifecycle fixture");
                event
            })
            .collect::<Vec<_>>();
        values.extend(existing);
        for (index, value) in values.iter_mut().enumerate() {
            let sequence = i64::try_from(index + 1).unwrap();
            value["sequence"] = json!(sequence);
            value["qpc"] = json!(sequence * 10);
        }
        let output = values
            .into_iter()
            .map(|value| value.to_string())
            .collect::<Vec<_>>()
            .join("\n");
        std::fs::write(path, format!("{output}\n")).unwrap();
    }

    #[test]
    fn passing_groups_and_pair_alias_are_accepted() {
        for peers in 2..=4 {
            let temp = tempfile::tempdir().unwrap();
            let paths = write_synthetic_passing_group(temp.path(), peers).unwrap();
            let result = analyze_group(&paths).unwrap();
            assert_eq!(result.peer_count, peers);
            if peers == 2 {
                assert_eq!(analyze_pair(&paths[0], &paths[1]).unwrap(), result);
            }
        }
    }

    #[test]
    fn lua_lifecycle_generations_are_strict_and_legacy_bind_events_remain_compatible() {
        const VALID: &[(u32, u64, u64, u32, u32)] = &[
            (19, 1, 0x1000, 3, 0),
            (20, 1, 0x1000, 3, 0),
            (24, 1, 0x1000, 3, 0),
            (25, 1, 0x1000, 3, 2),
            (23, 0, 0x1000, 1, 0),
            (19, 2, 0x1000, 3, 0),
            (20, 2, 0x1000, 3, 0),
        ];
        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        for path in &paths {
            prepend_lifecycle(path, VALID);
        }
        analyze_group(&paths).unwrap();

        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        for path in &paths {
            prepend_lifecycle(path, &[(19, 0, 0, 0, 0), (20, 0, 0, 0, 0)]);
        }
        analyze_group(&paths).unwrap();

        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        for path in &paths {
            prepend_lifecycle(path, VALID);
        }
        mutate_first(
            &paths[0],
            |root| root["eventType"] == 20 && root["frameFirst"] == 2,
            |root| root["frameFirst"] = json!(1),
        );
        assert!(matches!(
            analyze_group(&paths),
            Err(AnalyzeError::Acceptance(_))
        ));

        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        for path in &paths {
            prepend_lifecycle(path, VALID);
        }
        mutate_first(
            &paths[0],
            |root| root["eventType"] == 25,
            |root| root["packetBytes"] = json!(0x2000),
        );
        assert!(matches!(
            analyze_group(&paths),
            Err(AnalyzeError::Acceptance(_))
        ));
    }

    #[test]
    fn missing_packet_and_sequence_gap_are_rejected() {
        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        let lines = std::fs::read_to_string(&paths[1]).unwrap();
        let filtered = lines
            .lines()
            .filter(|line| !line.contains("packet received"))
            .collect::<Vec<_>>()
            .join("\n");
        std::fs::write(&paths[1], filtered).unwrap();
        assert!(matches!(
            analyze_group(&paths),
            Err(AnalyzeError::Acceptance(_))
        ));
    }

    #[test]
    fn typed_schema_and_bit_exact_identity_are_required() {
        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        mutate_first(
            &paths[0],
            |root| root["eventType"] == 45 && root["payloadKind"] == 2,
            |root| root["payloadBits"] = json!("3ff0000000000000"),
        );
        assert!(matches!(analyze_group(&paths), Err(AnalyzeError::Input(_))));

        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        mutate_first(
            &paths[0],
            |_| true,
            |root| {
                root.as_object_mut().unwrap().remove("payloadKind");
            },
        );
        assert!(matches!(analyze_group(&paths), Err(AnalyzeError::Input(_))));

        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        mutate_first(
            &paths[0],
            |root| root["payloadKind"] == 2,
            |root| {
                root["payloadBits"] = json!("8000000000000000");
                root["payload"] = json!(-0.0);
            },
        );
        assert!(matches!(analyze_group(&paths), Err(AnalyzeError::Input(_))));
    }

    #[test]
    fn exactly_three_identity_free_float_probes_are_allowed() {
        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        append_probes(&paths[0], 3);
        analyze_group(&paths).unwrap();

        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        append_probes(&paths[0], 2);
        assert!(matches!(
            analyze_group(&paths),
            Err(AnalyzeError::Acceptance(_))
        ));
    }

    #[test]
    fn scoped_analysis_keeps_strict_checks_inside_the_selected_window() {
        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        mutate_first(
            &paths[0],
            |root| root["eventType"] == 43 && root["operationFrame"] == 201,
            |root| root["eventType"] = json!(41),
        );
        append_failure(&paths[0], 0, 250);

        let scoped = analyze_group_with_options(
            &paths,
            GroupAnalyzeOptions {
                session: Some(9),
                through_frame: Some(200),
            },
        )
        .unwrap();
        assert_eq!(scoped.session_token, Some(9));
        assert_eq!(scoped.through_frame, Some(200));
        assert_eq!(scoped.dispatched_operations, 2);
        assert!(scoped.to_string().contains("session=9, through-frame=200"));
        assert!(matches!(
            analyze_group(&paths),
            Err(AnalyzeError::Acceptance(_))
        ));

        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        append_failure(&paths[0], 9, 199);
        assert!(matches!(
            analyze_group_with_options(
                &paths,
                GroupAnalyzeOptions {
                    session: Some(9),
                    through_frame: Some(200),
                },
            ),
            Err(AnalyzeError::Acceptance(_))
        ));
    }

    #[test]
    fn scoped_options_require_a_nonzero_session_and_complete_pair() {
        let temp = tempfile::tempdir().unwrap();
        let paths = write_synthetic_passing_group(temp.path(), 2).unwrap();
        for options in [
            GroupAnalyzeOptions {
                session: Some(9),
                through_frame: None,
            },
            GroupAnalyzeOptions {
                session: Some(0),
                through_frame: Some(200),
            },
        ] {
            assert!(matches!(
                analyze_group_with_options(&paths, options),
                Err(AnalyzeError::Input(_))
            ));
        }
    }
}
