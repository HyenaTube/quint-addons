// SPDX-License-Identifier: GPL-3.0-or-later
//! Fetches album covers, which mostly live behind https. Everything else of this addon is C++.
use std::ffi::{c_char, CStr};
use std::io::Read;
use std::time::Duration;

const MOST: u64 = 8 << 20;

fn fetch(url: &str) -> Option<Vec<u8>> {
    #[allow(deprecated)]
    let _ = rustls::crypto::ring::default_provider().install_default();
    // Covers from a phone in the home network come over plain http.
    let agent: ureq::Agent = ureq::Agent::config_builder().user_agent("quint/1").timeout_global(Some(Duration::from_secs(15))).build().into();
    let mut out = vec![];
    agent.get(url).call().ok()?.body_mut().as_reader().take(MOST + 1).read_to_end(&mut out).ok()?;
    (!out.is_empty() && out.len() as u64 <= MOST).then_some(out)
}

/// The file at an address, or null. To be given back to `quint_gta6_free`.
///
/// # Safety
/// `url` is a C string and `length` can be written.
#[no_mangle]
pub unsafe extern "C" fn quint_gta6_fetch(url: *const c_char, length: *mut usize) -> *mut u8 {
    let url = unsafe { CStr::from_ptr(url) }.to_string_lossy().into_owned();
    // On a thread of Rust's own, whose stack is large enough for TLS.
    let got = std::thread::Builder::new().stack_size(2 << 20).spawn(move || fetch(&url)).ok().and_then(|t| t.join().ok()).flatten();
    let Some(b) = got else { return std::ptr::null_mut() };
    unsafe { *length = b.len() };
    Box::into_raw(b.into_boxed_slice()).cast()
}

/// # Safety
/// Both come from one call of `quint_gta6_fetch`.
#[no_mangle]
pub unsafe extern "C" fn quint_gta6_free(at: *mut u8, length: usize) {
    if !at.is_null() { drop(unsafe { Box::from_raw(std::ptr::slice_from_raw_parts_mut(at, length)) }); }
}

#[cfg(test)]
mod tests {
    #[test]
    fn nothing_there() { assert!(super::fetch("http://127.0.0.1:9/a.png").is_none() && super::fetch("nonsense").is_none()); }
    #[test]
    #[ignore = "asks a real server"]
    fn over_https() { assert!(super::fetch("https://raw.githubusercontent.com/github/explore/main/topics/rust/rust.png").unwrap().starts_with(b"\x89PNG")); }
}
