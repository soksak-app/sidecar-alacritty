//! The runner of the file watch cases (core docs/spec/file-watch.md#cases), copied as
//! `alacritty-core/tests/fixtures/file-watch/cases.json`. It performs each operation of a case on real files itself and
//! judges the events that a backend delivers. `alacritty-core/tests/file_watch_cases.rs` runs the backends that the
//! sidecar uses, and `watch-candidates` runs the candidate backends through the same file.

use serde::Deserialize;
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::fs::{File, OpenOptions};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, PoisonError};
use std::time::{Duration, Instant};

/// A backend as a case judges it. `watch` answers after the system holds every path; `held` answers the paths whose
/// system watch the backend holds; the function that the maker receives is called with the answer of the watch of each
/// event.
pub trait Backend {
    fn watch(&self, paths: &[PathBuf], recursive: bool) -> Result<String, String>;
    fn unwatch(&self, watch: &str) -> Result<(), String>;
    fn held(&self) -> Result<Vec<PathBuf>, String>;
    fn close(self: Box<Self>) -> Result<(), String>;
}

/// The function that a backend calls with the watch of each event.
pub type Changed = Arc<dyn Fn(&str) + Send + Sync>;

/// Makes a new backend for one case.
pub type NewBackend<'a> = &'a dyn Fn(Changed) -> Result<Box<dyn Backend>, String>;

/// The result of each case that ran, by its id.
pub type Results = Vec<(String, Result<(), String>)>;

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct CaseFile {
    #[allow(dead_code)]
    description: String,
    event_bound_ms: u64,
    settle_ms: u64,
    cases: Vec<Case>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Case {
    id: String,
    #[serde(default)]
    descriptor_limit: u64,
    steps: Vec<Step>,
}

#[derive(Deserialize, Default)]
#[serde(deny_unknown_fields, default)]
struct Step {
    op: String,
    expect: String,
    repeat: usize,
    steps: Vec<Step>,
    path: String,
    text: String,
    handle: String,
    from: String,
    to: String,
    count: usize,
    watch: String,
    watches: Vec<String>,
    paths: Vec<String>,
    recursive: bool,
    relative: bool,
    refused: String,
}

/// The ids of the cases of the case file at `path`, in its order.
pub fn case_ids(path: &Path) -> Result<Vec<String>, String> {
    Ok(read_cases(path)?
        .cases
        .into_iter()
        .map(|case| case.id)
        .collect())
}

fn read_cases(path: &Path) -> Result<CaseFile, String> {
    let text =
        std::fs::read_to_string(path).map_err(|error| format!("{}: {error}", path.display()))?;
    let file: CaseFile =
        serde_json::from_str(&text).map_err(|error| format!("{}: {error}", path.display()))?;
    if file.event_bound_ms == 0 || file.settle_ms == 0 || file.cases.is_empty() {
        return Err(format!(
            "{}: eventBoundMs, settleMs and cases are required",
            path.display()
        ));
    }
    Ok(file)
}

/// Runs the cases of the case file at `path` whose id `only` holds (every case when `only` is None), each against a new
/// backend, and returns the result of each case by its id in the order of the file. A case that `only` names and the
/// file lacks is an error.
pub fn run_cases(
    path: &Path,
    only: Option<&[&str]>,
    new_backend: NewBackend,
) -> Result<Results, String> {
    let file = read_cases(path)?;
    if let Some(only) = only {
        for id in only {
            if !file.cases.iter().any(|case| case.id == *id) {
                return Err(format!("{}: no case {id}", path.display()));
            }
        }
    }
    let mut results = Vec::new();
    for case in &file.cases {
        if only.is_some_and(|only| !only.contains(&case.id.as_str())) {
            continue;
        }
        let started = Instant::now();
        let result = run_in_folder(&file, case, new_backend);
        match &result {
            Ok(events) => eprintln!(
                "file-watch case {}: pass, {events} events, {} ms",
                case.id,
                started.elapsed().as_millis()
            ),
            Err(error) => eprintln!("file-watch case {}: fail: {error}", case.id),
        }
        results.push((case.id.clone(), result.map(|_| ())));
    }
    Ok(results)
}

/// Panics with every case that failed.
pub fn assert_passed(results: &Results) {
    let failed: Vec<String> = results
        .iter()
        .filter_map(|(id, result)| result.as_ref().err().map(|error| format!("{id}: {error}")))
        .collect();
    assert!(
        failed.is_empty(),
        "file-watch cases failed:\n{}",
        failed.join("\n")
    );
}

/// Runs one case in a new folder of its own, under the descriptor limit of the case, and removes the folder after the
/// limit is restored. Answers the count of events.
fn run_in_folder(file: &CaseFile, case: &Case, new_backend: NewBackend) -> Result<usize, String> {
    let folder =
        tempfile::tempdir().map_err(|error| format!("create the folder of the case: {error}"))?;
    let saved = if case.descriptor_limit > 0 {
        Some(limit_descriptors(case.descriptor_limit)?)
    } else {
        None
    };
    let result = run_case(file, case, folder.path(), new_backend);
    let restored = match saved {
        Some(saved) => restore_descriptors(saved),
        None => Ok(()),
    };
    let shown = folder.path().display().to_string();
    let removed = folder
        .close()
        .map_err(|error| format!("remove the folder {shown} of the case: {error}"));
    let count = result?;
    restored?;
    removed?;
    Ok(count)
}

struct Shared {
    root: PathBuf,
    /// The watch and the read of the case folder of each event, in the order of arrival.
    events: Mutex<Vec<(String, [u8; 32])>>,
    arrived: Condvar,
}

impl Shared {
    fn events(&self) -> MutexGuard<'_, Vec<(String, [u8; 32])>> {
        // default: the list is only appended to and read, so a panic while it was held leaves a whole list.
        self.events.lock().unwrap_or_else(PoisonError::into_inner)
    }

    fn wait<'a>(
        &self,
        events: MutexGuard<'a, Vec<(String, [u8; 32])>>,
        timeout: Duration,
    ) -> MutexGuard<'a, Vec<(String, [u8; 32])>> {
        self.arrived
            // timer bound backend event: a backend that misses a change gives no event, so each wait for an event is
            // bounded by the times of the case file.
            .wait_timeout(events, timeout)
            .map(|(events, _)| events)
            // default: the list is only appended to and read, so a panic while it was held leaves a whole list.
            .unwrap_or_else(|poisoned| poisoned.into_inner().0)
    }
}

