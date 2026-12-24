// SPDX-License-Identifier: GPL-3.0-or-later
//! Spotify for Quint: a port of librespot-ps5's Connect receiver (see NOTICE) to an addon. librespot
//! plays, whether the phone or the PS5's menu asks for it; the sound goes to the core as WAV (stage.rs).
//! Needs Spotify Premium.
pub mod core;
mod library;
mod login;
mod stage;

use crate::core::{Core, FromCore, ID};
use futures_util::StreamExt;
use library::List;
use librespot::connect::{ConnectConfig, LoadContextOptions, LoadRequest, LoadRequestOptions, NextTrack, Options, PlayingTrack, Spirc};
use librespot::core::{authentication::Credentials, config::{DeviceType, SessionConfig}, session::Session, Error};
use librespot::discovery::Discovery;
use librespot::playback::{config::{Bitrate, PlayerConfig}, mixer::{softmixer::SoftMixer, Mixer, MixerConfig}, player::{Player, PlayerEvent}};
use serde_json::{json, Value};
use stage::{track_of, Part, Stage, StageSink, Track};
use std::collections::{HashSet, VecDeque};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use tokio::sync::mpsc::{unbounded_channel, UnboundedSender};
use tokio::task::JoinHandle;

/// Fixed, as the console refuses connections to ports chosen by the system (librespot-ps5).
const PAIRING_PORT: u16 = 41801;
/// Lists whose songs are loaded, and queued songs that are shown.
const MAX_LISTS: usize = 80;
const MAX_QUEUE: usize = 100;
/// Spotify's DJ picks songs while it plays and takes no others.
const DJ: &str = "spotify:playlist:37i9dQZF1EYkqdzj48dyYq";
/// The address of a song from the id of a queue entry: a song that is there twice has "#q" and a number behind it.
fn plain(id: &str) -> &str { id.split("#q").next().unwrap_or(id) }

/// Results of work that ran beside the loop. Numbers tell late ones apart from current ones.
enum Own {
    Audio(u64, Value),
    Code(u64, String, String),
    LoggedIn(u64, Result<Credentials, String>),
    Connected(u64, Box<Result<Spirc, Error>>),
    Disconnected(u64),
    Lists(u64, Vec<List>),
    LibraryStatus(u64, String),
    Next(String, Vec<NextTrack>),
    Queue(u64, Vec<Value>),
}

enum End { Restart, Gone }

struct App {
    core: Core,
    stage: Arc<Stage>,
    own: UnboundedSender<Own>,
    store: login::Store,
    settings: String,
    name: String,          // in use
    own_name: String,      // from before Quint had a setting for it
    shared_name: bool,     // Quint has one
    quality: String,

    credentials: Option<Credentials>,
    status: String,
    code: Option<(String, String)>,
    login: Option<JoinHandle<()>>,
    login_no: u64,

    session: Option<Session>,
    spirc: Option<Spirc>,
    connection: u64,
    connecting: bool,
    retry: Duration,
    retry_at: tokio::time::Instant,

    registered: bool,
    active: bool,
    lists: Vec<List>,

    part: Option<Arc<Part>>,       // heard now
    waiting: VecDeque<Arc<Part>>,  // songs after it that already have sound
    stale: bool,                   // `part` is no longer wanted, the new one has no sound yet
    cut: bool,                     // the next load replaces what is heard
    opened: bool,                  // the core has `part` as its source
    epoch: u64,
    latest: Option<Track>,         // what librespot has loaded, up to some seconds before it is heard
    track: Option<Track>,          // what is shown
    after: Option<(Track, u32)>,   // shown, paused, when `part` ends
    over: bool,
    wanted: bool,
    base_ms: i64,
    moving: Option<Instant>,
    shuffle: bool,
    repeat: &'static str,

    context: String,
    next: Vec<NextTrack>,
    queue: Vec<Value>,
    queue_no: u64,
}

impl App {
    fn position(&self) -> i64 {
        let now = self.base_ms + self.moving.map_or(0, |t| t.elapsed().as_millis() as i64);
        self.track.as_ref().map_or(0, |t| now.clamp(0, i64::from(t.duration_ms)))
    }
    fn known(&self, request: u64) -> bool { self.part.iter().chain(&self.waiting).any(|p| p.request == request) }
    fn newest(&self) -> Option<&Arc<Part>> { self.waiting.back().or(self.part.as_ref()) }

    // ---- to the core

