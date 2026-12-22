use hmac::{Hmac, Mac};
use serde_json::json;
use sha2::{Digest, Sha256};
use std::{
    collections::HashMap,
    path::Path,
    sync::OnceLock,
    time::{Duration, SystemTime, UNIX_EPOCH},
};
use uuid::Uuid;
#[path = "telemetry_support.rs"]
mod support;
#[path = "telemetry_network.rs"]
mod network;

pub fn start(data: &Path, runtime: &Path) { support::start(data, runtime); }
pub fn status(data: &Path, message: &str, failed: bool, recovered: bool) { support::status(data, message, failed, recovered); }
pub fn result<T>(data: &Path, feature: &str, value: &Result<T,String>) { support::feature_result(data,feature,value.as_ref().err().cloned()); }

// Mic Noize has its own Worker and its own D1 database; the Moment Player Worker keeps
// accepting `app_id = mic_noize` only as a fallback while the new one is being deployed.
const ENDPOINT: &str = "https://micnoize-telemetry.arkanoidvfx.workers.dev/v1/ingest";
const FEEDBACK: &str = "https://micnoize-telemetry.arkanoidvfx.workers.dev/v1/feedback";
const VERSION: &str = env!("CARGO_PKG_VERSION");
static SESSION: OnceLock<(Uuid, u64)> = OnceLock::new();

fn secret() -> &'static str {
    option_env!("MNR_TELEMETRY_SECRET").unwrap_or("")
}

fn enabled() -> bool {
    !secret().is_empty() && std::env::var_os("MNR_DISABLE_TELEMETRY").is_none()
}

pub fn record(data: &Path, name: &str, details: serde_json::Value) {
    if !enabled() || cfg!(test) {
        return;
    }
    if name == "session-start" || name == "session-end" { return; }
    let data = data.to_path_buf();
    let name = name.to_owned();
    std::thread::spawn(move || {
        let marker=data.join("telemetry-update-failure.json");
        if name=="check-none" && std::fs::remove_file(&marker).is_err(){return;}
        let mut details=details;
        if name=="update-check-error" {
            let mut previous:serde_json::Value=std::fs::read(&marker).ok().and_then(|v|serde_json::from_slice(&v).ok()).unwrap_or(json!({}));
            let current=SystemTime::now().duration_since(UNIX_EPOCH).map_or(0,|d|d.as_secs());
            let fingerprint=hex::encode(Sha256::digest(details.to_string().as_bytes()));
            let repeated=previous["fingerprint"].as_str()==Some(&fingerprint);
            let count=previous["count"].as_u64().unwrap_or(0)+1;
            if repeated && current.saturating_sub(previous["sent_at"].as_u64().unwrap_or(0))<3600 {
                previous["count"]=json!(count);let _=std::fs::write(marker,previous.to_string());return;
            }
            details["occurrences"]=json!(if repeated {count} else {1});
            let _=std::fs::write(marker,json!({"fingerprint":fingerprint,"sent_at":current,"count":0}).to_string());
        }
        let _ = send(&data, vec![event(&name, &name, details)], Duration::from_secs(4));
    });
}

/// Sent on the UI thread while quitting, so it is capped short: a stalled connection used to
/// freeze the window for good (ureq has no timeout by default) and only killing the process helped.
pub fn record_blocking(data: &Path, name: &str, details: serde_json::Value) {
    if name == "session-end" { return; }
    if enabled() {
        let _ = send(data, vec![event("app-lifecycle", name, details)], Duration::from_millis(1500));
    }
}

/// Field limit of the worker's error schema, in UTF-16 units.
const PART: usize = 2000;
/// The ingest rejects bodies over 256 KB; the oldest log parts give way first.
const BODY_LIMIT: usize = 240 * 1024;

