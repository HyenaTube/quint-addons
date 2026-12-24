// SPDX-License-Identifier: GPL-3.0-or-later
//! Finds playlists and songs in YouTube's screens. Those are trees made for drawing, and they change;
//! so this looks for the rows wherever they are instead of following a path to them.
use crate::net::innertube;
use serde_json::{json, Value};
use std::collections::HashSet;

const MAX_SONGS: usize = 1000;

#[derive(Clone, Debug, PartialEq)]
pub struct Row { pub id: String, pub name: String, pub art: String }

fn walk<'a>(v: &'a Value, see: &mut impl FnMut(&str, &'a Value)) {
    match v {
        Value::Object(o) => for (k, v) in o { see(k, v); walk(v, see); },
        Value::Array(a) => for v in a { walk(v, see); },
        _ => {}
    }
}
fn all<'a>(v: &'a Value, name: &str) -> Vec<&'a Value> {
    let mut out = Vec::new();
    walk(v, &mut |k, v| if k == name { out.push(v); });
    out
}
fn first<'a>(v: &'a Value, name: &str) -> Option<&'a str> { all(v, name).into_iter().find_map(Value::as_str) }
/// Text in any of the ways YouTube writes it.
fn text(v: &Value) -> String {
    if let Some(s) = v["simpleText"].as_str().or_else(|| v["content"].as_str()) { return s.into(); }
    v["runs"].as_array().into_iter().flatten().filter_map(|r| r["text"].as_str()).collect()
}
/// "3:07" or "1:02:03" in milliseconds.
fn length(s: &str) -> Option<u64> {
    let parts: Vec<u64> = s.trim().split(':').map(|p| p.parse().ok().filter(|_| !p.is_empty())).collect::<Option<_>>()?;
    ((2..=3).contains(&parts.len())).then(|| parts.iter().fold(0, |a, p| a * 60 + p) * 1000)
}
fn picture(v: &Value) -> String {
    let mut best = (0, String::new());
    for list in all(v, "thumbnails") {
        for t in list.as_array().into_iter().flatten() {
            let (w, u) = (t["width"].as_u64().unwrap_or(1), t["url"].as_str().unwrap_or(""));
            // Google resizes covers on demand: ask for a sharp one.
            let u = if let Some(at) = u.find("=w").filter(|_| u.contains("googleusercontent.com") || u.contains("ggpht.com")) { format!("{}=w544-h544-l90-rj", &u[..at]) } else { u.to_owned() };
            if u.starts_with("https://") && u.len() < 1500 && w > best.0 { best = (w, u); }
        }
    }
    best.1
}
fn clip(s: &str, max: usize) -> String { s.chars().take(max).collect() }
fn made(video: &str, title: &str, artists: Vec<String>, album: &str, art: String, ms: u64) -> Value {
    let artists: Vec<String> = artists.iter().map(|a| a.trim()).filter(|a| !a.is_empty()).take(20).map(|a| clip(a, 300)).collect();
    let mut j = json!({"id": video, "title": if title.is_empty() { "Untitled".into() } else { clip(title, 500) }, "artists": artists, "durationMs": ms});
    if !album.is_empty() { j["album"] = clip(album, 500).into(); }
    j["artUrl"] = if art.is_empty() { format!("https://i.ytimg.com/vi/{video}/hqdefault.jpg") } else { art }.into();
    j
}

