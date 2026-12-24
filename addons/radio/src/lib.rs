// SPDX-License-Identifier: GPL-3.0-or-later
//! The part of the Radio addon that talks to the internet: the station directory (radio-browser.info, open
//! and free, no account) and the stations. radio.cpp calls the functions at the end.
mod stream;
mod wav;

use serde_json::{json, Value};
use std::collections::HashMap;
use std::ffi::{c_char, CStr, CString};
use std::io::Write;
use std::sync::{Mutex, OnceLock};
use std::time::Duration;

const SERVERS: [&str; 4] = ["all", "de1", "de2", "fi1"];
const GENRES: [(&str, &str); 12] = [("pop", "Pop"), ("dance", "Dance"), ("hip-hop", "Hip-hop"), ("rock", "Rock"), ("lofi", "Lo-fi"), ("chillout", "Chill"), ("jazz", "Jazz"), ("classical", "Classical"), ("80s", "80s"), ("90s", "90s"), ("metal", "Metal"), ("news", "News")];
const EVERYWHERE: &str = "No country";
/// A list of choices has room for 50.
const COUNTRIES: [(&str, &str); 49] = [("AR", "Argentina"), ("AU", "Australia"), ("AT", "Austria"), ("BE", "Belgium"), ("BR", "Brazil"), ("BG", "Bulgaria"), ("CA", "Canada"), ("CL", "Chile"), ("CN", "China"), ("CO", "Colombia"), ("HR", "Croatia"), ("CZ", "Czechia"), ("DK", "Denmark"), ("EC", "Ecuador"), ("EG", "Egypt"), ("FI", "Finland"), ("FR", "France"), ("DE", "Germany"), ("GR", "Greece"), ("HU", "Hungary"), ("IN", "India"), ("ID", "Indonesia"), ("IE", "Ireland"), ("IL", "Israel"), ("IT", "Italy"), ("JP", "Japan"), ("MX", "Mexico"), ("MA", "Morocco"), ("NL", "Netherlands"), ("NZ", "New Zealand"), ("NO", "Norway"), ("PE", "Peru"), ("PH", "Philippines"), ("PL", "Poland"), ("PT", "Portugal"), ("RO", "Romania"), ("RU", "Russia"), ("RS", "Serbia"), ("ZA", "South Africa"), ("KR", "South Korea"), ("ES", "Spain"), ("SR", "Suriname"), ("SE", "Sweden"), ("CH", "Switzerland"), ("TR", "Türkiye"), ("UA", "Ukraine"), ("AE", "United Arab Emirates"), ("GB", "United Kingdom"), ("US", "United States")];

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
    file: String,
    /// Every station seen: {id, name, url, art, about}.
    known: HashMap<String, Value>,
    country: String,
    favourites: Vec<Value>,
    lists: Vec<Value>,
    found: Vec<Value>,
    looked_for: String,
    status: String,
    playing: String,
    titles: HashMap<String, String>,
    turn: u64,
    news: u32,
}
const FIELDS: u32 = 1;
const LISTS: u32 = 2;
const TITLE: u32 = 4;

fn state() -> std::sync::MutexGuard<'static, State> {
    static S: OnceLock<Mutex<State>> = OnceLock::new();
    S.get_or_init(Mutex::default).lock().unwrap_or_else(|e| e.into_inner())
}

fn load(s: &mut State) {
    let j: Value = std::fs::read(&s.file).ok().and_then(|d| serde_json::from_slice(&d).ok()).unwrap_or_default();
    s.country = j["country"].as_str().filter(|c| COUNTRIES.iter().any(|(k, _)| k == c)).unwrap_or("").into();
    s.favourites = j["favourites"].as_array().into_iter().flatten().filter(|f| f["id"].is_string() && f["name"].is_string() && f["url"].is_string()).cloned().collect();
    let all = s.favourites.clone();
    remember(s, &all);
}
fn store(s: &State) {
    let part = format!("{}.new", s.file);
    let done = std::fs::File::create(&part).and_then(|mut f| f.write_all(json!({"country": s.country, "favourites": s.favourites}).to_string().as_bytes())).and_then(|()| std::fs::rename(&part, &s.file));
    if let Err(e) = done { log(&format!("the settings could not be saved: {e}")); }
}
fn remember(s: &mut State, all: &[Value]) { for f in all { if let Some(id) = f["id"].as_str() { s.known.insert(id.into(), f.clone()); } } }

