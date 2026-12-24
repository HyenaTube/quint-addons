// SPDX-License-Identifier: GPL-3.0-or-later
//! The part of the YT Music addon that talks to YouTube: login, lists and sound. ytmusic.cpp calls the
//! functions at the end and leaves playing to the player all addons share.
mod library;
mod net;
mod wav;

use chacha20poly1305::{aead::{Aead, OsRng}, AeadCore, KeyInit, XChaCha20Poly1305};
use serde_json::{json, Value};
use std::ffi::{c_char, CStr, CString};
use std::io::Write;
use std::os::unix::fs::OpenOptionsExt;
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};

/// YouTube's own TV app, as its code login needs it. The key names the app, not a person, and is widely known.
const CLIENT: &str = "861556708454-d6dlm3lh05idd8npek18k6be8ba3oc68.apps.googleusercontent.com";
const CLIENT_KEY: &str = "SboVhoG9s0rNafixCSGGKXAT";
const MAX_LISTS: usize = 60;
const MIXES: usize = 8;

/// The console's timed waits can return at once (seen by librespot-ps5); usleep works.
pub fn nap(ms: u32) {
    extern "C" { fn usleep(microseconds: u32) -> i32; }
    unsafe { usleep(ms * 1000) };
}
pub fn log(line: &str) {
    #[cfg(test)]
    println!("{line}");
    #[cfg(not(test))]
    extern "C" { fn quint_log(line: *const c_char); }
    #[cfg(not(test))]
    if let Ok(l) = CString::new(line.replace('\0', " ")) { unsafe { quint_log(l.as_ptr()) }; }
}

#[derive(Default)]
struct State {
    port: u16,
    file: String,
    secret: Option<Vec<u8>>,
    status: String,
    code: Option<(String, String)>,
    refresh: Option<String>,
    token: Option<(String, Instant)>,
    /// Goes up with every login, logout and reload: older work then ends without a result.
    turn: u64,
    busy: bool,
    lists: Option<Vec<Value>>,
    news: u32,
}
const FIELDS: u32 = 1;
const LISTS: u32 = 2;

fn state() -> std::sync::MutexGuard<'static, State> {
    static S: OnceLock<Mutex<State>> = OnceLock::new();
    S.get_or_init(Mutex::default).lock().unwrap_or_else(|e| e.into_inner())
}
/// False when something newer has started.
fn report(turn: u64, change: impl FnOnce(&mut State)) -> bool {
    let mut s = state();
    if s.turn != turn { return false; }
    change(&mut s);
    s.news |= FIELDS;
    true
}
fn say(turn: u64, text: &str) -> bool { log(text); report(turn, |s| s.status = text.into()) }

// ---- the saved login

fn cipher(secret: &[u8]) -> Option<XChaCha20Poly1305> {
    // The console's identifier is at least 16 random bytes; repeated to fill the key.
    let key: Vec<u8> = b"quint-yt".iter().chain(secret.iter().cycle()).take(32).copied().collect();
    XChaCha20Poly1305::new_from_slice(&key).ok()
}
fn load(s: &State) -> Option<String> {
    let all = std::fs::read(&s.file).ok()?;
    let plain = cipher(s.secret.as_ref()?)?.decrypt(all.get(..24)?.into(), all.get(24..)?).ok()?;
    String::from_utf8(plain).ok()
}
fn store(s: &State) {
    let Some(login) = &s.refresh else { let _ = std::fs::remove_file(&s.file); return };
    let sealed = s.secret.as_ref().and_then(|k| cipher(k)).and_then(|c| { let n = XChaCha20Poly1305::generate_nonce(&mut OsRng); c.encrypt(&n, login.as_bytes()).ok().map(|d| [n.as_slice(), &d].concat()) });
    let Some(sealed) = sealed else { log("the login is good until the next start only"); return };
    let part = format!("{}.new", s.file);
    let _ = std::fs::remove_file(&part);
    let done = std::fs::OpenOptions::new().write(true).create_new(true).mode(0o600).open(&part).and_then(|mut f| f.write_all(&sealed)).and_then(|()| std::fs::rename(&part, &s.file));
    if done.is_err() { log("the login could not be saved"); let _ = std::fs::remove_file(&part); }
}

// ---- Google

