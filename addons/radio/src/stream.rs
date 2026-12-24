// SPDX-License-Identifier: GPL-3.0-or-later
//! A radio station's endless answer. Read here and not with ureq, because old stations answer "ICY 200 OK",
//! a stalled one has to be noticed, and song titles are mixed into the sound.
use std::io::{BufRead, BufReader, Error, Read, Write};
use std::net::{IpAddr, TcpStream, ToSocketAddrs};
use std::sync::{Arc, OnceLock};
use std::time::Duration;

trait Wire: Read + Send + Sync {}
impl<T: Read + Send + Sync> Wire for T {}

/// The directory is written by strangers: its addresses must not reach the console itself or the home network.
pub fn public(ip: &IpAddr) -> bool {
    match ip {
        IpAddr::V4(a) => {
            let [b, c, ..] = a.octets();
            !(a.is_private() || a.is_loopback() || a.is_link_local() || a.is_multicast() || a.is_broadcast() || b == 0 || b >= 240 || (b == 100 && (64..128).contains(&c)))
        }
        IpAddr::V6(a) => a.to_ipv4_mapped().map_or_else(|| (a.segments()[0] & 0xe000) == 0x2000, |a| public(&IpAddr::V4(a))),
    }
}

fn split(url: &str) -> Option<(bool, &str, u16, &str)> {
    let (tls, rest) = if let Some(r) = url.strip_prefix("https://") { (true, r) } else { (false, url.strip_prefix("http://")?) };
    let (host, path) = rest.find(['/', '?']).map_or((rest, ""), |i| rest.split_at(i));
    let (host, port) = match host.rsplit_once(':') { Some((h, p)) => (h, p.parse().ok()?), None => (host, if tls { 443 } else { 80 }) };
    let fine = !host.is_empty() && host.bytes().all(|b| b.is_ascii_alphanumeric() || b".-_".contains(&b)) && path.bytes().all(|b| b > 0x20 && b < 0x7f);
    fine.then_some((tls, host, port, path))
}

fn dial(url: &str, allowed: fn(&IpAddr) -> bool) -> Result<Box<dyn Wire>, String> {
    let (tls, host, port, path) = split(url).ok_or("this address cannot be used")?;
    let mut all: Vec<_> = (host, port).to_socket_addrs().map_err(|e| e.to_string())?.filter(|a| allowed(&a.ip())).collect();
    all.sort_by_key(std::net::SocketAddr::is_ipv6);
    let mut why = "no public address".to_owned();
    let mut socket = None;
    for a in all.iter().take(3) { match TcpStream::connect_timeout(a, Duration::from_secs(6)) { Ok(s) => { socket = Some(s); break; } Err(e) => why = e.to_string() } }
    let mut s = socket.ok_or(why)?;
    let text = |e: Error| e.to_string();
    s.set_read_timeout(Some(Duration::from_secs(12))).map_err(text)?;
    s.set_write_timeout(Some(Duration::from_secs(12))).map_err(text)?;
    let usual = port == if tls { 443 } else { 80 };
    let ask = format!("GET {}{path} HTTP/1.1\r\nHost: {host}{}\r\nUser-Agent: radio-addon/1.0\r\nAccept: */*\r\nIcy-MetaData: 1\r\nConnection: close\r\n\r\n", if path.starts_with('/') { "" } else { "/" }, if usual { String::new() } else { format!(":{port}") });
    if !tls { s.write_all(ask.as_bytes()).map_err(text)?; return Ok(Box::new(s)); }
    static CONFIG: OnceLock<Arc<rustls::ClientConfig>> = OnceLock::new();
    let config = CONFIG.get_or_init(|| {
        let roots = rustls::RootCertStore { roots: webpki_roots::TLS_SERVER_ROOTS.to_vec() };
        Arc::new(rustls::ClientConfig::builder_with_provider(Arc::new(rustls::crypto::ring::default_provider())).with_safe_default_protocol_versions().expect("ring knows them").with_root_certificates(roots).with_no_client_auth())
    });
    let name = rustls::pki_types::ServerName::try_from(host.to_owned()).map_err(|e| e.to_string())?;
    let mut t = rustls::StreamOwned::new(rustls::ClientConnection::new(config.clone(), name).map_err(|e| e.to_string())?, s);
    t.write_all(ask.as_bytes()).map_err(text)?;
    Ok(Box::new(t))
}

