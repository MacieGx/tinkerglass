// protobuf schemas (the PC Display bridge, the control link): the committed nanopb code belongs to the committed schema.
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { cpSync, mkdirSync, mkdtempSync, readFileSync, rmSync, symlinkSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { after, test } from "node:test";
import { fileURLToPath } from "node:url";
<<<<<<< HEAD
import { checkModProtos, CONTROL, SCHEMAS, generatedFiles, generateProtoTs, protoHash, protoStatus } from "../src/genproto.ts";
import { tmpDir } from "../../leftovers.ts";
import { validateManifest } from "../../core/src/manifest.ts";

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const TMP = tmpDir("proto-");
after(() => rmSync(TMP, { recursive: true, force: true }));

/** A copy of just the files protoStatus looks at. */
function copy(): string {
  const root = mkdtempSync(join(TMP, "r-"));
  for (const f of SCHEMAS.flatMap((s) => [s.proto, s.options, ...generatedFiles(s)])) {
    mkdirSync(dirname(join(root, f)), { recursive: true });
    cpSync(join(REPO, f), join(root, f));
  }
  return root;
}

test("the generated protobuf code belongs to the schema (run ./tg dev proto if not)", () => {
  const s = protoStatus(REPO);
  assert.ok(s.current, `${s.problem}: run ./tg dev proto`);
});

test("a changed schema or options file makes the generated code stale", () => {
  const a = copy();
  assert.ok(protoStatus(a).current);
  writeFileSync(join(a, CONTROL.proto), readFileSync(join(a, CONTROL.proto), "utf8") + "\n// changed\n");
  assert.equal(protoStatus(a).current, false);
  const b = copy();
  writeFileSync(join(b, CONTROL.options), readFileSync(join(b, CONTROL.options), "utf8") + "# changed\n");
  assert.equal(protoStatus(b).current, false);
});

test("line endings don't matter (Windows checkouts)", () => {
  const a = copy();
  const p = join(a, CONTROL.proto);
  writeFileSync(p, readFileSync(p, "utf8").replace(/\r\n/g, "\n").replace(/\n/g, "\r\n"));
  assert.equal(protoHash(a), protoHash(REPO));
  assert.ok(protoStatus(a).current);
});

test("a missing generated file is reported", () => {
  const a = copy();
  rmSync(join(a, CONTROL.out, CONTROL.generated[1]));
  const s = protoStatus(a);
  assert.equal(s.current, false);
  assert.match(s.problem ?? "", /missing/);
});

test("a TypeScript file that does not belong to the schema is reported", () => {
  const a = copy();
  const p = join(a, CONTROL.ts!.out, CONTROL.ts!.file);
  writeFileSync(p, readFileSync(p, "utf8").replace(/sha256 [0-9a-f]+/, `sha256 ${"0".repeat(64)}`));
  const s = protoStatus(a);
  assert.equal(s.current, false);
  assert.match(s.problem ?? "", /tinkerglass-control\.ts does not belong/);
});

test("TypeScript-only generation restores an edited body without changing nanopb files", () => {
  const a = copy();
  symlinkSync(join(REPO, "node_modules"), join(a, "node_modules"), "junction");
  const ts = `${CONTROL.ts!.out}/${CONTROL.ts!.file}`;
  const p = join(a, ts);
  const original = readFileSync(p, "utf8");
  const c = join(a, CONTROL.out, CONTROL.generated[0]);
  const nanopb = readFileSync(c, "utf8");
  writeFileSync(p, original + "\n// edited\n");
  assert.ok(protoStatus(a).current, "the header alone cannot detect an edited body");
  assert.deepEqual(generateProtoTs(a), [ts]);
  assert.equal(readFileSync(p, "utf8"), original);
  assert.equal(readFileSync(c, "utf8"), nanopb);
});

test("the control schema is checked too", () => {
  const a = copy();
  writeFileSync(join(a, CONTROL.proto), readFileSync(join(a, CONTROL.proto), "utf8") + "\n// changed\n");
  const s = protoStatus(a);
  assert.equal(s.current, false);
  assert.match(s.problem ?? "", /tinkerglass-control/);
});

test("standalone mods check their own declared protobuf schema", () => {
  const root = copy();
  const declared = [{ proto: CONTROL.proto, options: CONTROL.options, out: CONTROL.out, generated: CONTROL.generated }];
  assert.doesNotThrow(() => checkModProtos(root, declared));
  writeFileSync(join(root, CONTROL.proto), readFileSync(join(root, CONTROL.proto), "utf8") + "\n// changed\n");
  assert.throws(() => checkModProtos(root, declared), /does not belong.*proto-mod/);
});

test("proto rejects the removed bridge schema option", () => {
  const cli = join(REPO, "host/cli/src/main.ts");
  const result = spawnSync(process.execPath, [cli, "dev", "proto", "--from=../eyepiece-pc", "--json"], { encoding: "utf8" });
  assert.equal(result.status, 1, result.stderr);
  assert.match(JSON.parse(result.stdout).error, /unknown proto option --from/);
});

test("standalone mod protobuf paths cannot escape the checkout", () => {
  const manifest = {
    schema: 3, id: "alpha", name: "Alpha", version: "1.0.0", summary: "test", tinkerglass: "^0.1.0",
    platforms: { zv902: "1.0.1600" },
    build: { preload: { src: ["main.c"] }, protos: [{
      proto: "schema.proto", options: "gen/schema.options", out: "gen", generated: ["schema.pb.c", "schema.pb.h"],
    }] },
  };
  assert.doesNotThrow(() => validateManifest(manifest));
  const withTs = { ...manifest, build: { ...manifest.build, protos: [{ ...manifest.build.protos[0], ts: { out: "../escape", file: "x" } }] } };
  assert.deepEqual(validateManifest(withTs).build?.protos?.[0], manifest.build.protos[0], "unknown fields such as ts are dropped");
  for (const patch of [
    { proto: "../schema.proto" }, { options: "/tmp/options" }, { out: "gen/.." },
    { generated: ["../schema.pb.c"] }, { generated: ["schema.pb.c", "schema.pb.c"] },
    { generated: ["schema.pb.c", "other.pb.h"] }, { options: "gen/schema.pb.c" },
  ]) {
    const invalid = { ...manifest, build: { ...manifest.build, protos: [{ ...manifest.build.protos[0], ...patch }] } };
    assert.throws(() => validateManifest(invalid), /build.protos/);
  }
});
