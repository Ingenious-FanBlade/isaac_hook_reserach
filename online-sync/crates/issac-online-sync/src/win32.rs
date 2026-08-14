use std::ffi::OsStr;
use std::mem::size_of;
use std::os::windows::ffi::OsStrExt;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result, bail};
use issac_online_sync_core::{DiscoveredProcess, ProcessKey};
use windows::Win32::Foundation::{
    CloseHandle, ERROR_ALREADY_EXISTS, ERROR_SUCCESS, FILETIME, GetLastError, HANDLE, HWND,
};
use windows::Win32::Storage::FileSystem::{REPLACEFILE_WRITE_THROUGH, ReplaceFileW};
use windows::Win32::System::Com::CoTaskMemFree;
use windows::Win32::System::Console::{ATTACH_PARENT_PROCESS, AttachConsole};
use windows::Win32::System::Diagnostics::ToolHelp::{
    CreateToolhelp32Snapshot, MODULEENTRY32W, Module32FirstW, Module32NextW, PROCESSENTRY32W,
    Process32FirstW, Process32NextW, TH32CS_SNAPMODULE, TH32CS_SNAPMODULE32, TH32CS_SNAPPROCESS,
};
use windows::Win32::System::Registry::{
    HKEY, HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE, REG_ROUTINE_FLAGS, RRF_RT_REG_SZ,
    RRF_SUBKEY_WOW6432KEY, RegGetValueW,
};
use windows::Win32::System::SystemInformation::{IMAGE_FILE_MACHINE, IMAGE_FILE_MACHINE_I386};
use windows::Win32::System::Threading::{
    CreateMutexW, GetProcessTimes, IsWow64Process, IsWow64Process2, OpenProcess,
    PROCESS_QUERY_LIMITED_INFORMATION, QueryFullProcessImageNameW,
};
use windows::Win32::UI::Shell::{FOLDERID_Documents, KF_FLAG_DEFAULT, SHGetKnownFolderPath};
use windows::Win32::UI::WindowsAndMessaging::{
    IsIconic, IsWindowVisible, MB_DEFBUTTON2, MB_ICONINFORMATION, MB_ICONWARNING, MB_OK, MB_YESNO,
    MessageBoxW, SW_RESTORE, SetForegroundWindow, ShowWindow,
};
use windows::core::{BOOL, PCWSTR, PWSTR, w};

use crate::online_mod;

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

pub fn documents_directory() -> Result<PathBuf> {
    let raw = unsafe { SHGetKnownFolderPath(&FOLDERID_Documents, KF_FLAG_DEFAULT, None) }
        .context("无法定位 Documents 目录")?;
    let path = unsafe { raw.to_string() };
    unsafe { CoTaskMemFree(Some(raw.0 as *const std::ffi::c_void)) };
    Ok(PathBuf::from(
        path.context("Documents 目录不是有效的 UTF-16")?,
    ))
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

pub fn is_target_running() -> Result<bool> {
    let snapshot =
        unsafe { CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0) }.context("无法创建进程快照")?;
    let snapshot = OwnedHandle(snapshot);
    let mut entry = PROCESSENTRY32W {
        dwSize: size_of::<PROCESSENTRY32W>() as u32,
        ..Default::default()
    };
    if unsafe { Process32FirstW(snapshot.0, &mut entry) }.is_err() {
        return Ok(false);
    }
    loop {
        if utf16_array(&entry.szExeFile).eq_ignore_ascii_case(TARGET_NAME) {
            return Ok(true);
        }
        if unsafe { Process32NextW(snapshot.0, &mut entry) }.is_err() {
            return Ok(false);
        }
    }
}

pub fn discover_steam_game_executable() -> Result<PathBuf> {
    let roots = steam_install_roots();
    if roots.is_empty() {
        bail!("没有在 Windows 注册表中找到 Steam 安装目录");
    }
    online_mod::locate_steam_game_from_roots(&roots)
}

pub fn atomic_replace(replaced: &Path, replacement: &Path) -> Result<()> {
    let replaced = wide_null(replaced.as_os_str());
    let replacement = wide_null(replacement.as_os_str());
    unsafe {
        ReplaceFileW(
            PCWSTR(replaced.as_ptr()),
            PCWSTR(replacement.as_ptr()),
            PCWSTR::null(),
            REPLACEFILE_WRITE_THROUGH,
            None,
            None,
        )
    }
    .context("ReplaceFileW 失败")
}

