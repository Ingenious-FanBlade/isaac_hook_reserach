use std::mem::size_of;
use std::path::PathBuf;

use anyhow::{Context, Result, bail};
use issac_online_sync_core::{DiscoveredProcess, ProcessKey};
use windows::Win32::Foundation::{
    CloseHandle, ERROR_ALREADY_EXISTS, FILETIME, GetLastError, HANDLE, HWND,
};
use windows::Win32::System::Console::{ATTACH_PARENT_PROCESS, AttachConsole};
use windows::Win32::System::Diagnostics::ToolHelp::{
    CreateToolhelp32Snapshot, MODULEENTRY32W, Module32FirstW, Module32NextW, PROCESSENTRY32W,
    Process32FirstW, Process32NextW, TH32CS_SNAPMODULE, TH32CS_SNAPMODULE32, TH32CS_SNAPPROCESS,
};
use windows::Win32::System::SystemInformation::{IMAGE_FILE_MACHINE, IMAGE_FILE_MACHINE_I386};
use windows::Win32::System::Threading::{
    CreateMutexW, GetProcessTimes, IsWow64Process, IsWow64Process2, OpenProcess,
    PROCESS_QUERY_LIMITED_INFORMATION, QueryFullProcessImageNameW,
};
use windows::Win32::UI::WindowsAndMessaging::{
    IsIconic, IsWindowVisible, MB_ICONINFORMATION, MB_ICONWARNING, MB_OK, MB_YESNO, MessageBoxW,
    SW_RESTORE, SetForegroundWindow, ShowWindow,
};
use windows::core::{BOOL, PCWSTR, PWSTR, w};

const TARGET_NAME: &str = "isaac-ng.exe";

pub struct OwnedHandle(HANDLE);

unsafe impl Send for OwnedHandle {}

impl Drop for OwnedHandle {
    fn drop(&mut self) {
        let _ = unsafe { CloseHandle(self.0) };
    }
}

pub fn acquire_single_instance() -> Result<Option<OwnedHandle>> {
    let handle = unsafe { CreateMutexW(None, true, w!("Local\\IssacOnlineSync.Gui")) }
        .context("无法创建单实例互斥量")?;
    if unsafe { GetLastError() } == ERROR_ALREADY_EXISTS {
        let _ = unsafe {
            MessageBoxW(
                None,
                w!("IssacOnlineSync 已经在运行。"),
                w!("IssacOnlineSync"),
                MB_OK | MB_ICONINFORMATION,
            )
        };
        let _ = unsafe { CloseHandle(handle) };
        Ok(None)
    } else {
        Ok(Some(OwnedHandle(handle)))
    }
}

pub fn attach_parent_console() {
    let _ = unsafe { AttachConsole(ATTACH_PARENT_PROCESS) };
}

pub fn discover_targets() -> Result<Vec<DiscoveredProcess>> {
    let snapshot =
        unsafe { CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0) }.context("无法创建进程快照")?;
    let snapshot = OwnedHandle(snapshot);
    let mut entry = PROCESSENTRY32W {
        dwSize: size_of::<PROCESSENTRY32W>() as u32,
        ..Default::default()
    };
    let mut targets = Vec::new();
    if unsafe { Process32FirstW(snapshot.0, &mut entry) }.is_err() {
        return Ok(targets);
    }
    loop {
        if utf16_array(&entry.szExeFile).eq_ignore_ascii_case(TARGET_NAME)
            && let Ok(process) = query_process(entry.th32ProcessID)
        {
            targets.push(process);
        }
        if unsafe { Process32NextW(snapshot.0, &mut entry) }.is_err() {
            break;
        }
    }
    targets.sort_by_key(|target| target.key);
    Ok(targets)
}

