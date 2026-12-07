use serde::{Deserialize, Serialize};
use std::path::Path;
use std::process::Command;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct CameraDevice {
    pub name: String,
    pub pnp_id: String,
    pub status: String,
    pub mode_hint: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SdCardInfo {
    pub drive: String,     // e.g. "D:"
    pub root_path: String, // e.g. "D:\\"
    pub label: String,
    pub file_system: String,
    pub total_bytes: u64,
    pub free_bytes: u64,
    pub has_pilot: bool,
    pub has_modules_json: bool,
    pub has_dcim: bool,
    pub pilot_log_bytes: u64,
    pub enabled_count: usize,
    pub total_so_count: usize,
}

#[cfg(target_os = "windows")]
mod win32_fs {
    use std::ffi::OsString;
    use std::os::windows::ffi::OsStringExt;

    pub const DRIVE_REMOVABLE: u32 = 2;

    #[link(name = "kernel32")]
    extern "system" {
        pub fn GetLogicalDrives() -> u32;
        pub fn GetDriveTypeW(lpRootPathName: *const u16) -> u32;
        pub fn GetVolumeInformationW(
            lpRootPathName: *const u16,
            lpVolumeNameBuffer: *mut u16,
            nVolumeNameSize: u32,
            lpVolumeSerialNumber: *mut u32,
            lpMaximumComponentLength: *mut u32,
            lpFileSystemFlags: *mut u32,
            lpFileSystemNameBuffer: *mut u16,
            nFileSystemNameSize: u32,
        ) -> i32;
        pub fn GetDiskFreeSpaceExW(
            lpDirectoryName: *const u16,
            lpFreeBytesAvailableToCaller: *mut u64,
            lpTotalNumberOfBytes: *mut u64,
            lpTotalNumberOfFreeBytes: *mut u64,
        ) -> i32;
    }

    pub fn wide_z(s: &str) -> Vec<u16> {
        s.encode_utf16().chain(std::iter::once(0)).collect()
    }

    pub fn from_wide_z(buf: &[u16]) -> String {
        let len = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
        OsString::from_wide(&buf[..len])
            .to_string_lossy()
            .into_owned()
    }
}

fn inspect_sd_root(drive: &str, label: String, fs: String, total: u64, free: u64) -> SdCardInfo {
    let root = format!("{drive}\\");
    let pilot_dir = Path::new(&root).join("pilot");
    let modules_json = pilot_dir.join("modules.json");
    let dcim_dir = Path::new(&root).join("DCIM");
    let log_file = pilot_dir.join("log.txt");

    let has_pilot = pilot_dir.is_dir();
    let has_modules_json = modules_json.is_file();
    let has_dcim = dcim_dir.is_dir();
    let pilot_log_bytes = std::fs::metadata(&log_file).map(|m| m.len()).unwrap_or(0);

    let (enabled_count, total_so_count) = if has_pilot {
        crate::sdcard::quick_module_counts(&pilot_dir)
    } else {
        (0, 0)
    };

    SdCardInfo {
        drive: drive.to_string(),
        root_path: root,
        label: if label.is_empty() {
            "SD Card".to_string()
        } else {
            label
        },
        file_system: fs,
        total_bytes: total,
        free_bytes: free,
        has_pilot,
        has_modules_json,
        has_dcim,
        pilot_log_bytes,
        enabled_count,
        total_so_count,
    }
}

/// Instant (< 2 ms) native Win32 removable drive scan — zero PowerShell overhead.
#[cfg(target_os = "windows")]
pub fn scan_sd_cards() -> Vec<SdCardInfo> {
    let mut cards = Vec::new();
    let mask = unsafe { win32_fs::GetLogicalDrives() };
    for bit in 0..26u32 {
        if (mask & (1u32 << bit)) == 0 {
            continue;
        }
        let letter = (b'A' + bit as u8) as char;
        let root_str = format!("{letter}:\\");
        let root_w = win32_fs::wide_z(&root_str);
        let dtype = unsafe { win32_fs::GetDriveTypeW(root_w.as_ptr()) };
        if dtype != win32_fs::DRIVE_REMOVABLE {
            continue;
        }

        let mut total_bytes = 0u64;
        let mut free_bytes = 0u64;
        let mut avail_bytes = 0u64;
        let ok_space = unsafe {
            win32_fs::GetDiskFreeSpaceExW(
                root_w.as_ptr(),
                &mut avail_bytes,
                &mut total_bytes,
                &mut free_bytes,
            )
        };
        if ok_space == 0 || total_bytes == 0 {
            continue; // Empty card reader slot with no media inserted
        }

        let mut vol_name = [0u16; 128];
        let mut fs_name = [0u16; 64];
        let mut serial = 0u32;
        let mut max_comp = 0u32;
        let mut flags = 0u32;
        let ok_vol = unsafe {
            win32_fs::GetVolumeInformationW(
                root_w.as_ptr(),
                vol_name.as_mut_ptr(),
                vol_name.len() as u32,
                &mut serial,
                &mut max_comp,
                &mut flags,
                fs_name.as_mut_ptr(),
                fs_name.len() as u32,
            )
        };
        let (label, fs) = if ok_vol != 0 {
            (
                win32_fs::from_wide_z(&vol_name),
                win32_fs::from_wide_z(&fs_name),
            )
        } else {
            (String::new(), "Unknown".to_string())
        };

        let drive = format!("{letter}:");
        cards.push(inspect_sd_root(&drive, label, fs, total_bytes, free_bytes));
    }
    cards
}

#[cfg(not(target_os = "windows"))]
pub fn scan_sd_cards() -> Vec<SdCardInfo> {
    Vec::new()
}

#[derive(Deserialize)]
struct RawPnp {
    #[serde(rename = "Name")]
    name: Option<String>,
    #[serde(rename = "PNPDeviceID")]
    pnp_id: Option<String>,
    #[serde(rename = "Status")]
    status: Option<String>,
    #[serde(rename = "PNPClass")]
    pnp_class: Option<String>,
}

fn infer_usb_mode(name: &str, pnp_class: &str) -> String {
    let lower = format!("{name} {pnp_class}").to_lowercase();
    if lower.contains("mtp") || lower.contains("wpd") || lower.contains("portable") {
        "MTP".to_string()
    } else if lower.contains("mass storage") || lower.contains("disk") || lower.contains("usb\\vid") {
        "MSC".to_string()
    } else if lower.contains("imaging") || lower.contains("camera") || lower.contains("uvc") {
        "UVC".to_string()
    } else {
        "USB".to_string()
    }
}

/// Runs asynchronously on a background worker thread so it never stalls UI or SD scan.
#[cfg(target_os = "windows")]
pub fn scan_sony_cameras() -> Vec<CameraDevice> {
    use std::os::windows::process::CommandExt;
    const CREATE_NO_WINDOW: u32 = 0x08000000;

    let script = r#"
        $items = @(Get-CimInstance Win32_PnPEntity -Filter "PNPDeviceID LIKE '%VID_054C%' AND Status='OK'" -ErrorAction SilentlyContinue |
            Select-Object Name, PNPDeviceID, Status, PNPClass)
        if ($items.Count -eq 0) { '[]' } else { $items | ConvertTo-Json -Compress }
    "#;

    let out = match Command::new("powershell")
        .args(["-NoProfile", "-NonInteractive", "-Command", script])
        .creation_flags(CREATE_NO_WINDOW)
        .output()
    {
        Ok(o) if o.status.success() => String::from_utf8_lossy(&o.stdout).trim().to_string(),
        _ => return Vec::new(),
    };

    if out.is_empty() {
        return Vec::new();
    }

    let parsed: Vec<RawPnp> = if out.starts_with('[') {
        serde_json::from_str(&out).unwrap_or_default()
    } else {
        serde_json::from_str::<RawPnp>(&out).into_iter().collect()
    };

    parsed
        .into_iter()
        .map(|it| {
            let name = it.name.unwrap_or_else(|| "Sony Camera".to_string());
            let pnp_class = it.pnp_class.unwrap_or_default();
            CameraDevice {
                mode_hint: infer_usb_mode(&name, &pnp_class),
                name,
                pnp_id: it.pnp_id.unwrap_or_default(),
                status: it.status.unwrap_or_else(|| "OK".to_string()),
            }
        })
        .collect()
}

#[cfg(not(target_os = "windows"))]
pub fn scan_sony_cameras() -> Vec<CameraDevice> {
    Vec::new()
}
