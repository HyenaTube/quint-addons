// SPDX-License-Identifier: GPL-3.0-or-later
//! The sound of a session: numbered packets come in over UDP, are put in order, unlocked and decoded, and go out
//! as an endless WAV on 127.0.0.1 for the console's player.
use aes::cipher::{BlockDecrypt, KeyInit};
use std::collections::{HashMap, VecDeque};
use std::io::{Read, Write};
use std::net::{Ipv4Addr, SocketAddr, TcpListener, TcpStream, UdpSocket};
use std::sync::{atomic::{AtomicU64, Ordering}, Arc};
use std::time::{Duration, Instant};
use symphonia::core::{audio::SampleBuffer, codecs::{CodecParameters, Decoder, DecoderOptions, CODEC_TYPE_ALAC}, formats::Packet};

use crate::state;

const RATE: u32 = 44100;
/// What is kept when nobody listens: four seconds.
const MOST: usize = RATE as usize * 4 * 4;
/// A lost packet is asked for again, and waited for this long.
const PATIENCE: Duration = Duration::from_millis(400);

pub enum Codec { Lossless(Box<dyn Decoder>), Plain }

pub struct Sound {
    codec: Codec,
    /// Samples in a packet.
    frames: usize,
    key: Option<(aes::Aes128, [u8; 16])>,
    /// Where lost packets are asked for.
    pub control: u16,
    pub timing: u16,
    next: Option<u16>,
    early: HashMap<u16, Vec<u8>>,
    gap: Option<Instant>,
    asked: Option<(u16, Instant)>,
    pub ready: VecDeque<u8>,
    last: Option<Instant>,
    lost: u32,
    /// Grows with every pause and jump: the console then starts anew, without what it had in store.
    pub part: u64,
    /// The connection that is served; an older one ends.
    reader: u64,
}

/// `fmtp` as in the announcement: "96 352 0 16 40 10 14 2 255 0 0 44100".
pub fn lossless(fmtp: &str) -> Option<(Codec, usize)> {
    let n: Vec<u32> = fmtp.split_ascii_whitespace().map(|v| v.parse().ok()).collect::<Option<_>>()?;
    let [_, frames, version, bits, pb, mb, kb, channels, run, most, average, rate] = n[..] else { return None };
    if !(1..=4096).contains(&frames) || bits != 16 || channels != 2 || rate != RATE { return None; }
    let mut cookie = frames.to_be_bytes().to_vec();
    for b in [version, bits, pb, mb, kb, channels] { cookie.push(u8::try_from(b).ok()?); }
    cookie.extend(u16::try_from(run).ok()?.to_be_bytes());
    for v in [most, average, rate] { cookie.extend(v.to_be_bytes()); }
    let mut p = CodecParameters::new();
    p.for_codec(CODEC_TYPE_ALAC).with_sample_rate(rate).with_extra_data(cookie.into_boxed_slice());
    Some((Codec::Lossless(symphonia::default::get_codecs().make(&p, &DecoderOptions::default()).ok()?), frames as usize))
}

