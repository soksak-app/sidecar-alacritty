// make check-range checks the commit messages and the checklist history of a range, and no git hook runs at a push (S262).
import test from "node:test";
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync } from "node:fs";
import { homedir, tmpdir } from "node:os";
import path from "node:path";
import { HOME_VARIABLE, lines, makeFolders, makeProgram, nodeProgram, root, systemEnvironment, windows } from "./platform.mjs";

// Cargo names an executable <name>.exe for a Windows target, and make build copies it under the same name (S266-5).
const EXE = windows ? "\\.exe" : "";
// The cargo of a recipe line: make for Windows names cargo by its path, which ends with .exe (S266-5).
const CARGO = String.raw`\bcargo(?:\.exe)?`;

// Prints the recipe of a target without running it; the recipe lines name every command the target runs.
// MAKEFLAGS and RANGE may come from an outer make, so they are removed.
// A make run inside another make prints its directory, so the recipe is printed without it. make for Windows ends its lines
// with \r\n, which the recipe reads as \n.
function recipe(target, variables = []) {
  const env = { ...process.env };
  delete env.MAKEFLAGS;
  delete env.RANGE;
  delete env.CARGO_TARGET_DIR;
  const result = spawnSync(makeProgram(), ["-n", "--no-print-directory", ...variables, target], { cwd: root, encoding: "utf8", timeout: 30000, env });
  assert.equal(result.status, 0, `make -n ${target} failed: ${result.stderr}`);
  return lines(result.stdout);
}

// A published commit is kept, so CI checks the message and the checklist history of each commit since the previous release tag
// (core docs/spec/installation.md#release-checks); make test runs the format check.
test("make check-range runs the commit message check and the checklist history check of RANGE (S96, S262)", { timeout: 30000 }, () => {
  const commands = recipe("check-range", ["RANGE=v0.0.1..HEAD"]).trim().split("\n").filter((line) => !line.startsWith("test -n "));
  assert.deepEqual(commands, [
    'pnpm exec sok-check commits "v0.0.1..HEAD"',
    'pnpm exec sok-check docs --range "v0.0.1..HEAD"',
  ]);
});

test("make check-range without RANGE names its usage and fails (S262)", { timeout: 30000 }, () => {
  const env = { ...process.env };
  delete env.MAKEFLAGS;
  delete env.RANGE;
  const result = spawnSync(makeProgram(), ["-s", "--no-print-directory", "check-range"], { cwd: root, encoding: "utf8", timeout: 25000, env });
  assert.equal(result.status, 2, result.stderr);
  assert.match(lines(result.stderr), /^make check-range RANGE=<revision range>\n/);
});

