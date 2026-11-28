// App state: one connection, one flow. Screens read from `app`, actions are
// methods. Everything device-related goes through the host core.
//
// Two ways to the goggles: the control link (control 0 of the tinkerglass USB mode, served by
// core.link while the mods run) for everything a user sees and changes, and ADB for installs,
// start and stop, start at power-on, the kill switch and the developer tools. Connect uses the
// link when the goggles are in the tinkerglass mode and the mods run; ADB is then connected
// only for such an operation and released right after (an adb server on the PC only matters
// during those). Without the link (stock USB mode, a RAM try, mods stopped) ADB does it all.
import { asset } from "$app/paths";
import { bootStartState, type BootStartState } from "#core/bootstart.ts";
import { readBundle, sha256Hex, type Bundle } from "#core/bundle.ts";
import { firmwareFromBuild, firmwareInfo, type FirmwareInfo } from "#core/contract.ts";
import { sleep } from "#core/device.ts";
import { tgd, isHealthy, log, suspect, switchUsb, type TgdStatus } from "#core/tgd.ts";
import { install, readStatus, reloadSession, setBootStart, setSafeMode, startSession, uninstall, type SessionOpts, type SessionResult } from "#core/install.ts";
import { AdbGoggles, LinkGoggles, dataPath, type Goggles } from "#core/goggles.ts";
import { CAPABILITY, ROLE, TOPIC, USB_CLASS, USB_PROTOCOL, USB_SUBCLASS, connectControl, type ControlLink, type LinkEvent } from "#core/link.ts";
import { isCore } from "#core/manifest.ts";
import { detectLegacy, type LegacyInstall } from "#core/legacy.ts";
import { defaultSelection, updateFor, type Update } from "#core/plan.ts";
import { selinuxMode, type SelinuxMode } from "#core/selinux.ts";
import { isRunning } from "#core/session.ts";
import { enableAdb, UsbClaimError } from "#core/usb.ts";
import { connection } from "./connection.svelte.ts";
import { timeline, type Timeline } from "./progress.ts";
import { BUNDLE_PATH, BUNDLE_SHA256, PREVIEW_PR, SOURCE } from "./site.ts";
import { BUSY_LOCK } from "./update.svelte.ts";
import { WebAdbDevice, grantedAdbDevice } from "./webadb.ts";

export type Screen = "start" | "connecting" | "install" | "working" | "overview";
/** where a connect is: enabling ADB over DUML, waiting for the goggles to come back, reading */
export type ConnectStage = "usb" | "waiting" | "reading";
export type OpKind = "install" | "try" | "update" | "restart" | "save";

function stored(key: string, dflt: boolean): boolean {
  try { return localStorage.getItem(key) === null ? dflt : localStorage.getItem(key) === "1"; } catch { return dflt; }
}
function store(key: string, v: boolean | string) {
  try { localStorage.setItem(key, typeof v === "string" ? v : v ? "1" : "0"); } catch { /* private mode */ }
}
function storedNumber(key: string): number | null {
  try { const n = Number(localStorage.getItem(key)); return Number.isFinite(n) && n > 0 ? n : null; } catch { return null; }
}

class App {
  screen = $state<Screen>("start");
  /** the user disconnected this page (the start screen says what that did and didn't do) */
  disconnected = $state(false);
  stage = $state<ConnectStage>("usb");
  /** ADB, while connected (always without the control link; with it only during an operation
   *  that needs ADB, or in developer mode) */
  dev = $state<WebAdbDevice | null>(null);
  /** the control link on control 0, while the mods run in the tinkerglass USB mode */
  link = $state<ControlLink | null>(null);
  /** the goggles' USBDevice (the link, ADB and PC Display's video interface share it) */
  usb = $state<USBDevice | null>(null);
  /** status, settings, files, logs: over the link when there is one, else over ADB */
  g = $state<Goggles | null>(null);
  /** counts settings changes from anywhere (the goggles' menu, another client): cards re-read */
  configTick = $state(0);
  fw = $state<FirmwareInfo | null>(null);
  status = $state<TgdStatus | null>(null);
  legacy = $state<LegacyInstall | null>(null);
  bundle = $state<Bundle | null>(null);
  lines = $state<string[]>([]);
  error = $state<string | null>(null);
  /** set when WebUSB cannot claim the DUML interface (Connect shows the combined driver/udev help box) */
  claimError = $state<string | null>(null);
  busy = $state<string | null>(null);
  /** progress of the operation that is running (install, try, update, restart, save) */
  progress = $state<Timeline | null>(null);
  /** what that operation is, for the progress view */
  op = $state<{ kind: OpKind; title: string } | null>(null);
  /** the mods run (the loader's early report), tgd's full check is still to come */
  finalCheck = $state(false);
  devMode = $state(stored("tg.dev", false));
  /** developer option: leave SELinux permissive after installs and starts (denials only logged) */
  permissive = $state(stored("tg.permissive", false));
  selinux = $state<SelinuxMode | null>(null);
  needClick = $state(false);
  /** pending firmware question: the flow waits for the user's answer */
  fwQuestion = $state<{ fw: FirmwareInfo; when: "connect" | "install"; answer: (ok: boolean) => void } | null>(null);
  /** the user said yes to this untested firmware (asked once per connection) */
  fwAccepted = $state(false);

