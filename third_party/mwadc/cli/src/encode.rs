//! RF sample file formats, picked by the file extension. Every format holds the card's 10-bit
//! samples (ADC1/ADC2 arrive with their lowest bit 0), unsigned codes 0..1023 with 512 at the
//! centre of the range:
//!
//! - `.s16`: signed 16-bit little-endian, `(code << 6) - 32768` (what vhs-decode reads by default)
//! - `.u16`: unsigned 16-bit little-endian, `code << 6`
//! - `.u8`:  unsigned 8-bit, the code rounded to 8 bits (`(code + 2) >> 2`, at most 255): half the
//!   size of 16-bit, at the cost of the two lowest bits (set the levels first: --inN-offset and
//!   --inN-digital-gain place the signal in the 8-bit window)
//! - `.lds`: 10-bit packed as the Domesday Duplicator writes it: 4 samples in 5 bytes, most
//!   significant bit first (`dddconv`'s packing; ld-decode and vhs-decode read it)

use std::path::Path;

use anyhow::{bail, Result};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SampleFormat {
    S16,
    U16,
    U8,
    Lds,
}

/// The 10-bit code a gap is filled with: the centre of the range (no signal).
pub const FILL_CODE: u16 = 512;

impl SampleFormat {
    pub const EXTENSIONS: &'static str = ".s16, .u16, .u8 or .lds";

    pub fn from_path(p: &Path) -> Result<SampleFormat> {
        let ext = p.extension().and_then(|e| e.to_str()).map(|e| e.to_ascii_lowercase()).unwrap_or_default();
        Ok(match ext.as_str() {
            "s16" => SampleFormat::S16,
            "u16" => SampleFormat::U16,
            "u8" => SampleFormat::U8,
            "lds" => SampleFormat::Lds,
            _ => bail!("{}: the RF file format comes from the extension: {}", p.display(), Self::EXTENSIONS),
        })
    }

    /// Bytes per sample (1.25 for the packed format).
    pub fn bytes_per_sample(self) -> f64 {
        match self {
            SampleFormat::S16 | SampleFormat::U16 => 2.0,
            SampleFormat::U8 => 1.0,
            SampleFormat::Lds => 1.25,
        }
    }

    /// Encoded size of `n` samples (`n` a multiple of 4 for `.lds`).
    pub fn bytes(self, n: usize) -> usize {
        match self {
            SampleFormat::S16 | SampleFormat::U16 => n * 2,
            SampleFormat::U8 => n,
            SampleFormat::Lds => n / 4 * 5,
        }
    }

    /// Append `codes` (10-bit) to `out`. For `.lds` the count must be a multiple of 4 (a frame
    /// always is: its 2048 lines make it one).
    pub fn encode(self, codes: &[u16], out: &mut Vec<u8>) {
        let start = out.len();
        out.resize(start + self.bytes(codes.len()), 0);
        let dst = &mut out[start..];
        match self {
            SampleFormat::S16 => {
                for (o, &c) in dst.chunks_exact_mut(2).zip(codes) {
                    o.copy_from_slice(&((((c & 0x3FF) as i32) << 6) - 32768).to_le_bytes()[..2]);
                }
            }
            SampleFormat::U16 => {
                for (o, &c) in dst.chunks_exact_mut(2).zip(codes) {
                    o.copy_from_slice(&((c & 0x3FF) << 6).to_le_bytes());
                }
            }
            SampleFormat::U8 => {
                for (o, &c) in dst.iter_mut().zip(codes) {
                    *o = (((c & 0x3FF) + 2) >> 2).min(255) as u8;
                }
            }
            SampleFormat::Lds => {
                debug_assert!(codes.len().is_multiple_of(4));
                for (o, q) in dst.chunks_exact_mut(5).zip(codes.chunks_exact(4)) {
                    let (a, b, c, d) = (q[0] & 0x3FF, q[1] & 0x3FF, q[2] & 0x3FF, q[3] & 0x3FF);
                    o.copy_from_slice(&[
                        (a >> 2) as u8,
                        ((a & 3) << 6 | b >> 4) as u8,
                        ((b & 0xF) << 4 | c >> 6) as u8,
                        ((c & 0x3F) << 2 | d >> 8) as u8,
                        d as u8,
                    ]);
                }
            }
        }
    }

    /// `n` samples of `FILL_CODE`, encoded.
    pub fn fill(self, n: usize, out: &mut Vec<u8>) {
        const CHUNK: usize = 4096;
        let codes = [FILL_CODE; CHUNK];
        let mut left = n;
        while left > 0 {
            let k = left.min(CHUNK);
            self.encode(&codes[..k], out);
            left -= k;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn enc(f: SampleFormat, c: &[u16]) -> Vec<u8> {
        let mut v = Vec::new();
        f.encode(c, &mut v);
        v
    }

    #[test]
    fn formats() {
        assert_eq!(enc(SampleFormat::S16, &[0, 512, 1023]), vec![0x00, 0x80, 0x00, 0x00, 0xC0, 0x7F]);
        assert_eq!(enc(SampleFormat::U16, &[0, 512, 1023]), vec![0x00, 0x00, 0x00, 0x80, 0xC0, 0xFF]);
        assert_eq!(enc(SampleFormat::U8, &[0, 1, 2, 512, 1021, 1022, 1023]), vec![0, 0, 1, 128, 255, 255, 255]);
        assert_eq!(SampleFormat::from_path(Path::new("x.LDS")).unwrap(), SampleFormat::Lds);
        assert!(SampleFormat::from_path(Path::new("x.raw")).is_err());
        assert!(SampleFormat::from_path(Path::new("x")).is_err());
    }

    /// Unpacking as ld-decode does (big-endian bit stream of 10-bit words) gives the codes back.
    #[test]
    fn lds_round_trip() {
        let codes: Vec<u16> = (0..64u16).map(|i| (i * 337 + 5) % 1024).collect();
        let b = enc(SampleFormat::Lds, &codes);
        assert_eq!(b.len(), 80);
        let mut back = Vec::new();
        for g in b.chunks_exact(5) {
            let w = g.iter().fold(0u64, |acc, &x| acc << 8 | x as u64);
            for k in (0..4).rev() {
                back.push(((w >> (k * 10)) & 0x3FF) as u16);
            }
        }
        assert_eq!(back, codes);
        // dddconv's own example: words 0x3FF, 0, 0x3FF, 0 -> FF C0 0F FC 00
        assert_eq!(enc(SampleFormat::Lds, &[0x3FF, 0, 0x3FF, 0]), vec![0xFF, 0xC0, 0x0F, 0xFC, 0x00]);
    }

    #[test]
    fn fill_is_centre() {
        let mut v = Vec::new();
        SampleFormat::S16.fill(5000, &mut v);
        assert_eq!(v.len(), 10_000);
        assert!(v.iter().all(|&b| b == 0));
        let mut v = Vec::new();
        SampleFormat::Lds.fill(8, &mut v);
        assert_eq!(v, enc(SampleFormat::Lds, &[512; 8]));
    }
}
