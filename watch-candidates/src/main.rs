//! Runs the file watch cases against each candidate backend of this build and prints one line per case and candidate:
//! `<candidate>\t<case>\tpass` or `<candidate>\t<case>\tfail\t<reason>`. Arguments: the case file, then the case ids to
//! run (every case when none is named).

#[allow(dead_code)]
#[path = "../../alacritty-core/tests/file_watch/runner.rs"]
mod runner;

#[cfg(target_os = "macos")]
#[allow(dead_code)]
#[path = "../../alacritty-core/src/platform/darwin/file_watch.rs"]
mod own_file_watch;

use runner::{Backend, Changed};
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, Ordering};

/// Where a watch of one path is placed: a folder is watched itself with its recursion; a file, or a path that does not
/// exist, is watched through its folder without recursion, and only the events that name the path count. This is how
/// the sidecar watches the policy file, `endpoint.json` and the messaging folder with one watcher for each.
fn placement(path: &Path, recursive: bool) -> Result<(PathBuf, bool, Option<PathBuf>), String> {
    if path.is_dir() {
        return Ok((path.to_path_buf(), recursive, None));
    }
    let folder = path
        .parent()
        .ok_or_else(|| format!("{} has no folder", path.display()))?;
    Ok((folder.to_path_buf(), false, Some(path.to_path_buf())))
}

macro_rules! notify_candidate {
    ($module:ident, $krate:ident) => {
        mod $module {
            use super::*;
            use $krate::Watcher;

            /// One watcher of `notify` for each watch.
            pub struct Candidate {
                changed: Changed,
                next: AtomicU64,
                watches: Mutex<HashMap<String, $krate::RecommendedWatcher>>,
            }

            pub fn new(changed: Changed) -> Result<Box<dyn Backend>, String> {
                Ok(Box::new(Candidate {
                    changed,
                    next: AtomicU64::new(0),
                    watches: Mutex::new(HashMap::new()),
                }))
            }

            impl Backend for Candidate {
                fn watch(&self, paths: &[PathBuf], recursive: bool) -> Result<String, String> {
                    let [path] = paths else {
                        return Err("the candidate watches one path in each watch".into());
                    };
                    let (target, recursive, only) = placement(path, recursive)?;
                    let name = format!("w{}", self.next.fetch_add(1, Ordering::SeqCst));
                    let changed = self.changed.clone();
                    let named = name.clone();
                    let mut watcher = $krate::recommended_watcher(
                        move |report: $krate::Result<$krate::Event>| match report {
                            Ok(event) => {
                                let counts = match &only {
                                    Some(file) => {
                                        event.need_rescan()
                                            || event.paths.iter().any(|changed| changed == file)
                                    }
                                    None => true,
                                };
                                if counts {
                                    changed(&named);
                                }
                            }
                            Err(error) => eprintln!("{named}: {error}"),
                        },
                    )
                    .map_err(|error| error.to_string())?;
                    let mode = if recursive {
                        $krate::RecursiveMode::Recursive
                    } else {
                        $krate::RecursiveMode::NonRecursive
                    };
                    watcher
                        .watch(&target, mode)
                        .map_err(|error| error.to_string())?;
                    self.watches.lock().unwrap().insert(name.clone(), watcher);
                    Ok(name)
                }

                fn unwatch(&self, watch: &str) -> Result<(), String> {
                    self.watches
                        .lock()
                        .unwrap()
                        .remove(watch)
                        .map(drop)
                        .ok_or_else(|| format!("no watch {watch}"))
                }

                fn held(&self) -> Result<Vec<PathBuf>, String> {
                    Err("notify has no read of the held paths".into())
                }

                fn close(self: Box<Self>) -> Result<(), String> {
                    self.watches.lock().unwrap().clear();
                    Ok(())
                }
            }
        }
    };
}

notify_candidate!(notify8_candidate, notify8);
notify_candidate!(notify9_candidate, notify9);

#[cfg(target_os = "macos")]
mod own_candidate {
    use super::*;
    use std::sync::Arc;

    /// The kqueue watch of one file of the sidecar (`alacritty-core/src/platform/darwin/file_watch.rs`), one for each
    /// watch.
    pub struct Candidate {
        changed: Changed,
        next: AtomicU64,
        stops: Mutex<HashMap<String, Box<dyn FnOnce() + Send>>>,
    }

    pub fn new(changed: Changed) -> Result<Box<dyn Backend>, String> {
        Ok(Box::new(Candidate {
            changed,
            next: AtomicU64::new(0),
            stops: Mutex::new(HashMap::new()),
        }))
    }

    impl Backend for Candidate {
        fn watch(&self, paths: &[PathBuf], _recursive: bool) -> Result<String, String> {
            let [path] = paths else {
                return Err("the candidate watches one path in each watch".into());
            };
            let name = format!("w{}", self.next.fetch_add(1, Ordering::SeqCst));
            let changed = self.changed.clone();
            let named = name.clone();
            let failed_name = name.clone();
            let stop = own_file_watch::watch_file(
                path,
                Arc::new(move |_changes: &[own_file_watch::Change]| changed(&named)),
                Arc::new(move |error: String| eprintln!("{failed_name}: {error}")),
            )?;
            self.stops.lock().unwrap().insert(name.clone(), stop);
            Ok(name)
        }

        fn unwatch(&self, watch: &str) -> Result<(), String> {
            let stop = self
                .stops
                .lock()
                .unwrap()
                .remove(watch)
                .ok_or_else(|| format!("no watch {watch}"))?;
            stop();
            Ok(())
        }

        fn held(&self) -> Result<Vec<PathBuf>, String> {
            Err("the kqueue watch of one file has no read of the held paths".into())
        }

        fn close(self: Box<Self>) -> Result<(), String> {
            let stops: Vec<_> = self
                .stops
                .lock()
                .unwrap()
                .drain()
                .map(|(_, stop)| stop)
                .collect();
            for stop in stops {
                stop();
            }
            Ok(())
        }
    }
}

fn main() {
    let mut arguments = std::env::args().skip(1);
    let cases = PathBuf::from(arguments.next().expect("the case file"));
    let only: Vec<String> = arguments.collect();
    let only: Vec<&str> = only.iter().map(String::as_str).collect();
    let only = (!only.is_empty()).then_some(only.as_slice());
    let backend = if cfg!(feature = "kqueue") {
        "KqueueWatcher"
    } else {
        "default watcher"
    };
    let mut candidates: Vec<(String, runner::NewBackend)> = vec![
        (format!("notify 8.2.2 {backend}"), &notify8_candidate::new),
        (format!("notify 9.0.0 {backend}"), &notify9_candidate::new),
    ];
    #[cfg(target_os = "macos")]
    if !cfg!(feature = "kqueue") {
        candidates.push(("own kqueue file watch".into(), &own_candidate::new));
    }
    for (name, new_backend) in candidates {
        let results = runner::run_cases(&cases, only, new_backend).expect("run the cases");
        for (id, result) in results {
            match result {
                Ok(()) => println!("{name}\t{id}\tpass"),
                Err(reason) => {
                    println!("{name}\t{id}\tfail\t{}", reason.replace(['\t', '\n'], " "))
                }
            }
        }
    }
}