/// Waits for the code to be entered, then loads the library.
fn log_in(turn: u64) {
    let device: String = { let n = XChaCha20Poly1305::generate_nonce(&mut OsRng); n.iter().map(|b| format!("{b:02x}")).collect() };
    let asked = net::post("https://www.youtube.com/o/oauth2/device/code", &json!({"client_id": CLIENT, "scope": "http://gdata.youtube.com https://www.googleapis.com/auth/youtube-paid-content", "device_id": device, "device_model": "ytlr::"}), &[]);
    let Ok((_, j)) = asked else { say(turn, "Google cannot be reached"); return };
    let (Some(secret), Some(code)) = (j["device_code"].as_str(), j["user_code"].as_str()) else { say(turn, "Google gave no code. Try again later"); return };
    let address = j["verification_url"].as_str().unwrap_or("https://www.google.com/device").trim_start_matches("https://www.").trim_start_matches("https://").to_owned();
    if !report(turn, |s| { s.code = Some((code.into(), address)); s.status = "Waiting for you to enter the code".into(); }) { return; }
    let mut every = j["interval"].as_u64().unwrap_or(5).clamp(1, 60);
    let until = Instant::now() + Duration::from_secs(j["expires_in"].as_u64().unwrap_or(900));
    while Instant::now() < until {
        nap(every as u32 * 1000);
        if state().turn != turn { return; }
        let Ok((_, j)) = net::post("https://www.youtube.com/o/oauth2/token", &json!({"client_id": CLIENT, "client_secret": CLIENT_KEY, "code": secret, "grant_type": "http://oauth.net/grant_type/device/1.0"}), &[]) else { continue };
        if let (Some(token), Some(refresh)) = (j["access_token"].as_str(), j["refresh_token"].as_str()) {
            let life = Duration::from_secs(j["expires_in"].as_u64().unwrap_or(3600).saturating_sub(120));
            let fine = report(turn, |s| { s.token = Some((token.into(), Instant::now() + life)); s.refresh = Some(refresh.into()); s.code = None; store(s); });
            if fine { fetch(turn); }
            return;
        }
        match j["error"].as_str() {
            Some("slow_down") => every += 5,
            Some("authorization_pending") | None => {}
            Some("access_denied") => { report(turn, |s| { s.code = None; s.status = "The login was refused".into(); }); return; }
            Some(_) => break,
        }
    }
    report(turn, |s| { s.code = None; s.status = "The code is no longer valid. Press Log in again".into(); });
}
fn token() -> Result<Option<String>, String> {
    let (refresh, now) = { let s = state(); (s.refresh.clone(), s.token.clone()) };
    let Some(refresh) = refresh else { return Ok(None) };
    if let Some((t, until)) = now { if Instant::now() < until { return Ok(Some(t)); } }
    let (status, j) = net::post("https://www.youtube.com/o/oauth2/token", &json!({"client_id": CLIENT, "client_secret": CLIENT_KEY, "refresh_token": refresh, "grant_type": "refresh_token"}), &[])?;
    if let Some(t) = j["access_token"].as_str() {
        state().token = Some((t.into(), Instant::now() + Duration::from_secs(j["expires_in"].as_u64().unwrap_or(3600).saturating_sub(120))));
        return Ok(Some(t.into()));
    }
    if j["error"] == "invalid_grant" { let mut s = state(); s.refresh = None; store(&s); return Err("Google no longer accepts this login. Log in again".into()); }
    Err(format!("Google answered {status}"))
}

fn list(id: &str, name: &str, art: &str, songs: Vec<Value>) -> Value { json!({"id": id, "name": name, "art": art, "songs": songs}) }

