//! Windows: LibMWCapture.dll plus the driver's hidden KS properties (docs/07).

pub mod audio;
pub mod device;
pub mod diag;
pub mod ks;
pub mod sdk;
pub mod stream;

pub use audio::{AudioBlock, AudioFormat, AudioSink, AudioStream, AudioSummary, LockInfo, LockedSink};
pub use device::{list, Armed, Device, DeviceInfo, Selector};
pub use stream::{FrameRef, FrameSink, Geometry, Stream, StreamOptions, Summary};
