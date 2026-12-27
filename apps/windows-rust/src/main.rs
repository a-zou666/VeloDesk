#![windows_subsystem = "windows"]
mod backend;
mod bridge;
mod clipboard;
mod diagnostics;
mod host_status;
mod keyboard;
mod native;
mod qa;
mod qa28;
mod refresh;
mod session;
mod sessioninfo;
mod state;
mod viewer;
use base64::Engine;
use serde_json::{Value, json};
use slint::winit_030::WinitWindowAccessor;
use slint::{ComponentHandle, ModelRc, Timer, TimerMode, VecModel};
use std::{
    cell::RefCell,
    path::{Path, PathBuf},
    rc::Rc,
    sync::mpsc,
    time::{Duration, Instant},
};
use windows::{
    Win32::{
        Foundation::{CloseHandle, HANDLE},
        System::Threading::{
            CreateEventW, CreateMutexW, ReleaseMutex, SetEvent, WaitForSingleObject,
        },
    },
    core::PCWSTR,
};
slint::slint! { export { Workbench, AppTray, DeviceRow, RecentRow } from "src/ui.slint"; export { SessionWindow } from "src/session.slint"; }
type Result<T> = std::result::Result<T, String>;
static MODEL_MUTATIONS:std::sync::atomic::AtomicUsize=std::sync::atomic::AtomicUsize::new(0);
struct Instance {
    mutex: HANDLE,
    wake: HANDLE,
}
impl Drop for Instance {
    fn drop(&mut self) {
        unsafe {
            ReleaseMutex(self.mutex).expect("release mutex");
            CloseHandle(self.mutex).expect("close mutex");
            CloseHandle(self.wake).expect("close event");
        }
    }
}
impl Instance {
    fn acquire(name: &str, wake_existing: bool) -> Result<Option<Self>> {
        unsafe {
            let wake_name: Vec<u16> = format!("{name}-Open\0").encode_utf16().collect();
            let mutex_name: Vec<u16> = format!("{name}\0").encode_utf16().collect();
            let wake = CreateEventW(None, false, false, PCWSTR(wake_name.as_ptr()))
                .map_err(|e| e.to_string())?;
            let mutex = CreateMutexW(None, false, PCWSTR(mutex_name.as_ptr()))
                .map_err(|e| e.to_string())?;
            let wait = WaitForSingleObject(mutex, 0).0;
            if wait == 258 {
                if wake_existing { SetEvent(wake).map_err(|e| e.to_string())?; }
                CloseHandle(wake).map_err(|e| e.to_string())?;
                CloseHandle(mutex).map_err(|e| e.to_string())?;
                return Ok(None);
            }
            if wait != 0 && wait != 128 {
                CloseHandle(wake).map_err(|e| e.to_string())?;
                CloseHandle(mutex).map_err(|e| e.to_string())?;
                return Err(format!("单实例锁失败：{wait}"));
            }
            Ok(Some(Self { mutex, wake }))
        }
    }
}
struct Context {
    snapshot: Option<state::Snapshot>,
    selected_device: String,
    confirm: Option<Value>,
    updated: Instant,
}
enum Request {
    Refresh(bool, Option<String>),
    StartBackend,
    Shutdown,
    Action(Value,String),
    Connect { payload: Value, key: String, target: String },
}
enum Reply {
    Refreshed(Option<String>,Result<state::Snapshot>),
    Shutdown(Result<()>),
    Action(String,String,Result<Value>),
    Connected { key: String, target: String, result: Result<(viewer::Admission, Value)> },
}
fn connection_target(payload: &Value, snapshot: Option<&state::Snapshot>) -> Option<String> {
    let device = payload["device"].as_str().unwrap_or_default();
    let label = match payload["action"].as_str()? {
        "owner-connect" => snapshot.and_then(|s| s.devices.as_ref())
            .and_then(|devices| devices.iter().find(|d| d.id == device))
            .map(|d| format!("{} ({})", d.name, state::group(&d.id)))
            .unwrap_or_else(|| state::group(device)),
        "saved" => snapshot.and_then(|s| s.status.saved.iter().find(|d| d.grant == payload["grant"]))
            .map(|d| format!("{} ({})", d.name, state::group(&d.id)))
            .unwrap_or_else(|| "已保存的设备".into()),
        "resolve" => state::group(device),
        "pair" => "配对设备".into(),
        _ => return None,
    };
    Some(label)
}

fn connect(bridge: bridge::Bridge, payload: &Value) -> Result<(viewer::Admission, Value)> {
    let info = if payload["action"] == "owner-connect" {
        bridge.owner_connect(payload["device"].as_str().ok_or("缺少设备码")?)?
    } else {
        bridge.call(payload)?
    };
    Ok((viewer::Admission::new(bridge, &info)?, info))
}
fn unattended_action_error(error: &str) -> String {
    let lower = error.to_ascii_lowercase();
    if lower.contains("elevation")
        || lower.contains("administrator")
        || error.contains("管理员")
        || error.contains("权限")
        || error.contains("uac")
    {
        "首次启用无人值守需要管理员权限，请重新操作并批准 Windows 管理员提示。".into()
    } else {
        error.into()
    }
}

#[test]
fn connection_labels_use_the_request_device_even_without_a_directory_entry() {
    let a = json!({"action":"owner-connect", "device":"123456"});
    let b = json!({"action":"owner-connect", "device":"789012"});
    let first = connection_target(&a, None);
    let second = connection_target(&b, None);
    assert_eq!(second.as_deref(), Some("789 012"));
    assert_eq!(first.as_deref(), Some("123 456"));
    assert_eq!(connection_target(&json!({"action":"saved","grant":"secret"}), None).as_deref(), Some("已保存的设备"));
    assert_eq!(connection_target(&json!({"action":"prefs"}), None), None);
}

