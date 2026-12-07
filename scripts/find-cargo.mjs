// Prints the path of the cargo that make runs: node scripts/find-cargo.mjs <cargo home> prints the cargo of <cargo home>/bin,
// else the first cargo of PATH, and prints nothing when there is none (S108, S266-5). The Makefile resolves cargo once with
// this script, because GNU Make 3.81 looks the program of a recipe line up in its own PATH and $(shell) does not receive the
// exported PATH, and because the most ordinary Windows has no sh whose `command -v` would find it. The path has forward
// slashes, which a program of Windows reads and which sh, when make runs the recipes with it, does not read as escapes. On
// Windows the program is cargo.exe.
import { accessSync, constants, statSync } from "node:fs";
import path from "node:path";

const [home] = process.argv.slice(2);
const name = process.platform === "win32" ? "cargo.exe" : "cargo";

function isProgram(file) {
  try {
    if (!statSync(file).isFile()) return false;
    // Windows has no execute permission: a file whose name ends with .exe starts.
    if (process.platform !== "win32") accessSync(file, constants.X_OK);
    return true;
  } catch {
    // A missing or unreadable file is not the program; the search continues with the next folder.
    return false;
  }
}

const folders = [home ? path.join(home, "bin") : "", ...(process.env.PATH ?? "").split(path.delimiter)].filter(Boolean);
const found = folders.map((folder) => path.join(folder, name)).find(isProgram);
if (found) process.stdout.write(found.split(path.sep).join("/"));
