use std::collections::{HashMap, HashSet};
use std::fs::{File, OpenOptions};
use std::io::{BufWriter, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, mpsc};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use anyhow::{Context, Result};
use chrono::Local;
use issac_online_sync_core::{
    HelperOperation, HelperRequest, IpcEventRecord, IpcMapping, IpcSession, IpcSnapshot,
    ProcessKey, RetryClass, RuntimeState, retry_delay,
};

use crate::{helper_client, win32};

const DLL_NAME: &str = "IsaacSync.Native.dll";

#[derive(Clone, Debug)]
pub struct TargetView {
    pub key: ProcessKey,
    pub state: String,
    pub detail: String,
    pub snapshot: Option<IpcSnapshot>,
    pub events: Vec<IpcEventRecord>,
    pub loaded_dll_path: Option<PathBuf>,
}

#[derive(Clone, Debug)]
pub struct ModelSnapshot {
    pub targets: Vec<TargetView>,
    pub scan_summary: String,
}

struct SharedModel {
    targets: Vec<TargetView>,
    scan_summary: String,
    notifications: Vec<ProcessKey>,
}

#[derive(Clone)]
pub struct Supervisor {
    model: Arc<Mutex<SharedModel>>,
    commands: mpsc::Sender<Command>,
    stopping: Arc<AtomicBool>,
    paused: Arc<AtomicBool>,
    logs: PathBuf,
    handle: Arc<Mutex<Option<JoinHandle<()>>>>,
}

enum Command {
    Unload(ProcessKey),
    Resume(ProcessKey),
    Shutdown,
}

struct RuntimeTarget {
    view: TargetView,
    task_id: u64,
    busy: bool,
    failures: u32,
    retry: Option<RetryClass>,
    retry_at: Option<Instant>,
    suppressed: bool,
    session: Option<IpcSession>,
    lease: Option<IpcMapping>,
}

enum WorkerResult {
    Attach {
        key: ProcessKey,
        task_id: u64,
        result: Result<AttachSuccess, AttachFailure>,
    },
    Unload {
        key: ProcessKey,
        task_id: u64,
        response: issac_online_sync_core::HelperResponse,
    },
}

struct AttachSuccess {
    session: IpcSession,
    loaded_dll_path: PathBuf,
    newly_injected: bool,
}

struct AttachFailure {
    response: issac_online_sync_core::HelperResponse,
    lease: Option<IpcMapping>,
}

impl Supervisor {
    pub fn start() -> Result<Self> {
        let executable = std::env::current_exe().context("无法定位主程序")?;
        let root = executable
            .parent()
            .context("主程序没有父目录")?
            .to_path_buf();
        let logs = root.join("logs");
        std::fs::create_dir_all(&logs)?;
        let diagnostic_log = logs.join(format!(
            "issac-online-sync-{}.log",
            Local::now().format("%Y%m%d-%H%M%S-%3f")
        ));
        let dll_path = root.join(DLL_NAME);
        let model = Arc::new(Mutex::new(SharedModel {
            targets: Vec::new(),
            scan_summary: "正在开始首次扫描…".into(),
            notifications: Vec::new(),
        }));
        let (command_tx, command_rx) = mpsc::channel();
        let stopping = Arc::new(AtomicBool::new(false));
        let paused = Arc::new(AtomicBool::new(false));
        let thread_model = Arc::clone(&model);
        let thread_stopping = Arc::clone(&stopping);
        let thread_paused = Arc::clone(&paused);
        let thread_logs = logs.clone();
        let handle = thread::Builder::new()
            .name("issac-online-sync-supervisor".into())
            .spawn(move || {
                manager_loop(
                    thread_model,
                    command_rx,
                    thread_stopping,
                    thread_paused,
                    dll_path,
                    thread_logs,
                    diagnostic_log,
                );
            })?;
        Ok(Self {
            model,
            commands: command_tx,
            stopping,
            paused,
            logs,
            handle: Arc::new(Mutex::new(Some(handle))),
        })
    }

    pub fn snapshot(&self) -> ModelSnapshot {
        let model = self.model.lock().unwrap();
        ModelSnapshot {
            targets: model.targets.clone(),
            scan_summary: model.scan_summary.clone(),
        }
    }

    pub fn unload(&self, key: ProcessKey) {
        let _ = self.commands.send(Command::Unload(key));
    }

    pub fn resume(&self, key: ProcessKey) {
        let _ = self.commands.send(Command::Resume(key));
    }

    pub fn take_notifications(&self) -> Vec<ProcessKey> {
        std::mem::take(&mut self.model.lock().unwrap().notifications)
    }

