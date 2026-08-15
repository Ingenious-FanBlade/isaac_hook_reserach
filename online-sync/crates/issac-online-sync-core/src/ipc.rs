use std::fs::{File, OpenOptions};
use std::io::{BufWriter, Write};
use std::path::{Path, PathBuf};
use std::ptr;
use std::sync::atomic::{Ordering, fence};
use std::thread;
use std::time::{Duration, Instant};

use chrono::Local;
use serde::ser::{SerializeStruct, Serializer};
use serde::{Deserialize, Serialize};
use thiserror::Error;
use windows::Win32::Foundation::{CloseHandle, HANDLE, INVALID_HANDLE_VALUE};
use windows::Win32::System::Memory::{
    CreateFileMappingW, FILE_MAP_ALL_ACCESS, FlushViewOfFile, MEMORY_MAPPED_VIEW_ADDRESS,
    MapViewOfFile, OpenFileMappingW, PAGE_READWRITE, UnmapViewOfFile,
};
use windows::core::PCWSTR;

use crate::{
    IPC_MAPPING_PREFIX, NativeErrorCode, PRODUCT_VERSION, TypedPayload, TypedPayloadError,
};

#[derive(Clone, Copy, Debug)]
pub struct IpcLayout;

impl IpcLayout {
    pub const MAGIC: u32 = 0x3031_5349;
    pub const ABI_VERSION: u32 = 5;
    pub const SHARED_SIZE: usize = 1_967_200;
    pub const EVENT_CAPACITY: i64 = 8_192;
    pub const EVENT_OFFSET: usize = 1_120;
    pub const EVENT_SIZE: usize = 240;
    pub const MAPPING_PREFIX: &'static str = IPC_MAPPING_PREFIX;
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize, Deserialize)]
#[repr(i32)]
pub enum RuntimeState {
    Empty = 0,
    Initializing = 1,
    Dormant = 2,
    Discovering = 3,
    Hello = 4,
    Warmup = 5,
    Active = 6,
    Stopping = 7,
    Stopped = 8,
    FailedPreActive = 9,
    FailedFatal = 10,
    Unloading = 11,
    Unloaded = 12,
}

impl RuntimeState {
    fn from_i32(value: i32) -> Result<Self, IpcError> {
        Ok(match value {
            0 => Self::Empty,
            1 => Self::Initializing,
            2 => Self::Dormant,
            3 => Self::Discovering,
            4 => Self::Hello,
            5 => Self::Warmup,
            6 => Self::Active,
            7 => Self::Stopping,
            8 => Self::Stopped,
            9 => Self::FailedPreActive,
            10 => Self::FailedFatal,
            11 => Self::Unloading,
            12 => Self::Unloaded,
            _ => return Err(IpcError::InvalidEnum("runtime_state", value)),
        })
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize, Deserialize)]
#[repr(i32)]
pub enum CompatibilityState {
    Unknown = 0,
    Checking = 1,
    Ready = 2,
    WaitingForSteam = 3,
    WaitingForRoster = 4,
    Unsupported = 5,
}

impl CompatibilityState {
    fn from_i32(value: i32) -> Result<Self, IpcError> {
        Ok(match value {
            0 => Self::Unknown,
            1 => Self::Checking,
            2 => Self::Ready,
            3 => Self::WaitingForSteam,
            4 => Self::WaitingForRoster,
            5 => Self::Unsupported,
            _ => return Err(IpcError::InvalidEnum("compatibility_state", value)),
        })
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize, Deserialize)]
#[repr(u32)]
pub enum BackendKind {
    Unknown = 0,
    Steam = 2,
    Eos = 3,
}

impl BackendKind {
    fn from_u32(value: u32) -> Result<Self, IpcError> {
        Ok(match value {
            0 => Self::Unknown,
            2 => Self::Steam,
            3 => Self::Eos,
            _ => return Err(IpcError::InvalidEnum("backend", value as i32)),
        })
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize, Deserialize)]
#[repr(i32)]
pub enum DispatchGuardState {
    Idle = 0,
    Prepared = 1,
    Dispatched = 2,
    Failed = 3,
}

