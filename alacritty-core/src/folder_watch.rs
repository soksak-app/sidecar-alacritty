//! The watch of a folder without recursion through the crate `notify` (FSEvents on macOS, inotify on Linux). The messaging folder of a
//! registration (`messaging.rs`) and the service folder that holds `endpoint.json` (`service.rs`) are
//! watched here, each by a watcher of its own. The file watch cases (`alacritty-core/tests/file_watch_cases.rs`) judge
//! this watch for the cases that each of them needs; the policy file needs cases that this watch fails, and is watched by
//! `platform/darwin/file_watch.rs` (`platform/linux/file_watch.rs` on Linux).

use notify::{RecursiveMode, Watcher};
use std::path::Path;

/// Watches `folder` without recursion through a watcher of its own and gives each report to `report`, on the thread of
/// the watcher; dropping the watcher ends the watch. A change made right after this returns is reported, which the cases
/// of `alacritty-core/tests/fixtures/file-watch/sidecar-cases.json` judge in 50 rounds each.
pub fn watch_folder(
    folder: &Path,
    report: impl Fn(notify::Result<notify::Event>) + Send + 'static,
) -> notify::Result<notify::RecommendedWatcher> {
    let mut watcher = notify::recommended_watcher(report)?;
    watcher.watch(folder, RecursiveMode::NonRecursive)?;
    Ok(watcher)
}