    fn show(&self) {
        if !self.active { return; }
        let mut j = json!({"state": "stopped", "shuffle": self.shuffle, "repeat": self.repeat});
        if let Some(t) = &self.track {
            let mut s = library::song(&t.uri, &t.title, &t.artists, &t.album, &t.cover, t.duration_ms);
            s["itemId"] = s.as_object_mut().and_then(|o| o.remove("id")).unwrap_or_default();
            s["state"] = if !self.wanted { "paused" } else if self.moving.is_some() { "playing" } else { "buffering" }.into();
            s["positionMs"] = self.position().into();
            s["shuffle"] = self.shuffle.into();
            s["repeat"] = self.repeat.into();
            j = s;
        }
        self.core.tell("PUT", "/v1/now-playing", j);
    }
    fn show_queue(&self) {
        if !self.active { return; }
        let of = |t: &Track| library::song(&t.uri, &t.title, &t.artists, &t.album, &t.cover, t.duration_ms);
        let mut items: Vec<Value> = self.track.iter().map(of).collect();
        let index = items.len() as i64 - 1;
        // Near the end of a song librespot is already at the next one.
        items.extend(self.waiting.iter().map(|p| of(&p.track)));
        items.extend(self.queue.iter().cloned());
        let mut seen: HashSet<String> = HashSet::new();
        for (n, s) in items.iter_mut().enumerate() {
            let id = s["id"].as_str().unwrap_or("").to_owned();
            if !seen.insert(id.clone()) { s["id"] = format!("{id}#q{n}").into(); }
        }
        self.core.tell("PUT", "/v1/queue", json!({"items": items, "currentIndex": index}));
    }
    fn show_fields(&self) {
        if !self.registered { return; }
        let mut f = vec![json!({"key": "status", "type": "info", "label": "Status", "value": self.status})];
        if let Some((code, address)) = &self.code {
            f.push(json!({"key": "code", "type": "info", "label": "Code", "value": code, "help": format!("Open {address} on your phone or computer, log in to Spotify and enter this code.")}));
            f.push(json!({"key": "cancel", "type": "button", "label": "Cancel"}));
        } else if self.credentials.is_some() {
            f.push(json!({"key": "logout", "type": "button", "label": "Log out"}));
        } else {
            f.push(json!({"key": "login", "type": "button", "label": "Log in with a code", "help": "Needs Spotify Premium. Or pick this PS5 in the device list of the Spotify app on your phone, in the same network: that logs it in too."}));
        }
        f.push(json!({"key": "quality", "type": "choice", "label": "Sound quality (kbit/s)", "value": self.quality, "options": ["96", "160", "320"]}));
        if !self.shared_name { f.push(json!({"key": "name", "type": "text", "label": "Name in the Spotify app", "value": self.name})); }
        if self.spirc.is_some() { f.push(json!({"key": "reload", "type": "button", "label": "Load my library again"})); }
        self.core.tell("PUT", "/v1/settings", json!({"fields": f}));
    }
    fn say(&mut self, status: &str) { log::info!("status: {status}"); self.status = status.chars().take(900).collect(); self.show_fields(); }
    fn show_lists(&self, songs_of: impl Fn(&List) -> bool) {
        if !self.registered { return; }
        let all: Vec<Value> = self.lists.iter().map(|l| {
            let mut j = json!({"id": l.uri, "name": l.name, "itemCount": l.songs.len()});
            if !l.cover.is_empty() { j["artUrl"] = l.cover.clone().into(); }
            j
        }).collect();
        self.core.tell("PUT", "/v1/playlists", json!({"playlists": all}));
        for l in self.lists.iter().filter(|l| songs_of(l)) {
            let id: String = l.uri.bytes().map(|b| format!("%{b:02X}")).collect();
            self.core.tell("PUT", format!("/v1/playlists/{id}/items"), json!({"items": l.songs}));
        }
    }

    // ---- sound

