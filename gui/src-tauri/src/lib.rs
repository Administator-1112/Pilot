mod camera;
mod community;
mod driver;
mod patcher;
mod sdcard;

use camera::{CameraDevice, SdCardInfo};
use community::CommunityCatalog;
use driver::ServiceDriverStatus;
use patcher::{PatchOverview, PatchRunResult};
use sdcard::PilotModuleItem;
use std::process::Command;

#[tauri::command]
async fn scan_sd_cards() -> Vec<SdCardInfo> {
    tauri::async_runtime::spawn_blocking(camera::scan_sd_cards)
        .await
        .unwrap_or_default()
}

#[tauri::command]
async fn scan_cameras() -> Vec<CameraDevice> {
    tauri::async_runtime::spawn_blocking(camera::scan_sony_cameras)
        .await
        .unwrap_or_default()
}

#[tauri::command]
async fn list_sd_modules(drive: String) -> Result<Vec<PilotModuleItem>, String> {
    tauri::async_runtime::spawn_blocking(move || sdcard::list_modules(&drive))
        .await
        .map_err(|e| e.to_string())?
}

#[tauri::command]
async fn toggle_module(drive: String, name: String, enabled: bool) -> Result<Vec<PilotModuleItem>, String> {
    tauri::async_runtime::spawn_blocking(move || sdcard::toggle_module(&drive, &name, enabled))
        .await
        .map_err(|e| e.to_string())?
}

#[tauri::command]
async fn remove_module(drive: String, name: String) -> Result<Vec<PilotModuleItem>, String> {
    tauri::async_runtime::spawn_blocking(move || sdcard::remove_module(&drive, &name))
        .await
        .map_err(|e| e.to_string())?
}

#[tauri::command]
async fn install_module(drive: String, src_path: String, enable: bool) -> Result<Vec<PilotModuleItem>, String> {
    tauri::async_runtime::spawn_blocking(move || sdcard::install_module(&drive, &src_path, enable))
        .await
        .map_err(|e| e.to_string())?
}

#[tauri::command]
async fn backup_modules_json(drive: String) -> Result<String, String> {
    tauri::async_runtime::spawn_blocking(move || sdcard::backup_modules_json(&drive))
        .await
        .map_err(|e| e.to_string())?
}

#[tauri::command]
async fn read_log_tail(drive: String, module_name: Option<String>, lines: usize) -> Result<String, String> {
    tauri::async_runtime::spawn_blocking(move || {
        sdcard::read_log_tail(&drive, module_name.as_deref(), lines)
    })
    .await
    .map_err(|e| e.to_string())?
}

#[tauri::command]
fn open_in_explorer(path: String) -> Result<(), String> {
    #[cfg(target_os = "windows")]
    {
        Command::new("explorer")
            .arg(&path)
            .spawn()
            .map_err(|e| format!("打开资源管理器失败: {e}"))?;
    }
    Ok(())
}

#[tauri::command]
async fn get_patch_overview() -> PatchOverview {
    tauri::async_runtime::spawn_blocking(patcher::get_patch_overview)
        .await
        .expect("patch overview task failed")
}

#[tauri::command]
async fn run_ap_action(app: tauri::AppHandle, action: String) -> Result<PatchRunResult, String> {
    tauri::async_runtime::spawn_blocking(move || patcher::run_ap_action(&app, &action))
        .await
        .map_err(|e| e.to_string())?
}

#[tauri::command]
async fn run_uipc_action(app: tauri::AppHandle, action: String) -> Result<PatchRunResult, String> {
    tauri::async_runtime::spawn_blocking(move || patcher::run_uipc_action(&app, &action))
        .await
        .map_err(|e| e.to_string())?
}

#[tauri::command]
async fn fetch_community_catalog() -> CommunityCatalog {
    tauri::async_runtime::spawn_blocking(community::fetch_community_catalog)
        .await
        .expect("community catalog task failed")
}

#[tauri::command]
fn open_external_url(url: String) -> Result<(), String> {
    community::open_external_url(&url)
}

#[tauri::command]
async fn download_and_install_module(
    drive: String,
    download_url: String,
    expected_sha256: String,
    file_name: Option<String>,
) -> Result<Vec<PilotModuleItem>, String> {
    tauri::async_runtime::spawn_blocking(move || {
        community::download_and_install_module(
            &drive,
            &download_url,
            &expected_sha256,
            file_name.as_deref(),
        )
    })
    .await
    .map_err(|e| e.to_string())?
}

#[tauri::command]
async fn check_service_driver() -> ServiceDriverStatus {
    tauri::async_runtime::spawn_blocking(driver::check_service_driver)
        .await
        .expect("driver check task failed")
}

#[tauri::command]
async fn install_winusb_driver() -> Result<ServiceDriverStatus, String> {
    tauri::async_runtime::spawn_blocking(driver::install_winusb_driver)
        .await
        .map_err(|e| e.to_string())?
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .invoke_handler(tauri::generate_handler![
            scan_sd_cards,
            scan_cameras,
            list_sd_modules,
            toggle_module,
            remove_module,
            install_module,
            backup_modules_json,
            read_log_tail,
            open_in_explorer,
            get_patch_overview,
            run_ap_action,
            run_uipc_action,
            fetch_community_catalog,
            open_external_url,
            download_and_install_module,
            check_service_driver,
            install_winusb_driver,
        ])
        .run(tauri::generate_context!())
        .expect("error while running Pilot Manager");
}