struct Run<'a> {
    file: &'a CaseFile,
    shared: Arc<Shared>,
    backend: Option<Box<dyn Backend>>,
    baseline: usize,
    handles: HashMap<String, File>,
    answers: HashMap<String, String>,
    /// The number of events when the operations since the last expectation began.
    mark: usize,
    pending: bool,
    /// The operations since the last expectation, which a failure names.
    done: Vec<String>,
}

fn run_case(
    file: &CaseFile,
    case: &Case,
    folder: &Path,
    new_backend: NewBackend,
) -> Result<usize, String> {
    // The real path, so that a path that a backend reports is the path that the case names (/var is /private/var).
    let root = std::fs::canonicalize(folder).map_err(|error| error.to_string())?;
    let shared = Arc::new(Shared {
        root,
        events: Mutex::new(Vec::new()),
        arrived: Condvar::new(),
    });
    let deliver = Arc::clone(&shared);
    let changed: Changed = Arc::new(move |watch: &str| {
        // The read of the case folder when the event arrives: a reader that reads once at the event sees the change.
        let read = tree_digest(&deliver.root);
        deliver.events().push((watch.to_string(), read));
        deliver.arrived.notify_all();
    });
    let baseline = descriptor_count()?;
    let backend = new_backend(changed).map_err(|error| format!("make the backend: {error}"))?;
    let mut run = Run {
        file,
        shared,
        backend: Some(backend),
        baseline,
        handles: HashMap::new(),
        answers: HashMap::new(),
        mark: 0,
        pending: false,
        done: Vec::new(),
    };
    let result = run.steps(&case.steps, None);
    run.handles.clear();
    let closed = match run.backend.take() {
        Some(backend) => backend.close(),
        None => Ok(()),
    };
    let count = run.shared.events().len();
    result?;
    closed.map_err(|error| format!("close the backend: {error}"))?;
    Ok(count)
}

