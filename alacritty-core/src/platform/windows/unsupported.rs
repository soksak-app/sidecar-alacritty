//! The operations that Windows does not implement yet. Each answers `<operation>: not implemented on windows`, so a caller
//! reports which operation is missing (docs/spec/alacritty-core.md#windows-platform).

/// The text of an operation that Windows does not implement.
pub(crate) fn unsupported(operation: &str) -> String {
    format!("{operation}: not implemented on windows")
}

pub mod frame {
    use crate::frame::Frame;

    /// The hold and the release of a target of a frame, which only the lease mode of core asks for. Windows has no lease
    /// mode (core docs/spec/native-surfaces.md#image-frames-on-windows): a host of Windows copies each frame and answers
    /// `consumed`.
    pub fn image_lease() -> String {
        "image lease is not implemented on windows".to_string()
    }

    impl Frame {
        /// The lease mode of core does not exist on Windows, so the host holds no target of a frame.
        pub fn hold(&self, _id: u32) -> Result<(), String> {
            Err(image_lease())
        }

        /// The lease mode of core does not exist on Windows, so the host releases no target of a frame.
        pub fn release(&self, _id: u32) -> Result<(), String> {
            Err(image_lease())
        }
    }

    /// The token of the image envelope of a frame, a section that Windows does not draw yet.
    pub(crate) fn image_token(
        _frame: &crate::frame::Frame,
    ) -> Result<crate::frame::ImageToken, String> {
        Err(super::unsupported("the image token of a frame"))
    }
}

/// The bytes that the master wrote and the child has not read.
pub fn pending_input(_master: &dyn portable_pty::MasterPty) -> Result<usize, String> {
    Err(unsupported("read PTY pending input"))
}

pub mod process_group {
    #[derive(Debug, Clone, Copy, PartialEq, Eq)]
    pub struct TerminalMember {
        pub member: crate::process_list::Member,
        pub parent: i32,
    }

    pub fn terminal(device: u32) -> Result<Vec<TerminalMember>, String> {
        Err(super::unsupported(&format!(
            "list the processes of terminal {device}"
        )))
    }

    pub fn controlling_terminal(pid: i32) -> Result<u32, String> {
        Err(super::unsupported(&format!(
            "read the terminal of process {pid}"
        )))
    }
}
