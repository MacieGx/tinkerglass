import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { generateKeyPairSync } from "node:crypto";
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { test } from "node:test";
import proxyContract from "../../../contract/mod-proxy.json" with { type: "json" };
import {
  CACHE_DELETE_SCOPE, YANKS_WRITE_SCOPE, readAdminPublicKey, verifyAdminToken,
} from "../../proxy/src/admin-auth.ts";
import { modProxy } from "../src/proxy-dev.ts";
import { setProxyEnv } from "../src/web.ts";

const cli = fileURLToPath(new URL("../src/main.ts", import.meta.url));

test("tg mod proxy is registered and validates its options", () => {
  const help = spawnSync(process.execPath, [cli, "help"], { encoding: "utf8" });
  assert.equal(help.status, 0, help.stderr);
  assert.match(help.stdout, /tg mod proxy/);
  assert.match(help.stdout, /\$XDG_CACHE_HOME\/tinkerglass\/mods if absolute, otherwise ~\/\.cache\/tinkerglass\/mods/);
  const invalid = spawnSync(process.execPath, [cli, "mod", "proxy", "--unexpected", "--json"], { encoding: "utf8" });
  assert.equal(invalid.status, 1, invalid.stderr);
  assert.match(JSON.parse(invalid.stdout).error, /unknown mod proxy option --unexpected/);
});

test("tg mod proxy token creates a one-hour Ed25519 JWT", () => {
  const dir = mkdtempSync(join(tmpdir(), "tg-proxy-token-"));
  const keys = generateKeyPairSync("ed25519");
  const privateKey = keys.privateKey.export({ type: "pkcs8", format: "pem" }).toString();
  const publicKey = keys.publicKey.export({ type: "spki", format: "pem" }).toString();
  const keyPath = join(dir, "admin-private.pem");
  writeFileSync(keyPath, privateKey, { mode: 0o600 });
  try {
    const result = spawnSync(process.execPath, [cli, "mod", "proxy", "token", `--key=${keyPath}`, "--json"], {
      encoding: "utf8",
    });
    assert.equal(result.status, 0, result.stderr);
    const response = JSON.parse(result.stdout) as { token: string; expiresIn: number; scope: string };
    assert.equal(response.expiresIn, 3600);
    assert.equal(response.scope, "attestations:write");
    const publicKeyObject = readAdminPublicKey(publicKey);
    assert.ok(verifyAdminToken(response.token, publicKeyObject));

    const deleteOnly = spawnSync(process.execPath, [
      cli, "mod", "proxy", "token", `--key=${keyPath}`, `--scope=${CACHE_DELETE_SCOPE}`, "--json",
    ], { encoding: "utf8" });
    assert.equal(deleteOnly.status, 0, deleteOnly.stderr);
    const deleteResponse = JSON.parse(deleteOnly.stdout) as { token: string; scope: string };
    assert.equal(deleteResponse.scope, CACHE_DELETE_SCOPE);
    assert.ok(verifyAdminToken(deleteResponse.token, publicKeyObject, Date.now(), CACHE_DELETE_SCOPE));
    assert.ok(!verifyAdminToken(deleteResponse.token, publicKeyObject));

    const yankOnly = spawnSync(process.execPath, [
      cli, "mod", "proxy", "token", `--key=${keyPath}`, `--scope=${YANKS_WRITE_SCOPE}`, "--json",
    ], { encoding: "utf8" });
    assert.equal(yankOnly.status, 0, yankOnly.stderr);
    const yankResponse = JSON.parse(yankOnly.stdout) as { token: string; scope: string };
    assert.equal(yankResponse.scope, YANKS_WRITE_SCOPE);
    assert.ok(verifyAdminToken(yankResponse.token, publicKeyObject, Date.now(), YANKS_WRITE_SCOPE));
    assert.ok(!verifyAdminToken(yankResponse.token, publicKeyObject));
  } finally { rmSync(dir, { recursive: true, force: true }); }
});

test("tg web uses the public proxy unless --local-proxy asks for one", () => {
  const flags = (...f: [string, string | true][]) => ({ cmd: "web", pos: [], flags: new Map(f), json: false });
  const env: NodeJS.ProcessEnv = { TG_MOD_PROXY_LOCAL: "1" };
  setProxyEnv(flags(), env);
  assert.deepEqual(env, { VITE_TG_MOD_PROXY: proxyContract.public_url });
  const own: NodeJS.ProcessEnv = { VITE_TG_MOD_PROXY: "http://127.0.0.1:9000" };
  setProxyEnv(flags(), own);
  assert.equal(own.VITE_TG_MOD_PROXY, "http://127.0.0.1:9000");
  const local: NodeJS.ProcessEnv = {};
  setProxyEnv(flags(["local-proxy", true], ["proxy-port", "9001"], ["proxy-dir", "/x/mods"]), local);
  assert.deepEqual(local, { TG_MOD_PROXY_LOCAL: "1", TG_MOD_PROXY_PORT: "9001", TG_MOD_PROXY_DIR: resolve("/x/mods") });
  for (const [args, error] of [
    [["--proxy-port=9001"], /--proxy-port needs --local-proxy/],
    [["--proxy-config=p.json"], /--proxy-config needs --local-proxy/],
    [["--local-proxy", "--build"], /not with --build or --pr/],
    [["--local-proxy", "--pr=1"], /not with --build or --pr/],
  ] as const) {
    const r = spawnSync(process.execPath, [cli, "web", ...args, "--json"], { encoding: "utf8" });
    assert.equal(r.status, 1, r.stderr);
    assert.match(JSON.parse(r.stdout).error, error);
  }
});

test("the dev server starts a mod proxy only when TG_MOD_PROXY_LOCAL=1", async () => {
  const keys = ["TG_MOD_PROXY_LOCAL", "TG_MOD_PROXY_PORT", "TG_MOD_PROXY_DIR"];
  const saved = keys.map((k) => process.env[k]);
  const dir = mkdtempSync(join(tmpdir(), "tg-proxy-dev-"));
  const server = () => {
    const s = { listen: async () => s, config: { env: {} as Record<string, string> } };
    return s;
  };
  try {
    delete process.env.TG_MOD_PROXY_LOCAL;
    const plain = server();
    const listen = plain.listen;
    (modProxy().configureServer as unknown as (s: unknown) => void)(plain);
    assert.equal(plain.listen, listen);
    Object.assign(process.env, { TG_MOD_PROXY_LOCAL: "1", TG_MOD_PROXY_PORT: "0", TG_MOD_PROXY_DIR: dir });
    const plugin = modProxy();
    const local = server();
    (plugin.configureServer as unknown as (s: unknown) => void)(local);
    await local.listen();
    assert.match(local.config.env.VITE_TG_MOD_PROXY, /^http:\/\/127\.0\.0\.1:\d+$/);
    await (plugin.closeBundle as unknown as () => Promise<void>)();
  } finally {
    keys.forEach((k, i) => { if (saved[i] === undefined) delete process.env[k]; else process.env[k] = saved[i]; });
    rmSync(dir, { recursive: true, force: true });
  }
});
