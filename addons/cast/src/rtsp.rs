// SPDX-License-Identifier: GPL-3.0-or-later
//! The requests of an AirPlay sender. One connection is one session; who comes last plays.
use base64::{alphabet::STANDARD, engine::{general_purpose::GeneralPurposeConfig, DecodePaddingMode, GeneralPurpose}, Engine};
use rsa::{pkcs1::DecodeRsaPrivateKey, Oaep, Pkcs1v15Sign, RsaPrivateKey};
use std::io::{Read, Write};
use std::net::{IpAddr, Ipv4Addr, TcpListener, TcpStream};
use std::sync::{atomic::{AtomicUsize, Ordering}, OnceLock};
use std::time::Instant;

use crate::{mdns, sound, state, Session};

/// Apple's devices leave the "=" at the end out, others do not.
const BASE64: GeneralPurpose = GeneralPurpose::new(&STANDARD, GeneralPurposeConfig::new().with_encode_padding(false).with_decode_padding_mode(DecodePaddingMode::Indifferent));

/// The key of the AirPort Express, public since 2011: a speaker proves with it that it is one.
fn key() -> &'static RsaPrivateKey {
    static K: OnceLock<RsaPrivateKey> = OnceLock::new();
    K.get_or_init(|| RsaPrivateKey::from_pkcs1_pem(include_str!("airport.pem")).expect("the key is well formed"))
}

struct Request { method: String, headers: Vec<(String, String)>, body: Vec<u8> }
impl Request {
    fn header(&self, name: &str) -> &str { self.headers.iter().find(|(n, _)| n == name).map_or("", |(_, v)| v) }
}
/// The number after `name=` in a list like "a=1;b=2".
fn number(list: &str, name: &str) -> Option<u32> {
    list.split([';', ',', ' ']).find_map(|p| p.trim().strip_prefix(name)?.strip_prefix('=')?.parse().ok())
}

fn read(s: &mut TcpStream, seen: &mut Vec<u8>) -> Option<Request> {
    let mut b = [0u8; 8192];
    let end = loop {
        if let Some(i) = seen.windows(4).position(|w| w == b"\r\n\r\n") { break i; }
        if seen.len() > 32768 { return None; }
        match s.read(&mut b) { Ok(n) if n > 0 => seen.extend_from_slice(&b[..n]), _ => return None }
    };
    let head = String::from_utf8_lossy(&seen[..end]).into_owned();
    let mut lines = head.split("\r\n");
    let method = lines.next()?.split(' ').next()?.to_owned();
    let headers: Vec<(String, String)> = lines.filter_map(|l| l.split_once(':')).map(|(n, v)| (n.trim().to_ascii_lowercase(), v.trim().to_owned())).collect();
    let mut r = Request { method, headers, body: Vec::new() };
    let length = match r.header("content-length") { "" => 0, v => v.parse::<usize>().ok().filter(|n| *n <= 8 << 20)? };
    while seen.len() < end + 4 + length { match s.read(&mut b) { Ok(n) if n > 0 => seen.extend_from_slice(&b[..n]), _ => return None } }
    r.body = seen[end + 4..end + 4 + length].to_vec();
    seen.drain(..end + 4 + length);
    Some(r)
}

/// Signs what the sender asks, with this device's address and number in it.
fn prove(challenge: &str, me: Ipv4Addr, id: [u8; 6]) -> Option<String> {
    let mut d = BASE64.decode(challenge).ok().filter(|c| !c.is_empty() && c.len() <= 16)?;
    d.extend(me.octets());
    d.extend(id);
    d.resize(d.len().max(32), 0);
    Some(BASE64.encode(key().sign(Pkcs1v15Sign::new_unprefixed(), &d).ok()?))
}

fn announced(body: &[u8]) -> Option<sound::Sound> {
    let text = String::from_utf8_lossy(body);
    let find = |start: &str| text.lines().find_map(|l| l.trim_end().strip_prefix(start));
    let (codec, frames) = if text.contains("L16/44100/2") { (sound::Codec::Plain, 352) } else { sound::lossless(find("a=fmtp:")?)? };
    let key = match (find("a=rsaaeskey:"), find("a=aesiv:")) {
        (None, None) => None,
        (Some(k), Some(iv)) => {
            let k = key().decrypt(Oaep::new::<sha1::Sha1>(), &BASE64.decode(k).ok()?).ok()?;
            Some((k.try_into().ok()?, BASE64.decode(iv).ok()?.try_into().ok()?))
        }
        _ => return None,
    };
    Some(sound::Sound::new(codec, frames, key))
}

