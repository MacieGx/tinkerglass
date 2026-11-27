// tg — tinkerglass dev CLI. Every command supports --json; exit code 0 = success.
// Commands live in build.ts (build; it also regenerates generated code, gen.ts), commands.ts (device), web.ts (web).
import { build } from "./build.ts";
import "./commands.ts";
import { generateProto } from "./genproto.ts";
import { commands, register, ROOT, type Args, type Out } from "./registry.ts";
import "./web.ts";

export function parseArgs(argv: string[]): Args {
  const flags = new Map<string, string | true>();
  const pos: string[] = [];
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--") { pos.push(...argv.slice(i + 1)); break; }
    if (a.startsWith("--")) {
      const eq = a.indexOf("=");
      if (eq > 0) flags.set(a.slice(2, eq), a.slice(eq + 1));
      else flags.set(a.slice(2), true);
    } else if (a === "-f") flags.set("follow", true);
    else pos.push(a);
  }
  const cmd = pos.shift() ?? "help";
  return { cmd, pos, flags, json: flags.has("json") };
}

register("build", {
  summary: "regenerate generated code, compile runtime, core and mods with the NDK; write out/tinkerglass-<version>.zip",
  usage: "tg build [--only=<id,...>] [--experimental]",
  run: async (a, out) => {
    const only = typeof a.flags.get("only") === "string" ? String(a.flags.get("only")).split(",") : undefined;
    const r = await build(ROOT, { only, experimental: a.flags.has("experimental"), log: a.json ? undefined : (s) => out(s) });
    for (const w of r.warnings) out(`warning: ${w}`);
    out(`${r.zip}: ${r.mods.length} module(s), ${r.files.length} files, ${(r.bytes / 1024).toFixed(0)} KB code`, { ok: true, ...r });
    return 0;
  },
});

register("proto", {
  summary: "regenerate the PC Display bridge's protobuf code (nanopb); --from=<eyepiece-pc checkout> takes that repository's schema first",
  usage: "tg proto [--from=dir]",
  run: async (a, out) => {
    const from = a.flags.get("from");
    if (from === true) { out("--from needs a directory: --from=../eyepiece-pc", { ok: false }); return 2; }
    const changed = generateProto(ROOT, from);
    out(changed.length ? changed.map((c) => `updated ${c}`).join("\n") : "up to date", { ok: true, changed });
    return 0;
  },
});

function help(out: Out) {
  const lines = [
    "tg — tinkerglass dev CLI (Node >= 24). Add --json to any command for machine output.",
    "Device commands use the system adb; --serial=S picks a device.",
    "",
  ];
  for (const c of Object.values(commands)) lines.push(`  ${c.usage.padEnd(52)} ${c.summary}`);
  out(lines.join("\n"), { ok: true, commands: Object.fromEntries(Object.entries(commands).map(([n, c]) => [n, c.usage])) });
}

export async function main(argv: string[]): Promise<number> {
  const a = parseArgs(argv);
  const out: Out = (human, data) => {
    if (a.json) process.stdout.write(JSON.stringify(data ?? { ok: true, message: human }) + "\n");
    else if (human) process.stdout.write(human + "\n");
  };
  if (a.cmd === "help" || a.flags.has("help")) { help(out); return 0; }
  const c = commands[a.cmd];
  if (!c) {
    out(`unknown command: ${a.cmd} (see ./tg help)`, { ok: false, error: `unknown command ${a.cmd}` });
    return 2;
  }
  try {
    return await c.run(a, out);
  } catch (e) {
    const msg = e instanceof Error ? e.message : String(e);
    out(`error: ${msg}`, { ok: false, error: msg });
    return 1;
  }
}

main(process.argv.slice(2)).then((code) => process.exit(code));