impl Sound {
    pub fn new(codec: Codec, frames: usize, key: Option<([u8; 16], [u8; 16])>) -> Self {
        Self { codec, frames, key: key.map(|(k, iv)| (aes::Aes128::new(&k.into()), iv)), control: 0, timing: 0, next: None, early: HashMap::new(), gap: None, asked: None, ready: VecDeque::new(), last: None, lost: 0, part: 0, reader: 0 }
    }
    pub fn playing(&self) -> bool { self.last.is_some_and(|l| l.elapsed() < Duration::from_secs(3)) }
    /// Paused, or a jump: what is waiting is not wanted any more. `next` is the first packet after it.
    pub fn flush(&mut self, next: Option<u16>) {
        if self.last.is_some() { self.part += 1; }
        self.next = next;
        self.early.clear();
        self.ready.clear();
        self.gap = None;
        self.last = None;
    }
    /// Returns which packets to ask for again.
    pub fn packet(&mut self, number: u16, data: &[u8]) -> Option<(u16, u16)> {
        let mut next = *self.next.get_or_insert(number);
        let mut ahead = number.wrapping_sub(next) as i16;
        if ahead.unsigned_abs() > 600 {
            // Before the place of a jump: late ones. Otherwise the sender began to count anew.
            if self.last.is_none() && ahead < 0 { return None; }
            self.flush(Some(number));
            next = number;
            ahead = 0;
        }
        if ahead < 0 { return None; }
        self.last = Some(Instant::now());
        self.early.insert(number, data.to_vec());
        while !self.early.is_empty() {
            if let Some(d) = self.early.remove(&next) {
                let from = self.ready.len();
                self.decode(&d);
                // A broken packet: silence, so that the time stays right.
                self.ready.resize(from + self.frames * 4, 0);
                self.gap = None;
            } else if self.gap.get_or_insert_with(Instant::now).elapsed() > PATIENCE {
                self.ready.resize(self.ready.len() + self.frames * 4, 0);
                self.lost += 1;
                if self.lost.is_power_of_two() { crate::log(&format!("AirPlay: {} packets lost", self.lost)); }
            } else { break; }
            next = next.wrapping_add(1);
        }
        self.next = Some(next);
        if self.ready.len() > MOST { let n = self.ready.len() - MOST; self.ready.drain(..n); }
        if self.early.is_empty() { return None; }
        let count = (0..128u16).take_while(|i| !self.early.contains_key(&next.wrapping_add(*i))).count() as u16;
        if self.asked.is_some_and(|(n, when)| n == next && when.elapsed() < Duration::from_millis(120)) { return None; }
        self.asked = Some((next, Instant::now()));
        Some((next, count))
    }
    fn decode(&mut self, data: &[u8]) {
        let mut data = data.to_vec();
        if let Some((key, iv)) = &self.key {
            // CBC, begun anew in every packet; what does not fill a block at the end is open.
            let mut before = *iv;
            for block in data.chunks_exact_mut(16) {
                let locked: [u8; 16] = (&*block).try_into().expect("16 bytes");
                key.decrypt_block(block.into());
                for (b, x) in block.iter_mut().zip(before) { *b ^= x; }
                before = locked;
            }
        }
        match &mut self.codec {
            Codec::Plain => for s in data.chunks_exact(2).take(self.frames * 2) { self.ready.extend([s[1], s[0]]); },
            Codec::Lossless(d) => {
                let Ok(pcm) = d.decode(&Packet::new_from_boxed_slice(0, 0, self.frames as u64, data.into_boxed_slice())) else { return };
                let channels = pcm.spec().channels.count().max(1);
                let mut b = SampleBuffer::<i16>::new(pcm.capacity() as u64, *pcm.spec());
                b.copy_interleaved_ref(pcm);
                for f in b.samples().chunks_exact(channels).take(self.frames) { self.ready.extend(f[0].to_le_bytes()); self.ready.extend(f[usize::from(channels > 1)].to_le_bytes()); }
            }
        }
    }
}

// ---- the network

