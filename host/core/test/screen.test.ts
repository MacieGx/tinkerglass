import assert from "node:assert/strict";
import { test } from "node:test";
import { compositePanel, downscale, parsePanelLayout, parseRegcfg, planeRanges, type PanelLayout } from "../src/screen.ts";

// /proc/display/regcfg and /proc/display/plane as the goggles print them in the 720p mode with
// the front cameras live (trimmed; addresses are in 16-byte units)
const REG = (vop0: Record<string, string> = {}) => {
  const r: Record<string, string> = {
    frame_fmt0_vactive: "720", frame_fmt0_hactive: "1280",
    video_fmt_fmt: "29", video_res_vsize: "720", video_res_hsize: "1280",
    video_rd_y_y_addr_addr: "36807168", video_rd_u_u_addr_addr: "36887808",
    video_y_stride_stride: "1792", video_uv_stride_stride: "1792",
    video_crop_en: "1", video_crop_voffset: "0", video_crop_hoffset: "0", video_crop_size_v: "720", video_crop_size_h: "1132",
    video_y2r_0_reg_csc_matrix0: "1192", video_y2r_0_reg_csc_matrix1: "0", video_y2r_0_reg_csc_matrix2: "1836",
    video_y2r_0_reg_csc_matrix3: "1192", video_y2r_0_reg_csc_matrix4: "7974", video_y2r_0_reg_csc_matrix5: "7646",
    video_y2r_0_reg_csc_matrix6: "1192", video_y2r_0_reg_csc_matrix7: "2163", video_y2r_0_reg_csc_matrix8: "0",
    video_y2r_0_reg_csc_offs_in0: "256", video_y2r_0_reg_csc_offs_in1: "2048",
    gfx_fmt_fmt: "[ 6,6]", gfx_res_vsize: "[ 720,1080]", gfx_res_hsize: "[ 1280,1920]",
    gfx_rd_y_y_addr_addr: "[ 50947328,48323840]", gfx_y_stride_stride: "[ 5120,7680]",
    gfx_crop_en: "[ 1,0]", gfx_crop_voffset: "[ 0,0]", gfx_crop_hoffset: "[ 0,0]", gfx_crop_size_v: "[ 720,0]", gfx_crop_size_h: "[ 1280,0]",
    gfx_offset_voffset: "[ 0,0]", gfx_offset_hoffset: "[ 0,0]", gfx_alg_global_alpha_en: "[ 0,0]", gfx_alg_alpha: "[ 255,255]", gfx_alg_alg_sel: "[ 0,0]",
    video_offset_voffset: "0", video_offset_hoffset: "0", video_alg_global_alpha_en: "1", video_alg_alpha: "255", video_alg_alg_sel: "0",
    video_alg_dm_en: "0", peaking_ctrl_en: "0", zebra_ctrl_en: "0", fcolor_ctrl_en: "0", clip_dp_ctrl_en: "0",
    ...vop0,
  };
  const body = Object.entries(r).map(([k, v]) => `\t\t"${k}" : ${v} ,`).join("\n");
  return `================vop_id: 0===============\n{\n\t"lcdc" : {\n${body}\n\t\t"clip_gamma" : : { 0 0 0 }\n\t}\n}\n` +
    `================vop_id: 1===============\n{\n\t"lcdc" : {\n\t\t"frame_fmt0_hactive" : 640 ,\n\t}\n}\n`;
};
const PLANE = `VOP 0 - vop_lcdc0:
\tplane 4 - video:
\t\tstatus   : user enabled, actually enabled, src: offline
\t\tframe    : res: 1280x720, fmt: yuv420sp-8, idx: 32427, phy: 0x23554000
\t\tblending : pos: 0-0, order: 0, alpha: 255, alg: 0
\tplane 5 - gfx0:
\t\tstatus   : user enabled, actually enabled, src: offline
\t\tframe    : res: 1280x720, fmt: argb8888, idx: 0, phy: 0x30965000
\t\tblending : pos: 0-0, order: 1, alpha: pixel, alg: 0
\tplane 6 - gfx1:
\t\tstatus   : user disabled, actually disabled, src: offline
\t\tframe    : no input frame
\tplane 7 - wrb:
\t\tstatus   : user disabled, actually disabled, src: offline
\t\tframe    : no input frame
VOP 1 - vop_lcdc1:
\tplane 4 - video:
\t\tstatus   : user enabled, actually enabled, src: offline
`;

