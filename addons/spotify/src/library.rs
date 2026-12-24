// SPDX-License-Identifier: GPL-3.0-or-later
//! Liked songs, playlists and albums. The requests are those of librespot-ps5 (client_api.rs and
//! native_library.rs, see NOTICE): the Web API is closed to programs like this one.
use librespot::core::{session::Session, SpotifyId, SpotifyUri};
use librespot::metadata::{album::Album, Metadata};
use librespot::protocol::extended_metadata::{BatchedEntityRequest, EntityRequest, ExtensionQuery};
use librespot::protocol::extension_kind::ExtensionKind;
use librespot::protocol::metadata::{ImageGroup, Track as TrackData};
use librespot::protocol::playlist4_external::SelectedListContent;
use protobuf::{EnumOrUnknown, Message};
use serde_json::{json, Value};
use std::collections::{HashMap, HashSet};
use std::time::Duration;

const LIBRARY_QUERY: &str = "390c78e5b951029bad359785e69b07b536a509c581cbcd0aded5e5067f187455";
const LIBRARY: &str = "https://api-partner.spotify.com/pathfinder/v2/query";
const LIKED_COVER: &str = "https://misc.scdn.co/liked-songs/liked-songs-300.jpg";
const MAX_SONGS: usize = 1000;

#[derive(Clone, Default, PartialEq)]
pub struct List { pub uri: String, pub name: String, pub cover: String, pub songs: Vec<Value> }

pub fn liked_uri(session: &Session) -> String { format!("spotify:user:{}:collection", session.username()) }

fn picture(value: &str) -> Option<String> {
    if let Some(id) = value.strip_prefix("spotify:image:") { return Some(format!("https://i.scdn.co/image/{id}")); }
    if let Some(ids) = value.strip_prefix("spotify:mosaic:") { return Some(format!("https://mosaic.scdn.co/300/{}", ids.replace(':', ""))); }
    (value.starts_with("https://") && value.len() < 1000).then(|| value.to_owned())
}
fn group(group: Option<&ImageGroup>) -> String {
    let Some(images) = group.map(|g| &g.image) else { return String::new() };
    images.iter().find(|i| i.width() == 640).or_else(|| images.iter().max_by_key(|i| i.width())).filter(|i| i.file_id().len() == 20)
        .map(|i| format!("https://i.scdn.co/image/{}", hex::encode(i.file_id()))).unwrap_or_default()
}
fn clip(s: &str, max: usize) -> String { s.chars().take(max).collect() }

/// A song as Quint's API wants it.
pub fn song(uri: &str, title: &str, artists: &[String], album: &str, cover: &str, ms: u32) -> Value {
    let artists: Vec<String> = artists.iter().filter(|a| !a.is_empty()).take(20).map(|a| clip(a, 300)).collect();
    let mut j = json!({"id": uri, "title": if title.is_empty() { "Untitled".into() } else { clip(title, 500) }, "artists": artists, "durationMs": ms.max(1000)});
    if !album.is_empty() { j["album"] = clip(album, 500).into(); }
    if !cover.is_empty() { j["artUrl"] = cover.into(); }
    j
}

/// Details of songs in the given order; unknown ones are left out.
pub async fn songs(session: &Session, uris: &[String]) -> Result<Vec<Value>, String> {
    let mut seen = HashSet::new();
    let uris: Vec<&String> = uris.iter().filter(|u| u.starts_with("spotify:track:") && seen.insert(u.as_str())).take(MAX_SONGS).collect();
    let mut out = Vec::with_capacity(uris.len());
    for chunk in uris.chunks(100) {
        let request = BatchedEntityRequest {
            entity_request: chunk.iter().map(|uri| EntityRequest {
                entity_uri: uri.to_string(),
                query: vec![ExtensionQuery { extension_kind: EnumOrUnknown::new(ExtensionKind::TRACK_V4), ..Default::default() }],
                ..Default::default()
            }).collect(),
            ..Default::default()
        };
        let answer = tokio::time::timeout(Duration::from_secs(20), session.spclient().get_extended_metadata(request)).await
            .map_err(|_| "Spotify took too long".to_string())?.map_err(|e| e.to_string())?;
        let mut found = HashMap::new();
        for data in answer.extended_metadata.into_iter().flat_map(|a| a.extension_data) {
            if let Some(any) = data.extension_data.into_option() { found.insert(data.entity_uri, any.value); }
        }
        for uri in chunk {
            let Some(t) = found.get(*uri).and_then(|b| TrackData::parse_from_bytes(b).ok()) else { continue };
            let artists: Vec<String> = t.artist.iter().map(|a| a.name().to_owned()).collect();
            let album = t.album.as_ref();
            out.push(song(uri, t.name(), &artists, album.map_or("", |a| a.name()), &group(album.and_then(|a| a.cover_group.as_ref())), t.duration().max(0) as u32));
        }
    }
    Ok(out)
}

