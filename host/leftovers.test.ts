import assert from "node:assert/strict";
import { spawn, spawnSync } from "node:child_process";
import { mkdtempSync, readFileSync, realpathSync, rmSync, symlinkSync, unlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { once } from "node:events";
import { join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { test } from "node:test";
import { leftovers, reap, tmpDir } from "./leftovers.ts";

test("finds and reaps a process whose path has non-ASCII characters", { skip: process.platform !== "linux" }, async () => {
  const dir = mkdtempSync(join(tmpdir(), "tg-é-"));
  const child = spawn("sleep", ["30"], { cwd: dir, env: { ...process.env, TG_ROOT: dir }, stdio: "ignore" });
  try {
    assert.deepEqual(leftovers(dir).map((p) => p.pid), [child.pid]);
    const gone = new Promise((ok) => child.once("exit", ok));
    assert.equal(reap(dir).length, 1);
    await gone;
    assert.deepEqual(leftovers(dir), []);
  } finally {
    child.kill("SIGKILL");
    rmSync(dir, { recursive: true, force: true });
  }
});

test("a process without this run's marker is left alone, even when it names the root", { skip: process.platform !== "linux" }, () => {
  const dir = tmpDir("other-");
  const child = spawn("sleep", ["30"], { cwd: dir, env: { PATH: process.env.PATH, TG_ROOT: dir }, stdio: "ignore" });
  try {
    assert.deepEqual(leftovers(dir), []);
    assert.deepEqual(reap(dir), []);
  } finally {
    child.kill("SIGKILL");
  }
});

test("the run base is canonical when TMPDIR is a symlink", { skip: process.platform !== "linux" }, () => {
  const real = realpathSync(mkdtempSync(join(tmpdir(), "tg-real-")));
  const link = join(tmpdir(), `tg-link-${process.pid}`);
  symlinkSync(real, link);
  try {
    const out = spawnSync(process.execPath, ["--import", "tsx", "-e",
      `import("${join(import.meta.dirname, "leftovers.ts")}").then(m => { console.log(m.tmpDir("p-")); })`],
      { env: { ...process.env, TMPDIR: link }, encoding: "utf8" });
    assert.equal(out.status, 0, out.stderr);
    assert.ok(out.stdout.trim().startsWith(real + "/"), `${out.stdout.trim()} under ${real}`);
  } finally {
    unlinkSync(link);
    rmSync(real, { recursive: true, force: true });
  }
});

test("a descendant that names no test path still counts: flock's command", { skip: process.platform !== "linux" }, async () => {
  const lock = join(tmpDir("lock-"), "lock");
  const holder = spawn("flock", ["-x", lock, "sleep", "30"], { stdio: "ignore" });
  const sleeping = () => leftovers().filter((p) => p.cmd === "sleep 30");
  try {
    // flock forks its command: poll /proc until the real process shows up, there is no event for it
    for (let t = 0; t < 2000 && sleeping().length === 0; t += 20) await delay(20);
    const gone = once(holder, "exit");
    holder.kill("SIGKILL");
    await gone;
    assert.equal(sleeping().length, 1, "flock's child outlives it");
    reap();
    assert.deepEqual(leftovers(), []);
  } finally {
    holder.kill("SIGKILL");
    for (const p of sleeping()) process.kill(p.pid, "SIGKILL");
  }
});

test("pnpm test fails a file that forgets a child at once, instead of waiting for the child", { skip: process.platform !== "linux" }, () => {
  const repo = join(import.meta.dirname, "..");
  const flags = (JSON.parse(readFileSync(join(repo, "package.json"), "utf8")).scripts.test as string)
    .split(" ").filter((a) => a.startsWith("--"));
  const dir = tmpDir("forgets-");
  const fixture = join(dir, "forgets.test.ts");
  writeFileSync(fixture, `import { spawn } from "node:child_process";
import { writeFileSync } from "node:fs";
import { test } from "node:test";
test("forgets", () => {
  writeFileSync(${JSON.stringify(join(dir, "pid"))}, String(spawn("sleep", ["60"], { stdio: "ignore" }).pid));
});
`);
  const env = { ...process.env };
  delete env.NODE_TEST_CONTEXT;
  const run = spawnSync(join(repo, "node_modules/.bin/tsx"), [...flags, fixture], { cwd: repo, env, encoding: "utf8", timeout: 20000 });
  const pid = Number(readFileSync(join(dir, "pid"), "utf8"));
  try {
    assert.ok(Number.isInteger(pid) && pid > 0, `the fixture wrote its child's pid: ${run.stdout + run.stderr}`);
    assert.equal(run.status, 1, run.stdout + run.stderr);
    assert.match(run.stdout + run.stderr, /processes left running by the tests \(1\):\n {2}\d+ sleep 60/);
    const stat = (() => { try { return readFileSync(`/proc/${pid}/stat`, "utf8"); } catch { return ""; } })();
    assert.ok(stat === "" || /^\d+ \(.*\) Z/s.test(stat), `sleep ${pid} killed`);
  } finally {
    if (Number.isInteger(pid) && pid > 0) try { process.kill(pid, "SIGKILL"); } catch { /* gone */ }
  }
});
