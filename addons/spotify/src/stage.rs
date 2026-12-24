// SPDX-License-Identifier: GPL-3.0-or-later
//! The sound on its way from librespot to the PS5's player. Every song (or its rest after a jump) is a
//! part of its own, served on 127.0.0.1 as a WAV that grows while librespot decodes.
use crate::core::nap;
use librespot::metadata::audio::{AudioItem, UniqueFields};
use librespot::playback::{audio_backend::{Sink, SinkError, SinkResult}, convert::Converter, decoder::AudioPacket, player::{PlayerEvent, PlayerEventChannel}};
use std::collections::VecDeque;
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::{Arc, Condvar, Mutex};
use std::time::Instant;
use tokio::sync::mpsc::UnboundedSender;

/// So much is decoded ahead of what is heard. librespot (and the phone) is this much early.
const LEAD_MS: i64 = 6000;
/// Bytes of a part that are kept, for a player that asks again. A long podcast is not kept whole.
const KEEP: usize = 96 << 20;
const RATE: u64 = 44100;

#[derive(Clone, Default, Debug, PartialEq)]
pub struct Track { pub uri: String, pub title: String, pub artists: Vec<String>, pub album: String, pub cover: String, pub duration_ms: u32 }

pub fn track_of(item: &AudioItem) -> Track {
    let (artists, album) = match &item.unique_fields {
        UniqueFields::Track { artists, album, .. } => (artists.0.iter().map(|a| a.name.clone()).collect(), album.clone()),
        UniqueFields::Local { artists, album, .. } => (artists.iter().cloned().collect(), album.clone().unwrap_or_default()),
        UniqueFields::Episode { show_name, .. } => (vec![show_name.clone()], show_name.clone()),
    };
    let cover = item.covers.iter().min_by_key(|c| (c.width - 640).abs()).map(|c| c.url.clone()).unwrap_or_default();
    Track { uri: item.uri.clone(), title: item.name.clone(), artists, album, cover, duration_ms: item.duration_ms }
}

#[derive(Default)]
struct Data { first: u64, bytes: VecDeque<u8>, done: bool, dropped: bool }
impl Data { fn end(&self) -> u64 { self.first + self.bytes.len() as u64 } }

pub struct Part { pub id: u32, pub track: Track, pub start_ms: u32, pub request: u64, data: Mutex<Data>, more: Condvar }
impl Part {
    pub fn done(&self) -> bool { self.data.lock().unwrap().done }
    pub fn drop_it(&self) { self.data.lock().unwrap().dropped = true; self.more.notify_all(); }
    pub fn finish(&self) { self.data.lock().unwrap().done = true; self.more.notify_all(); }
    fn size(&self) -> u64 { u64::from(self.track.duration_ms.saturating_sub(self.start_ms)).max(100) * RATE / 1000 * 4 }
}

/// What is heard: the part, its position and since when it moves.
struct Heard { part: u32, ms: i64, moving: Option<Instant> }
pub struct Stage { port: u16, parts: Mutex<Vec<Arc<Part>>>, heard: Mutex<Heard>, news: UnboundedSender<Arc<Part>> }

impl Stage {
    pub fn start(news: UnboundedSender<Arc<Part>>) -> std::io::Result<Arc<Self>> {
        let listener = TcpListener::bind(("127.0.0.1", 0))?;
        let stage = Arc::new(Stage { port: listener.local_addr()?.port(), parts: Mutex::default(), heard: Mutex::new(Heard { part: 0, ms: 0, moving: None }), news });
        let mine = stage.clone();
        std::thread::spawn(move || loop {
            match listener.accept() {
                Ok((s, _)) => { let mine = mine.clone(); std::thread::spawn(move || { let _ = mine.serve(s); }); }
                Err(_) => nap(200),
            }
        });
        Ok(stage)
    }
    pub fn url(&self, part: &Part) -> String { format!("http://127.0.0.1:{}/{}.wav", self.port, part.id) }
    pub fn hear(&self, part: u32, ms: i64, moving: bool) { *self.heard.lock().unwrap() = Heard { part, ms, moving: moving.then(Instant::now) }; }
    /// The part of this play request got all of its sound.
    pub fn finish(&self, request: u64) { for p in self.parts.lock().unwrap().iter().filter(|p| p.request == request) { p.finish(); } }

