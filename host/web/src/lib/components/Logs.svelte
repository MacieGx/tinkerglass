<script lang="ts">
  import { app } from "#web/app.svelte.ts";
  import { devPath } from "#core/contract.ts";
  import { collectReport } from "#core/report.ts";

  let source = $state<"tinkerglass" | "bridge">("tinkerglass");
  let comp = $state("all");
  let level = $state<"all" | "warn">("all");
  let follow = $state(false);
  let text = $state("");
  let copied = $state(false);

  async function load() {
    const g = app.g;
    if (!g) return;
    text = source === "bridge" ? await g.tail(devPath("run", "pcdisplay/bridge.log"), 400) : await app.deviceLog(600);
  }
  $effect(() => { void source; void app.g; load(); });
  $effect(() => {
    if (!follow) return;
    const t = setInterval(load, 3000);
    return () => clearInterval(t);
  });

  const lines = $derived(text.split("\n").filter(Boolean));
  const comps = $derived([...new Set(lines.map((l) => l.match(/^\S+ [DIWE] ([^[\s]+)\[/)?.[1]).filter(Boolean))] as string[]);
  const shown = $derived(lines.filter((l) =>
    (comp === "all" || l.includes(` ${comp}[`)) && (level === "all" || / [WE] /.test(l.slice(24, 28)))));

  /** Every log, whole and unfiltered (not just what this page shows), as JSON. It includes the
   *  kernel's SELinux denials, which only a root shell reads: ADB for this one step. */
  async function report(): Promise<string> {
    const r = await app.adb((dev) => collectReport(dev, {
      client: `web ${app.bundle?.meta.version ?? "?"} (${app.bundle?.meta.git ?? "?"})`,
      firmware: app.fw?.version ?? null, status: app.status,
    }));
    return JSON.stringify(r, null, 2);
  }
  async function copy() {
    try { await navigator.clipboard.writeText(await report()); copied = true; setTimeout(() => (copied = false), 2000); }
    catch { app.error = "copy failed; use Download instead"; }
  }
  async function download() {
    try {
      const a = document.createElement("a");
      a.href = URL.createObjectURL(new Blob([await report()], { type: "application/json" }));
      a.download = `tinkerglass-report-${Date.now()}.json`;
      a.click();
      URL.revokeObjectURL(a.href);
    } catch (e) { app.error = `report: ${e instanceof Error ? e.message : e}`; }
  }
</script>

<div class="card">
  <div class="row">
    <select id="log-source" bind:value={source} aria-label="Log">
      <option value="tinkerglass">tinkerglass log</option>
      <option value="bridge">PC Display bridge</option>
    </select>
    {#if source === "tinkerglass"}
      <select id="log-comp" bind:value={comp} aria-label="Component">
        <option value="all">all components</option>
        {#each comps as c (c)}<option>{c}</option>{/each}
      </select>
      <select id="log-level" bind:value={level} aria-label="Level">
        <option value="all">all levels</option>
        <option value="warn">warnings and errors</option>
      </select>
    {/if}
    <label class="check small"><input type="checkbox" id="log-follow" bind:checked={follow} /> follow</label>
    <button onclick={load}>Reload</button>
  </div>
  <pre class="log">{shown.join("\n") || "(empty)"}</pre>
  <div class="row">
    <button onclick={copy}>{copied ? "Copied" : "Copy report"}</button>
    <button onclick={download}>Download report</button>
    <span class="small muted">The report has the status and every log in full (all components and levels, not just what is shown here); it contains no serial numbers.</span>
  </div>
</div>
