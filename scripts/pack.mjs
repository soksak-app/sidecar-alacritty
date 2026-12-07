// Writes the npm pack file of a package folder into the folder <out> and names it with the platform key of the release:
// node scripts/pack.mjs <out> <platform> <folder> writes <out>/<name>-<version>-<platform>.tgz (core
// docs/spec/installation.md#sidecar-release). npm pack keeps the execute bit of the executables, which pnpm pack drops. The
// script runs the same on every system, so the recipe of make release needs no POSIX shell (S266-5).
import { spawnSync } from "node:child_process";
import { mkdirSync, renameSync } from "node:fs";
import path from "node:path";

const [out, platform, folder] = process.argv.slice(2);
if (!out || !platform || !folder) {
  process.stderr.write("usage: node scripts/pack.mjs <out> <platform> <folder>\n");
  process.exit(2);
}
mkdirSync(out, { recursive: true });
// npm is npm.cmd on Windows, which node starts only through cmd.exe, so the arguments are quoted there.
const options = { encoding: "utf8", stdio: ["ignore", "pipe", "inherit"] };
const result = process.platform === "win32"
  ? spawnSync(`npm "pack" "--silent" "--pack-destination" "${out}" "${folder}"`, { ...options, shell: true })
  : spawnSync("npm", ["pack", "--silent", "--pack-destination", out, folder], options);
if (result.error) throw result.error;
if (result.status !== 0) process.exit(result.status ?? 1);
const file = result.stdout.trim().split(/\r?\n/).pop();
if (!file?.endsWith(".tgz")) {
  process.stderr.write(`npm pack named no .tgz file: ${JSON.stringify(result.stdout)}\n`);
  process.exit(1);
}
renameSync(path.join(out, file), path.join(out, `${file.slice(0, -".tgz".length)}-${platform}.tgz`));