async fn uris(session: &Session, uri: &str) -> Result<Vec<String>, String> {
    if let Some(id) = uri.strip_prefix("spotify:playlist:") {
        let id = SpotifyId::from_base62(id).map_err(|e| e.to_string())?;
        let bytes = session.spclient().get_playlist(&id).await.map_err(|e| e.to_string())?;
        let page = SelectedListContent::parse_from_bytes(&bytes).map_err(|e| e.to_string())?;
        return Ok(page.contents.get_or_default().items.iter().map(|i| i.uri().to_owned()).collect());
    }
    if uri.starts_with("spotify:album:") {
        let album = Album::get(session, &SpotifyUri::from_uri(uri).map_err(|e| e.to_string())?).await.map_err(|e| e.to_string())?;
        return Ok(album.tracks().filter_map(|u| u.to_uri().ok()).collect());
    }
    let context = session.spclient().get_context(uri).await.map_err(|e| e.to_string())?;
    Ok(context.pages.into_iter().flat_map(|p| p.tracks).filter_map(|t| t.uri.filter(|s| !s.is_empty())
        .or_else(|| t.gid.as_deref().and_then(|g| SpotifyId::from_raw(g).ok()).and_then(|id| (SpotifyUri::Track { id }).to_uri().ok()))).collect())
}
pub async fn list_songs(session: &Session, uri: &str) -> Result<Vec<Value>, String> {
    let all = tokio::time::timeout(Duration::from_secs(30), uris(session, uri)).await.map_err(|_| "Spotify took too long".to_string())??;
    songs(session, &all).await
}

fn row(row: &Value) -> Option<List> {
    let data = row.pointer("/item/data")?;
    let sources = match data["__typename"].as_str()? { "Playlist" => &data["images"]["items"][0]["sources"], "Album" => &data["coverArt"]["sources"], _ => return None };
    let uri = data["uri"].as_str().or_else(|| row.pointer("/item/_uri")?.as_str())?;
    let cover = sources.as_array().into_iter().flatten().filter_map(|s| Some((s["width"].as_u64().unwrap_or(300).abs_diff(640), picture(s["url"].as_str()?)?))).min().map(|c| c.1).unwrap_or_default();
    let name = data["name"].as_str().filter(|n| !n.is_empty())?;
    Some(List { uri: uri.into(), name: clip(name, 500), cover, songs: vec![] })
}
/// Playlists and albums as Spotify's own library shows them, the last used first.
async fn recent(session: &Session) -> Result<Vec<List>, String> {
    let token = session.login5().auth_token().await.map_err(|e| e.to_string())?;
    let client = session.spclient().client_token().await.map_err(|e| e.to_string())?;
    let body = json!({"operationName": "libraryV3", "extensions": {"persistedQuery": {"version": 1, "sha256Hash": LIBRARY_QUERY}},
        "variables": {"filters": [], "order": "Recents", "textFilter": "", "features": ["LIKED_SONGS"], "limit": 100, "offset": 0, "flatten": true, "expandedFolders": [], "folderUri": null, "includeFoldersWhenFlattening": false}});
    let request = http::Request::post(LIBRARY).header("accept", "application/json").header("content-type", "application/json")
        .header("authorization", format!("{} {}", token.token_type, token.access_token)).header("client-token", client)
        .header("app-platform", "WebPlayer").header("spotify-app-version", "896000000")
        .body(bytes::Bytes::from(body.to_string())).map_err(|e| e.to_string())?;
    let answer = session.http_client().request_body(request).await.map_err(|e| e.to_string())?;
    let root: Value = serde_json::from_slice(&answer).map_err(|e| e.to_string())?;
    let rows = root["data"]["me"]["libraryV3"]["items"].as_array().ok_or("no library in the answer")?;
    Ok(rows.iter().filter_map(row).collect())
}
/// Only playlists, for when the way above is closed one day.
async fn root(session: &Session) -> Result<Vec<List>, String> {
    let bytes = session.spclient().get_rootlist(0, Some(120)).await.map_err(|e| e.to_string())?;
    let page = SelectedListContent::parse_from_bytes(&bytes).map_err(|e| e.to_string())?;
    let contents = page.contents.get_or_default();
    Ok(contents.items.iter().enumerate().filter(|(_, i)| i.uri().starts_with("spotify:playlist:")).map(|(n, item)| {
        let about = contents.meta_items.get(n).map(|m| m.attributes.get_or_default());
        let name = about.map(|a| a.name()).filter(|n| !n.is_empty()).unwrap_or("Playlist");
        let cover = about.map(|a| a.picture()).filter(|p| p.len() == 20).map(|p| format!("https://i.scdn.co/image/{}", hex::encode(p))).unwrap_or_default();
        List { uri: item.uri().into(), name: clip(name, 500), cover, songs: vec![] }
    }).collect())
}
/// All lists, still without songs. Liked songs come first.
pub async fn lists(session: &Session) -> Result<Vec<List>, String> {
    let mut all = vec![List { uri: liked_uri(session), name: "Liked Songs".into(), cover: LIKED_COVER.into(), songs: vec![] }];
    let found = match tokio::time::timeout(Duration::from_secs(30), recent(session)).await.map_err(|_| "Spotify took too long".to_string()).and_then(|r| r) {
        Ok(found) => found,
        Err(e) => { log::warn!("library: {e}; asking for the playlists only"); root(session).await? }
    };
    let mut seen = HashSet::new();
    all.extend(found.into_iter().filter(|l| seen.insert(l.uri.clone())));
    Ok(all)
}

