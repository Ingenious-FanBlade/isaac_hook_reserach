#![deny(unsafe_op_in_unsafe_fn)]

use std::ffi::c_void;
use std::io::{Read, Write};
use std::mem::size_of;
use std::path::{Path, PathBuf};
use std::ptr;
use std::thread;
use std::time::{Duration, Instant};

use issac_online_sync_core::{
    HELPER_PROTOCOL_VERSION, HelperOperation, HelperRequest, HelperResponse,
    IMAGE_FILE_MACHINE_I386, PeInfo, RetryClass,
};
use windows::Win32::Foundation::{
    CloseHandle, FreeLibrary, HANDLE, HMODULE, WAIT_OBJECT_0, WAIT_TIMEOUT,
};
use windows::Win32::System::Diagnostics::Debug::WriteProcessMemory;
use windows::Win32::System::Diagnostics::ToolHelp::{
    CreateToolhelp32Snapshot, MODULEENTRY32W, Module32FirstW, Module32NextW, TH32CS_SNAPMODULE,
    TH32CS_SNAPMODULE32,
};
use windows::Win32::System::LibraryLoader::{
    DONT_RESOLVE_DLL_REFERENCES, GetModuleHandleW, GetProcAddress, LoadLibraryExW,
};
use windows::Win32::System::Memory::{
    MEM_COMMIT, MEM_RELEASE, MEM_RESERVE, PAGE_READWRITE, VirtualAllocEx, VirtualFreeEx,
};
use windows::Win32::System::SystemInformation::{
    IMAGE_FILE_MACHINE, IMAGE_FILE_MACHINE_I386 as WIN_IMAGE_FILE_MACHINE_I386,
};
use windows::Win32::System::Threading::{
    CreateRemoteThread, GetExitCodeThread, IsWow64Process, IsWow64Process2, OpenProcess,
    PROCESS_CREATE_THREAD, PROCESS_QUERY_INFORMATION, PROCESS_VM_OPERATION, PROCESS_VM_READ,
    PROCESS_VM_WRITE, QueryFullProcessImageNameW, WaitForSingleObject,
};
use windows::core::{BOOL, PCSTR, PCWSTR, PWSTR, w};

const TARGET_NAME: &str = "isaac-ng.exe";
const DLL_NAME: &str = "IsaacSyncV2.Native.dll";
const SHUTDOWN_EXPORT: &str = "IsaacSyncShutdown";

fn main() {
    let (exit_code, response) = std::panic::catch_unwind(run).unwrap_or_else(|_| {
        (
            4,
            HelperResponse::failure(
                "internal_panic",
                None,
                RetryClass::Manual,
                "Helper 发生内部 panic。",
            ),
        )
    });
    let json = serde_json::to_string(&response).unwrap_or_else(|_| {
        r#"{"protocol":1,"ok":false,"code":"response_serialization_failed","win32Error":null,"retry":"manual","message":"Helper 无法序列化响应。"}"#.into()
    });
    let mut stdout = std::io::stdout().lock();
    let _ = writeln!(stdout, "{json}");
    let _ = stdout.flush();
    std::process::exit(exit_code);
}

fn run() -> (i32, HelperResponse) {
    let request = match read_request() {
        Ok(request) => request,
        Err(failure) => return failure.into_response(),
    };
    if request.protocol != HELPER_PROTOCOL_VERSION {
        return Failure::protocol("protocol_mismatch", "Helper 协议版本不匹配。").into_response();
    }
    match request.operation {
        HelperOperation::SelfTest => self_test(&request),
        HelperOperation::Inject => perform(&request, true),
        HelperOperation::Unload => perform(&request, false),
    }
}

fn read_request() -> Result<HelperRequest, Failure> {
    let mut input = String::new();
    std::io::stdin()
        .read_to_string(&mut input)
        .map_err(|error| {
            Failure::protocol("stdin_read_failed", format!("读取 stdin 失败：{error}"))
        })?;
    let line = input
        .strip_suffix("\r\n")
        .or_else(|| input.strip_suffix('\n'))
        .unwrap_or(&input);
    if line.trim().is_empty() || line.contains(['\r', '\n']) {
        return Err(Failure::protocol(
            "invalid_line_count",
            "Helper stdin 必须恰好包含一行 JSON。",
        ));
    }
    serde_json::from_str(line).map_err(|error| {
        Failure::protocol("invalid_json", format!("Helper 请求 JSON 无效：{error}"))
    })
}