/// Loads the lists and shows them as they come.
fn fetch(turn: u64) {
    if !report(turn, |s| { s.busy = true; s.status = "Loading your music...".into(); }) { return; }
    let mut out: Vec<Value> = Vec::new();
    let show = |out: &[Value]| report(turn, |s| { s.lists = Some(out.to_vec()); s.news |= LISTS; });
    let done = |text: &str| { say(turn, text); report(turn, |s| s.busy = false); };
    let token = match token() { Ok(t) => t, Err(e) => { log(&e); done(&e); return } };
    let mut mine = 0;
    if let Some(t) = token.as_deref() {
        match library::songs("TVHTML5", "VLLM", Some(t)) {
            Ok(songs) if !songs.is_empty() => { out.push(list("VLLM", "Liked Music", "https://www.gstatic.com/youtube/media/ytm/images/pbg/liked-music-@576.png", songs)); mine += 1; if !show(&out) { return; } }
            Ok(_) => {}
            Err(e) => log(&format!("liked music: {e}")),
        }
        let mut rows = Vec::new();
        for screen in ["FEmusic_liked_playlists", "FEplaylist_aggregation"] {
            match library::playlists("TVHTML5", screen, Some(t)) { Ok(r) => for r in r { if !rows.iter().any(|o: &library::Row| o.id == r.id) { rows.push(r); } }, Err(e) => log(&format!("{screen}: {e}")) }
        }
        log(&format!("{} playlists", rows.len()));
        for r in rows.iter().filter(|r| r.id != "VLLM" && r.id != "VLWL").take(MAX_LISTS) {
            nap(150);
            // Public ones come with album and artists from YouTube Music's own screens.
            let songs = library::songs("WEB_REMIX", &r.id, None).ok().filter(|s| !s.is_empty()).map_or_else(|| library::songs("TVHTML5", &r.id, Some(t)), Ok);
            match songs { Ok(s) if !s.is_empty() => { out.push(list(&r.id, &r.name, &r.art, s)); mine += 1; } Ok(_) => {} Err(e) => log(&format!("a playlist: {e}")) }
            if mine % 5 == 0 && !show(&out) { return; }
        }
    }
    let mut mixes = 0;
    match library::playlists("WEB_REMIX", "FEmusic_home", None) {
        Ok(rows) => for r in rows.iter().filter(|r| r.id.starts_with("VL")).take(MIXES) {
            nap(150);
            if out.iter().any(|l| l["id"] == r.id.as_str()) { continue; }
            if let Ok(s) = library::songs("WEB_REMIX", &r.id, None) { if !s.is_empty() { out.push(list(&r.id, &r.name, &r.art, s)); mixes += 1; } }
        },
        Err(e) => log(&format!("mixes: {e}")),
    }
    if !show(&out) { return; }
    done(&match (token.is_some(), mine) {
        (true, 0) => format!("Logged in, but no playlists were found. {mixes} mixes from YouTube Music"),
        (true, n) => format!("Logged in, {n} of your playlists and {mixes} mixes"),
        (false, _) if mixes == 0 => "YouTube cannot be reached".into(),
        (false, _) => format!("Not logged in. {mixes} mixes from YouTube Music"),
    });
}

fn start(work: fn(u64)) {
    let turn = { let mut s = state(); s.turn += 1; s.busy = false; s.code = None; s.news |= FIELDS; s.turn };
    std::thread::spawn(move || work(turn));
}
fn fields() -> Value {
    let s = state();
    let mut f = vec![json!({"key": "status", "type": "info", "label": "Status", "value": s.status})];
    if let Some((code, address)) = &s.code {
        f.push(json!({"key": "code", "type": "info", "label": "Code", "value": code, "help": format!("Open {address} on your phone or computer, choose your account and enter this code. Google calls this device a TV.")}));
        f.push(json!({"key": "cancel", "type": "button", "label": "Cancel"}));
    } else if s.refresh.is_some() {
        f.push(json!({"key": "logout", "type": "button", "label": "Log out"}));
    } else {
        f.push(json!({"key": "login", "type": "button", "label": "Log in with a code", "help": "Shows your liked music and playlists. This is not an official app: a second Google account is safer."}));
    }
    f.push(json!({"key": "reload", "type": "button", "label": "Load the music again"}));
    f.into()
}
fn set(key: &str) -> &'static str {
    match key {
        "login" => { state().status = "Asking Google for a code...".into(); start(log_in); }
        "cancel" => { state().status = "Not logged in".into(); start(fetch); }
        "reload" => { if state().busy { return "Still loading, one moment"; } start(fetch); }
        "logout" => {
            { let mut s = state(); s.refresh = None; s.token = None; s.lists = Some(vec![]); s.news |= LISTS; store(&s); }
            start(fetch);
        }
        _ => return "no such setting",
    }
    ""
}

// ---- for ytmusic.cpp. Texts that are given out are freed with quint_yt_free.

fn give(v: String) -> *mut c_char { CString::new(v.replace('\0', "")).map_or(std::ptr::null_mut(), CString::into_raw) }