// ---- the directory

fn ask(path: &str) -> Result<Value, String> {
    static A: OnceLock<ureq::Agent> = OnceLock::new();
    let agent = A.get_or_init(|| {
        #[allow(deprecated)]
        let _ = rustls::crypto::ring::default_provider().install_default();
        ureq::Agent::config_builder().timeout_global(Some(Duration::from_secs(12))).https_only(true).user_agent("radio-addon/1.0").build().into()
    });
    let mut why = String::new();
    for server in SERVERS {
        match agent.get(format!("https://{server}.api.radio-browser.info/json/{path}")).call() {
            Ok(mut a) => match a.body_mut().with_config().limit(8 << 20).read_to_vec().map_err(|e| e.to_string()).and_then(|b| serde_json::from_slice(&b).map_err(|e| e.to_string())) { Ok(j) => return Ok(j), Err(e) => why = e },
            Err(e) => why = e.to_string(),
        }
    }
    Err(why)
}
fn encoded(s: &str) -> String { s.bytes().map(|b| if b.is_ascii_alphanumeric() { char::from(b).to_string() } else { format!("%{b:02X}") }).collect() }

/// Stations this addon can play, the most listened to first.
fn stations(filter: &str, most: usize) -> Result<Vec<Value>, String> {
    let j = ask(&format!("stations/search?{filter}&hidebroken=true&order=clickcount&reverse=true&limit={}", most * 2))?;
    Ok(chosen(&j, most))
}
fn chosen(j: &Value, most: usize) -> Vec<Value> {
    let mut out: Vec<Value> = Vec::new();
    for s in j.as_array().into_iter().flatten() {
        let t = |k: &str| s[k].as_str().unwrap_or("").trim();
        let (id, name, url) = (t("stationuuid"), t("name"), if t("url_resolved").is_empty() { t("url") } else { t("url_resolved") });
        // HLS comes in pieces with its own rules; those stations nearly always have a plain stream too.
        if s["hls"] == 1 || !["MP3", "AAC", "AAC+"].contains(&t("codec")) || !url.starts_with("http") || name.is_empty() || id.len() > 64 || !id.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-') || id.is_empty() { continue; }
        if out.iter().any(|o| o["id"] == id || o["name"].as_str().is_some_and(|n| n.eq_ignore_ascii_case(name)) || o["url"] == url) { continue; }
        let art = t("favicon");
        let low = art.to_ascii_lowercase();
        let art = if low.starts_with("http") && low.len() < 1000 && [".png", ".jpg", ".jpeg"].iter().any(|e| low.split('?').next().unwrap_or("").ends_with(e)) { art } else { "" };
        out.push(json!({"id": id, "name": name.chars().take(200).collect::<String>(), "url": url, "art": art, "about": COUNTRIES.iter().find(|(k, _)| *k == t("countrycode")).map_or("Live radio", |(_, n)| n)}));
        if out.len() == most { break; }
    }
    out
}

fn list(id: &str, name: &str, songs: Vec<Value>) -> Value { json!({"id": id, "name": name, "songs": songs}) }

