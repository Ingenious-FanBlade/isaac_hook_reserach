use std::collections::HashSet;
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::path::{Component, Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use anyhow::{Context, Result, bail, ensure};
use issac_online_sync_core::{IMAGE_FILE_MACHINE_I386, PeInfo};
use tempfile::Builder;

use crate::win32;

const TARGET_NAME: &str = "isaac-ng.exe";
const STEAM_APP_ID: &str = "250900";

const MOD_GATE_ORIGINAL: &[u8] = &[
    0x83, 0xE8, 0x02, 0x74, 0x2A, 0x83, 0xE8, 0x01, 0x74, 0x1E, 0x83, 0xE8, 0x01, 0x74, 0x12, 0x32,
    0xC0, 0x8B, 0x4D, 0xF4, 0x64, 0x89, 0x0D, 0x00, 0x00, 0x00, 0x00,
];
const MOD_GATE_PATCHED: &[u8] = &[
    0x83, 0xE8, 0x02, 0x90, 0x90, 0x83, 0xE8, 0x01, 0x90, 0x90, 0x83, 0xE8, 0x01, 0x90, 0x90, 0x32,
    0xC0, 0x8B, 0x4D, 0xF4, 0x64, 0x89, 0x0D, 0x00, 0x00, 0x00, 0x00,
];
const ANALYTICS_ORIGINAL: &[u8] = &[
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10, 0x53, 0x56, 0x57, 0xFF, 0x15,
];
const ANALYTICS_PATCHED: &[u8] = &[
    0xC3, 0x8B, 0xEC, 0x83, 0xEC, 0x10, 0x53, 0x56, 0x57, 0xFF, 0x15,
];

#[derive(Clone, Debug, Eq, PartialEq)]
pub enum PatchState {
    Enabled,
    Disabled,
    Partial,
    Unsupported(String),
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub enum EnableOutcome {
    AlreadyEnabled,
    Patched { backup_path: PathBuf },
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum SiteState {
    Original(usize),
    Patched(usize),
}

pub fn inspect_file(path: &Path) -> Result<PatchState> {
    let path = validate_target(path)?;
    let bytes = fs::read(&path).with_context(|| format!("无法读取 {}", path.display()))?;
    Ok(inspect_bytes(&bytes))
}

pub fn enable_file(path: &Path) -> Result<EnableOutcome> {
    let path = validate_target(path)?;
    if win32::is_target_running()? {
        bail!("游戏仍在运行。请完全关闭 isaac-ng.exe 后重试");
    }

    // Re-read and reclassify immediately before preparing the replacement.
    let before = fs::read(&path).with_context(|| format!("无法读取 {}", path.display()))?;
    let after = match patch_bytes(&before)? {
        Some(bytes) => bytes,
        None => return Ok(EnableOutcome::AlreadyEnabled),
    };
    let backup_path = commit_patch(&path, &before, &after)?;

    let installed = fs::read(&path).with_context(|| format!("无法复验 {}", path.display()))?;
    ensure!(
        inspect_bytes(&installed) == PatchState::Enabled && installed == after,
        "补丁文件复验失败；原文件备份位于 {}",
        backup_path.display()
    );
    Ok(EnableOutcome::Patched { backup_path })
}

pub fn locate_steam_game_from_roots(steam_roots: &[PathBuf]) -> Result<PathBuf> {
    let mut libraries = Vec::new();
    let mut seen_libraries = HashSet::new();
    for root in steam_roots {
        add_unique_path(&mut libraries, &mut seen_libraries, root.clone());
        let library_file = root.join("steamapps").join("libraryfolders.vdf");
        let Ok(text) = fs::read_to_string(&library_file) else {
            continue;
        };
        for value in keyvalues_values(&text, "path")? {
            add_unique_path(&mut libraries, &mut seen_libraries, PathBuf::from(value));
        }
    }

    let mut candidates = Vec::new();
    let mut seen_candidates = HashSet::new();
    for library in libraries {
        let steamapps = library.join("steamapps");
        let manifest = steamapps.join(format!("appmanifest_{STEAM_APP_ID}.acf"));
        let Ok(text) = fs::read_to_string(&manifest) else {
            continue;
        };
        let app_ids = keyvalues_values(&text, "appid")?;
        if app_ids.len() != 1 || app_ids[0] != STEAM_APP_ID {
            continue;
        }
        let install_dirs = keyvalues_values(&text, "installdir")?;
        if install_dirs.len() != 1 {
            continue;
        }
        let install_dir = safe_relative_install_dir(&install_dirs[0])?;
        let common = steamapps.join("common");
        let candidate = common.join(install_dir).join(TARGET_NAME);
        if !candidate.is_file() {
            continue;
        }
        let canonical_common = common
            .canonicalize()
            .with_context(|| format!("无法解析 Steam common 目录 {}", common.display()))?;
        let canonical_candidate = candidate
            .canonicalize()
            .with_context(|| format!("无法解析游戏路径 {}", candidate.display()))?;
        ensure!(
            canonical_candidate.starts_with(&canonical_common),
            "Steam manifest 中的游戏路径越出了 steamapps/common"
        );
        add_unique_path(&mut candidates, &mut seen_candidates, canonical_candidate);
    }

    match candidates.as_slice() {
        [path] => Ok(path.clone()),
        [] => bail!("没有在 Steam libraryfolders.vdf 中找到 App 250900 的 isaac-ng.exe"),
        _ => bail!("发现多个 Steam App 250900 安装，无法安全选择要修改的 isaac-ng.exe"),
    }
}

fn validate_target(path: &Path) -> Result<PathBuf> {
    let canonical = path
        .canonicalize()
        .with_context(|| format!("无法解析游戏路径 {}", path.display()))?;
    ensure!(
        canonical
            .file_name()
            .and_then(|name| name.to_str())
            .is_some_and(|name| name.eq_ignore_ascii_case(TARGET_NAME)),
        "目标文件名必须是 {TARGET_NAME}"
    );
    ensure!(canonical.is_file(), "目标不是普通文件");
    let pe = PeInfo::read(&canonical).context("游戏文件不是有效 PE")?;
    ensure!(
        pe.machine == IMAGE_FILE_MACHINE_I386 && !pe.is_dll,
        "游戏文件必须是 x86 PE 可执行文件"
    );
    Ok(canonical)
}

fn inspect_bytes(bytes: &[u8]) -> PatchState {
    let gate = classify_site(bytes, MOD_GATE_ORIGINAL, MOD_GATE_PATCHED, "Mod 门禁");
    let analytics = classify_site(bytes, ANALYTICS_ORIGINAL, ANALYTICS_PATCHED, "analytics");
    let (gate, analytics) = match (gate, analytics) {
        (Ok(gate), Ok(analytics)) => (gate, analytics),
        (gate, analytics) => {
            let errors = gate
                .err()
                .into_iter()
                .chain(analytics.err())
                .collect::<Vec<_>>();
            return PatchState::Unsupported(errors.join("；"));
        }
    };
    match (gate, analytics) {
        (SiteState::Patched(_), SiteState::Patched(_)) => PatchState::Enabled,
        (SiteState::Original(_), SiteState::Original(_)) => PatchState::Disabled,
        _ => PatchState::Partial,
    }
}

fn patch_bytes(bytes: &[u8]) -> Result<Option<Vec<u8>>> {
    let gate = classify_site(bytes, MOD_GATE_ORIGINAL, MOD_GATE_PATCHED, "Mod 门禁")
        .map_err(anyhow::Error::msg)?;
    let analytics = classify_site(bytes, ANALYTICS_ORIGINAL, ANALYTICS_PATCHED, "analytics")
        .map_err(anyhow::Error::msg)?;
    if matches!(gate, SiteState::Patched(_)) && matches!(analytics, SiteState::Patched(_)) {
        return Ok(None);
    }

    let mut patched = bytes.to_vec();
    if let SiteState::Original(offset) = gate {
        patched[offset + 3..offset + 5].copy_from_slice(&[0x90, 0x90]);
        patched[offset + 8..offset + 10].copy_from_slice(&[0x90, 0x90]);
        patched[offset + 13..offset + 15].copy_from_slice(&[0x90, 0x90]);
    }
    if let SiteState::Original(offset) = analytics {
        patched[offset] = 0xC3;
    }
    ensure!(
        inspect_bytes(&patched) == PatchState::Enabled,
        "生成的联机 Mod 补丁未通过内存复验"
    );
    Ok(Some(patched))
}

fn classify_site(
    bytes: &[u8],
    original: &[u8],
    patched: &[u8],
    label: &str,
) -> std::result::Result<SiteState, String> {
    let original_offsets = pattern_offsets(bytes, original);
    let patched_offsets = pattern_offsets(bytes, patched);
    match (original_offsets.as_slice(), patched_offsets.as_slice()) {
        ([offset], []) => Ok(SiteState::Original(*offset)),
        ([], [offset]) => Ok(SiteState::Patched(*offset)),
        _ => Err(format!(
            "{label}特征不唯一或不受支持（原始 {}，已补丁 {}）",
            original_offsets.len(),
            patched_offsets.len()
        )),
    }
}

fn pattern_offsets(bytes: &[u8], pattern: &[u8]) -> Vec<usize> {
    if pattern.is_empty() || bytes.len() < pattern.len() {
        return Vec::new();
    }
    (0..=bytes.len() - pattern.len())
        .filter(|offset| bytes[*offset..*offset + pattern.len()] == *pattern)
        .collect()
}

fn commit_patch(path: &Path, before: &[u8], after: &[u8]) -> Result<PathBuf> {
    commit_patch_with(path, before, after, |replaced, replacement| {
        ensure!(
            !win32::is_target_running()?,
            "游戏在准备补丁期间启动了；已取消文件替换"
        );
        win32::atomic_replace(replaced, replacement)
    })
}

fn commit_patch_with<F>(path: &Path, before: &[u8], after: &[u8], replace: F) -> Result<PathBuf>
where
    F: FnOnce(&Path, &Path) -> Result<()>,
{
    let backup_path = ensure_backup(path, before)?;
    let parent = path.parent().context("游戏路径没有父目录")?;
    let mut temp = Builder::new()
        .prefix(".isaac-sync-patch-")
        .tempfile_in(parent)
        .context("无法在游戏目录创建补丁临时文件")?;
    temp.write_all(after).context("无法写入补丁临时文件")?;
    temp.as_file().sync_all().context("无法同步补丁临时文件")?;
    let current = fs::read(path).context("原子替换前无法重新读取游戏文件")?;
    ensure!(
        current == before,
        "游戏文件在准备补丁期间发生变化；已取消文件替换"
    );
    let (temp_file, temp_path) = temp.keep().context("无法保留补丁临时文件")?;
    drop(temp_file);
    if let Err(error) = replace(path, &temp_path) {
        let _ = fs::remove_file(&temp_path);
        let current = fs::read(path).context("原子替换失败后无法复验游戏文件")?;
        ensure!(
            current == before,
            "原子替换失败且游戏文件不再等于补丁前内容；请不要启动游戏，并使用备份 {} 恢复",
            backup_path.display()
        );
        return Err(error).context("原子替换游戏文件失败；已确认原文件仍为补丁前内容");
    }
    Ok(backup_path)
}

fn ensure_backup(path: &Path, bytes: &[u8]) -> Result<PathBuf> {
    let file_name = path
        .file_name()
        .and_then(|name| name.to_str())
        .context("游戏文件名不是有效 Unicode")?;
    let parent = path.parent().context("游戏路径没有父目录")?;
    let primary = parent.join(format!("{file_name}.bak"));
    if backup_matches(&primary, bytes)? {
        return Ok(primary);
    }
    if !primary.exists() {
        write_new_backup(&primary, bytes)?;
        return Ok(primary);
    }

    let timestamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .context("系统时间早于 UNIX epoch")?
        .as_secs();
    for suffix in 0..1_000_u16 {
        let discriminator = if suffix == 0 {
            timestamp.to_string()
        } else {
            format!("{timestamp}-{suffix}")
        };
        let candidate = parent.join(format!("{file_name}.{discriminator}.bak"));
        match write_new_backup(&candidate, bytes) {
            Ok(()) => return Ok(candidate),
            Err(error)
                if error
                    .downcast_ref::<std::io::Error>()
                    .is_some_and(|io| io.kind() == std::io::ErrorKind::AlreadyExists) =>
            {
                continue;
            }
            Err(error) => return Err(error),
        }
    }
    bail!("无法为游戏文件分配唯一备份名")
}

fn backup_matches(path: &Path, expected: &[u8]) -> Result<bool> {
    if !path.exists() {
        return Ok(false);
    }
    Ok(fs::read(path).with_context(|| format!("无法读取已有备份 {}", path.display()))? == expected)
}

fn write_new_backup(path: &Path, bytes: &[u8]) -> Result<()> {
    let mut file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(path)
        .with_context(|| format!("无法创建备份 {}", path.display()))?;
    file.write_all(bytes)
        .with_context(|| format!("无法写入备份 {}", path.display()))?;
    file.sync_all()
        .with_context(|| format!("无法同步备份 {}", path.display()))?;
    Ok(())
}

fn safe_relative_install_dir(value: &str) -> Result<PathBuf> {
    let path = PathBuf::from(value);
    ensure!(!path.as_os_str().is_empty(), "Steam installdir 为空");
    ensure!(
        path.components()
            .all(|component| matches!(component, Component::Normal(_))),
        "Steam installdir 不是安全的相对路径"
    );
    Ok(path)
}

fn add_unique_path(paths: &mut Vec<PathBuf>, seen: &mut HashSet<String>, path: PathBuf) {
    let key = path.to_string_lossy().replace('/', "\\").to_lowercase();
    if seen.insert(key) {
        paths.push(path);
    }
}

#[derive(Clone, Debug, Eq, PartialEq)]
enum KvToken {
    String(String),
    Open,
    Close,
}

fn keyvalues_values(text: &str, key: &str) -> Result<Vec<String>> {
    let tokens = tokenize_keyvalues(text)?;
    let mut values = Vec::new();
    for pair in tokens.windows(2) {
        if let [KvToken::String(candidate), KvToken::String(value)] = pair
            && candidate.eq_ignore_ascii_case(key)
        {
            values.push(value.clone());
        }
    }
    Ok(values)
}

fn tokenize_keyvalues(text: &str) -> Result<Vec<KvToken>> {
    let mut chars = text.chars().peekable();
    let mut tokens = Vec::new();
    while let Some(ch) = chars.next() {
        match ch {
            '\u{feff}' | ' ' | '\t' | '\r' | '\n' => {}
            '{' => tokens.push(KvToken::Open),
            '}' => tokens.push(KvToken::Close),
            '/' if chars.peek() == Some(&'/') => {
                chars.next();
                for comment in chars.by_ref() {
                    if comment == '\n' {
                        break;
                    }
                }
            }
            '"' => {
                let mut value = String::new();
                let mut terminated = false;
                while let Some(next) = chars.next() {
                    match next {
                        '"' => {
                            terminated = true;
                            break;
                        }
                        '\\' => match chars.next() {
                            Some('\\') => value.push('\\'),
                            Some('"') => value.push('"'),
                            Some('n') => value.push('\n'),
                            Some('t') => value.push('\t'),
                            Some(other) => {
                                value.push('\\');
                                value.push(other);
                            }
                            None => bail!("Steam VDF 字符串以转义符结束"),
                        },
                        other => value.push(other),
                    }
                }
                ensure!(terminated, "Steam VDF 字符串未闭合");
                tokens.push(KvToken::String(value));
            }
            _ => bail!("Steam VDF 包含不受支持的未引用 token"),
        }
    }
    Ok(tokens)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn disabled_bytes() -> Vec<u8> {
        let mut bytes = vec![0xCC; 31];
        bytes.extend_from_slice(MOD_GATE_ORIGINAL);
        bytes.extend_from_slice(&[0xCC; 17]);
        bytes.extend_from_slice(ANALYTICS_ORIGINAL);
        bytes
    }

    #[test]
    fn patch_state_covers_disabled_enabled_and_partial_images() {
        let disabled = disabled_bytes();
        assert_eq!(inspect_bytes(&disabled), PatchState::Disabled);
        let enabled = patch_bytes(&disabled).unwrap().unwrap();
        assert_eq!(inspect_bytes(&enabled), PatchState::Enabled);
        assert!(patch_bytes(&enabled).unwrap().is_none());

        let mut gate_only = disabled.clone();
        let gate = pattern_offsets(&gate_only, MOD_GATE_ORIGINAL)[0];
        gate_only[gate..gate + MOD_GATE_PATCHED.len()].copy_from_slice(MOD_GATE_PATCHED);
        assert_eq!(inspect_bytes(&gate_only), PatchState::Partial);
        assert_eq!(
            inspect_bytes(&patch_bytes(&gate_only).unwrap().unwrap()),
            PatchState::Enabled
        );

        let mut analytics_only = disabled;
        let analytics = pattern_offsets(&analytics_only, ANALYTICS_ORIGINAL)[0];
        analytics_only[analytics] = 0xC3;
        assert_eq!(inspect_bytes(&analytics_only), PatchState::Partial);
        assert_eq!(
            inspect_bytes(&patch_bytes(&analytics_only).unwrap().unwrap()),
            PatchState::Enabled
        );
    }

    #[test]
    fn unsupported_patterns_fail_closed() {
        assert!(matches!(
            inspect_bytes(b"not a game"),
            PatchState::Unsupported(_)
        ));
        assert!(patch_bytes(b"not a game").is_err());

        let mut duplicate = disabled_bytes();
        duplicate.extend_from_slice(MOD_GATE_ORIGINAL);
        assert!(matches!(
            inspect_bytes(&duplicate),
            PatchState::Unsupported(_)
        ));

        let truncated = &MOD_GATE_ORIGINAL[..MOD_GATE_ORIGINAL.len() - 1];
        assert!(matches!(
            inspect_bytes(truncated),
            PatchState::Unsupported(_)
        ));
    }

    #[test]
    fn scanner_includes_the_last_possible_offset() {
        let mut bytes = vec![0xCC; 5];
        bytes.extend_from_slice(ANALYTICS_ORIGINAL);
        assert_eq!(
            pattern_offsets(&bytes, ANALYTICS_ORIGINAL),
            vec![bytes.len() - ANALYTICS_ORIGINAL.len()]
        );
    }

    #[test]
    fn commit_creates_backup_rotates_stale_backup_and_preserves_on_failure() {
        let temp = tempfile::tempdir().unwrap();
        let target = temp.path().join(TARGET_NAME);
        fs::write(&target, b"original-one").unwrap();
        let backup = commit_patch_with(&target, b"original-one", b"patched-one", |from, to| {
            win32::atomic_replace(from, to)
        })
        .unwrap();
        assert_eq!(fs::read(&target).unwrap(), b"patched-one");
        assert_eq!(fs::read(&backup).unwrap(), b"original-one");

        fs::write(&target, b"original-two").unwrap();
        let rotated = commit_patch_with(&target, b"original-two", b"patched-two", |from, to| {
            win32::atomic_replace(from, to)
        })
        .unwrap();
        assert_ne!(rotated, backup);
        assert_eq!(fs::read(&backup).unwrap(), b"original-one");
        assert_eq!(fs::read(&rotated).unwrap(), b"original-two");

        fs::write(&target, b"original-three").unwrap();
        let error = commit_patch_with(&target, b"original-three", b"patched-three", |_, _| {
            bail!("injected replace failure")
        })
        .unwrap_err();
        assert!(format!("{error:#}").contains("injected replace failure"));
        assert_eq!(fs::read(&target).unwrap(), b"original-three");
    }

    #[test]
    fn steam_locator_supports_non_default_library_and_rejects_ambiguity() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path().join("Steam");
        let library = temp.path().join("Steam Library");
        fs::create_dir_all(root.join("steamapps")).unwrap();
        fs::create_dir_all(library.join("steamapps/common/Isaac")).unwrap();
        let escaped = library.to_string_lossy().replace('\\', "\\\\");
        fs::write(
            root.join("steamapps/libraryfolders.vdf"),
            format!(
                "\"libraryfolders\"\n{{\n\"1\" {{ \"path\" \"{escaped}\" \"apps\" {{ \"250900\" \"1\" }} }}\n}}"
            ),
        )
        .unwrap();
        fs::write(
            library.join("steamapps/appmanifest_250900.acf"),
            "\"AppState\" { \"appid\" \"250900\" \"installdir\" \"Isaac\" }",
        )
        .unwrap();
        let game = library.join("steamapps/common/Isaac/isaac-ng.exe");
        fs::write(&game, b"fixture").unwrap();
        assert_eq!(
            locate_steam_game_from_roots(std::slice::from_ref(&root)).unwrap(),
            game.canonicalize().unwrap()
        );

        fs::create_dir_all(root.join("steamapps/common/OtherIsaac")).unwrap();
        fs::write(
            root.join("steamapps/appmanifest_250900.acf"),
            "\"AppState\" { \"appid\" \"250900\" \"installdir\" \"OtherIsaac\" }",
        )
        .unwrap();
        fs::write(
            root.join("steamapps/common/OtherIsaac/isaac-ng.exe"),
            b"fixture",
        )
        .unwrap();
        assert!(
            locate_steam_game_from_roots(std::slice::from_ref(&root))
                .unwrap_err()
                .to_string()
                .contains("多个")
        );
    }

    #[test]
    fn steam_manifest_rejects_parent_traversal_and_missing_install() {
        assert!(safe_relative_install_dir("../outside").is_err());
        assert!(safe_relative_install_dir("C:\\outside").is_err());
        let temp = tempfile::tempdir().unwrap();
        assert!(
            locate_steam_game_from_roots(&[temp.path().to_path_buf()])
                .unwrap_err()
                .to_string()
                .contains("没有")
        );
    }

    #[test]
    #[ignore = "requires ISAAC_SYNC_GAME_EXE and only patches a temporary copy"]
    fn real_game_copy_accepts_reference_patterns_and_full_patch() {
        let source = PathBuf::from(
            std::env::var_os("ISAAC_SYNC_GAME_EXE")
                .expect("ISAAC_SYNC_GAME_EXE must point to a real isaac-ng.exe"),
        );
        let temp = tempfile::tempdir().unwrap();
        let target = temp.path().join(TARGET_NAME);
        fs::copy(&source, &target).unwrap();
        validate_target(&target).unwrap();

        // Normalize the disposable copy to the known unpatched form even when the
        // installed game is already patched.
        let mut bytes = fs::read(&target).unwrap();
        match classify_site(&bytes, MOD_GATE_ORIGINAL, MOD_GATE_PATCHED, "Mod 门禁").unwrap() {
            SiteState::Original(_) => {}
            SiteState::Patched(offset) => {
                bytes[offset..offset + MOD_GATE_ORIGINAL.len()].copy_from_slice(MOD_GATE_ORIGINAL)
            }
        }
        match classify_site(&bytes, ANALYTICS_ORIGINAL, ANALYTICS_PATCHED, "analytics").unwrap() {
            SiteState::Original(_) => {}
            SiteState::Patched(offset) => bytes[offset] = ANALYTICS_ORIGINAL[0],
        }
        fs::write(&target, &bytes).unwrap();
        assert_eq!(inspect_file(&target).unwrap(), PatchState::Disabled);

        let patched = patch_bytes(&bytes).unwrap().unwrap();
        let backup = commit_patch_with(&target, &bytes, &patched, |from, to| {
            win32::atomic_replace(from, to)
        })
        .unwrap();
        assert_eq!(inspect_file(&target).unwrap(), PatchState::Enabled);
        assert_eq!(fs::read(backup).unwrap(), bytes);
    }
}