/// Long log tails, the engine's 15-minute timeline and a system snapshot plus the user's own
/// note, sent as `error` events so they land in the same operator dashboard as crashes. Each
/// text is split into numbered parts, so nothing is cut to its last 2000 characters. Runs off
/// the UI thread; the system snapshot takes about a second, the audio path is not touched.
pub fn report(data: &Path, runtime: &Path, note: &str, perf: &str) -> Result<String, String> {
    if !enabled() {
        return Err("Отправка отчётов доступна только в установленной версии".into());
    }
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    let mut events = report_events(data, runtime, exe.parent().ok_or("Нет папки приложения")?, note);
    push_text(&mut events, "engine-perf", perf);
    push_text(&mut events, "system", &format!(
        "{}\nWindows: {}\ntar: {}\nnvidia-smi: {}\nnvidia-smi throttle: {}\npower: {}",
        crate::engine::system_report(),
        crate::logs::command("cmd.exe", &["/d", "/c", "ver"]),
        crate::logs::command(crate::components::tar(), &["--version"]),
        crate::logs::command("nvidia-smi", &["--query-gpu=name,driver_version,memory.total,memory.used,utilization.gpu,utilization.memory,temperature.gpu,power.draw,power.limit,pstate,clocks.sm,clocks.max.sm,pcie.link.gen.current,pcie.link.width.current", "--format=csv"]),
        crate::logs::command("nvidia-smi", &["--query-gpu=clocks_throttle_reasons.active", "--format=csv,noheader"]),
        crate::logs::command("powercfg", &["/getactivescheme"]),
    ));
    let dropped = fit(&mut events);
    let count = events.len();
    send(data, events, Duration::from_secs(20))?;
    Ok(if dropped == 0 { format!("Отчёт отправлен ({count})") } else { format!("Отчёт отправлен ({count}, без {dropped} старейших частей логов)") })
}

/// The user's own message, exactly as written, with an optional screenshot. Nothing is queued: the
/// form keeps the draft until the server has it.
pub fn feedback(data: &Path, id: Uuid, message: &str, shot: Option<&crate::feedback::Shot>) -> Result<(), String> {
    if !enabled() {
        return Err("Отправка сообщений доступна только в установленной версии".into());
    }
    install_id(data);
    let body = crate::feedback::body(id, message, own_label().as_deref(), shot);
    post_signed(data, FEEDBACK, VERSION, &body, Duration::from_secs(30)).map(|_| ()).map_err(|error| feedback_error(&error))
}
fn feedback_error(error: &str) -> String {
    if error.contains("HTTP 429") {
        "Слишком много сообщений подряд. Попробуйте позже, текст останется здесь.".into()
    } else if error.contains("HTTP ") {
        format!("Сервер не принял сообщение ({}). Попробуйте позже, текст останется здесь.", error.split(';').next().unwrap_or(error))
    } else {
        "Нет связи с сервером. Проверьте интернет и нажмите «Отправить» ещё раз, текст останется здесь.".into()
    }
}

/// Parts of at most `PART` UTF-16 units, broken at line ends where a line fits.
fn split_parts(text: &str) -> Vec<String> {
    let mut parts = vec![String::new()];
    let mut units = 0;
    for line in text.split_inclusive('\n') {
        if units > 0 && units + line.encode_utf16().count() > PART {
            parts.push(String::new());
            units = 0;
        }
        for ch in line.chars() {
            if units + ch.len_utf16() > PART {
                parts.push(String::new());
                units = 0;
            }
            parts.last_mut().unwrap().push(ch);
            units += ch.len_utf16();
        }
    }
    parts.retain(|part| !part.trim().is_empty());
    parts
}

/// One event per part, named `name k/n` when the text needs more than one.
fn push_text(events: &mut Vec<serde_json::Value>, name: &str, text: &str) {
    let parts = split_parts(text);
    let count = parts.len();
    for (index, part) in parts.iter().enumerate() {
        if count == 1 {
            events.push(error_event(name, part));
        } else {
            let label = format!("{name} {}/{count}", index + 1);
            events.push(error_with(&label, part, &label));
        }
    }
}

