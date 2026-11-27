/// <reference types="w3c-web-usb" />
// The control link: tinkerglass' control protocol (contract/tinkerglass-control.proto) on the two
// control interfaces of the tinkerglass USB mode, served on the goggles by core.link. One client
// for any byte pipe; `openInterface` gives one over the WebUSB API (navigator.usb in the browser),
// which also opens the video interface for PC Display.
//
// The messages are coded by hand (a protobuf runtime would be most of the code); the host tests
// run them against core.link's nanopb code (device/core/link/test).
import { device as contract } from "./contract.ts";

export const FRAME_MAGIC = 0x54;          // 'T'
export const FRAME_VERSION = 1;
export const FRAME_HEADER = 8;
export const PAYLOAD_MAX = contract.limits.link_payload_max;
export const PROTOCOL = 1;                // Protocol.PROTOCOL_V1

export const ROLE = { WEB_APP: 1, PC_APP: 2, CLI: 3 } as const;
export const CAPABILITY = { LAUNCH: 1, STATUS: 2 } as const;
export const CODE = {
  OK: 0, UNKNOWN_REQUEST: 1, INVALID: 2, NOT_INSTALLED: 3, NO_UI: 4, ALREADY_RUNNING: 5, FAILED: 6, TIMEOUT: 7,
} as const;

/** USB interface protocols of the tinkerglass interfaces (class ff, subclass 54). */
export const USB_CLASS = 0xff;
export const USB_SUBCLASS = 0x54;
export const USB_PROTOCOL = contract.usb.protocols;

// ---- protobuf wire format (the part this protocol uses) ---------------------------------

class Writer {
  private b: number[] = [];
  varint(v: number) {
    while (v >= 0x80) { this.b.push((v % 0x80) | 0x80); v = Math.floor(v / 0x80); }
    this.b.push(v);
    return this;
  }
  tag(field: number, wire: number) { return this.varint(field * 8 + wire); }
  uint(field: number, v: number) { return v ? this.tag(field, 0).varint(v) : this; }
  bool(field: number, v: boolean) { return v ? this.tag(field, 0).varint(1) : this; }
  bytes(field: number, v: Uint8Array) { this.tag(field, 2).varint(v.length); for (const x of v) this.b.push(x); return this; }
  string(field: number, v: string) { return v ? this.bytes(field, new TextEncoder().encode(v)) : this; }
  /** sub-messages are always written, also when empty (a oneof member that is set) */
  message(field: number, w: Writer) { return this.bytes(field, w.finish()); }
  finish() { return Uint8Array.from(this.b); }
}

type Field = { field: number; value: number | Uint8Array };
function* fields(b: Uint8Array): Generator<Field> {
  let i = 0;
  const varint = () => {
    let v = 0, mul = 1, byte;
    do {
      if (i >= b.length) throw new Error("truncated varint");
      byte = b[i++];
      v += (byte & 0x7f) * mul;
      mul *= 0x80;
    } while (byte & 0x80);
    return v;
  };
  while (i < b.length) {
    const key = varint(), field = Math.floor(key / 8), wire = key % 8;
    if (wire === 0) yield { field, value: varint() };
    else if (wire === 2) {
      const n = varint();
      if (i + n > b.length) throw new Error("truncated field");
      yield { field, value: b.subarray(i, i + n) };
      i += n;
    } else if (wire === 1) i += 8;
    else if (wire === 5) i += 4;
    else throw new Error(`wire type ${wire}`);
  }
}
const text = (v: number | Uint8Array) => (typeof v === "number" ? "" : new TextDecoder().decode(v));
const num = (v: number | Uint8Array) => (typeof v === "number" ? v : 0);
const sub = (v: number | Uint8Array) => (typeof v === "number" ? new Uint8Array() : v);

// ---- messages ------------------------------------------------------------------------------

export interface LaunchRequest {
  entry: string;
  args?: string[];
  replace?: boolean;
  readyTimeoutMs?: number;
}