  log = (s: string) => { this.lines = [...this.lines.slice(-400), s]; };

  get healthy() { return isHealthy(this.status); }
  /** running for display: healthy, or the early report says so */
  get running() { return isRunning(this.status); }
  get suspect() { return suspect(this.status); }
  /** what this site's bundle would change on the goggles (a new version, a changed mod), or null */
  get update(): Update | null {
    return this.status?.installed && this.bundle ? updateFor(this.status, this.bundle) : null;
  }
  /** Reachable, but in DJI's own USB mode: the control interfaces (PC apps, the PC Display panel)
   *  need the tinkerglass mode, which only a power-on start enters by itself. */
  get usbStock(): boolean {
    const u = this.status?.usb;
    return !!u && u.enabled && !u.active && !this.link && !this.status?.ram && !!this.status?.installed;
  }
  /** Switch the mode on the next install (Install screen's checkbox) */
  switchAfterInstall = $state(stored("tg.usbswitch", false));
  setSwitchAfterInstall(on: boolean) { this.switchAfterInstall = on; store("tg.usbswitch", on); }
  get bootState(): BootStartState { return bootStartState(this.status, !!this.fw?.bootStart); }
  /** "Try" first: on PR previews (nothing there is reviewed) */
  get tryDefault() { return SOURCE === "preview"; }

  /** Developer mode keeps ADB connected (the terminal and the remote screen use it). */
  setDevMode(on: boolean) {
    this.devMode = on;
    store("tg.dev", on);
    if (!this.usb || !this.link && !this.dev) return;
    if (on && !this.dev) void WebAdbDevice.connect(false).then((d) => { this.dev = d; }, (e) => { this.error = String(e?.message ?? e); });
    else if (!on && this.dev && this.link) void this.releaseAdb();
  }
  setPermissive(on: boolean) { this.permissive = on; store("tg.permissive", on); }

  /** Sessions run as at boot, exactly as from ./tg (same core code). */
  private session(): SessionOpts {
    return {
      firmware: this.fw ?? firmwareInfo(null), log: this.log, permissive: this.devMode && this.permissive,
      session: (p) => { if (this.progress) { this.progress.session = p; this.progress.sessionAt = Date.now(); } },
      running: (s) => { this.status = s; },
    };
  }

  private sessionFailed(r: SessionResult): never {
    throw new Error(r.status?.session.running
      ? "The mods did not pass their health check (see Logs)."
      : `The mods stopped${r.status?.last_crash ? `: ${r.status.last_crash}` : " (see Logs)."}`);
  }

  /** A session operation (restart, applying settings) with the progress view's timeline. */
  private async watched(kind: "restart" | "save", title: string, fn: () => Promise<SessionResult>) {
    this.op = { kind, title };
    // a restart of a running session reloads its UI (no stock UI, nothing to settle); a stopped
    // one starts, and tgd logs a settle wait if the stock UI is young (the view picks it up)
    this.progress = timeline(["start", "health"], Date.now(), { step: "start" });
    try {
      const r = await fn();
      this.status = r.status;
      if (!r.ok) this.sessionFailed(r);
    } finally {
      this.progress = null;
      this.op = null;
      await this.refresh().catch(() => {});
    }
  }

