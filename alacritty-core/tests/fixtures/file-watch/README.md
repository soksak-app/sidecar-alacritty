# File watch cases

`cases.json` is the copy of core `docs/spec/cases/file-watch/cases.json` (the contract is core
`docs/spec/file-watch.md#cases`); `copies.json` records its source and its sha256, which
`alacritty-core/tests/file_watch_cases.rs` compares with the copy. Core owns the file; a change of the contract replaces the
copy and its record.

`needs.json` names the cases that each watch of the sidecar needs and the backend that passes them, and the reason why each
other case is not needed. `alacritty-core/tests/file_watch/runner.rs` runs the cases with the rules of the contract;
`alacritty-core/tests/file_watch_cases.rs` runs the cases of each watch against its backend, and `make
measure-watch-candidates` runs every case against each candidate backend (`watch-candidates`).
