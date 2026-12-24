// SPDX-License-Identifier: GPL-3.0-or-later
//! Songs in M4A (AAC, Apple Lossless) and OGG files (Opus, Vorbis) from the home network, as WAV on 127.0.0.1, decoded while they play:
//! the console's player takes MP3 and WAV only. A place in the WAV is a sample, so jumping works.
use opus_decoder::OpusDecoder;
use std::io::{Error as IoError, Read, Seek, SeekFrom, Write};
use std::net::{TcpListener, TcpStream, ToSocketAddrs};
use std::sync::{Mutex, OnceLock};
use std::time::Duration;
use symphonia::core::{audio::SampleBuffer, codecs::{Decoder, DecoderOptions, CODEC_TYPE_NULL, CODEC_TYPE_OPUS}, errors::Error, formats::{FormatOptions, FormatReader, SeekMode, SeekTo}, io::{MediaSource, MediaSourceStream}, meta::MetadataOptions, probe::Hint, units::{Time, TimeBase}};

/// The file on the phone. One connection reads on; a jump opens another.
struct Remote { host: String, path: String, at: u64, size: u64, line: Option<(TcpStream, u64)> }
impl Remote {
    fn open(url: &str) -> std::io::Result<Remote> {
        let rest = url.strip_prefix("http://").ok_or_else(|| IoError::other("not an http address"))?;
        let rest = rest.split('#').next().unwrap_or("");
        let (host, path) = rest.split_at(rest.find('/').unwrap_or(rest.len()));
        let mut r = Remote { host: host.into(), path: if path.is_empty() { "/".into() } else { path.into() }, at: 0, size: 0, line: None };
        r.connect()?;
        if r.size == 0 { return Err(IoError::other("the phone does not tell the size")); }
        Ok(r)
    }
    fn connect(&mut self) -> std::io::Result<()> {
        self.line = None;
        let to = if self.host.contains(':') { self.host.clone() } else { format!("{}:80", self.host) };
        let to = to.to_socket_addrs()?.next().ok_or_else(|| IoError::other("no address"))?;
        let mut s = TcpStream::connect_timeout(&to, Duration::from_secs(5))?;
        s.set_read_timeout(Some(Duration::from_secs(15)))?;
        s.write_all(format!("GET {} HTTP/1.1\r\nHost: {}\r\nConnection: close\r\nUser-Agent: Quint\r\nRange: bytes={}-\r\n\r\n", self.path, self.host, self.at).as_bytes())?;
        let mut head = Vec::new();
        let mut c = [0];
        while !head.ends_with(b"\r\n\r\n") { if head.len() > 16384 { return Err(IoError::other("no answer")); } s.read_exact(&mut c)?; head.push(c[0]); }
        let head = String::from_utf8_lossy(&head).to_ascii_lowercase();
        let value = |name: &str| head.lines().find_map(|l| l.strip_prefix(name)).map(|v| v.trim().to_owned()).unwrap_or_default();
        let status = head.split(' ').nth(1).unwrap_or("").to_owned();
        if !matches!(status.as_str(), "200" | "206") || value("transfer-encoding:").contains("chunked") { return Err(IoError::other(format!("the phone answered {status}"))); }
        let length = value("content-length:").parse::<u64>().unwrap_or(0);
        if status == "206" {
            self.size = value("content-range:").rsplit('/').next().and_then(|v| v.parse().ok()).unwrap_or(self.at + length);
        } else {
            self.size = length;
            // The phone cannot jump: read up to the place.
            std::io::copy(&mut (&mut s).take(self.at), &mut std::io::sink())?;
        }
        self.line = Some((s, self.at));
        Ok(())
    }
}
impl Read for Remote {
    fn read(&mut self, out: &mut [u8]) -> std::io::Result<usize> {
        if self.at >= self.size || out.is_empty() { return Ok(0); }
        let mut last = IoError::other("the phone stopped sending");
        for _ in 0..3 {
            if let Some((s, place)) = &mut self.line {
                let ahead = self.at.wrapping_sub(*place);
                if ahead <= 256 * 1024 && std::io::copy(&mut s.take(ahead), &mut std::io::sink()).is_ok_and(|n| n == ahead) {
                    match s.read(out) { Ok(n) if n > 0 => { self.at += n as u64; *place = self.at; return Ok(n); } Ok(_) => {} Err(e) => last = e }
                }
            }
            if let Err(e) = self.connect() { last = e; crate::nap(200); }
        }
        Err(last)
    }
}
impl Seek for Remote {
    fn seek(&mut self, to: SeekFrom) -> std::io::Result<u64> {
        self.at = match to { SeekFrom::Start(n) => n, SeekFrom::End(d) => self.size.saturating_add_signed(d), SeekFrom::Current(d) => self.at.saturating_add_signed(d) };
        Ok(self.at)
    }
}
impl MediaSource for Remote { fn is_seekable(&self) -> bool { true } fn byte_len(&self) -> Option<u64> { Some(self.size) } }