fn self_test(request: &HelperRequest) -> (i32, HelperResponse) {
    if request.pid != 0 || !request.dll_path.is_empty() {
        return Failure::protocol(
            "invalid_self_test_request",
            "selfTest 必须使用 pid=0 和空 dllPath。",
        )
        .into_response();
    }
    if size_of::<usize>() != 4 {
        return Failure::internal("helper_arch_mismatch", "Helper 不是 i686 进程。")
            .into_response();
    }
    (
        0,
        HelperResponse::success("self_test_passed", "Helper selfTest 通过，架构为 i686。"),
    )
}

fn perform(request: &HelperRequest, inject: bool) -> (i32, HelperResponse) {
    let dll_path = match validate_dll(&request.dll_path) {
        Ok(path) => path,
        Err(failure) => return failure.into_response(),
    };
    let process = match ProcessHandle::open_and_validate(request.pid) {
        Ok(process) => process,
        Err(failure) => return failure.into_response(),
    };
    let result = if inject {
        inject_dll(request.pid, process.0, &dll_path)
    } else {
        unload_dll(request.pid, process.0, &dll_path)
    };
    match result {
        Ok(code) => (
            0,
            HelperResponse::success(
                code,
                if inject {
                    "Native DLL 已完成 LoadLibraryW。"
                } else {
                    "Native DLL 已完成安全卸载。"
                },
            ),
        ),
        Err(failure) => failure.into_response(),
    }
}

fn validate_dll(raw_path: &str) -> Result<PathBuf, Failure> {
    if raw_path.is_empty() {
        return Err(Failure::automatic("dll_path_empty", "dllPath 不能为空。"));
    }
    let path = Path::new(raw_path);
    if !path.is_absolute() {
        return Err(Failure::automatic(
            "dll_path_not_absolute",
            "dllPath 必须是绝对路径。",
        ));
    }
    let canonical = path.canonicalize().map_err(|error| {
        Failure::automatic("dll_not_found", format!("找不到 Native DLL：{error}"))
    })?;
    if !canonical
        .file_name()
        .and_then(|value| value.to_str())
        .is_some_and(|name| name.eq_ignore_ascii_case(DLL_NAME))
    {
        return Err(Failure::automatic(
            "dll_name_mismatch",
            format!("DLL 文件名必须为 {DLL_NAME}。"),
        ));
    }
    let pe = PeInfo::read(&canonical)
        .map_err(|error| Failure::automatic("dll_invalid_pe", error.to_string()))?;
    if pe.machine != IMAGE_FILE_MACHINE_I386 || !pe.is_dll {
        return Err(Failure::automatic(
            "dll_arch_mismatch",
            "Native DLL 必须是 x86 PE DLL。",
        ));
    }
    if !pe.has_export(SHUTDOWN_EXPORT) {
        return Err(Failure::automatic(
            "shutdown_export_missing",
            "Native DLL 缺少 IsaacSyncShutdown 导出。",
        ));
    }
    Ok(canonical)
}

fn inject_dll(pid: u32, process: HANDLE, dll_path: &Path) -> Result<&'static str, Failure> {
    if find_remote_module(pid, DLL_NAME)?.is_some() {
        return Err(Failure::manual(
            "module_already_loaded",
            "目标进程已经加载 Native DLL。",
        ));
    }
    let remote_load_library = resolve_remote_kernel_export(pid, "LoadLibraryW")?;
    let wide_path = wide_null(dll_path.as_os_str());
    let bytes =
        unsafe { std::slice::from_raw_parts(wide_path.as_ptr().cast::<u8>(), wide_path.len() * 2) };
    let remote_path = unsafe {
        VirtualAllocEx(
            process,
            None,
            bytes.len(),
            MEM_COMMIT | MEM_RESERVE,
            PAGE_READWRITE,
        )
    };
    if remote_path.is_null() {
        return Err(Failure::last_error(
            "remote_alloc_failed",
            RetryClass::Automatic,
            1,
            "VirtualAllocEx 失败。",
        ));
    }
    let mut keep_allocation = false;
    let result = (|| {
        let mut written = 0_usize;
        unsafe {
            WriteProcessMemory(
                process,
                remote_path,
                bytes.as_ptr().cast(),
                bytes.len(),
                Some(&mut written),
            )
        }
        .map_err(|error| {
            Failure::from_windows(
                "remote_write_failed",
                RetryClass::Automatic,
                1,
                "WriteProcessMemory 失败。",
                error,
            )
        })?;
        if written != bytes.len() {
            return Err(Failure::automatic(
                "remote_write_short",
                "WriteProcessMemory 未写入完整 DLL 路径。",
            ));
        }
        match run_remote_thread(process, remote_load_library, remote_path, 10_000) {
            Ok(0) => Err(Failure::manual(
                "load_library_failed",
                "目标进程中的 LoadLibraryW 返回 NULL。",
            )),
            Ok(_) => Ok("injected"),
            Err(failure) => {
                keep_allocation = failure.exit_code == 3;
                Err(failure)
            }
        }
    })();
    if !keep_allocation
        && let Err(error) = unsafe { VirtualFreeEx(process, remote_path, 0, MEM_RELEASE) }
        && result.is_ok()
    {
        return Err(Failure::from_windows(
            "remote_free_failed",
            RetryClass::Manual,
            3,
            "远端 DLL 路径内存无法释放。",
            error,
        ));
    }
    result
}