  async loadBundle(): Promise<Bundle> {
    if (this.bundle) return this.bundle;
    // the bundle is copied into static/ at build time (./tg web, CI), so it is not a typed asset
    const r = await fetch((asset as (p: string) => string)(`/${BUNDLE_PATH}`));
    if (!r.ok) throw new Error("this site has no mod bundle (run ./tg web, or the release build)");
    const zip = new Uint8Array(await r.arrayBuffer());
    // app and bundle are one pair: never install a bundle of another deploy with this code
    if (BUNDLE_SHA256 && (await sha256Hex(zip)) !== BUNDLE_SHA256)
      throw new Error("this page and the mod bundle on the server are from different versions of the site (it was just updated): reload the page");
    this.bundle = await readBundle(zip, SOURCE);
    return this.bundle;
  }

  /** Run one operation: `busy` names it (an update waits for it, see UpdateNotice), errors
   *  end up in `error`. Nested calls keep the outer label. */
  private async guard(label: string, fn: () => Promise<void>) {
    const outer = this.busy;
    if (!outer) { this.error = null; this.claimError = null; }
    this.busy = label;
    try { await (outer ? fn() : holdBusyLock(fn)); } catch (e) {
      const msg = e instanceof Error ? e.message : String(e);
      if (e instanceof UsbClaimError) this.claimError = e.reason ?? "";
      else this.error = msg;
      this.log(`error: ${msg}`);
    } finally { this.busy = outer; }
  }

  private setFw(fw: FirmwareInfo | null) {
    this.fw = fw;
    connection.fw = fw;
  }

  // ---- the control link ------------------------------------------------------------------

  /** A granted device in the tinkerglass USB mode (it has control 0). */
  private async tinkerglassDevice(): Promise<USBDevice | undefined> {
    const ds = typeof navigator !== "undefined" && navigator.usb ? await navigator.usb.getDevices() : [];
    return ds.find((d) => d.configurations.some((c) => c.interfaces.some((i) => i.alternates.some((a) =>
      a.interfaceClass === USB_CLASS && a.interfaceSubclass === USB_SUBCLASS && a.interfaceProtocol === USB_PROTOCOL.control0))));
  }

  /** Hello on control 0, then the status and settings events. Throws when nothing answers
   *  (the mods are not running). */
  private async openLink(d: USBDevice) {
    const link = await connectControl(d, 0, ROLE.WEB_APP, `tinkerglass web app ${SOURCE}`);
    this.usb = d;
    this.link = link;
    this.g = new LinkGoggles(link);
    link.onEvent((e) => this.onLinkEvent(link, e));
    if (link.can(CAPABILITY.EVENTS)) await link.subscribe([TOPIC.STATUS, TOPIC.CONFIG]);
    this.log(`control link: tinkerglass ${link.welcome?.version ?? "?"} on control 0`);
  }

  private onLinkEvent(link: ControlLink, e: LinkEvent) {
    if (link !== this.link) return;
    if (e.type === "status") void this.refresh().catch(() => {});
    else if (e.type === "config") this.configTick++;
    else this.linkGone();
  }

  /** The link ended: the session stopped (or is restarting). Shown as stopped; while nothing
   *  else runs, look for a new session every two seconds. */
  private linkGone() {
    void this.link?.close().catch(() => {});
    this.link = null;
    this.g = this.dev ? new AdbGoggles(this.dev) : null;
    if (this.status && !this.dev) this.status = { ...this.status, session: { running: false, info: null, health: null } };
    void this.findLink();
  }

  private finding = false;
  private async findLink() {
    if (this.finding) return;
    this.finding = true;
    try {
      while (!this.link && this.usb && !this.disconnected) {
        if (!this.busy && !this.dev) {
          try {
            await this.openLink(this.usb);
            await this.refresh();
            break;
          } catch { /* not yet */ }
        }
        await sleep(2000);
      }
    } finally { this.finding = false; }
  }