    pub fn loaded_target_count(&self) -> usize {
        self.model
            .lock()
            .unwrap()
            .targets
            .iter()
            .filter(|target| {
                target.loaded_dll_path.is_some()
                    || win32::loaded_module_path(target.key.pid, DLL_NAME)
                        .ok()
                        .flatten()
                        .is_some()
            })
            .count()
    }

    pub fn logs_directory(&self) -> PathBuf {
        self.logs.clone()
    }

    pub fn set_paused(&self, paused: bool) {
        self.paused.store(paused, Ordering::SeqCst);
    }

    pub fn shutdown(&self, timeout: Duration) {
        if self.stopping.swap(true, Ordering::SeqCst) {
            return;
        }
        let _ = self.commands.send(Command::Shutdown);
        let deadline = Instant::now() + timeout;
        while Instant::now() < deadline {
            if self
                .handle
                .lock()
                .unwrap()
                .as_ref()
                .is_none_or(JoinHandle::is_finished)
            {
                break;
            }
            thread::sleep(Duration::from_millis(20));
        }
        let mut handle = self.handle.lock().unwrap();
        if handle.as_ref().is_some_and(JoinHandle::is_finished) {
            let _ = handle.take().unwrap().join();
        }
    }
}

fn manager_loop(
    model: Arc<Mutex<SharedModel>>,
    commands: mpsc::Receiver<Command>,
    stopping: Arc<AtomicBool>,
    paused: Arc<AtomicBool>,
    dll_path: PathBuf,
    logs: PathBuf,
    diagnostic_path: PathBuf,
) {
    let mut diagnostic = DiagnosticLog::open(&diagnostic_path).ok();
    log(&mut diagnostic, "supervisor started");
    let (worker_tx, worker_rx) = mpsc::channel();
    let mut targets = HashMap::<ProcessKey, RuntimeTarget>::new();
    let mut next_scan = Instant::now();
    let mut next_poll = Instant::now();
    loop {
        while let Ok(command) = commands.try_recv() {
            match command {
                Command::Shutdown => {
                    stopping.store(true, Ordering::SeqCst);
                }
                Command::Resume(key) => {
                    if let Some(target) = targets.get_mut(&key) {
                        target.suppressed = false;
                        target.failures = 0;
                        target.retry = Some(RetryClass::Automatic);
                        target.retry_at = Some(Instant::now());
                        target.view.state = "Discovered".into();
                        target.view.detail = "已恢复自动注入".into();
                    }
                }
                Command::Unload(key) => {
                    if let Some(target) = targets.get_mut(&key)
                        && !target.busy
                        && target.view.loaded_dll_path.is_some()
                    {
                        target.task_id = target.task_id.saturating_add(1);
                        let task_id = target.task_id;
                        let request = HelperRequest {
                            protocol: 1,
                            operation: HelperOperation::Unload,
                            pid: key.pid,
                            dll_path: target
                                .view
                                .loaded_dll_path
                                .as_ref()
                                .unwrap()
                                .to_string_lossy()
                                .into_owned(),
                        };
                        target.busy = true;
                        target.view.state = "Unloading".into();
                        let sender = worker_tx.clone();
                        thread::spawn(move || {
                            let response =
                                helper_client::invoke(&request).unwrap_or_else(|error| {
                                    helper_client::protocol_failure(error.to_string())
                                });
                            let _ = sender.send(WorkerResult::Unload {
                                key,
                                task_id,
                                response,
                            });
                        });
                    }
                }
            }
        }
        if stopping.load(Ordering::SeqCst) {
            let deadline = Instant::now() + Duration::from_millis(2500);
            while targets.values().any(|target| target.busy) && Instant::now() < deadline {
                if let Ok(result) = worker_rx.recv_timeout(Duration::from_millis(25)) {
                    apply_worker_result(result, &mut targets, &model, &mut diagnostic);
                }
            }
            break;
        }

        while let Ok(result) = worker_rx.try_recv() {
            apply_worker_result(result, &mut targets, &model, &mut diagnostic);
        }

        if paused.load(Ordering::SeqCst) {
            publish(&model, &targets);
            thread::sleep(Duration::from_millis(15));
            continue;
        }

        let now = Instant::now();
        if now >= next_scan {
            let scan_started = Instant::now();
            let discovered = win32::discover_targets();
            match discovered {
                Ok(discovered) => {
                    let live = discovered
                        .iter()
                        .map(|item| item.key)
                        .collect::<HashSet<_>>();
                    targets.retain(|key, _| live.contains(key));
                    for process in discovered {
                        targets.entry(process.key).or_insert_with(|| RuntimeTarget {
                            view: TargetView {
                                key: process.key,
                                state: "Discovered".into(),
                                detail: "等待模块查询".into(),
                                snapshot: None,
                                events: Vec::new(),
                                loaded_dll_path: None,
                            },
                            task_id: 0,
                            busy: false,
                            failures: 0,
                            retry: Some(RetryClass::Automatic),
                            retry_at: Some(Instant::now()),
                            suppressed: false,
                            session: None,
                            lease: None,
                        });
                    }
                    let elapsed = scan_started.elapsed();
                    model.lock().unwrap().scan_summary = format!(
                        "最近扫描：{} 个目标，耗时 {} ms，下一轮按 1 秒节拍触发",
                        targets.len(),
                        elapsed.as_millis()
                    );
                }
                Err(error) => {
                    model.lock().unwrap().scan_summary = format!("扫描失败：{error:#}");
                }
            }
            next_scan += Duration::from_secs(1);
            while next_scan <= Instant::now() {
                next_scan += Duration::from_secs(1);
            }
        }

        for target in targets.values_mut() {
            if !target.busy
                && !target.suppressed
                && target.session.is_none()
                && target
                    .retry_at
                    .is_some_and(|retry_at| Instant::now() >= retry_at)
            {
                target.task_id = target.task_id.saturating_add(1);
                let task_id = target.task_id;
                let key = target.view.key;
                let dll = dll_path.clone();
                let logs = logs.clone();
                let sender = worker_tx.clone();
                target.busy = true;
                target.retry_at = None;
                target.view.state = "Injecting".into();
                target.view.detail = "模块查询 / IPC 重连 / Helper 注入".into();
                thread::spawn(move || {
                    let result = attach_target(key, &dll, &logs);
                    let _ = sender.send(WorkerResult::Attach {
                        key,
                        task_id,
                        result,
                    });
                });
            }
        }

        if now >= next_poll {
            for target in targets.values_mut() {
                if let Some(session) = target.session.as_mut() {
                    match session.read_snapshot() {
                        Ok(snapshot) => target.view.snapshot = Some(snapshot),
                        Err(error) => {
                            target.view.detail = format!("读取 snapshot 失败：{error}");
                        }
                    }
                    match session.drain_events() {
                        Ok(events) => {
                            target.view.events.extend(events);
                            if target.view.events.len() > 100 {
                                target.view.events.drain(..target.view.events.len() - 100);
                            }
                        }
                        Err(error) => target.view.detail = format!("排空事件失败：{error}"),
                    }
                }
            }
            next_poll += Duration::from_millis(250);
            while next_poll <= Instant::now() {
                next_poll += Duration::from_millis(250);
            }
        }
        publish(&model, &targets);
        thread::sleep(Duration::from_millis(15));
    }
    log(
        &mut diagnostic,
        "supervisor stopped without unloading target DLLs",
    );
    publish(&model, &targets);
}

