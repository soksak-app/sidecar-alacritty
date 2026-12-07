# Test, build, and release of the terminal engine sidecar repository (docs/features.md).
# The release is the npm pack file of alacritty.
.PHONY: install test build release check-cargo release-candidate repeat check-range install-hooks benchmark-frame measure-watch-candidates

# The recipes and the $(shell) calls that run on Windows run with cmd.exe as well as with sh: GNU Make for Windows runs them with
# sh when it finds sh in PATH and otherwise with cmd.exe or as a program, and the most ordinary Windows has no sh (S266-5). So
# they use no syntax of a POSIX shell, quote with double quotes, and run the tools through node and pnpm. cmd.exe has no
# assignment of a variable before a command, so the variables that a command of macOS and Linux takes in front of it are empty
# on Windows, where Cargo reads none of them.
ifeq ($(OS),Windows_NT)
# rustup reads the home folder from USERPROFILE on Windows, where PATH separates its folders with `;`. Cargo names an executable
# <name>.exe for a Windows target, and the declared path of the sidecar has no extension (core
# docs/spec/sidecars.md#executable-file), so build copies <name>.exe (S266-5).
CARGO_HOME ?= $(USERPROFILE)/.cargo
PATH_SEPARATOR := ;
EXE := .exe
else
SYSTEM := $(shell uname -s)
CARGO_HOME ?= $(HOME)/.cargo
PATH_SEPARATOR := :
endif
# rustup installs cargo in $(CARGO_HOME)/bin, and in ~/.cargo/bin when CARGO_HOME is unset; a GitHub runner sets CARGO_HOME
# elsewhere (S109). rustup adds that folder to the shell profile, which the shell of make does not read (S108).
export PATH := $(CARGO_HOME)/bin$(PATH_SEPARATOR)$(PATH)
# GNU Make 3.81 runs a recipe line without shell characters itself and looks its program up in its own PATH, not in the
# exported one, and $(shell) does not receive the exported PATH either; so cargo is resolved once, in $(CARGO_HOME)/bin and
# then in PATH, by scripts/find-cargo.mjs, and every recipe runs $(CARGO). check-cargo stops a target that runs cargo when none
# was found (S108, S266-5).
CARGO := $(shell node scripts/find-cargo.mjs "$(CARGO_HOME)")

# The oldest macOS that the sidecar runs on, the value of core (core Makefile MACOS_MINIMUM). Every command that runs Cargo,
# and the node tests that start Cargo, give it as MACOSX_DEPLOYMENT_TARGET, which cc reads for the Objective-C objects and
# rustc reads for the link (S107).
MACOS_MINIMUM = 14.4
# Each command that runs Cargo runs under scripts/check-link.mjs, which fails it when the linker linked an object built for a
# newer macOS than MACOS_MINIMUM and passes the other linker lines; cargo-nextest runs under scripts/nextest-run.mjs, which
# applies the same check (S107).
CHECK_LINK = node scripts/check-link.mjs
ifeq ($(OS),Windows_NT)
DEPLOYMENT_ENV =
INCREMENTAL_ENV =
# Cargo reads CARGO_INCREMENTAL from the environment that make exports to the recipes of these targets.
test repeat: export CARGO_INCREMENTAL := 0
else
DEPLOYMENT_ENV = MACOSX_DEPLOYMENT_TARGET=$(MACOS_MINIMUM)
INCREMENTAL_ENV = CARGO_INCREMENTAL=0
endif
PROFILE ?= debug
# The folder where Cargo writes; build copies the executables from it. A value from the environment or the command line reaches Cargo too.
CARGO_TARGET_DIR ?= target
CARGO_PROFILE = $(if $(filter release,$(PROFILE)),--release,)
FEATURES ?=
CARGO_FEATURE_ARGS = $(if $(strip $(FEATURES)),--features $(FEATURES))
# The platform key of the release (core docs/spec/installation.md#sidecar-release).
PLATFORM := $(shell node -p "(process.platform === 'win32' ? 'windows' : process.platform) + '-' + process.arch")

# sok-check events of the kit release that package.json pins applies the event source rules to the sources
# (docs/spec/logging.md#event-sources with event-sources.json) and checks the emit sites that the emitters of event-sources.json declare against
# the catalog alacritty/events.json.

ifeq ($(SYSTEM),Darwin)
PROCESS_IDENTITY_PKGCONFIG = $(shell node -e 'const path=require("node:path");const {createRequire}=require("node:module");const r=createRequire(path.join(process.cwd(),"package.json"));process.stdout.write(path.join(path.dirname(r.resolve("@soksak/native-process-identity-darwin/package.json")),"lib/pkgconfig"))')
PROCESS_IDENTITY_ENV = PKG_CONFIG_PATH="$(PROCESS_IDENTITY_PKGCONFIG)$(if $(PKG_CONFIG_PATH),:$(PKG_CONFIG_PATH))"
.PHONY: check-process-identity
check-process-identity:
	@node -e 'const fs=require("node:fs");const path=require("node:path");const {createRequire}=require("node:module");const r=createRequire(path.join(process.cwd(),"package.json"));const root=path.dirname(r.resolve("@soksak/native-process-identity-darwin/package.json"));for(const f of ["include/soksak_process_identity.h","lib/libsoksak-process-identity.a","lib/pkgconfig/soksak-process-identity.pc"]){if(!fs.existsSync(path.join(root,f)))throw new Error(`native process identity package is missing ${f}`)}'
