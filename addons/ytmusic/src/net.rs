// SPDX-License-Identifier: GPL-3.0-or-later
//! Requests to YouTube's own interface (InnerTube). Which client it is asked as decides what it gives:
//! VISIONOS gets whole songs without further proof, WEB_REMIX the screens of YouTube Music, and
//! TVHTML5 is the one Google's code login belongs to.
use serde_json::{json, Value};
use std::io::Read;
use std::sync::OnceLock;
use std::time::Duration;

const SOUND_AGENT: &str = "com.google.ios.youtube/0.1 (RealityDevice14,1; U; CPU visionOS 1_3 like Mac OS X)";
/// Google refuses larger pieces for some clients.
const PIECE: u64 = 1_000_000;

pub fn agent() -> &'static ureq::Agent {
    static A: OnceLock<ureq::Agent> = OnceLock::new();
    A.get_or_init(|| {
        let _ = rustls::crypto::ring::default_provider().install_default();
        ureq::Agent::config_builder().timeout_global(Some(Duration::from_secs(20))).http_status_as_error(false).https_only(true).build().into()
    })
}

pub fn post(url: &str, body: &Value, headers: &[(&str, &str)]) -> Result<(u16, Value), String> {
    let mut r = agent().post(url).header("content-type", "application/json");
    for (k, v) in headers { r = r.header(*k, *v); }
    let mut a = r.send(body.to_string()).map_err(|e| e.to_string())?;
    let status = a.status().as_u16();
    let bytes = a.body_mut().with_config().limit(32 << 20).read_to_vec().map_err(|e| e.to_string())?;
    Ok((status, serde_json::from_slice(&bytes).unwrap_or_default()))
}

fn client(name: &str) -> (Value, String) {
    let year_month = "20261201";
    let mut c = match name {
        "WEB_REMIX" => json!({"clientName": name, "clientVersion": format!("1.{year_month}.01.00")}),
        "TVHTML5" => json!({"clientName": name, "clientVersion": format!("7.{year_month}.01.00")}),
        _ => json!({"clientName": "VISIONOS", "clientVersion": "0.1", "deviceMake": "Apple", "deviceModel": "RealityDevice14,1", "osName": "visionOS", "osVersion": "1.3.21O771", "userAgent": SOUND_AGENT}),
    };
    c["hl"] = "en".into();
    c["gl"] = "US".into();
    (json!({"client": c}), if name == "WEB_REMIX" { "https://music.youtube.com" } else { "https://www.youtube.com" }.into())
}

pub fn innertube(name: &str, endpoint: &str, more: Value, token: Option<&str>) -> Result<Value, String> {
    let (context, host) = client(name);
    let mut body = more;
    body["context"] = context;
    let bearer = token.map(|t| format!("Bearer {t}"));
    let mut headers = vec![("origin", host.as_str())];
    if let Some(b) = &bearer { headers.push(("authorization", b)); }
    if name == "VISIONOS" { headers.push(("user-agent", SOUND_AGENT)); headers.push(("x-youtube-client-name", "101")); headers.push(("x-youtube-client-version", "0.1")); }
    let (status, answer) = post(&format!("{host}/youtubei/v1/{endpoint}?prettyPrint=false"), &body, &headers)?;
    if status != 200 { return Err(format!("YouTube answered {status}: {}", answer["error"]["message"].as_str().unwrap_or(""))); }
    Ok(answer)
}

pub struct Sound { pub url: String, pub size: u64, pub ms: u64 }

/// Where the sound of a video is. The address is good for some hours.
pub fn sound(video: &str) -> Result<Sound, String> {
    static VISITOR: OnceLock<Option<String>> = OnceLock::new();
    let visitor = VISITOR.get_or_init(|| {
        let text = agent().get("https://www.youtube.com/sw.js_data").header("user-agent", "Mozilla/5.0").call().ok()?.body_mut().read_to_string().ok()?;
        text.split('"').find(|p| p.starts_with("Cgt") && p.len() > 10 && p.bytes().all(|b| b.is_ascii_alphanumeric() || b"_%-".contains(&b))).map(str::to_owned)
    });
    let (mut context, host) = client("VISIONOS");
    let mut headers = vec![("user-agent", SOUND_AGENT), ("x-youtube-client-name", "101"), ("x-youtube-client-version", "0.1")];
    if let Some(v) = visitor { context["client"]["visitorData"] = v.as_str().into(); headers.push(("x-goog-visitor-id", v)); }
    let body = json!({"context": context, "videoId": video, "contentCheckOk": true, "racyCheckOk": true});
    let (status, j) = post(&format!("{host}/youtubei/v1/player?prettyPrint=false"), &body, &headers)?;
    if status != 200 { return Err(format!("YouTube answered {status}: {}", j["error"]["message"].as_str().unwrap_or(""))); }
    let play = &j["playabilityStatus"];
    if play["status"] != "OK" { return Err(format!("not playable: {} {}", play["status"].as_str().unwrap_or("?"), play["reason"].as_str().unwrap_or(""))); }
    let number = |v: &Value| v.as_str().and_then(|s| s.parse::<u64>().ok()).unwrap_or(0);
    let f = j["streamingData"]["adaptiveFormats"].as_array().into_iter().flatten().find(|f| f["itag"] == 140 && f["url"].is_string()).ok_or("no AAC sound for this one")?;
    let s = Sound { url: f["url"].as_str().unwrap_or("").into(), size: number(&f["contentLength"]), ms: number(&f["approxDurationMs"]) };
    let host = s.url.strip_prefix("https://").and_then(|u| u.split('/').next()).unwrap_or("");
    if !host.ends_with(".googlevideo.com") || s.size == 0 || s.ms == 0 { return Err("the sound's address is incomplete".into()); }
    Ok(s)
}

/// Part of the sound file.
pub fn piece(s: &Sound, at: u64) -> Result<Vec<u8>, String> {
    let end = (at + PIECE).min(s.size);
    let mut why = String::new();
    for _ in 0..3 {
        match agent().get(&s.url).header("user-agent", SOUND_AGENT).header("range", format!("bytes={at}-{}", end - 1)).call() {
            Ok(mut a) if a.status().as_u16() == 206 => {
                let mut out = Vec::with_capacity((end - at) as usize);
                match a.body_mut().as_reader().take(PIECE).read_to_end(&mut out) { Ok(n) if n as u64 == end - at => return Ok(out), _ => why = "broken off".into() }
            }
            Ok(a) => return Err(format!("YouTube answered {} for the sound", a.status().as_u16())),
            Err(e) => why = e.to_string(),
        }
        crate::nap(300);
    }
    Err(why)
}
