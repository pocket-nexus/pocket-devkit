//! The USB developer host over `pocket-usb.skprx` (`PocketVitaUsbForUser`).
//! Only the worker thread touches storage or kernel USB syscalls; the render
//! thread owns QuickJS/GXM and exchanges bounded messages with it.
use crate::dev_protocol::{self as wire, Bundle, Command, Op, Session};
use serde_json::{json, Value};
use std::{
    fs,
    io::{Read, Write},
    sync::{
        atomic::{AtomicBool, AtomicI32, AtomicU32, Ordering},
        mpsc::{self, Receiver, SyncSender},
        Arc, Mutex, OnceLock,
    },
    time::{Duration, Instant},
};

include!(concat!(env!("OUT_DIR"), "/dev_identity.rs"));

const USB_PAYLOAD_STAGING: &str = "ux0:/data/pocketjs-dev/usb-payload.bin";
const USB_CAPTURE_STAGING: &str = "ux0:/data/pocketjs-dev/usb-capture.rgba";

#[repr(C)]
struct PocketUsbState {
    connected: u32,
    last_host_ms: u32,
    uptime_ms: u32,
    rx_packets: u32,
    tx_packets: u32,
    session: [u8; 36],
}

extern "C" {
    fn pocketUsbVersion() -> i32;
    fn pocketUsbGetState(user_out: *mut PocketUsbState) -> i32;
    fn pocketUsbPublishStatus(user_title: *const u8, user_json: *const u8, json_len: u32) -> i32;
    fn pocketUsbPollCommand(
        user_json_out: *mut u8,
        cap: u32,
        user_payload_len_out: *mut u32,
        timeout_ms: u32,
    ) -> i32;
    fn pocketUsbPublishReply(user_json: *const u8, json_len: u32, pixels_len: u32) -> i32;
}

#[derive(Default)]
struct Link {
    driver: AtomicI32,
    connected: AtomicBool,
    last_ms: AtomicU32,
    diagnostic: Mutex<String>,
    telemetry: Mutex<Value>,
}

fn clock_ms() -> u32 {
    unsafe { (vitasdk_sys::sceKernelGetProcessTimeWide() / 1000) as u32 }
}

pub struct Request {
    pub command: Command,
    pub bundle: Option<Bundle>,
    pub native_path: Option<String>,
    pub reply: SyncSender<Reply>,
    pub expires: Instant,
}

pub struct Reply {
    pub result: Result<Value, String>,
    pub pixels: Option<Vec<u8>>,
}

impl Request {
    pub fn finish(self, result: Result<Value, String>) {
        let _ = self.reply.try_send(Reply {
            result,
            pixels: None,
        });
    }
}

pub struct Host {
    requests: Receiver<Request>,
    shared: Arc<Mutex<Value>>,
    pub menu: crate::devmenu::Menu,
    pub generation: u32,
    pub active_hash: String,
    pub error: String,
    pub notice: String,
    /// Native engine telemetry reported under `engine` in every status receipt.
    pub engine: Value,
    boot: String,
    native_slot: &'static str,
    captures: SyncSender<Reply>,
    link: Arc<Link>,
}

impl Host {
    pub fn new() -> Self {
        let (tx, rx) = mpsc::sync_channel(1);
        let (capture_tx, capture_rx) = mpsc::sync_channel(1);
        let boot = format!("{:016x}", unsafe {
            vitasdk_sys::sceKernelGetProcessTimeWide()
        });
        let shared = Arc::new(Mutex::new(json!({})));
        let link = Arc::new(Link::default());
        if !TITLE_ID.is_empty() {
            let state = shared.clone();
            let worker_link = link.clone();
            if let Err(error) = std::thread::Builder::new()
                .name("pocket-vita-usb".into())
                .stack_size(512 * 1024)
                .spawn(move || worker(tx, capture_rx, state, worker_link))
            {
                *link.diagnostic.lock().unwrap() = format!("worker start: {error}");
            }
        }
        Self {
            requests: rx,
            shared,
            menu: Default::default(),
            generation: 0,
            active_hash: String::new(),
            error: String::new(),
            notice: "USB commands: status / push / native / capture / launch".into(),
            engine: Value::Null,
            boot,
            native_slot: current_native_slot(),
            captures: capture_tx,
            link,
        }
    }