struct Chunks<R> { from: R, left: u64, first: bool }
impl<R: BufRead> Read for Chunks<R> {
    fn read(&mut self, out: &mut [u8]) -> std::io::Result<usize> {
        if self.left == 0 {
            let mut l = String::new();
            if !self.first { self.from.by_ref().take(8).read_line(&mut l)?; l.clear(); }
            self.first = false;
            self.from.by_ref().take(256).read_line(&mut l)?;
            self.left = u64::from_str_radix(l.split(';').next().unwrap_or("").trim(), 16).map_err(Error::other)?;
            if self.left == 0 { return Ok(0); }
        }
        let n = out.len().min(self.left as usize);
        let n = self.from.read(&mut out[..n])?;
        self.left -= n as u64;
        Ok(n)
    }
}

/// Takes the titles out of the sound: after every `every` bytes comes a length and that much text.
pub struct Titles<R> { pub from: R, pub every: usize, pub left: usize, pub told: Box<dyn FnMut(String) + Send + Sync> }
impl<R: Read> Read for Titles<R> {
    fn read(&mut self, out: &mut [u8]) -> std::io::Result<usize> {
        if self.every == 0 { return self.from.read(out); }
        if self.left == 0 {
            let mut n = [0u8];
            self.from.read_exact(&mut n)?;
            let mut text = vec![0; usize::from(n[0]) * 16];
            self.from.read_exact(&mut text)?;
            self.left = self.every;
            if let Some(t) = title(&text) { (self.told)(t); }
        }
        let n = out.len().min(self.left);
        let n = self.from.read(&mut out[..n])?;
        self.left -= n;
        Ok(n)
    }
}
/// `StreamTitle='A - B';...`. A title may have a quote inside.
pub fn title(text: &[u8]) -> Option<String> {
    // Not all stations write UTF-8; the others mostly mean Latin-1.
    let end = text.iter().position(|b| *b == 0).unwrap_or(text.len());
    let t = std::str::from_utf8(&text[..end]).map_or_else(|_| text[..end].iter().map(|b| char::from(*b)).collect(), str::to_owned);
    let t = &t[t.find("StreamTitle='")? + 13..];
    let t = &t[..t.find("';").or_else(|| t.rfind('\''))?];
    Some(t.chars().filter(|c| !c.is_control()).take(300).collect::<String>().trim().to_owned())
}

pub struct Station { pub sound: Box<dyn SoundRead>, pub kind: String }
pub trait SoundRead: Read + Send + Sync {}
impl<T: Read + Send + Sync> SoundRead for T {}

pub fn open(url: &str, allowed: fn(&IpAddr) -> bool, told: Box<dyn FnMut(String) + Send + Sync>) -> Result<Station, String> {
    let mut url = url.to_owned();
    for _ in 0..6 {
        let mut from = BufReader::with_capacity(16384, dial(&url, allowed)?);
        let line = |from: &mut BufReader<Box<dyn Wire>>| { let mut l = Vec::new(); from.take(8192).read_until(b'\n', &mut l).map_err(|e| e.to_string())?; Ok::<_, String>(String::from_utf8_lossy(&l).trim_end().to_owned()) };
        let first = line(&mut from)?;
        let status: u16 = first.split(' ').nth(1).and_then(|s| s.parse().ok()).ok_or("not a radio station")?;
        let (mut to, mut kind, mut every, mut chunked) = (None, String::new(), 0, false);
        for n in 0.. {
            let l = line(&mut from)?;
            if l.is_empty() { break; }
            if n > 100 { return Err("too many headers".into()); }
            let Some((k, v)) = l.split_once(':') else { continue };
            let v = v.trim();
            match k.to_ascii_lowercase().as_str() {
                "location" => to = Some(v.to_owned()),
                "content-type" => kind = v.split(';').next().unwrap_or("").trim().to_ascii_lowercase(),
                "icy-metaint" => every = v.parse().unwrap_or(0),
                "transfer-encoding" => chunked = v.eq_ignore_ascii_case("chunked"),
                _ => {}
            }
        }
        if (300..400).contains(&status) {
            let to = to.ok_or("sent on to nowhere")?;
            url = if to.contains("://") { to } else if to.starts_with('/') { let i = url.find("://").map_or(0, |i| i + 3); format!("{}{to}", &url[..url[i..].find('/').map_or(url.len(), |j| i + j)]) } else { return Err("sent on to an odd address".into()) };
            continue;
        }
        if status != 200 { return Err(format!("the station answered {status}")); }
        if every > 1 << 20 { return Err("odd titles".into()); }
        return Ok(Station { kind, sound: if chunked { Box::new(Titles { from: Chunks { from, left: 0, first: true }, every, left: every, told }) } else { Box::new(Titles { from, every, left: every, told }) } });
    }
    Err("sent on too often".into())
}
