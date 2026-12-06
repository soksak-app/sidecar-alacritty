// The watches of the sidecar against the file watch cases (core docs/spec/file-watch.md#cases), copied as
// tests/fixtures/file-watch/cases.json, and against the cases of this repository in
// tests/fixtures/file-watch/sidecar-cases.json. tests/fixtures/file-watch/needs.json names the cases that each watch needs
// and why each other case of the copy is not needed; each test runs the cases of one watch against the backend that the
// watch uses.
#![cfg(target_os = "macos")]

#[path = "file_watch/runner.rs"]
mod runner;

use runner::{Backend, Changed};
use serde_json::Value;
use soksak_sidecar_alacritty_core::folder_watch::watch_folder;
use soksak_sidecar_alacritty_core::platform::darwin::file_watch::{Change, watch_file};
use std::collections::{BTreeSet, HashMap};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, PoisonError};

fn fixtures() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/fixtures/file-watch")
}

fn read_json(name: &str) -> Value {
    let path = fixtures().join(name);
    let text = std::fs::read_to_string(&path)
        .unwrap_or_else(|error| panic!("{}: {error}", path.display()));
    serde_json::from_str(&text).unwrap_or_else(|error| panic!("{}: {error}", path.display()))
}

/// The cases of `file` that the watch `watch` of needs.json names under `key`.
fn needed(watch: &str, key: &str) -> Vec<String> {
    read_json("needs.json")["watches"][watch][key]
        .as_array()
        .unwrap_or_else(|| panic!("needs.json names no {key} of the watch {watch}"))
        .iter()
        .map(|case| case.as_str().expect("a case id").to_string())
        .collect()
}

/// Runs the cases of cases.json and of sidecar-cases.json that the watch needs against `new_backend`.
fn run(watch: &str, new_backend: runner::NewBackend) {
    let mut results = Vec::new();
    for (file, key) in [
        ("cases.json", "cases"),
        ("sidecar-cases.json", "sidecarCases"),
    ] {
        let cases = needed(watch, key);
        let only: Vec<&str> = cases.iter().map(String::as_str).collect();
        let ran = runner::run_cases(&fixtures().join(file), Some(&only), new_backend)
            .unwrap_or_else(|error| panic!("{error}"));
        assert_eq!(ran.len(), cases.len(), "each needed case of {file} ran");
        results.extend(ran);
    }
    runner::assert_passed(&results);
}

fn lock<T>(mutex: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    // default: the maps are only inserted into and taken from, so a panic while one was held leaves a whole map.
    mutex.lock().unwrap_or_else(PoisonError::into_inner)
}

/// The kqueue watch of one file (`platform/darwin/file_watch.rs`), one for each watch, as the policy file is watched.
struct FileWatch {
    changed: Changed,
    next: AtomicU64,
    stops: Mutex<HashMap<String, Box<dyn FnOnce() + Send>>>,
}

impl Backend for FileWatch {
    fn watch(&self, paths: &[PathBuf], recursive: bool) -> Result<String, String> {
        let ([path], false) = (paths, recursive) else {
            return Err("the file watch watches one file without recursion".into());
        };
        let name = format!("w{}", self.next.fetch_add(1, Ordering::SeqCst));
        let changed = Arc::clone(&self.changed);
        let named = name.clone();
        let failed = name.clone();
        let stop = watch_file(
            path,
            Arc::new(move |_changes: &[Change]| changed(&named)),
            Arc::new(move |error: String| eprintln!("{failed}: {error}")),
        )?;
        lock(&self.stops).insert(name.clone(), stop);
        Ok(name)
    }

    fn unwatch(&self, watch: &str) -> Result<(), String> {
        let stop = lock(&self.stops)
            .remove(watch)
            .ok_or_else(|| format!("no watch {watch}"))?;
        stop();
        Ok(())
    }

    fn held(&self) -> Result<Vec<PathBuf>, String> {
        Err("the file watch has no read of the held paths".into())
    }

    fn close(self: Box<Self>) -> Result<(), String> {
        let stops: Vec<_> = lock(&self.stops).drain().map(|(_, stop)| stop).collect();
        for stop in stops {
            stop();
        }
        Ok(())
    }
}

fn file_watch(changed: Changed) -> Result<Box<dyn Backend>, String> {
    Ok(Box::new(FileWatch {
        changed,
        next: AtomicU64::new(0),
        stops: Mutex::new(HashMap::new()),
    }))
}

