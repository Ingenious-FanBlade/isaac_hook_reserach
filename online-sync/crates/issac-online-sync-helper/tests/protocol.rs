use std::io::Write;
use std::process::{Command, Stdio};

use issac_online_sync_core::HelperResponse;

fn run(input: &str) -> (i32, HelperResponse, String) {
    let mut child = Command::new(env!("CARGO_BIN_EXE_issac-online-sync-helper"))
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();
    child
        .stdin
        .take()
        .unwrap()
        .write_all(input.as_bytes())
        .unwrap();
    let output = child.wait_with_output().unwrap();
    let stdout = String::from_utf8(output.stdout).unwrap();
    let lines = stdout.lines().collect::<Vec<_>>();
    assert_eq!(lines.len(), 1, "Helper stdout 必须严格为一行");
    (
        output.status.code().unwrap(),
        serde_json::from_str(lines[0]).unwrap(),
        String::from_utf8(output.stderr).unwrap(),
    )
}

#[test]
fn self_test_accepts_unknown_fields_and_reports_i686() {
    let (exit, response, stderr) = run(
        r#"{"protocol":1,"operation":"selfTest","pid":0,"dllPath":"","future":true}
"#,
    );
    assert_eq!(exit, 0);
    assert!(response.ok);
    assert_eq!(response.code, "self_test_passed");
    assert!(response.message.contains("i686"));
    assert!(stderr.is_empty());
}

#[test]
fn malformed_requests_use_protocol_exit_code() {
    for (input, expected_code) in [
        ("not-json\n", "invalid_json"),
        ("{\"protocol\":1}\n", "invalid_json"),
        (
            "{\"protocol\":1,\"operation\":\"selfTest\",\"pid\":0,\"dllPath\":\"\"}\n{}\n",
            "invalid_line_count",
        ),
        (
            "{\"protocol\":2,\"operation\":\"selfTest\",\"pid\":0,\"dllPath\":\"\"}\n",
            "protocol_mismatch",
        ),
        (
            "{\"protocol\":1,\"operation\":\"selfTest\",\"pid\":1,\"dllPath\":\"\"}\n",
            "invalid_self_test_request",
        ),
    ] {
        let (exit, response, _) = run(input);
        assert_eq!(exit, 2, "{expected_code}");
        assert!(!response.ok);
        assert_eq!(response.code, expected_code);
    }
}

#[test]
fn validation_failures_are_automatic_and_do_not_touch_a_target() {
    let (exit, response, _) =
        run("{\"protocol\":1,\"operation\":\"inject\",\"pid\":4294967295,\"dllPath\":\"\"}\n");
    assert_eq!(exit, 1);
    assert!(!response.ok);
    assert_eq!(response.code, "dll_path_empty");
    assert_eq!(
        response.retry,
        issac_online_sync_core::RetryClass::Automatic
    );
}