    fn playback(&mut self) {
        self.epoch += 1;
        if self.active && self.opened { self.core.tell("PUT", "/v1/audio/playback", json!({"playing": self.wanted && !self.stale})); }
    }
    fn hold(&mut self) { self.base_ms = self.position(); self.moving = None; if let Some(p) = &self.part { self.stage.hear(p.id, self.base_ms - i64::from(p.start_ms), false); } }
    fn want(&mut self, on: bool) { self.hold(); self.wanted = on; self.playback(); self.show(); }
    fn open(&mut self) {
        let Some(p) = self.part.clone().filter(|_| self.active) else { return };
        self.core.tell("PUT", "/v1/audio/source", json!({"kind": "url", "url": self.stage.url(&p), "mimeType": "audio/wav"}));
        self.opened = true;
        self.playback();
    }
    fn switch(&mut self, p: Arc<Part>) {
        if let Some(old) = self.part.take() { old.drop_it(); }
        self.stale = false;
        self.track = Some(p.track.clone());
        self.base_ms = i64::from(p.start_ms);
        self.moving = None;
        self.stage.hear(p.id, 0, false);
        self.part = Some(p);
        self.open();
        self.show();
        self.show_queue();
    }
    /// What is heard must end now; something else comes.
    fn discard(&mut self) {
        self.stale = true;
        self.cut = false;
        self.after = None;
        self.moving = None;
        self.waiting.drain(..).for_each(|p| p.drop_it());
        self.playback();
    }
    fn next_part(&mut self) {
        if let Some(p) = self.waiting.pop_front() { return self.switch(p); }
        if let Some(old) = self.part.take() { old.drop_it(); }
        self.opened = false;
        self.moving = None;
        if let Some((track, ms)) = self.after.take() { self.track = Some(track); self.base_ms = i64::from(ms); self.wanted = false; }
        else if std::mem::take(&mut self.over) { self.base_ms = 0; self.wanted = false; }
        else if let Some(t) = &self.latest { self.track = Some(t.clone()); self.base_ms = 0; }
        self.show();
        self.show_queue();
    }
    fn new_part(&mut self, p: Arc<Part>) {
        let natural = !self.stale && !self.cut && self.newest().is_some_and(|n| n.done() && n.request != p.request);
        self.after = None;
        self.over = false;
        if natural { self.waiting.push_back(p); self.show_queue(); return; }
        self.cut = false;
        self.waiting.drain(..).for_each(|p| p.drop_it());
        self.switch(p);
    }
    fn heard(&mut self, epoch: u64, state: &Value) {
        let Some(p) = self.part.clone().filter(|_| epoch == self.epoch) else { return };
        let audio = &state["audio"];
        let at = audio["positionMs"].as_i64().unwrap_or(0);
        let ms = at + i64::from(p.start_ms);
        match audio["state"].as_str() {
            Some("ended") => self.next_part(),
            Some("playing") => {
                self.stage.hear(p.id, at, true);
                if self.moving.is_none() || (ms - self.position()).abs() > 700 { self.base_ms = ms; self.moving = Some(Instant::now()); self.show(); }
            }
            Some("loading") => { self.stage.hear(p.id, at, false); if self.moving.is_some() { self.base_ms = ms; self.moving = None; self.show(); } }
            Some(other @ ("paused" | "failed")) => {
                log::warn!("the output says {other}: {}", audio["error"].as_str().unwrap_or(""));
                if let Some(s) = &self.spirc { let _ = s.pause(); }
                self.want(false);
            }
            _ => {}
        }
    }

    fn player(&mut self, event: PlayerEvent) {
        match event {
            PlayerEvent::TrackChanged { audio_item } => {
                let t = track_of(&audio_item);
                self.latest = Some(t.clone());
                if self.part.is_none() || self.stale { self.track = Some(t); self.base_ms = 0; self.show(); self.show_queue(); }
            }
            PlayerEvent::Loading { play_request_id, .. } => {
                if self.known(play_request_id) { return; }
                if self.cut || self.newest().is_some_and(|n| !n.done()) { self.discard(); self.show(); }
            }
            PlayerEvent::Playing { play_request_id, position_ms, .. } => {
                self.after = None;
                self.over = false;
                if !self.known(play_request_id) && (self.part.is_none() || self.stale) { self.base_ms = i64::from(position_ms); }
                if !self.active && self.registered { self.core.tell("POST", format!("/v1/addons/{ID}/activate"), json!({})); }
                if !self.wanted { self.want(true); }
            }
            PlayerEvent::Paused { play_request_id, position_ms, .. } => {
                if self.known(play_request_id) { if self.wanted { self.want(false); } }
                else if self.part.is_some() && !self.stale { self.after = self.latest.clone().map(|t| (t, position_ms)); }
                else { self.base_ms = i64::from(position_ms); self.moving = None; self.want(false); }
            }
            PlayerEvent::Seeked { play_request_id, position_ms, .. } => {
                if self.newest().is_some_and(|p| p.request == play_request_id && p.start_ms == position_ms) { return; }
                self.discard();
                self.base_ms = i64::from(position_ms);
                self.show();
            }
            PlayerEvent::EndOfTrack { play_request_id, .. } => self.stage.finish(play_request_id),
            PlayerEvent::Stopped { .. } => {
                if self.wanted && !self.stale && self.newest().is_some_and(|p| p.done()) { self.over = true; } else { self.want(false); }
            }
            PlayerEvent::Unavailable { track_id, .. } => log::warn!("not available: {track_id:?}"),
            PlayerEvent::ShuffleChanged { shuffle } => { self.shuffle = shuffle; self.show(); }
            PlayerEvent::RepeatChanged { context, track } => { self.repeat = if track { "one" } else if context { "all" } else { "off" }; self.show(); }
            _ => {}
        }
    }

    // ---- from the menu

