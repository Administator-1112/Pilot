use serde::Serialize;
use std::path::PathBuf;
use std::process::{Command, Stdio};

#[cfg(target_os = "windows")]
use std::os::windows::process::CommandExt;

#[cfg(target_os = "windows")]
const CREATE_NO_WINDOW: u32 = 0x08000000;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ServiceDriverStatus {
    /// "ok" | "conflict" | "missing"
    pub status: String,
    pub service: String,
    pub helper_available: bool,
    pub detail: String,
}

fn find_wdi_helper() -> Option<PathBuf> {
    if let Ok(exe) = std::env::current_exe() {
        if let Some(exe_dir) = exe.parent() {
            let bundled = exe_dir
                .join("runtime")
                .join("driver")
                .join("wdi-simple.exe");
            if bundled.is_file() {
                return Some(bundled);
            }
        }
        let mut cur = exe.parent();
        for _ in 0..6 {
            if let Some(d) = cur {
                let cached = d.join(".cache").join("wdi-build").join("wdi-simple.exe");
                if cached.is_file() {
                    return Some(cached);
                }
                cur = d.parent();
            } else {
                break;
            }
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        let cached = cwd.join(".cache").join("wdi-build").join("wdi-simple.exe");
        if cached.is_file() {
            return Some(cached);
        }
    }
    None
}

pub fn check_service_driver() -> ServiceDriverStatus {
    let helper_available = find_wdi_helper().is_some();

    #[cfg(target_os = "windows")]
    {
        let mut cmd = Command::new("reg.exe");
        cmd.args([
            "query",
            r"HKLM\SYSTEM\CurrentControlSet\Enum\USB\VID_054C&PID_0336",
            "/s",
            "/v",
            "Service",
        ])
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .creation_flags(CREATE_NO_WINDOW);

        if let Ok(out) = cmd.output() {
            if out.status.success() {
                let text = String::from_utf8_lossy(&out.stdout);
                let mut services: Vec<String> = Vec::new();
                for line in text.lines() {
                    let trimmed = line.trim();
                    if trimmed.starts_with("Service") {
                        if let Some(val) = trimmed.split_whitespace().last() {
                            let s = val.to_string();
                            if !services.iter().any(|x| x.eq_ignore_ascii_case(&s)) {
                                services.push(s);
                            }
                        }
                    }
                }

                if let Some(bad) = services
                    .iter()
                    .find(|s| s.eq_ignore_ascii_case("libusb0"))
                {
                    return ServiceDriverStatus {
                        status: "conflict".to_string(),
                        service: bad.clone(),
                        helper_available,
                        detail: "检测到 libusb-win32 (libusb0)，需替换为 WinUSB".to_string(),
                    };
                }
                if let Some(good) = services
                    .iter()
                    .find(|s| s.eq_ignore_ascii_case("WinUSB") || s.eq_ignore_ascii_case("libusbK"))
                {
                    return ServiceDriverStatus {
                        status: "ok".to_string(),
                        service: good.clone(),
                        helper_available,
                        detail: format!("VID_054C&PID_0336 ({})", good),
                    };
                }
                if let Some(other) = services.first() {
                    return ServiceDriverStatus {
                        status: "conflict".to_string(),
                        service: other.clone(),
                        helper_available,
                        detail: format!("当前驱动 {}，建议切换为 WinUSB", other),
                    };
                }
            }
        }
    }

    ServiceDriverStatus {
        status: "missing".to_string(),
        service: String::new(),
        helper_available,
        detail: "未检测到 VID_054C&PID_0336 WinUSB 驱动".to_string(),
    }
}

pub fn install_winusb_driver() -> Result<ServiceDriverStatus, String> {
    let helper = find_wdi_helper()
        .ok_or_else(|| "未找到内置驱动安装组件 (runtime/driver/wdi-simple.exe)".to_string())?;

    #[cfg(target_os = "windows")]
    {
        let tmp_base = std::env::temp_dir().join("pilot-winusb");
        let _ = std::fs::create_dir_all(&tmp_base);
        let drv_dir = tmp_base.join("drv");
        let log_path = tmp_base.join("install.log");
        let bat_path = tmp_base.join("run_wdi.bat");
        let _ = std::fs::remove_file(&log_path);

        let bat_content = format!(
            "@echo off\r\n\"{}\" -n \"Sony Service Mode\" -m \"Sony Corporation\" -v 0x054c -p 0x0336 -t 0 -f sony_service_winusb.inf -d \"{}\" -l 2 > \"{}\" 2>&1\r\nexit /b %ERRORLEVEL%\r\n",
            helper.display(),
            drv_dir.display(),
            log_path.display()
        );
        std::fs::write(&bat_path, bat_content)
            .map_err(|e| format!("写入驱动安装脚本失败: {}", e))?;

        let bat_escaped = bat_path.to_string_lossy().replace('\'', "''");
        let ps_script = format!(
            "$p = Start-Process -FilePath 'cmd.exe' -ArgumentList '/c \"{}\"' -Verb RunAs -WindowStyle Hidden -Wait -PassThru; exit $p.ExitCode",
            bat_escaped
        );

        let mut cmd = Command::new("powershell");
        cmd.args([
            "-NoProfile",
            "-ExecutionPolicy",
            "Bypass",
            "-Command",
            &ps_script,
        ])
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .creation_flags(CREATE_NO_WINDOW);

        let out = cmd
            .output()
            .map_err(|e| format!("拉起管理员授权失败: {}", e))?;

        let code = out.status.code().unwrap_or(-1);
        if code != 0 {
            let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
            if err.contains("canceled") || err.contains("取消") {
                return Err("已取消管理员授权".to_string());
            }
            let log_tail = std::fs::read_to_string(&log_path)
                .ok()
                .map(|s| {
                    s.lines()
                        .rev()
                        .find(|l| !l.trim().is_empty())
                        .unwrap_or("")
                        .trim()
                        .to_string()
                })
                .unwrap_or_default();
            if !log_tail.is_empty() {
                return Err(format!("WinUSB 安装失败 ({}): {}", code, log_tail));
            }
            return Err(format!("WinUSB 驱动安装未完成 (退出码 {})", code));
        }
    }

    Ok(check_service_driver())
}