/// Title, artist and album from Apple's tagged data.
fn tags(p: &mut Session, d: &[u8]) {
    let mut at = 8;
    while let Some(h) = d.get(at..at + 8) {
        let size = u32::from_be_bytes([h[4], h[5], h[6], h[7]]) as usize;
        let Some(v) = (at + 8).checked_add(size).and_then(|end| d.get(at + 8..end)) else { return };
        let text = || String::from_utf8_lossy(v).chars().take(300).collect::<String>();
        match &h[..4] { b"minm" => p.title = text(), b"asar" => p.artist = text(), b"asal" => p.album = text(), _ => {} }
        at += 8 + size;
    }
}

fn parameters(number_of: u64, r: &Request) {
    let mut s = state();
    let kind = r.header("content-type").to_ascii_lowercase();
    let cover = s.covers + 1;
    let Some(p) = s.session.as_mut().filter(|p| p.number == number_of) else { return };
    if kind.starts_with("application/x-dmap-tagged") { tags(p, &r.body); }
    else if kind.starts_with("image/") {
        // What the sender calls the picture is not always true.
        let real = if r.body.starts_with(b"\x89PNG") { "image/png" } else { "image/jpeg" };
        p.cover = (real == "image/png" || r.body.starts_with(b"\xff\xd8")).then(|| (cover, real.to_owned(), r.body.clone()));
        s.covers = cover;
    } else if kind.starts_with("text/parameters") {
        let mut volume = None;
        for l in String::from_utf8_lossy(&r.body).lines() {
            if let Some(v) = l.strip_prefix("volume:").and_then(|v| v.trim().parse::<f32>().ok()) {
                // -30 to 0, and -144 for silence.
                volume = Some(if v <= -30.0 || v.is_nan() { 0 } else { ((v.min(0.0) + 30.0) / 30.0 * 100.0).round() as u32 });
            }
            if let Some(v) = l.strip_prefix("progress:") {
                let n: Vec<u32> = v.trim().split('/').filter_map(|v| v.parse().ok()).collect();
                if let [start, now, end] = n[..] {
                    let ms = |samples: u32| i64::from(samples as i32).max(0) * 10 / 441;
                    p.progress = Some((ms(now.wrapping_sub(start)), ms(end.wrapping_sub(start)), Instant::now()));
                }
            }
        }
        if volume.is_some() { s.volume = volume; s.loudness = volume; }
    }
}

struct Answer { code: u16, headers: String, body: String }

/// `mine` is the session of this connection.
fn answer(r: &Request, phone: Ipv4Addr, line: &TcpStream, mine: &mut Option<u64>) -> Answer {
    let ok = |headers: &str| Answer { code: 200, headers: headers.to_owned(), body: String::new() };
    let no = |code| Answer { code, headers: String::new(), body: String::new() };
    if let Some(n) = *mine { if state().session.as_ref().map(|p| p.number) != Some(n) { return no(453); } }
    match r.method.as_str() {
        "OPTIONS" => ok("Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER\r\n"),
        "ANNOUNCE" => {
            let (Some(sound), Ok(line)) = (announced(&r.body), line.try_clone()) else {
                crate::log(&format!("AirPlay: cannot play what {} offers", r.header("user-agent")));
                return no(456);
            };
            let mut s = state();
            s.sessions += 1;
            *mine = Some(s.sessions);
            let title = match r.header("x-apple-client-name") { "" => "AirPlay".into(), n => n.chars().take(100).collect() };
            s.session = Some(Session { number: s.sessions, phone, line, remote: None, remote_port: None, title, artist: String::new(), album: String::new(), cover: None, progress: None, sound });
            crate::log(&format!("AirPlay from {}", r.header("user-agent")));
            ok("")
        }
        _ if mine.is_none() => match r.method.as_str() { "GET_PARAMETER" | "SET_PARAMETER" | "TEARDOWN" => ok(""), "GET" | "POST" => no(404), _ => no(455) },
        "SETUP" => {
            let t = r.header("transport");
            let port = |name| number(t, name).and_then(|p| u16::try_from(p).ok()).unwrap_or(0);
            let mut s = state();
            let udp = s.udp;
            let Some(p) = &mut s.session else { return no(455) };
            (p.sound.control, p.sound.timing) = (port("control_port"), port("timing_port"));
            let word = |v: &str| (!v.is_empty() && v.len() <= 40 && v.bytes().all(|b| b.is_ascii_alphanumeric())).then(|| v.to_owned());
            p.remote = word(r.header("dacp-id")).zip(word(r.header("active-remote")));
            drop(s);
            mdns::ask();
            ok(&format!("Transport: RTP/AVP/UDP;unicast;interleaved=0-1;mode=record;control_port={};timing_port={};server_port={}\r\nSession: 1\r\n", udp[1], udp[2], udp[0]))
        }
        "RECORD" => ok("Audio-Latency: 11025\r\n"),
        "FLUSH" | "PAUSE" => {
            let next = number(r.header("rtp-info"), "seq").and_then(|n| u16::try_from(n).ok());
            if let Some(p) = &mut state().session { p.sound.flush(next); }
            ok("")
        }
        "SET_PARAMETER" => { parameters(mine.unwrap_or(0), r); ok("") }
        "GET_PARAMETER" => {
            let v = state().loudness.unwrap_or(50) as f32;
            let asked = r.body.starts_with(b"volume");
            Answer { code: 200, headers: if asked { "Content-Type: text/parameters\r\n".into() } else { String::new() }, body: if asked { format!("volume: {:.6}\r\n", v * 0.3 - 30.0) } else { String::new() } }
        }
        "TEARDOWN" => {
            end(*mine);
            *mine = None;
            ok("Connection: close\r\n")
        }
        "GET" | "POST" => no(404),
        _ => no(501),
    }
}
/// Ends the session, if it is still the one with this number. The connection stays for the answer.
fn end(number: Option<u64>) {
    let mut s = state();
    if number.is_some() && s.session.as_ref().map(|p| p.number) == number { s.session = None; }
}