fn unload_dll(pid: u32, process: HANDLE, dll_path: &Path) -> Result<&'static str, Failure> {
    let Some(remote_module) = find_remote_module(pid, DLL_NAME)? else {
        return Err(Failure::manual(
            "module_not_loaded",
            "目标进程没有加载 Native DLL。",
        ));
    };
    let remote_path = remote_module.path.canonicalize().map_err(|error| {
        Failure::manual(
            "module_path_unavailable",
            format!("无法验证远端 Native DLL 路径：{error}"),
        )
    })?;
    if !remote_path
        .to_string_lossy()
        .eq_ignore_ascii_case(&dll_path.to_string_lossy())
    {
        return Err(Failure::manual(
            "module_path_mismatch",
            "远端 Native DLL 路径与卸载请求不一致。",
        ));
    }
    let local_path = wide_null(dll_path.as_os_str());
    let local_module = unsafe {
        LoadLibraryExW(
            PCWSTR(local_path.as_ptr()),
            None,
            DONT_RESOLVE_DLL_REFERENCES,
        )
    }
    .map_err(|error| {
        Failure::from_windows(
            "local_dll_load_failed",
            RetryClass::Manual,
            1,
            "无法加载本地 DLL 以解析 shutdown RVA。",
            error,
        )
    })?;
    let local_module_guard = ModuleHandle(local_module);
    let local_export = unsafe {
        GetProcAddress(
            local_module_guard.0,
            PCSTR(c"IsaacSyncShutdown".as_ptr().cast()),
        )
    }
    .ok_or_else(|| {
        Failure::manual(
            "shutdown_export_missing",
            "Native DLL 缺少 IsaacSyncShutdown 导出。",
        )
    })?;
    let export_address = local_export as *const () as usize;
    let local_base = local_module_guard.0.0 as usize;
    let remote_export = remote_module
        .base
        .saturating_add(export_address - local_base);
    let result = run_remote_thread(process, remote_export, ptr::null_mut(), 12_000)?;
    if result != 0 {
        return Err(Failure::manual(
            "shutdown_rejected",
            format!("IsaacSyncShutdown 返回 {result}。"),
        ));
    }
    let deadline = Instant::now() + Duration::from_secs(5);
    while Instant::now() < deadline {
        if find_remote_module(pid, DLL_NAME)?.is_none() {
            return Ok("unloaded");
        }
        thread::sleep(Duration::from_millis(25));
    }
    Err(Failure::uncertain(
        "module_unload_timeout",
        None,
        "shutdown 返回成功，但远端模块在 5 秒后仍存在。",
    ))
}

