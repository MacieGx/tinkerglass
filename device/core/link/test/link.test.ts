// Host tests for the link (core.link): the host build (-DTG_HOST: paths under $TG_ROOT) with
// fifos as its endpoint files, the TypeScript client of host/core/src/link.ts as the host (so
// they also check that client's hand-written protobuf against the nanopb code), and the test
// playing core.menu (it takes run/menu/launch.req and starts the app).
// Run: pnpm test (or tsx --test device/core/link/test/link.test.ts); Linux only (mkfifo, /proc).
import assert from "node:assert/strict";
import { execFileSync, spawn, type ChildProcess } from "node:child_process";
import { copyFileSync, createReadStream, createWriteStream, existsSync, mkdirSync, mkdtempSync, readFileSync, realpathSync, rmSync, unlinkSync, writeFileSync, type ReadStream, type WriteStream } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { after, before, describe, test } from "node:test";
import { fileURLToPath } from "node:url";
import { buildHostLink } from "../../../runtime/tgd/test/hostbuild.ts";
import { CODE, ControlLink, FRAME_HEADER, LinkError, ROLE, frame, type Pipe } from "../../../../host/core/src/link.ts";

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../../..");
const linux = process.platform === "linux";
const BIN = mkdtempSync(join(tmpdir(), "link-bin-"));
const LINK = join(BIN, "tinkerglass_link");
// the apps: our own programs, compiled here. Not copies of sleep/true: where coreutils is one
// multi-call binary (uutils, Ubuntu 26.04) a copy named "app" is neither.
const APPS = { demo: join(BIN, "sleeper"), quick: join(BIN, "exiter") };
const APP_SRC = {
  demo: "#include <stdlib.h>\n#include <unistd.h>\nint main(int c, char **v) { sleep(c > 1 ? (unsigned)atoi(v[1]) : 30); return 0; }\n",
  quick: "int main(void) { return 0; }\n",
};
const procs: ChildProcess[] = [];
const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));
async function until(f: () => boolean, ms = 5000, what = "condition") {
  const end = Date.now() + ms;
  while (Date.now() < end) { if (f()) return; await sleep(20); }
  throw new Error(`timed out waiting for ${what}`);
}

before(() => {
  if (!linux) return;
  buildHostLink(REPO, LINK);
  for (const [m, out] of Object.entries(APPS)) {
    writeFileSync(`${out}.c`, APP_SRC[m as keyof typeof APPS]);
    execFileSync("cc", ["-O1", "-o", out, `${out}.c`], { stdio: "inherit" });
  }
});
after(() => {
  for (const p of procs) p.kill("SIGKILL");
  rmSync(BIN, { recursive: true, force: true });
});

interface Root { dir: string; version: string; run: string; env: NodeJS.ProcessEnv; menu?: NodeJS.Timeout }

const MENU = [
  // <id> <priority> <label> <subtitle> <icon> <run> <args>
  "demo.app\t100\tDemo\tA demo\t\tmods/demo/bin/app\t-b",
  "quick.app\t90\tQuick\t\t\tmods/quick/bin/app\t",
  "core.settings.app\t80\tSettings\t\t\tcore/bin/settings\t",
];

function makeRoot(): Root {
  const dir = realpathSync(mkdtempSync(join(tmpdir(), "link-")));
  const version = join(dir, "vendor/tinkerglass/v1-test");
  const run = join(dir, "data/vendor/tinkerglass/run");
  for (const d of ["menu", "link", "demo", "quick"]) mkdirSync(join(run, d), { recursive: true });
  mkdirSync(join(dir, "data/vendor/tinkerglass/log"), { recursive: true });
  for (const f of ["tgc0", "tgc1"]) {
    mkdirSync(join(dir, "dev/usb-ffs", f), { recursive: true });
    for (const ep of ["ep1", "ep2"]) execFileSync("mkfifo", [join(dir, "dev/usb-ffs", f, ep)]);
  }
  // the apps, copied per root (their /proc/<pid>/exe is the copy): demo sleeps, quick exits at once
  for (const [m, bin] of Object.entries(APPS)) {
    mkdirSync(join(version, "mods", m, "bin"), { recursive: true });
    copyFileSync(bin, join(version, "mods", m, "bin/app"));
    execFileSync("chmod", ["755", join(version, "mods", m, "bin/app")]);
  }
  writeFileSync(join(version, "menu"), MENU.join("\n") + "\n");
  writeFileSync(join(run, "session"), "mode=boot tgd=1 ui=2 started=3 healthy=1\n");
  return { dir, version, run, env: { ...process.env, TG_ROOT: dir } };
}