fn talk(mut s: TcpStream, phone: Ipv4Addr) {
    let _ = s.set_nodelay(true);
    let Ok(IpAddr::V4(me)) = s.local_addr().map(|a| a.ip()) else { return };
    let (mut seen, mut mine) = (Vec::new(), None);
    while let Some(r) = read(&mut s, &mut seen) {
        let last = r.method == "TEARDOWN";
        let a = answer(&r, phone, &s, &mut mine);
        let id = state().id;
        let proof = match r.header("apple-challenge") { "" => None, c => prove(c, me, id) }.map_or(String::new(), |p| format!("Apple-Response: {p}\r\n"));
        let why = match a.code { 200 => "OK", 404 => "Not Found", 453 => "Not Enough Bandwidth", 455 => "Method Not Valid in This State", 456 => "Header Field Not Valid for Resource", _ => "Not Implemented" };
        let out = format!("RTSP/1.0 {} {why}\r\nCSeq: {}\r\nServer: AirTunes/105.1\r\nAudio-Jack-Status: connected; type=analog\r\n{proof}{}Content-Length: {}\r\n\r\n{}", a.code, r.header("cseq").chars().filter(char::is_ascii_digit).collect::<String>(), a.headers, a.body.len(), a.body);
        if s.write_all(out.as_bytes()).is_err() || last { break; }
    }
    end(mine);
}

pub fn start(port: u16) -> std::io::Result<()> {
    static GUESTS: AtomicUsize = AtomicUsize::new(0);
    let l = TcpListener::bind((Ipv4Addr::UNSPECIFIED, port))?;
    state().port = l.local_addr()?.port();
    std::thread::spawn(move || loop {
        let Ok((s, from)) = l.accept() else { crate::nap(200); continue };
        let IpAddr::V4(phone) = from.ip() else { continue };
        if !crate::at_home(from.ip()) || GUESTS.load(Ordering::Relaxed) >= 16 { continue; }
        GUESTS.fetch_add(1, Ordering::Relaxed);
        std::thread::spawn(move || { talk(s, phone); GUESTS.fetch_sub(1, Ordering::Relaxed); });
    });
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use rsa::RsaPublicKey;

    #[test]
    fn it_proves_what_it_is_and_reads_the_key() {
        let p = BASE64.decode(prove("AAECAwQFBgcICQoLDA0ODw==", Ipv4Addr::new(192, 168, 1, 9), [2, 0, 0, 0, 0, 1]).unwrap()).unwrap();
        let mut said: Vec<u8> = (0..16).collect();
        said.extend([192, 168, 1, 9, 2, 0, 0, 0, 0, 1]);
        said.resize(32, 0);
        RsaPublicKey::from(key()).verify(Pkcs1v15Sign::new_unprefixed(), &said, &p).unwrap();
        for bad in ["", "!!", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"] { assert!(prove(bad, Ipv4Addr::LOCALHOST, [0; 6]).is_none()); }
        let open = "v=0\r\na=rtpmap:96 AppleLossless\r\na=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n";
        assert!(announced(open.as_bytes()).is_some());
        assert!(announced(format!("{open}a=rsaaeskey:AAAA\r\na=aesiv:AAAA\r\n").as_bytes()).is_none());
        assert!(announced(b"v=0\r\na=rtpmap:96 mpeg4-generic/44100/2\r\n").is_none());
    }
    #[test]
    fn numbers_in_lists() {
        let t = "RTP/AVP/UDP;unicast;interleaved=0-1;mode=record;control_port=6001;timing_port=6002";
        assert_eq!((number(t, "control_port"), number(t, "timing_port"), number(t, "port")), (Some(6001), Some(6002), None));
        assert_eq!(number("seq=1234;rtptime=99", "seq"), Some(1234));
    }
}