fn run_remote_thread(
    process: HANDLE,
    start_address: usize,
    parameter: *mut c_void,
    timeout_ms: u32,
) -> Result<u32, Failure> {
    let start = unsafe {
        std::mem::transmute::<usize, unsafe extern "system" fn(*mut c_void) -> u32>(start_address)
    };
    let thread_handle = unsafe {
        CreateRemoteThread(
            process,
            None,
            0,
            Some(start),
            (!parameter.is_null()).then_some(parameter.cast_const()),
            0,
            None,
        )
    }
    .map_err(|error| {
        Failure::from_windows(
            "remote_thread_create_failed",
            RetryClass::Automatic,
            1,
            "CreateRemoteThread 失败。",
            error,
        )
    })?;
    let thread = ProcessHandle(thread_handle);
    let wait = unsafe { WaitForSingleObject(thread.0, timeout_ms) };
    if wait == WAIT_TIMEOUT {
        return Err(Failure::uncertain(
            "remote_thread_timeout",
            Some(WAIT_TIMEOUT.0),
            "等待目标进程中的远端线程超时。",
        ));
    }
    if wait != WAIT_OBJECT_0 {
        return Err(Failure::uncertain(
            "remote_thread_wait_failed",
            Some(windows::core::Error::from_win32().code().0 as u32),
            "等待远端线程失败，结果不确定。",
        ));
    }
    let mut exit_code = 0_u32;
    unsafe { GetExitCodeThread(thread.0, &mut exit_code) }.map_err(|error| {
        Failure::from_windows(
            "remote_thread_exit_failed",
            RetryClass::Manual,
            3,
            "无法读取远端线程退出码。",
            error,
        )
    })?;
    Ok(exit_code)
}

fn resolve_remote_kernel_export(pid: u32, export_name: &str) -> Result<usize, Failure> {
    let local_module = unsafe { GetModuleHandleW(w!("kernel32.dll")) }.map_err(|error| {
        Failure::from_windows(
            "kernel32_local_missing",
            RetryClass::Automatic,
            1,
            "无法解析本地 kernel32.dll。",
            error,
        )
    })?;
    let export_bytes = std::ffi::CString::new(export_name).unwrap();
    let local_export = unsafe { GetProcAddress(local_module, PCSTR(export_bytes.as_ptr().cast())) }
        .ok_or_else(|| Failure::automatic("kernel_export_missing", "kernel32 导出不存在。"))?;
    let remote_module = find_remote_module(pid, "kernel32.dll")?.ok_or_else(|| {
        Failure::automatic("remote_kernel32_missing", "远端 kernel32.dll 不存在。")
    })?;
    Ok(remote_module.base + local_export as *const () as usize - local_module.0 as usize)
}

struct RemoteModule {
    base: usize,
    path: PathBuf,
}

fn find_remote_module(pid: u32, module_name: &str) -> Result<Option<RemoteModule>, Failure> {
    let snapshot =
        unsafe { CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid) }.map_err(
            |error| {
                Failure::from_windows(
                    "module_snapshot_failed",
                    RetryClass::Automatic,
                    1,
                    "CreateToolhelp32Snapshot 失败。",
                    error,
                )
            },
        )?;
    let snapshot = ProcessHandle(snapshot);
    let mut entry = MODULEENTRY32W {
        dwSize: size_of::<MODULEENTRY32W>() as u32,
        ..Default::default()
    };
    if unsafe { Module32FirstW(snapshot.0, &mut entry) }.is_err() {
        return Ok(None);
    }
    loop {
        let name = utf16_array(&entry.szModule);
        if name.eq_ignore_ascii_case(module_name) {
            return Ok(Some(RemoteModule {
                base: entry.modBaseAddr as usize,
                path: PathBuf::from(utf16_array(&entry.szExePath)),
            }));
        }
        if unsafe { Module32NextW(snapshot.0, &mut entry) }.is_err() {
            break;
        }
    }
    Ok(None)
}

struct ProcessHandle(HANDLE);

impl ProcessHandle {
    fn open_and_validate(pid: u32) -> Result<Self, Failure> {
        let rights = PROCESS_QUERY_INFORMATION
            | PROCESS_CREATE_THREAD
            | PROCESS_VM_OPERATION
            | PROCESS_VM_WRITE
            | PROCESS_VM_READ;
        let handle = unsafe { OpenProcess(rights, false, pid) }.map_err(|error| {
            Failure::from_windows(
                "open_process_failed",
                RetryClass::Automatic,
                1,
                "OpenProcess 失败；请确保权限级别一致。",
                error,
            )
        })?;
        let process = Self(handle);
        let image = process.image_path()?;
        if !image
            .file_name()
            .and_then(|value| value.to_str())
            .is_some_and(|name| name.eq_ignore_ascii_case(TARGET_NAME))
        {
            return Err(Failure::automatic(
                "target_name_mismatch",
                "PID 不属于 isaac-ng.exe。",
            ));
        }
        if !process.is_x86()? {
            return Err(Failure::automatic(
                "target_arch_mismatch",
                "目标进程不是 x86。",
            ));
        }
        Ok(process)
    }

