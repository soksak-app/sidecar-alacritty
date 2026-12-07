// The parts of the node tests that differ between Windows and the Unix systems, so that each test states one contract and
// runs on every platform (S266-5). The name of this file matches no test pattern of `node --test`.
import { spawnSync } from "node:child_process";
import { chmodSync, copyFileSync, readFileSync, writeFileSync } from "node:fs";
import { createRequire } from "node:module";
import path from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

export const windows = process.platform === "win32";

/** The root folder of the repository as a path of the system. */
export const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

/**
 * The file of a declared executable path: the path itself on macOS and Linux, and the path with `.exe` on Windows (core
 * docs/spec/sidecars.md#executable-file).
 */
export function executableFile(declared) {
  return windows ? `${declared}.exe` : declared;
}

/**
 * The command of `sok-check` of the kit release that package.json pins: node with the program that its `bin` names, because
 * the file of node_modules/.bin is a shell script, which Windows does not start.
 */
export function sokCheck() {
  const require = createRequire(path.join(root, "package.json"));
  const manifest = require.resolve("@soksak/kit/package.json");
  const bin = JSON.parse(readFileSync(manifest, "utf8")).bin["sok-check"];
  return [process.execPath, path.join(path.dirname(manifest), bin)];
}

/** The name of the variable that holds PATH in an environment: Windows reads environment names without letter case. */
export function pathKey(env = process.env) {
  return Object.keys(env).find((key) => key.toUpperCase() === "PATH") ?? "PATH";
}

/** An environment that is env with the folders put before its PATH. */
export function withPathFirst(env, folders) {
  const key = pathKey(env);
  const result = { ...env };
  result[key] = [...folders, env[key]].filter(Boolean).join(path.delimiter);
  return result;
}

/** The variable that names the home folder in which rustup puts `.cargo`: USERPROFILE on Windows and HOME elsewhere. */
export const HOME_VARIABLE = windows ? "USERPROFILE" : "HOME";

/**
 * The variables of an environment that a program of the system needs to start and that a test with its own environment keeps:
 * none on macOS and Linux, and on Windows OS, which the Makefile reads, the system folder, the command interpreter, the program
 * extensions and the temporary folders, without which make, cmd.exe and node do not start.
 */
export function systemEnvironment() {
  if (!windows) return {};
  const kept = {};
  for (const [key, value] of Object.entries(process.env)) {
    if (["OS", "SYSTEMROOT", "WINDIR", "COMSPEC", "PATHEXT", "TEMP", "TMP"].includes(key.toUpperCase())) kept[key] = value;
  }
  return kept;
}

/** The absolute path of a program on the PATH of this process, which a test runs with an environment of another PATH. */
export function programOnPath(name) {
  const result = windows
    ? spawnSync("where", [name], { encoding: "utf8" })
    : spawnSync("/bin/sh", ["-c", `command -v ${name}`], { encoding: "utf8" });
  const found = result.status === 0 ? result.stdout.split(/\r?\n/).find(Boolean) : undefined;
  if (!found) throw new Error(`${name} is not on PATH: ${result.stderr ?? result.error}`);
  return found;
}

/**
 * The make that runs the Makefile: /usr/bin/make on macOS and Linux, where it is the GNU Make 3.81 of macOS whose lookup of a
 * recipe program S108 describes, and the GNU make on PATH on Windows, which runs the recipes with cmd.exe when no sh is on PATH.
 */
export function makeProgram() {
  return windows ? programOnPath("make") : "/usr/bin/make";
}

/**
 * The folders that a test with its own PATH keeps so that make runs: the folder of this node, which the Makefile runs in
 * $(shell) and in its recipes, and the folders of the shell of make, /usr/bin and /bin, or on Windows the system folder that
 * holds cmd.exe.
 */
export function makeFolders() {
  const node = path.dirname(process.execPath);
  if (!windows) return [node, "/usr/bin", "/bin"];
  const system = process.env.SystemRoot ?? process.env.SYSTEMROOT;
  if (!system) throw new Error("SystemRoot is not set");
  return [node, path.join(system, "System32")];
}

/** The output of a program with the line ends of Unix: make for Windows writes `\r\n`. */
export function lines(text) {
  return text.replace(/\r\n/g, "\n");
}

/**
 * Writes a program `name` into folder, started by its name like the program that it stands in for, which runs `body`, the
 * text of an async JavaScript function body, with `write(stream, text)`, which resolves when the stream took the text; the body
 * ends with `process.exit(<status>)`. It returns the file and the variables that its environment needs.
 *
 * On macOS and Linux the program is a node script with a `#!` line of this node. Windows starts no script by its name, so there
 * the program is a copy of node named `<name>.exe`, and NODE_OPTIONS imports a module that runs the body before node reads the
 * arguments as a script; the module runs it only in a process whose executable has that name, so a node that this process
 * starts with that environment runs as usual. The copy of node answers `--version` itself, before it imports the module.
 */
export function nodeProgram(folder, name, body) {
  const run = `const write = (stream, text) => new Promise((resolve) => stream.write(text, resolve));\n${body}\n`;
  if (!windows) {
    const file = path.join(folder, name);
    writeFileSync(file, `#!${process.execPath}\n(async () => {\n${run}})();\n`);
    chmodSync(file, 0o755);
    return { file, env: {} };
  }
  const file = path.join(folder, `${name}.exe`);
  copyFileSync(process.execPath, file);
  const module = path.join(folder, `${name}-program.mjs`);
  writeFileSync(module, [
    `import { basename } from "node:path";`,
    `if (basename(process.execPath).toLowerCase() === ${JSON.stringify(`${name}.exe`)}) {`,
    run,
    "}",
    "",
  ].join("\n"));
  return { file, env: { NODE_OPTIONS: `--import ${JSON.stringify(pathToFileURL(module).href)}` } };
}

/**
 * Writes a program `name` into folder like `nodeProgram`, for a program whose first argument can start with `--`. On macOS
 * and Linux it is the script of `nodeProgram`, which node starts with every argument after the script. On Windows the copy of
 * node of `nodeProgram` reads such an argument as an option of node and ends with `bad option` before its module runs, so
 * there the program is a single executable application of node (`node --build-sea`), which hands every argument to its
 * script. It returns the file and the variables that its environment needs.
 */
export function nodeExecutable(folder, name, body) {
  if (!windows) return nodeProgram(folder, name, body);
  const script = path.join(folder, `${name}-main.cjs`);
  writeFileSync(script, `const write = (stream, text) => new Promise((resolve) => stream.write(text, resolve));\n(async () => {\n${body}\n})();\n`);
  const config = path.join(folder, `${name}-sea.json`);
  const file = path.join(folder, `${name}.exe`);
  writeFileSync(config, JSON.stringify({ main: script, output: file, disableExperimentalSEAWarning: true, useCodeCache: false }));
  const result = spawnSync(process.execPath, ["--build-sea", config], { encoding: "utf8" });
  if (result.status !== 0) throw new Error(`node --build-sea failed: ${result.stderr}${result.error ?? ""}`);
  return { file, env: {} };
}