pub fn confirm_enable_online_mod(path: &Path) -> bool {
    let message = format!(
        "检测到《以撒的结合》尚未完整启用联机 Mod。是否现在启用？\n\n请先关闭游戏，再点击“是”。\n\n程序会修改以下文件并在同目录创建备份：\n{}\n\n游戏更新后可能需要重新启用；参与联机的所有玩家应使用相同的 Mod。\0",
        path.display()
    );
    let message = message.encode_utf16().collect::<Vec<_>>();
    unsafe {
        MessageBoxW(
            None,
            PCWSTR(message.as_ptr()),
            w!("启用联机 Mod"),
            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2,
        )
        .0 == 6
    }
}

pub fn show_online_mod_info(message: &str) {
    show_message("启用联机 Mod", message, false);
}

pub fn show_online_mod_warning(message: &str) {
    show_message("联机 Mod 检查", message, true);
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

fn steam_install_roots() -> Vec<PathBuf> {
    let queries = [
        (
            HKEY_CURRENT_USER,
            "Software\\Valve\\Steam",
            "SteamPath",
            RRF_RT_REG_SZ,
        ),
        (
            HKEY_CURRENT_USER,
            "Software\\Valve\\Steam",
            "InstallPath",
            RRF_RT_REG_SZ,
        ),
        (
            HKEY_LOCAL_MACHINE,
            "SOFTWARE\\Valve\\Steam",
            "InstallPath",
            RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY,
        ),
        (
            HKEY_LOCAL_MACHINE,
            "SOFTWARE\\Valve\\Steam",
            "InstallPath",
            RRF_RT_REG_SZ,
        ),
    ];
    let mut roots = Vec::new();
    for (root, subkey, value, flags) in queries {
        let Some(path) = read_registry_string(root, subkey, value, flags) else {
            continue;
        };
        let candidate = PathBuf::from(path);
        if candidate.is_dir()
            && !roots.iter().any(|existing: &PathBuf| {
                existing
                    .to_string_lossy()
                    .eq_ignore_ascii_case(&candidate.to_string_lossy())
            })
        {
            roots.push(candidate);
        }
    }
    roots
}

fn read_registry_string(
    root: HKEY,
    subkey: &str,
    value: &str,
    flags: REG_ROUTINE_FLAGS,
) -> Option<String> {
    let subkey = wide_null(OsStr::new(subkey));
    let value = wide_null(OsStr::new(value));
    let mut byte_count = 0_u32;
    let first = unsafe {
        RegGetValueW(
            root,
            PCWSTR(subkey.as_ptr()),
            PCWSTR(value.as_ptr()),
            flags,
            None,
            None,
            Some(&mut byte_count),
        )
    };
    if first != ERROR_SUCCESS || byte_count < 2 {
        return None;
    }
    let mut buffer = vec![0_u16; (byte_count as usize).div_ceil(2)];
    let second = unsafe {
        RegGetValueW(
            root,
            PCWSTR(subkey.as_ptr()),
            PCWSTR(value.as_ptr()),
            flags,
            None,
            Some(buffer.as_mut_ptr().cast()),
            Some(&mut byte_count),
        )
    };
    if second != ERROR_SUCCESS {
        return None;
    }
    let length = buffer
        .iter()
        .position(|unit| *unit == 0)
        .unwrap_or(buffer.len());
    String::from_utf16(&buffer[..length]).ok()
}

fn show_message(title: &str, message: &str, warning: bool) {
    let title = format!("{title}\0").encode_utf16().collect::<Vec<_>>();
    let message = format!("{message}\0").encode_utf16().collect::<Vec<_>>();
    let icon = if warning {
        MB_ICONWARNING
    } else {
        MB_ICONINFORMATION
    };
    let _ = unsafe {
        MessageBoxW(
            None,
            PCWSTR(message.as_ptr()),
            PCWSTR(title.as_ptr()),
            MB_OK | icon,
        )
    };
}

fn wide_null(value: &OsStr) -> Vec<u16> {
    value.encode_wide().chain(std::iter::once(0)).collect()
}

fn utf16_array(value: &[u16]) -> String {
    let length = value
        .iter()
        .position(|item| *item == 0)
        .unwrap_or(value.len());
    String::from_utf16_lossy(&value[..length])
}