    pub fn poll(&self) -> Option<Request> {
        let request = self.requests.try_recv().ok()?;
        if Instant::now() >= request.expires {
            request.finish(Err("command expired before a frame boundary".into()));
            None
        } else {
            Some(request)
        }
    }

    pub unsafe fn capture_from_menu(&mut self, frame: u32) {
        self.notice = if self.captures.try_send(self.capture(frame)).is_ok() {
            "Frame queued for USB: menu-capture.rgba / menu-capture.json".into()
        } else {
            "Capture pending; start `bun run vita serve` on the computer".into()
        };
    }

    pub fn publish(&self, frame: u32, app: &str) {
        if let Ok(mut state) = self.shared.try_lock() {
            *state = self.status(frame, app);
        }
    }

    pub fn status(&self, frame: u32, app: &str) -> Value {
        json!({
            "version": wire::VERSION,
            "transport": "pocket-usb",
            "titleId": TITLE_ID,
            "nativeBuild": NATIVE_BUILD,
            "nativeSlot": self.native_slot,
            "nativePath": current_native_path(),
            "boot": self.boot,
            "frame": frame,
            "app": app,
            "generation": self.generation,
            "bundle": self.active_hash,
            "error": self.error,
            "menu": self.menu.visible,
            "driverResult": self.link.driver.load(Ordering::Relaxed),
            "telemetry": self.link.telemetry.try_lock().map(|v| v.clone()).unwrap_or(Value::Null),
            "engine": self.engine,
            "frameTiming": frame_timing(),
            "usbDiagnostic": self.link.diagnostic.try_lock().map(|s| s.clone()).unwrap_or_default()
        })
    }

    pub unsafe fn overlay(&self) {
        if !self.menu.visible {
            return;
        }
        pocketjs_vita::overlay::panel(&[
            "Pocket Devkit / PS Vita".into(),
            {
                let driver = self.link.driver.load(Ordering::Relaxed);
                let state = if self.link.connected.load(Ordering::Relaxed) {
                    "connected".into()
                } else if driver < 0 {
                    format!("waiting / driver 0x{:08x}", driver as u32)
                } else {
                    "waiting for computer".into()
                };
                format!("USB {state}   /   {TITLE_ID}")
            },
            format!("Native {}", NATIVE_BUILD),
            format!(
                "Guest {}   /   generation {}",
                self.active_hash, self.generation
            ),
            self.notice.chars().take(76).collect(),
            if self.error.is_empty() {
                "Guest running".into()
            } else {
                format!("Error: {}", self.error.chars().take(65).collect::<String>())
            },
            self.link
                .diagnostic
                .try_lock()
                .map(|s| {
                    if s.is_empty() {
                        "Computer: bun run vita serve".into()
                    } else {
                        s.chars().take(80).collect()
                    }
                })
                .unwrap_or_default(),
            self.link
                .telemetry
                .try_lock()
                .ok()
                .and_then(|v| {
                    v["batteryPercent"].as_i64().map(|percent| {
                        format!(
                            "Battery {percent}% / {}",
                            if v["charging"].as_bool() == Some(true) {
                                "charging"
                            } else {
                                "not charging"
                            }
                        )
                    })
                })
                .unwrap_or_else(|| "Battery status pending".into()),
            "L + R + SELECT    Open / close this menu".into(),
            "Cross    Reload guest".into(),
            "Square   Capture GXM frame over USB".into(),
            "Triangle Reset to bundled guest".into(),
            "Circle   Resume".into(),
        ]);
    }

    pub unsafe fn capture(&self, frame: u32) -> Reply {
        let framebuffer = vita2d_sys::vita2d_get_current_fb().cast::<u8>();
        if framebuffer.is_null() {
            return Reply {
                result: Err("GXM framebuffer unavailable".into()),
                pixels: None,
            };
        }
        vita2d_sys::vita2d_wait_rendering_done();
        let pixels = std::slice::from_raw_parts(framebuffer, 960 * 544 * 4).to_vec();
        Reply {
            result: Ok(json!({
                "frame": frame,
                "width": 960,
                "height": 544,
                "stride": 960,
                "format": "RGBA8",
                "source": "GXM",
                "generation": self.generation,
                "bundle": self.active_hash,
                "nativeBuild": NATIVE_BUILD
            })),
            pixels: Some(pixels),
        }
    }
}