    fn play_from(&mut self, context: Option<String>, item: Option<String>, rest: Vec<String>) -> Result<(), String> {
        let Some(spirc) = &self.spirc else { return Err(self.not_ready()) };
        let options = LoadRequestOptions {
            start_playing: true,
            seek_to: 0,
            context_options: Some(LoadContextOptions::Options(Options { shuffle: self.shuffle, repeat: self.repeat == "all", repeat_track: self.repeat == "one" })),
            playing_track: item.clone().map(PlayingTrack::Uri),
        };
        let request = match context { Some(c) => LoadRequest::from_context_uri(c, options), None => LoadRequest::from_tracks(rest, options) };
        spirc.activate().and_then(|()| spirc.load(request)).map_err(|e| e.to_string())?;
        // Show it at once; librespot needs a moment.
        let song = item.and_then(|i| self.lists.iter().flat_map(|l| &l.songs).chain(&self.queue).find(|s| s["id"] == i.as_str()).cloned());
        self.discard();
        if let Some(s) = song {
            self.track = Some(Track {
                uri: s["id"].as_str().unwrap_or("").into(), title: s["title"].as_str().unwrap_or("").into(), album: s["album"].as_str().unwrap_or("").into(), cover: s["artUrl"].as_str().unwrap_or("").into(),
                artists: s["artists"].as_array().into_iter().flatten().filter_map(|a| a.as_str().map(str::to_owned)).collect(), duration_ms: s["durationMs"].as_u64().unwrap_or(0) as u32,
            });
            self.base_ms = 0;
        }
        self.wanted = true;
        self.show();
        Ok(())
    }
    fn not_ready(&self) -> String { if self.credentials.is_some() { "Still connecting to Spotify, one moment" } else { "Log in to Spotify in the Quint app first" }.into() }

    fn command(&mut self, c: &Value) -> Result<(), String> {
        let kind = c["type"].as_str().unwrap_or("");
        if kind == "setting" { return self.setting(c["key"].as_str().unwrap_or(""), &c["value"]); }
        if self.spirc.is_none() { return Err(self.not_ready()); }
        if kind == "playItem" {
            let item = c["itemId"].as_str().unwrap_or("").to_owned();
            if let Some(list) = c["playlistId"].as_str() {
                if !self.lists.iter().any(|l| l.uri == list) { return Err("no such playlist".into()); }
                return self.play_from(Some(list.into()), Some(item), vec![]);
            }
            // One of the next songs: what comes after it stays.
            let uri = plain(&item).to_owned();
            if self.waiting.front().is_some_and(|p| p.track.uri == uri) { self.next_part(); }
            else if self.next.iter().any(|t| t.uri == uri) {
                self.cut = true;
                self.spirc.as_ref().ok_or("not connected")?.skip_to(uri).map_err(|e| e.to_string())?;
            } else if !self.track.as_ref().is_some_and(|t| t.uri == uri) { return Err("no such item".into()); }
            if !self.wanted { self.want(true); self.spirc.as_ref().ok_or("not connected")?.play().map_err(|e| e.to_string())?; }
            return Ok(());
        }
        if kind == "queueAdd" {
            let uri = plain(c["itemId"].as_str().unwrap_or("")).to_owned();
            if self.latest.is_none() { return Err("Play something first".into()); }
            if self.context == DJ { return Err("The queue is not available while DJ is playing".into()); }
            if !uri.starts_with("spotify:track:") && !uri.starts_with("spotify:episode:") { return Err("this cannot be queued".into()); }
            return self.spirc.as_ref().ok_or("not connected")?.add_to_queue(uri).map_err(|e| e.to_string());
        }
        if kind == "play" && self.latest.is_none() {
            let Some((list, item)) = self.lists.iter().find_map(|l| Some((l.uri.clone(), l.songs.first()?["id"].as_str()?.to_owned()))) else { return Err("there is nothing to play yet".into()) };
            return self.play_from(Some(list), Some(item), vec![]);
        }
        // librespot already prepares the next song: the end of this one is still in the stage.
        let early = !self.stale && self.part.as_ref().is_some_and(|p| p.done());
        if kind == "next" && !self.waiting.is_empty() { self.next_part(); return Ok(()); }
        if kind == "seek" && early {
            let to = c["positionMs"].as_i64().unwrap_or(0) - i64::from(self.part.as_ref().map_or(0, |p| p.start_ms));
            self.epoch += 1;
            self.base_ms = to.max(0) + i64::from(self.part.as_ref().map_or(0, |p| p.start_ms));
            self.moving = None;
            self.core.tell("PUT", "/v1/audio/playback", json!({"playing": self.wanted, "positionMs": to.max(0)}));
            self.show();
            return Ok(());
        }
        match kind {
            "play" => self.want(true),
            "pause" | "stop" => self.want(false),
            "next" | "previous" => self.cut = true,
            _ => {}
        }
        let spirc = self.spirc.as_ref().ok_or("not connected")?;
        let on = c["on"].as_bool().unwrap_or(false);
        let result = match kind {
            "play" => spirc.play(),
            "pause" | "stop" => spirc.pause(),
            "next" => spirc.next(),
            "previous" => spirc.prev(),
            "seek" => spirc.set_position_ms(c["positionMs"].as_u64().unwrap_or(0) as u32),
            "setShuffle" => { let r = spirc.shuffle(on); self.shuffle = on; self.show(); r }
            "setRepeat" => {
                self.repeat = match c["mode"].as_str() { Some("one") => "one", Some("all") => "all", _ => "off" };
                let r = spirc.repeat(self.repeat == "all").and_then(|()| spirc.repeat_track(self.repeat == "one"));
                self.show();
                r
            }
            "like" => {
                let (session, uri) = (self.session.clone().ok_or("not connected")?, c["itemId"].as_str().unwrap_or("").to_owned());
                tokio::spawn(async move { if let Err(e) = library::like(&session, &uri, on).await { log::warn!("like: {e}"); } });
                Ok(())
            }
            _ => return Err(format!("cannot do {kind}")),
        };
        result.map_err(|e| e.to_string())
    }