/// A row of YouTube Music. Rows without a length or a video cannot be played.
fn music_row(r: &Value) -> Option<Value> {
    let video = r["playlistItemData"]["videoId"].as_str().or_else(|| first(&r["flexColumns"], "videoId"))?;
    let columns: Vec<&Value> = r["flexColumns"].as_array()?.iter().map(|c| &c["musicResponsiveListItemFlexColumnRenderer"]["text"]).collect();
    let (mut artists, mut album) = (Vec::new(), String::new());
    for run in columns.iter().skip(1).flat_map(|c| c["runs"].as_array().into_iter().flatten()) {
        match first(run, "browseId") { Some(b) if b.starts_with("UC") => artists.push(run["text"].as_str().unwrap_or("").to_owned()), Some(b) if b.starts_with("MPRE") => album = run["text"].as_str().unwrap_or("").into(), _ => {} }
    }
    if artists.is_empty() { artists = columns.get(1).map(|c| text(c)).into_iter().collect(); }
    let ms = r["fixedColumns"].as_array().into_iter().flatten().find_map(|c| length(&text(&c["musicResponsiveListItemFixedColumnRenderer"]["text"])))?;
    Some(made(video, &text(columns.first()?), artists, &album, picture(&r["thumbnail"]), ms))
}
/// A tile of YouTube's TV app.
fn tile_song(t: &Value) -> Option<Value> {
    let video = first(&t["onSelectCommand"], "videoId").or_else(|| t["contentId"].as_str().filter(|_| t["contentType"] == "TILE_CONTENT_TYPE_VIDEO"))?;
    let about = &t["metadata"]["tileMetadataRenderer"];
    let ms = all(&t["header"], "thumbnailOverlayTimeStatusRenderer").into_iter().find_map(|o| length(&text(&o["text"])))?;
    let artist = about["lines"].as_array().into_iter().flatten().flat_map(|l| all(l, "text")).map(text).find(|s| !s.is_empty() && s != "•").unwrap_or_default();
    Some(made(video, &text(&about["title"]), vec![artist.trim_end_matches(" - Topic").into()], "", picture(&t["header"]), ms))
}
/// A row of a playlist in the ordinary app.
fn video_row(r: &Value) -> Option<Value> {
    let ms = r["lengthSeconds"].as_str().and_then(|s| s.parse::<u64>().ok()).map(|s| s * 1000).or_else(|| length(&text(&r["lengthText"])))?;
    Some(made(r["videoId"].as_str()?, &text(&r["title"]), vec![text(&r["shortBylineText"]).trim_end_matches(" - Topic").into()], "", picture(&r["thumbnail"]), ms))
}

pub fn songs_in(screen: &Value) -> Vec<Value> {
    let mut out = Vec::new();
    walk(screen, &mut |k, v| if let Some(s) = match k { "musicResponsiveListItemRenderer" => music_row(v), "tileRenderer" => tile_song(v), "playlistVideoRenderer" => video_row(v), _ => None } { out.push(s); });
    out
}
pub fn playlists_in(screen: &Value) -> Vec<Row> {
    let mut out = Vec::new();
    walk(screen, &mut |k, v| {
        let (id, name, art) = match k {
            "musicTwoRowItemRenderer" => (v["navigationEndpoint"]["browseEndpoint"]["browseId"].as_str(), text(&v["title"]), picture(v)),
            "tileRenderer" => (first(&v["onSelectCommand"], "browseId").or_else(|| first(&v["onSelectCommand"], "playlistId")), text(&v["metadata"]["tileMetadataRenderer"]["title"]), picture(&v["header"])),
            _ => return,
        };
        let Some(id) = id else { return };
        let id = if ["PL", "RD", "OLAK", "LM", "LL"].iter().any(|p| id.starts_with(p)) { format!("VL{id}") } else { id.into() };
        if !name.is_empty() && id.len() < 400 && (id.starts_with("VL") || id.starts_with("MPRE")) { out.push(Row { id, name: clip(&name, 500), art }); }
    });
    let mut seen = HashSet::new();
    out.retain(|r| seen.insert(r.id.clone()));
    out
}
fn continuation(screen: &Value) -> Option<String> {
    let more = all(screen, "continuationItemRenderer").into_iter().find_map(|c| first(c, "token"));
    more.or_else(|| all(screen, "nextContinuationData").into_iter().find_map(|c| c["continuation"].as_str())).map(str::to_owned)
}

/// The names of the rows in a screen, for the log when nothing is found. Holds nothing personal.
pub fn shape(screen: &Value) -> String {
    let mut names: Vec<&str> = Vec::new();
    walk_names(screen, &mut names);
    names.sort_unstable();
    names.dedup();
    names.join(" ").chars().take(600).collect()
}
fn walk_names<'a>(v: &'a Value, out: &mut Vec<&'a str>) {
    match v {
        Value::Object(o) => for (k, v) in o { if k.ends_with("Renderer") || k.ends_with("ViewModel") { out.push(k); } walk_names(v, out); },
        Value::Array(a) => for v in a { walk_names(v, out); },
        _ => {}
    }
}