fn frame_timing() -> Value {
    let timing = pocketjs_vita::frame_timing::averages();
    json!({"advance": timing.advance, "gpuWait": timing.gpu_wait, "render": timing.render, "frame": timing.frame})
}

fn read_bounded(path: &str, cap: usize) -> Result<Vec<u8>, String> {
    let mut f = fs::File::open(path).map_err(|e| e.to_string())?;
    let mut buf = vec![0u8; 32 * 1024];
    let mut out = Vec::new();
    loop {
        let n = f.read(&mut buf).map_err(|e| e.to_string())?;
        if n == 0 {
            break;
        }
        if out.len() + n > cap {
            return Err("file exceeds protocol limit".into());
        }
        out.extend_from_slice(&buf[..n]);
    }
    Ok(out)
}

fn atomic_write(path: &str, bytes: &[u8]) -> Result<(), String> {
    let temp = format!("{path}.tmp");
    let mut file = fs::File::create(&temp).map_err(|e| e.to_string())?;
    file.write_all(bytes).map_err(|e| e.to_string())?;
    drop(file);
    match fs::rename(&temp, path) {
        Ok(()) => Ok(()),
        Err(_) if path.starts_with("ux0:/") && fs::metadata(path).is_ok() => {
            fs::remove_file(path).map_err(|e| e.to_string())?;
            fs::rename(temp, path).map_err(|e| e.to_string())
        }
        Err(error) => Err(error.to_string()),
    }
}

fn move_staged_payload(dst: &str) -> Result<(), String> {
    if let Some((parent, _)) = dst.rsplit_once('/') {
        let _ = fs::create_dir_all(parent);
    }
    if fs::metadata(dst).is_ok() {
        let _ = fs::remove_file(dst);
    }
    if fs::rename(USB_PAYLOAD_STAGING, dst).is_ok() {
        return Ok(());
    }
    let bytes = read_bounded(USB_PAYLOAD_STAGING, wire::MAX_NATIVE)?;
    atomic_write(dst, &bytes)?;
    let _ = fs::remove_file(USB_PAYLOAD_STAGING);
    Ok(())
}

unsafe fn start_driver(diagnostic: &str) -> i32 {
    #[repr(C)]
    struct Args {
        size: u32,
        pid: i32,
        args: u32,
        argp: *mut std::ffi::c_void,
        flags: i32,
    }
    extern "C" {
        fn taiLoadStartKernelModuleForUser(path: *const i8, args: *mut Args) -> i32;
        fn _vshKernelSearchModuleByName(name: *const i8, buffer: *mut u32) -> i32;
    }
    let mut search = [0_u32; 2];
    let resident = _vshKernelSearchModuleByName(c"PocketVitaUsb".as_ptr(), search.as_mut_ptr());
    if resident >= 0 {
        return resident;
    }
    let diagnostic = std::ffi::CString::new(diagnostic).unwrap();
    let mut args = Args {
        size: std::mem::size_of::<Args>() as u32,
        pid: 0x10005,
        args: diagnostic.as_bytes_with_nul().len() as u32,
        argp: diagnostic.as_ptr().cast_mut().cast(),
        flags: 0,
    };
    let path = std::ffi::CString::new(format!("ux0:/app/{TITLE_ID}/pocket-usb.skprx")).unwrap();
    let loaded = taiLoadStartKernelModuleForUser(path.as_ptr(), &mut args);
    if loaded >= 0 && pocketUsbVersion() < 0 {
        // Re-execute the active slot once so SceKernelModulemgr binds weak user syscalls.
        let self_target = match current_native_slot() {
            "a" => "app0:/pocket-dev-a.self",
            "b" => "app0:/pocket-dev-b.self",
            _ => "app0:/eboot.bin",
        };
        let _ = exec_native(self_target);
    }
    loaded
}