fn text(value: &str, round: Option<usize>) -> String {
    match round {
        Some(round) => value.replace("{i}", &round.to_string()),
        None => value.to_string(),
    }
}

fn describe(step: &Step, round: Option<usize>) -> String {
    let named = match step.op.as_str() {
        "rename" => format!("rename {} to {}", step.from, step.to),
        "watch" | "unwatch" => format!("{} {}", step.op, step.watch),
        "append" | "close" => format!("{} {}", step.op, step.handle),
        _ => format!("{} {}", step.op, step.path),
    };
    match round {
        Some(round) => format!("round {round}: {}", text(&named, Some(round))),
        None => named,
    }
}

impl Run<'_> {
    fn backend(&self) -> Result<&dyn Backend, String> {
        self.backend
            .as_deref()
            .ok_or_else(|| "the backend is closed".to_string())
    }

    fn path(&self, relative: &str, round: Option<usize>) -> PathBuf {
        self.shared.root.join(text(relative, round))
    }

    fn answer(&self, name: &str, round: Option<usize>) -> Result<String, String> {
        let name = text(name, round);
        self.answers
            .get(&name)
            .cloned()
            .ok_or_else(|| format!("no watch {name}"))
    }

    fn steps(&mut self, steps: &[Step], round: Option<usize>) -> Result<(), String> {
        for step in steps {
            if step.repeat > 0 {
                for index in 0..step.repeat {
                    self.steps(&step.steps, Some(index))?;
                }
            } else if !step.op.is_empty() {
                self.operation(step, round)?;
            } else if !step.expect.is_empty() {
                self.expectation(step, round)?;
            } else {
                return Err("a step has no op, expect or repeat".into());
            }
        }
        Ok(())
    }

    fn operation(&mut self, step: &Step, round: Option<usize>) -> Result<(), String> {
        if !self.pending {
            self.pending = true;
            self.mark = self.shared.events().len();
            self.done.clear();
        }
        let named = describe(step, round);
        self.done.push(named.clone());
        let fail = |error: std::io::Error| format!("{named}: {error}");
        match step.op.as_str() {
            "mkdir" => std::fs::create_dir_all(self.path(&step.path, round)).map_err(fail)?,
            "write" => std::fs::write(self.path(&step.path, round), text(&step.text, round))
                .map_err(fail)?,
            "files" => {
                let folder = self.path(&step.path, round);
                std::fs::create_dir_all(&folder).map_err(fail)?;
                for index in 0..step.count {
                    std::fs::write(folder.join(format!("file{index}")), text(&step.text, round))
                        .map_err(fail)?;
                }
            }
            "open" => {
                let handle = OpenOptions::new()
                    .append(true)
                    .open(self.path(&step.path, round))
                    .map_err(fail)?;
                self.handles.insert(step.handle.clone(), handle);
            }
            "append" => self
                .handles
                .get_mut(&step.handle)
                .ok_or_else(|| format!("no open handle {}", step.handle))?
                .write_all(text(&step.text, round).as_bytes())
                .map_err(fail)?,
            "close" => {
                self.handles
                    .remove(&step.handle)
                    .ok_or_else(|| format!("no open handle {}", step.handle))?;
            }
            "rename" => std::fs::rename(self.path(&step.from, round), self.path(&step.to, round))
                .map_err(fail)?,
            "remove" => {
                let path = self.path(&step.path, round);
                if path.is_dir() {
                    std::fs::remove_dir_all(path).map_err(fail)?;
                } else {
                    std::fs::remove_file(path).map_err(fail)?;
                }
            }
            "watch" => {
                let paths: Vec<PathBuf> = step
                    .paths
                    .iter()
                    .map(|path| {
                        if step.relative {
                            PathBuf::from(text(path, round))
                        } else {
                            self.path(path, round)
                        }
                    })
                    .collect();
                let answer = self.backend()?.watch(&paths, step.recursive);
                if !step.refused.is_empty() {
                    return match answer {
                        Err(error) if error.contains(&step.refused) => Ok(()),
                        other => Err(format!(
                            "watch {paths:?}: want a refusal that holds {:?}, got {other:?}",
                            step.refused
                        )),
                    };
                }
                let answer = answer.map_err(|error| {
                    format!("watch {paths:?} recursive {}: {error}", step.recursive)
                })?;
                self.answers.insert(text(&step.watch, round), answer);
            }
            "unwatch" => {
                let answer = self.answer(&step.watch, round)?;
                self.backend()?.unwatch(&answer)?;
            }
            other => return Err(format!("unknown op {other}")),
        }
        Ok(())
    }

    fn expectation(&mut self, step: &Step, round: Option<usize>) -> Result<(), String> {
        let mark = self.mark;
        self.pending = false;
        let bound = Duration::from_millis(self.file.event_bound_ms);
        match step.expect.as_str() {
            "changed" => {
                let answer = self.answer(&step.watch, round)?;
                let want = tree_digest(&self.shared.root);
                let began = Instant::now();
                let mut events = self.shared.events();
                while !events[mark..]
                    .iter()
                    .any(|(watch, read)| *watch == answer && *read == want)
                {
                    let left = bound.saturating_sub(began.elapsed());
                    if left.is_zero() {
                        return Err(format!(
                            "no event of watch {} within {} ms after {}, with a read that sees the change",
                            text(&step.watch, round),
                            self.file.event_bound_ms,
                            self.done.join(", ")
                        ));
                    }
                    events = self.shared.wait(events, left);
                }
                drop(events);
                self.settle();
            }
            "quiet" => {
                let answer = self.answer(&step.watch, round)?;
                let began = Instant::now();
                let mut events = self.shared.events();
                loop {
                    if events[mark..].iter().any(|(watch, _)| *watch == answer) {
                        return Err(format!(
                            "watch {} delivered an event after {}",
                            text(&step.watch, round),
                            self.done.join(", ")
                        ));
                    }
                    let left = bound.saturating_sub(began.elapsed());
                    if left.is_zero() {
                        break;
                    }
                    events = self.shared.wait(events, left);
                }
            }
            "same" => {
                let first = self.answer(&step.watches[0], round)?;
                for name in &step.watches[1..] {
                    let answer = self.answer(name, round)?;
                    if answer != first {
                        return Err(format!(
                            "watch {} is {first:?} and watch {name} is {answer:?}, want one watch",
                            step.watches[0]
                        ));
                    }
                }
            }
            "held" => {
                let held = self.backend()?.held().map_err(|error| {
                    format!(
                        "read the held paths after {}: {error}",
                        self.done.join(", ")
                    )
                })?;
                let mut got: Vec<String> = held
                    .iter()
                    .map(|path| match path.strip_prefix(&self.shared.root) {
                        Ok(relative) if relative.as_os_str().is_empty() => ".".to_string(),
                        Ok(relative) => relative.to_string_lossy().into_owned(),
                        Err(_) => path.to_string_lossy().into_owned(),
                    })
                    .collect();
                got.sort();
                let mut want = step.paths.clone();
                want.sort();
                if got != want {
                    return Err(format!(
                        "the backend holds {got:?} after {}, want {want:?}",
                        self.done.join(", ")
                    ));
                }
            }
            "released" => {
                self.settle();
                let count = descriptor_count()? - self.handles.len();
                if count != self.baseline {
                    return Err(format!(
                        "the process holds {count} descriptors after the unwatch, want {} as before the first watch",
                        self.baseline
                    ));
                }
            }
            other => return Err(format!("unknown expectation {other}")),
        }
        Ok(())
    }

    /// Takes the events that arrive until none arrives for settleMs, bounded by eventBoundMs, so the next change is
    /// judged by its own events.
    fn settle(&self) {
        let quiet = Duration::from_millis(self.file.settle_ms);
        let bound = Duration::from_millis(self.file.event_bound_ms);
        let began = Instant::now();
        let mut events = self.shared.events();
        loop {
            let seen = events.len();
            let wait = quiet.min(bound.saturating_sub(began.elapsed()));
            if wait.is_zero() {
                return;
            }
            events = self.shared.wait(events, wait);
            if events.len() == seen {
                return;
            }
        }
    }
}

