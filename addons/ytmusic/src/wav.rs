// SPDX-License-Identifier: GPL-3.0-or-later
//! Serves `/<video>.wav` on 127.0.0.1: YouTube's AAC, decoded while it plays. A place in the WAV is a
//! sample, so jumping works.
use crate::net::{self, Sound};
use std::io::{Read, Seek, SeekFrom, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::{Arc, Mutex};
use std::time::Instant;
use symphonia::core::{audio::SampleBuffer, codecs::{Decoder, DecoderOptions, CODEC_TYPE_NULL}, errors::Error, formats::{FormatOptions, FormatReader, SeekMode, SeekTo}, io::{MediaSource, MediaSourceStream}, meta::MetadataOptions, probe::Hint, units::Time};

/// The sound file, read in pieces. The last pieces are kept, as the head is read again after a jump.
struct Remote { sound: Arc<Sound>, at: u64, kept: Vec<(u64, Arc<Vec<u8>>)>, shared: Arc<Mutex<Option<Arc<Vec<u8>>>>> }
impl Read for Remote {
    fn read(&mut self, out: &mut [u8]) -> std::io::Result<usize> {
        if self.at >= self.sound.size || out.is_empty() { return Ok(0); }
        let hit = self.kept.iter().find(|(from, d)| *from <= self.at && self.at < from + d.len() as u64).cloned();
        let (from, data) = match hit {
            Some(h) => h,
            None => {
                let head = if self.at < 1_000_000 { self.shared.lock().unwrap().clone() } else { None };
                let from = if self.at < 1_000_000 { 0 } else { self.at };
                let data = match head { Some(d) => d, None => Arc::new(net::piece(&self.sound, from).map_err(std::io::Error::other)?) };
                if from == 0 { *self.shared.lock().unwrap() = Some(data.clone()); }
                if self.kept.len() > 2 { self.kept.remove(0); }
                self.kept.push((from, data.clone()));
                (from, data)
            }
        };
        let i = (self.at - from) as usize;
        let n = out.len().min(data.len() - i);
        out[..n].copy_from_slice(&data[i..i + n]);
        self.at += n as u64;
        Ok(n)
    }
}
impl Seek for Remote {
    fn seek(&mut self, to: SeekFrom) -> std::io::Result<u64> {
        self.at = match to { SeekFrom::Start(n) => n, SeekFrom::End(d) => self.sound.size.saturating_add_signed(d), SeekFrom::Current(d) => self.at.saturating_add_signed(d) };
        Ok(self.at)
    }
}
impl MediaSource for Remote { fn is_seekable(&self) -> bool { true } fn byte_len(&self) -> Option<u64> { Some(self.sound.size) } }

struct Open { format: Box<dyn FormatReader>, decoder: Box<dyn Decoder>, track: u32, rate: u32 }
fn open(remote: Remote) -> Result<Open, Error> {
    let mut hint = Hint::new();
    hint.with_extension("m4a");
    let source = MediaSourceStream::new(Box::new(remote), Default::default());
    let format = symphonia::default::get_probe().format(&hint, source, &FormatOptions::default(), &MetadataOptions::default())?.format;
    let track = format.tracks().iter().find(|t| t.codec_params.codec != CODEC_TYPE_NULL).ok_or(Error::Unsupported("no sound"))?;
    let decoder = symphonia::default::get_codecs().make(&track.codec_params, &DecoderOptions::default())?;
    let (id, rate) = (track.id, track.codec_params.sample_rate.unwrap_or(44100));
    Ok(Open { format, decoder, track: id, rate })
}

struct Known { video: String, sound: Arc<Sound>, head: Arc<Mutex<Option<Arc<Vec<u8>>>>>, since: Instant }
#[derive(Default)]
pub struct Server { known: Mutex<Vec<Arc<Known>>> }

impl Server {
    /// The port, or 0.
    pub fn start() -> u16 {
        let Ok(listener) = TcpListener::bind(("127.0.0.1", 0)) else { return 0 };
        let port = listener.local_addr().map_or(0, |a| a.port());
        let me = Arc::new(Server::default());
        std::thread::spawn(move || loop {
            match listener.accept() {
                Ok((s, _)) => { let me = me.clone(); std::thread::spawn(move || if let Err(e) = me.serve(s) { crate::log(&e); }); }
                Err(_) => crate::nap(200),
            }
        });
        port
    }
    fn find(&self, video: &str) -> Result<Arc<Known>, String> {
        if let Some(k) = self.known.lock().unwrap().iter().find(|k| k.video == video && k.since.elapsed().as_secs() < 3 * 3600) { return Ok(k.clone()); }
        let k = Arc::new(Known { video: video.into(), sound: Arc::new(net::sound(video)?), head: Arc::default(), since: Instant::now() });
        let mut all = self.known.lock().unwrap();
        all.retain(|o| o.video != video);
        while all.len() > 3 { all.remove(0); }
        all.push(k.clone());
        Ok(k)
    }
    fn serve(&self, mut s: TcpStream) -> Result<(), String> {
        let mut q = Vec::new();
        let mut b = [0u8; 2048];
        while !q.windows(4).any(|w| w == b"\r\n\r\n") && q.len() < 8192 { match s.read(&mut b) { Ok(n) if n > 0 => q.extend_from_slice(&b[..n]), _ => return Ok(()) } }
        let q = String::from_utf8_lossy(&q).into_owned();
        let video: String = q.split('/').nth(1).unwrap_or("").chars().take_while(|c| c.is_ascii_alphanumeric() || *c == '-' || *c == '_').take(20).collect();
        let no = |s: &mut TcpStream, e: String| { let _ = s.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"); Err(format!("{video}: {e}")) };
        let known = match self.find(&video) { Ok(k) => k, Err(e) => return no(&mut s, e) };
        let remote = || Remote { sound: known.sound.clone(), at: 0, kept: vec![], shared: known.head.clone() };
        let mut o = match open(remote()) { Ok(o) => o, Err(e) => return no(&mut s, e.to_string()) };
        let rate = u64::from(o.rate);
        // Always stereo.
        let data = (known.sound.ms * rate / 1000 * 4).min(0xFFFF_FF00);
        let size = data + 44;
        let low = q.to_ascii_lowercase();
        let range = low.split("\r\nrange: bytes=").nth(1).map(|r| r.chars().take_while(char::is_ascii_digit).collect::<String>().parse::<u64>().unwrap_or(0));
        let first = range.unwrap_or(0);
        if first >= size { let _ = s.write_all(format!("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{size}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").as_bytes()); return Ok(()); }
        let kind = if range.is_some() { format!("206 Partial Content\r\nContent-Range: bytes {first}-{}/{size}", size - 1) } else { "200 OK".into() };
        let mut out = format!("HTTP/1.1 {kind}\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", size - first).into_bytes();
        if low.starts_with("head ") { let _ = s.write_all(&out); return Ok(()); }
        let mut head = b"RIFF".to_vec();
        head.extend((data as u32 + 36).to_le_bytes());
        head.extend(b"WAVEfmt \x10\0\0\0\x01\0\x02\0");
        head.extend(o.rate.to_le_bytes());
        head.extend((o.rate * 4).to_le_bytes());
        head.extend(b"\x04\0\x10\0data");
        head.extend((data as u32).to_le_bytes());
        if first < 44 { out.extend(&head[first as usize..]); }
        if s.write_all(&out).is_err() { return Ok(()); }
        out.clear();
        let skip = first.saturating_sub(44);
        let mut left = data - skip;
        let target = skip / 4;
        let mut next = target;      // the sample that has to come next
        let mut odd = (skip % 4) as usize;
        if target > 0 {
            // One packet early: AAC needs the packet before to sound right.
            let early = target.saturating_sub(2048);
            let to = SeekTo::Time { time: Time::new(early / rate, (early % rate) as f64 / rate as f64), track_id: Some(o.track) };
            if o.format.seek(SeekMode::Accurate, to).is_err() { o = open(remote()).map_err(|e| e.to_string())?; }
            o.decoder.reset();
        }
        let mut problem = None;
        while left > 0 {
            let packet = match o.format.next_packet() {
                Ok(p) if p.track_id() == o.track => p,
                Ok(_) => continue,
                Err(Error::IoError(e)) if e.kind() == std::io::ErrorKind::UnexpectedEof => break,
                Err(e) => { problem = Some(e.to_string()); break; }
            };
            let from = packet.ts();
            let pcm = match o.decoder.decode(&packet) {
                Ok(d) => { let n = d.spec().channels.count(); let mut b = SampleBuffer::<i16>::new(d.capacity() as u64, *d.spec()); b.copy_interleaved_ref(d); (n, b) }
                Err(Error::DecodeError(_)) => continue,
                Err(e) => { problem = Some(e.to_string()); break; }
            };
            let (channels, samples) = (pcm.0.max(1), pcm.1.samples());
            let count = (samples.len() / channels) as u64;
            if from + count <= next { continue; }
            // A hole becomes silence, so that the time stays right.
            if from > next { out.resize(out.len() + ((from - next) * 4).min(left) as usize, 0); }
            let start = next.saturating_sub(from);
            for f in samples[start as usize * channels..].chunks_exact(channels) { out.extend(f[0].to_le_bytes()); out.extend(f[if channels > 1 { 1 } else { 0 }].to_le_bytes()); }
            next = from + count;
            if odd > 0 { out.drain(..odd); odd = 0; }
            out.truncate((out.len() as u64).min(left) as usize);
            if s.write_all(&out).is_err() { return Ok(()); }
            left -= out.len() as u64;
            out.clear();
        }
        // The announced length is a little longer than the sound; a broken download ends the answer instead.
        if let Some(e) = problem { return Err(format!("{video}: {e}")); }
        out.resize(65536, 0);
        while left > 0 { let n = left.min(65536); if s.write_all(&out[..n as usize]).is_err() { break; } left -= n; }
        Ok(())
    }
}