function startLink(r: Root): ChildProcess {
  const p = spawn(LINK, [r.version], { env: r.env, stdio: "ignore" });
  procs.push(p);
  return p;
}

/** core.menu's part: take the request, start the app; `ready` after readyMs (demo writes it). */
function playMenu(r: Root, opts: { readyMs?: number } = {}): string[] {
  const lines: string[] = [];
  const req = join(r.run, "menu/launch.req");
  r.menu = setInterval(() => {
    if (!existsSync(req)) return;
    const line = readFileSync(req, "utf8").trim();
    unlinkSync(req);
    lines.push(line);
    const mod = line.split(" ")[0].split(".")[0];
    const app = spawn(join(r.version, "mods", mod, "bin/app"), ["30"], { stdio: "ignore", detached: true });
    procs.push(app);
    if (mod === "demo" && opts.readyMs !== undefined)
      setTimeout(() => writeFileSync(join(r.run, "demo/ready"), `${app.pid}\n`), opts.readyMs);
  }, 20);
  return lines;
}

function cleanup(r: Root) {
  if (r.menu) clearInterval(r.menu);
}

/** The host end of one control interface: write frames into ep1, read ep2. */
function fifoPipe(r: Root, n: 0 | 1): Pipe & { raw(b: Uint8Array): void } {
  const dir = join(r.dir, "dev/usb-ffs", `tgc${n}`);
  const w: WriteStream = createWriteStream(join(dir, "ep1"));
  const rd: ReadStream = createReadStream(join(dir, "ep2"));
  const chunks: Buffer[] = [];
  let wake: (() => void) | null = null;
  rd.on("data", (c) => { chunks.push(c as Buffer); wake?.(); });
  return {
    raw: (b) => { w.write(b); },
    send: async (b) => { await new Promise<void>((ok, fail) => w.write(b, (e) => (e ? fail(e) : ok()))); },
    recv: async () => {
      while (!chunks.length) await new Promise<void>((ok) => { wake = ok; });
      wake = null;
      return new Uint8Array(chunks.shift()!);
    },
    close: async () => { w.end(); rd.destroy(); },
  };
}

async function connect(r: Root, n: 0 | 1 = 1): Promise<ControlLink & { fifo: ReturnType<typeof fifoPipe> }> {
  const pipe = fifoPipe(r, n);
  const link = new ControlLink(pipe) as ControlLink & { fifo: ReturnType<typeof fifoPipe> };
  link.fifo = pipe;
  return link;
}