/// The read of the case folder: the path, the kind and the bytes of each entry, in the order of the paths. An entry
/// that a change removes during the read is read as absent.
fn tree_digest(root: &Path) -> [u8; 32] {
    let mut entries = Vec::new();
    let mut folders = vec![root.to_path_buf()];
    while let Some(folder) = folders.pop() {
        entries.push(folder.clone());
        let Ok(listing) = std::fs::read_dir(&folder) else {
            continue;
        };
        for entry in listing.flatten() {
            let path = entry.path();
            match std::fs::symlink_metadata(&path) {
                Ok(metadata) if metadata.is_dir() => folders.push(path),
                Ok(_) => entries.push(path),
                Err(_) => {}
            }
        }
    }
    entries.sort();
    let mut hash = Sha256::new();
    for path in entries {
        let Ok(metadata) = std::fs::symlink_metadata(&path) else {
            continue;
        };
        hash.update(path.as_os_str().as_encoded_bytes());
        hash.update(if metadata.is_dir() {
            &b"\0dir\0"[..]
        } else {
            &b"\0file\0"[..]
        });
        if metadata.is_file()
            && let Ok(data) = std::fs::read(&path)
        {
            hash.update(&data);
        }
        hash.update([0]);
    }
    hash.finalize().into()
}

/// The open descriptors of the process.
fn descriptor_count() -> Result<usize, String> {
    let folder = if cfg!(target_os = "linux") {
        "/proc/self/fd"
    } else {
        "/dev/fd"
    };
    // The listing holds the descriptor of its own read, which every count holds alike.
    std::fs::read_dir(folder)
        .map(|listing| listing.count())
        .map_err(|error| format!("{folder}: {error}"))
}