fn rows<T: 'static + Clone>(v: Vec<T>) -> ModelRc<T> {
    Rc::new(VecModel::from(v)).into()
}
fn sync_rows<T:Clone+PartialEq+'static>(model:ModelRc<T>,desired:Vec<T>)->ModelRc<T> {
    use slint::Model;
    if let Some(current)=model.as_any().downcast_ref::<VecModel<T>>() {
        for(i,value)in desired.iter().enumerate() {
            if i>=current.row_count(){current.push(value.clone());MODEL_MUTATIONS.fetch_add(1,std::sync::atomic::Ordering::Relaxed);}
            else if current.row_data(i).as_ref()!=Some(value){current.set_row_data(i,value.clone());MODEL_MUTATIONS.fetch_add(1,std::sync::atomic::Ordering::Relaxed);}
        }
        while current.row_count()>desired.len(){current.remove(current.row_count()-1);MODEL_MUTATIONS.fetch_add(1,std::sync::atomic::Ordering::Relaxed);}
        model
    }else{rows(desired)}
}
fn sync_busy(u:&Workbench,ops:&refresh::Operations) {
    use slint::Model;
    let unattended_busy = ops.has("unattended-set");
    u.set_busy(ops.any());u.set_account_busy(ops.has("account"));u.set_server_busy(ops.has("configure"));u.set_unattended_busy(unattended_busy);u.set_share_busy(ops.has("share") || unattended_busy);
    u.set_refresh_busy(ops.has("refresh"));u.set_prefs_busy(ops.has("prefs"));u.set_connect_busy(ops.has("resolve")||ops.has("pair")||ops.group("owner-connect"));u.set_qr_busy(ops.has("qr"));u.set_diagnostics_busy(ops.has("diagnostics"));u.set_upload_diagnostics_busy(ops.has("upload-diagnostics"));
    u.set_confirm_busy(ops.group("revoke")||ops.group("grant-revoke")||ops.group("forget")||ops.group("delete-device")||ops.has("revoke-all")||ops.has("account")||ops.has("share")||unattended_busy);u.set_revoke_all_busy(ops.has("revoke-all"));
    for(model,kind)in [(u.get_saved(),"saved"),(u.get_devices(),"owner-connect"),(u.get_grants(),"revoke")] {
        if let Some(v)=model.as_any().downcast_ref::<VecModel<DeviceRow>>() { for i in 0..v.row_count() {let mut row=v.row_data(i).expect("row");let target=if kind=="owner-connect"{row.id.chars().filter(|c|c.is_ascii_digit()).collect::<String>()}else{row.grant.to_string()};let busy=ops.has(&refresh::key(kind,&target));if row.busy!=busy{row.busy=busy;v.set_row_data(i,row);}} }
    }
}
fn apply(ui: &Workbench, s: &state::Snapshot, ctx: &mut Context) -> Result<()> {
    if ctx.snapshot.as_ref()==Some(s)&&ui.get_ready()==s.status.configured&&!ui.get_backend_missing()&&ui.get_unattended_enabled()==s.host.unattended_enabled{return Ok(());}
    let t = &s.status;
    ui.set_ready(t.configured);
    ui.set_unattended_enabled(s.host.unattended_enabled);
    ui.set_unattended_ready(s.host.unattended_ready);
    ui.set_service_installed(s.host.service_installed);
    ui.set_service_running(s.host.service_running);
    ui.set_host_phase(s.host.host_phase.clone().into());
    ui.set_host_error(s.host.host_error.clone().into());
    ui.set_server_url(t.server.clone().into());
    if ui.get_server_input().is_empty() && !t.server.is_empty() {
        ui.set_server_input(t.server.clone().into());
    }
    if ui.get_pin_input().is_empty() && !t.pin.is_empty() {
        ui.set_pin_input(t.pin.clone().into());
    }
    ui.set_account(t.username.clone().into());
    ui.set_backend_missing(false);
    ui.set_has_device(!t.device.is_empty());
    ui.set_sharing(t.sharing);
    let connected = t.phase.as_deref() == Some("connected");
    ui.set_connected(connected);
    ui.set_can_share(t.can_share);
    ui.set_status_text(
        if !t.configured {
            "无法连接服务：尚未配置服务器".into()
        } else if !t.failure.is_empty() {
            t.failure.clone()
        } else if !s.host.host_error.is_empty() {
            format!("{} · {}", if t.username.is_empty() { "尚未登录" } else { &t.username }, s.host.host_error)
        } else if connected {
            let kind = match t.controller.as_ref().and_then(|v| v["kind"].as_str()) {
                Some("android") => "Android",
                Some("windows") => "Windows",
                Some("browser") => "浏览器",
                _ => "设备类型未记录",
            };
            format!("{kind} 正在控制本机 · 已加密连接")
        } else if s.host.unattended_ready {
            "无人值守已就绪".into()
        } else if t.sharing {
            "远程协助已开启，等待对方连接".into()
        } else {
            format!(
                "{} · 本机未开启远程协助",
                if t.username.is_empty() {
                    "尚未登录"
                } else {
                    &t.username
                }
            )
        }
        .into(),
    );
    ui.set_my_device(
        if t.device.is_empty() {
            if t.username.is_empty() {
                "登录后获得设备码".into()
            } else {
                "开启远程协助后获得设备码".into()
            }
        } else {
            state::group(&t.device)
        }
        .into(),
    );
    ui.set_my_code(
        s.status
            .info
            .as_ref()
            .and_then(|v| v.code.as_ref())
            .map(|s| state::group(s))
            .unwrap_or_default()
            .into(),
    );
    ui.set_has_qr(t.info.as_ref().is_some_and(|v| v.qr));
    ui.set_version(env!("RDPPLUS_VERSION").into());
    ui.set_has_logs(!t.log_dir.is_empty());
    ui.set_holder_revoke(s.holder_revoke == Some(true));
    ui.set_devices_error(s.devices_error.clone().unwrap_or_default().into());
    ui.set_online_count(state::online_count(&t.device, s.devices.as_deref()) as i32);
    ui.set_saved(sync_rows(ui.get_saved(),
        t.saved
            .iter()
            .map(|v| {
                let (status, online, local) =
                    state::online_state(&v.id, &t.device, s.devices.as_deref());
                DeviceRow {
                    id: state::group(&v.id).into(),
                    name: v.name.clone().into(),
                    state: status.into(),
                    online,
                    local,
                    grant: v.grant.clone().into(),
                    detail: "".into(),
                    busy: false,
                    // Listed once: a remembered computer that is also on the account shows there.
                    hidden: local || s.devices.as_deref().is_some_and(|items| items.iter().any(|d| d.id == v.id)),
                }
            })
            .collect(),
    ));
    ui.set_devices(sync_rows(ui.get_devices(),match &s.devices {
        Some(items) => items
            .iter()
            .map(|v| {
                let (status, online, local) =
                    state::online_state(&v.id, &t.device, s.devices.as_deref());
                DeviceRow {
                    id: state::group(&v.id).into(),
                    name: v.name.clone().into(),
                    state: status.into(),
                    online,
                    local,
                    grant: "".into(),
                    detail: state::date(v.last_seen).into(),
                    busy: false,
                    // This computer is not a connection target.
                    hidden: local,
                }
            })
            .collect(),
        None => vec![],
    }));
    let quality = quality_catalog();
    let q = quality["tiers"]
        .as_array()
        .expect("catalog tiers")
        .iter()
        .position(|v| v["value"] == s.prefs.quality)
        .ok_or("服务返回未知画质档位")?;
    let n = ["auto", "fixed", "cellular"]
        .iter()
        .position(|v| *v == s.prefs.network)
        .ok_or("服务返回未知网络档位")?;
    ui.set_quality_index(q as i32);
    ui.set_network_index(n as i32);
    ui.set_recent(sync_rows(ui.get_recent(),match &s.prefs.recent {
        Some(r) => r
            .iter()
            .take(3)
            .map(|v| RecentRow {
                id: v.device.clone().into(),
                name: v.name.clone().into(),
                at: state::date(Some(v.at)).into(),
            })
            .collect(),
        None => vec![],
    }));
    let now=chrono::Utc::now().timestamp();
    ui.set_grants(sync_rows(ui.get_grants(),state::valid_grants(s.grants.as_deref(),now).into_iter().map(|g|DeviceRow{id:"".into(),name:g.name.clone().into(),state:"".into(),online:false,local:false,grant:g.id.clone().into(),detail:state::grant_detail(g,now).into(),busy:false,hidden:false}).collect()));
    ui.set_grants_error(s.grants_error.clone().unwrap_or_default().into());
    ui.set_updated(format!("已同步 {}",chrono::Local::now().format("%H:%M")).into());
    ctx.snapshot = Some(s.clone());
    ctx.updated = Instant::now();
    tick(ui, ctx);
    Ok(())
}
fn tick(ui: &Workbench, ctx: &Context) {
    if let Some(expires) = ctx
        .snapshot
        .as_ref()
        .and_then(|s| s.status.info.as_ref())
        .and_then(|i| i.expires)
    {
        let now = chrono::Utc::now().timestamp();
        ui.set_countdown(state::countdown(expires, now).into());
        ui.set_expiring(expires - now <= 60);
    } else {
        ui.set_countdown("".into());
        ui.set_expiring(false);
    }
}
fn quality_catalog() -> Value {
    serde_json::from_str(include_str!(
        "../../../services/signal/desktop/quality-tiers.json"
    ))
    .expect("quality catalog")
}
fn icon() -> slint::Image {
    let decoder = png::Decoder::new(std::io::Cursor::new(include_bytes!("../VeloDesk.png")));
    let mut reader = decoder.read_info().expect("embedded VeloDesk tray icon header");
    let mut bytes = vec![0; reader.output_buffer_size().expect("VeloDesk tray icon size")];
    let info = reader.next_frame(&mut bytes).expect("embedded VeloDesk tray icon data");
    assert_eq!(info.color_type, png::ColorType::Rgba, "VeloDesk tray icon must use RGBA");
    let mut p = slint::SharedPixelBuffer::<slint::Rgba8Pixel>::new(info.width, info.height);
    for (src, dst) in bytes[..info.buffer_size()]
        .chunks_exact(4)
        .zip(p.make_mut_slice())
    {
        *dst = slint::Rgba8Pixel::new(src[0], src[1], src[2], src[3]);
    }
    slint::Image::from_rgba8(p)
}
fn save_png(path: &Path, p: slint::SharedPixelBuffer<slint::Rgba8Pixel>) -> Result<()> {
    let f = std::fs::File::create(path).map_err(|e| e.to_string())?;
    let mut enc = png::Encoder::new(f, p.width(), p.height());
    enc.set_color(png::ColorType::Rgba);
    enc.set_depth(png::BitDepth::Eight);
    enc.write_header()
        .and_then(|mut w| w.write_image_data(p.as_bytes()))
        .map_err(|e| e.to_string())
}
fn qr(v: &Value) -> Result<slint::Image> {
    let b = base64::engine::general_purpose::STANDARD
        .decode(
            v["image"]
                .as_str()
                .ok_or("二维码缺少 image")?
                .strip_prefix("data:image/png;base64,")
                .ok_or("二维码不是 PNG")?,
        )
        .map_err(|e| e.to_string())?;
    let mut d = png::Decoder::new(std::io::Cursor::new(b));
    d.set_transformations(png::Transformations::EXPAND | png::Transformations::STRIP_16);
    let mut r = d.read_info().map_err(|e| e.to_string())?;
    let mut out = vec![0; r.output_buffer_size().ok_or("二维码尺寸无效")?];
    let i = r.next_frame(&mut out).map_err(|e| e.to_string())?;
    let mut p = slint::SharedPixelBuffer::<slint::Rgba8Pixel>::new(i.width, i.height);
    let channels = i.color_type.samples();
    for (src, dst) in out[..i.buffer_size()]
        .chunks(channels)
        .zip(p.make_mut_slice())
    {
        *dst = match i.color_type {
            png::ColorType::Grayscale => slint::Rgba8Pixel::new(src[0], src[0], src[0], 255),
            png::ColorType::Rgb => slint::Rgba8Pixel::new(src[0], src[1], src[2], 255),
            png::ColorType::Rgba => slint::Rgba8Pixel::new(src[0], src[1], src[2], src[3]),
            _ => return Err("不支持的二维码颜色类型".into()),
        };
    }
    Ok(slint::Image::from_rgba8(p))
}
/// Startup failures used to be written next to the exe (Program Files, usually not writable)
/// and the process exited silently. Write them to the per-user client folder and tell the user.
fn error_log_path(default_name: &str) -> PathBuf {
    if let Some(p) = std::env::var_os("RDPPLUS_R1_ERROR") {
        return PathBuf::from(p);
    }
    match std::env::var_os("LOCALAPPDATA") {
        Some(base) => {
            let dir = PathBuf::from(base).join("RDPPlus").join("client");
            let _ = std::fs::create_dir_all(&dir);
            dir.join(default_name)
        }
        None => std::env::temp_dir().join(default_name),
    }
}
fn show_startup_error(message: &str, log: &Path) {
    // Tray boot is unattended by definition. Keep the durable log and expose
    // the error through the tray/status refresh instead of blocking a service
    // process on a modal message box.
    if std::env::var("RDPPLUS_TRAY_ONLY").ok().as_deref() == Some("1")
        || std::env::args().any(|arg| arg == "--tray-only")
    {
        eprintln!("VeloDesk tray-only startup failure: {message} ({})", log.display());
        return;
    }
    // Automated runs set RDPPLUS_R1_ERROR and must never block on a dialog.
    if std::env::var_os("RDPPLUS_R1_ERROR").is_some() {
        return;
    }
    use windows::Win32::UI::WindowsAndMessaging::{MessageBoxW, MB_ICONERROR, MB_OK};
    let text: Vec<u16> = format!("VeloDesk 启动失败：
{message}

详情已记录到：
{}", log.display())
        .encode_utf16()
        .chain(Some(0))
        .collect();
    let title: Vec<u16> = "VeloDesk".encode_utf16().chain(Some(0)).collect();
    unsafe {
        MessageBoxW(
            None,
            windows::core::PCWSTR(text.as_ptr()),
            windows::core::PCWSTR(title.as_ptr()),
            MB_OK | MB_ICONERROR,
        );
    }
}
fn main() {
    native::enable_per_monitor_dpi();
    std::panic::set_hook(Box::new(|info| {
        let path = error_log_path("rdpplus-native-error.json");
        let report = json!({"panic":info.to_string()});
        if let Err(e) = std::fs::write(&path, report.to_string()) {
            eprintln!("Native error log failed: {e}");
        }
        show_startup_error("程序内部错误", &path);
    }));
    // Slint's thread-local backend owns the DXGI factory. Let a normal UI
    // thread exit release it before process shutdown enters the loader lock.
    // The Windows winit backend enables event loops on non-main threads.
    let result = std::thread::Builder::new()
        .name("rdpplus-ui".into())
        .spawn(run)
        .map_err(|e| format!("界面线程启动失败：{e}"))
        .and_then(|thread| match thread.join() {
            Ok(result) => result,
            Err(payload) => std::panic::resume_unwind(payload),
        });
    if let Err(e) = result {
        let path = error_log_path("rdpplus-r1-error.json");
        if let Err(w) = std::fs::write(&path, json!({"error":e}).to_string()) {
            eprintln!("Native error log failed: {w}");
        }
        show_startup_error(&e, &path);
        std::process::exit(1);
    }
}
fn exercise(step: &mut usize, u: &Workbench, ctx: &Context) -> Result<bool> {
    use slint::Model;
    if u.get_busy() {
        return Ok(false);
    }
    if ctx
        .snapshot
        .as_ref()
        .is_none_or(|s| s.status.version != "R1-fixture")
    {
        return Err("交互测试仅允许独立 R1-fixture 本地接口".into());
    }
    u.set_fixture_label("交互测试夹具 · 无生产服务操作".into());
    let ensure = |condition: bool, message: &str| {
        if condition {
            Ok(())
        } else {
            Err(format!("step {}: {message}", *step))
        }
    };
    match *step {
        0 => {
            ensure(u.get_online_count() == 1, "online count excludes local")?;
            ensure(
                u.get_saved()
                    .row_data(2)
                    .is_some_and(|r| r.state == "未获取"),
                "unknown is explicit",
            )?;
            u.invoke_choose_recent("456789012".into());
            ensure(
                u.get_device_input() == "456 789 012",
                "recent fills grouped id",
            )?;
            u.invoke_select_saved("fixture-grant-a".into());
            ensure(
                u.get_modal() == "saved" && u.get_modal_text().contains("未记录"),
                "missing grant times",
            )?;
        }
        1 => {
            u.invoke_command("confirm-forget".into(), "fixture-grant-a".into());
            ensure(u.get_modal() == "confirm", "forget confirmation")?;
            u.invoke_command("confirmed".into(), "".into());
        }
        2 => {
            ensure(u.get_saved().row_count() == 2, "forget refresh")?;
            u.invoke_select_device("456 789 012".into());
        }
        3 => {
            ensure(u.get_grants().row_count() == 2, "owner grants")?;
            u.invoke_command("confirm-revoke".into(), "owner-grant-a".into());
            u.invoke_command("confirmed".into(), "".into());
        }
        4 => {
            u.set_quality_index(2);
            u.invoke_save_prefs();
        }
        5 => {
            ensure(
                u.get_feedback_error() && u.get_quality_index() == 0,
                "failed preference restores saved value",
            )?;
            u.set_quality_index(1);
            u.invoke_save_prefs();
        }
        6 => {
            ensure(
                u.get_quality_index() == 1 && !u.get_feedback_error(),
                "successful preference",
            )?;
            u.invoke_command("stop".into(), "".into());
        }
        7 => {
            ensure(!u.get_sharing(), "stop shared state")?;
            u.invoke_command("share".into(), "".into());
        }
        8 => {
            ensure(u.get_sharing(), "share state")?;
            u.invoke_command("confirm-rotate-code".into(), "".into());
            u.invoke_command("confirmed".into(), "".into());
        }
        9 => {
            ensure(u.get_sharing(), "rotation restarts sharing")?;
            u.invoke_command("qr".into(), "".into());
        }
        10 => {
            ensure(
                u.get_qr_image().size().width > 0 && u.get_modal_error().is_empty(),
                "QR decoding",
            )?;
            u.invoke_command("confirm-logout".into(), "".into());
            u.invoke_command("confirmed".into(), "".into());
        }
        11 => {
            ensure(
                u.get_account().is_empty() && !u.get_sharing(),
                "logout state",
            )?;
            u.set_modal("account".into());
            u.set_username("测试账号".into());
            u.set_password("fixture-password".into());
            u.invoke_command("login".into(), "".into());
            ensure(
                u.get_password().is_empty(),
                "password cleared before worker",
            )?;
        }
        12 => {
            ensure(u.get_account() == "测试账号", "login state")?;
            u.set_modal("about".into());
        }
        13 => return Ok(true),
        _ => return Err("unknown exercise step".into()),
    }
    *step += 1;
    Ok(false)
}
fn run() -> Result<()> {
    let args: Vec<String> = std::env::args().collect();
    let tray_only = args.iter().any(|arg| arg == "--tray-only")
        || std::env::var("RDPPLUS_TRAY_ONLY").ok().as_deref() == Some("1");
    let arg = |k: &str| {
        args.iter()
            .position(|v| v == k)
            .and_then(|i| args.get(i + 1))
            .cloned()
    };
    let fixture = arg("--fixture");
    let capture = arg("--capture-dir").map(PathBuf::from);
    let external = arg("--window-state").map(PathBuf::from);
    let root = std::env::current_exe()
        .map_err(|e| e.to_string())?
        .parent()
        .ok_or("程序目录无效")?
        .to_owned();
    let fixture_mode = fixture.is_some() || args.iter().any(|s| {
        ["--viewer-fixture", "--inspect-report", "--exercise-report", "--read-only-report", "--idle-capture", "--trust-check"].contains(&s.as_str())
    });
    let Some(instance) = Instance::acquire(&native::instance_name(&root, fixture_mode)?, !tray_only)? else {
        return Ok(());
    };
    let fixture_file = PathBuf::from("tmp/r1b-fixture/window.json");
    if fixture.is_some() {
        std::fs::create_dir_all(fixture_file.parent().unwrap()).map_err(|e| e.to_string())?;
    }
    let mut backend = backend::Backend::new(
        root,
        external.as_deref().or(if fixture.is_some() {
            Some(fixture_file.as_path())
        } else {
            None
        }),
        tray_only,
    )?;
    let window_file = external.clone().unwrap_or_else(|| backend.window_file());
    let live = fixture.is_none();
    let local_path = arg("--local-prefs").map(PathBuf::from).unwrap_or_else(|| {
        if fixture.is_some() {
            PathBuf::from("tmp/rust-fixture-preferences.json")
        } else {
            backend.client.join("native-window.json")
        }
    });
    let preferences = Rc::new(RefCell::new(native::load(&local_path)));
    let bridge = if external.is_some() {
        Some(bridge::Bridge::from_file(&window_file))
    } else {
        None
    };
    if let Some(report) = arg("--read-only-report") {
        let s = state::fetch(
            bridge
                .as_ref()
                .ok_or("只读检查需要本地接口")?
                .as_ref()
                .map_err(|e| e.clone())?,
        )?;
        std::fs::write(report,serde_json::to_vec_pretty(&json!({"status_ok":true,"configured":s.status.configured,"sharing":s.status.sharing,"saved_count":s.status.saved.len(),"devices_count":s.devices.as_ref().map(Vec::len),"devices_error":s.devices_error,"version":s.status.version,"prefs_ok":true,"holder_revoke":s.holder_revoke})).map_err(|e|e.to_string())?).map_err(|e|e.to_string())?;
        return Ok(());
    }
    let gpu = wgpu::Instance::new(wgpu::InstanceDescriptor {
        backends: wgpu::Backends::DX12,
        flags: wgpu::InstanceFlags::default(),
        memory_budget_thresholds: Default::default(),
        backend_options: Default::default(),
        display: None,
    });
    let adapter = pollster::block_on(gpu.request_adapter(&wgpu::RequestAdapterOptions::default()))
        .map_err(|e| e.to_string())?;
    let gpu_info = adapter.get_info();
    if gpu_info.device_type == wgpu::DeviceType::Cpu {
        return Err("硬件 GPU 不可用".into());
    }
    let (device, queue) =
        pollster::block_on(adapter.request_device(&wgpu::DeviceDescriptor::default()))
            .map_err(|e| e.to_string())?;
    slint::BackendSelector::new()
        .backend_name("winit".into())
        .renderer_name("femtovg-wgpu".into())
        .require_wgpu_30(slint::wgpu_30::WGPUConfiguration::Manual {
            instance: gpu,
            adapter,
            device,
            queue,
        })
        .select()
        .map_err(|e| e.to_string())?;
    let ui = Workbench::new().map_err(|e| e.to_string())?;
    ui.set_viewer_ready(!args.iter().any(|s| s == "--exercise-report"));
    ui.set_admin(preferences.borrow().admin);
    ui.set_can_restart(!backend.external);
    let tray = AppTray::new().map_err(|e| e.to_string())?;
    let brand = icon();
    ui.set_brand_image(brand.clone());
    tray.set_tray_image(brand);
    ui.set_quality_labels(rows(
        quality_catalog()["tiers"]
            .as_array()
            .expect("tiers")
            .iter()
            .map(|v| v["label"].as_str().expect("label").into())
            .collect(),
    ));
    let ctx = Rc::new(RefCell::new(Context {
        snapshot: None,
        selected_device: String::new(),
        confirm: None,
        updated: Instant::now(),
    }));
    let operations=Rc::new(RefCell::new(refresh::Operations::default()));
    let inflight=Rc::new(std::cell::Cell::new(false));
    let (tx, rx) = mpsc::channel::<Request>();
    let (reply_tx, reply_rx) = mpsc::channel();
    if live {
        let window_file = window_file.clone();
        std::thread::spawn(move || {
            if !backend.external {
                if let Err(e) = backend.start() {
                    if reply_tx.send(Reply::Refreshed(None,Err(e))).is_err() {
                        return;
                    }
                }
            }
            let mut cached:Option<state::Snapshot>=None;
            let mut host_check_due = Instant::now();
            while let Ok(req) = rx.recv() {
                let reply = match req {
                    Request::Refresh(full, key) => {
                        // Background tray polls still revalidate the host every
                        // 30 seconds without fetching device and grant lists.
                        let verify = full || Instant::now() >= host_check_due;
                        let result = bridge::Bridge::from_file(&window_file)
                            .and_then(|b| state::fetch_refresh(&b, cached.as_ref(), full, verify));
                        if let Ok(s) = &result {
                            cached = Some(s.clone());
                            if verify { host_check_due = Instant::now() + Duration::from_secs(30); }
                        }
                        Reply::Refreshed(key, result)
                    }
                    Request::StartBackend => {
                        let result = backend.start()
                            .and_then(|_| bridge::Bridge::from_file(&window_file))
                            .and_then(|b| state::fetch(&b));
                        cached = result.as_ref().ok().cloned();
                        Reply::Refreshed(Some("refresh".into()), result)
                    }
                    Request::Shutdown => Reply::Shutdown(backend.shutdown()),
                    Request::Connect { payload, key, target } => {
                        let result = bridge::Bridge::from_file(&window_file)
                            .and_then(|b| connect(b, &payload));
                        Reply::Connected { key, target, result }
                    }
                    Request::Action(v,key) => {
                        let a = v["action"].as_str().expect("action");
                        let result = bridge::Bridge::from_file(&window_file).and_then(|b| match a {
                            "rotate-code" => b.call(&json!({"action":"stop"}))
                                .and_then(|_|b.call(&json!({"action":"share","admin":v["admin"]}))),
                            _ => b.call(&v),
                        });
                        Reply::Action(a.into(),key,result)
                    }
                };
                if reply_tx.send(reply).is_err() {
                    break;
                }
            }
        });
    }
    if let Some(file) = fixture {
        let s: state::Snapshot =
            serde_json::from_slice(&std::fs::read(file).map_err(|e| e.to_string())?)
                .map_err(|e| e.to_string())?;
        apply(&ui, &s, &mut ctx.borrow_mut())?;
        ui.set_fixture_label("布局夹具 · 合成设备与账号 · 未连接真实电脑".into());
    } else {
        inflight.set(true);
        tx.send(Request::Refresh(true,None)).map_err(|e| e.to_string())?;
    }
    let weak = ui.as_weak();
    let recent_context = ctx.clone();
    ui.on_choose_recent(move |id| {
        let u = weak.unwrap();
        u.set_device_input(state::group(&id).into());
        u.set_code_input("".into());
        if !u.get_viewer_ready() {
            return;
        }
        if let Some(snapshot) = &recent_context.borrow().snapshot {
            if let Some(saved) = snapshot.status.saved.iter().find(|s| s.id == id.as_str()) {
                u.invoke_command("saved".into(), saved.grant.clone().into());
            } else if snapshot
                .devices
                .as_ref()
                .is_some_and(|items| items.iter().any(|d| d.id == id.as_str() && d.online))
            {
                u.invoke_command("owner-connect".into(), id);
            } else {
                u.set_feedback("请输入这台设备的验证码，再连接。".into());
            }
        }
    });
    let weak = ui.as_weak();
    let c = ctx.clone();
    ui.on_select_saved(move |grant| {
        let u = weak.unwrap();
        let c = c.borrow();
        if let Some(s) = &c.snapshot {
            if let Some(d) = s.status.saved.iter().find(|d| d.grant == grant.as_str()) {
                u.set_selected_grant(grant);
                u.set_modal_text(
                    format!("{}\n上次连接：未记录\n剩余授权有效期：未记录", d.name).into(),
                );
                u.set_modal_error("".into());
                u.set_modal("saved".into());
            }
        }
    });
    let weak = ui.as_weak();
    let c = ctx.clone();
    ui.on_select_device(move |id| {
        let context=c.borrow();let u=weak.unwrap();let clean=id.chars().filter(|c|c.is_ascii_digit()).collect::<String>();
        if let Some(d)=context.snapshot.as_ref().and_then(|s|s.devices.as_ref()).and_then(|v|v.iter().find(|d|d.id==clean)).cloned() {
            drop(context);
            c.borrow_mut().selected_device=clean.clone();
            u.set_selected_device(clean.clone().into());
            u.set_rename_input(d.name.clone().into());
            u.set_modal_text(format!("{}\n{}\n{}\n最后在线：{}",d.name,state::group(&d.id),if d.online{"在线"}else{"离线"},state::date(d.last_seen)).into());u.set_modal_error("".into());u.set_modal("device".into());
        }
    });
    let weak = ui.as_weak();
    ui.on_save_prefs(move || {
        weak.unwrap().invoke_command("prefs".into(), "".into());
    });
    let weak = ui.as_weak();
    let c = ctx.clone();
    let send = tx.clone();
    let command_prefs = preferences.clone();
    let command_path = local_path.clone();

    let command_ops=operations.clone();let command_inflight=inflight.clone();
    let sessions = Rc::new(RefCell::new(Vec::<session::Panel>::new()));
    let command_sessions = sessions.clone();
    let unattended_before = Rc::new(std::cell::Cell::new(ui.get_unattended_enabled()));
    let command_unattended_before = unattended_before.clone();
    ui.on_command(move|action,param|{
        let u=weak.unwrap();let a=action.as_str();u.set_feedback("".into());u.set_feedback_error(false);u.set_modal_error("".into());
        if a.starts_with("confirm-"){let action=&a[8..];let selected=c.borrow().selected_device.clone();c.borrow_mut().confirm=Some(json!({"action":action,"grant":param.as_str(),"device":selected,"admin":u.get_admin()}));u.set_modal_text(if action=="rotate-code"{"更换验证码会停止当前连接，并重新开启远程协助。确认继续？"}else if action=="logout"{"退出登录会停止本机远程协助。确认退出？"}else if action=="forget"{"仅从常用列表移除，不撤销远端授权。"}else if action=="delete-device"{"删除后，这台设备将从账号设备列表移除。确认删除？"}else if action=="grant-revoke"{"确认撤销授权？此设备下次连接需要重新验证。"}else{"确认撤销授权？"}.into());u.set_modal("confirm".into());return;}
        if a=="copy-share" {let result=clipboard_win::set_clipboard_string(&format!("VeloDesk 设备码：{}\n验证码：{}",u.get_my_device(),u.get_my_code()));u.set_feedback_error(result.is_err());u.set_feedback(match result{Ok(())=>"已复制".into(),Err(e)=>format!("复制失败：{e}").into()});return;}
        if a=="copy-device-id" {let value=state::group(&u.get_selected_device());let result=clipboard_win::set_clipboard_string(&value);u.set_feedback_error(result.is_err());u.set_feedback(match result{Ok(())=>"设备码已复制".into(),Err(e)=>format!("复制失败：{e}").into()});return;}
        if a=="share"{command_prefs.borrow_mut().admin=u.get_admin();if let Err(e)=native::save(&command_path,&command_prefs.borrow()){u.set_feedback_error(true);u.set_feedback(e.into());return;}}
        if a=="restart-backend"{if !command_ops.borrow_mut().start("refresh"){return;}sync_busy(&u,&command_ops.borrow());command_inflight.set(true);send.send(Request::StartBackend).expect("start backend");return;}
        if a=="refresh" {if live && !command_inflight.get() {command_ops.borrow_mut().start("refresh");sync_busy(&u,&command_ops.borrow());command_inflight.set(true);send.send(Request::Refresh(true,Some("refresh".into()))).expect("refresh worker");}return;}
        if a=="upload-diagnostics" {
            let flush_result = command_sessions.borrow().iter().try_for_each(session::Panel::flush_diagnostics);
            if let Err(error) = flush_result { u.set_feedback_error(true); u.set_feedback(format!("已上传部分/失败: {error}").into()); return; }
        }
        let payload=match a {
            "confirmed"=>match c.borrow_mut().confirm.take(){Some(v)=>v,None=>return},
            "login"|"register"=>{let password=u.get_password().to_string();if !(10..=256).contains(&password.chars().count()){u.set_modal_error("密码需要 10–256 个字符".into());return;}u.set_password("".into());json!({"action":a,"username":u.get_username().as_str(),"password":password})},
            "configure"=>{
                let mut server=u.get_server_input().trim().to_string();
                let mut pin=u.get_pin_input().trim().to_string();
                let mut token=u.get_enrollment_input().trim().to_string();
                if server.starts_with('{') {
                    let parsed: Value = match serde_json::from_str(&server) {
                        Ok(v) => v,
                        Err(e) => { u.set_modal_error(format!("配置 JSON 格式有误：{e}").into()); return; }
                    };
                    server = parsed["server"].as_str().unwrap_or("").trim().to_string();
                    if let Some(p) = parsed["pin"].as_str() { pin = p.trim().to_string(); }
                    if let Some(t) = parsed["enrollmentToken"].as_str() { token = t.trim().to_string(); }
                    u.set_server_input(server.clone().into());
                    u.set_pin_input(pin.clone().into());
                    u.set_enrollment_input(token.clone().into());
                }
                let normalized_pin: String = pin.chars().filter(|c| !c.is_whitespace() && *c != ':').collect::<String>().to_ascii_lowercase();
                if !server.starts_with("https://") || server.len() <= "https://".len() {
                    u.set_modal_error("服务器地址须以 https:// 开头".into());
                    return;
                }
                if normalized_pin.len() != 64 || !normalized_pin.chars().all(|c| c.is_ascii_hexdigit()) {
                    u.set_modal_error("证书指纹须为 64 位十六进制 SHA-256".into());
                    return;
                }
                u.set_pin_input(normalized_pin.clone().into());
                json!({"action":"configure","config":{"server":server,"pin":normalized_pin,"enrollmentToken":token}})
            },
            "share"=>json!({"action":"share","admin":u.get_admin()}),
            "unattended-set"=>{command_unattended_before.set(param != "1");json!({"action":"unattended-set","enabled":param == "1"})},
            "prefs"=>json!({"action":"prefs","quality":quality_catalog()["tiers"][u.get_quality_index() as usize]["value"],"network":(["auto","fixed","cellular"][u.get_network_index() as usize])}),
            "clear-recent"=>json!({"action":"clear-recent"}),
            "grants"=>{if param.is_empty(){c.borrow_mut().selected_device=String::new();}u.set_grants(rows(vec![]));u.set_modal_text("正在读取授权…".into());u.set_modal("grants".into());json!({"action":a,"device":c.borrow().selected_device})},
            "rename-device"=>{let device=u.get_selected_device().chars().filter(|ch|ch.is_ascii_digit()).collect::<String>();let name=u.get_rename_input().trim().to_string();if name.is_empty(){u.set_modal_error("设备名称不能为空".into());return;}json!({"action":"rename-device","device":device,"name":name})},
            "delete-device"=>{let device=u.get_selected_device().chars().filter(|ch|ch.is_ascii_digit()).collect::<String>();json!({"action":"delete-device","device":device})},
            "qr"=>{u.set_qr_image(slint::Image::default());u.set_modal("qr".into());u.set_modal_error("正在生成…".into());json!({"action":"qr"})},
            "resolve"=>json!({"action":"resolve","device":u.get_device_input().chars().filter(|c|c.is_ascii_digit()).collect::<String>(),"code":u.get_code_input().chars().filter(|c|c.is_ascii_digit()).collect::<String>(),"remember":u.get_remember()}),
            "saved"=>json!({"action":"saved","grant":param.as_str()}),
            "owned"|"owner-connect"=>json!({"action":"owner-connect","device":param.chars().filter(|c|c.is_ascii_digit()).collect::<String>()}),
            "stop"|"diagnostics"|"open-log"|"upload-diagnostics"=>json!({"action":a}),
            _=>{u.set_feedback("未识别的工作台操作".into());return;}
        };
        if !live {u.set_feedback("布局夹具：未发送到真实服务".into());return;}
        let actual=payload["action"].as_str().expect("action");let target=payload["device"].as_str().or_else(||payload["grant"].as_str()).unwrap_or("");
        let operation=if actual=="unattended-set"{"unattended-set".to_owned()}else{refresh::key(actual,target)};let conflicts=if actual=="unattended-set"{command_ops.borrow().has("share")}else{matches!(actual,"share"|"stop"|"rotate-code")&&command_ops.borrow().has("unattended-set")};if conflicts||!command_ops.borrow_mut().start(&operation){return;}
        u.set_action_label(match payload["action"].as_str(){Some("login")=>"登录中…",Some("register")=>"注册中…",Some("logout")=>"正在退出登录…",Some("configure")=>"正在保存服务器配置…",_=>"正在处理…"}.into());sync_busy(&u,&command_ops.borrow());
        let request = match connection_target(&payload, c.borrow().snapshot.as_ref()) {
            Some(target) => Request::Connect { payload, key: operation, target },
            None => Request::Action(payload, operation),
        };
        send.send(request).expect("action worker");
    });
    let weak = ui.as_weak();
    tray.on_show_main(move || {
        let u = weak.unwrap();
        u.show().expect("show workbench");
        u.window().with_winit_window(|w| {
            w.set_minimized(false);
            w.focus_window();
        });
    });
    let weak = ui.as_weak();
    tray.on_stop_sharing(move || weak.unwrap().invoke_command("stop".into(), "".into()));
    let weak = ui.as_weak();
    let quit_tx = tx.clone();
    let owns_backend = live && external.is_none();
    tray.on_quit_app(move || {
        let u = weak.unwrap();
        // Owned children are checked by the worker. The last UI snapshot can
        // still say "connected" after a crash or a failed backend restart.
        if !owns_backend && u.get_connected() {
            u.set_modal_text("本机正在被控制，请先停止远程协助再退出。".into());
            u.set_modal_error("本机正在被控制，请先停止远程协助再退出。".into());
            u.set_modal("account".into());
            return;
        }
        if live {
            u.set_busy(true);
            quit_tx.send(Request::Shutdown).expect("shutdown worker");
        } else {
            slint::quit_event_loop().expect("quit fixture");
        }
    });
    let weak = ui.as_weak();
    let close_tx = tx.clone();
    ui.window().on_close_requested(move || {
        let u = weak.unwrap();
        if live {
            u.set_busy(true);
            close_tx.send(Request::Shutdown).expect("shutdown worker");
        } else {
            slint::quit_event_loop().expect("close fixture");
        }
        slint::CloseRequestResponse::KeepWindowShown
    });
    if !tray_only {
        ui.show().map_err(|e| e.to_string())?;
    }
    let tick_sessions = sessions.clone();
    let viewer_fixture = args.iter().any(|s| s == "--viewer-fixture");
    let mut viewer_launched = false;
    let timer = Timer::default();
    let weak = ui.as_weak();
    let tray_weak = tray.as_weak();
    let c = ctx.clone();
    let send = tx.clone();
    let start = Instant::now();
    let mut refresh_schedule=refresh::Schedule::default();
    let mut page = 0;
    let mut next_capture = Instant::now() + Duration::from_secs(1);
    let mut captured = Vec::<Value>::new();
    let exercise_report = arg("--exercise-report").map(PathBuf::from);
    let mut exercise_step = 0;
    let mut exercise_done = false;
    let mut capture_error = None;
    let mut last_feedback = String::new();
    let mut feedback_since = Instant::now();
    let seconds = arg("--seconds")
        .map(|s| s.parse::<u64>())
        .transpose()
        .map_err(|e| e.to_string())?;
    let native_errors = Rc::new(RefCell::new(None));
    let tick_native_errors = native_errors.clone();
    let mut native_initialized = false;
    let mut next_tray_status = Instant::now() + Duration::from_secs(5);
    let requested_size = (arg("--width"), arg("--height"));
    let whole_window = args.iter().any(|s| s == "--whole-window");
    let window_preferences = preferences.clone();
    let tick_ops=operations.clone();let tick_inflight=inflight.clone();
    let mut checks28=qa28::Checks::new(arg("--qa28-output").map(PathBuf::from),arg("--trust-check").map(|s|s.parse().expect("trust count")));
    let idle_fixture=args.iter().any(|s|s=="--idle-capture");
    let mut last_saved = Instant::now();
    let tick_path = local_path.clone();
    let mut qa = qa::Checks {
        auth: arg("--auth-case"),
        report: arg("--inspect-report").map(PathBuf::from),
        step: 0,
        started: Instant::now(),
        loading: false,
        change_window: args.iter().any(|s| s == "--change-window"),
        initial: None,
    };
    timer.start(TimerMode::Repeated,Duration::from_millis(100),move||{
        let u=weak.unwrap();let tray=tray_weak.unwrap();
            if !native_initialized && u.window().is_visible() && u.window().with_winit_window(|_| ()).is_some(){let result=(||->Result<()>{    native::decorate(&u)?;
    if let (Some(w), Some(h)) = (&requested_size.0,&requested_size.1) {
        let w = w.parse::<u32>().map_err(|e| e.to_string())?;
        let h = h.parse::<u32>().map_err(|e| e.to_string())?;
        if !whole_window {
            u.window().with_winit_window(|v| v.set_decorations(false));
        }
        u.window().with_winit_window(|window|{let _=window.request_inner_size(slint::winit_030::winit::dpi::PhysicalSize::new(w,h));});
    } else {
        native::restore(&u, window_preferences.borrow().placement.as_ref())?;
    }
Ok(())})();if let Err(e)=result{*tick_native_errors.borrow_mut()=Some(e);slint::quit_event_loop().expect("native setup error");return;}native_initialized=true;}
        if start.elapsed()<Duration::from_millis(700){if let (Some(w),Some(h))=(&requested_size.0,&requested_size.1){let w=w.parse::<u32>().expect("fixture width");let h=h.parse::<u32>().expect("fixture height");u.window().with_winit_window(|window|{let _=window.request_inner_size(slint::winit_030::winit::dpi::PhysicalSize::new(w,h));});}}
            if native_initialized && u.window().is_visible() {if let Some(p)=native::placement(&u){window_preferences.borrow_mut().placement=Some(p);}}
            if last_saved.elapsed()>Duration::from_secs(1){window_preferences.borrow_mut().admin=u.get_admin();if let Err(e)=native::save(&tick_path,&window_preferences.borrow()){eprintln!("窗口偏好保存失败：{e}");}last_saved=Instant::now();}
let size=u.window().size();let scale=u.window().scale_factor();u.set_compact(size.height as f32/scale<480.);u.set_wide(size.width as f32/scale>=880.);
        if unsafe{WaitForSingleObject(instance.wake,0)}.0==0 {u.show().expect("wake workbench");u.window().with_winit_window(|w|{w.set_minimized(false);w.focus_window();});}
        while let Ok(reply)=reply_rx.try_recv(){match reply {
            Reply::Shutdown(Ok(()))=>{slint::quit_event_loop().expect("shutdown complete");},Reply::Shutdown(Err(e))=>{
                sync_busy(&u, &tick_ops.borrow());
                u.set_modal_text("无法退出 VeloDesk".into());
                u.set_modal_error(e.into());
                u.set_modal("account".into());
                u.show().expect("show shutdown error");
            },
            Reply::Refreshed(key,Ok(s))=>{tick_inflight.set(false);if let Some(k)=key{tick_ops.borrow_mut().finish(&k);}if let Err(e)=apply(&u,&s,&mut c.borrow_mut()){u.set_ready(false);u.set_status_text(e.into());}sync_busy(&u,&tick_ops.borrow());},
            Reply::Refreshed(key,Err(e))=>{tick_inflight.set(false);if let Some(k)=key{tick_ops.borrow_mut().finish(&k);}sync_busy(&u,&tick_ops.borrow());u.set_has_device(false);u.set_backend_missing(e.contains("未运行")||e.contains("读取本地接口"));u.set_my_device(e.clone().into());u.set_ready(false);u.set_status_text(format!("无法连接服务：{e}").into());u.set_devices_error(format!("刷新失败：{e}。列表保留上次同步结果，请重试。",).into());},
            Reply::Connected { key, target, result } => {
                tick_ops.borrow_mut().finish(&key);
                sync_busy(&u,&tick_ops.borrow());
                let session = result.and_then(|(admission, mut info)| {
                    info["network"] = json!(["auto","fixed","cellular"][u.get_network_index().clamp(0,2) as usize]);
                    let monitor = u.window().with_winit_window(|w| w.current_monitor()).flatten();
                    let quality = quality_catalog()["tiers"][u.get_quality_index() as usize]["value"]
                        .as_str().expect("tier").to_owned();
                    session::Panel::new(admission, info, target, quality, false, monitor)
                });
                u.set_feedback_error(session.is_err());
                match session {
                    Ok(panel) => {
                        tick_sessions.borrow_mut().push(panel);
                        u.set_feedback("正在连接…".into());
                    }
                    Err(e) => {
                        u.set_feedback(e.clone().into());
                        u.set_modal_error(e.into());
                    }
                }
            }
            Reply::Action(a,key,result)=>match result {
                Err(e)=>{if a=="unattended-set" {
                    u.set_unattended_enabled(unattended_before.get());
                }tick_ops.borrow_mut().finish(&key);sync_busy(&u,&tick_ops.borrow());u.set_feedback_error(true);let error=if a=="unattended-set"{unattended_action_error(&e)}else{e.clone()};let message=if a=="upload-diagnostics"{format!("已上传部分/失败: {error}")}else{error.clone()};u.set_feedback(message.into());u.set_modal_error(error.into());if a=="prefs"{let old=c.borrow().snapshot.clone();if let Some(s)=old{c.borrow_mut().snapshot=None;apply(&u,&s,&mut c.borrow_mut()).expect("restore known prefs");}}},
                Ok(v)=>{
                    let feedback=match a.as_str(){"upload-diagnostics"=>if v["ok"].as_bool()==Some(true){v["uploaded"].as_u64().map(|n|format!("已上传 {n} 条日志")).ok_or_else(||"上传响应缺少 uploaded 数量".to_owned())}else{Err(format!("已上传部分/失败: {}",v["error"].as_str().unwrap_or("服务未确认上传成功")))},"diagnostics"=>v["text"].as_str().ok_or_else(||"诊断缺少 text".to_owned()).and_then(|s|clipboard_win::set_clipboard_string(s).map_err(|_|"复制诊断失败".to_owned())).map(|_|"已复制诊断".to_owned()),"qr"=>qr(&v).map(|image|{u.set_qr_image(image);"二维码已生成".to_owned()}).map_err(|_|"二维码解析失败".to_owned()),"grants"=>{match serde_json::from_value::<Vec<state::Grant>>(v["grants"].clone()){Ok(items)=>{u.set_modal_text(if items.is_empty(){"尚无授权"}else{"已授权的设备"}.into());u.set_grants(rows(items.iter().map(|g|DeviceRow{id:"".into(),name:g.name.clone().into(),state:"".into(),online:false,local:false,grant:g.id.clone().into(),detail:format!("上次连接：{} · 到期：{}",state::date(g.last_connected),state::date(g.expires)).into(),busy:false,hidden:false}).collect()));Ok("授权已更新".to_owned())},Err(_)=>Err("grants 字段无效".to_owned())}},_=>{u.set_modal("".into());Ok("已完成".to_owned())}};
                    match feedback{Ok(m)=>{u.set_feedback_error(false);u.set_feedback(m.into());u.set_modal_error("".into());},Err(e)=>{if a=="upload-diagnostics"{u.set_feedback_error(true);u.set_feedback(e.clone().into());}u.set_modal_error(e.into())}}
                    if !["grants","qr","diagnostics","open-log","upload-diagnostics"].contains(&a.as_str()){tick_inflight.set(true);send.send(Request::Refresh(true,Some(key))).expect("refresh after action");}else{tick_ops.borrow_mut().finish(&key);sync_busy(&u,&tick_ops.borrow());}
                }
            }
        }}
        let feedback=u.get_feedback().to_string();if feedback!=last_feedback{last_feedback=feedback.clone();feedback_since=Instant::now();}if !feedback.is_empty()&&!u.get_feedback_error()&&feedback_since.elapsed()>Duration::from_secs(3){u.set_feedback("".into());}
        if let Some(path)=&exercise_report {if !exercise_done {
            let context_copy=Context{snapshot:c.borrow().snapshot.clone(),selected_device:c.borrow().selected_device.clone(),confirm:None,updated:c.borrow().updated};
            let result=exercise(&mut exercise_step,&u,&context_copy);
            if exercise_step==13 && !u.get_busy(){save_png(&path.with_file_name("about-slint.png"),u.window().take_snapshot().expect("about snapshot")).expect("save about");}
            let terminal=match result {Ok(true)=>Some(json!({"passed":true,"steps":exercise_step})),Err(e)=>Some(json!({"passed":false,"step":exercise_step,"error":e})),Ok(false) if start.elapsed()>Duration::from_secs(40)=>Some(json!({"passed":false,"step":exercise_step,"error":"fixture exercise did not complete"})),Ok(false)=>None};
            if let Some(report)=terminal{std::fs::write(path,serde_json::to_vec_pretty(&report).expect("exercise JSON")).expect("exercise report");exercise_done=true;slint::quit_event_loop().expect("end exercise");}
        }}
        if viewer_fixture&&!viewer_launched&&!u.get_busy(){if c.borrow().snapshot.as_ref().is_some_and(|s|s.status.version=="R1-fixture"){u.set_busy(true);tick_ops.borrow_mut().start("pair");sync_busy(&u,&tick_ops.borrow());send.send(Request::Connect { payload: json!({"action":"pair","link":"synthetic-fixture"}), key: "pair".into(), target: "本机合成设备".into() }).expect("fixture pair");viewer_launched=true;}else{*tick_native_errors.borrow_mut()=Some("viewer fixture requires isolated R1-fixture bridge".into());slint::quit_event_loop().expect("fixture guard");}}
        tick_sessions.borrow_mut().retain_mut(|p|p.tick());
        let checks28_isolated=c.borrow().snapshot.as_ref().is_some_and(|s|s.status.version=="R1-fixture");match checks28.tick(&u,checks28_isolated){Ok(true)=>{slint::quit_event_loop().expect("#28 QA complete");},Err(e)=>{*tick_native_errors.borrow_mut()=Some(e);slint::quit_event_loop().expect("#28 QA failed");},Ok(false)=>{}}
        match qa.tick(&u){Ok(true)=>{slint::quit_event_loop().expect("QA complete");},Err(e)=>{*tick_native_errors.borrow_mut()=Some(e);slint::quit_event_loop().expect("QA failed");},Ok(false)=>{}}
        tick(&u,&c.borrow());let status = u.get_status_text();
        let tooltip = if !u.get_backend_missing() {
            c.borrow().snapshot.as_ref().map(|s| format!("{} · {status}", s.host.summary())).unwrap_or_else(|| status.to_string())
        } else { status.to_string() };
        tray.set_status(tooltip.into());tray.set_sharing(u.get_sharing());tray.set_busy(u.get_share_busy());
        let foreground=u.window().with_winit_window(|w|w.has_focus()&&w.is_visible()!=Some(false)&&w.is_minimized()!=Some(true)).unwrap_or(false)||(idle_fixture&&checks28_isolated);
        if live {if let Some(full)=refresh_schedule.poll(start.elapsed().as_millis()as u64,foreground,u.get_sharing()||u.get_connected(),tick_inflight.get()||tick_ops.borrow().any()){tick_inflight.set(true);send.send(Request::Refresh(full,None)).expect("poll worker");}}
        if live && !foreground && Instant::now() >= next_tray_status && !tick_inflight.get() && !tick_ops.borrow().any() {
            next_tray_status = Instant::now() + Duration::from_secs(5);
            tick_inflight.set(true);
            send.send(Request::Refresh(false,None)).expect("tray status worker");
        }
        if let Some(dir)=&capture {if Instant::now()>=next_capture {
            let name=format!("page-{page}.png");let whole=whole_window;let result=u.window().take_snapshot().map_err(|e|e.to_string()).and_then(|pixels|{let(width,height)=(pixels.width(),pixels.height());save_png(&dir.join(&name),pixels)?;if whole{native::whole_window(&u,&dir.join(format!("whole-page-{page}.png")))?;}Ok((width,height))});
            match result {Ok((w,h))=>captured.push(json!({"file":name,"width":w,"height":h,"scale":u.window().scale_factor()})),Err(e)=>capture_error=Some(e)};
            page+=1;if page==4{std::fs::write(dir.join("report.json"),serde_json::to_vec_pretty(&json!({"captures":captured,"error":capture_error,"adapter":gpu_info.name,"scale_source":if std::env::var_os("SLINT_SCALE_FACTOR").is_some(){"application override"}else{"native system DPI"},"duration_ms":start.elapsed().as_millis()})).expect("report JSON")).expect("write capture report");slint::quit_event_loop().expect("finish captures");}else{u.set_page(page);next_capture=Instant::now()+Duration::from_millis(400);}
        }}
        if seconds.is_some_and(|s|start.elapsed().as_secs()>=s){slint::quit_event_loop().expect("timed exit");}
    });
    slint::run_event_loop_until_quit().map_err(|e| e.to_string())?;
    if let Some(e) = native_errors.borrow_mut().take() {
        return Err(e);
    }
    preferences.borrow_mut().admin = ui.get_admin();
    if let Err(e) = native::save(&local_path, &preferences.borrow()) {
        eprintln!("窗口偏好保存失败：{e}");
    }
    timer.stop();
    drop(tray);
    Ok(())
}
