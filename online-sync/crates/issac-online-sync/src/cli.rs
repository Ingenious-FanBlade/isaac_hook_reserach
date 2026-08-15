use std::ffi::OsString;
use std::path::PathBuf;
use std::thread;
use std::time::Duration;

use issac_online_sync_core::{
    DesyncAnalyzeOptions, GoodTripTraceAnalyzeOptions, GroupAnalyzeOptions, HelperRequest,
    IpcLayout, IpcMapping, PRODUCT_VERSION, TestCommandResult, analyze_desync, analyze_desync_root,
    analyze_goodtrip_trace, analyze_group, analyze_group_with_options, analyze_pair,
    write_synthetic_passing_group,
};

use crate::helper_client;

pub fn run(arguments: &[OsString]) -> i32 {
    let arguments = arguments
        .iter()
        .map(|argument| argument.to_string_lossy().into_owned())
        .collect::<Vec<_>>();
    if arguments
        .first()
        .is_some_and(|command| command.eq_ignore_ascii_case("--analyze-desync"))
    {
        return run_desync_command(&arguments, false);
    }
    if arguments
        .first()
        .is_some_and(|command| command.eq_ignore_ascii_case("--analyze-desync-root"))
    {
        return run_desync_command(&arguments, true);
    }
    if arguments
        .first()
        .is_some_and(|command| command.eq_ignore_ascii_case("--analyze-goodtrip-trace"))
    {
        return run_goodtrip_trace_command(&arguments);
    }
    if arguments
        .first()
        .is_some_and(|command| command.eq_ignore_ascii_case("--analyze-group"))
    {
        return run_group_command(&arguments);
    }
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
        _ => usage(),
    }
}

struct GoodTripTraceCliArguments {
    sync_logs: [PathBuf; 2],
    game_logs: [PathBuf; 2],
    options: GoodTripTraceAnalyzeOptions,
    format: ReportFormat,
}

fn run_goodtrip_trace_command(arguments: &[String]) -> i32 {
    let parsed = match parse_goodtrip_trace_arguments(arguments) {
        Ok(parsed) => parsed,
        Err(message) => {
            eprintln!("{message}");
            return usage();
        }
    };
    match analyze_goodtrip_trace(
        [&parsed.sync_logs[0], &parsed.sync_logs[1]],
        [&parsed.game_logs[0], &parsed.game_logs[1]],
        parsed.options,
    ) {
        Ok(report) => {
            match parsed.format {
                ReportFormat::Text => println!("{report}"),
                ReportFormat::Json => match serde_json::to_string_pretty(&report) {
                    Ok(json) => println!("{json}"),
                    Err(error) => {
                        eprintln!("JSON serialization failed: {error}");
                        return 2;
                    }
                },
            }
            i32::from(!report.is_pass())
        }
        Err(error) => {
            eprintln!("GoodTrip trace analysis failed: {error}");
            error.exit_code()
        }
    }
}

fn parse_goodtrip_trace_arguments(
    arguments: &[String],
) -> Result<GoodTripTraceCliArguments, String> {
    if arguments.len() < 5 {
        return Err("--analyze-goodtrip-trace 需要 A/B 各一份 Sync JSONL 和游戏日志。".into());
    }
    let sync_logs = [PathBuf::from(&arguments[1]), PathBuf::from(&arguments[3])];
    let game_logs = [PathBuf::from(&arguments[2]), PathBuf::from(&arguments[4])];
    let mut session = None;
    let mut through_frame = None;
    let mut format = ReportFormat::Text;
    let mut index = 5;
    while index < arguments.len() {
        match arguments[index].as_str() {
            "--session" => {
                if session.is_some() {
                    return Err("--session 不能重复指定。".into());
                }
                session = Some(
                    arguments
                        .get(index + 1)
                        .ok_or_else(|| "--session 缺少十进制 u64。".to_owned())?
                        .parse::<u64>()
                        .map_err(|_| "--session 必须是十进制 u64。".to_owned())?,
                );
                index += 2;
            }
            "--through-frame" => {
                if through_frame.is_some() {
                    return Err("--through-frame 不能重复指定。".into());
                }
                through_frame = Some(
                    arguments
                        .get(index + 1)
                        .ok_or_else(|| "--through-frame 缺少十进制 u32。".to_owned())?
                        .parse::<u32>()
                        .map_err(|_| "--through-frame 必须是十进制 u32。".to_owned())?,
                );
                index += 2;
            }
            "--format" => {
                let value = arguments
                    .get(index + 1)
                    .ok_or_else(|| "--format 缺少 text 或 json。".to_owned())?;
                format = if value.eq_ignore_ascii_case("text") {
                    ReportFormat::Text
                } else if value.eq_ignore_ascii_case("json") {
                    ReportFormat::Json
                } else {
                    return Err("--format 只接受 text 或 json。".into());
                };
                index += 2;
            }
            unknown => return Err(format!("未知 GoodTrip trace 参数：{unknown}")),
        }
    }
    let session = session.ok_or_else(|| "缺少必需的 --session。".to_owned())?;
    if session == 0 {
        return Err("--session 必须是非零十进制 u64。".into());
    }
    let through_frame = through_frame.ok_or_else(|| "缺少必需的 --through-frame。".to_owned())?;
    Ok(GoodTripTraceCliArguments {
        sync_logs,
        game_logs,
        options: GoodTripTraceAnalyzeOptions {
            session,
            through_frame,
        },
        format,
    })
}