test("regcfg: one VOP's scalars and arrays, malformed lines skipped", () => {
  const r = parseRegcfg(REG(), 0);
  assert.deepEqual(r.get("video_y_stride_stride"), [1792]);
  assert.deepEqual(r.get("gfx_y_stride_stride"), [5120, 7680]);
  assert.equal(r.has("clip_gamma"), false);
  assert.deepEqual(parseRegcfg(REG(), 1).get("frame_fmt0_hactive"), [640]);
});

test("panel layout: from the registers, enabled planes bottom first", () => {
  const l = parsePanelLayout(REG(), PLANE);
  assert.deepEqual([l.w, l.h, l.notes], [1280, 720, []]);
  const [v, g] = l.planes;
  assert.deepEqual([v.id, v.fmt, v.y, v.uv, v.stride, v.alpha, v.crop], [4, "nv12", 0x231a2000, 0x231a2000 + 1792 * 720, 1792, 255, { x: 0, y: 0, w: 1132, h: 720 }]);
  assert.deepEqual([g.id, g.fmt, g.y, g.stride, g.alpha], [5, "bgra", 0x30965000, 5120, "pixel"]);
  assert.deepEqual(planeRanges(v), [{ addr: v.y, len: 1792 * 720 }, { addr: v.uv, len: 1792 * 360 }]);
  assert.deepEqual(l.csc, { m: [1192, 0, 1836, 1192, -218, -546, 1192, 2163, 0], y0: 16, c0: 128 });
});

test("panel layout: effects the blend lacks are noted", () => {
  const l = parsePanelLayout(REG({ zebra_ctrl_en: "1", video_alg_dm_en: "1" }), PLANE);
  assert.deepEqual(l.notes, ["dimming is on in the display and not drawn", "zebra is on in the display and not drawn"]);
});

test("panel layout: no frame size is an error", () => {
  assert.throws(() => parsePanelLayout("nothing", PLANE), /frame size/);
});

test("composite: strided NV12 under straight-alpha UI, outside the crop black", () => {
  const W = 4, H = 2, S = 8;   // video stride wider than the picture, as on the goggles
  const layout: PanelLayout = {
    w: W, h: H, notes: [], csc: { m: [1192, 0, 1836, 1192, -218, -546, 1192, 2163, 0], y0: 16, c0: 128 },
    planes: [
      { id: 4, name: "video", fmt: "nv12", w: 4, h: 2, y: 0, stride: S, uv: 0, uvStride: S, crop: { x: 0, y: 0, w: 2, h: 2 }, pos: { x: 0, y: 0 }, order: 0, alpha: 255 },
      { id: 5, name: "gfx0", fmt: "bgra", w: W, h: H, y: 0, stride: W * 4, crop: { x: 0, y: 0, w: W, h: H }, pos: { x: 0, y: 0 }, order: 1, alpha: "pixel" },
    ],
  };
  const yb = new Uint8Array(S * 2).fill(7);   // junk past the picture
  yb.fill(235, 0, 4); yb.fill(235, S, S + 4);
  const uvb = new Uint8Array(S).fill(128);
  const ui = new Uint8Array(W * H * 4);
  ui.set([0, 0, 128, 128], 4);                // pixel (1,0): red 128 at half alpha
  const out = compositePanel(layout, [[yb, uvb], [ui]]);
  assert.deepEqual([...out.subarray(0, 4)], [255, 255, 255, 255]);
  assert.deepEqual([...out.subarray(4, 8)], [191, 127, 127, 255]);
  assert.deepEqual([...out.subarray(8, 12)], [0, 0, 0, 255]);
  assert.deepEqual([...out.subarray(W * 4, W * 4 + 4)], [255, 255, 255, 255]);   // row 1 found via the stride
});

test("downscale: box filter", () => {
  const d = downscale(2, 2, new Uint8Array([0, 0, 0, 255, 100, 100, 100, 255, 200, 200, 200, 255, 100, 100, 100, 255]), 2);
  assert.deepEqual([d.w, d.h, ...d.rgba], [1, 1, 100, 100, 100, 255]);
});
