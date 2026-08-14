use std::ffi::OsString;
use std::fs::{self, File};
use std::io;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result, bail};
use chrono::Local;
use tempfile::NamedTempFile;
use zip::write::SimpleFileOptions;
use zip::{CompressionMethod, ZipWriter};

pub const GAME_LOG_RELATIVE_PATH: &str = "My Games/Binding of Isaac Repentance+/log.txt";

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct ExportSummary {
    pub injector_log_count: usize,
}

pub fn default_bundle_name() -> String {
    format!(
        "IssacOnlineSync-logs-{}.zip",
        Local::now().format("%Y%m%d-%H%M%S")
    )
}

pub fn with_zip_extension(path: PathBuf) -> PathBuf {
    if path
        .extension()
        .and_then(|extension| extension.to_str())
        .is_some_and(|extension| extension.eq_ignore_ascii_case("zip"))
    {
        return path;
    }
    let mut value = OsString::from(path.as_os_str());
    value.push(".zip");
    PathBuf::from(value)
}

pub fn create_log_bundle(
    output_path: &Path,
    injector_logs_directory: &Path,
    game_log_path: &Path,
) -> Result<ExportSummary> {
    let injector_logs = collect_injector_logs(injector_logs_directory)?;
    if injector_logs.is_empty() {
        bail!("没有可导出的注入器日志");
    }
    if !game_log_path
        .metadata()
        .context("找不到游戏 log.txt")?
        .is_file()
    {
        bail!("游戏 log.txt 不是普通文件");
    }
    reject_source_overwrite(output_path, &injector_logs, game_log_path)?;

    let parent = output_path
        .parent()
        .filter(|path| !path.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."));
    let mut temporary = NamedTempFile::new_in(parent).context("无法创建临时日志包")?;
    {
        let mut archive = ZipWriter::new(temporary.as_file_mut());
        let options = SimpleFileOptions::default()
            .compression_method(CompressionMethod::Deflated)
            .unix_permissions(0o600);
        for source in &injector_logs {
            let name = source
                .file_name()
                .expect("read_dir 返回的文件应当有文件名")
                .to_string_lossy();
            append_file(&mut archive, source, &format!("injector/{name}"), options)
                .with_context(|| format!("无法打包注入器日志 {name}"))?;
        }
        append_file(&mut archive, game_log_path, "game/log.txt", options)
            .context("无法打包游戏 log.txt")?;
        archive
            .finish()
            .context("无法完成日志压缩包")?
            .sync_all()
            .context("无法同步日志压缩包")?;
    }
    temporary
        .persist(output_path)
        .map_err(|error| error.error)
        .context("无法保存日志压缩包")?;
    Ok(ExportSummary {
        injector_log_count: injector_logs.len(),
    })
}

fn collect_injector_logs(directory: &Path) -> Result<Vec<PathBuf>> {
    let entries = fs::read_dir(directory).context("无法读取注入器日志目录")?;
    let mut logs = Vec::new();
    for entry in entries {
        let entry = entry.context("无法读取注入器日志目录项")?;
        if !entry
            .file_type()
            .context("无法读取注入器日志类型")?
            .is_file()
        {
            continue;
        }
        let path = entry.path();
        let is_log = path
            .extension()
            .and_then(|extension| extension.to_str())
            .is_some_and(|extension| {
                extension.eq_ignore_ascii_case("log") || extension.eq_ignore_ascii_case("jsonl")
            });
        if is_log {
            logs.push(path);
        }
    }
    logs.sort_by(|left, right| left.file_name().cmp(&right.file_name()));
    Ok(logs)
}

fn reject_source_overwrite(
    output_path: &Path,
    injector_logs: &[PathBuf],
    game_log_path: &Path,
) -> Result<()> {
    let Ok(output) = output_path.canonicalize() else {
        return Ok(());
    };
    let overwrites_injector_log = injector_logs
        .iter()
        .filter_map(|path| path.canonicalize().ok())
        .any(|path| path == output);
    let overwrites_game_log = game_log_path
        .canonicalize()
        .is_ok_and(|path| path == output);
    if overwrites_injector_log || overwrites_game_log {
        bail!("日志包不能覆盖正在收集的源日志");
    }
    Ok(())
}

fn append_file(
    archive: &mut ZipWriter<&mut File>,
    source: &Path,
    archive_name: &str,
    options: SimpleFileOptions,
) -> Result<()> {
    archive.start_file(archive_name, options)?;
    let mut source = File::open(source)?;
    io::copy(&mut source, archive)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use std::io::Read;

    use super::*;
    use zip::ZipArchive;

    #[test]
    fn bundle_contains_injector_and_game_logs() {
        let temp = tempfile::tempdir().unwrap();
        let injector_logs = temp.path().join("logs");
        fs::create_dir(&injector_logs).unwrap();
        fs::write(injector_logs.join("app.log"), "diagnostic\n").unwrap();
        fs::write(injector_logs.join("session.jsonl"), "{\"sequence\":1}\n").unwrap();
        fs::write(injector_logs.join("ignore.txt"), "ignored").unwrap();
        let game_log = temp.path().join("game-log.txt");
        fs::write(&game_log, "isaac log\n").unwrap();
        let output = temp.path().join("bundle.zip");

        let summary = create_log_bundle(&output, &injector_logs, &game_log).unwrap();

        assert_eq!(summary.injector_log_count, 2);
        let mut archive = ZipArchive::new(File::open(output).unwrap()).unwrap();
        assert_eq!(archive.len(), 3);
        assert_eq!(read_entry(&mut archive, "injector/app.log"), "diagnostic\n");
        assert_eq!(
            read_entry(&mut archive, "injector/session.jsonl"),
            "{\"sequence\":1}\n"
        );
        assert_eq!(read_entry(&mut archive, "game/log.txt"), "isaac log\n");
        assert!(archive.by_name("injector/ignore.txt").is_err());
    }

    #[test]
    fn extension_is_appended_without_discarding_existing_suffix() {
        assert_eq!(
            with_zip_extension(PathBuf::from("logs")),
            PathBuf::from("logs.zip")
        );
        assert_eq!(
            with_zip_extension(PathBuf::from("logs.txt")),
            PathBuf::from("logs.txt.zip")
        );
        assert_eq!(
            with_zip_extension(PathBuf::from("logs.ZIP")),
            PathBuf::from("logs.ZIP")
        );
    }

    #[test]
    fn missing_game_log_fails_without_creating_output() {
        let temp = tempfile::tempdir().unwrap();
        let injector_logs = temp.path().join("logs");
        fs::create_dir(&injector_logs).unwrap();
        fs::write(injector_logs.join("app.log"), "diagnostic\n").unwrap();
        let output = temp.path().join("bundle.zip");

        let error = create_log_bundle(&output, &injector_logs, &temp.path().join("missing.txt"))
            .unwrap_err();

        assert!(error.to_string().contains("找不到游戏 log.txt"));
        assert!(!output.exists());
    }

    fn read_entry(archive: &mut ZipArchive<File>, name: &str) -> String {
        let mut value = String::new();
        archive
            .by_name(name)
            .unwrap()
            .read_to_string(&mut value)
            .unwrap();
        value
    }
}