    fn setting(&mut self, key: &str, value: &Value) -> Result<(), String> {
        let text = value.as_str().unwrap_or("").trim();
        match key {
            "login" => {
                self.cancel();
                self.say("Asking Spotify for a code...");
                let (no, own) = (self.login_no, self.own.clone());
                self.login = Some(tokio::spawn(async move {
                    let show = own.clone();
                    let r = login::with_code(Session::new(SessionConfig::default(), None), move |code, address| { let _ = show.send(Own::Code(no, code, address)); }).await;
                    let _ = own.send(Own::LoggedIn(no, r));
                }));
            }
            "cancel" => { self.cancel(); self.say("Not logged in"); }
            "logout" => {
                self.cancel();
                self.disconnect();
                self.credentials = None;
                self.connecting = false;
                self.store.forget();
                self.lists.clear();
                self.queue.clear();
                (self.track, self.latest, self.part) = (None, None, None);
                self.want(false);
                self.show_lists(|_| true);
                self.show_queue();
                self.say("Not logged in");
            }
            "quality" if ["96", "160", "320"].contains(&text) => self.quality = text.into(),
            "name" if !text.is_empty() && text.chars().count() <= 60 => { self.name = text.into(); self.own_name = text.into(); }
            "name" => return Err("The name needs 1 to 60 characters".into()),
            "reload" => self.load_library(),
            _ => return Err("no such setting".into()),
        }
        if key == "quality" || key == "name" {
            let text = json!({"name": self.own_name, "quality": self.quality}).to_string();
            let part = format!("{}.new", self.settings);
            std::fs::write(&part, text).and_then(|()| std::fs::rename(&part, &self.settings)).map_err(|_| "The settings could not be saved")?;
            self.show_fields();
        }
        Ok(())
    }

    // ---- connection

    fn cancel(&mut self) { self.login_no += 1; self.code = None; if let Some(t) = self.login.take() { t.abort(); } }
    fn disconnect(&mut self) {
        self.connection += 1;
        if let Some(s) = self.spirc.take() { let _ = s.shutdown(); }
        if let Some(s) = self.session.take() { if !s.is_invalid() { s.shutdown(); } }
    }
    fn log_in(&mut self, c: Credentials) {
        self.cancel();
        self.disconnect();
        self.credentials = Some(c);
        self.retry = Duration::from_secs(2);
        self.retry_at = tokio::time::Instant::now();
        self.connecting = true;
        self.say("Connecting to Spotify...");
    }
    /// Spotify lets only Premium accounts play here. The session has ended by itself then.
    fn without_premium(&mut self) -> bool {
        if !self.session.as_ref().is_some_and(no_premium) { return false; }
        self.disconnect();
        self.connecting = false;
        self.credentials = None;
        self.store.forget();
        self.say("That worked, but this account is free. Spotify allows playing here with Premium only. Log in with a Premium account");
        self.want(false);
        true
    }
    fn again(&mut self) { self.retry_at = tokio::time::Instant::now() + self.retry; self.retry = (self.retry * 2).min(Duration::from_secs(60)); self.connecting = true; }

    fn load_library(&mut self) {
        let Some(session) = self.session.clone() else { return };
        let (no, own) = (self.connection, self.own.clone());
        self.say("Logged in. Loading your library...");
        tokio::spawn(async move {
            let mut lists = match library::lists(&session).await {
                Ok(l) => l,
                Err(e) => { log::warn!("library: {e}"); let _ = own.send(Own::LibraryStatus(no, "Logged in, but your library could not be loaded".into())); return; }
            };
            let (mut done, mut from) = (0, 0);
            lists.truncate(MAX_LISTS);
            for i in 0..lists.len() {
                match library::list_songs(&session, &lists[i].uri).await {
                    Ok(s) => { lists[i].songs = s; done += 1; }
                    Err(e) => log::warn!("one list could not be loaded: {e}"),
                }
                // Show the first soon, the others in groups.
                if i == 0 || i % 10 == 9 || i + 1 == lists.len() {
                    let _ = own.send(Own::Lists(no, lists[from..=i].iter().filter(|l| !l.songs.is_empty()).cloned().collect()));
                    from = i + 1;
                }
                // Spotify locks out who asks too fast.
                tokio::time::sleep(Duration::from_millis(250)).await;
            }
            let _ = own.send(Own::LibraryStatus(no, format!("Logged in, {done} playlists and albums")));
        });
    }
    fn load_queue(&mut self) {
        let Some(session) = self.session.clone() else { return };
        self.queue_no += 1;
        let (no, own) = (self.queue_no, self.own.clone());
        let uris: Vec<String> = self.next.iter().take(MAX_QUEUE).map(|t| t.uri.clone()).collect();
        let known: Vec<Value> = uris.iter().filter_map(|u| self.lists.iter().flat_map(|l| &l.songs).chain(&self.queue).find(|s| s["id"] == u.as_str()).cloned()).collect();
        if known.len() == uris.len() { self.queue = known; return self.show_queue(); }
        tokio::spawn(async move { match library::songs(&session, &uris).await { Ok(s) => { let _ = own.send(Own::Queue(no, s)); } Err(e) => log::warn!("queue: {e}") } });
    }
}