  /** ADB for one operation. With the link in use, ADB is connected for it and released right
   *  after (ya-webadb closes the whole USB device), then the link is opened again. */
  private async withAdb<T>(fn: (dev: WebAdbDevice) => Promise<T>): Promise<T> {
    const own = !this.dev;
    if (own) {
      this.log("connecting ADB for this step…");
      this.dev = await WebAdbDevice.connect(false);
      if (!this.link) this.g = new AdbGoggles(this.dev);
    }
    try {
      return await fn(this.dev!);
    } finally {
      // also when ADB was the only way in (the mods were stopped): in the tinkerglass mode the
      // link takes over once the mods answer
      if (this.usb && !this.devMode && (own || !this.link) && await this.tinkerglassDevice()) await this.releaseAdb();
    }
  }

  /** Let go of ADB and use the link again (now, or once the mods run). */
  private async releaseAdb() {
    await this.dev?.close().catch(() => {});
    this.dev = null;
    this.link = null;
    this.g = null;
    if (!this.usb) return;
    try {
      await this.openLink(this.usb);
      this.status = await this.g!.status();
    } catch {
      if (this.status) this.status = { ...this.status, session: { running: false, info: null, health: null } };
      void this.findLink();
    }
  }

  /** Connect: the control link when the goggles are in the tinkerglass mode and the mods run;
   *  else a granted ADB device, else enable ADB over DUML first. */
  connect = () => this.guard("Connecting", async () => {
    this.disconnected = false;
    this.screen = "connecting";
    this.stage = "usb";
    this.needClick = false;
    try {
      if (await this.tryLink()) return;
      let dev: WebAdbDevice | null = null;
      if (await grantedAdbDevice()) dev = await WebAdbDevice.connect(false);
      else {
        const r = await enableAdb(navigator.usb, {
          log: this.log,
          allowScan: this.devMode && stored("tg.scan", false),
          confirmFirmware: (fw) => fw.status === "supported" ? Promise.resolve(true) : this.askFirmware(fw, "connect"),
        });
        this.setFw(r.alreadyEnabled ? null : r.firmware);
        // the goggles picked just now may be in the tinkerglass mode
        if (r.alreadyEnabled && await this.tryLink()) return;
        this.stage = "waiting";
        this.log("waiting for the goggles to come back in ADB mode…");
        // they re-enumerate within a few seconds; look twice a second
        for (let i = 0; i < 30 && !dev; i++) {
          await sleep(500);
          try { if (await grantedAdbDevice()) dev = await WebAdbDevice.connect(false); } catch { /* settling */ }
        }
        if (!dev) { this.needClick = true; this.screen = "start"; this.log("click Connect again to choose the goggles in ADB mode"); return; }
      }
      this.dev = dev;
      await this.afterConnect();
      await this.autoSwitchUsb();
    } catch (e) {
      this.screen = "start";
      throw e;
    }
  });

  /** Second click after enabling (some systems need a fresh permission). */
  pickDevice = () => this.guard("Connecting", async () => {
    this.dev = await WebAdbDevice.connect(true);
    this.needClick = false;
    this.screen = "connecting";
    try { await this.afterConnect(); await this.autoSwitchUsb(); } catch (e) { this.screen = "start"; throw e; }
  });

  /** The link, if a granted device is in the tinkerglass mode and the mods answer. */
  private async tryLink(): Promise<boolean> {
    const d = await this.tinkerglassDevice();
    if (!d) return false;
    this.stage = "reading";
    try {
      await this.openLink(d);
    } catch (e) {
      this.log(`control link: ${e instanceof Error ? e.message : String(e)}; using ADB`);
      this.link = null;
      this.g = null;
      return false;
    }
    connection.connected = true;
    this.status = await this.g!.status();
    if (!this.fw?.version && this.status?.build.current) this.setFw(firmwareInfo(firmwareFromBuild(this.status.build.current)));
    await this.loadBundle();
    this.screen = this.status?.installed ? "overview" : "install";
    return true;
  }

  private askFirmware(fw: FirmwareInfo, when: "connect" | "install"): Promise<boolean> {
    return new Promise((resolve) => {
      this.fwQuestion = { fw, when, answer: (ok) => { this.fwQuestion = null; if (ok) this.fwAccepted = true; resolve(ok); } };
    });
  }

  answerFirmware(ok: boolean) {
    this.fwQuestion?.answer(ok);
  }