export interface Welcome { protocol: number; version: string; interface: number; capabilities: number[] }
export interface App { entry: string; label: string; pid: number; ready: boolean }
export interface Status { version: string; session: string; healthy: boolean; apps: App[] }
export interface Response {
  id: number; code: number; message: string;
  launch?: { pid: number; ready: boolean };
  status?: Status;
}
export type ServerMessage = { type: "welcome"; welcome: Welcome } | { type: "response"; response: Response } | { type: "unknown" };

export const encode = {
  hello(role: number, client: string): Uint8Array {
    return new Writer().message(1, new Writer().uint(1, role).uint(2, PROTOCOL).string(3, client)).finish();
  },
  launch(id: number, l: LaunchRequest): Uint8Array {
    const m = new Writer().string(1, l.entry);
    for (const a of l.args ?? []) m.string(2, a);
    m.bool(3, !!l.replace).uint(4, l.readyTimeoutMs ?? 0);
    return new Writer().message(2, new Writer().uint(1, id).message(2, m)).finish();
  },
  status(id: number): Uint8Array {
    return new Writer().message(2, new Writer().uint(1, id).message(3, new Writer())).finish();
  },
};

function decodeStatus(b: Uint8Array): Status {
  const s: Status = { version: "", session: "", healthy: false, apps: [] };
  for (const { field, value } of fields(b)) {
    if (field === 1) s.version = text(value);
    else if (field === 2) s.session = text(value);
    else if (field === 3) s.healthy = num(value) !== 0;
    else if (field === 4) {
      const a: App = { entry: "", label: "", pid: 0, ready: false };
      for (const f of fields(sub(value))) {
        if (f.field === 1) a.entry = text(f.value);
        else if (f.field === 2) a.label = text(f.value);
        else if (f.field === 3) a.pid = num(f.value);
        else if (f.field === 4) a.ready = num(f.value) !== 0;
      }
      s.apps.push(a);
    }
  }
  return s;
}

export function decode(b: Uint8Array): ServerMessage {
  for (const { field, value } of fields(b)) {
    if (field === 1) {
      const w: Welcome = { protocol: 0, version: "", interface: 0, capabilities: [] };
      for (const f of fields(sub(value))) {
        if (f.field === 1) w.protocol = num(f.value);
        else if (f.field === 2) w.version = text(f.value);
        else if (f.field === 3) w.interface = num(f.value);
        else if (f.field === 4) {
          if (typeof f.value === "number") w.capabilities.push(f.value);
          else { for (const c of fields(packed(f.value))) w.capabilities.push(num(c.value)); }
        }
      }
      return { type: "welcome", welcome: w };
    }
    if (field === 2) {
      const r: Response = { id: 0, code: 0, message: "" };
      for (const f of fields(sub(value))) {
        if (f.field === 1) r.id = num(f.value);
        else if (f.field === 2) r.code = num(f.value);
        else if (f.field === 3) r.message = text(f.value);
        else if (f.field === 4) {
          const l = { pid: 0, ready: false };
          for (const g of fields(sub(f.value))) {
            if (g.field === 1) l.pid = num(g.value);
            else if (g.field === 2) l.ready = num(g.value) !== 0;
          }
          r.launch = l;
        } else if (f.field === 5) r.status = decodeStatus(sub(f.value));
      }
      return { type: "response", response: r };
    }
  }
  return { type: "unknown" };
}

/** A packed repeated varint field, re-tagged so `fields` reads it (field 1 for each). */
function packed(b: Uint8Array): Uint8Array {
  const out: number[] = [];
  let i = 0;
  while (i < b.length) {
    out.push(0x08);
    do { out.push(b[i]); } while (b[i++] & 0x80 && i < b.length);
  }
  return Uint8Array.from(out);
}

// ---- framing -------------------------------------------------------------------------------

