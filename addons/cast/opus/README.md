[opus-decoder 0.1.1](https://crates.io/crates/opus-decoder) from [TadeuszWolfGang/Rusopus](https://github.com/TadeuszWolfGang/Rusopus), MIT or Apache-2.0,
a port of libopus (BSD, see LICENSE.libopus). Changed for Quint:

- The code between `#region agent log` and `#endregion` is gone. It tried to write log files for nearly every packet.
- `flat_fft_forward` in `src/celt/kiss_fft.rs` is a fast transform now, not a plain sum: about 60 times less work, and the same sound up to rounding.
- `src/compare.rs`, which only the crate's own tools use, is left out.