    fn begin(&self, track: Track, start_ms: u32, request: u64) -> Arc<Part> {
        let mut parts = self.parts.lock().unwrap();
        let part = Arc::new(Part { id: parts.last().map_or(1, |p| p.id + 1), track, start_ms, request, data: Mutex::default(), more: Condvar::new() });
        parts.push(part.clone());
        // The one before may still be heard.
        while parts.len() > 3 { parts.remove(0).drop_it(); }
        let _ = self.news.send(part.clone());
        part
    }
    fn add(&self, part: &Part, pcm: &[i16]) {
        let end = {
            let mut d = part.data.lock().unwrap();
            if d.dropped { return; }
            d.bytes.extend(pcm.iter().flat_map(|s| s.to_le_bytes()));
            if d.bytes.len() > KEEP { let extra = d.bytes.len() - KEEP; d.bytes.drain(..extra); d.first += extra as u64; }
            d.end()
        };
        part.more.notify_all();
        // Wait for room, but never long: librespot's thread also has to take commands.
        for _ in 0..5 {
            let heard = { let h = self.heard.lock().unwrap(); if h.part == part.id { h.ms + h.moving.map_or(0, |t| t.elapsed().as_millis() as i64) } else { 0 } };
            if (end / 4 * 1000 / RATE) as i64 - heard < LEAD_MS { break; }
            nap(20);
        }
    }

