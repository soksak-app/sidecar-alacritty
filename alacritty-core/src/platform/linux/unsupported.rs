//! The operations that Linux does not implement.

use portable_pty::MasterPty;

/// The bytes that the master wrote and the child has not read. A Linux master answers FIONREAD with the output of the
/// child, and the input queue of the slave is readable only through a descriptor of the slave; a write of the master
/// reaches that queue later, when a kernel worker moves it from the buffer of the PTY port, so no reading of the
/// queue states the bytes of a write that returned (docs/spec/alacritty-core.md#linux-platform).
pub fn pending_input(_master: &dyn MasterPty) -> Result<usize, String> {
    Err("read PTY pending input: not implemented on linux".to_string())
}

/// The hold and the release of a target of a frame, which only the lease mode of core asks for. Linux has no lease mode
/// (core docs/spec/native-surfaces.md#image-frames-on-linux): a host of Linux copies each frame and answers `consumed`.
pub fn image_lease() -> String {
    "image lease is not implemented on linux".to_string()
}
