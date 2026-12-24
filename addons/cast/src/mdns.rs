// SPDX-License-Identifier: GPL-3.0-or-later
//! Bonjour, as much as AirPlay needs: tells phones that this speaker is here, and finds the remote control of the
//! phone that plays.
use std::net::{IpAddr, Ipv4Addr, SocketAddr, UdpSocket};
use std::sync::{Arc, OnceLock};

use crate::state;

const GROUP: (Ipv4Addr, u16) = (Ipv4Addr::new(224, 0, 0, 251), 5353);
const A: u16 = 1;
const PTR: u16 = 12;
const TXT: u16 = 16;
const SRV: u16 = 33;
const ANY: u16 = 255;
/// As Shairport Sync announces itself: titles, covers and progress (md), open or RSA (et), PCM or Apple Lossless (cn).
const ABOUT: [&str; 17] = ["sf=0x4", "fv=76400.10", "am=Quint", "vs=105.1", "tp=TCP,UDP", "vn=65537", "md=0,1,2", "ss=16", "sr=44100", "da=true", "sv=false", "et=0,1", "ek=1", "cn=0,1", "ch=2", "txtvers=1", "pw=false"];

static SOCKET: OnceLock<Arc<UdpSocket>> = OnceLock::new();

type Name = Vec<Vec<u8>>;
fn name(parts: &[&str]) -> Name { parts.iter().map(|p| p.as_bytes().to_vec()).collect() }
fn same(a: &Name, b: &Name) -> bool { a.len() == b.len() && a.iter().zip(b).all(|(x, y)| x.eq_ignore_ascii_case(y)) }

struct Me { service: Name, instance: Name, host: Name, port: u16, address: Ipv4Addr }
fn me() -> Option<Me> {
    let probe = UdpSocket::bind((Ipv4Addr::UNSPECIFIED, 0)).ok()?;
    probe.connect(GROUP).ok()?;
    let IpAddr::V4(address) = probe.local_addr().ok()?.ip() else { return None };
    if address.is_unspecified() { return None; }
    let s = state();
    let id: String = s.id.iter().map(|b| format!("{b:02X}")).collect();
    // A label holds 63 bytes.
    let mut shown = s.name.clone();
    while shown.len() > 50 { shown.pop(); }
    let service = name(&["_raop", "_tcp", "local"]);
    let mut instance = vec![format!("{id}@{shown}").into_bytes()];
    instance.extend(service.clone());
    Some(Me { service, instance, host: name(&[&format!("quint-{id}"), "local"]), port: s.port, address })
}

fn put_name(out: &mut Vec<u8>, n: &Name) {
    for l in n { out.push(l.len().min(63) as u8); out.extend(&l[..l.len().min(63)]); }
    out.push(0);
}
fn record(out: &mut Vec<u8>, n: &Name, kind: u16, class: u16, ttl: u32, data: &[u8]) {
    put_name(out, n);
    out.extend(kind.to_be_bytes());
    out.extend(class.to_be_bytes());
    out.extend(ttl.to_be_bytes());
    out.extend((data.len() as u16).to_be_bytes());
    out.extend(data);
}
/// Everything about this speaker. `to` is who asked the old way, with a port of their own: they want their question back.
fn about(m: &Me, ttl: u32, to: Option<(u16, &(Name, u16))>) -> Vec<u8> {
    let own = if to.is_some() { 1 } else { 0x8001 };
    let mut out = to.map_or(0, |t| t.0).to_be_bytes().to_vec();
    out.extend([0x84, 0, 0, u8::from(to.is_some()), 0, 4, 0, 0, 0, 0]);
    if let Some((_, (n, kind))) = to { put_name(&mut out, n); out.extend(kind.to_be_bytes()); out.extend(1u16.to_be_bytes()); }
    let mut d = Vec::new();
    put_name(&mut d, &m.instance);
    record(&mut out, &m.service, PTR, 1, ttl, &d);
    d = vec![0, 0, 0, 0];
    d.extend(m.port.to_be_bytes());
    put_name(&mut d, &m.host);
    record(&mut out, &m.instance, SRV, own, ttl.min(120), &d);
    d = ABOUT.iter().flat_map(|t| std::iter::once(t.len() as u8).chain(t.bytes())).collect();
    record(&mut out, &m.instance, TXT, own, ttl, &d);
    record(&mut out, &m.host, A, own, ttl.min(120), &m.address.octets());
    out
}

