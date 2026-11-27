<script lang="ts">
  // Background panel: the preset backgrounds as thumbnails (the chosen one marked; a click
  // chooses it, shown at once), and your own picture: pick it, preview it at 1920×1080, upload
  // it as "My picture" (converted to JPEG in the browser) and choose it as the background.
  // DJI's picture is chosen on the goggles, or in the settings form below.
  import { app } from "#web/app.svelte.ts";
  import { devPath } from "#core/contract.ts";
  import { shq } from "#core/device.ts";
  import { configText, parseConfig, type Manifest } from "#core/manifest.ts";
  import { toScreenJpeg } from "./image.ts";

  // the presets' thumbnails (320×180 JPEGs next to this panel), by file name
  const thumbs = import.meta.glob("./thumbs/*.jpg", { eager: true, query: "?url", import: "default" }) as Record<string, string>;
  const thumbOf = (name: string) => thumbs[`./thumbs/${name.toLowerCase()}.jpg`];

  let { manifest }: { manifest: Manifest } = $props();

  let file = $state<File | null>(null);
  let fit = $state<"cover" | "contain">("cover");
  let preview = $state<string | null>(null);
  let chosen = $state<string | null>(null);

  const presets = $derived((manifest.config?.picture.options ?? []).filter((o) => thumbOf(o)));

  // the current choice; read again after every status refresh (the goggles' menu may have changed it)
  $effect(() => {
    void app.status;
    if (!app.dev) return;
    app.dev.sh(`cat ${shq(devPath("config", "background.conf"))} 2>/dev/null`).then((r) => {
      chosen = String(parseConfig(manifest, r.out).picture ?? manifest.config?.picture.default ?? "");
    });
  });

  async function choose(name: string) {
    if (!app.dev || chosen === name) return;
    const conf = (await app.dev.sh(`cat ${shq(devPath("config", "background.conf"))} 2>/dev/null`)).out;
    await app.setConfig("background", configText(manifest, { ...parseConfig(manifest, conf), picture: name }), false);
    if (!app.error) { chosen = name; await app.refresh().catch(() => {}); }
  }

  $effect(() => {
    const f = file;
    if (!f) { preview = null; return; }
    let url: string | null = null;
    toScreenJpeg(f, fit, 0.6).then((jpg) => { url = URL.createObjectURL(new Blob([jpg], { type: "image/jpeg" })); preview = url; });
    return () => { if (url) URL.revokeObjectURL(url); };
  });

  async function apply() {
    if (!file || !app.dev) return;
    const jpg = await toScreenJpeg(file, fit);
    const conf = (await app.dev.sh(`cat ${shq(devPath("config", "background.conf"))} 2>/dev/null`)).out;
    await app.setConfig("background", configText(manifest, { ...parseConfig(manifest, conf), picture: "My picture" }), false);
    if (app.error) return;
    await app.setData("background", "background_disconnect.jpg", jpg, true);
    file = null;
  }
  async function remove() {
    if (!app.dev) return;
    await app.dev.sh(`rm -f ${shq(devPath("data", "background/background_disconnect.jpg"))}`);
    await app.restart();
  }
</script>

<div class="stack tight">
  <div class="presets" role="radiogroup" aria-label="Background">
    {#each presets as name (name)}
      <button type="button" class="preset" class:on={chosen === name} role="radio" aria-checked={chosen === name}
        onclick={() => choose(name)} disabled={!!app.busy}>
        <img src={thumbOf(name)} alt="" loading="lazy" width="320" height="180" />
        <span class="small">{name}</span>
      </button>
    {/each}
  </div>
  <label class="small">My picture
    <input id="bg-file" type="file" accept="image/*" onchange={(e) => (file = e.currentTarget.files?.[0] ?? null)} /></label>
  {#if preview}
    <img src={preview} alt="Preview at 1920×1080" />
    <div class="row small">
      <label><input type="radio" name="bg-fit" value="cover" bind:group={fit} /> fill</label>
      <label><input type="radio" name="bg-fit" value="contain" bind:group={fit} /> fit</label>
    </div>
    <div><button class="primary" onclick={apply} disabled={!!app.busy}>Use as background</button></div>
  {/if}
  <p class="small muted">The backgrounds are also chosen on the goggles, DJI's own too: More → tinkerglass → Background.</p>
  <div><button class="link" onclick={remove} disabled={!!app.busy}>Delete my picture</button></div>
</div>

<style>
  .tight { gap: 8px; }
  label.small { display: grid; gap: 4px; }
  img { width: 100%; height: auto; border-radius: 6px; aspect-ratio: 16 / 9; object-fit: cover; }
  .presets { display: grid; grid-template-columns: repeat(auto-fill, minmax(96px, 1fr)); gap: 8px; }
  .preset { display: grid; gap: 4px; padding: 4px; text-align: center; background: var(--surface-2); border: 2px solid transparent; border-radius: 10px; min-height: 0; }
  .preset.on { border-color: var(--accent); }
  .preset img { border-radius: 6px; }
</style>
