// SPDX-License-Identifier: GPL-3.0-or-later
//! Talks to Quint's core: registers, hands commands over and sends what changed, in order.
use serde_json::{json, Value};
use std::io::{Read, Write};
use std::net::TcpStream;
use std::os::unix::fs::MetadataExt;
use std::sync::{mpsc, Arc, Mutex};
use std::time::Duration;
use tokio::sync::{mpsc::UnboundedSender, oneshot};

pub const ID: &str = "spotify";

/// The console's timed waits can return at once (seen by librespot-ps5); usleep works.
pub fn nap(ms: u32) {
    extern "C" { fn usleep(microseconds: u32) -> i32; }
    unsafe { usleep(ms * 1000) };
}

#[derive(Clone)]
struct Api { port: u16, token: String }

impl Api {
    fn call(&self, method: &str, path: &str, body: &Value) -> Option<(u16, Value)> {
        let mut s = TcpStream::connect(("127.0.0.1", self.port)).ok()?;
        s.set_read_timeout(Some(Duration::from_secs(15))).ok()?;
        s.set_write_timeout(Some(Duration::from_secs(15))).ok()?;
        let data = if body.is_null() { String::new() } else { body.to_string() };
        let text = format!("{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nAuthorization: Bearer {}\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: {}\r\n\r\n{data}", self.port, self.token, data.len());
        s.write_all(text.as_bytes()).ok()?;
        let mut all = Vec::new();
        s.read_to_end(&mut all).ok()?;
        let end = all.windows(4).position(|w| w == b"\r\n\r\n")?;
        let status = std::str::from_utf8(all.get(9..12)?).ok()?.parse().ok()?;
        let rest = &all[end + 4..];
        Some((status, if rest.is_empty() { Value::Null } else { serde_json::from_slice(rest).ok()? }))
    }
}

pub enum FromCore {
    /// Registered (again): everything has to be sent. Which addon is active?
    Registered { active: Option<String> },
    Active(bool),
    Command(String, Value),
    /// The name set in Quint; None: a Quint that has no such setting.
    Name(Option<Value>),
    /// The addon was uninstalled, turned off or updated.
    Gone,
}

struct Job { method: &'static str, path: String, body: Value, answer: Option<oneshot::Sender<Value>> }

#[derive(Clone)]
pub struct Core { jobs: mpsc::Sender<Job> }

impl Core {
    pub fn tell(&self, method: &'static str, path: impl Into<String>, body: Value) {
        let _ = self.jobs.send(Job { method, path: path.into(), body, answer: None });
    }
    /// Null when it did not work.
    pub async fn ask(&self, path: impl Into<String>) -> Value {
        let (answer, wait) = oneshot::channel();
        let _ = self.jobs.send(Job { method: "GET", path: path.into(), body: Value::Null, answer: Some(answer) });
        wait.await.unwrap_or_default()
    }

    pub fn start(dir: String, news: UnboundedSender<FromCore>) -> Self {
        let api: Arc<Mutex<Option<Api>>> = Arc::default();
        let (jobs, work) = mpsc::channel::<Job>();
        let mine = api.clone();
        std::thread::spawn(move || {
            for job in work {
                let api = mine.lock().unwrap().clone();
                let result = api.and_then(|api| api.call(job.method, &job.path, &job.body));
                if let Some((status, why)) = &result {
                    if *status >= 400 { log::warn!("{} {}: {status} {}", job.method, job.path, why["error"]["message"].as_str().unwrap_or("")); }
                }
                if let Some(answer) = job.answer { let _ = answer.send(result.filter(|r| r.0 == 200).map(|r| r.1).unwrap_or_default()); }
            }
        });
        std::thread::spawn(move || {
            let gone = Installed::new(&dir);
            while !gone.gone() {
                serve(&dir, &api, &news, &gone);
                nap(1000);
            }
            if let Some(api) = api.lock().unwrap().take() { api.call("DELETE", &format!("/v1/addons/{ID}"), &Value::Null); }
            let _ = news.send(FromCore::Gone);
        });
        Core { jobs }
    }
}

struct Installed { path: String, first: Option<(u64, i64)> }
impl Installed {
    fn look(path: &str) -> Option<(u64, i64)> { std::fs::metadata(path).ok().map(|m| (m.ino(), m.mtime())) }
    fn new(dir: &str) -> Self { let path = format!("{dir}/addons/{ID}/addon.json"); let first = Self::look(&path); Installed { path, first } }
    fn gone(&self) -> bool { self.first.is_some() && Self::look(&self.path) != self.first }
}

fn serve(dir: &str, shared: &Mutex<Option<Api>>, news: &UnboundedSender<FromCore>, gone: &Installed) -> Option<()> {
    let keys: Value = serde_json::from_slice(&std::fs::read(format!("{dir}/keys.json")).ok()?).ok()?;
    let mut api = Api { port: keys["url"].as_str()?.rsplit(':').next()?.trim_end_matches('/').parse().ok()?, token: keys["adminKey"].as_str()?.into() };
    let (status, made) = api.call("POST", "/v1/addons", &json!({"id": ID, "name": "Spotify", "version": "1",
        "capabilities": ["transport", "shuffle", "repeat", "like", "queue.read", "queue.write", "playlists.read", "audio.url"]}))?;
    if status != 201 { return None; }
    api.token = made["token"].as_str()?.into();
    let (_, state) = api.call("GET", "/v1/state", &Value::Null)?;
    let mut since = state["seq"].as_u64()?;
    *shared.lock().unwrap() = Some(api.clone());
    let name = |api: &Api| api.call("GET", "/v1/status", &Value::Null).and_then(|(_, s)| s.get("deviceName").cloned());
    let _ = news.send(FromCore::Name(name(&api)));
    news.send(FromCore::Registered { active: state["activeAddon"].as_str().map(str::to_owned) }).ok()?;
    while !gone.gone() {
        let (status, out) = api.call("GET", &format!("/v1/events/poll?since={since}&timeoutMs=1000"), &Value::Null)?;
        if status != 200 { return None; }
        since = out["lastSeq"].as_u64()?;
        for e in out["events"].as_array()? {
            match e["type"].as_str() {
                Some("activeChanged") => { let _ = news.send(FromCore::Active(e["addonId"] == ID)); }
                Some("stateChanged") if e["changed"].as_array().is_some_and(|c| c.iter().any(|p| p == "preferences")) => { let _ = news.send(FromCore::Name(name(&api))); }
                Some("command") => { let _ = news.send(FromCore::Command(e["id"].as_str()?.into(), e["command"].clone())); }
                _ => {}
            }
        }
    }
    Some(())
}