// The collection service's messages are small enough to write by hand.
fn varint(out: &mut Vec<u8>, mut v: u64) { while v >= 0x80 { out.push(v as u8 | 0x80); v >>= 7; } out.push(v as u8); }
fn text(out: &mut Vec<u8>, field: u64, s: &[u8]) { varint(out, field << 3 | 2); varint(out, s.len() as u64); out.extend_from_slice(s); }
fn like_request(user: &str, uri: &str, on: bool, now: u64) -> Vec<u8> {
    let (mut body, mut item) = (Vec::new(), Vec::new());
    text(&mut body, 1, user.as_bytes());
    text(&mut body, 2, b"collection");
    text(&mut item, 1, uri.as_bytes());
    if on { varint(&mut item, 2 << 3); varint(&mut item, now); } else { varint(&mut item, 3 << 3); varint(&mut item, 1); }
    text(&mut body, 3, &item);
    body
}
pub async fn like(session: &Session, uri: &str, on: bool) -> Result<(), String> {
    let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap_or_default().as_secs();
    let mut headers = http::HeaderMap::new();
    let media = http::HeaderValue::from_static("application/vnd.collection-v2.spotify.proto");
    headers.insert(http::header::CONTENT_TYPE, media.clone());
    headers.insert(http::header::ACCEPT, media);
    session.spclient().request(&http::Method::POST, "/collection/v2/write", Some(headers), Some(&like_request(&session.username(), uri, on, now))).await.map(|_| ()).map_err(|e| e.to_string())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn library_rows() {
        let album = json!({"item": {"data": {"__typename": "Album", "uri": "spotify:album:A", "name": "Album", "coverArt": {"sources": [{"url": "https://i.scdn.co/image/small", "width": 64}, {"url": "https://i.scdn.co/image/large", "width": 640}]}}}});
        let l = row(&album).unwrap();
        assert_eq!((l.uri.as_str(), l.name.as_str(), l.cover.as_str()), ("spotify:album:A", "Album", "https://i.scdn.co/image/large"));
        assert!(row(&json!({"item": {"data": {"__typename": "PseudoPlaylist", "name": "Liked Songs"}}})).is_none());
        assert!(row(&json!({})).is_none());
    }
    #[test]
    fn like_messages() {
        assert_eq!(like_request("u", "x", false, 0), [10, 1, b'u', 18, 10, b'c', b'o', b'l', b'l', b'e', b'c', b't', b'i', b'o', b'n', 26, 5, 10, 1, b'x', 24, 1]);
        assert!(like_request("u", "x", true, 300).ends_with(&[10, 1, b'x', 16, 0xac, 2]));
    }
    #[test]
    fn songs_fit_the_api() {
        let s = song("spotify:track:1", "", &["".into(), "A".into()], "", "", 0);
        assert_eq!(s, json!({"id": "spotify:track:1", "title": "Untitled", "artists": ["A"], "durationMs": 1000}));
    }
}
