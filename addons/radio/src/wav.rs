// SPDX-License-Identifier: GPL-3.0-or-later
//! Serves `/<station>.wav` on 127.0.0.1: the station's MP3 or AAC, decoded, as a WAV of about three hours. The
//! console's player cannot play AAC and wants to know a length. What it hears is always "now", from any place.
use crate::stream;
use std::io::{Read, Write};
use std::net::{IpAddr, TcpListener, TcpStream};
use symphonia::core::{audio::SampleBuffer, codecs::{DecoderOptions, CODEC_TYPE_NULL}, errors::Error, formats::FormatOptions, io::{MediaSourceStream, ReadOnlySource}, meta::MetadataOptions, probe::Hint};

const DATA: u64 = 0x7FFF_FF00;
const TRIES: u32 = 4;

/// Straight lines between the samples; only for the few stations that are not at 44.1 or 48 kHz.
pub struct Resampler { step: f64, at: f64, last: [i16; 2] }
impl Resampler {
    pub fn new(from: u32, to: u32) -> Self { Self { step: f64::from(from) / f64::from(to), at: 0.0, last: [0, 0] } }
    pub fn push(&mut self, frames: &[[i16; 2]], out: &mut Vec<u8>) {
        // `at` counts from the last frame of the block before.
        while let Some(b) = frames.get(self.at as usize) {
            let i = self.at as usize;
            let a = if i == 0 { &self.last } else { &frames[i - 1] };
            let part = self.at.fract();
            for c in 0..2 { out.extend(((f64::from(a[c]) + (f64::from(b[c]) - f64::from(a[c])) * part) as i16).to_le_bytes()); }
            self.at += self.step;
        }
        self.at -= frames.len() as f64;
        if let Some(l) = frames.last() { self.last = *l; }
    }
}

pub struct Source { pub url: String, pub told: fn(&str, String), pub allowed: fn(&IpAddr) -> bool }

/// Plays one connection to the station. `give` gets the rate and the sound; false: nobody listens any more.
fn listen(id: &str, s: &Source, give: &mut dyn FnMut(u32, &[[i16; 2]]) -> bool) -> Result<bool, String> {
    let (name, told) = (id.to_owned(), s.told);
    let station = stream::open(&s.url, s.allowed, Box::new(move |t| told(&name, t)))?;
    let mut hint = Hint::new();
    if station.kind.contains("aac") { hint.with_extension("aac"); } else { hint.with_extension("mp3"); }
    let from = MediaSourceStream::new(Box::new(ReadOnlySource::new(station.sound)), Default::default());
    let text = |e: Error| e.to_string();
    let mut format = symphonia::default::get_probe().format(&hint, from, &FormatOptions::default(), &MetadataOptions::default()).map_err(text)?.format;
    let track = format.tracks().iter().find(|t| t.codec_params.codec != CODEC_TYPE_NULL).ok_or("no sound")?;
    let (track, params) = (track.id, track.codec_params.clone());
    let mut decoder = symphonia::default::get_codecs().make(&params, &DecoderOptions::default()).map_err(text)?;
    let mut bad = 0;
    loop {
        let packet = match format.next_packet() {
            Ok(p) if p.track_id() == track => p,
            Ok(_) => continue,
            Err(Error::ResetRequired) => return Ok(true),
            Err(e) => return Err(e.to_string()),
        };
        let d = match decoder.decode(&packet) {
            Ok(d) => d,
            Err(Error::DecodeError(e)) => { bad += 1; if bad > 200 { return Err(e.into()); } continue; }
            Err(e) => return Err(e.to_string()),
        };
        bad = 0;
        let (n, rate) = (d.spec().channels.count().max(1), d.spec().rate);
        let mut b = SampleBuffer::<i16>::new(d.capacity() as u64, *d.spec());
        b.copy_interleaved_ref(d);
        let frames: Vec<[i16; 2]> = b.samples().chunks_exact(n).map(|f| [f[0], f[usize::from(n > 1)]]).collect();
        if !give(rate, &frames) { return Ok(false); }
    }
}