/// 88.2 kHz and more become 44.1 or 48 kHz, like Halve in common/wav.hpp: a low pass, then every 2nd or 4th sample.
struct Halve { by: usize, taps: Vec<f32>, past: Vec<f32>, at: usize, count: usize }
impl Halve {
    fn new(by: usize) -> Halve {
        let n = by as i32 * 24;
        let pi = std::f64::consts::PI;
        let mut taps: Vec<f64> = if by == 1 { vec![1.0] } else { (-n..=n).map(|i| {
            let (x, a) = (pi * f64::from(i) * 0.92 / by as f64, pi * f64::from(i) / f64::from(n));
            (if i == 0 { 1.0 } else { x.sin() / x }) * (0.42 + 0.5 * a.cos() + 0.08 * (2.0 * a).cos())
        }).collect() };
        let sum: f64 = taps.iter().sum();
        taps.iter_mut().for_each(|t| *t /= sum);
        Halve { by, past: vec![0.0; taps.len()], taps: taps.iter().map(|t| *t as f32).collect(), at: 0, count: 0 }
    }
    fn put(&mut self, v: f32) -> Option<i16> {
        let whole = |v: f32| (v * 32768.0).round().clamp(-32768.0, 32767.0) as i16;
        if self.by == 1 { return Some(whole(v)); }
        self.past[self.at] = v;
        self.at = (self.at + 1) % self.past.len();
        self.count += 1;
        if (self.count - 1) % self.by != 0 { return None; }
        let (new, old) = self.past.split_at(self.at);
        Some(whole(old.iter().chain(new).zip(&self.taps).map(|(p, t)| p * t).sum()))
    }
}

/// Where a packet starts, in samples, and its sound in stereo.
type Block = (u64, Vec<[f32; 2]>);
enum Codec { Opus(Box<OpusDecoder>), Other(Box<dyn Decoder>) }
struct Song { format: Box<dyn FormatReader>, decoder: Codec, track: u32, base: TimeBase, rate: u32, total: u64 }
impl Song {
    fn open(url: &str) -> Result<(Song, Block), Error> {
        let source = MediaSourceStream::new(Box::new(Remote::open(url)?), Default::default());
        let format = symphonia::default::get_probe().format(&Hint::new(), source, &FormatOptions::default(), &MetadataOptions::default())?.format;
        let track = format.tracks().iter().find(|t| t.codec_params.codec != CODEC_TYPE_NULL && t.codec_params.time_base.is_some()).ok_or(Error::Unsupported("no sound in it"))?;
        let p = track.codec_params.clone();
        let decoder = if p.codec == CODEC_TYPE_OPUS {
            if p.channels.is_some_and(|c| c.count() > 2) { return Err(Error::Unsupported("Opus with more than two channels")); }
            Codec::Opus(Box::new(OpusDecoder::new(48000, 2).map_err(|_| Error::Unsupported("no Opus decoder"))?))
        } else { Codec::Other(symphonia::default::get_codecs().make(&p, &DecoderOptions::default())?) };
        let base = p.time_base.ok_or(Error::Unsupported("no sound in it"))?;
        // Files can say 0, or another rate than what comes out: next() sets the right one.
        let rate = p.sample_rate.filter(|r| *r > 0).unwrap_or(base.denom / base.numer.max(1));
        let mut song = Song { track: track.id, base, format, decoder, rate, total: 0 };
        let first = song.next()?.ok_or(Error::Unsupported("no sound in it"))?;
        if song.rate < 8000 { return Err(Error::Unsupported("no usable sample rate")); }
        song.total = song.samples(p.n_frames.ok_or(Error::Unsupported("its length is not known"))?);
        Ok((song, first))
    }
    fn samples(&self, ts: u64) -> u64 { (u128::from(ts) * u128::from(self.base.numer) * u128::from(self.rate) / u128::from(self.base.denom.max(1))) as u64 }
    /// None at the end.
    fn next(&mut self) -> Result<Option<Block>, Error> {
        loop {
            let packet = match self.format.next_packet() {
                Ok(p) if p.track_id() == self.track => p,
                Ok(_) => continue,
                Err(Error::IoError(e)) if e.kind() == std::io::ErrorKind::UnexpectedEof => return Ok(None),
                Err(e) => return Err(e),
            };
            let decoder = match &mut self.decoder {
                Codec::Opus(d) => {
                    // 120 ms is the most that one packet can hold.
                    let mut b = vec![0f32; 5760 * 2];
                    let Ok(n) = d.decode_float(&packet.data, &mut b, false) else { continue };
                    return Ok(Some((packet.ts(), b[..n * 2].chunks_exact(2).map(|f| [f[0], f[1]]).collect())));
                }
                Codec::Other(d) => d,
            };
            let (rate, block) = match decoder.decode(&packet) {
                Ok(d) => {
                    let (rate, n) = (d.spec().rate, d.spec().channels.count().max(1));
                    let mut b = SampleBuffer::<f32>::new(d.capacity() as u64, *d.spec());
                    b.copy_interleaved_ref(d);
                    (rate, b.samples().chunks_exact(n).map(|f| [f[0], f[usize::from(n > 1)]]).collect::<Vec<_>>())
                }
                Err(Error::DecodeError(_)) => continue,
                Err(e) => return Err(e),
            };
            if rate > 0 { self.rate = rate; }
            return Ok(Some((self.samples(packet.ts()), block)));
        }
    }
}

