# Terminal engine sidecar

[한국어](README.ko.md)

`@soksak/sidecar-alacritty`: the crates `alacritty-core` (PTY sessions, shell integration, inline images) and `alacritty` (the terminal engine and the persistent service). The protocol and the host contract are defined in the soksak core specification (`docs/spec/sidecars.md`).

```sh
make test                 # tests
make build                # the executable that sidecar.json names
make release OUT=<folder> SOK=<core>/target/debug/sok   # the release for this platform
make install-hooks                # once after cloning: check commit messages and records at commit time
```

The service starts with `sok-alacritty --service-dir <dir> --log-dir <dir>`; both options are required. It writes its events to `<log-dir>/alacritty-<boot>.jsonl`, and [events.json](alacritty/events.json) declares them. The release also carries `sok-alacritty-replay`, the replay executable that `sidecar.json` declares: it rebuilds the screens of a session from the stored inputs and prints the screen hash of each frame record.

The checklist is [docs/features.md](docs/features.md).

## Release

A push to `main` and a pull request run the checks of `.github/workflows/ci.yml`, and a push releases nothing. A person starts a release after verifying it locally with `gh workflow run release.yml -R soksak-app/sidecar-alacritty --ref main`; the run runs the same checks, and the release gate of the kit releases the version that `alacritty/package.json` declares only when the remote has no tag of it.

The checks and the release build run on a runner of each release platform: `macos-15` for darwin-arm64, `ubuntu-24.04` for linux-x64 and `windows-latest` for windows-x64. The recipes of the Makefile need no POSIX shell: on Windows GNU Make runs them with cmd.exe when no sh is on PATH, and the tools run through node and pnpm. `.gitattributes` checks every text file out with LF line ends. The release file holds each executable also as `<path>.exe`, the file of Windows, because `sidecar.json` names the executables without that extension (core `docs/spec/sidecars.md#executable-file`).