  private async afterConnect() {
    const dev = this.dev!;
    this.g = new AdbGoggles(dev);
    this.usb = dev.usb;
    this.stage = "reading";
    this.log(`connected (${dev.label})`);
    connection.connected = true;
    if (!this.fw?.version) {
      const build = (await dev.sh("getprop ro.dji.build.version")).out.trim();
      this.setFw(firmwareInfo(firmwareFromBuild(build)));
    }
    // SELinux stays as it is (enforcing after a boot): our state is readable from the ADB
    // shell either way; installs switch to permissive for the commit and back afterwards
    this.status = await readStatus(dev, this.fw!, this.log);
    // independent reads, at once (one ADB connection carries several shells)
    const [legacy, mode] = await Promise.all([detectLegacy(dev), selinuxMode(dev).catch(() => null), this.loadBundle()]);
    this.legacy = legacy;
    this.selinux = mode;
    this.screen = this.status?.installed ? "overview" : "install";
  }

  refresh = async () => {
    if (this.link && this.g) { this.status = await this.g.status(); return; }
    if (!this.dev) return;
    try { this.status = await new AdbGoggles(this.dev).status(); } catch (e) {
      try { await this.dev.reconnect(); this.status = await new AdbGoggles(this.dev).status(); } catch { throw e; }
    }
    this.selinux = await selinuxMode(this.dev).catch(() => null);
  };

  /** Bytes an install of `mods` uploads (for the time estimate before the upload starts). */
  private uploadBytes(bundle: Bundle, mods: string[]): number {
    const want = new Set(mods);
    return bundle.meta.runtime.files.reduce((s, f) => s + f.size, 0) + bundle.meta.mods
      .filter((m) => isCore(m.manifest.id) || want.has(m.manifest.id))
      .reduce((s, m) => s + m.files.reduce((t, f) => t + f.size, 0), 0);
  }

  /** Install (or update) the mods and start them. Boot start stays as it is: an armed one
   *  stays armed; it is never switched on here (that is its own switch on the overview).
   *  `ram`: a try, gone after the goggles restart. */
  install = (mods: string[], opts: { ram: boolean }) => {
    const update = !!this.status?.installed && !opts.ram;
    return this.guard(opts.ram ? "Trying" : update ? "Updating" : "Installing", () => this.withAdb(async () => {
      const fw = this.fw ?? firmwareInfo(null);
      if (fw.status !== "supported" && !this.fwAccepted && !(await this.askFirmware(fw, "install"))) return;
      const bundle = await this.loadBundle();
      this.op = {
        kind: opts.ram ? "try" : update ? "update" : "install",
        title: opts.ram ? "Trying the mods" : update ? `Updating to ${bundle.meta.version}` : "Installing tinkerglass",
      };
      this.progress = timeline(["check", "prepare", "upload", "commit", "start", "health"], Date.now(), {
        totalHint: this.uploadBytes(bundle, mods), priorRate: storedNumber("tg.rate"),
      });
      this.finalCheck = false;
      this.screen = "working";
      const s = this.session();
      try {
        const res = await install(this.dev!, bundle, { mods, bootStart: !!this.status?.armed && !opts.ram }, {
          firmware: fw, target: opts.ram ? "ram" : "vendor", log: this.log, replaceNatartos: true,
          // the session was stopped (no in-place switch): its stock UI settles from here
          stopped: () => { if (this.progress) this.progress.stoppedAt = Date.now(); },
          step: (st) => {
            const p = this.progress!;
            p.step = st;
            p.stepAt = Date.now();
          },
          progress: (d, t) => {
            const p = this.progress!;
            if (p.upload.firstAt === null) { p.upload.firstAt = Date.now(); p.upload.firstDone = d; }
            p.upload.done = d;
            p.upload.total = t;
          },
          client: `web ${bundle.meta.version}${SOURCE === "preview" ? ` preview${PREVIEW_PR ? ` #${PREVIEW_PR}` : ""}` : ""}`,
          permissive: s.permissive,
          session: s.session,
          // the mods run: show the overview while tgd's check finishes in the background
          running: (st) => { this.status = st; this.finalCheck = true; this.screen = "overview"; },
        });
        this.status = res.status;
        const u = this.progress!.upload;
        if (u.firstAt !== null && u.done > u.firstDone) {
          const rate = (u.done - u.firstDone) / Math.max(0.001, (Date.now() - u.firstAt) / 1000);
          if (rate > 0) store("tg.rate", String(Math.round(rate)));
        }
        if (!res.ok)
          this.error = this.finalCheck
            ? `The mods started, but stopped before their final check${res.suspect ? ` (most likely ${res.suspect})` : ""}.${res.rolledBack ? " The previous version is back." : ""}`
            : `${res.error}${res.rolledBack ? ". The previous version is back." : ""}`;
      } finally {
        this.progress = null;
        this.op = null;
        this.finalCheck = false;
        if (this.legacy?.present) this.legacy = await detectLegacy(this.dev!).catch(() => this.legacy);
        this.selinux = await selinuxMode(this.dev!).catch(() => null);
        if (!this.status) await this.refresh().catch(() => {});
        this.screen = this.status?.installed ? "overview" : "install";
      }
      // the PC apps need the tinkerglass USB mode: enter it now, as the last step (it ends ADB
      // and the page reconnects over the link). A power-on start does the same at every boot.
      const u = this.status?.usb;
      if (!opts.ram && !this.error && this.switchAfterInstall && this.status?.session.running && u?.enabled && !u.active)
        await this.switchUsb();
    }));
  };