export function frame(payload: Uint8Array): Uint8Array {
  if (payload.length > PAYLOAD_MAX) throw new Error(`control message of ${payload.length} bytes is too large`);
  const out = new Uint8Array(FRAME_HEADER + payload.length);
  const dv = new DataView(out.buffer);
  out[0] = FRAME_MAGIC; out[1] = FRAME_VERSION;
  dv.setUint16(2, 0, true);
  dv.setUint32(4, payload.length, true);
  out.set(payload, FRAME_HEADER);
  return out;
}

/** Joins transfers into frames; drops what is not a frame (another version, unknown flags). */
export class FrameReader {
  private buf = new Uint8Array(0);
  push(chunk: Uint8Array): Uint8Array[] {
    const joined = new Uint8Array(this.buf.length + chunk.length);
    joined.set(this.buf); joined.set(chunk, this.buf.length);
    this.buf = joined;
    const out: Uint8Array[] = [];
    for (;;) {
      if (this.buf.length >= 1 && this.buf[0] !== FRAME_MAGIC) { this.buf = new Uint8Array(0); break; }
      if (this.buf.length < FRAME_HEADER) break;
      const dv = new DataView(this.buf.buffer, this.buf.byteOffset, this.buf.byteLength);
      const n = dv.getUint32(4, true);
      if (this.buf[1] !== FRAME_VERSION || dv.getUint16(2, true) !== 0 || n > PAYLOAD_MAX) { this.buf = new Uint8Array(0); break; }
      if (this.buf.length < FRAME_HEADER + n) break;
      out.push(this.buf.slice(FRAME_HEADER, FRAME_HEADER + n));
      this.buf = this.buf.slice(FRAME_HEADER + n);
    }
    return out;
  }
}

// ---- client --------------------------------------------------------------------------------

/** One transfer out, one transfer in (`recv` resolves with whatever the next transfer brought). */
export interface Pipe {
  send(data: Uint8Array): Promise<void>;
  recv(): Promise<Uint8Array>;
  close(): Promise<void>;
}

export class LinkError extends Error {
  readonly code?: number;
  constructor(message: string, code?: number) { super(message); this.code = code; }
}

const withTimeout = <T>(p: Promise<T>, ms: number, what: string) =>
  new Promise<T>((ok, fail) => {
    const t = setTimeout(() => fail(new LinkError(what)), ms);
    p.then((v) => { clearTimeout(t); ok(v); }, (e) => { clearTimeout(t); fail(e); });
  });

export class ControlLink {
  private reader = new FrameReader();
  private queue: Uint8Array[] = [];
  private nextId = 1;
  welcome?: Welcome;

  readonly pipe: Pipe;
  constructor(pipe: Pipe) { this.pipe = pipe; }

  private async next(): Promise<ServerMessage> {
    while (!this.queue.length) this.queue.push(...this.reader.push(await this.pipe.recv()));
    return decode(this.queue.shift()!);
  }

  /** Hello → Welcome. A goggle without a session does not answer: then this times out. */
  async hello(role: number, client: string, timeoutMs = 2000): Promise<Welcome> {
    await this.pipe.send(frame(encode.hello(role, client)));
    const wait = (async () => {
      for (;;) {                              // skip a reply that was queued for an earlier client
        const m = await this.next();
        if (m.type === "welcome") return m.welcome;
      }
    })();
    this.welcome = await withTimeout(wait, timeoutMs,
      "the goggles do not answer on the control interface: are the tinkerglass mods running?");
    return this.welcome;
  }

  private async request(encodeFn: (id: number) => Uint8Array, timeoutMs: number): Promise<Response> {
    const id = this.nextId++;
    await this.pipe.send(frame(encodeFn(id)));
    const wait = (async () => {
      for (;;) {
        const m = await this.next();
        if (m.type === "response" && m.response.id === id) return m.response;
      }
    })();
    return withTimeout(wait, timeoutMs, "the goggles did not answer the request in time");
  }