/// The folder watch of `folder_watch.rs`, one watcher for each watch: a folder is watched itself, and a file through
/// its folder, where every report of the folder is a change, as the service reads `endpoint.json` at each report of
/// its folder and a registration reads its messaging folder.
struct FolderWatch {
    changed: Changed,
    next: AtomicU64,
    watchers: Mutex<HashMap<String, notify::RecommendedWatcher>>,
}

impl Backend for FolderWatch {
    fn watch(&self, paths: &[PathBuf], recursive: bool) -> Result<String, String> {
        let ([path], false) = (paths, recursive) else {
            return Err("the folder watch watches one path without recursion".into());
        };
        let folder = if path.is_dir() {
            path.as_path()
        } else {
            path.parent()
                .ok_or_else(|| format!("{} has no folder", path.display()))?
        };
        let name = format!("w{}", self.next.fetch_add(1, Ordering::SeqCst));
        let changed = Arc::clone(&self.changed);
        let named = name.clone();
        let watcher = watch_folder(folder, move |report| match report {
            Ok(_) => changed(&named),
            Err(error) => eprintln!("{named}: {error}"),
        })
        .map_err(|error| error.to_string())?;
        lock(&self.watchers).insert(name.clone(), watcher);
        Ok(name)
    }

    fn unwatch(&self, watch: &str) -> Result<(), String> {
        lock(&self.watchers)
            .remove(watch)
            .map(drop)
            .ok_or_else(|| format!("no watch {watch}"))
    }

    fn held(&self) -> Result<Vec<PathBuf>, String> {
        Err("the folder watch has no read of the held paths".into())
    }

    fn close(self: Box<Self>) -> Result<(), String> {
        lock(&self.watchers).clear();
        Ok(())
    }
}

fn folder_watch(changed: Changed) -> Result<Box<dyn Backend>, String> {
    Ok(Box::new(FolderWatch {
        changed,
        next: AtomicU64::new(0),
        watchers: Mutex::new(HashMap::new()),
    }))
}

/// The copy is the case file that copies.json records, and needs.json places each of its cases once: needed by a
/// watch, or not needed with its reason. A refreshed copy with a new case fails here until the case is placed.
#[test]
fn the_case_copy_matches_its_record_and_each_case_is_placed() {
    let copies = read_json("copies.json");
    let record = &copies["cases.json"];
    let digest = runner::file_sha256(&fixtures().join("cases.json")).expect("read the copy");
    assert_eq!(
        record["sha256"].as_str(),
        Some(digest.as_str()),
        "the copy differs from its record"
    );

    let ids: BTreeSet<String> = runner::case_ids(&fixtures().join("cases.json"))
        .expect("read the cases")
        .into_iter()
        .collect();
    let needs = read_json("needs.json");
    let mut placed: Vec<String> = needs["notNeeded"]
        .as_object()
        .expect("needs.json has notNeeded")
        .keys()
        .cloned()
        .collect();
    let mut needed_by_some = BTreeSet::new();
    for (watch, need) in needs["watches"]
        .as_object()
        .expect("needs.json has watches")
    {
        assert!(
            need["backend"].is_string(),
            "the watch {watch} names its backend"
        );
        for case in need["cases"].as_array().expect("cases of a watch") {
            needed_by_some.insert(case.as_str().expect("a case id").to_string());
        }
    }
    placed.extend(needed_by_some);
    let sidecar_ids: BTreeSet<String> = runner::case_ids(&fixtures().join("sidecar-cases.json"))
        .expect("read the cases of the sidecar")
        .into_iter()
        .collect();
    let mut sidecar_needed = BTreeSet::new();
    for need in needs["watches"].as_object().expect("watches").values() {
        for case in need["sidecarCases"]
            .as_array()
            .expect("sidecarCases of a watch")
        {
            sidecar_needed.insert(case.as_str().expect("a case id").to_string());
        }
    }
    assert_eq!(
        sidecar_needed, sidecar_ids,
        "each case of sidecar-cases.json is needed by a watch"
    );
    let placed_set: BTreeSet<String> = placed.iter().cloned().collect();
    assert_eq!(
        placed.len(),
        placed_set.len(),
        "a case is both needed and not needed"
    );
    assert_eq!(placed_set, ids, "needs.json places each case of the copy");
}

#[test]
fn the_watch_of_the_policy_file_passes_its_cases() {
    run("policy-file", &file_watch);
}

#[test]
fn the_watch_of_the_endpoint_passes_its_cases() {
    run("endpoint", &folder_watch);
}

#[test]
fn the_watch_of_a_messaging_folder_passes_its_cases() {
    run("messaging-folder", &folder_watch);
}
