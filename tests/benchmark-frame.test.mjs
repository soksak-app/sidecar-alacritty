import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { mkdtempSync, readFileSync, readdirSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";
import { nodeExecutable, windows } from "./platform.mjs";
import { STEPS, WORKLOADS, cpuSeconds, parseArguments, stepMedians } from "../scripts/benchmark-frame.mjs";

test("the benchmark reads its arguments and refuses a missing or an unknown value", { timeout: 1000 }, () => {
  const base = ["--service", "/bin/service", "--answer", "leased", "--workload", "statusline"];
  assert.deepEqual(parseArguments(base), { seconds: 15, service: "/bin/service", answer: "leased", workload: "statusline" });
  assert.equal(parseArguments([...base, "--seconds", "3"]).seconds, 3);
  assert.throws(() => parseArguments(["--answer", "leased", "--workload", "idle"]), /--service is required/);
  assert.throws(() => parseArguments(["--service", "s", "--answer", "copied", "--workload", "idle"]), /--answer must be consumed or leased, found copied/);
  assert.throws(() => parseArguments(["--service", "s", "--answer", "leased", "--workload", "busy"]), /--workload must be one of idle, statusline, fullscreen, found busy/);
  assert.throws(() => parseArguments([...base, "--seconds", "0"]), /--seconds must be a positive number, found 0/);
  assert.throws(() => parseArguments([...base, "--rows", "3"]), /unknown argument --rows/);
  assert.throws(() => parseArguments([...base, "--sample"]), /--sample requires a value/);
  assert.equal(parseArguments([...base, "--steps", "--seconds", "3"]).steps, true);
  assert.equal(parseArguments([...base, "--steps", "--seconds", "3"]).seconds, 3);
});

// With --steps the benchmark stores the frame records of the service and reports the median of each step of the draws
// that the measured interval holds; a frame before the interval and a frame without a raster are not counted.
test("the benchmark reports the median of each step of the measured frames", { timeout: 1000 }, () => {
  const frame = (ts, value) => JSON.stringify({ ts_us: ts, event: "sidecar.alacritty.frame",
    fields: Object.fromEntries([...STEPS, "draw_us"].map((name) => [name, value])) });
  const lines = [
    frame(10, 1000),
    frame(20, 1),
    frame(30, 3),
    frame(40, 2),
    JSON.stringify({ ts_us: 50, event: "sidecar.alacritty.frame", fields: { hash_us: 9 } }),
    JSON.stringify({ ts_us: 60, event: "sidecar.alacritty.resize", fields: { draw_us: 7 } }),
  ].join("\n");
  const medians = stepMedians(lines, 20);
  assert.equal(medians.frames, 3);
  for (const name of [...STEPS, "draw_us"]) assert.equal(medians[name], 2, name);
  assert.throws(() => stepMedians("", 0), /the service stored no frame record with draw steps/);
});

test("the benchmark reads the CPU time forms of ps", { timeout: 1000 }, () => {
  assert.equal(cpuSeconds(" 0:02.50\n"), 2.5);
  assert.equal(cpuSeconds("1:02.50"), 62.5);
  assert.equal(cpuSeconds("1:00:02.00"), 3602);
  assert.equal(cpuSeconds("1-00:00:01"), 86401);
  assert.throws(() => cpuSeconds("soon"), /invalid CPU time "soon"/);
});

test("the idle workload sends no output and the others draw on a clock", { timeout: 1000 }, () => {
  assert.equal(WORKLOADS.idle, null);
  assert.match(WORKLOADS.statusline, /0\.033/);
  assert.match(WORKLOADS.fullscreen, /0\.033/);
});

// A benchmark that a person or a limit stops ends the service and removes its folder, which a later run does not see. A
// parent stops it on every platform with the message `stop` of its message channel; on macOS and Linux it stops it also
// with SIGTERM. Windows has no SIGTERM that a process can handle: node ends the child at once there, as TerminateProcess
// does, and no handler of the benchmark runs (S266-16).
const stops = [
  ["the message stop", (benchmark) => benchmark.send("stop")],
  ...(windows ? [] : [["SIGTERM", (benchmark) => benchmark.kill("SIGTERM")]]),
];
for (const [request, stopBenchmark] of stops) {
  test(`a benchmark stopped by ${request} ends its service and removes its folder`, { timeout: 20000 }, async () => {
    const temporary = mkdtempSync(join(tmpdir(), "benchmark-stop-"));
    try {
      const pidFile = join(temporary, "service.pid");
      const service = nodeExecutable(temporary, "service", [
        `process.getBuiltinModule("node:fs").writeFileSync(${JSON.stringify(pidFile)}, String(process.pid));`,
        `await write(process.stderr, "started\\n");`,
        "setInterval(() => {}, 1000);",
        "await new Promise(() => {});",
        "process.exit(0);",
      ].join("\n"));
      const script = fileURLToPath(new URL("../scripts/benchmark-frame.mjs", import.meta.url));
      const benchmark = spawn(process.execPath, [script, "--service", service.file, "--answer", "leased", "--workload", "idle"], {
        env: { ...process.env, ...service.env, TMPDIR: temporary, TEMP: temporary, TMP: temporary },
        stdio: ["ignore", "ignore", "pipe", "ipc"],
      });
      const exited = new Promise((resolve) => benchmark.once("exit", (code, signal) => resolve({ code, signal })));
      // The service writes its process id before its line, so the line is the start of the service and not another text of
      // the benchmark, such as the failure of the start.
      let stderr = "";
      await new Promise((resolve, reject) => {
        benchmark.stderr.setEncoding("utf8");
        benchmark.stderr.on("data", (chunk) => {
          stderr += chunk;
          if (stderr.includes("started\n")) resolve();
        });
        benchmark.once("exit", () => reject(new Error(`the benchmark ended before its service started: ${stderr}`)));
      });
      stopBenchmark(benchmark);
      assert.deepEqual(await exited, { code: 1, signal: null });
      const pid = Number(readFileSync(pidFile, "utf8"));
      assert.throws(() => process.kill(pid, 0), /ESRCH/, "the service still runs");
      assert.deepEqual(readdirSync(temporary).filter((name) => name.startsWith("frame-benchmark-")), []);
    } finally {
      rmSync(temporary, { recursive: true, force: true });
    }
  });
}