fn no_premium(s: &Session) -> bool { s.get_user_attribute("type").is_some_and(|t| t != "premium") }

/// Why Spotify does not want this login, or nothing when trying again can help.
fn refused(error: &Error) -> Option<&'static str> {
    use librespot::core::ApAuthenticationError as Auth;
    use librespot::protocol::keyexchange::ErrorCode as E;
    let mut cause: Option<&(dyn std::error::Error + 'static)> = Some(error.error.as_ref());
    while let Some(e) = cause {
        if let Some(Auth::LoginFailed(code)) = e.downcast_ref::<Auth>() {
            return match code {
                E::PremiumAccountRequired => Some("This needs Spotify Premium"),
                E::BadCredentials | E::ExtraVerificationRequired | E::InvalidAppKey | E::ApplicationBanned => Some("Spotify no longer accepts this login. Log in again"),
                E::TravelRestriction => Some("Spotify refuses this account in this country"),
                _ => None,
            };
        }
        cause = e.source();
    }
    None
}

async fn session(app: &mut App, dir: &str, news: &mut tokio::sync::mpsc::UnboundedReceiver<FromCore>, own: &mut tokio::sync::mpsc::UnboundedReceiver<Own>, parts: &mut tokio::sync::mpsc::UnboundedReceiver<Arc<Part>>) -> End {
    let mut config = SessionConfig::default();
    config.device_id = hex::encode(librespot_device(&app.name));
    // Songs are downloaded into temporary files; the console has no /tmp.
    let tmp = format!("{dir}/tmp-{ID}");
    let _ = std::fs::remove_dir_all(&tmp);
    if std::fs::create_dir_all(&tmp).is_ok() { config.tmp_dir = tmp.clone().into(); }

    let mixer: Arc<dyn Mixer> = match SoftMixer::open(MixerConfig::default()) { Ok(m) => Arc::new(m), Err(e) => { log::error!("mixer: {e}"); return End::Gone; } };
    let connect = ConnectConfig { name: app.name.clone(), device_type: DeviceType::GameConsole, initial_volume: u16::MAX, ..Default::default() };
    let sound = PlayerConfig { bitrate: match app.quality.as_str() { "96" => Bitrate::Bitrate96, "160" => Bitrate::Bitrate160, _ => Bitrate::Bitrate320 }, gapless: true, ..Default::default() };
    let events = Arc::new(Mutex::new(None));
    let (stage, sink_events) = (app.stage.clone(), events.clone());
    let player = Player::new(sound, Session::new(config.clone(), None), mixer.get_soft_volume(), move || Box::new(StageSink { stage, events: sink_events, track: None, fresh: false, next: None, part: None }));
    *events.lock().unwrap() = Some(player.get_player_event_channel());
    let mut playing = player.get_player_event_channel();

    let mut discovery = match librespot::discovery::find(None).and_then(|b| Discovery::builder(config.device_id.clone(), config.client_id.clone()).name(app.name.clone()).device_type(DeviceType::GameConsole).port(PAIRING_PORT).zeroconf_backend(b).launch()) {
        Ok(d) => Some(d),
        Err(e) => { log::warn!("not visible in the Spotify app: {e}"); None }
    };
    let (name, quality) = (app.name.clone(), app.quality.clone());
    if let Some(c) = app.credentials.clone() { app.log_in(c); }
    let mut tick = tokio::time::interval(Duration::from_millis(500));
    tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);

    let end = loop {
        tokio::select! {
            m = news.recv() => match m {
                None | Some(FromCore::Gone) => break End::Gone,
                Some(FromCore::Registered { active }) => {
                    log::info!("registered");
                    (app.registered, app.active, app.opened) = (true, active.as_deref() == Some(ID), false);
                    app.show_fields();
                    app.show_lists(|_| true);
                    if active.is_none() && !app.lists.is_empty() { app.core.tell("POST", format!("/v1/addons/{ID}/activate"), json!({})); }
                }
                Some(FromCore::Name(n)) => {
                    app.shared_name = n.is_some();
                    app.name = n.as_ref().and_then(Value::as_str).unwrap_or(&app.own_name).to_owned();
                    if app.name != name { break End::Restart; }
                }
                Some(FromCore::Active(true)) => {
                    app.active = true;
                    app.open();
                    app.show();
                    app.show_queue();
                }
                Some(FromCore::Active(false)) => {
                    (app.active, app.opened) = (false, false);
                    if app.wanted { if let Some(s) = &app.spirc { let _ = s.pause(); } app.want(false); }
                }
                Some(FromCore::Command(id, c)) => {
                    log::info!("command {}", c["type"].as_str().unwrap_or(""));
                    let r = app.command(&c);
                    let mut j = json!({"ok": r.is_ok()});
                    if let Err(e) = r { j["message"] = e.chars().take(500).collect::<String>().into(); }
                    app.core.tell("POST", format!("/v1/commands/{id}/result"), j);
                    if app.name != name || app.quality != quality { break End::Restart; }
                }
            },
            Some(m) = own.recv() => match m {
                Own::Audio(epoch, v) => app.heard(epoch, &v),
                Own::Code(no, code, address) if no == app.login_no => { app.code = Some((code, address)); app.say("Waiting for you to enter the code"); }
                Own::LoggedIn(no, r) if no == app.login_no => match r { Ok(c) => app.log_in(c), Err(e) => { app.cancel(); app.say(&e); } },
                Own::Connected(no, _) if no == app.connection && app.without_premium() => {}
                Own::Connected(no, r) if no == app.connection => match *r {
                    Ok(spirc) => {
                        app.spirc = Some(spirc);
                        if let Some(c) = app.session.as_ref().and_then(|s| s.reusable_credentials()) {
                            if !app.store.save(&c) { log::warn!("the login could not be saved"); }
                            app.credentials = Some(c);
                        }
                        app.retry = Duration::from_secs(2);
                        app.load_library();
                    }
                    Err(e) => {
                        log::warn!("connecting failed: {:?}", e.kind);
                        app.disconnect();
                        if let Some(why) = refused(&e) { app.credentials = None; app.store.forget(); app.say(why); } else { app.again(); app.say("Spotify cannot be reached. Trying again..."); }
                    }
                },
                Own::Disconnected(no) if no == app.connection && app.without_premium() => {}
                Own::Disconnected(no) if no == app.connection => { log::warn!("the connection ended"); app.disconnect(); if app.credentials.is_some() { app.again(); } app.want(false); }
                Own::Lists(no, more) if no == app.connection => {
                    let new: HashSet<String> = more.iter().map(|l| l.uri.clone()).collect();
                    for l in more { if let Some(old) = app.lists.iter_mut().find(|o| o.uri == l.uri) { *old = l; } else { app.lists.push(l); } }
                    app.show_lists(|l| new.contains(&l.uri));
                }
                Own::LibraryStatus(no, s) if no == app.connection => app.say(&s),
                Own::Next(context, next) => { let same = app.next.len() == next.len() && app.next.iter().zip(&next).all(|(a, b)| a.uri == b.uri); app.context = context; app.next = next; if !same { app.load_queue(); } }
                Own::Queue(no, songs) if no == app.queue_no => { app.queue = songs; app.show_queue(); }
                Own::Connected(_, r) => if let Ok(s) = *r { let _ = s.shutdown(); },
                _ => {}
            },
            Some(p) = parts.recv() => app.new_part(p),
            Some(e) = playing.recv() => app.player(e),
            c = async { match discovery.as_mut() { Some(d) => d.next().await, None => std::future::pending().await } } => match c {
                Some(c) => { log::info!("picked in the Spotify app"); app.log_in(c); }
                None => { log::warn!("no longer visible in the Spotify app"); discovery = None; }
            },
            _ = tick.tick() => if app.without_premium() {} else if app.active && app.opened && app.wanted && !app.stale && app.part.is_some() {
                let (core, own, epoch) = (app.core.clone(), app.own.clone(), app.epoch);
                tokio::spawn(async move { let v = core.ask("/v1/state").await; if !v.is_null() { let _ = own.send(Own::Audio(epoch, v)); } });
            },
            _ = tokio::time::sleep_until(app.retry_at), if app.connecting => {
                app.connecting = false;
                let Some(c) = app.credentials.clone() else { continue };
                app.connection += 1;
                let (no, own, s) = (app.connection, app.own.clone(), Session::new(config.clone(), None));
                app.session = Some(s.clone());
                player.set_session(s.clone());
                let (connect, player, mixer) = (connect.clone(), player.clone(), mixer.clone());
                tokio::spawn(async move {
                    let made = tokio::time::timeout(Duration::from_secs(30), Spirc::new(connect, s, c, player, mixer)).await.unwrap_or_else(|_| Err(Error::deadline_exceeded("took too long")));
                    match made {
                        Ok((spirc, task)) => { let _ = own.send(Own::Connected(no, Box::new(Ok(spirc)))); task.await; let _ = own.send(Own::Disconnected(no)); }
                        Err(e) => { let _ = own.send(Own::Connected(no, Box::new(Err(e)))); }
                    }
                });
            },
        }
    };
    app.disconnect();
    app.discard();
    (app.part, app.latest, app.opened) = (None, None, false);
    app.want(false);
    if let Some(d) = discovery.take() { let _ = tokio::time::timeout(Duration::from_secs(3), d.shutdown()).await; }
    let _ = std::fs::remove_dir_all(&tmp);
    end
}