fn attach_target(
    key: ProcessKey,
    dll_path: &Path,
    logs: &Path,
) -> Result<AttachSuccess, AttachFailure> {
    let loaded = win32::loaded_module_path(key.pid, DLL_NAME).map_err(|error| AttachFailure {
        response: issac_online_sync_core::HelperResponse::failure(
            "module_query_failed",
            None,
            RetryClass::Automatic,
            error.to_string(),
        ),
        lease: None,
    })?;
    if let Some(loaded_path) = loaded {
        let session = IpcSession::open(key.pid, logs).map_err(|error| AttachFailure {
            response: issac_online_sync_core::HelperResponse::failure(
                "ipc_reconnect_failed",
                None,
                RetryClass::Manual,
                error.to_string(),
            ),
            lease: None,
        })?;
        return Ok(AttachSuccess {
            session,
            loaded_dll_path: loaded_path,
            newly_injected: false,
        });
    }
    let mapping = IpcMapping::create(key.pid).map_err(|error| AttachFailure {
        response: issac_online_sync_core::HelperResponse::failure(
            "mapping_create_failed",
            None,
            RetryClass::Automatic,
            error.to_string(),
        ),
        lease: None,
    })?;
    let request = HelperRequest {
        protocol: 1,
        operation: HelperOperation::Inject,
        pid: key.pid,
        dll_path: dll_path.to_string_lossy().into_owned(),
    };
    let response = helper_client::invoke(&request)
        .unwrap_or_else(|error| helper_client::protocol_failure(error.to_string()));
    if !response.ok {
        let retain = response.retry == RetryClass::Manual
            && matches!(
                response.code.as_str(),
                "remote_thread_timeout" | "remote_thread_wait_failed" | "remote_thread_exit_failed"
            );
        return Err(AttachFailure {
            response,
            lease: retain.then_some(mapping),
        });
    }
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        match mapping.read_snapshot() {
            Ok(snapshot)
                if !matches!(
                    snapshot.runtime,
                    RuntimeState::Empty | RuntimeState::Initializing
                ) =>
            {
                return mapping
                    .into_session(logs)
                    .map(|session| AttachSuccess {
                        session,
                        loaded_dll_path: dll_path.to_path_buf(),
                        newly_injected: true,
                    })
                    .map_err(|error| AttachFailure {
                        response: issac_online_sync_core::HelperResponse::failure(
                            "session_log_failed",
                            None,
                            RetryClass::Manual,
                            error.to_string(),
                        ),
                        lease: None,
                    });
            }
            Ok(_) => thread::sleep(Duration::from_millis(25)),
            Err(error) => {
                return Err(AttachFailure {
                    response: issac_online_sync_core::HelperResponse::failure(
                        "ipc_abi_invalid",
                        None,
                        RetryClass::Manual,
                        error.to_string(),
                    ),
                    lease: Some(mapping),
                });
            }
        }
    }
    Err(AttachFailure {
        response: issac_online_sync_core::HelperResponse::failure(
            "initialization_timeout",
            None,
            RetryClass::Manual,
            "Native DLL 在 10 秒内没有发布可连接状态。",
        ),
        lease: Some(mapping),
    })
}