/// Drops the oldest part of whichever text has the most parts until the body fits the ingest.
fn fit(events: &mut Vec<serde_json::Value>) -> usize {
    let size = |event: &serde_json::Value| serde_json::to_vec(event).map_or(0, |b| b.len() + 1);
    let mut total: usize = 1024 + events.iter().map(size).sum::<usize>();
    let text = |event: &serde_json::Value| event["name"].as_str()
        .and_then(|name| name.rsplit_once(' '))
        .filter(|(_, part)| part.contains('/'))
        .map(|(text, _)| text.to_owned());
    let mut dropped = 0;
    while total > BODY_LIMIT {
        let mut parts: HashMap<String, usize> = HashMap::new();
        for event in events.iter() {
            if let Some(name) = text(event) { *parts.entry(name).or_default() += 1; }
        }
        let Some(largest) = parts.into_iter().max_by_key(|(_, count)| *count).map(|(name, _)| name) else { break };
        let Some(index) = events.iter().position(|event| text(event).as_deref() == Some(largest.as_str())) else { break };
        total -= size(&events.remove(index));
        dropped += 1;
    }
    dropped
}

pub fn startup_failure(data: &Path, runtime: &Path, error: &str) -> Result<(), String> {
    if !enabled() { return Err("Автоматический отчёт недоступен в этой сборке".into()); }
    let exe = std::env::current_exe().map_err(|e| format!("Путь приложения: {e}"))?;
    let app = exe.parent().ok_or("Нет папки приложения")?;
    let mut events = startup_events(data, runtime, app, error);
    fit(&mut events);
    send(data, events, Duration::from_secs(3))
}

fn startup_events(_data: &Path, _runtime: &Path, _app: &Path, error: &str) -> Vec<serde_json::Value> {
    vec![error_event("startup-failure", error)]
}

fn report_events(data: &Path, runtime: &Path, app: &Path, note: &str) -> Vec<serde_json::Value> {
    let mut events = vec![error_event("user-report", note)];
    let results = |name: &str| runtime.join("results").join(name);
    // Newest bytes of each file; `fit` trims the oldest parts if they all exceed the ingest.
    let mut files = vec![
        ("app.log", results("app.log"), 48 << 10),
        ("sessions.log", results("sessions.log"), 32 << 10),
        ("perf-last.log", results("perf-last.log"), 40 << 10),
        ("nvafx.log", results("nvafx.log"), 12 << 10),
        ("tag-host.log", results("tag-host.log"), 16 << 10),
        ("tag-host.previous.log", results("tag-host.previous.log"), 8 << 10),
        ("tag-endpoint.log", results("tag-endpoint.log"), 8 << 10),
        ("tag-headphones.log", results("tag-headphones.log"), 4 << 10),
        ("settings.ini", data.join("settings.ini"), 16 << 10),
        ("update-journal.json", runtime.join(".update/journal.json"), 8 << 10),
        ("component-unpack.log", runtime.join(".download-rvc/rvc-runtime.tar.log"), 8 << 10),
        ("rust-ui-error.log", data.join("Logs/rust-ui-error.log"), 8 << 10),
        ("rust-ui-panic.log", data.join("Logs/rust-ui-panic.log"), 16 << 10),
        ("startup-report.log", data.join("Logs/startup-report.log"), 8 << 10),
    ];
    // Before Components/vendor exists, the scheduled host's projectRoot() falls back to
    // the installation parent. Keep these early failures even after core has been installed.
    if let Some(parent) = app.parent().filter(|p| *p != runtime) {
        files.push(("startup/tag-host.log", parent.join("results/tag-host.log"), 8 << 10));
        files.push(("startup/tag-host.previous.log", parent.join("results/tag-host.previous.log"), 8 << 10));
        files.push(("startup/tag-endpoint.log", parent.join("results/tag-endpoint.log"), 8 << 10));
    }
    let mut inventory = Vec::new();
    for (name, path, limit) in files {
        let length = path.metadata().map_or(0, |m| m.len());
        let status = match crate::logs::read_tail(&path, limit) {
            Ok(text) if text.trim().is_empty() => "empty".to_owned(),
            Ok(text) => {
                // A tail that starts mid-line would open the part with a fragment.
                let text = if length > limit as u64 { text.split_once('\n').map_or(text.as_str(), |(_, rest)| rest) } else { &text };
                push_text(&mut events, name, text);
                let modified = path.metadata().and_then(|m| m.modified()).ok()
                    .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                    .map(|d| format!("{}Z", chrono_free_utc(d.as_secs())))
                    .unwrap_or_else(|| "unknown".into());
                format!("included; bytes={length}; sent={}; modified={modified}", text.len())
            }
            Err(e) => format!("unavailable: {:?}; os={:?}", e.kind(), e.raw_os_error()),
        };
        inventory.push(format!("{name}: {status}"));
    }
    // Every launch writes its version; the whole app.log says which versions ran and when.
    if let Ok(text) = std::fs::read_to_string(results("app.log")) {
        let launches: Vec<&str> = text.lines().filter(|line| line.contains("Запуск Mic Noize")).collect();
        let recent = &launches[launches.len().saturating_sub(30)..];
        if !recent.is_empty() { push_text(&mut events, "version-history", &recent.join("\n")); }
    }
    events.push(error_event("report-files", &inventory.join("\n")));
    events
}