/// The same device after every start, another one after renaming.
fn librespot_device(name: &str) -> [u8; 20] {
    let mut out = [0u8; 20];
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    for (i, b) in out.iter_mut().enumerate() {
        for c in b"quint:".iter().chain(name.as_bytes()).chain(&[i as u8]) { h = (h ^ u64::from(*c)).wrapping_mul(0x100_0000_01b3); }
        *b = (h >> 32) as u8;
    }
    out
}

struct Log(Mutex<Box<dyn std::io::Write + Send>>);
impl log::Log for Log {
    fn enabled(&self, m: &log::Metadata) -> bool {
        let ours = m.target().starts_with("quint") || m.target().starts_with("librespot");
        m.level() <= if ours { log::Level::Info } else { log::Level::Warn } && !(m.target().starts_with("libmdns") && m.level() > log::Level::Error)
    }
    fn log(&self, r: &log::Record) {
        if self.enabled(r.metadata()) { let mut f = self.0.lock().unwrap(); let _ = writeln!(f, "{} {}: {}", r.level(), r.target(), r.args()); let _ = f.flush(); }
    }
    fn flush(&self) {}
}

/// Runs until the addon is uninstalled or turned off. `secret` is something only this console has.
pub fn run(dir: &str, secret: Option<Vec<u8>>) -> i32 {
    let folder = format!("{dir}/addons/{ID}");
    let out: Box<dyn std::io::Write + Send> = if cfg!(target_os = "freebsd") {
        match std::fs::File::create(format!("{folder}/addon.log")) { Ok(f) => Box::new(f), Err(_) => return 1 }
    } else { Box::new(std::io::stdout()) };
    if log::set_boxed_logger(Box::new(Log(Mutex::new(out)))).is_ok() { log::set_max_level(log::LevelFilter::Info); }
    let runtime = match tokio::runtime::Builder::new_multi_thread().worker_threads(2).enable_all().build() { Ok(r) => r, Err(e) => { log::error!("no runtime: {e}"); return 2; } };
    let code = runtime.block_on(async {
        let (own, mut own_in) = unbounded_channel();
        let (news, mut news_in) = unbounded_channel();
        let (parts, mut parts_in) = unbounded_channel();
        let stage = match Stage::start(parts) { Ok(s) => s, Err(e) => { log::error!("no server for the sound: {e}"); return 3; } };
        let next = own.clone();
        librespot::connect::on_next_tracks(move |context, tracks| { let _ = next.send(Own::Next(context, tracks)); });
        let settings = format!("{folder}/settings.json");
        let saved: Value = std::fs::read(&settings).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or_default();
        let store = login::Store { path: format!("{folder}/login.bin"), secret };
        let credentials = store.load();
        let mut app = App {
            core: Core::start(dir.into(), news), stage, own, store, settings,
            name: saved["name"].as_str().unwrap_or("PS5").into(), own_name: saved["name"].as_str().unwrap_or("PS5").into(), shared_name: false, quality: saved["quality"].as_str().unwrap_or("320").into(),
            status: if credentials.is_some() { "Connecting to Spotify..." } else { "Not logged in" }.into(),
            credentials, code: None, login: None, login_no: 0,
            session: None, spirc: None, connection: 0, connecting: false, retry: Duration::from_secs(2), retry_at: tokio::time::Instant::now(),
            registered: false, active: false, lists: vec![],
            part: None, waiting: VecDeque::new(), stale: false, cut: false, opened: false, epoch: 0, latest: None, track: None, after: None, over: false,
            wanted: false, base_ms: 0, moving: None, shuffle: false, repeat: "off", context: String::new(), next: vec![], queue: vec![], queue_no: 0,
        };
        while let End::Restart = session(&mut app, dir, &mut news_in, &mut own_in, &mut parts_in).await { log::info!("starting again with new settings"); }
        0
    });
    log::info!("ended");
    runtime.shutdown_timeout(Duration::from_secs(2));
    code
}

/// Called by console.c.
///
/// # Safety
/// `dir` is a C string and `secret` points to `length` bytes or is null.
#[no_mangle]
pub unsafe extern "C" fn quint_spotify_run(dir: *const std::ffi::c_char, secret: *const u8, length: usize) -> i32 {
    let dir = unsafe { std::ffi::CStr::from_ptr(dir) }.to_string_lossy().into_owned();
    let secret = (!secret.is_null() && length >= 16).then(|| unsafe { std::slice::from_raw_parts(secret, length) }.to_vec());
    run(&dir, secret)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[tokio::test]
    async fn a_free_account_ends_the_session_not_the_program() {
        let s = Session::new(SessionConfig::default(), None);
        assert!(!no_premium(&s));
        s.set_user_attribute("type", "premium");
        assert!(!no_premium(&s) && !s.is_invalid());
        s.set_user_attributes([("type".to_owned(), "free".to_owned())].into());
        assert!(no_premium(&s) && s.is_invalid());
    }
}
