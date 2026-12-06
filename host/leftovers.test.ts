import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { mkdirSync, mkdtempSync, realpathSync, rmSync, symlinkSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import { leftovers, reap } from "./leftovers.ts";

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

test("the run base is canonical when TMPDIR is a symlink", { skip: process.platform !== "linux" }, () => {
  const real = realpathSync(mkdtempSync(join(tmpdir(), "tg-real-")));
  const link = join(tmpdir(), `tg-link-${process.pid}`);
  symlinkSync(real, link);
  try {
    mkdirSync(join(real, "x"));
    const out = spawn(process.execPath, ["--import", "tsx", "-e",
      `import("${join(import.meta.dirname, "leftovers.ts")}").then(m => { console.log(m.tmpDir("p-")); })`],
      { env: { ...process.env, TMPDIR: link }, stdio: ["ignore", "pipe", "inherit"] });
    return new Promise<void>((ok, bad) => {
      let got = "";
      out.stdout.on("data", (d) => (got += d));
      out.on("exit", () => {
        try { assert.ok(got.trim().startsWith(real + "/"), `${got.trim()} under ${real}`); ok(); } catch (e) { bad(e); }
      }).on("error", bad);
    }).finally(() => { rmSync(link); rmSync(real, { recursive: true, force: true }); });
  } catch (e) { rmSync(link); throw e; }
});
