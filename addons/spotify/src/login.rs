// SPDX-License-Identifier: GPL-3.0-or-later
//! Logging in with a code, as on a TV, and keeping the login (encrypted for this console).
use http_body_util::BodyExt;
use librespot::core::{authentication::Credentials, cache, config::SessionConfig, session::Session};
use serde_json::Value;
use std::io::Write;
use std::os::unix::fs::OpenOptionsExt;
use std::time::Duration;

const SCOPES: &str = "app-remote-control playlist-modify playlist-modify-private playlist-modify-public playlist-read playlist-read-collaborative playlist-read-private streaming ugc-image-upload user-follow-modify user-follow-read user-library-modify user-library-read user-modify user-modify-playback-state user-modify-private user-personalized user-read-birthdate user-read-currently-playing user-read-email user-read-play-history user-read-playback-position user-read-playback-state user-read-private user-read-recently-played user-top-read";

async fn post(session: &Session, url: &str, form: String) -> Result<(u16, Value), String> {
    let request = http::Request::post(url).header("content-type", "application/x-www-form-urlencoded").body(bytes::Bytes::from(form)).map_err(|e| e.to_string())?;
    let answer = async {
        let r = session.http_client().request_fut(request).map_err(|e| e.to_string())?.await.map_err(|e| e.to_string())?;
        let status = r.status().as_u16();
        let body = r.into_body().collect().await.map_err(|e| e.to_string())?.to_bytes();
        Ok((status, serde_json::from_slice(&body).unwrap_or_default()))
    };
    tokio::time::timeout(Duration::from_secs(20), answer).await.map_err(|_| "no answer from Spotify".to_string())?
}

/// Asks for a code, reports it (code, address) and waits until it was entered.
pub async fn with_code(session: Session, show: impl Fn(String, String)) -> Result<Credentials, String> {
    let client = SessionConfig::default().client_id;
    let (status, j) = post(&session, "https://accounts.spotify.com/oauth2/device/authorize", format!("client_id={client}&scope={}", SCOPES.replace(' ', "%20"))).await?;
    let (Some(device), Some(code)) = (j["device_code"].as_str(), j["user_code"].as_str()) else { return Err(format!("Spotify gave no code (answer {status})")) };
    show(code.into(), j["verification_uri"].as_str().unwrap_or("https://spotify.com/pair").trim_start_matches("https://").into());
    let mut every = j["interval"].as_u64().unwrap_or(5).clamp(1, 60);
    let until = tokio::time::Instant::now() + Duration::from_secs(j["expires_in"].as_u64().unwrap_or(600));
    while tokio::time::Instant::now() < until {
        tokio::time::sleep(Duration::from_secs(every)).await;
        // One lost answer is no reason to give up.
        let Ok((_, j)) = post(&session, "https://accounts.spotify.com/api/token", format!("client_id={client}&device_code={device}&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code")).await else { continue };
        if let Some(token) = j["access_token"].as_str() { return Ok(Credentials::with_access_token(token)); }
        match j["error"].as_str() {
            Some("authorization_pending") | None => {}
            Some("slow_down") => every += 5,
            Some("access_denied") => return Err("The login was refused on your phone".into()),
            Some(_) => return Err("The code is no longer valid. Press Log in again".into()),
        }
    }
    Err("The code is no longer valid. Press Log in again".into())
}

pub struct Store { pub path: String, pub secret: Option<Vec<u8>> }
impl Store {
    pub fn load(&self) -> Option<Credentials> { serde_json::from_slice(&cache::unseal(self.secret.as_ref()?, &std::fs::read(&self.path).ok()?)?).ok() }
    /// False: the login is only good until the next start.
    pub fn save(&self, c: &Credentials) -> bool {
        let (Some(secret), Ok(plain)) = (&self.secret, serde_json::to_vec(c)) else { return false };
        let part = format!("{}.new", self.path);
        let _ = std::fs::remove_file(&part);
        let done = std::fs::OpenOptions::new().write(true).create_new(true).mode(0o600).open(&part).and_then(|mut f| f.write_all(&cache::seal(secret, &plain))).and_then(|()| std::fs::rename(&part, &self.path));
        if done.is_err() { let _ = std::fs::remove_file(&part); }
        done.is_ok()
    }
    pub fn forget(&self) { let _ = std::fs::remove_file(&self.path); }
}