fn read_name(p: &[u8], at: &mut usize) -> Option<Name> {
    let (mut i, mut jumped, mut jumps, mut out) = (*at, false, 0, Name::new());
    loop {
        let n = usize::from(*p.get(i)?);
        if n & 0xc0 == 0xc0 {
            let to = (n & 0x3f) << 8 | usize::from(*p.get(i + 1)?);
            if !jumped { *at = i + 2; }
            jumped = true;
            jumps += 1;
            if jumps > 16 { return None; }
            i = to;
        } else if n == 0 {
            if !jumped { *at = i + 1; }
            return Some(out);
        } else {
            if n > 63 || out.len() > 32 { return None; }
            out.push(p.get(i + 1..i + 1 + n)?.to_vec());
            i += n + 1;
        }
    }
}
fn number(p: &[u8], at: &mut usize) -> Option<u16> { let v = u16::from_be_bytes(p.get(*at..*at + 2)?.try_into().ok()?); *at += 2; Some(v) }

enum Heard { Questions(u16, Vec<(Name, u16)>), Services(Vec<(Name, u16)>) }
fn read(p: &[u8]) -> Option<Heard> {
    let mut at = 0;
    let id = number(p, &mut at)?;
    let flags = number(p, &mut at)?;
    let mut n = [0; 4];
    for v in &mut n { *v = number(p, &mut at)?; }
    let mut questions = Vec::new();
    for _ in 0..n[0] { let q = read_name(p, &mut at)?; questions.push((q, number(p, &mut at)?)); at += 2; }
    if flags & 0x8000 == 0 { return Some(Heard::Questions(id, questions)); }
    let mut services = Vec::new();
    for _ in 0..n[1..].iter().map(|v| u32::from(*v)).sum() {
        let Some(owner) = read_name(p, &mut at) else { break };
        let Some(kind) = number(p, &mut at) else { break };
        at += 6;
        let Some(size) = number(p, &mut at) else { break };
        let Some(d) = p.get(at..at + usize::from(size)) else { break };
        if kind == SRV && d.len() > 6 { services.push((owner, u16::from_be_bytes([d[4], d[5]]))); }
        at += usize::from(size);
    }
    Some(Heard::Services(services))
}

fn remote(id: &str) -> Name { name(&[&format!("iTunes_Ctrl_{id}"), "_dacp", "_tcp", "local"]) }

fn heard(s: &UdpSocket, p: &[u8], from: SocketAddr) {
    match read(p) {
        Some(Heard::Questions(id, all)) => {
            let Some(m) = me() else { return };
            let list = name(&["_services", "_dns-sd", "_udp", "local"]);
            for q in &all {
                if matches!(q.1, PTR | ANY) && same(&q.0, &list) {
                    let mut out = vec![0, 0, 0x84, 0, 0, 0, 0, 1, 0, 0, 0, 0];
                    let mut d = Vec::new();
                    put_name(&mut d, &m.service);
                    record(&mut out, &list, PTR, 1, 4500, &d);
                    let _ = s.send_to(&out, GROUP);
                }
            }
            let mine = |q: &&(Name, u16)| match q.1 {
                PTR => same(&q.0, &m.service),
                SRV | TXT => same(&q.0, &m.instance),
                A => same(&q.0, &m.host),
                ANY => [&m.service, &m.instance, &m.host].iter().any(|n| same(&q.0, n)),
                _ => false,
            };
            if let Some(q) = all.iter().find(mine) {
                let _ = if from.port() == GROUP.1 { s.send_to(&about(&m, 4500, None), GROUP) } else { s.send_to(&about(&m, 10, Some((id, q))), from) };
            }
        }
        Some(Heard::Services(all)) => {
            let mut s = state();
            let Some(p) = &mut s.session else { return };
            let Some((id, _)) = &p.remote else { return };
            // Only the phone itself says where its remote control is.
            if IpAddr::V4(p.phone) != from.ip() { return; }
            if let Some((_, port)) = all.iter().find(|(n, _)| same(n, &remote(id))) { p.remote_port = Some(*port); }
        }
        None => {}
    }
}