// The most ordinary Windows has no sh, and GNU Make for Windows then runs a recipe with cmd.exe or as a program, so a recipe
// that runs on Windows uses no syntax of a POSIX shell: no list or pipe operator, no command substitution, no single quotes and
// no POSIX tool; the text of a double-quoted argument is left out (S266-5).
test("the recipes that run on Windows use no syntax of a POSIX shell (S266-5)", { timeout: 60000 }, () => {
  const targets = [
    ["install", []],
    ["build", []],
    ["release", ["OUT=releases"]],
    ["test", []],
    ["repeat", ["PACKAGE=soksak-sidecar-alacritty-core", "COUNT=2", "TEST=encoding_a_screen_line_does_not_copy_each_cell"]],
    ["check-range", ["RANGE=v0.0.1..HEAD"]],
    ["benchmark-frame", []],
  ];
  for (const [target, variables] of targets) {
    // The check of the native process identity package is a recipe of macOS alone.
    for (const line of recipe(target, variables).split("\n").filter((text) => text && !text.includes("native-process-identity-darwin"))) {
      // A command of macOS and Linux takes the variables of Cargo in front of it; cmd.exe reads no such assignment, and on
      // Windows the line has none.
      const command = windows ? line : line.replace(/^(?:\s*[A-Z_]+=(?:"[^"]*"|\S*))+\s+/, "");
      const bare = command.replace(/"[^"]*"/g, '""');
      assert.doesNotMatch(bare, /\|\||&&|[|;`']|\$\(|\$\{|^\s*(?:test|cp|mv|mkdir|rm|case|if|for|while)\b/, `make ${target} runs ${JSON.stringify(line)}`);
      if (windows) assert.doesNotMatch(bare, /^\s*[A-Z_]+=/, `make ${target} assigns a variable before ${JSON.stringify(line)}`);
    }
  }
});

test("no git hook runs at a push (S262)", { timeout: 30000 }, () => {
  assert.equal(existsSync(path.join(root, ".githooks", "pre-push")), false, "a pre-push hook runs checks at a push");
});

test("make build and release pass an explicit diagnostics feature to Cargo (S78)", { timeout: 30000 }, () => {
  const build = recipe("build", ["FEATURES=diagnostics"]);
  const release = recipe("release", ["FEATURES=diagnostics", "OUT=/tmp/vt-s78-dry-run"]);
  assert.match(build, new RegExp(`${CARGO} build\\s+--features diagnostics\\s+-p soksak-sidecar-alacritty`));
  assert.match(release, new RegExp(`${CARGO} build\\s+--features diagnostics\\s+-p soksak-sidecar-alacritty`));
  assert.match(release, /^node scripts\/pack\.mjs "\/tmp\/vt-s78-dry-run" "(?:darwin|linux|windows)-(?:arm64|x64)" \.\/alacritty$/m);
});

// Each Rust test reports its own result, elapsed time and time limit through cargo-nextest with the declared config (S76).
test("make test runs each Rust test through cargo-nextest with the declared config (S76)", { timeout: 30000 }, () => {
  const commands = recipe("test");
  const harnessLines = commands.split("\n").filter((line) => /cargo test\b/.test(line));
  assert.deepEqual(harnessLines.filter((line) => !/--doc\b/.test(line)), [], "make test runs a Rust test through the default harness");
  assert.match(commands, /node scripts\/nextest-run\.mjs --config-file \.config\/nextest\.toml[^\n]*--workspace/);
  const config = readFileSync(path.join(root, ".config", "nextest.toml"), "utf8");
  assert.match(config, /terminate-after\s*=/, "the nextest config declares no per-test termination limit");
});

// cargo-nextest does not run doc tests, and the doc-test output of cargo has no per-test time or limit, so make test runs no
// doc test: the usage examples of the Rust sources are unit tests that run through cargo-nextest (S76-2).
test("make test runs no doc test, so every Rust test has a nextest time and limit (S76-2)", { timeout: 30000 }, () => {
  const commands = recipe("test");
  assert.deepEqual(commands.split("\n").filter((line) => /cargo test\b.*--doc\b/.test(line)), [], "make test runs a doc test");
});

// The installation stage is make install (core docs/spec/plugins.md#repositories); the build and the tests consume what it installed.
// Cargo writes the executables where CARGO_TARGET_DIR names, so the copy reads the same folder (S101). scripts/copy-file.mjs
// copies them and makes the folder of the copy, without the cp and mkdir of a POSIX shell (S266-5).
test("make build copies the executables from the target directory of Cargo (S101)", { timeout: 30000 }, () => {
  const copy = (from, to) => new RegExp(`^node scripts/copy-file\\.mjs ${from}${EXE} ${to}${EXE}$`, "m");
  const named = recipe("build", ["CARGO_TARGET_DIR=/tmp/sidecar-alacritty-S101-dry-run"]);
  assert.match(named, copy("/tmp/sidecar-alacritty-S101-dry-run/debug/sok-alacritty", "alacritty/build/sok-alacritty"));
  assert.match(named, copy("/tmp/sidecar-alacritty-S101-dry-run/debug/sok-alacritty-replay", "alacritty/build/sok-alacritty-replay"));
  const unnamed = recipe("build");
  assert.match(unnamed, copy("target/debug/sok-alacritty", "alacritty/build/sok-alacritty"));
  assert.match(unnamed, copy("target/debug/sok-alacritty-replay", "alacritty/build/sok-alacritty-replay"));
});

test("make install installs the locked dependencies, and no other target installs (F275-vt-sidecar)", { timeout: 30000 }, () => {
  assert.deepEqual(recipe("install").trim().split("\n"), ["pnpm install --frozen-lockfile"]);
  const makefile = readFileSync(path.join(root, "Makefile"), "utf8");
  assert.deepEqual(makefile.split("\n").filter((line) => /^[^\t#][^:=]*:(?!=).*\bnode_modules\b/.test(line)), [], "a target depends on node_modules");
});

// Every test of the frame binary that the diagnostics feature declares runs: a filter by name leaves a new one out.
test("make test runs every frame test of the diagnostics build (S1-15)", { timeout: 30000 }, () => {
  const line = recipe("test").split("\n").find((text) => /--features diagnostics --test frame_strip_test/.test(text));
  assert.ok(line, "make test does not run the frame tests with the diagnostics feature");
  assert.doesNotMatch(line, / -E /);
});

test("make benchmark-frame runs the benchmark with the declared service, answer and workload (S1-14)", { timeout: 30000 }, () => {
  const line = recipe("benchmark-frame", ["SERVICE=/bin/service", "ANSWER=consumed", "WORKLOAD=idle"]).trim().split("\n").at(-1);
  assert.equal(line, "node scripts/benchmark-frame.mjs --service /bin/service --answer consumed --workload idle");
});

// cc compiles the Objective-C frame of the core for MACOSX_DEPLOYMENT_TARGET and rustc links for it. Without it cc compiles
// for the version of the SDK and rustc links for its own default, so every command that runs Cargo, and the tests that
// start Cargo, give it MACOS_MINIMUM, the one value of the Makefile (S107). cmd.exe reads no assignment in front of a command,
// and Cargo of Windows reads no MACOSX_DEPLOYMENT_TARGET, so on Windows the commands carry none (S266-5).
test("each command of build, test and repeat that runs Cargo gives it MACOS_MINIMUM (S107)", { timeout: 30000 }, () => {
  const definitions = readFileSync(path.join(root, "Makefile"), "utf8").split("\n").filter((line) => /^MACOS_MINIMUM\s*=/.test(line));
  assert.equal(definitions.length, 1, "the Makefile must define MACOS_MINIMUM once");
  const minimum = definitions[0].replace(/^MACOS_MINIMUM\s*=\s*/, "").trim();
  assert.match(minimum, /^\d+\.\d+$/, `MACOS_MINIMUM is ${JSON.stringify(minimum)}`);
  const target = new RegExp(`(?:^|\\s)MACOSX_DEPLOYMENT_TARGET=${minimum.replace(".", "\\.")}\\s`);
  const recipes = [recipe("build"), recipe("test"), recipe("repeat", ["PACKAGE=soksak-sidecar-alacritty-core", "COUNT=1"])];
  const commands = recipes.flatMap((text) => text.split("\n")).filter((line) => new RegExp(`${CARGO} (?:build|clippy|test)\\b|nextest-run\\.mjs|node --test tests/`).test(line));
  assert.ok(commands.some((line) => line.includes("node --test tests/")), "make test runs no node test");
  for (const command of commands) {
    if (windows) {
      assert.doesNotMatch(command, /MACOSX_DEPLOYMENT_TARGET=/, `the command assigns a variable in front of it on Windows: ${command}`);
    } else {
      assert.match(command, target, `the command gives Cargo no MACOSX_DEPLOYMENT_TARGET=${minimum}: ${command}`);
    }
  }
});

// rustc reports a linked object that was built for a newer macOS than the link under the lint linker_info, which is
// allowed by default, so the link prints nothing. Every member of the workspace warns on it, so rustc prints the line that
// scripts/check-link.mjs reads (S107).
test("every member of the workspace prints linker_info (S107)", { timeout: 30000 }, () => {
  const workspace = readFileSync(path.join(root, "Cargo.toml"), "utf8");
  const lints = workspace.match(/^\[workspace\.lints\.rust\]\n((?:[^[\n].*\n?)*)/m);
  assert.ok(lints, "Cargo.toml declares no [workspace.lints.rust]");
  assert.match(lints[1], /^linker_info = "warn"$/m, "the workspace does not warn on linker_info");
  const members = JSON.parse(workspace.match(/^members = (\[.*\])$/m)[1]);
  assert.notEqual(members.length, 0);
  for (const member of members) {
    const manifest = readFileSync(path.join(root, member, "Cargo.toml"), "utf8");
    assert.match(manifest, /^\[lints\]\nworkspace = true$/m, `${member}/Cargo.toml does not take the lints of the workspace`);
  }
});

// rustup installs cargo in $CARGO_HOME/bin, which is ~/.cargo/bin when CARGO_HOME is unset (S109), and adds that folder to
// PATH in the shell profile, which the shell of make does not read. GNU Make 3.81 runs a recipe line without shell
// characters itself and looks its program up in its own PATH, not in the PATH that the Makefile exports, so the Makefile
// resolves cargo once into CARGO with scripts/find-cargo.mjs and every recipe runs $(CARGO) (S108, S266-5).
const cargoHome = process.env.CARGO_HOME || path.join(homedir(), ".cargo");

// Runs the line `$(CARGO) --version`, which holds no shell character, as a probe target after the Makefile.
function cargoVersion(env) {
  return spawnSync(makeProgram(), ["-s", "--no-print-directory", "-f", "Makefile", "-f", "-", "run-cargo"], {
    cwd: root,
    input: "run-cargo:\n\t$(CARGO) --version\n",
    encoding: "utf8",
    timeout: 25000,
    env,
  });
}

test("a recipe line that make runs without a shell runs the cargo of CARGO_HOME without it on PATH (S109)", { timeout: 30000 }, () => {
  const bin = path.join(cargoHome, "bin");
  const PATH = process.env.PATH.split(path.delimiter).filter((folder) => path.resolve(folder) !== path.resolve(bin)).join(path.delimiter);
  const env = { ...systemEnvironment(), [HOME_VARIABLE]: homedir(), PATH };
  for (const name of ["CARGO_HOME", "RUSTUP_HOME"]) if (process.env[name]) env[name] = process.env[name];
  const result = cargoVersion(env);
  assert.equal(result.status, 0, `make runs no cargo: ${result.stdout}${result.stderr}`);
  assert.match(result.stdout, /^cargo \d+\.\d+\.\d+/);
});

test("make runs the cargo in the bin folder of the CARGO_HOME that the environment names (S109)", { timeout: 30000 }, (t) => {
  const folder = mkdtempSync(path.join(tmpdir(), "cargo-home-"));
  t.after(() => rmSync(folder, { recursive: true, force: true }));
  mkdirSync(path.join(folder, "cargo-home", "bin"), { recursive: true });
  // On Windows the program is a copy of node, which answers --version with its own version.
  const printed = windows ? process.version : "cargo 0.0.0 of CARGO_HOME";
  nodeProgram(path.join(folder, "cargo-home", "bin"), "cargo", `await write(process.stdout, ${JSON.stringify(`${printed}\n`)});\nprocess.exit(0);`);
  const result = cargoVersion({
    ...systemEnvironment(),
    [HOME_VARIABLE]: folder,
    CARGO_HOME: path.join(folder, "cargo-home"),
    PATH: makeFolders().join(path.delimiter),
  });
  assert.equal(result.status, 0, `make runs no cargo: ${result.stdout}${result.stderr}`);
  assert.equal(lines(result.stdout), `${printed}\n`);
});

test("every recipe line runs cargo through $(CARGO) (S108)", { timeout: 5000 }, () => {
  const lines = readFileSync(path.join(root, "Makefile"), "utf8").split("\n").filter((line) => line.startsWith("\t"));
  // A quoted string is an argument, such as a message that names cargo, so it is left out.
  const bare = lines.filter((line) => /(?:^|[\s;|&(])cargo(?=\s|$)/.test(line.replaceAll("$(CARGO)", "").replace(/"[^"]*"/g, '""')));
  assert.deepEqual(bare, [], "a recipe line runs cargo by name");
});

// A target that runs cargo stops with a message when no cargo was found, and the targets that run no cargo do not need one.
test("build, test and repeat check that cargo was found, and the check names the folder of rustup (S108)", { timeout: 30000 }, () => {
  for (const [target, variables] of [["build", []], ["test", []], ["repeat", ["PACKAGE=soksak-sidecar-alacritty-core", "COUNT=1"]]]) {
    assert.match(recipe(target, variables), /^node -e "[^"]*cargo is on neither PATH nor[^"]*" ".*cargo(?:\.exe)?" "[^"]*"$/m,
      `make ${target} does not check that cargo was found`);
  }
  const home = windows ? "C:/nonexistent" : "/nonexistent";
  const result = spawnSync(makeProgram(), ["-s", "--no-print-directory", "check-cargo"], {
    cwd: root,
    encoding: "utf8",
    timeout: 25000,
    env: { ...systemEnvironment(), [HOME_VARIABLE]: home, PATH: makeFolders().join(path.delimiter) },
  });
  assert.notEqual(result.status, 0, result.stderr);
  assert.match(result.stderr, new RegExp(`cargo is on neither PATH nor ${home}/\\.cargo/bin`));
});

// Each command that links runs under the link check: Cargo through scripts/check-link.mjs, and cargo-nextest through
// scripts/nextest-run.mjs, which reads the output of Cargo with the same check (S107).
test("each Cargo command of build, test and repeat runs under the link check (S107)", { timeout: 30000 }, () => {
  const recipes = [recipe("build"), recipe("test"), recipe("repeat", ["PACKAGE=soksak-sidecar-alacritty-core", "COUNT=1"])];
  const commands = recipes.flatMap((text) => text.split("\n")).filter((line) => new RegExp(`${CARGO} (?:build|clippy|test|nextest)\\b|nextest-run\\.mjs`).test(line));
  assert.notEqual(commands.length, 0);
  for (const command of commands) {
    assert.match(command, new RegExp(`\\bnode scripts/check-link\\.mjs \\S*${CARGO} (?:build|clippy|test)\\b|\\bnode scripts/nextest-run\\.mjs\\b`), `the command runs Cargo outside the link check: ${command}`);
  }
});

// A test that measures the allocations or the footprint of its process, as the tests of screen_allocations_test.rs and
// frame_memory_test.rs do, requires that no other test runs in that process. make test runs each test in its own process
// through cargo-nextest, so make repeat runs the tests through the same runner instead of cargo test, which runs the tests
// of one binary in threads of one process (S202). scripts/repeat.mjs runs that command COUNT times (S266-5).
test("make repeat runs each test in its own process through the runner of make test (S202)", { timeout: 30000 }, () => {
  const commands = recipe("repeat", ["PACKAGE=soksak-sidecar-alacritty-core", "COUNT=1", "TEST=encoding_a_screen_line_does_not_copy_each_cell"]).split("\n");
  assert.ok(!commands.some((line) => new RegExp(`${CARGO} test\\b`).test(line)), `make repeat runs cargo test:\n${commands.join("\n")}`);
  const runs = commands.filter((line) => /\bnode scripts\/nextest-run\.mjs --config-file \.config\/nextest\.toml\b/.test(line));
  assert.equal(runs.length, 1, `make repeat runs no cargo-nextest run:\n${commands.join("\n")}`);
  assert.match(runs[0], /\bnode scripts\/repeat\.mjs "1" node scripts\/nextest-run\.mjs /);
  assert.match(runs[0], / -p soksak-sidecar-alacritty-core /);
  assert.match(runs[0], / -E "test\(=encoding_a_screen_line_does_not_copy_each_cell\)"/);
});