  /** Over the link: a UI reload of the running session (the goggles do it), then the health
   *  check, watched through the status. */
  private async reloadOverLink(): Promise<SessionResult> {
    const before = this.status?.session.info ?? "";
    await this.link!.reload();
    return this.reloaded(before);
  }

  /** After a UI reload over the link: tgd writes a new session line (a new UI pid); wait until
   *  that one passed its health check. The link itself stays (core.link is not restarted). */
  private async reloaded(before: string): Promise<SessionResult> {
    const end = Date.now() + 60_000;
    let s: TgdStatus | null = null;
    while (Date.now() < end && this.g) {
      await sleep(1000);
      s = await this.g.status().catch(() => null);
      if (s?.session.info && s.session.info !== before && isHealthy(s)) return { ok: true, status: s, denials: null };
    }
    return { ok: !!s && isHealthy(s), status: s, denials: null };
  }

  restart = () => this.guard("Restarting", () => this.watched("restart", "Restarting the mods",
    () => this.link && this.status?.session.running ? this.reloadOverLink() : this.withAdb((dev) => reloadSession(dev, this.session()))));

  stop = () => this.guard("Stopping", () => this.withAdb(async (dev) => {
    const r = await tgd(dev, "stop");
    if (!r.ok) throw new Error(r.error);
    this.status = await new AdbGoggles(dev).status();
  }));

  /** Change some settings of a mod. A change that is not live reloads the UI: over the link the
   *  goggles start that themselves, over ADB the session is reloaded from here. */
  setConfig = (mod: string, values: Record<string, string>) => this.guard("Saving", async () => {
    const before = this.status?.session.info ?? "";
    const r = await this.g!.setConfig(mod, values);
    if (!r.reload || !this.status?.session.running) return;
    await this.watched("save", "Applying the settings",
      () => this.link ? this.reloaded(before) : reloadSession(this.dev!, this.session()));
  });

  /** A mod's data file (the background picture): the mod sees it at once, no restart. */
  setData = (mod: string, file: string, data: Uint8Array) => this.guard("Uploading", async () => {
    await this.g!.writeFile(dataPath(mod, file), data);
  });

  removeData = (mod: string, file: string) => this.guard("Deleting", async () => {
    await this.g!.removeFile(dataPath(mod, file));
  });

  /** Enter the tinkerglass USB mode now (no power-on start needed; it lasts until the goggles
   *  restart). ADB ends with the switch; the goggles come back as the same USB device, which the
   *  browser already has access to, and the page reconnects over the control link by itself. */
  /** Connected over ADB with the mods running but the goggles in DJI's USB mode (a power-cycle
   *  without start at power-on, or an install from an older page): switch, once per page load, so
   *  PC apps just work. A failure leaves the chip's button for another try. */
  private usbAutoTried = false;
  private async autoSwitchUsb() {
    if (!this.switchAfterInstall || this.usbAutoTried || !this.usbStock || !this.status?.session.running) return;
    await this.switchUsb();
  }

