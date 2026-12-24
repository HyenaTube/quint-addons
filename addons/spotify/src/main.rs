// SPDX-License-Identifier: GPL-3.0-or-later
//! On the PC. The console starts it from console.c.
fn main() {
    let dir = std::env::args().nth(1).unwrap_or_else(|| "/data/quint".into());
    std::process::exit(quint_spotify::run(&dir, None));
}