/// The worker's JS schema limits UTF-16 units, not Unicode scalar values or UTF-8 bytes.
fn error_event(name: &str, text: &str) -> serde_json::Value {
    error_with(name, text, text.lines().next_back().unwrap_or(""))
}

fn error_with(name: &str, text: &str, message: &str) -> serde_json::Value {
    let tail: String = text.chars().rev().scan(0, |len, ch| {
        *len += ch.len_utf16();
        (*len <= PART).then_some(ch)
    }).collect::<Vec<_>>().into_iter().rev().collect();
    event(
        "error",
        name,
        json!({
            "exception_type": name,
            "message": message.chars().scan(0, |len, ch| {
                *len += ch.len_utf16();
                (*len <= 1000).then_some(ch)
            }).collect::<String>(),
            "stack_top": tail,
            "source": "micnoize",
        }),
    )
}

fn event(tag: &str, name: &str, details: serde_json::Value) -> serde_json::Value {
    json!({"tag": tag, "name": name, "data": details})
}

fn support_label(user: &str, computer: &str) -> Option<String> {
    let user = user.trim();
    let computer = computer.trim();
    if user.is_empty() || computer.is_empty() {
        return None;
    }
    let label: String = format!("{user}@{computer}")
        .chars()
        .filter(|ch| !ch.is_control())
        .scan(0, |len, ch| {
            *len += ch.len_utf16();
            (*len <= 96).then_some(ch)
        })
        .collect();
    Some(label)
}

fn send(data: &Path, events: Vec<serde_json::Value>, timeout: Duration) -> Result<(), String> {
    send_with_control(data, events, timeout, false, None).map(|_| ())
}

/// Makes this installation's id on first use; `post_signed` reads it back.
fn install_id(data: &Path) {
    let path = data.join("install-id.txt");
    if std::fs::read_to_string(&path).ok().and_then(|s| Uuid::parse_str(s.trim()).ok()).is_none() {
        let _ = std::fs::write(&path, Uuid::new_v4().to_string());
    }
}
fn own_label() -> Option<String> {
    support_label(&std::env::var("USERNAME").unwrap_or_default(), &std::env::var("COMPUTERNAME").unwrap_or_default())
}