/// Asks where the remote control of the phone is, unless that is known.
pub fn ask() {
    let wanted = state().session.as_ref().filter(|p| p.remote_port.is_none()).and_then(|p| p.remote.as_ref().map(|r| remote(&r.0)));
    let (Some(n), Some(s)) = (wanted, SOCKET.get()) else { return };
    let mut q = vec![0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0];
    put_name(&mut q, &n);
    q.extend(SRV.to_be_bytes());
    q.extend(1u16.to_be_bytes());
    let _ = s.send_to(&q, GROUP);
}

pub fn start(socket: UdpSocket) {
    let socket = Arc::new(socket);
    if SOCKET.set(socket.clone()).is_err() { return; }
    std::thread::spawn(move || {
        let mut b = [0u8; 9000];
        loop { match socket.recv_from(&mut b) { Ok((n, from)) if crate::at_home(from.ip()) => heard(&socket, &b[..n], from), Ok(_) => {} Err(_) => crate::nap(200) } }
    });
    std::thread::spawn(move || for second in 0u64.. {
        // The network may come later, so this device says that it is here again and again.
        if second < 3 || second % 60 == 0 { hello(); }
        ask();
        crate::nap(1000);
    });
}
fn tell(ttl: u32) { if let (Some(s), Some(m)) = (SOCKET.get(), me()) { let _ = s.send_to(&about(&m, ttl, None), GROUP); } }
pub fn hello() { tell(4500); }
pub fn bye() { tell(0); }

#[cfg(test)]
mod tests {
    use super::*;
    fn sample() -> Me { let service = name(&["_raop", "_tcp", "local"]); let mut instance = name(&["020000000001@PS5"]); instance.extend(service.clone()); Me { service, instance, host: name(&["quint-1", "local"]), port: 38614, address: Ipv4Addr::new(192, 168, 1, 9) } }

    #[test]
    fn what_is_said_can_be_read() {
        let m = sample();
        let Some(Heard::Services(s)) = read(&about(&m, 4500, None)) else { panic!() };
        assert!(s.len() == 1 && same(&s[0].0, &m.instance) && s[0].1 == 38614);
        let q = (m.service.clone(), PTR);
        let old = about(&m, 10, Some((77, &q)));
        assert_eq!(old[..6], [0, 77, 0x84, 0, 0, 1]);
        assert!(matches!(read(&old), Some(Heard::Services(s)) if s.len() == 1));
    }
    #[test]
    fn shortened_names_and_nonsense() {
        // A question for _raop._tcp.local, and one that points back to its end.
        let mut p = vec![0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0];
        put_name(&mut p, &name(&["_RAOP", "_tcp", "local"]));
        p.extend([0, 12, 0, 1, 1, b'x', 0xc0, 18, 0, 33, 0, 1]);
        let Some(Heard::Questions(_, q)) = read(&p) else { panic!() };
        assert!(same(&q[0].0, &name(&["_raop", "_tcp", "local"])) && same(&q[1].0, &name(&["x", "_tcp", "local"])));
        assert!(read(&[0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xc0, 12]).is_none(), "a name that points to itself");
        let whole = about(&sample(), 1, None);
        for n in 0..whole.len() { let _ = read(&whole[..n]); }
        let mut x = 1u32;
        for _ in 0..20000 { let mut w = whole.clone(); for _ in 0..4 { x = x.wrapping_mul(1_103_515_245).wrapping_add(12345); let i = (x >> 8) as usize % w.len(); w[i] = (x >> 24) as u8; } let _ = read(&w); }
    }
}