impl DispatchGuardState {
    fn from_i32(value: i32) -> Result<Self, IpcError> {
        Ok(match value {
            0 => Self::Idle,
            1 => Self::Prepared,
            2 => Self::Dispatched,
            3 => Self::Failed,
            _ => return Err(IpcError::InvalidEnum("dispatch_guard_state", value)),
        })
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(i32)]
pub enum TestCommandResult {
    None = 0,
    Accepted = 1,
    NotActive = 2,
    WrongManifest = 3,
    InvalidDelay = 4,
    Busy = 5,
}

impl TestCommandResult {
    fn from_i32(value: i32) -> Result<Self, IpcError> {
        Ok(match value {
            0 => Self::None,
            1 => Self::Accepted,
            2 => Self::NotActive,
            3 => Self::WrongManifest,
            4 => Self::InvalidDelay,
            5 => Self::Busy,
            _ => return Err(IpcError::InvalidEnum("test_command_result", value)),
        })
    }
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct IpcSnapshot {
    pub runtime: RuntimeState,
    pub compatibility: CompatibilityState,
    pub error_code: NativeErrorCode,
    pub backend: BackendKind,
    pub online_frame: u32,
    pub flags: u32,
    pub channel_fd_calls: i64,
    pub channel_fd_sends: i64,
    pub channel_fd_polls: i64,
    pub channel_fd_receives: i64,
    pub packets_sent: i64,
    pub packets_received: i64,
    pub packets_rejected: i64,
    pub batches_sent: i64,
    pub batches_received: i64,
    pub records_sent: i64,
    pub records_received: i64,
    pub duplicate_records: i64,
    pub handler_invocations: i64,
    pub local_peer_token: u64,
    pub remote_peer_token: u64,
    pub main_thread_id: u32,
    pub manifest_count: u32,
    pub activation_frame: u32,
    pub sealed_through: u32,
    pub received_through: u32,
    pub consumed_through: u32,
    pub stall_frame: u32,
    pub stall_retries: i32,
    pub stall_current_ms: i32,
    pub stall_total_ms: i64,
    pub stall_max_ms: i64,
    pub build_hash: String,
    pub manifest_hash: String,
    pub session_id: String,
    pub status: String,
    pub error_detail: String,
    pub overwritten_events: i64,
    pub send_accepted: i64,
    pub send_rejected: i64,
    pub pending_local_records: i64,
    pub non_empty_sent: i64,
    pub non_empty_received: i64,
    pub dispatch_failures: i64,
    pub last_send_target: u32,
    pub last_send_reject_error: NativeErrorCode,
    pub dispatch_guard_frame: u32,
    pub dispatch_guard: DispatchGuardState,
    pub last_dispatch_frame: u32,
    pub last_dispatch_slot: u32,
    pub last_dispatch_port: u16,
    pub last_dispatch_opcode: u16,
    pub last_dispatch_legacy_payload: i32,
    pub last_dispatch_payload: TypedPayload,
    pub peer_count: u32,
    pub local_slot: u32,
    pub coordinator_slot: u32,
    pub frozen_slot_mask: u32,
    pub activation_ready_mask: u32,
    pub fanout_pending_mask: u32,
    pub peer_tokens: [u64; 4],
    pub received_through_by_slot: [u32; 4],
    pub next_receive_sequence_by_slot: [i64; 4],
    pub packets_sent_by_slot: [i64; 4],
    pub packets_received_by_slot: [i64; 4],
    pub records_received_by_slot: [i64; 4],
    pub handler_invocations_by_slot: [i64; 4],
    pub fanout_retry_count: i64,
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct IpcEventRecord {
    pub sequence: i64,
    pub qpc: i64,
    pub event_type: u32,
    pub state: u32,
    pub error: NativeErrorCode,
    pub online_frame: u32,
    pub message_sequence: u64,
    pub session_token: u64,
    pub peer_token: u64,
    pub value0: u64,
    pub value1: u64,
    pub crc32: u32,
    pub kind: u16,
    pub count: u16,
    pub operation_frame: u32,
    pub sender_slot: u32,
    pub recipient_slot: u32,
    pub port: u16,
    pub opcode: u16,
    pub payload: TypedPayload,
    pub message: String,
}

impl Serialize for IpcEventRecord {
    fn serialize<S>(&self, serializer: S) -> Result<S::Ok, S::Error>
    where
        S: Serializer,
    {
        let mut state = serializer.serialize_struct("IpcEventRecord", 23)?;
        state.serialize_field("sequence", &self.sequence)?;
        state.serialize_field("qpc", &self.qpc)?;
        state.serialize_field("eventType", &self.event_type)?;
        state.serialize_field("state", &self.state)?;
        state.serialize_field("error", &(self.error.value() as u32))?;
        state.serialize_field("onlineFrame", &self.online_frame)?;
        state.serialize_field("messageSequence", &self.message_sequence)?;
        state.serialize_field("sessionToken", &self.session_token)?;
        state.serialize_field("peerToken", &self.peer_token)?;
        state.serialize_field("frameFirst", &self.value0)?;
        state.serialize_field("packetBytes", &self.value1)?;
        state.serialize_field("crc32", &self.crc32)?;
        state.serialize_field("messageKind", &self.kind)?;
        state.serialize_field("recordCount", &self.count)?;
        state.serialize_field("operationFrame", &self.operation_frame)?;
        state.serialize_field("senderSlot", &self.sender_slot)?;
        state.serialize_field("recipientSlot", &self.recipient_slot)?;
        state.serialize_field("port", &self.port)?;
        state.serialize_field("opcode", &self.opcode)?;
        state.serialize_field("payloadKind", &(self.payload.kind() as u32))?;
        state.serialize_field("payloadBits", &self.payload.bits_hex())?;
        state.serialize_field("payload", &self.payload.json_value())?;
        state.serialize_field("message", &self.message)?;
        state.end()
    }
}

#[derive(Debug, Error)]
pub enum IpcError {
    #[error("Win32 IPC 操作失败：{0}")]
    Win32(#[from] windows::core::Error),
    #[error("IPC 文件操作失败：{0}")]
    Io(#[from] std::io::Error),
    #[error("共享内存不是 protocol 5 / IPC ABI 5。")]
    HeaderMismatch,
    #[error("IPC 字段 {0} 使用未知枚举值 {1}。")]
    InvalidEnum(&'static str, i32),
    #[error("IPC 使用未知 Native 错误码 {0}。")]
    InvalidErrorCode(i32),
    #[error("IPC typed payload reserved 字段 {0} 必须为零。")]
    NonZeroReserved(&'static str),
    #[error("IPC typed payload 无效：{0}")]
    TypedPayload(#[from] TypedPayloadError),
    #[error("IPC offset 越界。")]
    OutOfBounds,
    #[error("延迟必须在 1–1000 ms。")]
    InvalidDelay,
    #[error("已有尚未确认的测试命令。")]
    CommandBusy,
    #[error("2 秒内未收到 test command ack。")]
    CommandTimeout,
}

struct MappedRegion {
    handle: HANDLE,
    view: MEMORY_MAPPED_VIEW_ADDRESS,
}

unsafe impl Send for MappedRegion {}
unsafe impl Sync for MappedRegion {}

impl MappedRegion {
    fn create(name: PCWSTR) -> Result<Self, IpcError> {
        let handle = unsafe {
            CreateFileMappingW(
                INVALID_HANDLE_VALUE,
                None,
                PAGE_READWRITE,
                0,
                IpcLayout::SHARED_SIZE as u32,
                name,
            )?
        };
        Self::map(handle)
    }

    fn open(name: PCWSTR) -> Result<Self, IpcError> {
        let handle = unsafe { OpenFileMappingW(FILE_MAP_ALL_ACCESS.0, false, name)? };
        Self::map(handle)
    }

    fn map(handle: HANDLE) -> Result<Self, IpcError> {
        let view =
            unsafe { MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, IpcLayout::SHARED_SIZE) };
        if view.Value.is_null() {
            let error = windows::core::Error::from_win32();
            let _ = unsafe { CloseHandle(handle) };
            return Err(error.into());
        }
        Ok(Self { handle, view })
    }

    fn check<const N: usize>(&self, offset: usize) -> Result<(), IpcError> {
        if offset
            .checked_add(N)
            .is_some_and(|end| end <= IpcLayout::SHARED_SIZE)
        {
            Ok(())
        } else {
            Err(IpcError::OutOfBounds)
        }
    }

    fn read<const N: usize>(&self, offset: usize) -> Result<[u8; N], IpcError> {
        self.check::<N>(offset)?;
        let mut bytes = [0_u8; N];
        let base = self.view.Value.cast::<u8>();
        for (index, byte) in bytes.iter_mut().enumerate() {
            *byte = unsafe { ptr::read_volatile(base.add(offset + index)) };
        }
        Ok(bytes)
    }

    fn write<const N: usize>(&self, offset: usize, bytes: [u8; N]) -> Result<(), IpcError> {
        self.check::<N>(offset)?;
        let base = self.view.Value.cast::<u8>();
        for (index, byte) in bytes.into_iter().enumerate() {
            unsafe { ptr::write_volatile(base.add(offset + index), byte) };
        }
        Ok(())
    }

    fn clear(&self) {
        unsafe { ptr::write_bytes(self.view.Value, 0, IpcLayout::SHARED_SIZE) };
    }

    fn flush(&self) -> Result<(), IpcError> {
        unsafe { FlushViewOfFile(self.view.Value, IpcLayout::SHARED_SIZE)? };
        Ok(())
    }
}

impl Drop for MappedRegion {
    fn drop(&mut self) {
        let _ = unsafe { UnmapViewOfFile(self.view) };
        let _ = unsafe { CloseHandle(self.handle) };
    }
}

pub struct IpcMapping {
    process_id: u32,
    region: MappedRegion,
}

unsafe impl Send for IpcMapping {}
unsafe impl Sync for IpcMapping {}

impl IpcMapping {
    pub fn create(process_id: u32) -> Result<Self, IpcError> {
        let name = mapping_name(process_id);
        let region = MappedRegion::create(PCWSTR(name.as_ptr()))?;
        region.clear();
        region.write(0, IpcLayout::MAGIC.to_le_bytes())?;
        region.write(4, IpcLayout::ABI_VERSION.to_le_bytes())?;
        region.write(8, (IpcLayout::SHARED_SIZE as u32).to_le_bytes())?;
        region.write(12, process_id.to_le_bytes())?;
        region.flush()?;
        Ok(Self { process_id, region })
    }

    pub fn open(process_id: u32) -> Result<Self, IpcError> {
        let name = mapping_name(process_id);
        let mapping = Self {
            process_id,
            region: MappedRegion::open(PCWSTR(name.as_ptr()))?,
        };
        mapping.validate_header()?;
        Ok(mapping)
    }

    #[must_use]
    pub fn process_id(&self) -> u32 {
        self.process_id
    }

    fn validate_header(&self) -> Result<(), IpcError> {
        if self.u32(0)? == IpcLayout::MAGIC
            && self.u32(4)? == IpcLayout::ABI_VERSION
            && self.u32(8)? == IpcLayout::SHARED_SIZE as u32
            && self.u32(12)? == self.process_id
        {
            Ok(())
        } else {
            Err(IpcError::HeaderMismatch)
        }
    }

    pub fn read_snapshot(&self) -> Result<IpcSnapshot, IpcError> {
        self.validate_header()?;
        let error_code_value = self.i32(24)?;
        let error_code = NativeErrorCode::try_from(error_code_value)
            .map_err(|_| IpcError::InvalidErrorCode(error_code_value))?;
        let last_send_reject_value = self.i32(836)?;
        let last_send_reject_error = NativeErrorCode::try_from(last_send_reject_value)
            .map_err(|_| IpcError::InvalidErrorCode(last_send_reject_value))?;
        if self.u32(1_108)? != 0 {
            return Err(IpcError::NonZeroReserved("snapshot.reserved_typed_payload"));
        }
        let last_dispatch_payload = TypedPayload::decode(self.u32(1_104)?, self.u64(1_112)?)?;
        let snapshot = IpcSnapshot {
            runtime: RuntimeState::from_i32(self.i32(16)?)?,
            compatibility: CompatibilityState::from_i32(self.i32(20)?)?,
            error_code,
            backend: BackendKind::from_u32(self.u32(28)?)?,
            online_frame: self.u32(32)?,
            flags: self.u32(36)?,
            channel_fd_calls: self.i64(56)?,
            channel_fd_sends: self.i64(64)?,
            channel_fd_polls: self.i64(72)?,
            channel_fd_receives: self.i64(80)?,
            packets_sent: self.i64(88)?,
            packets_received: self.i64(96)?,
            packets_rejected: self.i64(104)?,
            batches_sent: self.i64(112)?,
            batches_received: self.i64(120)?,
            records_sent: self.i64(128)?,
            records_received: self.i64(136)?,
            duplicate_records: self.i64(144)?,
            handler_invocations: self.i64(152)?,
            local_peer_token: self.u64(160)?,
            remote_peer_token: self.u64(168)?,
            main_thread_id: self.u32(180)?,
            manifest_count: self.u32(184)?,
            activation_frame: self.u32(188)?,
            sealed_through: self.u32(192)?,
            received_through: self.u32(196)?,
            consumed_through: self.u32(200)?,
            stall_frame: self.u32(204)?,
            stall_retries: self.i32(208)?,
            stall_current_ms: self.i32(212)?,
            stall_total_ms: self.i64(216)?,
            stall_max_ms: self.i64(224)?,
            build_hash: self.hex(256, 32)?,
            manifest_hash: self.hex(288, 32)?,
            session_id: self.hex(320, 16)?,
            status: self.utf8(336, 192)?,
            error_detail: self.utf8(528, 256)?,
            overwritten_events: self.i64(48)?,
            send_accepted: self.i64(784)?,
            send_rejected: self.i64(792)?,
            pending_local_records: self.i64(800)?,
            non_empty_sent: self.i64(808)?,
            non_empty_received: self.i64(816)?,
            dispatch_failures: self.i64(824)?,
            last_send_target: self.u32(832)?,
            last_send_reject_error,
            dispatch_guard_frame: self.u32(840)?,
            dispatch_guard: DispatchGuardState::from_i32(self.i32(844)?)?,
            last_dispatch_frame: self.u32(848)?,
            last_dispatch_slot: self.u32(852)?,
            last_dispatch_port: self.u16(856)?,
            last_dispatch_opcode: self.u16(858)?,
            last_dispatch_legacy_payload: self.i32(860)?,
            last_dispatch_payload,
            peer_count: self.u32(864)?,
            local_slot: self.u32(868)?,
            coordinator_slot: self.u32(872)?,
            frozen_slot_mask: self.u32(876)?,
            activation_ready_mask: self.u32(880)?,
            fanout_pending_mask: self.u32(884)?,
            peer_tokens: self.u64_array(888)?,
            received_through_by_slot: self.u32_array(920)?,
            next_receive_sequence_by_slot: self.i64_array(936)?,
            packets_sent_by_slot: self.i64_array(968)?,
            packets_received_by_slot: self.i64_array(1000)?,
            records_received_by_slot: self.i64_array(1032)?,
            handler_invocations_by_slot: self.i64_array(1064)?,
            fanout_retry_count: self.i64(1096)?,
        };
        self.validate_header()?;
        Ok(snapshot)
    }

    pub fn into_session(self, log_directory: &Path) -> Result<IpcSession, IpcError> {
        std::fs::create_dir_all(log_directory)?;
        let name = format!(
            "isaac-sync-{}-{}-{}.jsonl",
            PRODUCT_VERSION,
            self.process_id,
            Local::now().format("%Y%m%d-%H%M%S-%3f")
        );
        let log_path = log_directory.join(name);
        let file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&log_path)?;
        Ok(IpcSession {
            mapping: self,
            log_path,
            log: BufWriter::new(file),
            next_sequence: 1,
            locally_overwritten: 0,
        })
    }

    pub fn request_test_delay(
        &self,
        milliseconds: i32,
        timeout: Duration,
    ) -> Result<TestCommandResult, IpcError> {
        if !(1..=1000).contains(&milliseconds) {
            return Err(IpcError::InvalidDelay);
        }
        let current = self.i64(232)?;
        if current != self.i64(240)? {
            return Err(IpcError::CommandBusy);
        }
        let command = if current == i64::MAX { 1 } else { current + 1 };
        self.region.write(248, milliseconds.to_le_bytes())?;
        self.region
            .write(252, (TestCommandResult::None as i32).to_le_bytes())?;
        self.region.write(232, command.to_le_bytes())?;
        self.region.flush()?;
        let deadline = Instant::now() + timeout;
        while Instant::now() < deadline {
            if self.i64(240)? == command {
                return TestCommandResult::from_i32(self.i32(252)?);
            }
            thread::sleep(Duration::from_millis(10));
        }
        Err(IpcError::CommandTimeout)
    }

    #[doc(hidden)]
    pub fn acknowledge_next_test_command(&self, timeout: Duration) -> Result<(), IpcError> {
        let deadline = Instant::now() + timeout;
        while Instant::now() < deadline {
            let command = self.i64(232)?;
            if command != 0 {
                self.region
                    .write(252, (TestCommandResult::Accepted as i32).to_le_bytes())?;
                self.region.write(240, command.to_le_bytes())?;
                self.region.flush()?;
                return Ok(());
            }
            thread::sleep(Duration::from_millis(1));
        }
        Err(IpcError::CommandTimeout)
    }

    #[doc(hidden)]
    pub fn populate_wrapped_event_ring(&self, count: i64) -> Result<(), IpcError> {
        for sequence in 1..=count {
            let offset = IpcLayout::EVENT_OFFSET
                + ((sequence - 1) % IpcLayout::EVENT_CAPACITY) as usize * IpcLayout::EVENT_SIZE;
            self.region
                .write(offset + 8, (sequence * 10).to_le_bytes())?;
            self.region.write(offset + 16, 1_u32.to_le_bytes())?;
            self.region.write(offset + 20, 0_u32.to_le_bytes())?;
            self.region.write(offset + 24, 0_u32.to_le_bytes())?;
            self.region.write(offset + 28, u32::MAX.to_le_bytes())?;
            self.region.write(offset, sequence.to_le_bytes())?;
        }
        self.region.write(40, count.to_le_bytes())?;
        self.region.write(48, 1_i64.to_le_bytes())?;
        self.region.flush()
    }

    fn u16(&self, offset: usize) -> Result<u16, IpcError> {
        Ok(u16::from_le_bytes(self.region.read(offset)?))
    }
    fn u32(&self, offset: usize) -> Result<u32, IpcError> {
        Ok(u32::from_le_bytes(self.region.read(offset)?))
    }
    fn i32(&self, offset: usize) -> Result<i32, IpcError> {
        Ok(i32::from_le_bytes(self.region.read(offset)?))
    }
    fn u64(&self, offset: usize) -> Result<u64, IpcError> {
        Ok(u64::from_le_bytes(self.region.read(offset)?))
    }
    fn i64(&self, offset: usize) -> Result<i64, IpcError> {
        Ok(i64::from_le_bytes(self.region.read(offset)?))
    }
    fn utf8(&self, offset: usize, capacity: usize) -> Result<String, IpcError> {
        let mut bytes = Vec::with_capacity(capacity);
        for index in 0..capacity {
            let byte = self.region.read::<1>(offset + index)?[0];
            if byte == 0 {
                break;
            }
            bytes.push(byte);
        }
        Ok(String::from_utf8_lossy(&bytes).into_owned())
    }
    fn hex(&self, offset: usize, count: usize) -> Result<String, IpcError> {
        let mut result = String::with_capacity(count * 2);
        for index in 0..count {
            use std::fmt::Write as _;
            write!(
                &mut result,
                "{:02X}",
                self.region.read::<1>(offset + index)?[0]
            )
            .unwrap();
        }
        Ok(result)
    }
    fn u64_array(&self, offset: usize) -> Result<[u64; 4], IpcError> {
        let mut values = [0; 4];
        for (index, value) in values.iter_mut().enumerate() {
            *value = self.u64(offset + index * 8)?;
        }
        Ok(values)
    }
    fn u32_array(&self, offset: usize) -> Result<[u32; 4], IpcError> {
        let mut values = [0; 4];
        for (index, value) in values.iter_mut().enumerate() {
            *value = self.u32(offset + index * 4)?;
        }
        Ok(values)
    }
    fn i64_array(&self, offset: usize) -> Result<[i64; 4], IpcError> {
        let mut values = [0; 4];
        for (index, value) in values.iter_mut().enumerate() {
            *value = self.i64(offset + index * 8)?;
        }
        Ok(values)
    }
}

pub struct IpcSession {
    mapping: IpcMapping,
    log_path: PathBuf,
    log: BufWriter<File>,
    next_sequence: i64,
    locally_overwritten: i64,
}

unsafe impl Send for IpcSession {}

impl IpcSession {
    pub fn open(process_id: u32, log_directory: &Path) -> Result<Self, IpcError> {
        IpcMapping::open(process_id)?.into_session(log_directory)
    }

    #[must_use]
    pub fn process_id(&self) -> u32 {
        self.mapping.process_id
    }

    #[must_use]
    pub fn log_path(&self) -> &Path {
        &self.log_path
    }

    #[must_use]
    pub fn locally_overwritten(&self) -> i64 {
        self.locally_overwritten
    }

    pub fn read_snapshot(&self) -> Result<IpcSnapshot, IpcError> {
        self.mapping.read_snapshot()
    }

    pub fn request_test_delay(
        &self,
        milliseconds: i32,
        timeout: Duration,
    ) -> Result<TestCommandResult, IpcError> {
        self.mapping.request_test_delay(milliseconds, timeout)
    }

    pub fn drain_events(&mut self) -> Result<Vec<IpcEventRecord>, IpcError> {
        self.mapping.validate_header()?;
        let last = self.mapping.i64(40)?;
        if last - self.next_sequence >= IpcLayout::EVENT_CAPACITY {
            let new_next = last - IpcLayout::EVENT_CAPACITY + 1;
            self.locally_overwritten += new_next - self.next_sequence;
            self.next_sequence = new_next;
        }
        let mut records = Vec::new();
        while self.next_sequence <= last {
            let offset = IpcLayout::EVENT_OFFSET
                + ((self.next_sequence - 1) % IpcLayout::EVENT_CAPACITY) as usize
                    * IpcLayout::EVENT_SIZE;
            let published = self.mapping.i64(offset)?;
            if published != self.next_sequence {
                break;
            }
            fence(Ordering::Acquire);
            let error_value = self.mapping.u32(offset + 24)?;
            let error = NativeErrorCode::try_from(error_value)
                .map_err(|_| IpcError::InvalidErrorCode(error_value as i32))?;
            if self.mapping.u32(offset + 100)? != 0 {
                return Err(IpcError::NonZeroReserved("event.reserved_typed_payload"));
            }
            let payload = TypedPayload::decode(
                self.mapping.u32(offset + 96)?,
                self.mapping.u64(offset + 104)?,
            )?;
            let record = IpcEventRecord {
                sequence: published,
                qpc: self.mapping.i64(offset + 8)?,
                event_type: self.mapping.u32(offset + 16)?,
                state: self.mapping.u32(offset + 20)?,
                error,
                online_frame: self.mapping.u32(offset + 28)?,
                message_sequence: self.mapping.u64(offset + 32)?,
                session_token: self.mapping.u64(offset + 40)?,
                peer_token: self.mapping.u64(offset + 48)?,
                value0: self.mapping.u64(offset + 56)?,
                value1: self.mapping.u64(offset + 64)?,
                crc32: self.mapping.u32(offset + 72)?,
                kind: self.mapping.u16(offset + 76)?,
                count: self.mapping.u16(offset + 78)?,
                operation_frame: self.mapping.u32(offset + 80)?,
                sender_slot: self.mapping.u32(offset + 84)?,
                recipient_slot: self.mapping.u32(offset + 88)?,
                port: self.mapping.u16(offset + 92)?,
                opcode: self.mapping.u16(offset + 94)?,
                payload,
                message: self.mapping.utf8(offset + 112, 128)?,
            };
            fence(Ordering::Acquire);
            if self.mapping.i64(offset)? != published {
                break;
            }
            serde_json::to_writer(&mut self.log, &record)
                .map_err(|error| std::io::Error::other(error.to_string()))?;
            self.log.write_all(b"\n")?;
            records.push(record);
            self.next_sequence += 1;
        }
        self.log.flush()?;
        self.mapping.validate_header()?;
        Ok(records)
    }
}

fn mapping_name(process_id: u32) -> Vec<u16> {
    format!("{}{process_id}\0", IpcLayout::MAPPING_PREFIX)
        .encode_utf16()
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn abi_constants_and_empty_snapshot_match_native() {
        assert_eq!(IpcLayout::MAGIC, 0x3031_5349);
        assert_eq!(IpcLayout::ABI_VERSION, 5);
        assert_eq!(IpcLayout::SHARED_SIZE, 1_967_200);
        assert_eq!(IpcLayout::EVENT_OFFSET, 1_120);
        assert_eq!(IpcLayout::EVENT_SIZE, 240);
        assert_eq!(IpcLayout::EVENT_CAPACITY, 8_192);
        assert_eq!(
            IpcLayout::MAPPING_PREFIX,
            concat!(r"Local\IsaacSync.", env!("CARGO_PKG_VERSION"), ".")
        );
        let pid = std::process::id().wrapping_add(50_000);
        let mapping = IpcMapping::create(pid).unwrap();
        let snapshot = mapping.read_snapshot().unwrap();
        assert_eq!(snapshot.runtime, RuntimeState::Empty);
        assert_eq!(snapshot.error_code, NativeErrorCode::None);
        assert_eq!(snapshot.last_dispatch_payload, TypedPayload::none());
        assert_eq!(snapshot.peer_tokens, [0; 4]);
        assert_eq!(snapshot.build_hash, "0".repeat(64));
    }

    #[test]
    fn command_ack_and_wrapped_event_ring_are_compatible() {
        let pid = std::process::id().wrapping_add(50_001);
        let mapping = IpcMapping::create(pid).unwrap();
        let ack = thread::spawn(move || {
            IpcMapping::open(pid)
                .unwrap()
                .acknowledge_next_test_command(Duration::from_secs(1))
                .unwrap();
        });
        assert_eq!(
            mapping
                .request_test_delay(250, Duration::from_secs(2))
                .unwrap(),
            TestCommandResult::Accepted
        );
        ack.join().unwrap();
        mapping
            .populate_wrapped_event_ring(IpcLayout::EVENT_CAPACITY + 1)
            .unwrap();
        let temp = tempfile::tempdir().unwrap();
        let mut session = mapping.into_session(temp.path()).unwrap();
        let events = session.drain_events().unwrap();
        assert_eq!(events.len(), IpcLayout::EVENT_CAPACITY as usize);
        assert_eq!(events[0].sequence, 2);
        assert_eq!(
            events.last().unwrap().sequence,
            IpcLayout::EVENT_CAPACITY + 1
        );
        assert_eq!(session.locally_overwritten(), 1);
    }

    #[test]
    fn snapshot_reads_nonzero_scalars_strings_and_arrays_from_fixed_offsets() {
        let pid = std::process::id().wrapping_add(50_002);
        let mapping = IpcMapping::create(pid).unwrap();
        let u32_fields = [
            (16, 6_u32),
            (20, 2),
            (24, 7),
            (28, 2),
            (32, 101),
            (36, 102),
            (180, 103),
            (184, 104),
            (188, 105),
            (192, 106),
            (196, 107),
            (200, 108),
            (204, 109),
            (208, 110),
            (212, 111),
            (832, 112),
            (836, NativeErrorCode::LuaSendArgument.value() as u32),
            (840, 114),
            (844, 3),
            (848, 115),
            (852, 116),
            (860, 117),
            (864, 4),
            (868, 1),
            (872, 2),
            (876, 15),
            (880, 7),
            (884, 3),
        ];
        for (offset, value) in u32_fields {
            mapping.region.write(offset, value.to_le_bytes()).unwrap();
        }
        mapping.region.write(856, 0x1201_u16.to_le_bytes()).unwrap();
        mapping.region.write(858, 9_u16.to_le_bytes()).unwrap();
        mapping.region.write(1_104, 2_u32.to_le_bytes()).unwrap();
        mapping
            .region
            .write(1_112, 1.5_f64.to_bits().to_le_bytes())
            .unwrap();
        let i64_fields = [
            (48, 201_i64),
            (56, 202),
            (64, 203),
            (72, 204),
            (80, 205),
            (88, 206),
            (96, 207),
            (104, 208),
            (112, 209),
            (120, 210),
            (128, 211),
            (136, 212),
            (144, 213),
            (152, 214),
            (160, 215),
            (168, 216),
            (216, 217),
            (224, 218),
            (784, 219),
            (792, 220),
            (800, 221),
            (808, 222),
            (816, 223),
            (824, 224),
            (1096, 225),
        ];
        for (offset, value) in i64_fields {
            mapping.region.write(offset, value.to_le_bytes()).unwrap();
        }
        for index in 0..32 {
            mapping.region.write(256 + index, [index as u8]).unwrap();
            mapping
                .region
                .write(288 + index, [(index + 32) as u8])
                .unwrap();
        }
        for index in 0..16 {
            mapping
                .region
                .write(320 + index, [(index + 64) as u8])
                .unwrap();
        }
        mapping.region.write(336, *b"ready\0").unwrap();
        mapping.region.write(528, *b"detail\0").unwrap();
        for index in 0..4 {
            mapping
                .region
                .write(888 + index * 8, (301_u64 + index as u64).to_le_bytes())
                .unwrap();
            mapping
                .region
                .write(920 + index * 4, (401_u32 + index as u32).to_le_bytes())
                .unwrap();
            for (base, start) in [
                (936, 501_i64),
                (968, 601),
                (1000, 701),
                (1032, 801),
                (1064, 901),
            ] {
                mapping
                    .region
                    .write(base + index * 8, (start + index as i64).to_le_bytes())
                    .unwrap();
            }
        }

        let snapshot = mapping.read_snapshot().unwrap();
        assert_eq!(snapshot.runtime, RuntimeState::Active);
        assert_eq!(snapshot.compatibility, CompatibilityState::Ready);
        assert_eq!(snapshot.error_code, NativeErrorCode::BackendMismatch);
        assert_eq!(snapshot.backend, BackendKind::Steam);
        assert_eq!((snapshot.online_frame, snapshot.flags), (101, 102));
        assert_eq!(
            [
                snapshot.channel_fd_calls,
                snapshot.channel_fd_sends,
                snapshot.channel_fd_polls,
                snapshot.channel_fd_receives
            ],
            [202, 203, 204, 205]
        );
        assert_eq!(
            [
                snapshot.packets_sent,
                snapshot.packets_received,
                snapshot.packets_rejected
            ],
            [206, 207, 208]
        );
        assert_eq!(
            [
                snapshot.batches_sent,
                snapshot.batches_received,
                snapshot.records_sent,
                snapshot.records_received
            ],
            [209, 210, 211, 212]
        );
        assert_eq!(
            (snapshot.duplicate_records, snapshot.handler_invocations),
            (213, 214)
        );
        assert_eq!(
            (snapshot.local_peer_token, snapshot.remote_peer_token),
            (215, 216)
        );
        assert_eq!(
            (snapshot.main_thread_id, snapshot.manifest_count),
            (103, 104)
        );
        assert_eq!(
            [
                snapshot.activation_frame,
                snapshot.sealed_through,
                snapshot.received_through,
                snapshot.consumed_through,
                snapshot.stall_frame
            ],
            [105, 106, 107, 108, 109]
        );
        assert_eq!(
            (snapshot.stall_retries, snapshot.stall_current_ms),
            (110, 111)
        );
        assert_eq!((snapshot.stall_total_ms, snapshot.stall_max_ms), (217, 218));
        assert_eq!(
            snapshot.build_hash,
            "000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F"
        );
        assert_eq!(
            snapshot.manifest_hash,
            "202122232425262728292A2B2C2D2E2F303132333435363738393A3B3C3D3E3F"
        );
        assert_eq!(snapshot.session_id, "404142434445464748494A4B4C4D4E4F");
        assert_eq!(
            (snapshot.status.as_str(), snapshot.error_detail.as_str()),
            ("ready", "detail")
        );
        assert_eq!(
            [
                snapshot.overwritten_events,
                snapshot.send_accepted,
                snapshot.send_rejected,
                snapshot.pending_local_records,
                snapshot.non_empty_sent,
                snapshot.non_empty_received,
                snapshot.dispatch_failures
            ],
            [201, 219, 220, 221, 222, 223, 224]
        );
        assert_eq!(
            (snapshot.last_send_target, snapshot.last_send_reject_error),
            (112, NativeErrorCode::LuaSendArgument)
        );
        assert_eq!(
            (snapshot.dispatch_guard_frame, snapshot.dispatch_guard),
            (114, DispatchGuardState::Failed)
        );
        assert_eq!(
            (snapshot.last_dispatch_frame, snapshot.last_dispatch_slot),
            (115, 116)
        );
        assert_eq!(
            (snapshot.last_dispatch_port, snapshot.last_dispatch_opcode),
            (0x1201, 9)
        );
        assert_eq!(snapshot.last_dispatch_legacy_payload, 117);
        assert_eq!(
            snapshot.last_dispatch_payload,
            TypedPayload::float64(1.5).unwrap()
        );
        assert_eq!(
            (
                snapshot.peer_count,
                snapshot.local_slot,
                snapshot.coordinator_slot
            ),
            (4, 1, 2)
        );
        assert_eq!(
            (
                snapshot.frozen_slot_mask,
                snapshot.activation_ready_mask,
                snapshot.fanout_pending_mask
            ),
            (15, 7, 3)
        );
        assert_eq!(snapshot.peer_tokens, [301, 302, 303, 304]);
        assert_eq!(snapshot.received_through_by_slot, [401, 402, 403, 404]);
        assert_eq!(snapshot.next_receive_sequence_by_slot, [501, 502, 503, 504]);
        assert_eq!(snapshot.packets_sent_by_slot, [601, 602, 603, 604]);
        assert_eq!(snapshot.packets_received_by_slot, [701, 702, 703, 704]);
        assert_eq!(snapshot.records_received_by_slot, [801, 802, 803, 804]);
        assert_eq!(snapshot.handler_invocations_by_slot, [901, 902, 903, 904]);
        assert_eq!(snapshot.fanout_retry_count, 225);
    }

    #[test]
    fn unpublished_event_slot_is_not_consumed() {
        let pid = std::process::id().wrapping_add(50_003);
        let mapping = IpcMapping::create(pid).unwrap();
        mapping.region.write(40, 1_i64.to_le_bytes()).unwrap();
        mapping
            .region
            .write(IpcLayout::EVENT_OFFSET + 16, 47_u32.to_le_bytes())
            .unwrap();
        let temp = tempfile::tempdir().unwrap();
        let mut session = mapping.into_session(temp.path()).unwrap();
        assert!(session.drain_events().unwrap().is_empty());
    }

    #[test]
    fn typed_event_serializes_the_release_json_contract() {
        let pid = std::process::id().wrapping_add(50_004);
        let mapping = IpcMapping::create(pid).unwrap();
        let offset = IpcLayout::EVENT_OFFSET;
        mapping
            .region
            .write(offset + 16, 45_u32.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 20, 6_u32.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 80, 400_u32.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 84, 1_u32.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 88, u32::MAX.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 92, 0x12ab_u16.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 94, 2_u16.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 96, 2_u32.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 104, 1.5_f64.to_bits().to_le_bytes())
            .unwrap();
        mapping.region.write(offset + 112, *b"dispatch\0").unwrap();
        mapping.region.write(offset, 1_i64.to_le_bytes()).unwrap();
        mapping.region.write(40, 1_i64.to_le_bytes()).unwrap();
        let temp = tempfile::tempdir().unwrap();
        let mut session = mapping.into_session(temp.path()).unwrap();
        let log_path = session.log_path().to_path_buf();
        let events = session.drain_events().unwrap();
        assert_eq!(events.len(), 1);
        assert_eq!(events[0].payload, TypedPayload::float64(1.5).unwrap());
        let root: serde_json::Value =
            serde_json::from_str(std::fs::read_to_string(log_path).unwrap().trim()).unwrap();
        assert_eq!(root["payloadKind"], 2);
        assert_eq!(root["payloadBits"], "3ff8000000000000");
        assert_eq!(root["payload"], 1.5);
    }

    #[test]
    fn lua_lifecycle_event_reuses_abi5_identity_fields() {
        let pid = std::process::id().wrapping_add(50_007);
        let mapping = IpcMapping::create(pid).unwrap();
        let offset = IpcLayout::EVENT_OFFSET;
        mapping
            .region
            .write(offset + 16, 25_u32.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 56, 7_u64.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 64, 0x1234_u64.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 76, 3_u16.to_le_bytes())
            .unwrap();
        mapping
            .region
            .write(offset + 78, 2_u16.to_le_bytes())
            .unwrap();
        mapping.region.write(offset, 1_i64.to_le_bytes()).unwrap();
        mapping.region.write(40, 1_i64.to_le_bytes()).unwrap();
        let temp = tempfile::tempdir().unwrap();
        let mut session = mapping.into_session(temp.path()).unwrap();
        let log_path = session.log_path().to_path_buf();
        let events = session.drain_events().unwrap();
        assert_eq!(events[0].event_type, 25);
        assert_eq!(events[0].value0, 7);
        assert_eq!(events[0].value1, 0x1234);
        assert_eq!(events[0].kind, 3);
        assert_eq!(events[0].count, 2);
        let root: serde_json::Value =
            serde_json::from_str(std::fs::read_to_string(log_path).unwrap().trim()).unwrap();
        assert_eq!(root["frameFirst"], 7);
        assert_eq!(root["packetBytes"], 0x1234);
        assert_eq!(root["messageKind"], 3);
        assert_eq!(root["recordCount"], 2);
    }

    #[test]
    fn nonzero_typed_payload_reserved_fields_are_rejected() {
        let snapshot_pid = std::process::id().wrapping_add(50_005);
        let snapshot_mapping = IpcMapping::create(snapshot_pid).unwrap();
        snapshot_mapping
            .region
            .write(1_108, 1_u32.to_le_bytes())
            .unwrap();
        assert!(matches!(
            snapshot_mapping.read_snapshot(),
            Err(IpcError::NonZeroReserved("snapshot.reserved_typed_payload"))
        ));

        let event_pid = std::process::id().wrapping_add(50_006);
        let event_mapping = IpcMapping::create(event_pid).unwrap();
        event_mapping.region.write(40, 1_i64.to_le_bytes()).unwrap();
        event_mapping
            .region
            .write(IpcLayout::EVENT_OFFSET + 100, 1_u32.to_le_bytes())
            .unwrap();
        event_mapping
            .region
            .write(IpcLayout::EVENT_OFFSET, 1_i64.to_le_bytes())
            .unwrap();
        let temp = tempfile::tempdir().unwrap();
        let mut session = event_mapping.into_session(temp.path()).unwrap();
        assert!(matches!(
            session.drain_events(),
            Err(IpcError::NonZeroReserved("event.reserved_typed_payload"))
        ));
    }
}