fn fetch(turn: u64) {
    let (country, mut out) = { let mut s = state(); s.status = "Loading stations...".into(); s.news |= FIELDS; (s.country.clone(), Vec::new()) };
    let mut wanted: Vec<(String, String, String, usize)> = Vec::new();
    if let Some((k, n)) = COUNTRIES.iter().find(|(k, _)| *k == country) { wanted.push(("country".into(), (*n).into(), format!("countrycode={k}"), 100)); }
    wanted.push(("world".into(), "Popular worldwide".into(), String::new(), 60));
    wanted.extend(GENRES.iter().map(|(t, n)| (format!("genre:{t}"), (*n).into(), format!("tag={}&tagExact=true", encoded(t)), 40)));
    let mut why = None;
    for (id, name, filter, most) in wanted {
        match stations(&filter, most) { Ok(l) if !l.is_empty() => out.push(list(&id, &name, l)), Ok(_) => {} Err(e) => { log(&format!("{id}: {e}")); why = Some(e); } }
        let mut s = state();
        if s.turn != turn { return; }
        if out.len() == 1 || out.len() % 5 == 0 { show(&mut s, &out); }
        if why.is_some() && out.is_empty() { break; }
    }
    let mut s = state();
    if s.turn != turn { return; }
    show(&mut s, &out);
    let n = s.known.len();
    s.status = if out.is_empty() { "The station directory cannot be reached. Press Load again".into() } else { format!("{n} stations") };
    s.news |= FIELDS;
}
fn show(s: &mut State, lists: &[Value]) {
    for l in lists { if let Some(songs) = l["songs"].as_array() { remember(s, songs); } }
    s.lists = lists.to_vec();
    s.news |= LISTS;
}
fn find(turn: u64, text: String) {
    let r = stations(&format!("name={}", encoded(&text)), 60);
    let mut s = state();
    if s.turn != turn { return; }
    s.status = match &r { Ok(l) if l.is_empty() => format!("No station is called \"{text}\""), Ok(l) => format!("{} found. They are in the music card, in the list \"Search results\"", l.len()), Err(e) => { log(e); "The station directory cannot be reached".into() } };
    if let Ok(l) = r { remember(&mut s, &l); s.found = l; s.news |= LISTS; }
    s.news |= FIELDS;
}

// ---- for radio.cpp

fn all_lists(s: &State) -> Value {
    let mut out = Vec::new();
    if !s.favourites.is_empty() { out.push(list("favourites", "Favourites", s.favourites.clone())); }
    if !s.found.is_empty() { out.push(list("found", "Search results", s.found.clone())); }
    out.extend(s.lists.iter().cloned());
    out.into()
}
const PICK: &str = "Choose a station";
fn fields(s: &State) -> Value {
    let mut f = vec![json!({"key": "status", "type": "info", "label": "Status", "value": s.status})];
    if let Some(p) = s.known.get(&s.playing).filter(|p| !s.favourites.iter().any(|f| f["id"] == p["id"])) {
        f.push(json!({"key": "keep", "type": "button", "label": "Add to favourites", "help": format!("The last station you played: {}", p["name"].as_str().unwrap_or(""))}));
    }
    f.push(json!({"key": "find", "type": "text", "label": "Find a station", "value": s.looked_for, "help": "By its name"}));
    let names: Vec<&str> = std::iter::once(EVERYWHERE).chain(COUNTRIES.iter().map(|(_, n)| *n)).collect();
    f.push(json!({"key": "country", "type": "choice", "label": "Your country", "options": names, "value": COUNTRIES.iter().find(|(k, _)| *k == s.country).map_or(EVERYWHERE, |(_, n)| n), "help": "Its stations get a list of their own"}));
    if !s.favourites.is_empty() {
        let mut names: Vec<&str> = vec![PICK];
        for n in s.favourites.iter().filter_map(|f| f["name"].as_str()) { if !names.contains(&n) && names.len() < 50 { names.push(n); } }
        f.push(json!({"key": "drop", "type": "choice", "label": "Remove a favourite", "options": names, "value": PICK}));
    }
    f.push(json!({"key": "reload", "type": "button", "label": "Load the stations again"}));
    f.into()
}
fn set(key: &str, value: &str) -> &'static str {
    let mut s = state();
    s.news |= FIELDS;
    match key {
        "find" => {
            let text = value.trim().chars().take(100).collect::<String>();
            s.looked_for = text.clone();
            if text.is_empty() { s.found.clear(); s.news |= LISTS; return ""; }
            s.status = "Searching...".into();
            let turn = s.turn;
            std::thread::spawn(move || find(turn, text));
        }
        "country" => {
            s.country = COUNTRIES.iter().find(|(_, n)| *n == value).map_or("", |(k, _)| k).into();
            store(&s);
            begin(&mut s);
        }
        "keep" => {
            let Some(p) = s.known.get(&s.playing).cloned() else { return "Play a station first" };
            if !s.favourites.iter().any(|f| f["id"] == p["id"]) { s.favourites.push(p); store(&s); s.news |= LISTS; }
        }
        "drop" => { s.favourites.retain(|f| f["name"] != value); store(&s); s.news |= LISTS; }
        "reload" => begin(&mut s),
        _ => return "no such setting",
    }
    ""
}
fn begin(s: &mut State) { s.turn += 1; let turn = s.turn; std::thread::spawn(move || fetch(turn)); }

