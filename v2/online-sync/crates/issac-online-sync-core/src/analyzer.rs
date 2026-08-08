use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::fs::File;
use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};

use serde_json::{Value, json};
use thiserror::Error;

use crate::RuntimeState;

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct AnalyzeOutcome {
    pub peer_count: usize,
    pub paired_packets: usize,
    pub dispatched_operations: usize,
}

impl std::fmt::Display for AnalyzeOutcome {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(
            formatter,
            "PASS: {} 个 peer；{} 个有向发送包完成配对；{} 条非空操作完成全组 exactly-once dispatch。",
            self.peer_count, self.paired_packets, self.dispatched_operations
        )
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
    payload: i32,
}

#[derive(Clone)]
struct OperationEvent {
    key: OperationKey,
    event_type: u32,
    sequence: i64,
    file_index: usize,
    line: usize,
}

struct ParsedLog {
    path: PathBuf,
    rosters: Vec<RosterEvent>,
    packets: Vec<PacketEvent>,
    operations: Vec<OperationEvent>,
}

pub fn analyze_pair(first: &Path, second: &Path) -> Result<AnalyzeOutcome, AnalyzeError> {
    analyze_group(&[first.to_path_buf(), second.to_path_buf()])
}

pub fn analyze_group(paths: &[PathBuf]) -> Result<AnalyzeOutcome, AnalyzeError> {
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

    let logs = full_paths
        .iter()
        .enumerate()
        .map(|(index, path)| parse(path, index))
        .collect::<Result<Vec<_>, _>>()?;
    validate_group(&logs)?;
    let paired_packets = logs
        .iter()
        .flat_map(|log| &log.packets)
        .filter(|event| event.sent)
        .count();
    let dispatched_operations = logs
        .iter()
        .flat_map(|log| &log.operations)
        .filter(|event| event.event_type == 43)
        .map(|event| event.key)
        .collect::<BTreeSet<_>>()
        .len();
    Ok(AnalyzeOutcome {
        peer_count: logs.len(),
        paired_packets,
        dispatched_operations,
    })
}

fn acceptance(message: impl Into<String>) -> AnalyzeError {
    AnalyzeError::Acceptance(message.into())
}

fn validate_group(logs: &[ParsedLog]) -> Result<(), AnalyzeError> {
    if logs.iter().any(|log| log.rosters.is_empty()) {
        return Err(acceptance("每份日志都必须包含 GroupRosterFrozen。"));
    }
    let sessions = logs
        .iter()
        .flat_map(|log| log.rosters.iter().map(|event| event.session))
        .collect::<BTreeSet<_>>();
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
        validate_operations(logs, &rosters, session)?;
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
) -> Result<(), AnalyzeError> {
    let events = logs
        .iter()
        .flat_map(|log| &log.operations)
        .filter(|event| event.key.session == session)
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
        if receive_files != expected_receivers {
            return Err(acceptance(format!(
                "operation F{}/S{} 未在其余 peer 各 receive 一次。",
                key.frame, key.sender_slot
            )));
        }
        let dispatch_files = dispatched
            .iter()
            .map(|event| event.file_index)
            .collect::<BTreeSet<_>>();
        if dispatch_files != (0..rosters.len()).collect::<BTreeSet<_>>() {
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
        let error = u32_field(&root, "error", path, line_number)?;
        if error != 0
            || state == RuntimeState::FailedFatal as u32
            || matches!(event_type, 7 | 36 | 42 | 46)
        {
            return Err(acceptance(format!(
                "{}:{line_number} 包含 failure/rejection event。",
                path.display()
            )));
        }
        let session = u64_field(&root, "sessionToken", path, line_number)?;
        let sender = u32_field(&root, "senderSlot", path, line_number)?;
        let recipient = u32_field(&root, "recipientSlot", path, line_number)?;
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
            operations.push(OperationEvent {
                key: OperationKey {
                    session,
                    frame: u32_field(&root, "operationFrame", path, line_number)?,
                    sender_slot: sender,
                    port: u32_field(&root, "port", path, line_number)?
                        .try_into()
                        .map_err(|_| AnalyzeError::Input("port 越界。".into()))?,
                    opcode: u32_field(&root, "opcode", path, line_number)?
                        .try_into()
                        .map_err(|_| AnalyzeError::Input("opcode 越界。".into()))?,
                    payload: i32_field(&root, "payload", path, line_number)?,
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

fn i64_field(root: &Value, name: &str, path: &Path, line: usize) -> Result<i64, AnalyzeError> {
    field(root, name, path, line)?.as_i64().ok_or_else(|| {
        AnalyzeError::Input(format!("{}:{line} 字段 {name} 不是 i64。", path.display()))
    })
}

fn i32_field(root: &Value, name: &str, path: &Path, line: usize) -> Result<i32, AnalyzeError> {
    i64_field(root, name, path, line)?
        .try_into()
        .map_err(|_| AnalyzeError::Input(format!("{}:{line} 字段 {name} 越界。", path.display())))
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
                          message: &str| {
        sequences[file] += 1;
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
                "recipientSlot": recipient, "port": if operation_frame == 0 { 0 } else { 0x1201 },
                "opcode": if operation_frame == 0 { 0 } else { 1 },
                "payload": if operation_frame == 0 { 0 } else { 1 }, "message": message
            })
            .to_string(),
        );
    };
    for file in 0..peer_count {
        push_event(file, 47, file as u32, u32::MAX, 0, 0, 0, "roster");
    }
    for recipient in 1..peer_count {
        push_event(
            0,
            32,
            0,
            recipient as u32,
            1,
            5,
            0,
            "channel 0xFD packet sent",
        );
        push_event(
            recipient,
            33,
            0,
            recipient as u32,
            1,
            5,
            0,
            "channel 0xFD packet received",
        );
    }
    push_event(0, 41, 0, u32::MAX, 0, 0, 200, "accepted");
    push_event(0, 43, 0, u32::MAX, 0, 0, 200, "sealed");
    for file in 1..peer_count {
        push_event(file, 44, 0, u32::MAX, 0, 0, 200, "received");
    }
    for file in 0..peer_count {
        push_event(file, 45, 0, u32::MAX, 0, 0, 200, "dispatch");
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
}