/// Audio, control and timing sockets, and the server for the console's player.
pub fn start(port: u16) -> std::io::Result<()> {
    let sockets: Vec<Arc<UdpSocket>> = (1..=3).map(|i| UdpSocket::bind((Ipv4Addr::UNSPECIFIED, if port == 0 { 0 } else { port + i })).map(Arc::new)).collect::<Result<_, _>>()?;
    let web = TcpListener::bind((Ipv4Addr::LOCALHOST, 0))?;
    {
        let mut s = state();
        for (p, u) in s.udp.iter_mut().zip(&sockets) { *p = u.local_addr()?.port(); }
        s.http = web.local_addr()?.port();
    }
    for i in 0..2 {
        let (mine, control) = (sockets[i].clone(), sockets[1].clone());
        std::thread::spawn(move || {
            let mut b = [0u8; 4096];
            loop {
                let Ok((n, SocketAddr::V4(from))) = mine.recv_from(&mut b) else { crate::nap(20); continue };
                // Type 0x60 is sound; 0x56 is sound that was asked for again, with four bytes before it.
                let d = match b[..n].get(1).map(|t| t & 0x7f) { Some(0x60) => &b[..n], Some(0x56) if n > 4 => &b[4..n], _ => continue };
                if d.len() <= 12 { continue; }
                let mut s = state();
                let Some(p) = s.session.as_mut().filter(|p| p.phone == *from.ip()) else { continue };
                let again = p.sound.packet(u16::from_be_bytes([d[2], d[3]]), &d[12..]);
                let to = (p.phone, p.sound.control);
                drop(s);
                if let (Some((first, count)), true) = (again, to.1 != 0) {
                    let mut ask = vec![0x80, 0xd5, 0, 1];
                    ask.extend(first.to_be_bytes());
                    ask.extend(count.to_be_bytes());
                    let _ = control.send_to(&ask, to);
                }
            }
        });
    }
    // Some phones stop when nobody asks them for the time.
    let (hear, ask) = (sockets[2].clone(), sockets[2].clone());
    std::thread::spawn(move || {
        let mut b = [0u8; 128];
        loop {
            let Ok((n, from)) = hear.recv_from(&mut b) else { crate::nap(20); continue };
            if n < 32 || b[1] & 0x7f != 0x52 || !crate::at_home(from.ip()) { continue; }
            let mut out = vec![0x80, 0xd3, 0, 7, 0, 0, 0, 0];
            out.extend(&b[24..32]);
            for _ in 0..2 { out.extend(ntp().to_be_bytes()); }
            let _ = hear.send_to(&out, from);
        }
    });
    std::thread::spawn(move || loop {
        let to = state().session.as_ref().map(|p| (p.phone, p.sound.timing)).filter(|t| t.1 != 0);
        if let Some(to) = to {
            let mut out = vec![0x80, 0xd2, 0, 7];
            out.resize(24, 0);
            out.extend(ntp().to_be_bytes());
            let _ = ask.send_to(&out, to);
        }
        crate::nap(3000);
    });
    std::thread::spawn(move || loop { match web.accept() { Ok((s, _)) => { std::thread::spawn(move || serve(s)); } Err(_) => crate::nap(200) } });
    Ok(())
}
fn ntp() -> u64 {
    let d = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap_or_default();
    ((d.as_secs() + 2_208_988_800) << 32) | ((u64::from(d.subsec_nanos()) << 32) / 1_000_000_000)
}

