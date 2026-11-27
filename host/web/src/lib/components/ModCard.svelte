<script lang="ts">
  import type { Component } from "svelte";
  import { app } from "#web/app.svelte.ts";
  import { needsReload, parseConfig, type Manifest } from "#core/manifest.ts";

  let { id, version, manifest }: { id: string; version: string; manifest?: Manifest } = $props();

  // first-party panels: mods/<id>/web/Panel.svelte, compiled into the site; a panel's
  // `handles` lists the settings it shows itself, which the form below leaves out
  type PanelModule = { default: Component<{ manifest: Manifest }>; handles?: string[] };
  const panels = import.meta.glob("../../../../../mods/*/web/Panel.svelte") as Record<string, () => Promise<PanelModule>>;
  const panelKey = $derived(Object.keys(panels).find((k) => k.includes(`/mods/${id}/web/`)));
  let panel = $state<PanelModule | null>(null);
  $effect(() => {
    const key = panelKey;
    panel = null;
    if (key) panels[key]().then((m) => { if (panelKey === key) panel = m; });
  });
  // with a panel, its settings show once it has loaded (no flash of a field it replaces)
  const fields = $derived(
    !manifest?.config || (panelKey && !panel) ? [] : Object.entries(manifest.config).filter(([k]) => !panel?.handles?.includes(k)),
  );

  type Value = boolean | string | number;
  let values = $state<Record<string, Value>>({});
  let changed = $state<string[]>([]);   // keys edited since the last load or save
  const dirty = $derived(changed.length > 0);
  const reload = $derived(!!manifest && needsReload(manifest, changed));
  // as the goggles store them (they check each value against the installed schema)
  const stored = (v: Value) => (typeof v === "boolean" ? (v ? "1" : "0") : String(v));
  const only = (keys: string[]) => Object.fromEntries(keys.map((k) => [k, stored(values[k])]));
  // a live setting (the mod picks it up by itself) is saved at once, on its own; the others wait
  // for Save. Each save sends only its keys: the goggles merge them with the rest.
  const edit = (key: string, v: Value, commit = true) => {
    values[key] = v;
    if (manifest?.config?.[key]?.live) {
      if (!commit) return;
      changed = changed.filter((k) => k !== key);
      void app.setConfig(id, only([key]));
    } else if (!changed.includes(key)) changed = [...changed, key];
  };
  const save = () => { const keys = changed; changed = []; void app.setConfig(id, only(keys)); };

  // read again when the settings changed anywhere (an event over the link) or after a refresh
  $effect(() => {
    const g = app.g;
    void app.configTick;
    void app.status;
    if (!manifest?.config || !g) return;
    g.getConfig(id).then((c) => {
      const fresh = parseConfig(manifest!, Object.entries(c).map(([k, v]) => `${k}=${v}`).join("\n"));
      for (const k of changed) fresh[k] = values[k];       // keep what is being edited
      values = fresh;
    }, () => {});
  });

  async function upload(slot: { file: string; max_kb: number }, input: HTMLInputElement) {
    const f = input.files?.[0];
    if (!f) return;
    if (f.size > slot.max_kb * 1024) { app.error = `${f.name} is larger than ${slot.max_kb} KB`; return; }
    await app.setData(id, slot.file, new Uint8Array(await f.arrayBuffer()));
    input.value = "";
  }
</script>

<article class="card mod">
  <div class="stack tight">
    <h3>{manifest?.name ?? id} <span class="muted small">{version}</span></h3>
    {#if manifest}<p>{manifest.summary}</p>{/if}
    {#if manifest?.links?.companions?.length}
      <p class="small">Works with: {#each manifest.links.companions as c, i (c.url)}{i ? ", " : ""}<a href={c.url}>{c.label}</a>{/each}</p>
    {/if}
  </div>

  {#if panel && manifest}
    <panel.default {manifest} />
  {/if}

  {#if manifest && fields.length}
    <form class="stack tight" onsubmit={(e) => { e.preventDefault(); save(); }}>
      {#each fields as [key, f] (key)}
        {#if f.type === "bool"}
          <label class="check"><input type="checkbox" id="{id}-{key}" checked={!!values[key]} onchange={(e) => edit(key, e.currentTarget.checked)} /> {f.label}</label>
        {:else if f.type === "enum"}
          <label class="small">{f.label}
            <select id="{id}-{key}" value={String(values[key] ?? f.default)} onchange={(e) => edit(key, e.currentTarget.value)}>
              {#each f.options ?? [] as o (o)}<option>{o}</option>{/each}
            </select></label>
        {:else if f.type === "int"}
          <label class="small">{f.label} <span class="muted">{values[key] ?? f.default}{f.unit ?? ""}</span>
            <input id="{id}-{key}" type="range" min={f.min ?? 0} max={f.max ?? 100} step={f.step ?? 1}
              value={Number(values[key] ?? f.default)} oninput={(e) => edit(key, Number(e.currentTarget.value), false)}
              onchange={(e) => edit(key, Number(e.currentTarget.value))} /></label>
        {:else}
          <label class="small">{f.label}
            <input id="{id}-{key}" type="text" value={String(values[key] ?? f.default)} oninput={(e) => edit(key, e.currentTarget.value, false)}
              onchange={(e) => edit(key, e.currentTarget.value)} /></label>
        {/if}
        {#if f.help}<span class="small muted">{f.help}</span>{/if}
      {/each}
      {#if dirty}<div><button class="primary" disabled={!!app.busy}>{reload ? "Save and restart mods" : "Save"}</button></div>{/if}
    </form>
  {/if}

  {#if manifest?.data && !panelKey}
    {#each Object.entries(manifest.data) as [key, slot] (key)}
      <label class="small">{slot.label}
        <input id="{id}-data-{key}" type="file" accept={slot.accept} onchange={(e) => upload(slot, e.currentTarget)} /></label>
    {/each}
  {/if}

  {#if manifest}
    <details class="small">
      <summary>Details</summary>
      {#if manifest.description}<p>{manifest.description}</p>{/if}
      {#if manifest.capabilities?.length}<p>Does: {manifest.capabilities.join(" · ")}</p>{/if}
      {#if manifest.firmware}<p>Tested on firmware {manifest.firmware.join(", ")}</p>{/if}
      {#if manifest.links?.source}<p><a href={manifest.links.source}>Source code</a></p>{/if}
    </details>
  {/if}
</article>

<style>
  /* a mod's card wears the accent gradient along its top edge */
  .mod { position: relative; overflow: hidden; transition: box-shadow 0.2s, border-color 0.2s; }
  .mod::before { content: ""; position: absolute; inset: 0 0 auto; height: 3px; background: var(--grad); }
  .mod:hover, .mod:focus-within { box-shadow: var(--shadow-lg); border-color: color-mix(in srgb, var(--accent) 30%, var(--line)); }
  h3 .muted { font-weight: 500; }
  .tight { gap: 6px; }
  label.small { display: grid; gap: 4px; }
</style>
