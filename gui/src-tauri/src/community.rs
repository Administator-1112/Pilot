use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::thread;

use crate::sdcard::{self, PilotModuleItem};

#[cfg(target_os = "windows")]
use std::os::windows::process::CommandExt;

#[cfg(target_os = "windows")]
const CREATE_NO_WINDOW: u32 = 0x08000000;

const OFFICIAL_MODULES_URL: &str =
    "https://raw.githubusercontent.com/Himpq/Pilot/main/modules/modules.json";
const COMMUNITY_URL: &str =
    "https://raw.githubusercontent.com/Himpq/Pilot/main/community.json";

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ModuleI18nText {
    #[serde(default)]
    pub name: String,
    #[serde(default)]
    pub description: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct OfficialModuleEntry {
    pub id: String,
    pub name: String,
    #[serde(default)]
    pub version: String,
    #[serde(default, alias = "release_tag")]
    pub release_tag: String,
    #[serde(default)]
    pub abi: u32,
    #[serde(default)]
    pub devices: Vec<String>,
    #[serde(default)]
    pub modules: Vec<String>,
    #[serde(default)]
    pub requires: Vec<String>,
    #[serde(default)]
    pub repo: String,
    #[serde(default)]
    pub releases: String,
    #[serde(default, alias = "download_url")]
    pub download_url: String,
    #[serde(default, alias = "size_bytes")]
    pub size_bytes: u64,
    #[serde(default)]
    pub sha256: String,
    #[serde(default)]
    pub description: String,
    #[serde(default)]
    pub i18n: HashMap<String, ModuleI18nText>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CommunityModuleEntry {
    pub id: String,
    pub name: String,
    #[serde(default)]
    pub author: String,
    #[serde(default)]
    pub version: String,
    #[serde(default, alias = "release_tag")]
    pub release_tag: String,
    #[serde(default)]
    pub repo: String,
    #[serde(default)]
    pub releases: String,
    #[serde(default, alias = "download_url")]
    pub download_url: String,
    #[serde(default, alias = "size_bytes")]
    pub size_bytes: u64,
    #[serde(default)]
    pub sha256: String,
    #[serde(default)]
    pub models: Vec<String>,
    #[serde(default)]
    pub firmware: Vec<String>,
    #[serde(default)]
    pub abi: u32,
    #[serde(default)]
    pub requires: Vec<String>,
    #[serde(default)]
    pub status: String,
    #[serde(default)]
    pub description: String,
    #[serde(default)]
    pub notes: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct CommunityPortEntry {
    pub id: String,
    pub name: String,
    #[serde(default)]
    pub author: String,
    #[serde(default)]
    pub version: String,
    #[serde(default, alias = "release_tag")]
    pub release_tag: String,
    #[serde(default)]
    pub repo: String,
    #[serde(default)]
    pub releases: String,
    #[serde(default, alias = "download_url")]
    pub download_url: String,
    #[serde(default, alias = "model_id")]
    pub model_id: String,
    #[serde(default)]
    pub camera: String,
    #[serde(default)]
    pub firmware: Vec<String>,
    #[serde(default)]
    pub abi: u32,
    #[serde(default, alias = "cp_uipc")]
    pub cp_uipc: String,
    #[serde(default)]
    pub status: String,
    #[serde(default)]
    pub description: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct CommunityCatalog {
    pub official_source: String,
    pub community_source: String,
    pub official_modules: Vec<OfficialModuleEntry>,
    pub community_modules: Vec<CommunityModuleEntry>,
    pub ports: Vec<CommunityPortEntry>,
    pub error: String,
}

#[derive(Debug, Deserialize)]
struct OfficialIndexFile {
    #[serde(default)]
    modules: Vec<OfficialModuleEntry>,
}

#[derive(Debug, Deserialize)]
struct CommunityFile {
    #[serde(default)]
    ports: Vec<CommunityPortEntry>,
    #[serde(default)]
    modules: Vec<CommunityModuleEntry>,
}

fn find_vendor_root() -> Option<PathBuf> {
    let check_dir = |d: &Path| -> Option<PathBuf> {
        if d.join("community.json").is_file() {
            return Some(d.to_path_buf());
        }
        let vendor = d.join("_vendor").join("Himpq-Pilot");
        if vendor.join("community.json").is_file() {
            return Some(vendor);
        }
        None
    };

    if let Ok(exe) = std::env::current_exe() {
        if let Some(exe_dir) = exe.parent() {
            let portable = exe_dir.join("runtime").join("pilot");
            if portable.join("community.json").is_file() {
                return Some(portable);
            }
        }
        let mut cur = exe.parent();
        for _ in 0..8 {
            if let Some(d) = cur {
                if let Some(found) = check_dir(d) {
                    return Some(found);
                }
                cur = d.parent();
            } else {
                break;
            }
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        let mut cur: Option<&Path> = Some(cwd.as_path());
        for _ in 0..6 {
            if let Some(d) = cur {
                if let Some(found) = check_dir(d) {
                    return Some(found);
                }
                cur = d.parent();
            } else {
                break;
            }
        }
    }
    None
}

fn curl_get(url: &str) -> Result<String, String> {
    let mut cmd = Command::new("curl.exe");
    cmd.args([
        "-fsSL",
        "--connect-timeout",
        "6",
        "--max-time",
        "12",
        url,
    ])
    .stdout(Stdio::piped())
    .stderr(Stdio::piped());

    #[cfg(target_os = "windows")]
    cmd.creation_flags(CREATE_NO_WINDOW);

    let out = cmd
        .output()
        .map_err(|e| format!("curl 启动失败: {}", e))?;
    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        return Err(if err.is_empty() {
            format!("HTTP 请求失败 ({})", out.status)
        } else {
            err
        });
    }
    String::from_utf8(out.stdout).map_err(|e| format!("UTF-8 解码失败: {}", e))
}

fn load_json_with_fallback(url: &str, local_path: Option<PathBuf>) -> (Option<String>, String, Option<String>) {
    match curl_get(url) {
        Ok(body) => (Some(body), "remote".to_string(), None),
        Err(remote_err) => {
            if let Some(path) = local_path {
                if let Ok(raw) = fs::read_to_string(&path) {
                    return (
                        Some(raw.trim_start_matches('\u{feff}').to_string()),
                        "local".to_string(),
                        Some(remote_err),
                    );
                }
            }
            (None, "none".to_string(), Some(remote_err))
        }
    }
}

pub fn fetch_community_catalog() -> CommunityCatalog {
    let vendor = find_vendor_root();
    let local_official = vendor.as_ref().map(|v| v.join("modules").join("modules.json"));
    let local_community = vendor.as_ref().map(|v| v.join("community.json"));

    let t_official = thread::spawn(move || load_json_with_fallback(OFFICIAL_MODULES_URL, local_official));
    let t_community = thread::spawn(move || load_json_with_fallback(COMMUNITY_URL, local_community));

    let (off_raw, official_source, off_err) = t_official.join().unwrap_or((None, "none".to_string(), None));
    let (com_raw, community_source, com_err) = t_community.join().unwrap_or((None, "none".to_string(), None));

    let mut errors = Vec::new();
    let mut official_modules = Vec::new();
    if let Some(raw) = off_raw {
        match serde_json::from_str::<OfficialIndexFile>(&raw) {
            Ok(parsed) => official_modules = parsed.modules,
            Err(e) => errors.push(format!("modules.json 解析失败: {}", e)),
        }
    } else if let Some(e) = off_err {
        errors.push(format!("modules.json: {}", e));
    }

    let mut community_modules = Vec::new();
    let mut ports = Vec::new();
    if let Some(raw) = com_raw {
        match serde_json::from_str::<CommunityFile>(&raw) {
            Ok(parsed) => {
                community_modules = parsed.modules;
                ports = parsed.ports;
            }
            Err(e) => errors.push(format!("community.json 解析失败: {}", e)),
        }
    } else if let Some(e) = com_err {
        errors.push(format!("community.json: {}", e));
    }

    CommunityCatalog {
        official_source,
        community_source,
        official_modules,
        community_modules,
        ports,
        error: errors.join(" | "),
    }
}

pub fn open_external_url(url: &str) -> Result<(), String> {
    if !url.starts_with("https://") && !url.starts_with("http://") {
        return Err("仅允许打开 http(s) 链接".to_string());
    }
    #[cfg(target_os = "windows")]
    {
        let mut cmd = Command::new("cmd");
        cmd.args(["/c", "start", "", url])
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .creation_flags(CREATE_NO_WINDOW);
        cmd.spawn()
            .map_err(|e| format!("打开浏览器失败: {}", e))?;
    }
    Ok(())
}

pub fn download_and_install_module(
    drive: &str,
    download_url: &str,
    expected_sha256: &str,
    file_name: Option<&str>,
) -> Result<Vec<PilotModuleItem>, String> {
    if !download_url.starts_with("https://github.com/")
        && !download_url.starts_with("https://objects.githubusercontent.com/")
        && !download_url.starts_with("https://raw.githubusercontent.com/")
    {
        return Err("仅支持从 GitHub 官方地址下载模块".to_string());
    }

    let derived_name = file_name
        .filter(|s| !s.trim().is_empty())
        .or_else(|| download_url.rsplit('/').next())
        .ok_or_else(|| "无法解析模块文件名".to_string())?;
    if !derived_name.to_lowercase().ends_with(".so")
        || derived_name.contains('/')
        || derived_name.contains('\\')
        || derived_name.contains("..")
    {
        return Err(format!("仅支持直接安装 .so 文件: {}", derived_name));
    }

    let tmp_dir = std::env::temp_dir().join("pilot-gui-dl");
    fs::create_dir_all(&tmp_dir).map_err(|e| format!("创建临时目录失败: {}", e))?;
    let tmp_file = tmp_dir.join(derived_name);
    let _ = fs::remove_file(&tmp_file);

    let mut cmd = Command::new("curl.exe");
    cmd.args([
        "-fsSL",
        "--connect-timeout",
        "10",
        "--max-time",
        "60",
        "-o",
        tmp_file.to_string_lossy().as_ref(),
        download_url,
    ])
    .stdout(Stdio::piped())
    .stderr(Stdio::piped());

    #[cfg(target_os = "windows")]
    cmd.creation_flags(CREATE_NO_WINDOW);

    let out = cmd
        .output()
        .map_err(|e| format!("启动下载失败: {}", e))?;
    if !out.status.success() {
        let _ = fs::remove_file(&tmp_file);
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        return Err(if err.is_empty() {
            format!("下载失败 ({})", out.status)
        } else {
            format!("下载失败: {}", err)
        });
    }

    let bytes = fs::read(&tmp_file).map_err(|e| {
        let _ = fs::remove_file(&tmp_file);
        format!("读取下载文件失败: {}", e)
    })?;

    if !expected_sha256.trim().is_empty() {
        let actual = format!("{:x}", Sha256::digest(&bytes));
        let want = expected_sha256.trim().to_lowercase();
        if actual != want {
            let _ = fs::remove_file(&tmp_file);
            return Err(format!(
                "SHA-256 校验失败，已中止安装 (期望 {}..., 实际 {}...)",
                &want[..want.len().min(12)],
                &actual[..actual.len().min(12)]
            ));
        }
    }

    let res = sdcard::install_module(drive, &tmp_file.to_string_lossy(), true);
    let _ = fs::remove_file(&tmp_file);
    res
}
