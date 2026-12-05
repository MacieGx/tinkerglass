// SELinux mode for host sessions. tinkerglass runs permissive: `tgd boot` switches after its
// boot gates, and a host switches goggles that booted stock (BACK bypass, boot start off) the
// same way and leaves them permissive. `setenforce 0` is not allowed on the goggles; toolya's
// method writes the enforce byte of the kernel's selinux_state through busybox devmem, only at
// addresses from the firmware matrix and only when the word there has the expected signature.
// RAM only: a reboot returns to enforcing.
import { firmware, type FirmwareInfo } from "./contract.ts";
import type { Device } from "./device.ts";

export type SelinuxMode = "Enforcing" | "Permissive" | "unknown";

export async function selinuxMode(dev: Device): Promise<SelinuxMode> {
  // The ADB root shell (u:r:su:s0) may not read the mode while enforcing: both
  // getenforce and the sysfs file then say "Permission denied". A permissive
  // kernel denies nothing, so a denial itself means enforcing (seen on fw 01.00.1600).
  let denied = false;
  for (let i = 0; i < 3; i++) {
    const r = await dev.sh("getenforce 2>&1 || cat /sys/fs/selinux/enforce 2>&1");
    const t = r.out.trim();
    if (/^permissive$/i.test(t) || t === "0") return "Permissive";
    if (/^enforcing$/i.test(t) || t === "1") return "Enforcing";
    if (/permission denied/i.test(t)) denied = true;
  }
  return denied ? "Enforcing" : "unknown";
}

export function devmemScript(fw: FirmwareInfo): string {
  const addrs = fw.selinuxState.join(" ");
  return `for A in ${addrs}; do V=$(busybox devmem $A 32 2>/dev/null) || continue; ` +
    `case "$V" in ${firmware.selinux_signature.join("|")}) busybox devmem $(printf 0x%X $((A+${fw.selinuxEnforceOffset}))) 8 0x00; break;; esac; done`;
}

/** Make the goggles permissive until the next reboot; returns true when it had to change it. */
export async function ensurePermissive(dev: Device, fw: FirmwareInfo, log?: (s: string) => void): Promise<boolean> {
  const mode = await selinuxMode(dev);
  if (mode === "Permissive") return false;
  log?.("SELinux is enforcing (a stock boot); switching to permissive until the next reboot…");
  await dev.sh(devmemScript(fw));
  if ((await settled(dev, "Permissive")) !== "Permissive")
    throw new Error("could not make SELinux permissive (no known selinux_state address matched this kernel build)");
  return true;
}

/** The mode after a switch. Right after it the shell's answers can get lost for a few seconds
 * (the ADB shell's writes to adbd's socket were refused under enforcing), so
 * look again before giving up. */
async function settled(dev: Device, want: SelinuxMode): Promise<SelinuxMode> {
  let mode: SelinuxMode = "unknown";
  for (let i = 0; i < 30; i++) {
    mode = await selinuxMode(dev).catch(() => "unknown" as const);
    if (mode === want) break;
    await new Promise((r) => setTimeout(r, 200));
  }
  return mode;
}

/** Prints the goggles' seconds since boot. Under enforcing the ADB shell (`su`) may not read
 * /proc/uptime; then the start time of the shell's own `cut` (/proc/self/stat field 22, in
 * USER_HZ = 100 ticks since boot) stands in for it: "T <ticks>". Parse with `parseUptime`. */
export const UPTIME_SH = `cat /proc/uptime 2>/dev/null || echo "T $(cut -d' ' -f22 /proc/self/stat 2>/dev/null)"`;

/** Seconds since boot from `UPTIME_SH`'s output, NaN when there is none. */
export function parseUptime(out: string): number {
  const t = /^T\s+(\d+)/m.exec(out);
  if (t) return Number(t[1]) / 100;
  const u = /^\s*(\d+(?:\.\d+)?)\s/m.exec(out + " ");
  return u ? parseFloat(u[1]) : NaN;
}

/** Seconds since boot on the goggles (for `bootDenials`); 0 when unknown. */
export async function uptime(dev: Device): Promise<number> {
  const r = await dev.sh(UPTIME_SH);
  return parseUptime(r.out) || 0;
}

/** Denials of the boot domain since uptime `sinceS`: refused calls when the kernel is
 * enforcing, calls it would refuse at boot when it is permissive (logged with permissive=1).
 * One entry per distinct process, permission, target type, class (and ioctl). */
export async function bootDenials(dev: Device, fw: FirmwareInfo, domain: string, sinceS: number): Promise<string[]> {
  return parseDenials(await kernelLog(dev, fw, `grep 'avc: *denied' | grep 'scontext=${domain} '`), sinceS);
}

/** The kernel log through `filter`. The ADB shell may not read it under enforcing (klogctl
 * denied), so a stock-booted unit is switched to permissive first. */
export async function kernelLog(dev: Device, fw: FirmwareInfo, filter: string): Promise<string> {
  await ensurePermissive(dev, fw);
  return (await dev.sh(`dmesg | ${filter}`)).out;
}

export function parseDenials(text: string, sinceS: number): string[] {
  const seen = new Set<string>();
  for (const line of text.split("\n")) {
    const t = /\[\s*(\d+\.\d+)\]/.exec(line);
    if (!t || parseFloat(t[1]) < sinceS) continue;
    const perm = /denied\s+\{([^}]*)\}/.exec(line)?.[1].trim();
    const comm = /comm="([^"]*)"/.exec(line)?.[1];
    const tctx = /tcontext=u:object_r:([a-z0-9_]+)/.exec(line)?.[1] ?? /tcontext=(\S+)/.exec(line)?.[1];
    const tclass = /tclass=(\S+)/.exec(line)?.[1];
    const ioctl = /ioctlcmd=(0x[0-9a-f]+)/.exec(line)?.[1];
    if (!perm || !comm) continue;
    seen.add(`${comm}: ${perm} ${tctx ?? "?"}:${tclass ?? "?"}${ioctl ? ` ioctl ${ioctl}` : ""}`);
  }
  return [...seen].sort();
}