    fn serve(&self, mut s: TcpStream) -> std::io::Result<()> {
        let mut q = Vec::new();
        let mut b = [0u8; 2048];
        while !q.windows(4).any(|w| w == b"\r\n\r\n") && q.len() < 8192 { let n = s.read(&mut b)?; if n == 0 { return Ok(()); } q.extend_from_slice(&b[..n]); }
        let q = String::from_utf8_lossy(&q).to_ascii_lowercase();
        let id: u32 = q.split('/').nth(1).and_then(|p| p.split('.').next()).and_then(|n| n.parse().ok()).unwrap_or(0);
        let part = self.parts.lock().unwrap().iter().find(|p| p.id == id).cloned();
        let Some(part) = part else { return s.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"); };
        let data = part.size();
        let size = data + 44;
        let range = q.split("\r\nrange: bytes=").nth(1).map(|r| r.chars().take_while(char::is_ascii_digit).collect::<String>().parse::<u64>().unwrap_or(0));
        let first = range.unwrap_or(0);
        if first >= size { return s.write_all(format!("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{size}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").as_bytes()); }
        let kind = if range.is_some() { format!("206 Partial Content\r\nContent-Range: bytes {first}-{}/{size}", size - 1) } else { "200 OK".into() };
        s.write_all(format!("HTTP/1.1 {kind}\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", size - first).as_bytes())?;
        if q.starts_with("head ") { return Ok(()); }
        let mut head = Vec::with_capacity(44);
        head.extend_from_slice(b"RIFF");
        head.extend_from_slice(&(data as u32 + 36).to_le_bytes());
        head.extend_from_slice(b"WAVEfmt \x10\0\0\0\x01\0\x02\0");
        head.extend_from_slice(&(RATE as u32).to_le_bytes());
        head.extend_from_slice(&(RATE as u32 * 4).to_le_bytes());
        head.extend_from_slice(b"\x04\0\x10\0data");
        head.extend_from_slice(&(data as u32).to_le_bytes());
        if first < 44 { s.write_all(&head[first as usize..])?; }
        let mut at = first.saturating_sub(44);
        let mut out = Vec::with_capacity(65536);
        while at < data {
            out.clear();
            {
                let mut d = part.data.lock().unwrap();
                while !d.dropped && !d.done && d.end() <= at { d = part.more.wait(d).unwrap(); }
                if d.dropped || at < d.first { return Ok(()); }
                let from = ((at - d.first) as usize).min(d.bytes.len());
                let n = 65536.min(d.bytes.len() - from).min((data - at) as usize);
                out.extend(d.bytes.range(from..from + n));
            }
            // Slightly shorter than announced: silence.
            if out.is_empty() { out.resize(65536.min((data - at) as usize), 0); }
            s.write_all(&out)?;
            at += out.len() as u64;
        }
        Ok(())
    }
}

/// Reads the player's events in the thread that writes, so every change falls exactly between two songs.
pub struct StageSink { pub stage: Arc<Stage>, pub events: Arc<Mutex<Option<PlayerEventChannel>>>, pub track: Option<Track>, pub fresh: bool, pub next: Option<(u32, u64)>, pub part: Option<Arc<Part>> }

impl Sink for StageSink {
    fn start(&mut self) -> SinkResult<()> { Ok(()) }
    fn stop(&mut self) -> SinkResult<()> { Ok(()) }
    fn write(&mut self, packet: AudioPacket, converter: &mut Converter) -> SinkResult<()> {
        if let Some(events) = self.events.lock().unwrap().as_mut() {
            while let Ok(event) = events.try_recv() {
                match event {
                    PlayerEvent::TrackChanged { audio_item } => { self.track = Some(track_of(&audio_item)); self.fresh = true; }
                    PlayerEvent::Playing { play_request_id, position_ms, .. } | PlayerEvent::Paused { play_request_id, position_ms, .. } if self.fresh => { self.fresh = false; self.next = Some((position_ms, play_request_id)); }
                    PlayerEvent::Seeked { play_request_id, position_ms, .. } => self.next = Some((position_ms, play_request_id)),
                    PlayerEvent::EndOfTrack { play_request_id, .. } => self.stage.finish(play_request_id),
                    _ => {}
                }
            }
        }
        let samples = packet.samples().map_err(|e| SinkError::OnWrite(e.to_string()))?;
        if samples.is_empty() { return Ok(()); }
        if let Some((ms, request)) = self.next.take() { self.part = Some(self.stage.begin(self.track.clone().unwrap_or_default(), ms, request)); }
        if let Some(part) = &self.part { self.stage.add(part, &converter.f64_to_s16(samples)); }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn get(stage: &Stage, part: &Part, range: &str) -> std::thread::JoinHandle<(String, Vec<u8>)> {
        let (port, id, range) = (stage.port, part.id, range.to_owned());
        std::thread::spawn(move || {
            let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
            s.write_all(format!("GET /{id}.wav HTTP/1.1\r\n{range}\r\n").as_bytes()).unwrap();
            let mut all = Vec::new();
            s.read_to_end(&mut all).unwrap();
            let end = all.windows(4).position(|w| w == b"\r\n\r\n").unwrap() + 4;
            (String::from_utf8_lossy(&all[..end]).into_owned(), all[end..].to_vec())
        })
    }
    #[test]
    fn a_growing_part_is_served_whole_and_from_a_place() {
        let (news, mut parts) = tokio::sync::mpsc::unbounded_channel();
        let stage = Stage::start(news).unwrap();
        let part = stage.begin(Track { duration_ms: 1000, ..Default::default() }, 0, 7);
        assert_eq!(parts.try_recv().unwrap().id, part.id);
        let whole = get(&stage, &part, "");
        let rest = get(&stage, &part, "Range: bytes=1044-\r\n");
        let pcm: Vec<i16> = (0..40000).map(|i| i as i16).collect();
        for block in pcm.chunks(1000) { stage.add(&part, block); }
        // 0.45 s of 1 s: the rest is silence once the song is done.
        stage.finish(7);
        let (head, body) = whole.join().unwrap();
        assert!(head.starts_with("HTTP/1.1 200 OK") && head.contains("Content-Length: 176444"));
        assert_eq!((body.len(), &body[..4], &body[40..44]), (176444, &b"RIFF"[..], &176400u32.to_le_bytes()[..]));
        assert_eq!(body[44..44 + 80000], pcm.iter().flat_map(|s| s.to_le_bytes()).collect::<Vec<u8>>());
        assert!(body[80044..].iter().all(|b| *b == 0));
        let (head, tail) = rest.join().unwrap();
        assert!(head.starts_with("HTTP/1.1 206") && head.contains("bytes 1044-176443/176444"));
        assert_eq!(tail, body[1044..]);
    }
    #[test]
    fn a_dropped_part_ends_its_listeners_and_writers_do_not_wait_long() {
        let (news, _parts) = tokio::sync::mpsc::unbounded_channel();
        let stage = Stage::start(news).unwrap();
        let part = stage.begin(Track { duration_ms: 600_000, ..Default::default() }, 0, 1);
        let listener = get(&stage, &part, "");
        stage.add(&part, &vec![0; 44100 * 2 * 7]);
        let began = Instant::now();
        stage.add(&part, &[0; 100]);
        assert!(began.elapsed().as_millis() < 1000);
        part.drop_it();
        assert!(listener.join().unwrap().1.len() < 10_000_000);
    }
}
