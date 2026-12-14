//! Capture pixel formats and where each ADC's samples sit in the pixel word (measured, docs/11 §5).
//!
//! RG10: one little-endian 32-bit word per sample instant, 2:10:10:10 with bits 31:30 always 1, packed
//! as R:G:B = ADC2:ADC0:ADC1 (bits 20-29 / 10-19 / 0-9; with Component input Pb / Y / Pr). ADC1/ADC2 arrive with
//! 2x scale and their lowest bit always 0. Y16: ADC0 only, 10 bits MSB-aligned in 16.
//! RGB24 (the SDK's `RGB `): three bytes per sample instant, ADC1:ADC0:ADC2, each the top 8 bits of
//! its 10-bit code (plain truncation, measured bit-exact, docs/11 §5).

use serde::{Deserialize, Serialize};

pub const fn fourcc(s: &[u8; 4]) -> u32 {
    (s[0] as u32) | (s[1] as u32) << 8 | (s[2] as u32) << 16 | (s[3] as u32) << 24
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub enum Format {
    Y16,
    Rgb10,
    /// All three ADCs at 8 bits: 3 bytes per sample, so 120 MSPS fits the PCIe link.
    Rgb24,
}

/// What the card delivers over PCIe Gen2 x1 (docs/11 §4): at most this many bytes per second...
pub const LINK_BYTES_PER_S: f64 = 411e6;
/// ...and at most this many samples per second, whichever binds first (1-2 byte formats).
pub const LINK_SAMPLES_PER_S: f64 = 186e6;

#[derive(Clone, Copy, Debug)]
pub struct Field {
    pub name: &'static str,
    pub lsb: u32,
    pub bits: u32,
}

const fn f(name: &'static str, lsb: u32, bits: u32) -> Field {
    Field { name, lsb, bits }
}

impl Format {
    pub fn name(self) -> &'static str {
        match self {
            Format::Y16 => "y16",
            Format::Rgb10 => "rgb10",
            Format::Rgb24 => "rgb24",
        }
    }

    pub fn fourcc(self) -> u32 {
        match self {
            Format::Y16 => fourcc(b"Y16 "),
            Format::Rgb10 => fourcc(b"RG10"),
            Format::Rgb24 => fourcc(b"RGB "),
        }
    }

    pub fn bytes_per_pixel(self) -> usize {
        match self {
            Format::Y16 => 2,
            Format::Rgb10 => 4,
            Format::Rgb24 => 3,
        }
    }

    /// Bits per sample of each ADC field: a field holds the top `bits` bits of the 10-bit code.
    pub fn bits(self) -> u32 {
        match self {
            Format::Y16 | Format::Rgb10 => 10,
            Format::Rgb24 => 8,
        }
    }

    /// The card's input colour for this format: RGB (identity matrix, all three ADCs) or YUV (Y16: ADC0).
    pub fn is_rgb(self) -> bool {
        self != Format::Y16
    }

    /// Share of the card's PCIe delivery a stream at `rate_hz` needs: the time spent reading a
    /// frame over its period (measured: RG10 80 MSPS 0.78, 100 MSPS 0.97; RGB24 120 MSPS 0.88;
    /// Y16 160 MSPS 0.86). Above 1.0 the card skips frames.
    pub fn link_load(self, rate_hz: f64) -> f64 {
        rate_hz * (self.bytes_per_pixel() as f64 / LINK_BYTES_PER_S).max(1.0 / LINK_SAMPLES_PER_S)
    }

    /// Sample fields within the little-endian pixel word, named by ADC.
    pub fn fields(self) -> &'static [Field] {
        const Y16: &[Field] = &[f("adc0", 6, 10)];
        const RG10: &[Field] = &[f("adc0", 10, 10), f("adc1", 0, 10), f("adc2", 20, 10)];
        const RGB24: &[Field] = &[f("adc0", 8, 8), f("adc1", 0, 8), f("adc2", 16, 8)];
        match self {
            Format::Y16 => Y16,
            Format::Rgb10 => RG10,
            Format::Rgb24 => RGB24,
        }
    }

    pub fn min_stride(self, cx: usize) -> usize {
        (cx * self.bytes_per_pixel() + 3) & !3
    }
}

#[inline]
pub fn pixel_word(px: &[u8]) -> u32 {
    let mut w = 0u32;
    for (i, &b) in px.iter().enumerate().take(4) {
        w |= (b as u32) << (8 * i);
    }
    w
}

#[inline]
pub fn extract(word: u32, fld: &Field) -> u32 {
    (word >> fld.lsb) & ((1u64 << fld.bits) - 1) as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fourcc_codes() {
        // MWFOURCC('R','G','1','0') from MWFOURCC.h
        assert_eq!(Format::Rgb10.fourcc(), 0x3031_4752);
        assert_eq!(Format::Y16.fourcc(), 0x2036_3159);
        // MWFOURCC('R','G','B',' ')
        assert_eq!(Format::Rgb24.fourcc(), 0x2042_4752);
    }

    #[test]
    fn link_load_matches_measurements() {
        let l = |f: Format, r: f64| (f.link_load(r * 1e6) * 100.0).round();
        assert_eq!(l(Format::Rgb10, 80.0), 78.0);
        assert_eq!(l(Format::Rgb10, 100.0), 97.0);
        assert_eq!(l(Format::Rgb24, 120.0), 88.0);
        assert_eq!(l(Format::Y16, 160.0), 86.0);
        assert_eq!(l(Format::Y16, 80.0), 43.0);
    }

    #[test]
    fn rgb24_fields() {
        // Bytes ADC1, ADC0, ADC2 (measured byte order of the SDK's RGB24)
        let w = pixel_word(&[0x11, 0x22, 0x33]);
        let fl = Format::Rgb24.fields();
        assert_eq!([extract(w, &fl[0]), extract(w, &fl[1]), extract(w, &fl[2])], [0x22, 0x11, 0x33]);
    }

    #[test]
    fn rg10_fields() {
        // ADC0 = 1 in bits 10-19, ADC1 = 2 in bits 0-9, ADC2 = 3 in bits 20-29 (mux sweep on the card)
        let word: u32 = 0xC000_0000 | 3 << 20 | 1 << 10 | 2;
        let w = pixel_word(&word.to_le_bytes());
        let fl = Format::Rgb10.fields();
        assert_eq!([extract(w, &fl[0]), extract(w, &fl[1]), extract(w, &fl[2])], [1, 2, 3]);
        let y = pixel_word(&(500u16 << 6).to_le_bytes());
        assert_eq!(extract(y, &Format::Y16.fields()[0]), 500);
    }
}