fn run_group_command(arguments: &[String]) -> i32 {
    let (paths, options) = match parse_group_arguments(arguments) {
        Ok(parsed) => parsed,
        Err(message) => {
            eprintln!("{message}");
            return usage();
        }
    };
    report_analysis(if options == GroupAnalyzeOptions::default() {
        analyze_group(&paths)
    } else {
        analyze_group_with_options(&paths, options)
    })
}

fn parse_group_arguments(
    arguments: &[String],
) -> Result<(Vec<PathBuf>, GroupAnalyzeOptions), String> {
    let mut paths = Vec::new();
    let mut index = 1;
    while let Some(argument) = arguments.get(index) {
        if argument.starts_with("--") {
            break;
        }
        paths.push(PathBuf::from(argument));
        index += 1;
    }
    if !(2..=4).contains(&paths.len()) {
        return Err("--analyze-group 需要 2–4 个日志文件。".into());
    }
    let mut options = GroupAnalyzeOptions::default();
    while index < arguments.len() {
        match arguments[index].as_str() {
            "--session" => {
                if options.session.is_some() {
                    return Err("--session 不能重复指定。".into());
                }
                options.session = Some(
                    arguments
                        .get(index + 1)
                        .ok_or_else(|| "--session 缺少十进制 u64。".to_owned())?
                        .parse::<u64>()
                        .map_err(|_| "--session 必须是十进制 u64。".to_owned())?,
                );
                index += 2;
            }
            "--through-frame" => {
                if options.through_frame.is_some() {
                    return Err("--through-frame 不能重复指定。".into());
                }
                options.through_frame = Some(
                    arguments
                        .get(index + 1)
                        .ok_or_else(|| "--through-frame 缺少十进制 u32。".to_owned())?
                        .parse::<u32>()
                        .map_err(|_| "--through-frame 必须是十进制 u32。".to_owned())?,
                );
                index += 2;
            }
            unknown => return Err(format!("未知 group 分析参数：{unknown}")),
        }
    }
    if options.session.is_some() != options.through_frame.is_some() {
        return Err("--session 与 --through-frame 必须同时指定。".into());
    }
    if options.session == Some(0) {
        return Err("--session 必须是非零十进制 u64。".into());
    }
    Ok((paths, options))
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum ReportFormat {
    Text,
    Json,
}

struct DesyncCliArguments {
    path: PathBuf,
    options: DesyncAnalyzeOptions,
    format: ReportFormat,
}

fn run_desync_command(arguments: &[String], batch: bool) -> i32 {
    let parsed = match parse_desync_arguments(arguments, batch) {
        Ok(parsed) => parsed,
        Err(message) => {
            eprintln!("{message}");
            return usage();
        }
    };
    if batch {
        match analyze_desync_root(&parsed.path, &parsed.options) {
            Ok(report) => print_desync_result(&report, parsed.format),
            Err(error) => {
                eprintln!("desync batch analysis failed: {error}");
                error.exit_code()
            }
        }
    } else {
        match analyze_desync(&parsed.path, &parsed.options) {
            Ok(report) => print_desync_result(&report, parsed.format),
            Err(error) => {
                eprintln!("desync analysis failed: {error}");
                error.exit_code()
            }
        }
    }
}

fn parse_desync_arguments(arguments: &[String], batch: bool) -> Result<DesyncCliArguments, String> {
    if arguments.len() < 2 {
        return Err("缺少 desync 目录。".into());
    }
    let path = PathBuf::from(&arguments[1]);
    let mut options = DesyncAnalyzeOptions::default();
    let mut format = ReportFormat::Text;
    let mut index = 2;
    while index < arguments.len() {
        match arguments[index].as_str() {
            "--include-identifiers" => {
                options.include_identifiers = true;
                index += 1;
            }
            "--format" => {
                let value = arguments
                    .get(index + 1)
                    .ok_or_else(|| "--format 缺少 text 或 json。".to_owned())?;
                format = if value.eq_ignore_ascii_case("text") {
                    ReportFormat::Text
                } else if value.eq_ignore_ascii_case("json") {
                    ReportFormat::Json
                } else {
                    return Err("--format 只接受 text 或 json。".into());
                };
                index += 2;
            }
            "--sync-log" => {
                if batch {
                    return Err("--analyze-desync-root 不接受 --sync-log。".into());
                }
                let value = arguments
                    .get(index + 1)
                    .ok_or_else(|| "--sync-log 缺少 JSONL 路径。".to_owned())?;
                if options.sync_log.is_some() {
                    return Err("--sync-log 不能重复指定。".into());
                }
                options.sync_log = Some(PathBuf::from(value));
                index += 2;
            }
            "--sync-log-dir" => {
                let value = arguments
                    .get(index + 1)
                    .ok_or_else(|| "--sync-log-dir 缺少目录路径。".to_owned())?;
                if options.sync_log_directory.is_some() {
                    return Err("--sync-log-dir 不能重复指定。".into());
                }
                options.sync_log_directory = Some(PathBuf::from(value));
                index += 2;
            }
            unknown => return Err(format!("未知 desync 分析参数：{unknown}")),
        }
    }
    if options.sync_log.is_some() && options.sync_log_directory.is_some() {
        return Err("--sync-log 与 --sync-log-dir 不能同时指定。".into());
    }
    if options.sync_log.is_none() && options.sync_log_directory.is_none() {
        options.sync_log_directory = default_sync_log_directory();
    }
    Ok(DesyncCliArguments {
        path,
        options,
        format,
    })
}

fn default_sync_log_directory() -> Option<PathBuf> {
    let directory = std::env::current_exe().ok()?.parent()?.join("logs");
    directory.is_dir().then_some(directory)
}

fn print_desync_result(
    report: &(impl serde::Serialize + std::fmt::Display),
    format: ReportFormat,
) -> i32 {
    match format {
        ReportFormat::Text => println!("{report}"),
        ReportFormat::Json => match serde_json::to_string_pretty(report) {
            Ok(json) => println!("{json}"),
            Err(error) => {
                eprintln!("JSON serialization failed: {error}");
                return 2;
            }
        },
    }
    0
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
        "用法：\n  --self-test\n  --test-delay <pid> <ms>\n  --analyze-group <log1> <log2> [log3] [log4] [--session <u64> --through-frame <u32>]\n  --analyze-pair <logA> <logB>\n  --analyze-goodtrip-trace <syncA.jsonl> <gameA.log> <syncB.jsonl> <gameB.log> --session <u64> --through-frame <u32> [--format text|json]\n  --analyze-desync <directory> [--sync-log <jsonl> | --sync-log-dir <directory>] [--format text|json] [--include-identifiers]\n  --analyze-desync-root <directory> [--sync-log-dir <directory>] [--format text|json] [--include-identifiers]"
    );
    2
}