pub fn start(find: fn(&str) -> Option<Source>) -> u16 {
    let Ok(listener) = TcpListener::bind(("127.0.0.1", 0)) else { return 0 };
    let port = listener.local_addr().map_or(0, |a| a.port());
    std::thread::spawn(move || loop {
        match listener.accept() { Ok((s, _)) => { std::thread::spawn(move || serve(s, find)); } Err(_) => crate::nap(200) }
    });
    port
}

fn serve(mut s: TcpStream, find: fn(&str) -> Option<Source>) {
    let mut q = Vec::new();
    let mut b = [0u8; 2048];
    while !q.windows(4).any(|w| w == b"\r\n\r\n") && q.len() < 8192 { match s.read(&mut b) { Ok(n) if n > 0 => q.extend_from_slice(&b[..n]), _ => return } }
    let q = String::from_utf8_lossy(&q).to_ascii_lowercase();
    let id: String = q.split('/').nth(1).unwrap_or("").chars().take_while(|c| c.is_ascii_alphanumeric() || *c == '-').take(64).collect();
    let no = |s: &mut TcpStream| { let _ = s.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"); };
    let Some(source) = find(&id) else { return no(&mut s) };
    let size = DATA + 44;
    let range = q.split("\r\nrange: bytes=").nth(1).map(|r| r.chars().take_while(char::is_ascii_digit).collect::<String>().parse::<u64>().unwrap_or(0));
    let first = range.unwrap_or(0);
    if first >= size { let _ = s.write_all(format!("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{size}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").as_bytes()); return; }
    let mut left = size - first;
    let mut begun: Option<(u32, Option<Resampler>, u32)> = None;  // our rate, how to get there, theirs
    let mut give = |rate: u32, frames: &[[i16; 2]]| {
        let mut out = Vec::with_capacity(frames.len() * 4 + 512);
        if begun.is_none() {
            let ours = if rate == 44100 || rate == 48000 { rate } else { 48000 };
            begun = Some((ours, None, ours));
            let kind = if range.is_some() { format!("206 Partial Content\r\nContent-Range: bytes {first}-{}/{size}", size - 1) } else { "200 OK".into() };
            out.extend(format!("HTTP/1.1 {kind}\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\nContent-Length: {left}\r\nConnection: close\r\n\r\n").bytes());
            if q.starts_with("head ") { let _ = s.write_all(&out); return false; }
            let mut head = b"RIFF".to_vec();
            head.extend((DATA as u32 + 36).to_le_bytes());
            head.extend(b"WAVEfmt \x10\0\0\0\x01\0\x02\0");
            head.extend(ours.to_le_bytes());
            head.extend((ours * 4).to_le_bytes());
            head.extend(b"\x04\0\x10\0data");
            head.extend((DATA as u32).to_le_bytes());
            // From a place inside a sample: the rest of that sample is silence.
            let rest = if first < 44 { head[first as usize..].to_vec() } else { vec![0; ((4 - (first - 44) % 4) % 4) as usize] };
            left -= rest.len() as u64;
            out.extend(rest);
        }
        let (ours, how, theirs) = begun.as_mut().expect("set above");
        if *theirs != rate { *theirs = rate; *how = (rate != *ours).then(|| Resampler::new(rate, *ours)); }
        let from = out.len();
        match how { Some(r) => r.push(frames, &mut out), None => for f in frames { out.extend(f[0].to_le_bytes()); out.extend(f[1].to_le_bytes()); } }
        if (out.len() - from) as u64 > left { out.truncate(from + left as usize); }
        left -= (out.len() - from) as u64;
        s.write_all(&out).is_ok() && left > 0
    };
    // Stations break off now and then: go on with the same answer.
    let mut tries = 0;
    let mut heard = false;
    while tries < TRIES {
        let began = std::time::Instant::now();
        match listen(&id, &source, &mut |rate, frames| { heard = true; give(rate, frames) }) {
            Ok(false) => return,
            Ok(true) => {}
            Err(e) => crate::log(&format!("{id}: {e}")),
        }
        if !heard && tries + 1 >= 2 { break; }
        tries = if began.elapsed().as_secs() > 60 { 0 } else { tries + 1 };
        crate::nap(700);
    }
    if !heard { no(&mut s); }
}