/// All songs of a list, over several answers if needed.
pub fn songs(client: &str, id: &str, token: Option<&str>) -> Result<Vec<Value>, String> {
    let mut screen = innertube(client, "browse", json!({"browseId": id}), token)?;
    let mut out = songs_in(&screen);
    if out.is_empty() { crate::log(&format!("no songs as {client} in: {}", shape(&screen))); }
    let mut seen_tokens = HashSet::new();
    while out.len() < MAX_SONGS {
        let Some(next) = continuation(&screen).filter(|t| seen_tokens.insert(t.clone())) else { break };
        crate::nap(150);
        screen = match innertube(client, "browse", json!({"continuation": next}), token) { Ok(s) => s, Err(e) => { crate::log(&format!("the rest of a list: {e}")); break; } };
        let more = songs_in(&screen);
        if more.is_empty() { break; }
        out.extend(more);
    }
    let mut seen = HashSet::new();
    out.retain(|s| seen.insert(s["id"].as_str().unwrap_or("").to_owned()));
    out.truncate(MAX_SONGS);
    Ok(out)
}
pub fn playlists(client: &str, id: &str, token: Option<&str>) -> Result<Vec<Row>, String> {
    let screen = innertube(client, "browse", json!({"browseId": id}), token)?;
    let out = playlists_in(&screen);
    if out.is_empty() { crate::log(&format!("no playlists as {client} in: {}", shape(&screen))); }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn lengths() {
        assert_eq!([length("3:07"), length("1:02:03"), length("LIVE"), length(""), length("7")], [Some(187_000), Some(3_723_000), None, None, None]);
    }
    #[test]
    fn a_song_of_youtube_music() {
        let run = |t: &str, id: &str| json!({"text": t, "navigationEndpoint": {"browseEndpoint": {"browseId": id}}});
        let column = |runs: Value| json!({"musicResponsiveListItemFlexColumnRenderer": {"text": {"runs": runs}}});
        let row = json!({"contents": [{"musicResponsiveListItemRenderer": {
            "thumbnail": {"thumbnails": [{"url": "https://lh3.googleusercontent.com/a=w60-h60", "width": 60}]}, "playlistItemData": {"videoId": "v1"},
            "flexColumns": [column(json!([{"text": "APT."}])), column(json!([run("ROSÉ", "UC1"), {"text": " & "}, run("Bruno Mars", "UC2")])), column(json!([run("rosie", "MPREb_1")]))],
            "fixedColumns": [{"musicResponsiveListItemFixedColumnRenderer": {"text": {"runs": [{"text": "2:54"}]}}}]}},
            {"musicResponsiveListItemRenderer": {"flexColumns": []}}]});
        assert_eq!(songs_in(&row), vec![json!({"id": "v1", "title": "APT.", "artists": ["ROSÉ", "Bruno Mars"], "album": "rosie", "durationMs": 174000, "artUrl": "https://lh3.googleusercontent.com/a=w544-h544-l90-rj"})]);
    }
    #[test]
    fn tiles_of_the_tv_app() {
        let song = json!({"tileRenderer": {"contentType": "TILE_CONTENT_TYPE_VIDEO", "contentId": "v2", "header": {"x": {"thumbnailOverlayTimeStatusRenderer": {"text": {"simpleText": "4:00"}}}},
            "metadata": {"tileMetadataRenderer": {"title": {"simpleText": "Song"}, "lines": [{"lineRenderer": {"items": [{"lineItemRenderer": {"text": {"runs": [{"text": "Band - Topic"}]}}}]}}]}}}});
        assert_eq!(songs_in(&song), vec![json!({"id": "v2", "title": "Song", "artists": ["Band"], "durationMs": 240000, "artUrl": "https://i.ytimg.com/vi/v2/hqdefault.jpg"})]);
        let list = json!({"tileRenderer": {"onSelectCommand": {"browseEndpoint": {"browseId": "VLPL1"}}, "metadata": {"tileMetadataRenderer": {"title": {"simpleText": "Mine"}}}}});
        assert_eq!(playlists_in(&json!([list.clone(), list])), vec![Row { id: "VLPL1".into(), name: "Mine".into(), art: String::new() }]);
    }
    /// Asks the real YouTube: cargo test -- --ignored
    #[test]
    #[ignore]
    fn youtube_still_answers_like_this() {
        let lists = playlists("WEB_REMIX", "FEmusic_home", None).unwrap();
        assert!(!lists.is_empty());
        let found = songs("WEB_REMIX", &lists[0].id, None).unwrap();
        println!("{} lists, {} songs in the first", lists.len(), found.len());
        assert!(found.len() > 5);
        let s = crate::net::sound(found[0]["id"].as_str().unwrap()).unwrap();
        assert!(s.size > 1_000_000 && crate::net::piece(&s, s.size - 1000).unwrap().len() == 1000);
    }
}
