// Copies a file and makes the folder of the copy: node scripts/copy-file.mjs <from> <to>. make build copies the executables that
// Cargo wrote with it, so the recipe needs no mkdir and no cp of a POSIX shell, which the most ordinary Windows lacks (S266-5).
// The copy keeps the mode of the file, so an executable stays executable on macOS and Linux.
import { copyFileSync, mkdirSync } from "node:fs";
import path from "node:path";

const [from, to] = process.argv.slice(2);
if (!from || !to) {
  process.stderr.write("usage: node scripts/copy-file.mjs <from> <to>\n");
  process.exit(2);
}
mkdirSync(path.dirname(to), { recursive: true });
copyFileSync(from, to);
