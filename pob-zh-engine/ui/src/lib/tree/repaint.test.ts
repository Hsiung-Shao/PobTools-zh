import { describe, expect, it } from "vitest";
import { PaintPlan, hoverRegion } from "./repaint";

type N = { x: number; y: number; size: number; kind: string; raw: { draw?: any } };
const node = (x: number, y: number, size = 50, draw?: any): N => ({ x, y, size, kind: "normal", raw: draw ? { draw } : {} });
const mk = (nodes: Record<number, N>, edges: any[] = []) => ({
  nodes: new Map<number, N>(Object.entries(nodes).map(([k, v]) => [Number(k), v])),
  edges,
});
const edge = (a: number, b: number, arc: any = null) => ({ a, b, asc: null, arc });
const cam = (o: Partial<{ cx: number; cy: number; zoom: number; w: number; h: number; dpr: number }> = {}) => ({
  cx: 0, cy: 0, zoom: 0.5, w: 2000, h: 2000, dpr: 1, ...o,
});
type R = { x: number; y: number; w: number; h: number };
const region = (m: any, ids: number[], alloc: number[], c: any) => {
  const r = hoverRegion(m, new Set(ids), new Set(alloc), c);
  expect(r).not.toBe("all");
  expect(r).not.toBeNull();
  return r as R;
};
const E = 1e-6;
const covers = (r: R, l: number, t: number, rt: number, b: number) => {
  expect(r.x).toBeLessThanOrEqual(l + E);
  expect(r.y).toBeLessThanOrEqual(t + E);
  expect(r.x + r.w).toBeGreaterThanOrEqual(rt - E);
  expect(r.y + r.h).toBeGreaterThanOrEqual(b - E);
};

describe("PaintPlan", () => {
  it("剛建立第一次 take 回 all,之後回 null", () => {
    const p = new PaintPlan();
    expect(p.take()).toBe("all");
    expect(p.take()).toBeNull();
  });
  it("hover 多次呼叫累積成聯集,取走後清空", () => {
    const p = new PaintPlan();
    p.take();
    p.hover([1, 2]);
    p.hover([2, 3]);
    expect(p.take()).toEqual(new Set([1, 2, 3]));
    expect(p.take()).toBeNull();
  });
  it("all 與 hover 並存回 all,且 hover 一併清掉", () => {
    const p = new PaintPlan();
    p.take();
    p.hover([1]);
    p.all();
    expect(p.take()).toBe("all");
    expect(p.take()).toBeNull();
  });
  it("先 all 後 hover 同樣回 all 且不殘留 hover", () => {
    const p = new PaintPlan();
    p.take();
    p.all();
    p.hover([5]);
    expect(p.take()).toBe("all");
    expect(p.take()).toBeNull();
  });
  it("hover 空集合等於沒要求", () => {
    const p = new PaintPlan();
    p.take();
    p.hover([]);
    expect(p.take()).toBeNull();
  });
  it("take 後再 all 仍回 all", () => {
    const p = new PaintPlan();
    p.take();
    p.all();
    expect(p.take()).toBe("all");
  });
  it("連續滑過 20 個節點從不回 all", () => {
    const p = new PaintPlan();
    p.take();
    let prev = 0;
    for (let i = 1; i <= 20; i++) {
      p.hover([prev, i]);
      const t = p.take();
      expect(t).not.toBe("all");
      expect(t).toEqual(new Set([prev, i]));
      prev = i;
    }
  });
  it("配點/縮放/主題/素材載入/視窗大小各以 all 要求,每次都回 all", () => {
    const p = new PaintPlan();
    p.take();
    for (const _reason of ["配點", "縮放", "主題", "素材載入", "視窗大小"]) {
      p.all();
      expect(p.take()).toBe("all");
    }
  });
});

describe("hoverRegion 範圍", () => {
  it("包住節點中心 ±(500*zoom+16)", () => {
    const m = mk({ 1: node(123.7, -81.3) });
    const c = cam({ zoom: 0.5 });
    const r = region(m, [1], [], c);
    const sx = (123.7 - c.cx) * c.zoom + c.w / 2;
    const sy = (-81.3 - c.cy) * c.zoom + c.h / 2;
    const d = 500 * c.zoom + 16;
    covers(r, sx - d, sy - d, sx + d, sy + d);
  });
  it("draw 尺寸大於 500 時以 draw 為準", () => {
    const m = mk({ 1: node(0, 0, 50, { w: 900, h: 900, ow: 900, oh: 900, ew: 900, eh: 900 }) });
    const c = cam({ zoom: 0.5 });
    const d = 900 * c.zoom + 16;
    covers(region(m, [1], [], c), 1000 - d, 1000 - d, 1000 + d, 1000 + d);
  });
  it("2*size 大於 500 時以 2*size 為準", () => {
    const m = mk({ 1: node(0, 0, 400) });
    const c = cam({ zoom: 0.5 });
    const d = 800 * c.zoom + 16;
    covers(region(m, [1], [], c), 1000 - d, 1000 - d, 1000 + d, 1000 + d);
  });
  it("節點靠近畫布角落時區域夾在畫布內", () => {
    const m = mk({ 1: node(-980 / 0.5, -990 / 0.5) }); // 螢幕 (20,10)
    const r = region(m, [1], [], cam());
    expect(r.x).toBeGreaterThanOrEqual(0);
    expect(r.y).toBeGreaterThanOrEqual(0);
    expect(r.x + r.w).toBeLessThanOrEqual(2000 + E);
    expect(r.y + r.h).toBeLessThanOrEqual(2000 + E);
    // 夾住後仍要包到節點中心
    covers(r, 20, 10, 20, 10);
  });
  it("多個節點時區域包住每一個", () => {
    const m = mk({ 1: node(-2000, -1500), 2: node(1800, 1200) });
    const c = cam({ zoom: 0.25 });
    const r = region(m, [1, 2], [], c);
    const d = 500 * c.zoom + 16;
    for (const [x, y] of [[-2000, -1500], [1800, 1200]]) {
      const sx = x * c.zoom + 1000;
      const sy = y * c.zoom + 1000;
      covers(r, sx - d, sy - d, sx + d, sy + d);
    }
  });
});