/// Sets the soft limit of open descriptors and answers the limit before.
fn limit_descriptors(soft: u64) -> Result<libc::rlimit, String> {
    let mut saved = libc::rlimit {
        rlim_cur: 0,
        rlim_max: 0,
    };
    if unsafe { libc::getrlimit(libc::RLIMIT_NOFILE, &mut saved) } != 0 {
        return Err(format!("getrlimit: {}", std::io::Error::last_os_error()));
    }
    let limited = libc::rlimit {
        rlim_cur: soft as libc::rlim_t,
        rlim_max: saved.rlim_max,
    };
    if unsafe { libc::setrlimit(libc::RLIMIT_NOFILE, &limited) } != 0 {
        return Err(format!(
            "setrlimit {soft}: {}",
            std::io::Error::last_os_error()
        ));
    }
    Ok(saved)
}

fn restore_descriptors(saved: libc::rlimit) -> Result<(), String> {
    if unsafe { libc::setrlimit(libc::RLIMIT_NOFILE, &saved) } != 0 {
        return Err(format!(
            "restore the descriptor limit: {}",
            std::io::Error::last_os_error()
        ));
    }
    Ok(())
}

/// The sha256 of the bytes of the file at `path`, in lowercase hex.
pub fn file_sha256(path: &Path) -> Result<String, String> {
    let bytes = std::fs::read(path).map_err(|error| format!("{}: {error}", path.display()))?;
    Ok(Sha256::digest(&bytes)
        .iter()
        .map(|byte| format!("{byte:02x}"))
        .collect())
}