// a timeout for the suite (~10 s): a read on a fifo waits for ever, so a broken link would hang the run
describe("core.link", { skip: !linux && "needs Linux (fifos, /proc)", timeout: 60_000 }, () => {
  test("hello on either interface: the same server, the interface's number, its capabilities", async () => {
    const r = makeRoot();
    startLink(r);
    for (const n of [0, 1] as const) {
      const l = await connect(r, n);
      const w = await l.hello(ROLE.PC_APP, "test 1.0", 4000);
      assert.deepEqual(w, { protocol: 1, version: "test", interface: n, capabilities: [1, 2] });
      await l.close();
    }
    assert.match(readFileSync(join(r.dir, "data/vendor/tinkerglass/log/tinkerglass.log"), "utf8"), /control 1: hello from "test 1.0" \(role 2, protocol 1\)/);
  });

  test("status: version, session, the installed apps and which of them run", async () => {
    const r = makeRoot();
    startLink(r);
    const l = await connect(r);
    await l.hello(ROLE.CLI, "test", 4000);
    const app = spawn(join(r.version, "mods/demo/bin/app"), ["30"], { stdio: "ignore" });
    procs.push(app);
    writeFileSync(join(r.run, "demo/ready"), `${app.pid}\n`);
    await sleep(100);
    const s = await l.status();
    assert.equal(s.version, "test");
    assert.equal(s.session, "boot");
    assert.equal(s.healthy, true);
    assert.deepEqual(s.apps.map((a) => a.entry), ["demo.app", "quick.app", "core.settings.app"]);
    assert.deepEqual(s.apps[0], { entry: "demo.app", label: "Demo", pid: app.pid, ready: true });
    assert.equal(s.apps[1].pid, 0);
    app.kill("SIGKILL");
    await l.close();
  });

  test("launch: through the menu's request, waits for ready, answers with the pid", async () => {
    const r = makeRoot();
    startLink(r);
    const lines = playMenu(r, { readyMs: 300 });
    try {
      const l = await connect(r);
      await l.hello(ROLE.PC_APP, "test", 4000);
      const t0 = performance.now();            // monotonic: the wall clock may be adjusted meanwhile
      const res = await l.launch({ entry: "demo", args: ["-1", "-x"], replace: true, readyTimeoutMs: 5000 });
      assert.equal(res.code, CODE.OK);
      assert.equal(res.ready, true);
      assert.ok(performance.now() - t0 >= 250, "answered after ready, not at the start");
      assert.deepEqual(lines, ["demo.app -1 -x"], "the mod id resolves to its entry; args after it");
      assert.equal(readFileSync(join(r.run, "demo/ready"), "utf8").trim(), String(res.pid));

      // running: without replace the answer says so; with replace it starts again (the app takes over)
      const again = await l.launch({ entry: "demo.app", readyTimeoutMs: 1000 });
      assert.equal(again.code, CODE.ALREADY_RUNNING);
      assert.equal(again.pid, res.pid);
      assert.equal(again.ready, true);
      const replaced = await l.launch({ entry: "demo.app", replace: true, readyTimeoutMs: 5000 });
      assert.equal(replaced.code, CODE.OK);
      assert.notEqual(replaced.pid, res.pid, "a new process, not the old one's ready marker");
      await l.close();
    } finally { cleanup(r); }
  });

  test("launch errors: unknown entry, bad argument, no menu, exits at start, never ready", async () => {
    const r = makeRoot();
    startLink(r);
    const l = await connect(r);
    await l.hello(ROLE.PC_APP, "test", 4000);
    const code = async (p: Promise<unknown>) => { try { await p; return -1; } catch (e) { return (e as LinkError).code; } };
    assert.equal(await code(l.launch({ entry: "nope" })), CODE.NOT_INSTALLED);
    assert.equal(await code(l.launch({ entry: "demo", args: ["a b"] })), CODE.INVALID);
    assert.equal(await code(l.launch({ entry: "" })), CODE.INVALID);
    assert.equal(await code(l.launch({ entry: "demo", readyTimeoutMs: 1000 })), CODE.NO_UI, "nobody takes the request");
    assert.ok(!existsSync(join(r.run, "menu/launch.req")), "an untaken request is removed");
    playMenu(r);                                   // demo never writes ready
    try {
      assert.equal(await code(l.launch({ entry: "quick", readyTimeoutMs: 2000 })), CODE.FAILED);
      assert.equal(await code(l.launch({ entry: "demo", replace: true, readyTimeoutMs: 400 })), CODE.TIMEOUT);
      const started = await l.launch({ entry: "quick" });   // no wait: answered once it started
      assert.equal(started.code, CODE.OK);
    } catch (e) {
      // `true` may be gone before the link sees it: then it is FAILED, which is right too
      assert.equal((e as LinkError).code, CODE.FAILED);
    } finally { cleanup(r); }
    await l.close();
  });

  test("unknown requests, broken frames and a client that went away", async () => {
    const r = makeRoot();
    startLink(r);
    const l = await connect(r);
    l.fifo.raw(Uint8Array.from([0x58, 1, 0, 0, 0, 0, 0, 0]));         // not 'T'
    await sleep(100);
    l.fifo.raw(frame(Uint8Array.from([0x12, 0x04, 0x08, 0x07, 0x22, 0x00])));   // Request{id 7, field 4: unknown}
    // the unknown request is answered; read it raw
    const got = await l.fifo.recv();
    assert.equal(got[0], 0x54);
    const body = got.subarray(FRAME_HEADER);
    assert.deepEqual([...body.subarray(0, 2)], [0x12, body.length - 2], "a Response");
    assert.ok(Buffer.from(body).includes(Buffer.from([0x08, 0x07, 0x10, 0x01])), "id 7, CODE_UNKNOWN_REQUEST");
    await l.close();
    // the next client gets a fresh start
    await sleep(700);
    const l2 = await connect(r);
    assert.equal((await l2.hello(ROLE.WEB_APP, "again", 4000)).interface, 1);
    await l2.close();
  });

  test("SIGTERM stops it while it waits in its endpoints", async () => {
    const r = makeRoot();
    const p = startLink(r);
    const log = join(r.dir, "data/vendor/tinkerglass/log/tinkerglass.log");
    await until(() => existsSync(log) && readFileSync(log, "utf8").includes("started"), 3000, "start");
    await sleep(200);
    const t0 = Date.now();
    p.kill("SIGTERM");
    await new Promise((ok) => p.on("exit", ok));
    assert.ok(Date.now() - t0 < 2500, "bounded");
    assert.equal(p.exitCode, 0);
  });

  test("one link at a time", async () => {
    const r = makeRoot();
    startLink(r);
    await sleep(200);
    const p2 = startLink(r);
    await new Promise((ok) => p2.on("exit", ok));
    assert.equal(p2.exitCode, 1);
  });
});