describe("hoverRegion 連線", () => {
  // 兩端 (-3000,0)、(3000,0),圓心 (0,-4000) 半徑 5000:短弧往下凸到世界 y=1000
  const arc = { cx: 0, cy: -4000, r: 5000 };
  const nodes = { 1: node(-3000, 0), 2: node(3000, 0) };
  const c = cam({ zoom: 0.1 });

  it("兩端都在 ids 的弧線走短邊整條包進區域", () => {
    const r = region(mk(nodes, [edge(1, 2, arc)]), [1, 2], [], c);
    covers(r, 700, 934, 1300, 1100); // 弧底在螢幕 y=1100
    expect(r.y).toBeGreaterThan(500); // 走長邊會頂到 y=100
  });
  it("一端在 ids 另一端已配點的連線包進區域", () => {
    const r = region(mk(nodes, [edge(1, 2, arc)]), [1], [2], c);
    covers(r, 700, 934, 1300, 1100);
  });
  it("直線連線(無弧)兩端點都包進區域", () => {
    const r = region(mk(nodes, [edge(1, 2)]), [1], [2], c);
    covers(r, 700, 1000, 1300, 1000);
  });
  it("一端在 ids 另一端未配點的連線不擴大區域", () => {
    const base = region(mk(nodes), [1], [], c);
    const r = region(mk(nodes, [edge(1, 2, arc)]), [1], [], c);
    expect(r).toEqual(base);
    expect(r.x + r.w).toBeLessThan(1300);
  });
  it("兩端都不在 ids 的連線不影響區域", () => {
    const m0 = mk({ ...nodes, 3: node(0, 0), 4: node(2000, 2000) });
    const base = region(m0, [1], [3, 4], c);
    const m1 = mk({ ...nodes, 3: node(0, 0), 4: node(2000, 2000) }, [edge(3, 4), edge(2, 3, arc)]);
    expect(region(m1, [1], [2, 3, 4], c)).toEqual(base);
  });
});

describe("hoverRegion 像素對齊與回傳", () => {
  it("x,y,w,h 乘 dpr 後為整數(dpr 1.5,座標帶小數)", () => {
    const c = cam({ zoom: 0.37, w: 1000, h: 800, dpr: 1.5 });
    const m = mk({ 1: node(41.3, -77.9), 2: node(-120.1, 33.3) });
    const r = region(m, [1, 2], [], c);
    for (const v of [r.x, r.y, r.w, r.h]) {
      const p = v * c.dpr;
      expect(Math.abs(p - Math.round(p))).toBeLessThan(E);
    }
  });
  it("貼邊夾住時乘 dpr 仍為整數(dpr 1.25)", () => {
    const c = cam({ zoom: 0.5, w: 2000, h: 2000, dpr: 1.25 });
    const m = mk({ 1: node(-1999, 1999) });
    const r = region(m, [1], [], c);
    for (const v of [r.x, r.y, r.w, r.h]) {
      const p = v * c.dpr;
      expect(Math.abs(p - Math.round(p))).toBeLessThan(E);
    }
  });
  it("ids 為空回 null", () => {
    expect(hoverRegion(mk({ 1: node(0, 0) }), new Set(), new Set(), cam())).toBeNull();
  });
  it("節點不存在回 null", () => {
    expect(hoverRegion(mk({ 1: node(0, 0) }), new Set([99]), new Set(), cam())).toBeNull();
  });
  it("節點完全在畫面外回 null", () => {
    expect(hoverRegion(mk({ 1: node(1e6, 1e6) }), new Set([1]), new Set(), cam())).toBeNull();
  });
  it("區域面積超過畫布 60% 回 all", () => {
    const c = cam({ zoom: 2, w: 1000, h: 1000 });
    expect(hoverRegion(mk({ 1: node(0, 0) }), new Set([1]), new Set(), c)).toBe("all");
  });
  it("區域遠小於畫布 60% 時回矩形不回 all", () => {
    const r = hoverRegion(mk({ 1: node(0, 0) }), new Set([1]), new Set(), cam());
    expect(typeof r).toBe("object");
    expect(r).not.toBeNull();
  });
});