fn current_native_path() -> &'static str {
    static PATH: OnceLock<String> = OnceLock::new();
    PATH.get_or_init(|| unsafe {
        let id =
            vitasdk_sys::sceKernelGetModuleIdByAddr(current_native_path as *const () as *mut _);
        let mut info: vitasdk_sys::SceKernelModuleInfo = std::mem::zeroed();
        info.size = std::mem::size_of_val(&info) as u32;
        if id < 0 || vitasdk_sys::sceKernelGetModuleInfo(id, &mut info) < 0 {
            return String::new();
        }
        let bytes: Vec<u8> = info
            .path
            .iter()
            .take_while(|&&b| b != 0)
            .map(|&b| b as u8)
            .collect();
        String::from_utf8(bytes).unwrap_or_default()
    })
}

fn current_native_slot() -> &'static str {
    match current_native_path().rsplit('/').next() {
        Some("pocket-dev-a.self") => "a",
        Some("pocket-dev-b.self") => "b",
        Some("eboot.bin") => "installed",
        _ => "unknown",
    }
}

fn allow_native_slot_write() -> Result<(), String> {
    static UNMOUNTED: AtomicBool = AtomicBool::new(false);
    if !UNMOUNTED.load(Ordering::Relaxed) {
        extern "C" {
            fn sceAppMgrUmount(mount: *const i8) -> i32;
        }
        let code = unsafe { sceAppMgrUmount(c"app0:".as_ptr()) };
        if code < 0 {
            return Err(format!(
                "unmount app0 for native slot: 0x{:08x}",
                code as u32
            ));
        }
        UNMOUNTED.store(true, Ordering::Relaxed);
    }
    Ok(())
}

fn prepare(
    command: &Command,
    local: &str,
) -> Result<(Option<Bundle>, Option<String>), String> {
    if !matches!(command.op, Op::Push | Op::Native | Op::Stage) {
        return Ok((None, None));
    }
    let cap = match command.op {
        Op::Native => wire::MAX_NATIVE,
        Op::Stage => wire::MAX_STAGE,
        _ => wire::MAX_PACKAGE,
    };

    if command.op == Op::Stage {
        let path = wire::stage_path(command, TITLE_ID);
        if command.into == "app" {
            allow_native_slot_write()?;
        } else {
            fs::create_dir_all(wire::STAGE_DIRECTORY)
                .map_err(|e| format!("create {}: {e}", wire::STAGE_DIRECTORY))?;
        }
        move_staged_payload(&path).map_err(|e| format!("stage {path}: {e}"))?;
        let written = read_bounded(&path, cap).map_err(|e| format!("read back {path}: {e}"))?;
        command.check_payload(&written)?;
        return Ok((None, None));
    }

    if command.op == Op::Push {
        let bytes = read_bounded(USB_PAYLOAD_STAGING, cap)?;
        let _ = fs::remove_file(USB_PAYLOAD_STAGING);
        command.check_payload(&bytes)?;
        let plan: Value = serde_json::from_str(PLAN).map_err(|e| e.to_string())?;
        return Ok((Some(wire::admit(&bytes, &plan)?), None));
    }

    // Op::Native: verify SCE\0 magic on staged file, move into inactive slot in O(1), verify hash.
    if command.title_id != TITLE_ID {
        let _ = fs::remove_file(USB_PAYLOAD_STAGING);
        return Err("native update must match this title".into());
    }
    let mut header = [0u8; 4];
    {
        let mut f = fs::File::open(USB_PAYLOAD_STAGING).map_err(|e| e.to_string())?;
        f.read_exact(&mut header).map_err(|e| e.to_string())?;
    }
    if &header != b"SCE\0" {
        let _ = fs::remove_file(USB_PAYLOAD_STAGING);
        return Err("native update must be a Vita SELF for this title".into());
    }
    let slot = match current_native_slot() {
        "a" => "b",
        "b" | "installed" => "a",
        _ => {
            let _ = fs::remove_file(USB_PAYLOAD_STAGING);
            return Err("cannot identify the running SELF; native slots left untouched".into());
        }
    };
    let path = format!("ux0:/app/{TITLE_ID}/pocket-dev-{slot}.self");
    allow_native_slot_write()?;
    move_staged_payload(&path).map_err(|e| format!("write native slot {slot}: {e}"))?;
    let installed =
        read_bounded(&path, cap).map_err(|e| format!("read back native slot {slot}: {e}"))?;
    command.check_payload(&installed)?;
    drop(installed);
    atomic_write(
        &format!("{local}/native-pending.json"),
        &serde_json::to_vec(command).unwrap(),
    )?;
    Ok((None, Some(format!("app0:/pocket-dev-{slot}.self"))))
}