fn apply_worker_result(
    result: WorkerResult,
    targets: &mut HashMap<ProcessKey, RuntimeTarget>,
    model: &Arc<Mutex<SharedModel>>,
    diagnostic: &mut Option<DiagnosticLog>,
) {
    match result {
        WorkerResult::Attach {
            key,
            task_id,
            result,
        } => {
            let Some(target) = targets
                .get_mut(&key)
                .filter(|target| target.task_id == task_id)
            else {
                return;
            };
            target.busy = false;
            match result {
                Ok(success) => {
                    target.session = Some(success.session);
                    target.lease = None;
                    target.failures = 0;
                    target.retry = None;
                    target.view.state = "Attached".into();
                    target.view.detail = if success.newly_injected {
                        "自动注入完成".into()
                    } else {
                        "已重连现有 IPC".into()
                    };
                    target.view.loaded_dll_path = Some(success.loaded_dll_path);
                    if success.newly_injected {
                        model.lock().unwrap().notifications.push(key);
                    }
                    log(diagnostic, &format!("pid {} attached", key.pid));
                }
                Err(failure) => {
                    target.failures = target.failures.saturating_add(1);
                    target.retry = Some(failure.response.retry);
                    target.retry_at = (failure.response.retry == RetryClass::Automatic)
                        .then(|| Instant::now() + retry_delay(target.failures));
                    target.lease = failure.lease;
                    target.view.state = match failure.response.retry {
                        RetryClass::Automatic => "RetryWaiting",
                        RetryClass::Manual => "ManualRetry",
                    }
                    .into();
                    target.view.detail = format!(
                        "{}: {}{}",
                        failure.response.code,
                        failure.response.message,
                        failure
                            .response
                            .win32_error
                            .map(|code| format!(" (Win32 {code})"))
                            .unwrap_or_default()
                    );
                    log(
                        diagnostic,
                        &format!("pid {} attach failed: {}", key.pid, target.view.detail),
                    );
                }
            }
        }
        WorkerResult::Unload {
            key,
            task_id,
            response,
        } => {
            let Some(target) = targets
                .get_mut(&key)
                .filter(|target| target.task_id == task_id)
            else {
                return;
            };
            target.busy = false;
            if response.ok {
                target.session = None;
                target.lease = None;
                target.suppressed = true;
                target.retry = None;
                target.retry_at = None;
                target.view.state = "Suppressed".into();
                target.view.detail = "安全卸载完成；自动注入已抑制".into();
                target.view.loaded_dll_path = None;
            } else {
                target.view.state = "ManualRetry".into();
                target.view.detail = format!("{}: {}", response.code, response.message);
            }
            log(
                diagnostic,
                &format!("pid {} unload: {}", key.pid, target.view.detail),
            );
        }
    }
}

fn publish(model: &Arc<Mutex<SharedModel>>, targets: &HashMap<ProcessKey, RuntimeTarget>) {
    let mut views = targets
        .values()
        .map(|target| target.view.clone())
        .collect::<Vec<_>>();
    views.sort_by_key(|target| (target.key.creation_time_100ns, target.key.pid));
    let mut model = model.lock().unwrap();
    model.targets = views;
}

struct DiagnosticLog(BufWriter<File>);

impl DiagnosticLog {
    fn open(path: &Path) -> std::io::Result<Self> {
        OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(path)
            .map(|file| Self(BufWriter::new(file)))
    }
}

fn log(log: &mut Option<DiagnosticLog>, message: &str) {
    if let Some(log) = log {
        let _ = writeln!(log.0, "{} {message}", Local::now().to_rfc3339());
        let _ = log.0.flush();
    }
}
