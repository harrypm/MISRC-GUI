//! Line-in audio files: 24-bit PCM, mono or stereo, as WAV (`.wav`) or raw little-endian s24
//! (any other extension).
//!
//! The WAV header carries a 28-byte JUNK chunk where an RF64 `ds64` chunk fits: a file that grows
//! past 4 GiB (about 4 hours of stereo) is turned into RF64 when it is closed (EBU Tech 3306), as
//! recorders do; smaller files stay plain WAV.

use std::fs::File;
use std::io::{BufWriter, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

use anyhow::{anyhow, Context, Result};

pub const BITS: u16 = 24;
const HEADER_BYTES: u64 = 80;

pub struct AudioFile {
    pub path: PathBuf,
    w: BufWriter<File>,
    wav: bool,
    channels: u16,
    data_bytes: u64,
}

impl AudioFile {
    pub fn is_wav(path: &Path) -> bool {
        path.extension().and_then(|e| e.to_str()).is_some_and(|e| e.eq_ignore_ascii_case("wav"))
    }

    pub fn create(path: &Path, channels: u16) -> Result<AudioFile> {
        let f = File::create(path).with_context(|| format!("creating {}", path.display()))?;
        let mut a = AudioFile { path: path.to_path_buf(), w: BufWriter::with_capacity(1 << 20, f), wav: Self::is_wav(path), channels, data_bytes: 0 };
        if a.wav {
            // Placeholder; the real rate and sizes are written by `finish`.
            header(&mut a.w, 48000, channels, 0)?;
        }
        Ok(a)
    }

    /// Append sample frames: `samples` holds `channels` values per frame, left-justified 32-bit
    /// (as the card delivers them); the top 24 bits are written.
    pub fn write(&mut self, samples: &[i32]) -> Result<()> {
        for &v in samples {
            self.w.write_all(&v.to_le_bytes()[1..4])?;
        }
        self.data_bytes += samples.len() as u64 * 3;
        Ok(())
    }

    pub fn bytes(&self) -> u64 {
        self.data_bytes
    }

    pub fn finish(self, rate: u32) -> Result<()> {
        let path = self.path.clone();
        let mut f = self.w.into_inner().map_err(|e| anyhow!("{}: {e}", path.display()))?;
        if self.wav {
            if self.data_bytes % 2 == 1 {
                f.write_all(&[0])?; // RIFF chunks are padded to even sizes
            }
            f.seek(SeekFrom::Start(0))?;
            header(&mut f, rate, self.channels, self.data_bytes)?;
        }
        f.sync_all().with_context(|| format!("closing {}", path.display()))?;
        Ok(())
    }
}

/// The 80-byte header: RIFF/WAVE with JUNK, or RF64 with ds64 when the sizes need 64 bits.
fn header(w: &mut impl Write, rate: u32, channels: u16, data_bytes: u64) -> std::io::Result<()> {
    let riff = HEADER_BYTES - 8 + data_bytes + data_bytes % 2;
    let rf64 = riff > u32::MAX as u64;
    let block = channels * BITS / 8;
    if rf64 {
        w.write_all(b"RF64")?;
        w.write_all(&u32::MAX.to_le_bytes())?;
        w.write_all(b"WAVEds64")?;
        w.write_all(&28u32.to_le_bytes())?;
        w.write_all(&riff.to_le_bytes())?;
        w.write_all(&data_bytes.to_le_bytes())?;
        w.write_all(&(data_bytes / block as u64).to_le_bytes())?;
        w.write_all(&0u32.to_le_bytes())?; // no table
    } else {
        w.write_all(b"RIFF")?;
        w.write_all(&(riff as u32).to_le_bytes())?;
        w.write_all(b"WAVEJUNK")?;
        w.write_all(&28u32.to_le_bytes())?;
        w.write_all(&[0u8; 28])?;
    }
    w.write_all(b"fmt ")?;
    w.write_all(&16u32.to_le_bytes())?;
    w.write_all(&1u16.to_le_bytes())?; // PCM
    w.write_all(&channels.to_le_bytes())?;
    w.write_all(&rate.to_le_bytes())?;
    w.write_all(&(rate * block as u32).to_le_bytes())?;
    w.write_all(&block.to_le_bytes())?;
    w.write_all(&BITS.to_le_bytes())?;
    w.write_all(b"data")?;
    w.write_all(&(if rf64 { u32::MAX } else { data_bytes as u32 }).to_le_bytes())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn u32_at(v: &[u8], o: usize) -> u32 {
        u32::from_le_bytes(v[o..o + 4].try_into().unwrap())
    }

    #[test]
    fn wav_header() {
        let mut v = Vec::new();
        header(&mut v, 48000, 2, 1536).unwrap();
        assert_eq!(v.len() as u64, HEADER_BYTES);
        assert_eq!(&v[0..4], b"RIFF");
        assert_eq!(u32_at(&v, 4), 72 + 1536);
        assert_eq!(&v[12..16], b"JUNK");
        assert_eq!(&v[48..52], b"fmt ");
        assert_eq!(u32_at(&v, 60), 48000);
        assert_eq!(u32_at(&v, 64), 48000 * 6);
        assert_eq!(&v[72..76], b"data");
        assert_eq!(u32_at(&v, 76), 1536);
    }

    #[test]
    fn rf64_header() {
        let big = 5u64 << 30;
        let mut v = Vec::new();
        header(&mut v, 48000, 1, big).unwrap();
        assert_eq!(v.len() as u64, HEADER_BYTES);
        assert_eq!(&v[0..4], b"RF64");
        assert_eq!(&v[12..16], b"ds64");
        assert_eq!(u64::from_le_bytes(v[28..36].try_into().unwrap()), big);
        assert_eq!(u64::from_le_bytes(v[36..44].try_into().unwrap()), big / 3);
        assert_eq!(u32_at(&v, 76), u32::MAX);
    }

    #[test]
    fn writes_24_bit() {
        let dir = std::env::temp_dir().join(format!("mwadc-audio-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let p = dir.join("t.wav");
        let mut a = AudioFile::create(&p, 1).unwrap();
        a.write(&[0x1234_5600, -256]).unwrap();
        a.finish(48000).unwrap();
        let v = std::fs::read(&p).unwrap();
        assert_eq!(v.len(), 80 + 6);
        assert_eq!(&v[80..], &[0x56, 0x34, 0x12, 0xFF, 0xFF, 0xFF]);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