fn send_with_control(data: &Path, events: Vec<serde_json::Value>, timeout: Duration, control_only: bool, diagnostic_id: Option<&str>) -> Result<serde_json::Value, String> {
    install_id(data);
    let sampled = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| e.to_string())?;
    let timestamp=sampled.as_secs();
    let (session, started_at) = SESSION.get_or_init(|| (Uuid::new_v4(), timestamp));
    let millis=sampled.subsec_millis();
    let iso = format!("{}.{millis:03}Z", chrono_free_utc(timestamp));
    let started_iso = format!("{}Z", chrono_free_utc(*started_at));
    let events: Vec<serde_json::Value> = events
        .into_iter()
        .map(|mut e| {
            e["ts"] = json!(iso);
            if let Some(fields)=e["data"].as_object_mut(){for value in fields.values_mut(){if let Some(text)=value.as_str(){*value=json!(scrub_text(text));}}}
            e
        })
        .collect();
    let body = serde_json::to_vec(&json!({
        "batch_id": Uuid::new_v4().to_string(),
        "capabilities": 1,
        "network_hint": if control_only { serde_json::Value::Null } else { network::hint() },
        "control_only": control_only,
        "diagnostic_id": diagnostic_id,
        "app_id": "mic_noize",
        "session_id": session.to_string(),
        "session_started_at": started_iso,
        "app_version": VERSION,
        "support_identity": own_label().map(|label| json!({"enabled": true, "source": "windows", "label": label})),
        "events": events
    }))
    .map_err(|e| e.to_string())?;
    if control_only { post_body(data, &body, timeout) } else { support::deliver(data, &body, timeout) }
}

fn scrub_text(text:&str)->String {
    text.lines().map(|line|{
        let lower=line.to_ascii_lowercase();
        if ["password=","password:","token=","token:","secret=","authorization:","api_key=","api-key="].iter().any(|key|lower.contains(key)) {return "<redacted>".to_owned();}
        let drive=line.as_bytes().windows(3).position(|v|v[0].is_ascii_alphabetic()&&v[1]==b':'&&(v[2]==b'\\'||v[2]==b'/'));
        let start=[drive,line.find("\\\\"),lower.find("https://"),lower.find("http://")].into_iter().flatten().min();
        start.map_or_else(||line.to_owned(),|offset|format!("{}<path or url>",&line[..offset]))
    }).collect::<Vec<_>>().join("\n")
}

fn post_body(data: &Path, body: &[u8], timeout: Duration) -> Result<serde_json::Value, String> {
    let parsed: serde_json::Value = serde_json::from_slice(body).map_err(|e| e.to_string())?;
    post_signed(data, ENDPOINT, parsed["app_version"].as_str().unwrap_or(VERSION), body, timeout)
}
fn post_signed(data: &Path, url: &str, version: &str, body: &[u8], timeout: Duration) -> Result<serde_json::Value, String> {
    let install_id = std::fs::read_to_string(data.join("install-id.txt")).map_err(|e| e.to_string())?;
    let install_id = Uuid::parse_str(install_id.trim()).map_err(|e| e.to_string())?;
    let timestamp = SystemTime::now().duration_since(UNIX_EPOCH).map_err(|e| e.to_string())?.as_secs();
    let body_hash = hex::encode(Sha256::digest(body));
    let signed = format!("{install_id}|{timestamp}|2|{body_hash}");
    let mut mac = Hmac::<Sha256>::new_from_slice(secret().as_bytes()).map_err(|e| e.to_string())?;
    mac.update(signed.as_bytes());
    let hmac = hex::encode(mac.finalize().into_bytes());
    let agent: ureq::Agent = ureq::Agent::config_builder().timeout_global(Some(timeout)).http_status_as_error(false).build().into();
    let mut response = agent
        .post(url)
        .header("Content-Type", "application/json")
        .header("X-App-Id", "mic_noize")
        .header("X-Install-Id", &install_id.to_string())
        .header("X-App-Version", version)
        .header("X-Schema-Version", "2")
        .header("X-Timestamp", &timestamp.to_string())
        .header("X-Hmac", &hmac)
        .send(body)
        .map_err(|e| e.to_string())?;
    if !response.status().is_success() {
        let delay=response.headers().get("Retry-After").and_then(|v|v.to_str().ok()).and_then(|v|v.parse::<u64>().ok()).unwrap_or(0);
        return Err(format!("HTTP {}; retry_after={delay}",response.status()));
    }
    let text=response.body_mut().read_to_string().map_err(|e|e.to_string())?;
    serde_json::from_str(&text).map_err(|e|e.to_string())
}

