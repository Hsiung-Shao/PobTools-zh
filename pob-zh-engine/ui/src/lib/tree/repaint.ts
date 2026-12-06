// What the next tree frame has to draw again: everything, or only the part a hover changed.
import type { Edge } from "./model";

/** Farthest a node's own art reaches from its centre, in tree units. */
const NODE_REACH = 500;
/** Marks drawn at a fixed screen size around a node (search ring, Compare ring), in pixels. */
export const MARK_PX = 16;
/** Past this share of the canvas the partial frame is no cheaper than a whole one. */
const MOST = 0.6;

export class PaintPlan {
  private whole = true;
  private ids = new Set<number>();

  all() {
    this.whole = true;
  }
  /** Only these nodes, and the connectors between them, look different. */
  hover(ids: Iterable<number>) {
    for (const id of ids) this.ids.add(id);
  }
  /** Hands over what was asked for since the last call. */
  take(): "all" | Set<number> | null {
    const r = this.whole ? "all" : this.ids.size ? this.ids : null;
    this.whole = false;
    this.ids = new Set();
    return r;
  }
}

interface Placed {
  x: number;
  y: number;
  size: number;
  raw: { draw?: { w?: number; h?: number; ow?: number; oh?: number; ew?: number; eh?: number } };
}
export interface RegionModel {
  nodes: Map<number, Placed>;
  edges: Edge[];
}
export interface Camera {
  cx: number;
  cy: number;
  zoom: number;
  w: number;
  h: number;
  dpr: number;
}
export interface Rect {
  x: number;
  y: number;
  w: number;
  h: number;
}

export function nodeReach(n: Placed): number {
  const d = n.raw.draw;
  return Math.max(NODE_REACH, 2 * n.size, d?.w ?? 0, d?.h ?? 0, d?.ow ?? 0, d?.oh ?? 0, d?.ew ?? 0, d?.eh ?? 0);
}

/** The canvas rectangle those nodes can change, on whole device pixels; null = nothing on screen. */
export function hoverRegion(m: RegionModel, ids: Set<number>, allocated: Set<number>, cam: Camera): Rect | "all" | null {
  let x0 = Infinity;
  let y0 = Infinity;
  let x1 = -Infinity;
  let y1 = -Infinity;
  /** The box around some points, grown by `r` tree units. */
  const add = (r: number, ...pts: { x: number; y: number }[]) => {
    const xs = pts.map((p) => (p.x - cam.cx) * cam.zoom + cam.w / 2);
    const ys = pts.map((p) => (p.y - cam.cy) * cam.zoom + cam.h / 2);
    const g = r * cam.zoom + MARK_PX;
    const l = Math.min(...xs) - g;
    const t = Math.min(...ys) - g;
    const rt = Math.max(...xs) + g;
    const bt = Math.max(...ys) + g;
    if (rt < 0 || bt < 0 || l > cam.w || t > cam.h) return;
    x0 = Math.min(x0, l);
    y0 = Math.min(y0, t);
    x1 = Math.max(x1, rt);
    y1 = Math.max(y1, bt);
  };
  for (const id of ids) {
    const n = m.nodes.get(id);
    if (n) add(nodeReach(n), n);
  }
  for (const e of m.edges) {
    const ia = ids.has(e.a);
    const ib = ids.has(e.b);
    if (!(ia && (ib || allocated.has(e.b))) && !(ib && allocated.has(e.a))) continue;
    const a = m.nodes.get(e.a);
    const b = m.nodes.get(e.b);
    if (!a || !b) continue;
    // an arc is drawn the short way round: it bulges past its chord by the sagitta at most
    const half = Math.hypot(a.x - b.x, a.y - b.y) / 2;
    const bulge = e.arc ? e.arc.r - Math.sqrt(Math.max(0, e.arc.r ** 2 - half ** 2)) : 0;
    add(bulge, a, b);
  }
  if (x0 > x1) return null;
  x0 = Math.max(0, Math.floor(x0 * cam.dpr) / cam.dpr);
  y0 = Math.max(0, Math.floor(y0 * cam.dpr) / cam.dpr);
  x1 = Math.min(cam.w, Math.ceil(x1 * cam.dpr) / cam.dpr);
  y1 = Math.min(cam.h, Math.ceil(y1 * cam.dpr) / cam.dpr);
  if ((x1 - x0) * (y1 - y0) > MOST * cam.w * cam.h) return "all";
  return { x: x0, y: y0, w: x1 - x0, h: y1 - y0 };
}
