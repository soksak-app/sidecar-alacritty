//! The transfer surface of a frame on macOS: the global IOSurface that the last draw drew into, which the image envelope
//! names by its identifier and nonce (core docs/spec/sidecars.md#image-envelope), and the pool of target surfaces that the
//! host holds in the lease mode of core (docs/spec/alacritty-core.md#lease-answers).

use crate::frame::{CFrame, Frame};

unsafe extern "C" {
    fn frame_id(frame: *mut CFrame) -> u32;
    fn frame_nonce(frame: *mut CFrame, buf: *mut u8);
    fn frame_hold(frame: *mut CFrame, id: u32) -> i32;
    fn frame_release(frame: *mut CFrame, id: u32) -> i32;
}

impl Frame {
    pub fn id(&self) -> u32 {
        unsafe { frame_id(self.ptr) }
    }

    pub fn nonce(&self) -> [u8; 16] {
        let mut buf = [0u8; 16];
        unsafe {
            frame_nonce(self.ptr, buf.as_mut_ptr());
        }
        buf
    }

    /// Marks the target surface `id` as held by the host, so no draw writes it until it is released.
    pub fn hold(&self, id: u32) -> Result<(), String> {
        match unsafe { frame_hold(self.ptr, id) } {
            0 => Ok(()),
            _ => Err(format!("the frame has no surface {id}")),
        }
    }

    /// Releases the target surface `id` that the host held.
    pub fn release(&self, id: u32) -> Result<(), String> {
        match unsafe { frame_release(self.ptr, id) } {
            0 => Ok(()),
            _ => Err(format!("the frame holds no surface {id}")),
        }
    }
}

/// The token of the image envelope of the frame: the global identifier and the nonce of its IOSurface, which the host looks
/// up. No descriptor travels with the envelope on macOS.
pub(crate) fn image_token(frame: &Frame) -> Result<crate::frame::ImageToken, String> {
    use base64::Engine as _;
    Ok(crate::frame::ImageToken {
        token: serde_json::json!({
            "kind": "iosurface-global",
            "id": frame.id(),
            "nonce": base64::engine::general_purpose::STANDARD.encode(frame.nonce()),
        }),
        descriptor: None,
        surface: frame.id(),
    })
}