fn self_test() -> i32 {
    match run_self_test() {
        Ok(()) => {
            println!(
                "PASS: IssacOnlineSync {}/x64/protocol 5/IPC ABI 5/IS10/typed event ring/analyzer/i686 Helper selfTest。",
                PRODUCT_VERSION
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

    const MINIMAL_DIFF: &str = r#"Desync detected on frame: 12
Number of players: 2
Player Info:
 - Player 0: Username = Alpha, ID = 10000000000000001
 - Player 1: Username = Beta, ID = 10000000000000002
Checksums:
 - Player0: Checksum (aaaaaaaa), Global RNG checksum (11111111)
 - Player1: Checksum (bbbbbbbb), Global RNG checksum (22222222)
Desyncd Entities:
"#;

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

    #[test]
    fn desync_cli_parses_stable_flags_and_rejects_conflicts() {
        let parsed = parse_desync_arguments(
            &[
                "--analyze-desync".into(),
                "incident".into(),
                "--format".into(),
                "json".into(),
                "--sync-log".into(),
                "sync.jsonl".into(),
                "--include-identifiers".into(),
            ],
            false,
        )
        .unwrap();
        assert_eq!(parsed.path, PathBuf::from("incident"));
        assert_eq!(parsed.format, ReportFormat::Json);
        assert_eq!(parsed.options.sync_log, Some(PathBuf::from("sync.jsonl")));
        assert!(parsed.options.include_identifiers);

        assert!(
            parse_desync_arguments(
                &[
                    "--analyze-desync".into(),
                    "incident".into(),
                    "--sync-log".into(),
                    "a.jsonl".into(),
                    "--sync-log-dir".into(),
                    "logs".into(),
                ],
                false,
            )
            .is_err()
        );
        assert!(
            parse_desync_arguments(
                &[
                    "--analyze-desync-root".into(),
                    "root".into(),
                    "--sync-log".into(),
                    "a.jsonl".into(),
                ],
                true,
            )
            .is_err()
        );
    }

    #[test]
    fn group_cli_parses_optional_scope_as_an_atomic_pair() {
        let (paths, options) = parse_group_arguments(&[
            "--analyze-group".into(),
            "a.jsonl".into(),
            "b.jsonl".into(),
            "--session".into(),
            "9".into(),
            "--through-frame".into(),
            "665".into(),
        ])
        .unwrap();
        assert_eq!(
            paths,
            vec![PathBuf::from("a.jsonl"), PathBuf::from("b.jsonl")]
        );
        assert_eq!(
            options,
            GroupAnalyzeOptions {
                session: Some(9),
                through_frame: Some(665),
            }
        );
        assert!(
            parse_group_arguments(&[
                "--analyze-group".into(),
                "a.jsonl".into(),
                "b.jsonl".into(),
                "--session".into(),
                "9".into(),
            ])
            .is_err()
        );
    }

    #[test]
    fn goodtrip_trace_cli_requires_paired_logs_and_explicit_scope() {
        let parsed = parse_goodtrip_trace_arguments(&[
            "--analyze-goodtrip-trace".into(),
            "sync-a.jsonl".into(),
            "game-a.log".into(),
            "sync-b.jsonl".into(),
            "game-b.log".into(),
            "--session".into(),
            "9".into(),
            "--through-frame".into(),
            "665".into(),
            "--format".into(),
            "json".into(),
        ])
        .unwrap();
        assert_eq!(parsed.sync_logs[0], PathBuf::from("sync-a.jsonl"));
        assert_eq!(parsed.game_logs[1], PathBuf::from("game-b.log"));
        assert_eq!(parsed.options.session, 9);
        assert_eq!(parsed.options.through_frame, 665);
        assert_eq!(parsed.format, ReportFormat::Json);
        assert!(
            parse_goodtrip_trace_arguments(&[
                "--analyze-goodtrip-trace".into(),
                "sync-a.jsonl".into(),
                "game-a.log".into(),
                "sync-b.jsonl".into(),
                "game-b.log".into(),
                "--session".into(),
                "9".into(),
            ])
            .is_err()
        );
    }

    #[test]
    fn single_and_batch_desync_commands_return_zero_after_report_generation() {
        let temp = tempfile::tempdir().unwrap();
        let incident = temp.path().join("01_01_2026__00_00_01__Player");
        std::fs::create_dir_all(&incident).unwrap();
        std::fs::write(incident.join("desync_diff.txt"), MINIMAL_DIFF).unwrap();
        let logs = temp.path().join("logs");
        std::fs::create_dir_all(&logs).unwrap();

        let incident = incident.to_string_lossy();
        let logs = logs.to_string_lossy();
        assert_eq!(
            run(&arguments(&[
                "--analyze-desync",
                &incident,
                "--sync-log-dir",
                &logs,
                "--format",
                "json",
            ])),
            0
        );
        assert_eq!(
            run(&arguments(&[
                "--analyze-desync-root",
                &temp.path().to_string_lossy(),
                "--sync-log-dir",
                &logs,
            ])),
            0
        );
    }
}
