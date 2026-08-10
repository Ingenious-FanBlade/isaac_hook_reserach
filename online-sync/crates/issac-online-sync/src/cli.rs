use std::ffi::OsString;
use std::path::PathBuf;
use std::thread;
use std::time::Duration;

use issac_online_sync_core::{
    HelperRequest, IpcLayout, IpcMapping, TestCommandResult, analyze_group, analyze_pair,
    write_synthetic_passing_group,
};

use crate::helper_client;

pub fn run(arguments: &[OsString]) -> i32 {
    let arguments = arguments
        .iter()
        .map(|argument| argument.to_string_lossy().into_owned())
        .collect::<Vec<_>>();
    match arguments.as_slice() {
        [command] if command.eq_ignore_ascii_case("--self-test") => self_test(),
        [command, pid, delay] if command.eq_ignore_ascii_case("--test-delay") => {
            let Ok(pid) = pid.parse::<u32>() else {
                return usage();
            };
            let Ok(delay) = delay.parse::<i32>() else {
                return usage();
            };
            if !(1..=1000).contains(&delay) {
                return usage();
            }
            match IpcMapping::open(pid)
                .and_then(|mapping| mapping.request_test_delay(delay, Duration::from_secs(2)))
            {
                Ok(result) => {
                    println!("test-delay ack: {result:?}");
                    i32::from(result != TestCommandResult::Accepted)
                }
                Err(error) => {
                    eprintln!("test-delay failed: {error}");
                    1
                }
            }
        }
        [command, first, second] if command.eq_ignore_ascii_case("--analyze-pair") => {
            report_analysis(analyze_pair(first.as_ref(), second.as_ref()))
        }
        [command, paths @ ..]
            if command.eq_ignore_ascii_case("--analyze-group")
                && (2..=4).contains(&paths.len()) =>
        {
            report_analysis(analyze_group(
                &paths.iter().map(PathBuf::from).collect::<Vec<_>>(),
            ))
        }
        _ => usage(),
    }
}

fn report_analysis(
    result: Result<issac_online_sync_core::AnalyzeOutcome, issac_online_sync_core::AnalyzeError>,
) -> i32 {
    match result {
        Ok(outcome) => {
            println!("{outcome}");
            0
        }
        Err(error) => {
            eprintln!("{error}");
            error.exit_code()
        }
    }
}

fn usage() -> i32 {
    eprintln!(
        "用法：--self-test | --test-delay <pid> <ms> | --analyze-group <log1> <log2> [log3] [log4] | --analyze-pair <logA> <logB>"
    );
    2
}

fn self_test() -> i32 {
    match run_self_test() {
        Ok(()) => {
            println!(
                "PASS: IssacOnlineSync {}/x64/protocol 5/IPC ABI 5/IS10/typed event ring/analyzer/i686 Helper selfTest。",
                env!("CARGO_PKG_VERSION")
            );
            0
        }
        Err(error) => {
            eprintln!("self-test failed: {error:#}");
            1
        }
    }
}

fn run_self_test() -> anyhow::Result<()> {
    anyhow::ensure!(std::mem::size_of::<usize>() == 8, "主程序不是 x64");
    anyhow::ensure!(IpcLayout::MAGIC == 0x3031_5349, "IPC magic 不是 IS10");
    anyhow::ensure!(IpcLayout::ABI_VERSION == 5, "IPC ABI 不是 5");
    anyhow::ensure!(IpcLayout::SHARED_SIZE == 1_967_200, "IPC mapping size 错误");
    anyhow::ensure!(IpcLayout::EVENT_OFFSET == 1_120, "IPC event offset 错误");
    anyhow::ensure!(IpcLayout::EVENT_SIZE == 240, "IPC event size 错误");
    anyhow::ensure!(
        IpcLayout::EVENT_CAPACITY == 8_192,
        "IPC event capacity 错误"
    );
    let pid = std::process::id().wrapping_add(100_000);
    let mapping = IpcMapping::create(pid)?;
    let ack = thread::spawn(move || -> anyhow::Result<()> {
        IpcMapping::open(pid)?.acknowledge_next_test_command(Duration::from_secs(1))?;
        Ok(())
    });
    anyhow::ensure!(
        mapping.request_test_delay(25, Duration::from_secs(2))? == TestCommandResult::Accepted,
        "test command 未被接受"
    );
    ack.join()
        .map_err(|_| anyhow::anyhow!("ack 线程 panic"))??;
    mapping.populate_wrapped_event_ring(IpcLayout::EVENT_CAPACITY + 1)?;
    let temp = tempfile::tempdir()?;
    let mut session = mapping.into_session(temp.path())?;
    anyhow::ensure!(
        session.drain_events()?.len() == IpcLayout::EVENT_CAPACITY as usize,
        "event ring 回绕测试失败"
    );
    let analyzer_logs = write_synthetic_passing_group(temp.path(), 2)?;
    analyze_group(&analyzer_logs)?;
    let response = helper_client::invoke(&HelperRequest::self_test())?;
    anyhow::ensure!(
        response.ok && response.code == "self_test_passed",
        "Helper selfTest 失败"
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn arguments(values: &[&str]) -> Vec<OsString> {
        values.iter().map(OsString::from).collect()
    }

    #[test]
    fn public_analyzer_aliases_and_argument_errors_use_stable_exit_codes() {
        let temp = tempfile::tempdir().unwrap();
        let logs = write_synthetic_passing_group(temp.path(), 2).unwrap();
        let first = logs[0].to_string_lossy();
        let second = logs[1].to_string_lossy();
        assert_eq!(run(&arguments(&["--analyze-pair", &first, &second])), 0);
        assert_eq!(run(&arguments(&["--analyze-group", &first, &second])), 0);
        assert_eq!(run(&arguments(&["--test-delay", "bad", "250"])), 2);
        assert_eq!(run(&arguments(&["--test-delay", "1", "0"])), 2);
        assert_eq!(run(&arguments(&["--unknown"])), 2);
    }
}
