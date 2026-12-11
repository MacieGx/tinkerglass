// core.display's double-tap filter (doubletap.h): the GOT patch of libapp_util's two Real View
// toggles, on stand-in libraries built for this machine, and which taps pass.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { rmSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { tmpDir } from "../../../../host/leftovers.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = tmpDir("doubletap-");
const BIN = join(TMP, "doubletap");
const CFLAGS = ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11"];
before(() => {
  // bind-now + RELRO, as on the goggles: the patched slots sit in a read-only GOT
  for (const lib of ["libapp_util.so", "xlibapp_util.so"])
    execFileSync("cc", [...CFLAGS, "-shared", "-fPIC", "-Wl,-z,now,-z,relro", "-o", join(TMP, lib), resolve(HERE, "doubletap_lib.c")]);
  execFileSync("cc", [...CFLAGS, "-rdynamic", "-o", BIN, resolve(HERE, "doubletap_driver.c"), "-ldl"]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

const run = (lines: string[]) =>
  execFileSync(BIN, [TMP], { input: lines.join("\n") + "\n" }).toString().trim().split("\n");

test("both toggles of libapp_util.so are patched, a library that only ends in the name is not", () => {
  assert.deepEqual(run(["patch", "allow 0", "tap vst", "tap vlv"]), [
    "patched 2",
    "libapp_util.so dropped",
    "xlibapp_util.so vst",
    "libapp_util.so dropped",
    "xlibapp_util.so vlv",
  ]);
});

test("setting on: every tap reaches DJI's toggle with its object", () => {
  assert.deepEqual(run(["patch", "allow 1", "tap vst", "open 1", "tap vlv"]).filter((l) => l.startsWith("libapp")), [
    "libapp_util.so vst",
    "libapp_util.so vlv",
  ]);
});

test("setting off: a tap is dropped while Real View is closed, one that closes it passes", () => {
  assert.deepEqual(run(["patch", "allow 0", "tap vst", "open 1", "tap vst", "tap vlv", "open 0", "tap vlv"]).filter((l) => l.startsWith("libapp")), [
    "libapp_util.so dropped",
    "libapp_util.so vst",
    "libapp_util.so vlv",
    "libapp_util.so dropped",
  ]);
});

test("the setting is read at each tap (live)", () => {
  assert.deepEqual(run(["patch", "allow 0", "tap vst", "allow 1", "tap vst"]).filter((l) => l.startsWith("libapp")), [
    "libapp_util.so dropped",
    "libapp_util.so vst",
  ]);
});