fn query_process(pid: u32) -> Result<DiscoveredProcess> {
    let handle = unsafe { OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid) }
        .context("无法打开目标进程")?;
    let handle = OwnedHandle(handle);
    let mut creation = FILETIME::default();
    let mut exit = FILETIME::default();
    let mut kernel = FILETIME::default();
    let mut user = FILETIME::default();
    unsafe { GetProcessTimes(handle.0, &mut creation, &mut exit, &mut kernel, &mut user) }
        .context("无法读取进程创建时间")?;
    let mut buffer = vec![0_u16; 32_768];
    let mut length = buffer.len() as u32;
    unsafe {
        QueryFullProcessImageNameW(
            handle.0,
            Default::default(),
            PWSTR(buffer.as_mut_ptr()),
            &mut length,
        )
    }
    .context("无法读取进程路径")?;
    let image_path = PathBuf::from(String::from_utf16_lossy(&buffer[..length as usize]));
    if !image_path
        .file_name()
        .and_then(|value| value.to_str())
        .is_some_and(|value| value.eq_ignore_ascii_case(TARGET_NAME))
    {
        bail!("目标完整进程名不是 isaac-ng.exe");
    }
    if !is_x86(handle.0)? {
        bail!("目标进程不是 x86");
    }
    Ok(DiscoveredProcess {
        key: ProcessKey {
            pid,
            creation_time_100ns: ((creation.dwHighDateTime as u64) << 32)
                | creation.dwLowDateTime as u64,
        },
        image_path,
    })
}

fn is_x86(handle: HANDLE) -> Result<bool> {
    let mut process_machine = IMAGE_FILE_MACHINE::default();
    let mut native_machine = IMAGE_FILE_MACHINE::default();
    match unsafe { IsWow64Process2(handle, &mut process_machine, Some(&mut native_machine)) } {
        Ok(()) => Ok(process_machine == IMAGE_FILE_MACHINE_I386
            || (process_machine.0 == 0 && native_machine == IMAGE_FILE_MACHINE_I386)),
        Err(_) => {
            let mut wow64 = BOOL::default();
            unsafe { IsWow64Process(handle, &mut wow64) }.context("无法查询目标架构")?;
            Ok(wow64.as_bool())
        }
    }
}

pub fn loaded_module_path(pid: u32, module_name: &str) -> Result<Option<PathBuf>> {
    let snapshot =
        unsafe { CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid) }
            .context("无法创建模块快照")?;
    let snapshot = OwnedHandle(snapshot);
    let mut entry = MODULEENTRY32W {
        dwSize: size_of::<MODULEENTRY32W>() as u32,
        ..Default::default()
    };
    if unsafe { Module32FirstW(snapshot.0, &mut entry) }.is_err() {
        return Ok(None);
    }
    loop {
        if utf16_array(&entry.szModule).eq_ignore_ascii_case(module_name) {
            return Ok(Some(PathBuf::from(utf16_array(&entry.szExePath))));
        }
        if unsafe { Module32NextW(snapshot.0, &mut entry) }.is_err() {
            break;
        }
    }
    Ok(None)
}

pub fn should_notify(hwnd: HWND) -> bool {
    unsafe { IsIconic(hwnd).as_bool() || !IsWindowVisible(hwnd).as_bool() }
}

pub fn restore_and_foreground(hwnd: HWND) {
    let _ = unsafe { ShowWindow(hwnd, SW_RESTORE) };
    let _ = unsafe { SetForegroundWindow(hwnd) };
}

pub fn confirm_close(hwnd: HWND, attached_count: usize) -> bool {
    if attached_count == 0 {
        return true;
    }
    let message = format!(
        "仍有 {attached_count} 个目标加载了 Native DLL。关闭只会停止监控，不会自动卸载游戏 DLL。确定关闭吗？\0"
    )
    .encode_utf16()
    .collect::<Vec<_>>();
    unsafe {
        MessageBoxW(
            Some(hwnd),
            PCWSTR(message.as_ptr()),
            w!("IssacOnlineSync"),
            MB_YESNO | MB_ICONWARNING,
        )
        .0 == 6
    }
}

fn utf16_array(value: &[u16]) -> String {
    let length = value
        .iter()
        .position(|item| *item == 0)
        .unwrap_or(value.len());
    String::from_utf16_lossy(&value[..length])
}