fn sample_telemetry() -> Value {
    unsafe {
        let mut memory: vitasdk_sys::SceKernelFreeMemorySizeInfo = std::mem::zeroed();
        memory.size = std::mem::size_of_val(&memory) as i32;
        let memory_result = vitasdk_sys::sceKernelGetFreeMemorySize(&mut memory);
        let percent = vitasdk_sys::scePowerGetBatteryLifePercent();
        json!({
            "sampledAtProcessMs": clock_ms(),
            "batteryPercent": (0..=100).contains(&percent).then_some(percent),
            "charging": vitasdk_sys::scePowerIsBatteryCharging() != 0,
            "externalPower": vitasdk_sys::scePowerIsPowerOnline() != 0,
            "lowBattery": vitasdk_sys::scePowerIsLowBattery() != 0,
            "batteryTempCentiC": vitasdk_sys::scePowerGetBatteryTemp(),
            "freeMemoryResult": memory_result,
            "freeMemoryBytes": if memory_result >= 0 {
                json!({
                    "user": memory.size_user,
                    "cdram": memory.size_cdram,
                    "phycont": memory.size_phycont
                })
            } else {
                Value::Null
            }
        })
    }
}

fn publish_usb_reply(reply: &mut crate::dev_delivery::PendingReply) -> Result<(), String> {
    let mut pixels_len = 0u32;
    reply.deliver("ux0:/data/pocketjs-dev", |path, bytes| {
        if path.ends_with(".rgba") {
            atomic_write(USB_CAPTURE_STAGING, bytes)?;
            pixels_len = bytes.len() as u32;
            Ok(())
        } else {
            let rc = unsafe {
                pocketUsbPublishReply(bytes.as_ptr(), bytes.len() as u32, pixels_len)
            };
            if rc == 0 {
                Ok(())
            } else {
                Err(format!("pocketUsbPublishReply: {rc}"))
            }
        }
    })
}

