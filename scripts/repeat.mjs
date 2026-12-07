// Runs a command COUNT times and reports each run with its elapsed time: node scripts/repeat.mjs <count> <program> [args...].
// The first failing run prints its output and fails. make repeat runs the tests through it, so its recipe needs no loop of a
// POSIX shell, which the most ordinary Windows lacks (S202, S266-5).
import { spawnSync } from "node:child_process";

const [count, program, ...args] = process.argv.slice(2);
if (!/^[1-9][0-9]*$/.test(count ?? "") || !program) {
  process.stderr.write("make repeat requires COUNT=<n> with n >= 1\n");
  process.exit(2);
}
const runs = Number(count);
for (let run = 1; run <= runs; run++) {
  const started = Date.now();
  // The output of a run is kept and printed only when the run fails; stdout and stderr are printed in that order.
  const result = spawnSync(program, args, { encoding: "utf8", maxBuffer: 1024 * 1024 * 1024 });
  const seconds = Math.round((Date.now() - started) / 1000);
  if (result.error || result.status !== 0) {
    process.stdout.write(result.stdout ?? "");
    process.stdout.write(result.stderr ?? "");
    if (result.error) process.stdout.write(`${result.error.message}\n`);
    process.stdout.write(`FAIL run ${run} of ${runs} after ${seconds} s\n`);
    process.exit(1);
  }
  process.stdout.write(`PASS run ${run} of ${runs} in ${seconds} s\n`);
}
