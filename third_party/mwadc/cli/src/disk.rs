//! Free space per drive, for the status line's "time left".

use std::os::windows::ffi::OsStrExt;
use std::path::{Path, PathBuf};

use windows_sys::Win32::Storage::FileSystem::{GetDiskFreeSpaceExW, GetVolumePathNameW};

fn wide(p: &Path) -> Vec<u16> {
    p.as_os_str().encode_wide().chain(std::iter::once(0)).collect()
}

/// The directory a file is written in (absolute).
fn dir_of(file: &Path) -> PathBuf {
    let abs = std::path::absolute(file).unwrap_or_else(|_| file.to_path_buf());
    abs.parent().map(Path::to_path_buf).unwrap_or(abs)
}

/// Root of the volume holding `file` (`D:\`, or a mount point), to group files by drive.
pub fn volume_of(file: &Path) -> PathBuf {
    let d = dir_of(file);
    let mut buf = [0u16; 1024];
    let ok = unsafe { GetVolumePathNameW(wide(&d).as_ptr(), buf.as_mut_ptr(), buf.len() as u32) };
    if ok == 0 {
        return d;
    }
    let n = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
    PathBuf::from(String::from_utf16_lossy(&buf[..n]))
}

/// Bytes free for this user on the volume at `root`.
pub fn free_bytes(root: &Path) -> Option<u64> {
    let mut free = 0u64;
    let ok = unsafe { GetDiskFreeSpaceExW(wide(root).as_ptr(), &mut free, std::ptr::null_mut(), std::ptr::null_mut()) };
    (ok != 0).then_some(free)
}
