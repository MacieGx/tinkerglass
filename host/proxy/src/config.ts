import { readFileSync } from "node:fs";
import { homedir } from "node:os";
import { isAbsolute, join } from "node:path";
import { prerelease, valid } from "semver";
import { device } from "../../core/src/contract.ts";
import { githubModSource } from "../../core/src/mod/source.ts";
import { canonicalIp } from "./rate-limit.ts";

export interface Yank { source: string; tag: string; modId: string; sha256: string; reason?: string; }
export interface ProxyConfig {
  yanked: Yank[];
  refreshSeconds: number;
  maxArchiveBytes: number;
  adminPublicKey?: string;
  requestsPerMinute: number;
  trustedProxies: string[];
}

const object = (value: unknown): value is Record<string, unknown> =>
  !!value && typeof value === "object" && !Array.isArray(value);

function noUnknown(value: Record<string, unknown>, keys: string[], where: string) {
  for (const key of Object.keys(value)) if (!keys.includes(key)) throw new Error(`unknown ${where} key ${key}`);
}

export function defaultDir(env: Record<string, string | undefined>): string {
  const xdg = env.XDG_CACHE_HOME;
  const base = xdg && isAbsolute(xdg) ? xdg : join(env.HOME || homedir(), ".cache");
  return join(base, "tinkerglass", "mods");
}

export function readConfigFile(file: string): unknown {
  let text: string;
  try { text = readFileSync(file, "utf8"); } catch { throw new Error(`cannot read proxy config ${file}`); }
  try { return JSON.parse(text); } catch { throw new Error(`proxy config ${file} is not valid JSON`); }
}

export function parseConfig(value: unknown, env: Record<string, string | undefined> = {}): ProxyConfig {
  if (value === undefined) value = {};
  if (!object(value)) throw new Error("proxy config must be a JSON object");
  noUnknown(value, ["yanked", "refreshSeconds", "maxArchiveBytes", "adminPublicKey", "requestsPerMinute", "trustedProxies"], "config");
  if (env.TG_PROXY_UPLOAD_TOKEN !== undefined)
    throw new Error("TG_PROXY_UPLOAD_TOKEN is no longer supported; configure TG_PROXY_ADMIN_PUBLIC_KEY");
  const yanked: Yank[] = [];
  if (value.yanked !== undefined) {
    if (!Array.isArray(value.yanked)) throw new Error("config yanked must be an array");
    for (const entry of value.yanked) {
      if (!object(entry)) throw new Error("yanked entries must be objects");
      noUnknown(entry, ["source", "tag", "modId", "sha256", "reason"], "yanked");
      if (typeof entry.source !== "string") throw new Error("yanked entry needs a source");
      if (typeof entry.tag !== "string" || entry.tag.length > 64 || !/^v?\d/.test(entry.tag) ||
          !valid(entry.tag.replace(/^v/, "")) || prerelease(entry.tag.replace(/^v/, "")) ||
          typeof entry.modId !== "string" || !/^[a-z][a-z0-9_]{1,31}$/.test(entry.modId) ||
          typeof entry.sha256 !== "string" || !/^[0-9a-f]{64}$/.test(entry.sha256))
        throw new Error("yanked entries require a stable tag, modId and sha256; migrate old repository/tag yanks");
      if (entry.reason !== undefined && typeof entry.reason !== "string") throw new Error("yanked reason must be a string");
      yanked.push({
        source: githubModSource(entry.source).url,
        tag: entry.tag, modId: entry.modId, sha256: entry.sha256,
        ...(entry.reason !== undefined ? { reason: entry.reason || "yanked" } : {}),
      });
    }
  }
  const refreshSeconds = value.refreshSeconds ?? 3600;
  if (typeof refreshSeconds !== "number" || !Number.isSafeInteger(refreshSeconds) || refreshSeconds < 0 || refreshSeconds > 2147483)
    throw new Error("config refreshSeconds must be an integer from 0 to 2147483");
  const maxArchiveBytes = value.maxArchiveBytes ?? device.limits.ram_bytes;
  if (typeof maxArchiveBytes !== "number" || !Number.isSafeInteger(maxArchiveBytes) || maxArchiveBytes <= 0 ||
      maxArchiveBytes > device.limits.ram_bytes)
    throw new Error(`config maxArchiveBytes must be 1..${device.limits.ram_bytes}`);
  const adminPublicKey = value.adminPublicKey !== undefined ? value.adminPublicKey : env.TG_PROXY_ADMIN_PUBLIC_KEY;
  if (adminPublicKey !== undefined && (typeof adminPublicKey !== "string" || !adminPublicKey.trim()))
    throw new Error("config adminPublicKey must be a nonempty Ed25519 public key PEM");
  const requestsPerMinute = value.requestsPerMinute === undefined ? 5 : value.requestsPerMinute;
  if (typeof requestsPerMinute !== "number" || !Number.isSafeInteger(requestsPerMinute) || requestsPerMinute < 1)
    throw new Error("config requestsPerMinute must be a positive integer");
  const proxies = value.trustedProxies === undefined ? [] : value.trustedProxies;
  if (!Array.isArray(proxies)) throw new Error("config trustedProxies must be an array of IP addresses");
  const trustedProxies = proxies.map((address: unknown) => {
    const ip = typeof address === "string" ? canonicalIp(address) : undefined;
    if (!ip) throw new Error("config trustedProxies must contain only IP addresses");
    return ip;
  });
  return {
    yanked, refreshSeconds, maxArchiveBytes, requestsPerMinute, trustedProxies,
    ...(adminPublicKey !== undefined ? { adminPublicKey } : {}),
  };
}
