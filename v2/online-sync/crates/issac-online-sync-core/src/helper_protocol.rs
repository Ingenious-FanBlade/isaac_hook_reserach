use serde::{Deserialize, Serialize};
use thiserror::Error;

pub const HELPER_PROTOCOL_VERSION: u32 = 1;

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub enum HelperOperation {
    Inject,
    Unload,
    SelfTest,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum RetryClass {
    Automatic,
    Manual,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct HelperRequest {
    pub protocol: u32,
    pub operation: HelperOperation,
    pub pid: u32,
    pub dll_path: String,
}

impl HelperRequest {
    #[must_use]
    pub fn self_test() -> Self {
        Self {
            protocol: HELPER_PROTOCOL_VERSION,
            operation: HelperOperation::SelfTest,
            pid: 0,
            dll_path: String::new(),
        }
    }
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct HelperResponse {
    pub protocol: u32,
    pub ok: bool,
    pub code: String,
    pub win32_error: Option<u32>,
    pub retry: RetryClass,
    pub message: String,
}

impl HelperResponse {
    #[must_use]
    pub fn success(code: impl Into<String>, message: impl Into<String>) -> Self {
        Self {
            protocol: HELPER_PROTOCOL_VERSION,
            ok: true,
            code: code.into(),
            win32_error: None,
            retry: RetryClass::Automatic,
            message: message.into(),
        }
    }

    #[must_use]
    pub fn failure(
        code: impl Into<String>,
        win32_error: Option<u32>,
        retry: RetryClass,
        message: impl Into<String>,
    ) -> Self {
        Self {
            protocol: HELPER_PROTOCOL_VERSION,
            ok: false,
            code: code.into(),
            win32_error,
            retry,
            message: message.into(),
        }
    }
}

#[derive(Debug, Error, Eq, PartialEq)]
pub enum HelperProtocolError {
    #[error("Helper 协议版本不匹配。")]
    ProtocolMismatch,
    #[error("Helper 响应和退出码矛盾。")]
    ExitCodeMismatch,
    #[error("Helper 使用了未定义的退出码 {0}。")]
    InvalidExitCode(i32),
}

pub fn validate_helper_result(
    exit_code: i32,
    response: &HelperResponse,
) -> Result<(), HelperProtocolError> {
    if response.protocol != HELPER_PROTOCOL_VERSION {
        return Err(HelperProtocolError::ProtocolMismatch);
    }
    if !(0..=4).contains(&exit_code) {
        return Err(HelperProtocolError::InvalidExitCode(exit_code));
    }
    let consistent = match exit_code {
        0 => response.ok,
        1..=4 => !response.ok,
        _ => false,
    };
    if !consistent {
        return Err(HelperProtocolError::ExitCodeMismatch);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn request_uses_stable_camel_case_wire_shape() {
        let request = HelperRequest {
            protocol: 1,
            operation: HelperOperation::Inject,
            pid: 1234,
            dll_path: r"C:\game\IsaacSyncV2.Native.dll".into(),
        };
        let json = serde_json::to_string(&request).unwrap();
        assert_eq!(
            json,
            r#"{"protocol":1,"operation":"inject","pid":1234,"dllPath":"C:\\game\\IsaacSyncV2.Native.dll"}"#
        );
        let with_unknown = json.replace("}", ",\"futureField\":true}");
        assert_eq!(
            serde_json::from_str::<HelperRequest>(&with_unknown).unwrap(),
            request
        );
    }

    #[test]
    fn missing_fields_are_rejected() {
        assert!(serde_json::from_str::<HelperRequest>(r#"{"protocol":1}"#).is_err());
    }

    #[test]
    fn response_and_exit_code_must_agree() {
        let success = HelperResponse::success("self_test_passed", "ok");
        assert_eq!(validate_helper_result(0, &success), Ok(()));
        assert_eq!(
            validate_helper_result(1, &success),
            Err(HelperProtocolError::ExitCodeMismatch)
        );
    }
}