    fn image_path(&self) -> Result<PathBuf, Failure> {
        let mut buffer = vec![0_u16; 32_768];
        let mut length = buffer.len() as u32;
        unsafe {
            QueryFullProcessImageNameW(
                self.0,
                Default::default(),
                PWSTR(buffer.as_mut_ptr()),
                &mut length,
            )
        }
        .map_err(|error| {
            Failure::from_windows(
                "target_path_failed",
                RetryClass::Automatic,
                1,
                "QueryFullProcessImageNameW 失败。",
                error,
            )
        })?;
        Ok(PathBuf::from(String::from_utf16_lossy(
            &buffer[..length as usize],
        )))
    }

    fn is_x86(&self) -> Result<bool, Failure> {
        let mut process_machine = IMAGE_FILE_MACHINE::default();
        let mut native_machine = IMAGE_FILE_MACHINE::default();
        match unsafe { IsWow64Process2(self.0, &mut process_machine, Some(&mut native_machine)) } {
            Ok(()) => Ok(process_machine == WIN_IMAGE_FILE_MACHINE_I386
                || (process_machine.0 == 0 && native_machine == WIN_IMAGE_FILE_MACHINE_I386)),
            Err(_) => {
                let mut wow64 = BOOL::default();
                unsafe { IsWow64Process(self.0, &mut wow64) }.map_err(|error| {
                    Failure::from_windows(
                        "target_arch_query_failed",
                        RetryClass::Automatic,
                        1,
                        "IsWow64Process 失败。",
                        error,
                    )
                })?;
                Ok(wow64.as_bool() || size_of::<usize>() == 4)
            }
        }
    }
}

impl Drop for ProcessHandle {
    fn drop(&mut self) {
        let _ = unsafe { CloseHandle(self.0) };
    }
}

struct ModuleHandle(HMODULE);

impl Drop for ModuleHandle {
    fn drop(&mut self) {
        let _ = unsafe { FreeLibrary(self.0) };
    }
}

struct Failure {
    code: &'static str,
    win32_error: Option<u32>,
    retry: RetryClass,
    message: String,
    exit_code: i32,
}

impl Failure {
    fn automatic(code: &'static str, message: impl Into<String>) -> Self {
        Self {
            code,
            win32_error: None,
            retry: RetryClass::Automatic,
            message: message.into(),
            exit_code: 1,
        }
    }

    fn manual(code: &'static str, message: impl Into<String>) -> Self {
        Self {
            code,
            win32_error: None,
            retry: RetryClass::Manual,
            message: message.into(),
            exit_code: 1,
        }
    }

    fn uncertain(code: &'static str, win32_error: Option<u32>, message: impl Into<String>) -> Self {
        Self {
            code,
            win32_error,
            retry: RetryClass::Manual,
            message: message.into(),
            exit_code: 3,
        }
    }

    fn protocol(code: &'static str, message: impl Into<String>) -> Self {
        Self {
            code,
            win32_error: None,
            retry: RetryClass::Manual,
            message: message.into(),
            exit_code: 2,
        }
    }

    fn internal(code: &'static str, message: impl Into<String>) -> Self {
        Self {
            code,
            win32_error: None,
            retry: RetryClass::Manual,
            message: message.into(),
            exit_code: 4,
        }
    }

    fn last_error(
        code: &'static str,
        retry: RetryClass,
        exit_code: i32,
        message: impl Into<String>,
    ) -> Self {
        let error = windows::core::Error::from_win32();
        Self::from_windows(code, retry, exit_code, message, error)
    }

    fn from_windows(
        code: &'static str,
        retry: RetryClass,
        exit_code: i32,
        message: impl Into<String>,
        error: windows::core::Error,
    ) -> Self {
        Self {
            code,
            win32_error: Some(error.code().0 as u32),
            retry,
            message: format!("{}（{}）", message.into(), error.message()),
            exit_code,
        }
    }

    fn into_response(self) -> (i32, HelperResponse) {
        (
            self.exit_code,
            HelperResponse::failure(self.code, self.win32_error, self.retry, self.message),
        )
    }
}

fn wide_null(value: &std::ffi::OsStr) -> Vec<u16> {
    use std::os::windows::ffi::OsStrExt;
    value.encode_wide().chain(std::iter::once(0)).collect()
}

fn utf16_array(value: &[u16]) -> String {
    let length = value
        .iter()
        .position(|item| *item == 0)
        .unwrap_or(value.len());
    String::from_utf16_lossy(&value[..length])
}
