use chrono::Local;
use serde::Serialize;
use std::fs;
use std::io::{BufRead, BufReader};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
use tauri::{AppHandle, Emitter};

#[cfg(target_os = "windows")]
use std::os::windows::process::CommandExt;

#[cfg(target_os = "windows")]
const CREATE_NO_WINDOW: u32 = 0x08000000;

static PATCH_RUNNING: AtomicBool = AtomicBool::new(false);

struct RunningGuard;

impl RunningGuard {
    fn acquire() -> Result<Self, String> {
        if PATCH_RUNNING
            .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
            .is_err()
        {
            return Err("已有补丁任务正在执行，请等待当前任务完成".to_string());
        }
        Ok(Self)
    }
}

impl Drop for RunningGuard {
    fn drop(&mut self) {
        PATCH_RUNNING.store(false, Ordering::SeqCst);
    }
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ApPatchInfo {
    pub ready: bool,
    pub model: String,
    pub firmware: String,
    pub baseline_sha256_short: String,
    pub patched_sha256_short: String,
    pub writer_size: u64,
    pub pilot_size: u64,
    pub active_plan_dir: String,
    pub missing_files: Vec<String>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct UipcPatchInfo {
    pub ready: bool,
    pub patch_id: String,
    pub base_sha256_short: String,
    pub patched_sha256_short: String,
    pub writer_size: u64,
    pub windows_desc: String,
    pub missing_files: Vec<String>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct PatchOverview {
    pub workspace_root: String,
    pub vendor_root: String,
    pub python_bin: String,
    pub python_ok: bool,
    pub ap: ApPatchInfo,
    pub uipc: UipcPatchInfo,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct PatchLogEvent {
    pub target: String,
    pub stream: String,
    pub line: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct PatchRunResult {
    pub target: String,
    pub action: String,
    pub ok: bool,
    pub exit_code: i32,
    pub detected_state: String,
    pub can_write: bool,
    pub summary: String,
    pub output: String,
}

fn has_pilot_root_markers(dir: &Path) -> bool {
    dir.join("tools").join("pilot.py").is_file()
        && dir.join("targets").join("a6700").join("patch.json").is_file()
}

/// Returns (pilot_root, data_root)
/// - Portable mode:   (<exe_dir>/runtime/pilot, <exe_dir>/data)
/// - Standalone repo: (<repo_root>, <repo_root>/build)
/// - Workspace repo:  (<workspace>/_vendor/Himpq-Pilot, <workspace>/Pilot/build)
fn find_pilot_roots() -> Option<(PathBuf, PathBuf)> {
    let check_dir = |d: &Path| -> Option<(PathBuf, PathBuf)> {
        if has_pilot_root_markers(d) {
            return Some((d.to_path_buf(), d.join("build")));
        }
        let vendor = d.join("_vendor").join("Himpq-Pilot");
        if has_pilot_root_markers(&vendor) {
            return Some((vendor, d.join("Pilot").join("build")));
        }
        None
    };

    if let Ok(exe) = std::env::current_exe() {
        if let Some(exe_dir) = exe.parent() {
            let portable_pilot = exe_dir.join("runtime").join("pilot");
            if has_pilot_root_markers(&portable_pilot) {
                return Some((portable_pilot, exe_dir.join("data")));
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

fn find_python_bin() -> (String, bool) {
    if let Ok(exe) = std::env::current_exe() {
        if let Some(exe_dir) = exe.parent() {
            let bundled = exe_dir.join("runtime").join("python").join("python.exe");
            if bundled.is_file() {
                return (bundled.to_string_lossy().to_string(), true);
            }
        }
    }
    let candidates = ["python", "python3"];
    for cand in candidates {
        let mut cmd = Command::new(cand);
        cmd.arg("--version")
            .stdout(Stdio::null())
            .stderr(Stdio::null());
        #[cfg(target_os = "windows")]
        cmd.creation_flags(CREATE_NO_WINDOW);
        if let Ok(status) = cmd.status() {
            if status.success() {
                return (cand.to_string(), true);
            }
        }
    }
    ("python".to_string(), false)
}

fn short_hex(s: &str) -> String {
    if s.len() > 16 {
        s[..16].to_string()
    } else {
        s.to_string()
    }
}

fn ap_plans_root(data_root: &Path) -> PathBuf {
    data_root.join("gui-ap-plans")
}

fn state_dir_path(data_root: &Path) -> PathBuf {
    data_root.join("gui-device-state")
}

fn find_latest_ap_plan(data_root: &Path) -> Option<PathBuf> {
    let root = ap_plans_root(data_root);
    let entries = fs::read_dir(root).ok()?;
    let mut dirs: Vec<PathBuf> = entries
        .filter_map(|e| e.ok().map(|x| x.path()))
        .filter(|p| {
            p.is_dir()
                && p.join("patch.json").is_file()
                && p.join("pilot_ap_flash.so").is_file()
                && p.join("pilot.so").is_file()
        })
        .collect();
    dirs.sort();
    dirs.pop()
}

pub fn get_patch_overview() -> PatchOverview {
    let (python_bin, python_ok) = find_python_bin();
    let (vendor, data_root) = match find_pilot_roots() {
        Some(r) => r,
        None => {
            return PatchOverview {
                workspace_root: String::new(),
                vendor_root: String::new(),
                python_bin,
                python_ok,
                ap: ApPatchInfo {
                    ready: false,
                    model: "未知".to_string(),
                    firmware: "-".to_string(),
                    baseline_sha256_short: String::new(),
                    patched_sha256_short: String::new(),
                    writer_size: 0,
                    pilot_size: 0,
                    active_plan_dir: String::new(),
                    missing_files: vec!["runtime/pilot/tools/pilot.py".to_string()],
                },
                uipc: UipcPatchInfo {
                    ready: false,
                    patch_id: "a6700-cp-uipc-v4".to_string(),
                    base_sha256_short: String::new(),
                    patched_sha256_short: String::new(),
                    writer_size: 0,
                    windows_desc: String::new(),
                    missing_files: vec!["runtime/pilot/patch/pilot_cp_flash.so".to_string()],
                },
            };
        }
    };

    let ap_required = [
        ("tools/pilot.py", vendor.join("tools/pilot.py")),
        ("targets/a6700/patch.json", vendor.join("targets/a6700/patch.json")),
        ("patch/pilot_ap_flash.so", vendor.join("patch/pilot_ap_flash.so")),
        ("build/pilot.so", vendor.join("build/pilot.so")),
        ("patch/cpload_run.py", vendor.join("patch/cpload_run.py")),
    ];
    let mut ap_missing = Vec::new();
    for (label, path) in &ap_required {
        if !path.is_file() {
            ap_missing.push((*label).to_string());
        }
    }

    let uipc_required = [
        ("tools/pilot.py", vendor.join("tools/pilot.py")),
        ("targets/a6700/patch.json", vendor.join("targets/a6700/patch.json")),
        ("patch/pilot_cp_flash.so", vendor.join("patch/pilot_cp_flash.so")),
        ("patch/cp_flash.py", vendor.join("patch/cp_flash.py")),
        ("patch/cpload_run.py", vendor.join("patch/cpload_run.py")),
    ];
    let mut uipc_missing = Vec::new();
    for (label, path) in &uipc_required {
        if !path.is_file() {
            uipc_missing.push((*label).to_string());
        }
    }

    let ap_writer_size = fs::metadata(vendor.join("patch/pilot_ap_flash.so"))
        .map(|m| m.len())
        .unwrap_or(0);
    let pilot_size = fs::metadata(vendor.join("build/pilot.so"))
        .map(|m| m.len())
        .unwrap_or(0);
    let cp_writer_size = fs::metadata(vendor.join("patch/pilot_cp_flash.so"))
        .map(|m| m.len())
        .unwrap_or(0);

    let mut model = "Sony ILCE-6700".to_string();
    let mut firmware = "2.00".to_string();
    let mut ap_base_short = String::new();
    let mut ap_patched_short = String::new();
    let mut cp_id = "a6700-cp-uipc-v4".to_string();
    let mut cp_base_short = String::new();
    let mut cp_patched_short = String::new();
    let mut windows_desc = "2 个窗口 (Hook 4B + Handler 568B)".to_string();

    if let Ok(raw) = fs::read_to_string(vendor.join("targets/a6700/patch.json")) {
        let trimmed = raw.trim_start_matches('\u{feff}');
        if let Ok(v) = serde_json::from_str::<serde_json::Value>(trimmed) {
            if let Some(t) = v.get("target") {
                if let Some(s) = t.get("model").and_then(|x| x.as_str()) {
                    model = s.to_string();
                }
                if let Some(s) = t.get("firmware").and_then(|x| x.as_str()) {
                    firmware = s.to_string();
                }
                if let Some(s) = t.get("binary_sha256").and_then(|x| x.as_str()) {
                    ap_base_short = short_hex(s);
                }
                if let Some(s) = t.get("patched_binary_sha256").and_then(|x| x.as_str()) {
                    ap_patched_short = short_hex(s);
                }
            }
            if let Some(cp_patch) = v.get("cp").and_then(|c| c.get("patch")) {
                if let Some(s) = cp_patch.get("id").and_then(|x| x.as_str()) {
                    cp_id = s.to_string();
                }
                if let Some(ct) = cp_patch.get("target") {
                    if let Some(s) = ct.get("sha256").and_then(|x| x.as_str()) {
                        cp_base_short = short_hex(s);
                    }
                    if let Some(s) = ct.get("patched_sha256").and_then(|x| x.as_str()) {
                        cp_patched_short = short_hex(s);
                    }
                }
                if let Some(arr) = cp_patch.get("patches").and_then(|x| x.as_array()) {
                    if arr.len() == 2 {
                        let w0 = arr[0]
                            .get("before")
                            .and_then(|x| x.as_str())
                            .map(|s| s.len() / 2)
                            .unwrap_or(4);
                        let w1 = arr[1]
                            .get("before")
                            .and_then(|x| x.as_str())
                            .map(|s| s.len() / 2)
                            .unwrap_or(568);
                        windows_desc = format!("2 个窗口 (Hook {}B + Handler {}B)", w0, w1);
                    }
                }
            }
        }
    }

    let active_plan_dir = find_latest_ap_plan(&data_root)
        .map(|p| p.to_string_lossy().to_string())
        .unwrap_or_default();

    PatchOverview {
        workspace_root: data_root.to_string_lossy().to_string(),
        vendor_root: vendor.to_string_lossy().to_string(),
        python_bin,
        python_ok,
        ap: ApPatchInfo {
            ready: python_ok && ap_missing.is_empty(),
            model,
            firmware,
            baseline_sha256_short: ap_base_short,
            patched_sha256_short: ap_patched_short,
            writer_size: ap_writer_size,
            pilot_size,
            active_plan_dir,
            missing_files: ap_missing,
        },
        uipc: UipcPatchInfo {
            ready: python_ok && uipc_missing.is_empty(),
            patch_id: cp_id,
            base_sha256_short: cp_base_short,
            patched_sha256_short: cp_patched_short,
            writer_size: cp_writer_size,
            windows_desc,
            missing_files: uipc_missing,
        },
    }
}

fn spawn_and_stream(
    app: &AppHandle,
    target: &str,
    action: &str,
    script: &Path,
    args: &[String],
    cwd: &Path,
) -> Result<(i32, String), String> {
    let (python_bin, python_ok) = find_python_bin();
    if !python_ok {
        return Err("未找到可用的 Python 3 解释器".to_string());
    }
    if !script.is_file() {
        return Err(format!("脚本不存在: {}", script.display()));
    }

    let cmd_preview = format!(
        "> python -u {} {}",
        script.file_name().unwrap_or_default().to_string_lossy(),
        args.join(" ")
    );
    let _ = app.emit(
        "patch-log",
        PatchLogEvent {
            target: target.to_string(),
            stream: "info".to_string(),
            line: cmd_preview.clone(),
        },
    );

    let mut cmd = Command::new(&python_bin);
    cmd.arg("-u")
        .arg(script)
        .args(args)
        .current_dir(cwd)
        .env("PYTHONIOENCODING", "utf-8")
        .env("PYTHONUNBUFFERED", "1")
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());

    #[cfg(target_os = "windows")]
    cmd.creation_flags(CREATE_NO_WINDOW);

    let mut child = cmd
        .spawn()
        .map_err(|e| format!("启动 {} 失败 ({}): {}", action, python_bin, e))?;

    let stdout = child.stdout.take();
    let stderr = child.stderr.take();

    let app_out = app.clone();
    let target_out = target.to_string();
    let t_out = thread::spawn(move || {
        let mut collected = String::new();
        if let Some(out) = stdout {
            let reader = BufReader::new(out);
            for line in reader.lines().map_while(Result::ok) {
                let _ = app_out.emit(
                    "patch-log",
                    PatchLogEvent {
                        target: target_out.clone(),
                        stream: "stdout".to_string(),
                        line: line.clone(),
                    },
                );
                collected.push_str(&line);
                collected.push('\n');
            }
        }
        collected
    });

    let app_err = app.clone();
    let target_err = target.to_string();
    let t_err = thread::spawn(move || {
        let mut collected = String::new();
        if let Some(err) = stderr {
            let reader = BufReader::new(err);
            for line in reader.lines().map_while(Result::ok) {
                let _ = app_err.emit(
                    "patch-log",
                    PatchLogEvent {
                        target: target_err.clone(),
                        stream: "stderr".to_string(),
                        line: line.clone(),
                    },
                );
                collected.push_str(&line);
                collected.push('\n');
            }
        }
        collected
    });

    let status = child
        .wait()
        .map_err(|e| format!("等待脚本退出失败: {}", e))?;
    let out_str = t_out.join().unwrap_or_default();
    let err_str = t_err.join().unwrap_or_default();

    let mut full = String::new();
    full.push_str(&cmd_preview);
    full.push('\n');
    full.push_str(&out_str);
    if !err_str.is_empty() {
        if !full.ends_with('\n') {
            full.push('\n');
        }
        full.push_str(&err_str);
    }

    let code = status.code().unwrap_or(-1);
    let _ = app.emit(
        "patch-log",
        PatchLogEvent {
            target: target.to_string(),
            stream: if code == 0 { "info" } else { "stderr" }.to_string(),
            line: format!("[退出码: {}]", code),
        },
    );

    Ok((code, full))
}

fn parse_ap_result(action: &str, code: i32, out: &str) -> (String, bool, String) {
    if action == "prepare_ap" && code == 0 {
        if out.contains("already_installed") && out.contains("true")
            || out.contains("already installed")
        {
            return (
                "patched".to_string(),
                false,
                "只读预检完成：相机已安装 AP 补丁，无需重复写入".to_string(),
            );
        }
        return (
            "prepared".to_string(),
            true,
            "只读预检完成：已为本机生成匹配方案，可执行写入".to_string(),
        );
    }
    if out.contains("INSTALL OK") {
        return (
            "patched".to_string(),
            false,
            "AP 补丁写入成功，请拔电池彻底断电重启相机生效".to_string(),
        );
    }
    if out.contains("RESTORE OK") || out.contains("FULL UNINSTALL OK") {
        return (
            "baseline".to_string(),
            false,
            "AP 已恢复至基线，请拔电池彻底断电重启相机".to_string(),
        );
    }
    if out.contains("PILOT UPDATE OK") {
        return (
            "patched".to_string(),
            false,
            "/usr/lib/pilot.so 已更新，请拔电池彻底断电重启相机".to_string(),
        );
    }
    if out.contains("install: appFw patch is already present") {
        return (
            "patched".to_string(),
            false,
            "相机已安装当前版本 AP 补丁，无需重复写入".to_string(),
        );
    }
    if out.contains("state: patched") {
        if out.contains("persistent bootstrap: mismatch")
            || out.contains("missing /usr/lib/pilot.so")
        {
            return (
                "patched_pilot_mismatch".to_string(),
                false,
                "AP 补丁已安装，但 /usr/lib/pilot.so 与本地不一致（可用维护项更新）".to_string(),
            );
        }
        return (
            "patched".to_string(),
            false,
            "只读校验通过：已安装 AP 补丁且 pilot.so 一致".to_string(),
        );
    }
    if out.contains("state: baseline") || out.contains("state: mixed") {
        return (
            "baseline".to_string(),
            true,
            "只读校验通过：当前可写入 AP 补丁".to_string(),
        );
    }
    if out.contains("state: unknown") {
        return (
            "unknown".to_string(),
            false,
            "校验结果：appFw.so 与当前配置不匹配，请先运行「1. 只读预检」".to_string(),
        );
    }
    if action == "writer_check" && code == 0 && out.contains("RESULT=OK") {
        return (
            "writer_ok".to_string(),
            false,
            "写入器只读自检通过".to_string(),
        );
    }
    if action == "clean" && code == 0 {
        return ("cleaned".to_string(), false, "已清理残留暂存文件".to_string());
    }
    if code == 0 {
        return ("ok".to_string(), false, "操作完成".to_string());
    }
    ("error".to_string(), false, format!("执行失败 (退出码 {})", code))
}

fn parse_uipc_result(action: &str, code: i32, out: &str) -> (String, bool, String) {
    if out.contains("CP install VERIFIED OK") {
        return (
            "patched".to_string(),
            false,
            "UIPC v4 写入并回读验证通过，请拔电池至少 10 秒后冷启动".to_string(),
        );
    }
    if out.contains("CP restore VERIFIED OK") || out.contains("AUTO-REPAIR VERIFIED OK") {
        return (
            "baseline".to_string(),
            false,
            "UIPC v4 补丁已卸载，请拔电池冷启动".to_string(),
        );
    }
    if out.contains("CP state: baseline") {
        return (
            "baseline".to_string(),
            true,
            "CP 镜像为原厂基线，可执行写入".to_string(),
        );
    }
    if out.contains("CP state: mixed_safe") {
        return (
            "mixed_safe".to_string(),
            true,
            "CP 镜像处于安全中间态，可继续写入".to_string(),
        );
    }
    if out.contains("CP state: patched") {
        return (
            "patched".to_string(),
            false,
            "已安装 UIPC v4，无需重复写入".to_string(),
        );
    }
    if out.contains("CP state: mixed_danger_w0_only") || out.contains("CP state: corrupt_windows") {
        return (
            "danger".to_string(),
            false,
            "检测到异常写入状态，请勿断电并在维护选项中执行紧急修复".to_string(),
        );
    }
    if out.contains("CP state: unknown") || out.contains("Before restore: state=unknown") {
        return (
            "unknown".to_string(),
            false,
            "CP 镜像包含其他修改或版本不符，仅支持原厂 2.00 镜像安装/卸载 UIPC v4".to_string(),
        );
    }
    if action == "cp_writer_check" && code == 0 && out.contains("RESULT=OK") {
        return (
            "writer_ok".to_string(),
            false,
            "CP 写入器与文件系统自检通过".to_string(),
        );
    }
    if action == "cp_clean" && code == 0 {
        return ("cleaned".to_string(), false, "已清理 CP 暂存文件".to_string());
    }
    if code == 0 {
        return ("ok".to_string(), false, "操作完成".to_string());
    }
    ("error".to_string(), false, format!("执行失败 (退出码 {})", code))
}

pub fn run_ap_action(app: &AppHandle, action: &str) -> Result<PatchRunResult, String> {
    let _guard = RunningGuard::acquire()?;
    let (vendor, data_root) =
        find_pilot_roots().ok_or_else(|| "未定位到 Pilot 运行环境".to_string())?;
    let cli = vendor.join("tools").join("pilot.py");
    let transport_root = vendor.join("patch");
    let state_dir = state_dir_path(&data_root);
    fs::create_dir_all(&state_dir).map_err(|e| format!("创建状态目录失败: {}", e))?;

    let mut args: Vec<String> = vec!["flash".to_string()];

    if action == "prepare_ap" {
        let plans = ap_plans_root(&data_root);
        fs::create_dir_all(&plans).map_err(|e| format!("创建方案目录失败: {}", e))?;
        let ts = Local::now().format("%Y%m%d_%H%M%S");
        let out_dir = plans.join(format!("plan-{}", ts));

        args.extend([
            "prepare-ap".to_string(),
            "--map".to_string(),
            vendor.join("targets/a6700/patch.json").to_string_lossy().to_string(),
            "--pilot".to_string(),
            vendor.join("build/pilot.so").to_string_lossy().to_string(),
            "--transport-root".to_string(),
            transport_root.to_string_lossy().to_string(),
            "--output-dir".to_string(),
            out_dir.to_string_lossy().to_string(),
        ]);
    } else {
        let (map_path, writer_path, pilot_path) = if let Some(plan) = find_latest_ap_plan(&data_root) {
            (
                plan.join("patch.json"),
                plan.join("pilot_ap_flash.so"),
                plan.join("pilot.so"),
            )
        } else {
            (
                vendor.join("targets/a6700/patch.json"),
                vendor.join("patch/pilot_ap_flash.so"),
                vendor.join("build/pilot.so"),
            )
        };

        let (subcmd, need_yes) = match action {
            "check" => ("check", false),
            "writer_check" => ("writer-check", false),
            "install" => ("install", true),
            "restore" => ("restore", true),
            "update_pilot" => ("update-pilot", true),
            "full_uninstall" => ("full-uninstall", true),
            "clean" => ("clean", false),
            _ => return Err(format!("不支持的 AP 操作: {}", action)),
        };

        args.extend([
            subcmd.to_string(),
            "--map".to_string(),
            map_path.to_string_lossy().to_string(),
            "--writer".to_string(),
            writer_path.to_string_lossy().to_string(),
            "--pilot".to_string(),
            pilot_path.to_string_lossy().to_string(),
            "--transport-root".to_string(),
            transport_root.to_string_lossy().to_string(),
            "--state-dir".to_string(),
            state_dir.to_string_lossy().to_string(),
        ]);
        if need_yes {
            args.push("--yes".to_string());
        }
    }

    let (code, output) = spawn_and_stream(app, "ap_patch", action, &cli, &args, &vendor)?;
    if action == "clean" && code == 0 && !output.contains("removed ") {
        let _ = app.emit(
            "patch-log",
            PatchLogEvent {
                target: "ap_patch".to_string(),
                stream: "info".to_string(),
                line: "未发现残留暂存文件，状态干净".to_string(),
            },
        );
    }
    let (detected_state, can_write, summary) = parse_ap_result(action, code, &output);
    Ok(PatchRunResult {
        target: "ap_patch".to_string(),
        action: action.to_string(),
        ok: code == 0,
        exit_code: code,
        detected_state,
        can_write,
        summary,
        output,
    })
}

pub fn run_uipc_action(app: &AppHandle, action: &str) -> Result<PatchRunResult, String> {
    let _guard = RunningGuard::acquire()?;
    let (vendor, data_root) =
        find_pilot_roots().ok_or_else(|| "未定位到 Pilot 运行环境".to_string())?;
    let cli = vendor.join("tools").join("pilot.py");
    let transport_root = vendor.join("patch");
    let state_dir = state_dir_path(&data_root);
    fs::create_dir_all(&state_dir).map_err(|e| format!("创建状态目录失败: {}", e))?;

    let (subcmd, need_yes) = match action {
        "cp_check" => ("cp-check", false),
        "cp_writer_check" => ("cp-writer-check", false),
        "cp_install" => ("cp-install", true),
        "cp_restore" => ("cp-restore", true),
        "cp_repair_restore" => ("cp-repair-restore", true),
        "cp_clean" => ("cp-clean", false),
        _ => return Err(format!("不支持的 UIPC 操作: {}", action)),
    };

    let mut args = vec![
        "flash".to_string(),
        subcmd.to_string(),
        "--map".to_string(),
        vendor.join("targets/a6700/patch.json").to_string_lossy().to_string(),
        "--transport-root".to_string(),
        transport_root.to_string_lossy().to_string(),
        "--state-dir".to_string(),
        state_dir.to_string_lossy().to_string(),
    ];
    if need_yes {
        args.push("--yes".to_string());
    }

    let (code, output) = spawn_and_stream(app, "uipc", action, &cli, &args, &vendor)?;
    if action == "cp_clean" && code == 0 && !output.contains("removed ") {
        let _ = app.emit(
            "patch-log",
            PatchLogEvent {
                target: "uipc".to_string(),
                stream: "info".to_string(),
                line: "未发现残留暂存文件，状态干净".to_string(),
            },
        );
    }
    let (detected_state, can_write, summary) = parse_uipc_result(action, code, &output);
    Ok(PatchRunResult {
        target: "uipc".to_string(),
        action: action.to_string(),
        ok: code == 0,
        exit_code: code,
        detected_state,
        can_write,
        summary,
        output,
    })
}
