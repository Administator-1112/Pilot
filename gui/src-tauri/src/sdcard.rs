use chrono::{DateTime, Local};
use serde::Serialize;
use serde_json::{Map, Value};
use sha2::{Digest, Sha256};
use std::collections::BTreeSet;
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct PilotModuleItem {
    pub name: String,
    pub enabled: bool,
    pub in_config: bool,
    pub on_disk: bool,
    pub size_bytes: u64,
    pub sha256: String,
    pub sha256_short: String,
    pub modified_at: String,
    pub has_module_log: bool,
    pub module_log_bytes: u64,
}

fn pilot_dir_from_drive(drive: &str) -> PathBuf {
    let trimmed = drive.trim_end_matches('\\').trim_end_matches('/');
    PathBuf::from(format!("{trimmed}\\pilot"))
}

fn load_modules_map(pilot_dir: &Path) -> Result<Map<String, Value>, String> {
    let cfg_path = pilot_dir.join("modules.json");
    if !cfg_path.is_file() {
        return Ok(Map::new());
    }
    let text = fs::read_to_string(&cfg_path)
        .map_err(|e| format!("读取 modules.json 失败: {e}"))?;
    let val: Value = serde_json::from_str(&text)
        .map_err(|e| format!("解析 modules.json 失败: {e}"))?;
    let mods = val
        .get("modules")
        .and_then(|v| v.as_object())
        .cloned()
        .unwrap_or_default();
    Ok(mods)
}

fn save_modules_map(pilot_dir: &Path, mods: &Map<String, Value>) -> Result<(), String> {
    fs::create_dir_all(pilot_dir).map_err(|e| format!("创建 pilot 目录失败: {e}"))?;
    let cfg_path = pilot_dir.join("modules.json");
    if cfg_path.is_file() {
        let bak_path = pilot_dir.join("modules.json.bak");
        let _ = fs::copy(&cfg_path, &bak_path);
    }
    let mut root = Map::new();
    root.insert("modules".to_string(), Value::Object(mods.clone()));
    let pretty = serde_json::to_string_pretty(&Value::Object(root))
        .map_err(|e| format!("序列化 modules.json 失败: {e}"))?;
    fs::write(&cfg_path, format!("{pretty}\n"))
        .map_err(|e| format!("写入 modules.json 失败: {e}"))?;
    Ok(())
}

fn sha256_hex(path: &Path) -> String {
    let mut f = match File::open(path) {
        Ok(f) => f,
        Err(_) => return String::new(),
    };
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 32768];
    loop {
        match f.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => hasher.update(&buf[..n]),
            Err(_) => return String::new(),
        }
    }
    format!("{:x}", hasher.finalize())
}

pub fn quick_module_counts(pilot_dir: &Path) -> (usize, usize) {
    let enabled = load_modules_map(pilot_dir)
        .map(|m| m.values().filter(|v| v.as_bool() == Some(true)).count())
        .unwrap_or(0);
    let total_so = fs::read_dir(pilot_dir)
        .map(|rd| {
            rd.filter_map(|e| e.ok())
                .filter(|e| {
                    e.path()
                        .extension()
                        .and_then(|s| s.to_str())
                        .map(|s| s.eq_ignore_ascii_case("so"))
                        .unwrap_or(false)
                })
                .count()
        })
        .unwrap_or(0);
    (enabled, total_so)
}

pub fn list_modules(drive: &str) -> Result<Vec<PilotModuleItem>, String> {
    let pilot_dir = pilot_dir_from_drive(drive);
    if !pilot_dir.is_dir() {
        return Err(format!("{} 不存在", pilot_dir.display()));
    }

    let mods = load_modules_map(&pilot_dir)?;
    let mut ordered_names: Vec<String> = mods.keys().cloned().collect();
    let mut seen: BTreeSet<String> = ordered_names.iter().cloned().collect();

    if let Ok(rd) = fs::read_dir(&pilot_dir) {
        let mut extra: Vec<String> = rd
            .filter_map(|e| e.ok())
            .filter_map(|e| {
                let name = e.file_name().to_string_lossy().to_string();
                if name.ends_with(".so") && !seen.contains(&name) {
                    seen.insert(name.clone());
                    Some(name)
                } else {
                    None
                }
            })
            .collect();
        extra.sort();
        ordered_names.extend(extra);
    }

    let mut out = Vec::with_capacity(ordered_names.len());
    for name in ordered_names {
        let in_config = mods.contains_key(&name);
        let enabled = mods.get(&name).and_then(|v| v.as_bool()).unwrap_or(false);
        let so_path = pilot_dir.join(&name);
        let on_disk = so_path.is_file();

        let (size_bytes, modified_at) = if on_disk {
            let meta = fs::metadata(&so_path).ok();
            let sz = meta.as_ref().map(|m| m.len()).unwrap_or(0);
            let mtime = meta
                .and_then(|m| m.modified().ok())
                .map(|t| {
                    let dt: DateTime<Local> = t.into();
                    dt.format("%m-%d %H:%M").to_string()
                })
                .unwrap_or_default();
            (sz, mtime)
        } else {
            (0, String::new())
        };
        let full_hash = if on_disk {
            sha256_hex(&so_path)
        } else {
            String::new()
        };
        let short_hash: String = full_hash.chars().take(12).collect();

        let stem = name.trim_end_matches(".so");
        let mlog_path = pilot_dir.join("modules").join(stem).join("module.log");
        let (has_module_log, module_log_bytes) = match fs::metadata(&mlog_path) {
            Ok(m) if m.is_file() => (true, m.len()),
            _ => (false, 0),
        };

        out.push(PilotModuleItem {
            name,
            enabled,
            in_config,
            on_disk,
            size_bytes,
            sha256: full_hash,
            sha256_short: short_hash,
            modified_at,
            has_module_log,
            module_log_bytes,
        });
    }
    Ok(out)
}