fn source(id: &str) -> Option<wav::Source> {
    let mut s = state();
    let url = s.known.get(id)?["url"].as_str()?.to_owned();
    if s.playing != id {
        s.playing = id.into();
        s.news |= FIELDS;
        // The directory asks for this: it is how it knows which stations are popular.
        let path = format!("url/{id}");
        std::thread::spawn(move || ask(&path));
    }
    s.titles.remove(id);
    Some(wav::Source { url, told, allowed: stream::public })
}
fn told(id: &str, title: String) { let mut s = state(); s.titles.insert(id.into(), title); s.news |= TITLE; }

fn give(v: String) -> *mut c_char { CString::new(v.replace('\0', "")).map_or(std::ptr::null_mut(), CString::into_raw) }

/// Returns the port of the sound server, or 0.
///
/// # Safety
/// `folder` is a C string.
#[no_mangle]
pub unsafe extern "C" fn quint_radio_start(folder: *const c_char) -> u16 {
    let folder = unsafe { CStr::from_ptr(folder) }.to_string_lossy().into_owned();
    let mut s = state();
    s.file = format!("{folder}/radio.json");
    load(&mut s);
    s.news |= FIELDS | LISTS;
    begin(&mut s);
    wav::start(source)
}
#[no_mangle]
pub extern "C" fn quint_radio_fields() -> *mut c_char { give(fields(&state()).to_string()) }
/// # Safety
/// Both are C strings.
#[no_mangle]
pub unsafe extern "C" fn quint_radio_set(key: *const c_char, value: *const c_char) -> *mut c_char {
    let (k, v) = unsafe { (CStr::from_ptr(key), CStr::from_ptr(value)) };
    give(set(&k.to_string_lossy(), &v.to_string_lossy()).into())
}
/// What changed (1: fields, 2: lists, 4: the title of what plays).
#[no_mangle]
pub extern "C" fn quint_radio_news() -> u32 { std::mem::take(&mut state().news) }
#[no_mangle]
pub extern "C" fn quint_radio_lists() -> *mut c_char { give(all_lists(&state()).to_string()) }
/// The song a station says it plays, or "".
///
/// # Safety
/// `id` is a C string.
#[no_mangle]
pub unsafe extern "C" fn quint_radio_title(id: *const c_char) -> *mut c_char { let id = unsafe { CStr::from_ptr(id) }.to_string_lossy(); give(state().titles.get(&*id).cloned().unwrap_or_default()) }
/// # Safety
/// `text` came from one of the functions above.
#[no_mangle]
pub unsafe extern "C" fn quint_radio_free(text: *mut c_char) { if !text.is_null() { drop(unsafe { CString::from_raw(text) }); } }

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Read;
    use std::net::{TcpListener, TcpStream};

    #[test]
    fn titles_leave_the_sound_alone() {
        assert_eq!(stream::title(b"StreamTitle='Guns N' Roses - Don't Cry';StreamUrl='';\0\0").as_deref(), Some("Guns N' Roses - Don't Cry"));
        assert_eq!(stream::title(b"StreamTitle='Beyonc\xe9';").as_deref(), Some("Beyoncé"));
        assert_eq!(stream::title(b"StreamUrl='x';"), None);
        let mut raw = b"abcd".to_vec();
        raw.push(2);
        let mut t = b"StreamTitle='A - B';".to_vec();
        t.resize(32, 0);
        raw.extend(t);
        raw.extend(b"efgh\0ij");
        let seen = std::sync::Arc::new(Mutex::new(Vec::new()));
        let s = seen.clone();
        let mut out = Vec::new();
        stream::Titles { from: &raw[..], every: 4, left: 4, told: Box::new(move |t| s.lock().unwrap().push(t)) }.read_to_end(&mut out).unwrap();
        assert_eq!((out.as_slice(), seen.lock().unwrap().join("|").as_str()), (&b"abcdefghij"[..], "A - B"));
    }

    #[test]
    fn only_public_addresses() {
        for (a, yes) in [("8.8.8.8", true), ("127.0.0.1", false), ("192.168.1.1", false), ("10.1.1.1", false), ("172.16.0.1", false), ("169.254.1.1", false), ("100.64.0.1", false), ("0.0.0.0", false), ("::1", false), ("fe80::1", false), ("fd00::1", false), ("::ffff:192.168.1.1", false), ("2a00:1450::1", true)] {
            assert_eq!(stream::public(&a.parse().unwrap()), yes, "{a}");
        }
        for bad in ["http://127.0.0.1:9/x", "http://localhost/x", "file:///etc/passwd", "http://a@b/x", "http://1.1.1.1/a b"] { assert!(stream::open(bad, stream::public, Box::new(|_| {})).is_err(), "{bad}"); }
    }

    #[test]
    fn a_resampler_keeps_time_across_blocks() {
        let mut r = wav::Resampler::new(22050, 48000);
        let ramp: Vec<[i16; 2]> = (0..22050).map(|i| [i as i16, -(i as i16)]).collect();
        let mut out = Vec::new();
        for part in ramp.chunks(577) { r.push(part, &mut out); }
        let s: Vec<i16> = out.chunks_exact(4).map(|f| i16::from_le_bytes([f[0], f[1]])).collect();
        assert!((s.len() as i64 - 48000).abs() < 4, "{}", s.len());
        assert!(s.windows(2).all(|w| (0..=1).contains(&(w[1] - w[0]))));
    }

    #[test]
    fn choices_fit_and_stations_are_filtered() {
        let mut s = State { country: "NL".into(), playing: "a".into(), ..Default::default() };
        let raw = json!([
            {"stationuuid": "a", "name": " One ", "url_resolved": "http://x/1", "codec": "MP3", "hls": 0, "favicon": "https://x/a.png", "countrycode": "NL"},
            {"stationuuid": "b", "name": "one", "url_resolved": "http://x/2", "codec": "MP3", "hls": 0},
            {"stationuuid": "c", "name": "Pieces", "url_resolved": "http://x/3", "codec": "AAC", "hls": 1},
            {"stationuuid": "d", "name": "Ogg", "url_resolved": "http://x/4", "codec": "OGG", "hls": 0},
            {"stationuuid": "../e", "name": "Odd", "url_resolved": "http://x/5", "codec": "MP3", "hls": 0},
            {"stationuuid": "f", "name": "Two", "url": "http://x/6", "url_resolved": "", "codec": "AAC+", "hls": 0, "favicon": "x.ico"}]);
        let l = chosen(&raw, 10);
        assert_eq!(l.iter().map(|x| format!("{} {} {}", x["name"], x["art"], x["about"])).collect::<Vec<_>>(), ["\"One\" \"https://x/a.png\" \"Netherlands\"", "\"Two\" \"\" \"Live radio\""]);
        remember(&mut s, &l);
        s.favourites = l[1..].to_vec();
        let f = fields(&s);
        for x in f.as_array().unwrap() { if let Some(o) = x["options"].as_array() { assert!(o.len() <= 50 && o.contains(&x["value"])); } }
        assert!(f.as_array().unwrap().iter().any(|x| x["key"] == "keep"));
    }

    /// A station that needs sending on, answers as in the nineties, and breaks off.
    #[test]
    fn a_station_is_heard_through_redirects_and_breaks() {
        let station = TcpListener::bind("127.0.0.1:0").unwrap();
        let at = station.local_addr().unwrap().port();
        // 120 frames of silence at 128 kbit/s: three seconds.
        let mut frame = vec![0u8; 417];
        frame[..4].copy_from_slice(&[0xff, 0xfb, 0x90, 0]);
        let sound = frame.repeat(120);
        std::thread::spawn(move || for (n, s) in station.incoming().enumerate() {
            let mut s = s.unwrap();
            let mut b = [0; 1024];
            let _ = s.read(&mut b);
            if n == 0 { let _ = s.write_all(format!("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{at}/on\r\n\r\n").as_bytes()); continue; }
            let _ = s.write_all(b"ICY 200 OK\r\ncontent-type: audio/mpeg\r\nicy-metaint: 1000\r\n\r\n");
            for c in sound.chunks(1000) { let _ = s.write_all(c); if c.len() == 1000 { let _ = s.write_all(&[0]); } }
        });
        static PORT: OnceLock<u16> = OnceLock::new();
        PORT.set(at).unwrap();
        let port = wav::start(|_| Some(wav::Source { url: format!("http://127.0.0.1:{}/x", PORT.get().unwrap()), told: |_, _| {}, allowed: |_| true }));
        let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
        s.write_all(b"GET /x.wav HTTP/1.1\r\n\r\n").unwrap();
        let mut got = Vec::new();
        let _ = s.read_to_end(&mut got);
        let head = got.windows(4).position(|w| w == b"\r\n\r\n").unwrap() + 4;
        assert!(got.starts_with(b"HTTP/1.1 200 OK") && got[head..].starts_with(b"RIFF"), "{}", String::from_utf8_lossy(&got[..head]));
        let seconds = (got.len() - head - 44) as f64 / 4.0 / 44100.0;
        assert!(seconds > 5.0, "went on after the break: {seconds}");
    }

    /// Asks the real directory and plays some real stations.
    #[test]
    #[ignore]
    fn real_stations_play() {
        static FOUND: Mutex<Vec<Value>> = Mutex::new(Vec::new());
        static TITLES: Mutex<Vec<String>> = Mutex::new(Vec::new());
        let port = wav::start(|id| FOUND.lock().unwrap().iter().find(|s| s["id"] == id).map(|s| wav::Source { url: s["url"].as_str().unwrap().into(), told: |_, t| TITLES.lock().unwrap().push(t), allowed: stream::public }));
        let mut some = stations("countrycode=NL", 14).unwrap();
        some.extend(stations("codec=AAC%2B", 6).unwrap());
        assert!(some.len() > 15);
        *FOUND.lock().unwrap() = some.clone();
        let all: Vec<_> = some.into_iter().map(|s| std::thread::spawn(move || {
            let mut c = TcpStream::connect(("127.0.0.1", port)).unwrap();
            c.set_read_timeout(Some(Duration::from_secs(20))).unwrap();
            c.write_all(format!("GET /{}.wav HTTP/1.1\r\n\r\n", s["id"].as_str().unwrap()).as_bytes()).unwrap();
            let mut got = Vec::new();
            let _ = c.take(1_500_000).read_to_end(&mut got);
            let loud = got.iter().skip(400).any(|b| *b != 0);
            println!("{:>8} bytes, sound {loud}: {}", got.len(), s["name"]);
            got.len() > 700_000 && loud
        })).collect();
        let n = all.len();
        let good = all.into_iter().filter_map(|t| t.join().ok()).filter(|x| *x).count();
        println!("{good} of {n}; titles: {:?}", TITLES.lock().unwrap());
        assert!(good * 10 >= n * 8);
    }
}
