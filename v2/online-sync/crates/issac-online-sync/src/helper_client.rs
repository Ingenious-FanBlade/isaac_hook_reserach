use std::io::Write;
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

use anyhow::{Context, Result, bail};
use issac_online_sync_core::{HelperRequest, HelperResponse, RetryClass, validate_helper_result};
use windows::Win32::System::Threading::CREATE_NO_WINDOW;

pub fn helper_path() -> Result<PathBuf> {
    if let Some(path) = std::env::var_os("ISSAC_ONLINE_SYNC_HELPER") {
        return Ok(PathBuf::from(path));
    }
    let executable = std::env::current_exe().context("无法定位主程序路径")?;
    Ok(executable.with_file_name("IssacOnlineSync.Helper.x86.exe"))
}

pub fn invoke(request: &HelperRequest) -> Result<HelperResponse> {
    invoke_at(&helper_path()?, request)
}

pub fn invoke_at(path: &Path, request: &HelperRequest) -> Result<HelperResponse> {
    let mut child = Command::new(path)
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .creation_flags(CREATE_NO_WINDOW.0)
        .spawn()
        .context("无法启动 x86 Helper")?;
    let request_json = serde_json::to_vec(request).context("无法序列化 Helper 请求")?;
    let mut stdin = child.stdin.take().context("无法打开 Helper stdin")?;
    stdin.write_all(&request_json)?;
    stdin.write_all(b"\n")?;
    drop(stdin);

    let output = child.wait_with_output().context("等待 Helper 失败")?;
    let stdout = String::from_utf8(output.stdout).context("Helper stdout 不是 UTF-8")?;
    let line = stdout
        .strip_suffix("\r\n")
        .or_else(|| stdout.strip_suffix('\n'))
        .unwrap_or(&stdout);
    if line.trim().is_empty() || line.contains(['\r', '\n']) {
        bail!("Helper stdout 必须恰好包含一行 JSON");
    }
    let response: HelperResponse = serde_json::from_str(line).context("Helper 响应 JSON 损坏")?;
    let exit_code = output.status.code().context("Helper 没有返回退出码")?;
    validate_helper_result(exit_code, &response).context("Helper 响应与退出码矛盾")?;
    Ok(response)
}

pub fn protocol_failure(message: impl Into<String>) -> HelperResponse {
    HelperResponse::failure("helper_protocol_corrupt", None, RetryClass::Manual, message)
}

#[cfg(test)]
mod tests {
    use super::*;
    use issac_online_sync_core::HelperRequest;

    #[test]
    fn missing_helper_is_a_regular_error() {
        let result = invoke_at(
            Path::new(r"Z:\does-not-exist\helper.exe"),
            &HelperRequest::self_test(),
        );
        assert!(result.is_err());
    }
}