pub fn toggle_module(drive: &str, name: &str, enabled: bool) -> Result<Vec<PilotModuleItem>, String> {
    let pilot_dir = pilot_dir_from_drive(drive);
    let mut mods = load_modules_map(&pilot_dir)?;
    mods.insert(name.to_string(), Value::Bool(enabled));
    save_modules_map(&pilot_dir, &mods)?;
    list_modules(drive)
}

pub fn remove_module(drive: &str, name: &str) -> Result<Vec<PilotModuleItem>, String> {
    if !name.ends_with(".so") || name.contains('\\') || name.contains('/') || name.contains("..") {
        return Err("非法模块文件名".to_string());
    }
    let pilot_dir = pilot_dir_from_drive(drive);
    let so_path = pilot_dir.join(name);
    if so_path.is_file() {
        fs::remove_file(&so_path).map_err(|e| format!("删除文件失败: {e}"))?;
    }
    let mut mods = load_modules_map(&pilot_dir)?;
    mods.shift_remove(name);
    save_modules_map(&pilot_dir, &mods)?;
    list_modules(drive)
}

pub fn install_module(
    drive: &str,
    src_path: &str,
    enable: bool,
) -> Result<Vec<PilotModuleItem>, String> {
    let src = Path::new(src_path);
    if !src.is_file() {
        return Err("源文件不存在".to_string());
    }
    let file_name = src
        .file_name()
        .and_then(|s| s.to_str())
        .ok_or_else(|| "无法识别文件名".to_string())?;
    if !file_name.ends_with(".so") {
        return Err("仅支持导入 .so 模块文件".to_string());
    }

    let pilot_dir = pilot_dir_from_drive(drive);
    fs::create_dir_all(&pilot_dir).map_err(|e| format!("创建 pilot 目录失败: {e}"))?;
    let dst = pilot_dir.join(file_name);
    fs::copy(src, &dst).map_err(|e| format!("复制模块到 SD 卡失败: {e}"))?;

    let mut mods = load_modules_map(&pilot_dir)?;
    mods.insert(file_name.to_string(), Value::Bool(enable));
    save_modules_map(&pilot_dir, &mods)?;
    list_modules(drive)
}

pub fn backup_modules_json(drive: &str) -> Result<String, String> {
    let pilot_dir = pilot_dir_from_drive(drive);
    let cfg = pilot_dir.join("modules.json");
    if !cfg.is_file() {
        return Err("未找到 modules.json".to_string());
    }
    let ts = Local::now().format("%Y%m%d_%H%M%S");
    let bak = pilot_dir.join(format!("modules.json.{ts}.bak"));
    fs::copy(&cfg, &bak).map_err(|e| format!("备份失败: {e}"))?;
    Ok(bak.display().to_string())
}

pub fn read_log_tail(drive: &str, module_name: Option<&str>, max_lines: usize) -> Result<String, String> {
    let pilot_dir = pilot_dir_from_drive(drive);
    let log_path = match module_name {
        Some(name) if !name.is_empty() && name != "__main__" => {
            let stem = name.trim_end_matches(".so");
            pilot_dir.join("modules").join(stem).join("module.log")
        }
        _ => pilot_dir.join("log.txt"),
    };

    if !log_path.is_file() {
        return Ok(format!("(暂无日志文件: {})", log_path.display()));
    }

    let mut f = File::open(&log_path).map_err(|e| format!("打开日志失败: {e}"))?;
    let len = f.metadata().map(|m| m.len()).unwrap_or(0);
    let read_window: u64 = 128 * 1024; // Read at most last 128 KB for instant UI
    if len > read_window {
        let _ = f.seek(SeekFrom::End(-(read_window as i64)));
    }
    let mut buf = Vec::new();
    f.read_to_end(&mut buf).map_err(|e| format!("读取日志失败: {e}"))?;
    let text = String::from_utf8_lossy(&buf);
    let lines: Vec<&str> = text.lines().collect();
    let keep = max_lines.max(20).min(1000);
    let start = lines.len().saturating_sub(keep);
    Ok(lines[start..].join("\n"))
}