build: check-process-identity
endif

check-cargo:
	@node -e "if (!process.argv[1]) { process.stderr.write('make: cargo is on neither PATH nor ' + process.argv[2] + '/bin; rustup installs it there\n'); process.exit(1); }" "$(CARGO)" "$(CARGO_HOME)"
build test repeat: check-cargo

# The installation stage (core docs/spec/plugins.md#repositories): it installs the locked dependencies; the tests, checks and packs consume them without installing.
install:
	pnpm install --frozen-lockfile

# rustfmt, unit tests, the engine trace test of the diagnostics build and clippy without warnings run first; then
# the built service checks connection recovery (scripts/verify-vt-recovery.mjs) and the protocol inventory is
# compared with the engine (scripts/check-terminal-protocol-inventory.mjs).
# Each Rust test runs under cargo-nextest through scripts/nextest-run.mjs, which prints a running line before each result;
# cargo-nextest reports the elapsed time and applies the limit of each test from .config/nextest.toml (S76, S76-1).
# make test runs no doc test: cargo-nextest does not run them and cargo test --doc has no per-test time or limit, so
# the usage of a Rust type is a unit test (S76-2).
NEXTEST_ENV = $(PROCESS_IDENTITY_ENV) $(DEPLOYMENT_ENV) $(INCREMENTAL_ENV)
NEXTEST_RUN = node scripts/nextest-run.mjs --config-file .config/nextest.toml --no-fail-fast
NEXTEST = $(NEXTEST_ENV) $(NEXTEST_RUN)
test: build
	$(CARGO) fmt --all --check
	$(NEXTEST) --workspace
	$(NEXTEST) -p soksak-sidecar-alacritty-core --features diagnostics --test engine_trace_test
	$(NEXTEST) -p soksak-sidecar-alacritty-core --features diagnostics --test frame_strip_test
	$(NEXTEST) -p soksak-sidecar-alacritty-core --features fault-injection --test fault_injection
	$(NEXTEST) -p soksak-sidecar-alacritty-core --features fault-injection --test serve_contract -E "test(=a_failed_draw_keeps_the_screen_unsent_so_the_next_frame_names_it)"
	$(PROCESS_IDENTITY_ENV) $(DEPLOYMENT_ENV) $(CHECK_LINK) $(CARGO) clippy --workspace --all-targets --features diagnostics -- -D warnings
	pnpm exec sok-check events --config event-sources.json --catalog alacritty/events.json .
	$(DEPLOYMENT_ENV) node --test tests/
	pnpm exec sok-check docs
	pnpm exec sok-check commands

# Measures one workload on a built service: `make build`, then `make benchmark-frame WORKLOAD=fullscreen`. SERVICE names
# another built terminal service, and ANSWER=consumed answers a service whose region is in the copy mode. The check prints
# one JSON line with the CPU time and the footprint (scripts/benchmark-frame.mjs); STEPS=1 adds the median of each step of
# the draws from the frame records.
SERVICE ?= alacritty/build/sok-alacritty$(EXE)
ANSWER ?= leased
WORKLOAD ?= statusline
benchmark-frame:
	node scripts/benchmark-frame.mjs --service $(SERVICE) --answer $(ANSWER) --workload $(WORKLOAD) $(if $(STEPS),--steps)

# `FEATURES=diagnostics` enables the diagnostic service build; the runtime trace remains opt-in.
# Uses alacritty/build/sok-alacritty, which sidecar.json points to; on Windows the file is alacritty/build/sok-alacritty.exe.
# scripts/copy-file.mjs makes the folder of the copy.
build:
	$(PROCESS_IDENTITY_ENV) $(DEPLOYMENT_ENV) $(CHECK_LINK) $(CARGO) build $(CARGO_PROFILE) $(CARGO_FEATURE_ARGS) -p soksak-sidecar-alacritty
	node scripts/copy-file.mjs $(CARGO_TARGET_DIR)/$(PROFILE)/sok-alacritty$(EXE) alacritty/build/sok-alacritty$(EXE)
	node scripts/copy-file.mjs $(CARGO_TARGET_DIR)/$(PROFILE)/sok-alacritty-replay$(EXE) alacritty/build/sok-alacritty-replay$(EXE)

