//! The transfer image of a frame on Linux: the sealed memfd that the frame draws into, which travels as `SCM_RIGHTS`
//! ancillary data with the line of its image envelope (core docs/spec/native-surfaces.md#image-frames-on-linux).

use crate::frame::{CFrame, Frame};
use std::os::fd::{BorrowedFd, OwnedFd};

unsafe extern "C" {
    fn frame_descriptor(frame: *mut CFrame) -> i32;
}

impl Frame {
    /// The sealed memfd of the frame, which the frame owns while it exists.
    pub fn descriptor(&self) -> BorrowedFd<'_> {
        // SAFETY: the native frame owns the descriptor and closes it only in frame_drop, after the borrow of self ended.
        unsafe { BorrowedFd::borrow_raw(frame_descriptor(self.ptr)) }
    }

    /// The lease mode of core does not exist on Linux, so the host holds no target of a frame.
    pub fn hold(&self, _id: u32) -> Result<(), String> {
        Err(crate::platform::linux::unsupported::image_lease())
    }

    /// The lease mode of core does not exist on Linux, so the host releases no target of a frame.
    pub fn release(&self, _id: u32) -> Result<(), String> {
        Err(crate::platform::linux::unsupported::image_lease())
    }
}

/// The token of the image envelope of the frame, `{"kind":"memfd"}`, and a duplicate of its memfd, which the transport
/// sends with the line of the envelope and closes after the send. The frame has one target, which no lease holds.
pub(crate) fn image_token(frame: &Frame) -> Result<crate::frame::ImageToken, String> {
    let descriptor: OwnedFd = frame
        .descriptor()
        .try_clone_to_owned()
        .map_err(|error| format!("duplicate the memfd of the frame: {error}"))?;
    Ok(crate::frame::ImageToken {
        token: serde_json::json!({"kind": "memfd"}),
        descriptor: Some(descriptor),
        surface: 0,
    })
}
