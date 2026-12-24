// SPDX-License-Identifier: GPL-3.0-or-later
//! AirPlay for the Cast addon: an iPhone, iPad or Mac plays to the PS5. This is the first generation of AirPlay
//! sound, which Apple's devices still speak: requests like RTSP, Apple Lossless over UDP, titles and covers beside it,
//! and buttons back over DACP. Learned from Shairport Sync (see NOTICE). cast.cpp calls the functions at the end.
mod convert;
mod mdns;
mod rtsp;
mod sound;

use serde_json::json;
use std::ffi::{c_char, CStr, CString};
use std::io::{Read, Write};
use std::net::{IpAddr, Ipv4Addr, SocketAddr, TcpStream, UdpSocket};
use std::os::fd::FromRawFd;
use std::sync::{Mutex, MutexGuard, OnceLock};
use std::time::{Duration, Instant};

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
/// Only the home network may use this device.
pub fn at_home(ip: IpAddr) -> bool { matches!(ip, IpAddr::V4(a) if a.is_private() || a.is_link_local() || a.is_loopback()) }

/// What a phone plays here.
pub struct Session {
    pub number: u64,
    pub phone: Ipv4Addr,
    /// Its connection. It ends with the session, so that the phone knows.
    pub line: TcpStream,
    /// The remote control of the phone: its name in the network, and the word it wants to hear.
    pub remote: Option<(String, String)>,
    pub remote_port: Option<u16>,
    pub title: String,
    pub artist: String,
    pub album: String,
    pub cover: Option<(u64, String, Vec<u8>)>,
    /// Place and length in ms, and when that was.
    pub progress: Option<(i64, i64, Instant)>,
    pub sound: sound::Sound,
}
impl Drop for Session { fn drop(&mut self) { let _ = self.line.shutdown(std::net::Shutdown::Read); } }

#[derive(Default)]
pub struct State {
    pub name: String,
    pub id: [u8; 6],
    pub port: u16,
    pub udp: [u16; 3],
    pub http: u16,
    pub session: Option<Session>,
    pub sessions: u64,
    pub covers: u64,
    /// 0 to 100, as the phone last set it; taken by cast.cpp.
    pub volume: Option<u32>,
    /// The same, to tell the phone when it asks.
    pub loudness: Option<u32>,
}
pub fn state() -> MutexGuard<'static, State> {
    static S: OnceLock<Mutex<State>> = OnceLock::new();
    S.get_or_init(Mutex::default).lock().unwrap_or_else(|e| e.into_inner())
}

fn snapshot() -> serde_json::Value {
    let mut s = state();
    let (http, volume) = (s.http, s.volume.take());
    let Some(p) = &mut s.session else { return json!({"session": 0}) };
    let playing = p.sound.playing();
    let (at, length) = p.progress.as_mut().map_or((0, 0), |(at, length, since)| {
        if playing { *at += since.elapsed().as_millis() as i64; }
        *since = Instant::now();
        (*at, *length)
    });
    json!({"session": p.number, "playing": playing, "title": p.title, "artist": p.artist, "album": p.album, "volume": volume,
        "cover": p.cover.as_ref().map(|c| format!("http://127.0.0.1:{http}/cover-{}.{}", c.0, if c.1.ends_with("png") { "png" } else { "jpg" })),
        "positionMs": if length > 0 { at.clamp(0, length) } else { at.max(0) }, "durationMs": length,
        "source": format!("http://127.0.0.1:{http}/{}-{}.wav", p.number, p.sound.part)})
}

/// Presses a button on the phone. "" or why not.
fn press(button: &str) -> &'static str {
    // Right after the start the phone may not have said yet where its remote control is.
    for _ in 0..15 { if state().session.as_ref().is_some_and(|p| p.remote.is_some() && p.remote_port.is_none()) { nap(100); } }
    let (phone, port, word) = {
        let s = state();
        let Some(p) = &s.session else { return "nothing is playing over AirPlay" };
        let (Some((_, word)), Some(port)) = (&p.remote, p.remote_port) else { return "Use the buttons on your phone" };
        (p.phone, port, word.clone())
    };
    let ask = || -> std::io::Result<bool> {
        let mut s = TcpStream::connect_timeout(&SocketAddr::from((phone, port)), Duration::from_secs(2))?;
        s.set_read_timeout(Some(Duration::from_secs(3)))?;
        s.write_all(format!("GET /ctrl-int/1/{button} HTTP/1.1\r\nHost: {phone}:{port}\r\nActive-Remote: {word}\r\nConnection: close\r\n\r\n").as_bytes())?;
        let mut b = [0; 64];
        let n = s.read(&mut b)?;
        Ok(b[..n].starts_with(b"HTTP/1.1 2"))
    };
    match ask() { Ok(true) => "", Ok(false) => "The phone did not take the button", Err(_) => "The phone does not answer. Use its own buttons" }
}

fn give(v: String) -> *mut c_char { CString::new(v.replace('\0', "")).map_or(std::ptr::null_mut(), CString::into_raw) }

/// Starts everything. `port` is for requests, the three after it are for sound (UDP). `mdns` is a socket on the
/// multicast group of Bonjour that stays open, or -1. Returns whether phones can connect.
///
/// # Safety
/// `name` is a C string, `id` points to 6 bytes, and nobody closes `mdns`.
#[no_mangle]
pub unsafe extern "C" fn quint_air_start(name: *const c_char, id: *const u8, port: u16, mdns: i32) -> bool {
    {
        let mut s = state();
        s.name = unsafe { CStr::from_ptr(name) }.to_string_lossy().into_owned();
        s.id.copy_from_slice(unsafe { std::slice::from_raw_parts(id, 6) });
        // An address nobody bought: "locally administered", for one device.
        s.id[0] = (s.id[0] & 0xfc) | 2;
    }
    if let Err(e) = sound::start(port).and_then(|()| rtsp::start(port)) { log(&format!("AirPlay cannot start: {e}")); return false; }
    if mdns >= 0 { mdns::start(unsafe { UdpSocket::from_raw_fd(mdns) }); }
    true
}
#[no_mangle]
pub extern "C" fn quint_air_look() -> *mut c_char { give(snapshot().to_string()) }
/// # Safety
/// `button` is a C string.
#[no_mangle]
pub unsafe extern "C" fn quint_air_press(button: *const c_char) -> *mut c_char { give(press(&unsafe { CStr::from_ptr(button) }.to_string_lossy()).into()) }
/// Something else plays now: the phone is let go.
#[no_mangle]
pub extern "C" fn quint_air_end() { state().session = None; }
/// # Safety
/// `name` is a C string.
#[no_mangle]
pub unsafe extern "C" fn quint_air_rename(name: *const c_char) {
    let name = unsafe { CStr::from_ptr(name) }.to_string_lossy().into_owned();
    mdns::bye();
    state().name = name;
    mdns::hello();
}
#[no_mangle]
pub extern "C" fn quint_air_bye() { mdns::bye(); }
/// The address of an M4A or OGG song as WAV, or "".
///
/// # Safety
/// `url` is a C string.
#[no_mangle]
pub unsafe extern "C" fn quint_wav_address(url: *const c_char) -> *mut c_char { give(convert::address(&unsafe { CStr::from_ptr(url) }.to_string_lossy()).unwrap_or_default()) }
/// # Safety
/// `text` came from one of the functions above.
#[no_mangle]
pub unsafe extern "C" fn quint_air_free(text: *mut c_char) { if !text.is_null() { drop(unsafe { CString::from_raw(text) }); } }