# scripts/pack.mjs writes the npm pack file of alacritty into OUT and names it with the platform key. npm pack keeps the
# execute bit of the executables, which pnpm pack drops.
release: build
	$(if $(OUT),,@node -e "process.stderr.write('make release OUT=<folder>\n'); process.exit(2)")
	node scripts/pack.mjs "$(OUT)" "$(PLATFORM)" ./alacritty

# Build and verify the local diagnostic candidate as one operation. Ordinary release stays non-diagnostic. The diagnostic
# candidate is a macOS release, so its recipe is sh.
ifeq ($(SYSTEM),Darwin)
release-candidate:
	@test -n "$(OUT)" || { echo "make release-candidate OUT=<folder>" >&2; exit 2; }
	@mkdir -p "$(OUT)"
	@test -z "$$(find "$(OUT)" -maxdepth 1 -type f -name 'soksak-sidecar-alacritty-*.tgz' -print -quit)" || { echo "release-candidate requires an output folder without an existing VT release" >&2; exit 2; }
	$(MAKE) release PROFILE=$(PROFILE) FEATURES=diagnostics OUT="$(OUT)"
	@release="$$(find "$(OUT)" -maxdepth 1 -type f -name 'soksak-sidecar-alacritty-*.tgz' -print)"; \
	  test -n "$$release" || { echo "release-candidate found no VT release in $(OUT)" >&2; exit 2; }; \
	  test "$$(printf '%s\n' "$$release" | wc -l | tr -d ' ')" = 1 || { echo "release-candidate found multiple VT releases in $(OUT)" >&2; exit 2; }; \
	  SOKSAK_DIAGNOSTIC_PACKAGE_RELEASE="$$release" node --test --test-concurrency=1 tests/versions.test.mjs tests/diagnostic_package.test.mjs
else
release-candidate:
	@node -e "process.stderr.write('release-candidate requires macOS\n'); process.exit(2)"
endif

# The commit messages and the checklist history of RANGE, because a published commit is kept; make test runs the format check.
# CI runs it on the commits since the previous release tag (core docs/spec/installation.md#release-checks).
# Example: make check-range RANGE=origin/main..HEAD
check-range:
	$(if $(RANGE),,@node -e "process.stderr.write('make check-range RANGE=<revision range>\n'); process.exit(2)")
	pnpm exec sok-check commits "$(RANGE)"
	pnpm exec sok-check docs --range "$(RANGE)"

# Repeats the tests of PACKAGE, or only the test TEST, COUNT times and reports each run with its elapsed time; the
# first failing run prints its output and fails. FEATURES selects the package features used by each run. Each run goes
# through the runner of make test, which runs each test in its own process, because the tests that measure the
# allocations or the footprint of their process require that no other test runs in it (S202). scripts/repeat.mjs runs the
# command COUNT times (S266-5).
repeat:
	$(if $(PACKAGE),,@node -e "process.stderr.write('make repeat PACKAGE=<package> COUNT=<n> [TEST=<name>] [FEATURES=<features>]\n'); process.exit(2)")
	@$(NEXTEST_ENV) node scripts/repeat.mjs "$(COUNT)" $(NEXTEST_RUN) -p $(PACKAGE) $(CARGO_FEATURE_ARGS) $(if $(TEST),-E "test(=$(TEST))")

# Runs every file watch case (alacritty-core/tests/fixtures/file-watch/cases.json) against each candidate backend of
# watch-candidates, a Cargo workspace of its own so that the features of notify there never reach the sidecar: the
# FsEventWatcher and, on macOS, the KqueueWatcher of notify 8.2.2 and 9.0.0, and the kqueue watch of one file of the
# sidecar. Each line of build/watch-candidates/results-$(PLATFORM).tsv is a candidate, a case and its result with the
# reason of a failure (S250).
WATCH_CANDIDATES = MACOSX_DEPLOYMENT_TARGET=$(MACOS_MINIMUM) $(CHECK_LINK) $(CARGO) build --release --locked --manifest-path watch-candidates/Cargo.toml
WATCH_RUN = watch-candidates/target/release/soksak-sidecar-alacritty-watch-candidates alacritty-core/tests/fixtures/file-watch/cases.json
# The candidates are the backends of macOS and Linux, so the recipe is sh.
ifneq ($(OS),Windows_NT)
measure-watch-candidates: check-cargo
	mkdir -p build/watch-candidates
	$(WATCH_CANDIDATES)
	$(WATCH_RUN) > build/watch-candidates/results-$(PLATFORM).tsv
ifeq ($(SYSTEM),Darwin)
	$(WATCH_CANDIDATES) --features kqueue
	$(WATCH_RUN) >> build/watch-candidates/results-$(PLATFORM).tsv
endif
	@cut -f1,3 build/watch-candidates/results-$(PLATFORM).tsv | sort | uniq -c
else
measure-watch-candidates:
	@node -e "process.stderr.write('measure-watch-candidates runs on macOS and Linux\n'); process.exit(2)"
endif

# Sets this repository to use .githooks, which checks commit messages and records at commit time.
install-hooks:
	@git config core.hooksPath .githooks