  /** Start an app as a menu tap does; resolves with its pid once it reported ready. */
  async launch(l: LaunchRequest): Promise<{ pid: number; ready: boolean; code: number }> {
    const r = await this.request((id) => encode.launch(id, l), (l.readyTimeoutMs ?? 0) + 6000);
    if (r.code !== CODE.OK && r.code !== CODE.ALREADY_RUNNING) throw new LinkError(r.message || `launch failed (code ${r.code})`, r.code);
    return { pid: r.launch?.pid ?? 0, ready: r.launch?.ready ?? false, code: r.code };
  }

  async status(): Promise<Status> {
    const r = await this.request((id) => encode.status(id), 3000);
    if (r.code !== CODE.OK || !r.status) throw new LinkError(r.message || `status failed (code ${r.code})`, r.code);
    return r.status;
  }

  close() { return this.pipe.close(); }
}

// ---- WebUSB --------------------------------------------------------------------------------

export interface UsbInterface extends Pipe {
  readonly interfaceNumber: number;
  readonly packetSize: number;
}

/** Claim one tinkerglass interface (by class/subclass/protocol, never by number) of an open or
 *  closed device and make a pipe of its bulk pair. Other interfaces stay untouched (Chrome
 *  claims per interface, so the web app's ADB and another program's interfaces keep working). */
export async function openInterface(dev: USBDevice, protocol: number, what = "interface"): Promise<UsbInterface> {
  if (!dev.opened) await dev.open();
  if (!dev.configuration) await dev.selectConfiguration(1);
  const iface = dev.configuration!.interfaces.find((i) => {
    const a = i.alternates[0];
    return a && a.interfaceClass === USB_CLASS && a.interfaceSubclass === USB_SUBCLASS && a.interfaceProtocol === protocol;
  });
  if (!iface) throw new LinkError(`the goggles have no tinkerglass ${what}: they are not in the tinkerglass USB mode (start the mods at power-on)`);
  const alt = iface.alternates[0];
  const epIn = alt.endpoints.find((e) => e.direction === "in" && e.type === "bulk");
  const epOut = alt.endpoints.find((e) => e.direction === "out" && e.type === "bulk");
  if (!epIn || !epOut) throw new LinkError(`the tinkerglass ${what} has no bulk endpoint pair`);
  try {
    await dev.claimInterface(iface.interfaceNumber);
  } catch (e) {
    // ADB (an adb server) never holds it: Chrome and adb claim per interface
    throw new LinkError(`The goggles' ${what} is in use by another program; stop it, then try again:\n` +
      "- eyepiece-pc streaming to the goggles\n" +
      "- another tab or window with this app\n" +
      "- none of these: replug the goggles");
  }
  const packetSize = epOut.packetSize || 512;
  let closed = false;
  return {
    interfaceNumber: iface.interfaceNumber,
    packetSize,
    async send(data: Uint8Array) {
      const r = await dev.transferOut(epOut.endpointNumber, data as Uint8Array<ArrayBuffer>);
      if (r.status !== "ok") throw new LinkError(`USB write: ${r.status}`);
      if (data.length % packetSize === 0) await dev.transferOut(epOut.endpointNumber, new Uint8Array(0));
    },
    async recv() {
      const r = await dev.transferIn(epIn.endpointNumber, 64 * 1024);
      if (r.status !== "ok") throw new LinkError(`USB read: ${r.status}`);
      return r.data ? new Uint8Array(r.data.buffer, r.data.byteOffset, r.data.byteLength) : new Uint8Array(0);
    },
    async close() {
      if (closed) return;
      closed = true;
      try { await dev.releaseInterface(iface.interfaceNumber); } catch { /* already gone */ }
    },
  };
}

/** The control link on control 0 (the web app's) or 1, after Hello. */
export async function connectControl(dev: USBDevice, which: 0 | 1, role: number, client: string): Promise<ControlLink> {
  const pipe = await openInterface(dev, which === 0 ? USB_PROTOCOL.control0 : USB_PROTOCOL.control1, `control ${which} interface`);
  const link = new ControlLink(pipe);
  try {
    await link.hello(role, client);
  } catch (e) {
    await pipe.close();
    throw e;
  }
  return link;
}