  switchUsb = () => this.guard("Switching USB", async () => {
    this.usbAutoTried = true;
    const r = await this.withAdb((dev) => switchUsb(dev, this.log, this.session().permissive ? undefined : this.fw ?? firmwareInfo(null)));
    if (r.switching) {
      this.log("USB is switching to the tinkerglass mode; waiting for the goggles to come back…");
      await this.dev?.close().catch(() => {});
      this.dev = null; this.link = null; this.g = null;
      const end = Date.now() + 60_000;
      while (Date.now() < end) {
        const d = await this.tinkerglassDevice();
        if (d) {
          try {
            await this.openLink(d);
            this.status = await this.g!.status();
            return;
          } catch { /* still settling */ }
        }
        await sleep(1000);
      }
      // still in DJI's mode: ADB works again, so ask tgd why (its log says what the switch did)
      let why = "";
      try {
        this.dev = await WebAdbDevice.connect(false);
        this.g = new AdbGoggles(this.dev);
        await this.refresh();
        why = (await log(this.dev, 80)).split("\n").filter((l) => /\busb\b/i.test(l)).slice(-4).join(" | ");
      } catch { /* no ADB either: the Connect button starts over */ }
      if (!this.dev) { this.status = null; this.screen = "start"; }
      throw new Error(`The goggles did not switch to the tinkerglass USB mode${why ? `: ${why}` : ""}. ${this.dev ? "They are still in DJI's mode; the switch can be tried again." : "Click Connect."}`);
    }
    await this.refresh();
  });

  /** Start at power-on: plants or removes the boot trigger. Nothing restarts. */
  bootStart = (on: boolean) => this.guard(on ? "Turning on start at power-on" : "Turning off start at power-on", async () => {
    // an install from before boot.rc was always installed: reinstall once, then arm
    if (on && !this.status?.boot_start_installed) await this.install(this.selection(), { ram: false });
    await this.withAdb(async (dev) => {
      await setBootStart(dev, on, this.session());
      this.status = await new AdbGoggles(dev).status();
    });
  });

  /** Start the mods (they are stopped: no link). */
  start = () => this.guard("Starting", () => this.watched("restart", "Starting the mods",
    () => this.withAdb((dev) => startSession(dev, this.session()))));

  safeMode = (on: boolean) => this.guard(on ? "Pausing mods" : "Resuming mods", () => this.withAdb(async (dev) => {
    await setSafeMode(dev, on, this.session());
    if (!on) await this.watched("restart", "Starting the mods", () => startSession(dev, this.session()));
    else this.status = await new AdbGoggles(dev).status();
  }));

  remove = (purge: boolean) => this.guard("Uninstalling", () => this.withAdb(async (dev) => {
    await uninstall(dev, purge, this.fw ?? firmwareInfo(null), this.log, this.session().permissive);
    this.status = await new AdbGoggles(dev).status();
    this.screen = "install";
  }));

  /** ADB for something only a root shell does (the log report, developer tools). */
  adb = <T>(fn: (dev: WebAdbDevice) => Promise<T>) => this.withAdb(fn);

  deviceLog = async (lines = 400) => (this.g ? this.g.log(lines) : "");

  /** Mods to preselect: what is installed, else the bundle's defaults. */
  selection(): string[] {
    const inst = (this.status?.mods ?? []).filter((m) => m.kind !== "core").map((m) => m.id);
    return inst.length ? inst : this.bundle ? defaultSelection(this.bundle) : [];
  }

  /** Let go of the USB connection, nothing else: no command goes to the goggles, the mods and
   *  every setting stay as they are. Other programs (adb, ./tg, eyepiece-pc) can use the goggles
   *  afterwards. A PC Display stream from this page ends with the connection. */
  disconnect = async () => {
    this.disconnected = true;
    const link = this.link;
    this.link = null;
    this.g = null;
    await link?.close().catch(() => {});
    await this.dev?.close();
    this.dev = null;
    try { if (this.usb?.opened) await this.usb.close(); } catch { /* gone */ }
    this.usb = null;
    this.disconnected = true;
    this.error = null;
    this.status = null;
    this.fwAccepted = false;
    connection.connected = false;
    this.setFw(null);
    this.screen = "start";
  };
}

/** Other tabs of this site see the operation through the lock (Web Locks, per origin). */
const holdBusyLock = (fn: () => Promise<void>) =>
  typeof navigator !== "undefined" && navigator.locks ? navigator.locks.request(BUSY_LOCK, { mode: "shared" }, fn) : fn();

export const app = new App();