// UTC formatting without another time dependency; telemetry accepts ISO-8601.
pub(crate) fn chrono_free_utc(seconds: u64) -> String {
    const SECONDS_PER_DAY: u64 = 86_400;
    let days = seconds / SECONDS_PER_DAY;
    let rem = seconds % SECONDS_PER_DAY;
    let (year, month, day) = civil_from_days(days as i64);
    format!(
        "{year:04}-{month:02}-{day:02}T{:02}:{:02}:{:02}",
        rem / 3600,
        rem / 60 % 60,
        rem % 60
    )
}

fn civil_from_days(days: i64) -> (i64, i64, i64) {
    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1_460 + doe / 36_524 - doe / 146_096) / 365;
    let mut year = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let day = doy - (153 * mp + 2) / 5 + 1;
    let month = mp + if mp < 10 { 3 } else { -9 };
    year += i64::from(month <= 2);
    (year, month, day)
}

#[cfg(test)]
mod tests {
    #[test]
    fn telemetry_scrubs_paths_and_credentials_but_keeps_failure_reason() {
        assert_eq!(scrub_text("decode failed C:\\Users\\Private\\clip.mp4"),"decode failed <path or url>");
        assert_eq!(scrub_text("HTTP 403 https://example.test/private?token=secret"),"<redacted>");
        assert_eq!(scrub_text("GPU NVIDIA RTX"),"GPU NVIDIA RTX");
    }
    use super::*;
    #[test]
    fn reports_include_early_host_unpack_errors_and_missing_files() {
        let root = Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../.tmp/report-test").join(std::process::id().to_string());
        let runtime = root.join("Components");
        let app = root.join("install/current");
        std::fs::create_dir_all(runtime.join("results")).unwrap();
        std::fs::create_dir_all(runtime.join(".download-rvc")).unwrap();
        std::fs::create_dir_all(root.join("install/results")).unwrap();
        std::fs::create_dir_all(root.join("Logs")).unwrap();
        let app_log = runtime.join("results/app.log");
        std::fs::write(&app_log, format!("{}\nlast failure 😀", "old log\n".repeat(10_000))).unwrap();
        std::fs::write(runtime.join("results/nvafx.log"), b"").unwrap();
        std::fs::write(root.join("install/results/tag-host.log"), "TAG API missing before core install").unwrap();
        std::fs::write(runtime.join(".download-rvc/rvc-runtime.tar.log"), b"bad byte \xff\nAccess denied").unwrap();
        std::fs::write(root.join("Logs/rust-ui-error.log"), "TAG host initializing or waiting for driver").unwrap();
        let tail = crate::logs::read_tail(&app_log, 8192).unwrap();
        assert!(tail.len() <= 8192 && tail.ends_with("last failure 😀"));
        let events = report_events(&root, &runtime, &app, "state=0 driver=false core=false");
        let get = |name| events.iter().find(|e| e["name"] == name).unwrap()["data"]["stack_top"].as_str().unwrap();
        // 48 KB of app.log arrives whole, in numbered parts, oldest first.
        let app_parts: Vec<&str> = events.iter().filter(|e| e["name"].as_str().unwrap().starts_with("app.log "))
            .map(|e| e["data"]["stack_top"].as_str().unwrap()).collect();
        assert!(app_parts.len() > 20 && app_parts.last().unwrap().ends_with("last failure 😀"));
        assert!(app_parts.iter().all(|part| part.encode_utf16().count() <= PART && part.starts_with("old log")));
        assert!(app_parts.concat().len() > 40_000);
        assert!(get("startup/tag-host.log").contains("TAG API missing"));
        assert!(get("component-unpack.log").contains("Access denied"));
        assert!(get("rust-ui-error.log").contains("waiting for driver"));
        assert!(get("report-files").contains("tag-host.log: unavailable:"));
        assert!(get("report-files").contains("nvafx.log: empty"));
        assert!(get("report-files").contains("startup/tag-host.log: included; bytes=35; sent=35; modified="));
        assert!(get("report-files").contains("app.log: included; bytes=80018; sent="));
        assert_eq!(get("user-report"), "state=0 driver=false core=false");
        std::fs::create_dir_all(runtime.join(".update")).unwrap();
        std::fs::write(runtime.join(".update/journal.json"), r#"{"phase":"Complete","before":{"version":"0.4.17"},"after":{"version":"0.4.20"},"install":"fixture"}"#).unwrap();
        let startup = startup_events(&root, &runtime, &app, "Восстановление установки: missing file");
        assert_eq!(startup[0]["name"], "startup-failure");
        assert!(startup[0]["data"]["stack_top"].as_str().unwrap().contains("missing file"));
        assert_eq!(startup.len(),1,"automatic failure reports must not attach the log inventory");
        std::fs::write(runtime.join(".update/journal.json"), b"{torn").unwrap();
        assert!(startup_events(&root, &runtime, &app, "corrupt journal").len() <= 50);
        std::fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn report_parts_keep_lines_and_fit_the_ingest() {
        let parts = split_parts(&format!("{}\n{}", "a".repeat(1990), "😀".repeat(1500)));
        assert_eq!(parts[0], format!("{}\n", "a".repeat(1990)));
        assert!(parts.iter().all(|part| part.encode_utf16().count() <= PART) && parts.len() == 3);
        let mut events = vec![error_event("user-report", "note")];
        push_text(&mut events, "app.log", &"line of log\n".repeat(30_000));
        push_text(&mut events, "engine-perf", &"12:00:00 run=1.0\n".repeat(2_000));
        let parts = |events: &[serde_json::Value], text: &str| events.iter()
            .filter(|e| e["name"].as_str().unwrap().starts_with(text)).count();
        let (app, perf) = (parts(&events, "app.log "), parts(&events, "engine-perf "));
        let dropped = fit(&mut events);
        assert!(dropped > 0 && serde_json::to_vec(&events).unwrap().len() + 1024 <= BODY_LIMIT);
        assert_eq!(events[0]["name"], "user-report");
        assert_eq!(parts(&events, "app.log ") + parts(&events, "engine-perf ") + dropped, app + perf);
        let last = events.iter().rev().find(|e| e["name"].as_str().unwrap().starts_with("app.log ")).unwrap();
        assert_eq!(last["name"].as_str().unwrap(), format!("app.log {app}/{app}"));
    }

    #[test]
    fn report_fields_fit_worker_utf16_limits() {
        let event = error_event("app.log", &format!("{}END", "😀".repeat(3000)));
        let tail = event["data"]["stack_top"].as_str().unwrap();
        let message = event["data"]["message"].as_str().unwrap();
        assert!(tail.ends_with("END") && tail.encode_utf16().count() <= 2000);
        assert_eq!(message.encode_utf16().count(), 1000);
    }

    #[test]
    fn unix_epoch_formats_as_utc() {
        assert_eq!(chrono_free_utc(0), "1970-01-01T00:00:00");
        assert_eq!(chrono_free_utc(1_767_225_600), "2026-01-01T00:00:00");
    }

    #[test]
    fn support_label_matches_worker_limit() {
        assert_eq!(
            support_label(" Alice ", " PC ").as_deref(),
            Some("Alice@PC")
        );
        assert_eq!(support_label("Ali\nce", "PC").as_deref(), Some("Alice@PC"));
        assert_eq!(support_label("", "PC"), None);
        assert_eq!(support_label(&"a".repeat(100), "PC").unwrap().len(), 96);
        assert_eq!(
            support_label(&"😀".repeat(50), "PC")
                .unwrap()
                .encode_utf16()
                .count(),
            96
        );
    }
}