/// Returns the port of the sound server.
///
/// # Safety
/// `folder` is a C string; `secret` points to `length` bytes or is null.
#[no_mangle]
pub unsafe extern "C" fn quint_yt_start(folder: *const c_char, secret: *const u8, length: usize) -> u16 {
    let folder = unsafe { CStr::from_ptr(folder) }.to_string_lossy().into_owned();
    let port = wav::Server::start();
    {
        let mut s = state();
        s.port = port;
        s.file = format!("{folder}/login.bin");
        s.secret = (!secret.is_null() && length >= 16).then(|| unsafe { std::slice::from_raw_parts(secret, length) }.to_vec());
        s.refresh = load(&s);
    }
    start(fetch);
    port
}
#[no_mangle]
pub extern "C" fn quint_yt_fields() -> *mut c_char { give(fields().to_string()) }
/// # Safety
/// `key` is a C string.
#[no_mangle]
pub unsafe extern "C" fn quint_yt_set(key: *const c_char) -> *mut c_char { give(set(&unsafe { CStr::from_ptr(key) }.to_string_lossy()).into()) }
/// What changed (1: fields, 2: lists).
#[no_mangle]
pub extern "C" fn quint_yt_news() -> u32 { std::mem::take(&mut state().news) }
/// The new lists, once.
#[no_mangle]
pub extern "C" fn quint_yt_lists() -> *mut c_char { let l = state().lists.take(); give(Value::from(l.unwrap_or_default()).to_string()) }
/// # Safety
/// `text` came from one of the functions above.
#[no_mangle]
pub unsafe extern "C" fn quint_yt_free(text: *mut c_char) { if !text.is_null() { drop(unsafe { CString::from_raw(text) }); } }

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn the_login_is_kept_only_for_this_console() {
        let file = std::env::temp_dir().join(format!("quint-yt-{}", std::process::id())).to_string_lossy().into_owned();
        let mut s = State { file: file.clone(), secret: Some(vec![7; 16]), refresh: Some("1//token".into()), ..Default::default() };
        store(&s);
        assert!(!String::from_utf8_lossy(&std::fs::read(&file).unwrap()).contains("token"));
        assert_eq!(load(&s).as_deref(), Some("1//token"));
        s.secret = Some(vec![8; 16]);
        assert_eq!(load(&s), None);
        s.refresh = None;
        store(&s);
        assert!(!std::path::Path::new(&file).exists());
    }
    /// Asks the real YouTube: a jump gives the same samples as the whole song.
    #[test]
    #[ignore]
    fn sound_can_be_read_from_any_place() {
        use std::io::Read;
        let port = wav::Server::start();
        let get = |range: Option<u64>, most: usize| {
            let mut s = std::net::TcpStream::connect(("127.0.0.1", port)).unwrap();
            s.write_all(format!("GET /JGwWNGJdvx8.wav HTTP/1.1\r\n{}\r\n", range.map_or(String::new(), |r| format!("Range: bytes={r}-\r\n"))).as_bytes()).unwrap();
            let mut all = Vec::new();
            s.take(most as u64).read_to_end(&mut all).unwrap();
            let end = all.windows(4).position(|w| w == b"\r\n\r\n").expect("an answer") + 4;
            (String::from_utf8_lossy(&all[..end]).into_owned(), all[end..].to_vec())
        };
        let began = Instant::now();
        let (head, whole) = get(None, usize::MAX);
        println!("{head}{} bytes in {:?}", whole.len(), began.elapsed());
        assert!(head.starts_with("HTTP/1.1 200") && head.contains(&format!("Content-Length: {}", whole.len())));
        assert_eq!(&whole[..4], b"RIFF");
        assert!(whole[4_000_000..4_100_000].iter().any(|b| *b != 0));
        for at in [20, 46, 5_000_001, 20_000_000, whole.len() as u64 - 300_000] {
            let began = Instant::now();
            let (head, part) = get(Some(at), 200_000);
            assert!(head.starts_with("HTTP/1.1 206"), "{head}");
            // The decoder rounds differently after a jump: compare the sound, not the bits.
            let skip = (4 - (at.max(44) - 44) as usize % 4) % 4 + 44usize.saturating_sub(at as usize);
            let far = part[skip..].chunks_exact(2).zip(whole[at as usize + skip..].chunks_exact(2)).map(|(a, b)| (i32::from(i16::from_le_bytes([a[0], a[1]])) - i32::from(i16::from_le_bytes([b[0], b[1]]))).abs()).max();
            println!("from {at}: largest difference {far:?}, {:?}", began.elapsed());
            assert!(far.unwrap() <= 2, "from {at}: {far:?}");
        }
    }
}