struct Known { port: u16, count: u64, urls: Vec<(u64, String)> }
static KNOWN: OnceLock<Mutex<Known>> = OnceLock::new();

/// The address for the console's player. Older ones stop working after a few more.
pub fn address(url: &str) -> Option<String> {
    let known = KNOWN.get_or_init(|| {
        let port = TcpListener::bind(("127.0.0.1", 0)).and_then(|l| {
            let port = l.local_addr()?.port();
            std::thread::spawn(move || loop {
                match l.accept() { Ok((s, _)) => { std::thread::spawn(move || if let Err(e) = serve(s) { crate::log(&format!("a song: {e}")); }); } Err(_) => crate::nap(200) }
            });
            Ok(port)
        }).unwrap_or(0);
        Mutex::new(Known { port, count: 0, urls: vec![] })
    });
    let mut k = known.lock().ok()?;
    if k.port == 0 { return None; }
    k.count += 1;
    let n = k.count;
    k.urls.push((n, url.into()));
    if k.urls.len() > 4 { k.urls.remove(0); }
    Some(format!("http://127.0.0.1:{}/{n}.wav", k.port))
}

fn serve(mut s: TcpStream) -> Result<(), String> {
    let mut q = Vec::new();
    let mut b = [0u8; 2048];
    while !q.windows(4).any(|w| w == b"\r\n\r\n") && q.len() < 8192 { match s.read(&mut b) { Ok(n) if n > 0 => q.extend_from_slice(&b[..n]), _ => return Ok(()) } }
    let q = String::from_utf8_lossy(&q).to_ascii_lowercase();
    let digits = |t: &str| t.chars().take_while(char::is_ascii_digit).collect::<String>().parse::<u64>().unwrap_or(0);
    let number = digits(q.split('/').nth(1).unwrap_or(""));
    let url = KNOWN.get().and_then(|k| k.lock().ok()?.urls.iter().find(|u| u.0 == number).map(|u| u.1.clone()));
    let opened = url.as_deref().ok_or_else(|| "an old address".to_owned()).and_then(|u| Song::open(u).map_err(|e| e.to_string()));
    let (mut song, first_block) = match opened { Ok(o) => o, Err(e) => { let _ = s.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"); return Err(e); } };

    let by = if song.rate > 96000 { 4 } else if song.rate > 48000 { 2 } else { 1u32 };
    let (rate, step) = (song.rate / by, u64::from(by));
    // Always stereo.
    let data = (song.total.div_ceil(step) * 4).min(0xFFFF_FF00);
    let size = data + 44;
    let range = q.split("\r\nrange: bytes=").nth(1).map(digits);
    let first = range.unwrap_or(0);
    if first >= size { let _ = s.write_all(format!("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{size}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").as_bytes()); return Ok(()); }
    let kind = if range.is_some() { format!("206 Partial Content\r\nContent-Range: bytes {first}-{}/{size}", size - 1) } else { "200 OK".into() };
    let mut out = format!("HTTP/1.1 {kind}\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", size - first).into_bytes();
    if q.starts_with("head ") { let _ = s.write_all(&out); return Ok(()); }
    let mut head = b"RIFF".to_vec();
    head.extend((data as u32 + 36).to_le_bytes());
    head.extend(b"WAVEfmt \x10\0\0\0\x01\0\x02\0");
    head.extend(rate.to_le_bytes());
    head.extend((rate * 4).to_le_bytes());
    head.extend(b"\x04\0\x10\0data");
    head.extend((data as u32).to_le_bytes());
    if first < 44 { out.extend(&head[first as usize..]); }
    if s.write_all(&out).is_err() { return Ok(()); }
    out.clear();

    let skip = first.saturating_sub(44);
    let mut left = data - skip;
    let mut next = skip / 4 * step; // the sample that has to come next
    let mut odd = (skip % 4) as usize;
    let mut block = Some(first_block);
    if next > 0 {
        // A little early: AAC needs the packet before to sound right, Opus the last third of a second.
        let (early, r) = (next.saturating_sub(16384), u64::from(song.rate));
        let to = SeekTo::Time { time: Time::new(early / r, (early % r) as f64 / r as f64), track_id: Some(song.track) };
        if song.format.seek(SeekMode::Accurate, to).is_ok() { match &mut song.decoder { Codec::Opus(d) => d.reset(), Codec::Other(d) => d.reset() } block = None; }
    }
    let mut filter = [Halve::new(by as usize), Halve::new(by as usize)];
    let mut put = |f: [f32; 2], out: &mut Vec<u8>| for (h, v) in filter.iter_mut().zip(f) { if let Some(v) = h.put(v) { out.extend(v.to_le_bytes()); } };
    while left > 0 {
        let (from, sound) = match block.take().map_or_else(|| song.next(), |b| Ok(Some(b))) { Ok(Some(b)) => b, Ok(None) => break, Err(e) => return Err(e.to_string()) };
        let count = sound.len() as u64;
        if from + count <= next { continue; }
        // A hole becomes silence, so that the time stays right.
        for _ in next..from.min(song.total) { put([0.0; 2], &mut out); }
        for f in &sound[next.saturating_sub(from) as usize..] { put(*f, &mut out); }
        next = from + count;
        if odd > 0 && out.len() >= odd { out.drain(..odd); odd = 0; }
        out.truncate((out.len() as u64).min(left) as usize);
        if s.write_all(&out).is_err() { return Ok(()); }
        left -= out.len() as u64;
        out.clear();
    }
    out.resize(65536, 0);
    while left > 0 { let n = left.min(65536); if s.write_all(&out[..n as usize]).is_err() { break; } left -= n; }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    /// A phone with one file; `jumps`: whether it understands Range.
    fn phone(file: Vec<u8>, jumps: bool) -> String {
        let l = TcpListener::bind("127.0.0.1:0").unwrap();
        let at = l.local_addr().unwrap();
        std::thread::spawn(move || for s in l.incoming() {
            let (mut s, file) = (s.unwrap(), file.clone());
            std::thread::spawn(move || {
                let mut b = [0; 2048];
                let n = s.read(&mut b).unwrap();
                let q = String::from_utf8_lossy(&b[..n]).into_owned();
                let from: usize = q.split("bytes=").nth(1).and_then(|r| r.split('-').next()?.parse().ok()).unwrap_or(0);
                let head = if jumps { format!("HTTP/1.1 206 Partial Content\r\nContent-Range: bytes {from}-{}/{}\r\n", file.len() - 1, file.len()) } else { "HTTP/1.1 200 OK\r\n".into() };
                let body = &file[if jumps { from } else { 0 }..];
                let _ = s.write_all(format!("{head}Content-Length: {}\r\n\r\n", body.len()).as_bytes()).and_then(|()| s.write_all(body));
            });
        });
        format!("http://{at}/song.m4a?x=1")
    }
    fn get(address: &str, range: Option<u64>) -> (String, Vec<u8>) {
        let (host, path) = address[7..].split_once('/').unwrap();
        let mut s = TcpStream::connect(host).unwrap();
        s.write_all(format!("GET /{path} HTTP/1.1\r\n{}\r\n", range.map_or(String::new(), |r| format!("Range: bytes={r}-\r\n"))).as_bytes()).unwrap();
        let mut all = Vec::new();
        s.read_to_end(&mut all).unwrap();
        let end = all.windows(4).position(|w| w == b"\r\n\r\n").expect("an answer") + 4;
        (String::from_utf8_lossy(&all[..end]).into_owned(), all[end..].to_vec())
    }
    fn left(b: &[u8]) -> Vec<i32> { b.chunks_exact(4).map(|f| i32::from(i16::from_le_bytes([f[0], f[1]]))).collect() }
    fn check(file: Vec<u8>, jumps: bool, seconds: f64, tones: bool, most: i32) {
        let url = address(&phone(file, jumps)).unwrap();
        let (head, whole) = get(&url, None);
        assert!(head.starts_with("HTTP/1.1 200") && head.contains(&format!("Content-Length: {}", whole.len())), "{head}");
        let rate = u32::from_le_bytes(whole[24..28].try_into().unwrap());
        assert!(whole.starts_with(b"RIFF") && (rate == 44100 || rate == 48000));
        let sound = left(&whole[44..]);
        let long = sound.len() as f64 / f64::from(rate);
        assert!((long - seconds).abs() < 0.15, "{long} s");
        // 440 Hz in the first half, 1000 Hz in the second.
        if tones { for (at, hz) in [(0.25, 440.0), (0.75, 1000.0)] {
            let from = (sound.len() as f64 * at) as usize;
            let part = &sound[from..from + rate as usize];
            let ups = part.windows(2).filter(|w| w[0] < 0 && w[1] >= 0).count() as f64;
            let peak = *part.iter().max().unwrap();
            assert!((ups - hz).abs() <= 2.0 && (peak - 12000).abs() < if most > 2 { 3000 } else { 400 }, "{ups} Hz, {peak}");
        } }
        for at in [20, 46, whole.len() as u64 / 3 + 1, whole.len() as u64 - 50_000] {
            let (head, part) = get(&url, Some(at));
            assert!(head.starts_with("HTTP/1.1 206") && part.len() as u64 == whole.len() as u64 - at, "{head}");
            // The low pass starts empty after a jump, so its first moment differs.
            let skip = (4 - (at.max(44) - 44) as usize % 4) % 4 + 44usize.saturating_sub(at as usize) + if rate == 48000 { 400 } else { 0 };
            let far = left(&part[skip..]).iter().zip(left(&whole[at as usize + skip..])).map(|(a, b)| (a - b).abs()).max().unwrap();
            assert!(far <= most, "from {at}: {far}");
        }
        assert!(get(&url, Some(whole.len() as u64)).0.starts_with("HTTP/1.1 416"));
    }
    #[test]
    fn an_m4a_becomes_a_wav() { for jumps in [true, false] { check(include_bytes!("../tests-data/tone.m4a").to_vec(), jumps, 12.0, true, 2); } }
    /// Opus guesses each packet from the ones before, so the numbers after a jump differ a little.
    #[test]
    fn an_opus_becomes_a_wav() {
        for jumps in [true, false] { check(include_bytes!("../tests-data/tone.opus").to_vec(), jumps, 12.0, true, 20); }
        check(include_bytes!("../tests-data/mono.opus").to_vec(), true, 12.0, true, 20);
    }
    /// Bigger files, not in the repo: QUINT_M4A is a folder with alac.m4a (44.1 kHz, 12 s), alac96.m4a (6 s) and vorbis.ogg.
    #[test]
    #[ignore]
    fn lossless_and_vorbis() {
        let read = |f: &str| std::fs::read(format!("{}/{f}", std::env::var("QUINT_M4A").unwrap())).unwrap();
        for (f, s) in [("alac.m4a", 12.0), ("alac96.m4a", 6.0)] { check(read(f), true, s, true, 2); }
        let url = address(&phone(read("vorbis.ogg"), true)).unwrap();
        let (head, whole) = get(&url, None);
        assert!(head.starts_with("HTTP/1.1 200") && whole.len() > 20_000 && left(&whole[44..]).iter().any(|v| v.abs() > 500), "{head}");
        let (_, part) = get(&url, Some(whole.len() as u64 / 8 * 4));
        assert!(left(&part).iter().zip(left(&whole[whole.len() / 8 * 4..])).all(|(a, b)| (a - b).abs() <= 2));
    }
    #[test]
    fn what_is_no_m4a_is_refused() { assert!(get(&address(&phone(vec![7; 100_000], true)).unwrap(), None).0.starts_with("HTTP/1.1 404")); }
}