fn worker(
    tx: SyncSender<Request>,
    captures: Receiver<Reply>,
    shared: Arc<Mutex<Value>>,
    link: Arc<Link>,
) {
    let local = format!("ux0:/data/pocketjs-dev/{TITLE_ID}");
    let _ = fs::create_dir_all(&local);
    let diagnostic = format!("{local}/driver.json");
    let driver = unsafe { start_driver(&diagnostic) };
    link.driver.store(driver, Ordering::Relaxed);
    let syscalls_bound = driver >= 0 && unsafe { pocketUsbVersion() } > 0;
    let _ = atomic_write(
        &format!("{local}/startup.json"),
        &serde_json::to_vec(&json!({
            "titleId": TITLE_ID,
            "nativeBuild": NATIVE_BUILD,
            "driverResult": driver,
            "driverResultHex": format!("{:08x}", driver),
            "syscallsBound": syscalls_bound,
            "transport": "pocket-usb",
            "usbPid": "054c:0f01"
        }))
        .unwrap(),
    );

    let c_title = std::ffi::CString::new(TITLE_ID).unwrap();
    let plan: Value = serde_json::from_str(PLAN).unwrap_or(Value::Null);
    let mut last = read_bounded(&format!("{local}/native-pending.json"), wire::MAX_CONTROL)
        .ok()
        .and_then(|b| serde_json::from_slice::<Command>(&b).ok())
        .map(|c| (c.session, c.id));
    let mut pending_reply: Option<crate::dev_delivery::PendingReply> = None;
    let mut last_sample: Option<Instant> = None;
    let mut last_snapshot: Option<Instant> = None;

    loop {
        let started = Instant::now();
        if last_sample.is_none_or(|at| at.elapsed() >= Duration::from_secs(1)) {
            let telemetry = sample_telemetry();
            if let Ok(mut value) = link.telemetry.lock() {
                *value = telemetry.clone();
            }
            last_sample = Some(started);
            if last_snapshot.is_none_or(|at| at.elapsed() >= Duration::from_secs(5)) {
                let mut snapshot = shared
                    .lock()
                    .map(|v| v.clone())
                    .unwrap_or_else(|_| json!({}));
                snapshot["nativeBuild"] = json!(NATIVE_BUILD);
                snapshot["titleId"] = json!(TITLE_ID);
                snapshot["telemetry"] = telemetry;
                let _ = atomic_write(
                    &format!("{local}/health.json"),
                    &serde_json::to_vec(&snapshot).unwrap(),
                );
                last_snapshot = Some(started);
            }
            if let Ok(bytes) = read_bounded(&diagnostic, wire::MAX_CONTROL)
                .or_else(|_| read_bounded("ux0:/data/pocketjs-dev/usb-driver.json", wire::MAX_CONTROL))
            {
                if let Ok(value) = serde_json::from_slice::<Value>(&bytes) {
                    let stage = value["stage"].as_str().unwrap_or("unknown");
                    let hex = value["hex"].as_str().unwrap_or("unknown");
                    if let Ok(mut text) = link.diagnostic.lock() {
                        *text = format!("Driver {stage}: 0x{hex}");
                    }
                }
            }
        }

        if !syscalls_bound {
            std::thread::sleep(Duration::from_millis(200));
            continue;
        }

        // 1. Query kernel USB state + active host session
        let mut usb_state: PocketUsbState = unsafe { std::mem::zeroed() };
        let state_ok = unsafe { pocketUsbGetState(&mut usb_state) } == 0;
        let is_connected = state_ok && usb_state.connected != 0;
        link.connected.store(is_connected, Ordering::Relaxed);
        if is_connected {
            link.last_ms.store(clock_ms(), Ordering::Relaxed);
            unsafe {
                extern "C" {
                    fn sceKernelPowerTick(kind: u32) -> i32;
                }
                sceKernelPowerTick(0);
            }
        }

        let host_session = {
            let len = usb_state
                .session
                .iter()
                .position(|&b| b == 0)
                .unwrap_or(usb_state.session.len());
            String::from_utf8_lossy(&usb_state.session[..len]).into_owned()
        };

        // 2. Publish fresh status JSON into kernel memory (non-blocking 3us copy)
        if let Ok(guard) = shared.lock() {
            let mut status = guard.clone();
            if wire::hex_id(&host_session) {
                status["session"] = json!(host_session);
            }
            status["driverResult"] = json!(driver);
            status["plan"] = plan.clone();
            if let Ok(bytes) = serde_json::to_vec(&status) {
                if bytes.len() <= 8192 {
                    unsafe {
                        pocketUsbPublishStatus(
                            c_title.as_ptr().cast::<u8>(),
                            bytes.as_ptr(),
                            bytes.len() as u32,
                        );
                    }
                }
            }
        }

        // 3. Deliver any pending command reply or Square-button menu capture
        if let Some(reply) = pending_reply.as_mut() {
            if publish_usb_reply(reply).is_ok() {
                pending_reply = None;
            }
        }
        if pending_reply.is_none() {
            if let Ok(Reply {
                result: Ok(data),
                pixels: Some(pixels),
            }) = captures.try_recv()
            {
                let mut menu_data = data;
                menu_data["id"] = json!("menu-capture");
                pending_reply = Some(crate::dev_delivery::PendingReply {
                    id: "menu-capture".into(),
                    receipt: serde_json::to_vec(&menu_data).unwrap(),
                    pixels: Some(pixels),
                });
                if let Some(reply) = pending_reply.as_mut() {
                    if publish_usb_reply(reply).is_ok() {
                        pending_reply = None;
                    }
                }
            }
        }

        // 4. Poll next incoming command (wakes immediately on EV_CMD_READY, else 100ms timeout)
        let mut cmd_buf = [0u8; wire::MAX_CONTROL];
        let mut payload_len: u32 = 0;
        let cmd_n = unsafe {
            pocketUsbPollCommand(
                cmd_buf.as_mut_ptr(),
                cmd_buf.len() as u32,
                &mut payload_len,
                100,
            )
        };
        if cmd_n <= 0 {
            continue;
        }

        let Ok(command) = serde_json::from_slice::<Command>(&cmd_buf[..cmd_n as usize]) else {
            let err_json = serde_json::to_vec(&json!({
                "id": "invalid",
                "session": host_session,
                "phase": "complete",
                "ok": false,
                "error": "malformed command JSON"
            }))
            .unwrap();
            unsafe {
                pocketUsbPublishReply(err_json.as_ptr(), err_json.len() as u32, 0);
            }
            continue;
        };

        let session = Session {
            version: wire::VERSION,
            session: if wire::hex_id(&host_session) {
                host_session.clone()
            } else {
                command.session.clone()
            },
        };
        if let Err(err) = command.validate(&session) {
            let err_json = serde_json::to_vec(&json!({
                "id": command.id,
                "session": session.session,
                "phase": "complete",
                "ok": false,
                "error": err
            }))
            .unwrap();
            unsafe {
                pocketUsbPublishReply(err_json.as_ptr(), err_json.len() as u32, 0);
            }
            continue;
        }

        let key = (command.session.clone(), command.id.clone());
        if last.as_ref() == Some(&key) {
            let dup = serde_json::to_vec(&json!({
                "id": command.id,
                "session": session.session,
                "phase": "duplicate",
                "ok": true
            }))
            .unwrap();
            unsafe {
                pocketUsbPublishReply(dup.as_ptr(), dup.len() as u32, 0);
            }
            continue;
        }
        last = Some(key);

        let result = (|| {
            let (bundle, native_path) = prepare(&command, &local)?;
            if command.op == Op::Native {
                let staged = serde_json::to_vec(&json!({
                    "id": command.id,
                    "session": session.session,
                    "phase": "staged"
                }))
                .unwrap();
                unsafe {
                    pocketUsbPublishReply(staged.as_ptr(), staged.len() as u32, 0);
                }
                std::thread::sleep(Duration::from_millis(120));
            }
            let fallback_native = native_path.clone().or_else(|| {
                (command.op == Op::Reset).then(|| "app0:/eboot.bin".to_string())
            });
            let (reply_tx, rx) = mpsc::sync_channel(1);
            if tx
                .try_send(Request {
                    command: command.clone(),
                    bundle,
                    native_path,
                    reply: reply_tx,
                    expires: Instant::now() + Duration::from_secs(25),
                })
                .is_err()
            {
                if let Some(ref target) = fallback_native {
                    unsafe {
                        let _ = exec_native(target);
                    }
                }
                return Err("runtime busy".into());
            }
            let wait_limit = if fallback_native.is_some() {
                Duration::from_secs(4)
            } else {
                Duration::from_secs(30)
            };
            match rx.recv_timeout(wait_limit) {
                Ok(reply) => Ok::<_, String>((reply.result?, reply.pixels)),
                Err(_) => {
                    // Render thread is blocked or unresponsive; still execute SELF replacement directly.
                    if let Some(ref target) = fallback_native {
                        unsafe {
                            let _ = exec_native(target);
                        }
                    }
                    Err("runtime did not reach a frame boundary".into())
                }
            }
        })();

        let (response, pixels) = match result {
            Ok((data, pixels)) => (
                json!({
                    "id": command.id,
                    "session": session.session,
                    "phase": "complete",
                    "ok": true,
                    "data": data
                }),
                pixels,
            ),
            Err(error) => (
                json!({
                    "id": command.id,
                    "session": session.session,
                    "phase": "complete",
                    "ok": false,
                    "error": error
                }),
                None,
            ),
        };
        pending_reply = Some(crate::dev_delivery::PendingReply {
            id: command.id,
            receipt: serde_json::to_vec(&response).unwrap(),
            pixels,
        });
        if let Some(reply) = pending_reply.as_mut() {
            if publish_usb_reply(reply).is_ok() {
                pending_reply = None;
            }
        }
    }
}

pub unsafe fn exec_native(path: &str) -> Result<(), String> {
    extern "C" {
        fn sceAppMgrLoadExec(
            path: *const i8,
            argv: *const *const i8,
            opt: *const std::ffi::c_void,
        ) -> i32;
    }
    let path = std::ffi::CString::new(path).map_err(|_| "bad native path")?;
    let code = sceAppMgrLoadExec(path.as_ptr(), std::ptr::null(), std::ptr::null());
    Err(format!("sceAppMgrLoadExec returned 0x{:08x}", code as u32))
}