fn serve(mut s: TcpStream) {
    const DATA: u32 = 0x7FFF_FF00;
    let mut q = Vec::new();
    let mut b = [0u8; 2048];
    while !q.windows(4).any(|w| w == b"\r\n\r\n") && q.len() < 8192 { match s.read(&mut b) { Ok(n) if n > 0 => q.extend_from_slice(&b[..n]), _ => return } }
    let q = String::from_utf8_lossy(&q).to_ascii_lowercase();
    let path = q.split(' ').nth(1).unwrap_or("").trim_start_matches('/').to_owned();
    let missing = b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    if let Some(n) = path.strip_prefix("cover-") {
        let found = state().session.as_ref().and_then(|p| p.cover.clone()).filter(|c| n.split('.').next() == Some(&c.0.to_string()));
        let Some((_, kind, data)) = found else { let _ = s.write_all(missing); return };
        let _ = s.write_all(format!("HTTP/1.1 200 OK\r\nContent-Type: {kind}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", data.len()).as_bytes()).and_then(|()| s.write_all(&data));
        return;
    }
    static READERS: AtomicU64 = AtomicU64::new(1);
    let me = READERS.fetch_add(1, Ordering::Relaxed);
    let mine = |p: &crate::Session| path == format!("{}-{}.wav", p.number, p.sound.part);
    let head_only = q.starts_with("head ");
    match state().session.as_mut().filter(|p| mine(p)) { Some(p) => if !head_only { p.sound.reader = me; }, None => { let _ = s.write_all(missing); return } }
    let size = u64::from(DATA) + 44;
    let range = q.split("\r\nrange: bytes=").nth(1).map(|r| r.chars().take_while(char::is_ascii_digit).collect::<String>().parse::<u64>().unwrap_or(0));
    let first = range.unwrap_or(0);
    if first >= size { let _ = s.write_all(format!("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{size}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").as_bytes()); return; }
    let mut left = size - first;
    let kind = if range.is_some() { format!("206 Partial Content\r\nContent-Range: bytes {first}-{}/{size}", size - 1) } else { "200 OK".into() };
    let mut out = format!("HTTP/1.1 {kind}\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\nContent-Length: {left}\r\nConnection: close\r\n\r\n").into_bytes();
    if head_only { let _ = s.write_all(&out); return; }
    let mut head = b"RIFF".to_vec();
    head.extend((DATA + 36).to_le_bytes());
    head.extend(b"WAVEfmt \x10\0\0\0\x01\0\x02\0");
    head.extend(RATE.to_le_bytes());
    head.extend((RATE * 4).to_le_bytes());
    head.extend(b"\x04\0\x10\0data");
    head.extend(DATA.to_le_bytes());
    let rest = if first < 44 { head[first as usize..].to_vec() } else { vec![0; ((4 - (first - 44) % 4) % 4) as usize] };
    left -= rest.len() as u64;
    out.extend(rest);
    let mut idle = Instant::now();
    loop {
        if !out.is_empty() { if s.write_all(&out).is_err() || left == 0 { return; } idle = Instant::now(); }
        {
            let mut st = state();
            let Some(p) = st.session.as_mut().filter(|p| mine(p) && p.sound.reader == me) else { return };
            let n = p.sound.ready.len().min(16384).min(left as usize) & !3;
            out = p.sound.ready.drain(..n).collect();
        }
        left -= out.len() as u64;
        if out.is_empty() { if idle.elapsed().as_secs() > 30 { return; } crate::nap(8); }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    /// Apple Lossless has a form without compression: a header and the samples.
    pub fn frame(samples: &[[i16; 2]]) -> Vec<u8> {
        let mut bits: Vec<bool> = Vec::new();
        let mut put = |v: u32, n: u32| for i in (0..n).rev() { bits.push(v >> i & 1 == 1); };
        put(1, 3); put(0, 4); put(0, 12); put(1, 1); put(0, 2); put(1, 1);
        put(samples.len() as u32, 32);
        for s in samples { put(u32::from(s[0] as u16), 16); put(u32::from(s[1] as u16), 16); }
        put(7, 3);
        bits.chunks(8).map(|c| c.iter().enumerate().fold(0, |a, (i, b)| a | u8::from(*b) << (7 - i))).collect()
    }
    fn packet(n: u16) -> Vec<u8> { frame(&(0..352).map(|i| [n as i16 * 10, i]).collect::<Vec<_>>()) }
    fn firsts(s: &mut Sound) -> Vec<i16> { s.ready.make_contiguous().chunks(352 * 4).map(|f| i16::from_le_bytes([f[0], f[1]])).collect() }

    #[test]
    fn packets_are_put_in_order_and_lost_ones_asked_for() {
        let (codec, frames) = lossless("96 352 0 16 40 10 14 2 255 0 0 44100").unwrap();
        let mut s = Sound::new(codec, frames, None);
        assert_eq!(s.packet(65534, &packet(1)), None);
        assert_eq!(s.packet(1, &packet(4)), Some((65535, 2)));
        assert_eq!(s.packet(0, &packet(3)), None, "not twice at once");
        assert_eq!(s.packet(65535, &packet(2)), None);
        assert_eq!(firsts(&mut s), [10, 20, 30, 40]);
        assert_eq!(s.packet(0, &packet(9)), None, "an old one again");
        // One never comes: silence takes its place.
        s.packet(3, &packet(6));
        crate::nap(450);
        s.packet(4, &packet(7));
        assert_eq!(firsts(&mut s), [10, 20, 30, 40, 0, 60, 70]);
        s.flush(Some(100));
        assert!(!s.playing() && s.ready.is_empty());
        assert_eq!(s.packet(50, &packet(5)), None, "from before the jump");
        assert!(!s.playing());
        s.packet(100, &packet(8));
        assert_eq!(firsts(&mut s), [80]);
        assert!(s.playing());
    }
    #[test]
    fn broken_packets_do_no_harm() {
        let (codec, frames) = lossless("96 352 0 16 40 10 14 2 255 0 0 44100").unwrap();
        let mut s = Sound::new(codec, frames, Some(([1; 16], [2; 16])));
        let mut x = 7u32;
        for n in 0..3000u16 { let d: Vec<u8> = (0..n % 1500).map(|_| { x = x.wrapping_mul(1_103_515_245).wrapping_add(12345); (x >> 16) as u8 }).collect(); s.packet(n, &d); }
        assert_eq!(s.ready.len() % 4, 0);
        for bad in ["", "96", "96 0 0 16 40 10 14 2 255 0 0 44100", "96 352 0 24 40 10 14 2 255 0 0 44100", "96 352 0 16 40 10 14 2 255 0 0 48000", "96 99999999 0 16 40 10 14 2 255 0 0 44100"] { assert!(lossless(bad).is_none(), "{bad}"); }
    }
}
