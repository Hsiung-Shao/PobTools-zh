// Tree art: the sprite sheets and single PNGs under the POB install, indexed
// by the names POB uses (bridge `tree_assets`, which reads sprites.lua's own
// coordinates). Files come straight from the live install through the
// host's pob.pobtools virtual host, so a POB update that ships new art is
// picked up on the next load with no build step.

import { api, bridge, hostUrl } from "$lib/bridge";

export interface SpriteRect {
  file: string;
  x: number;
  y: number;
  w: number;
  h: number;
  /** The art's own size when the cell was stored downscaled (large PoE2 plates). */
  ow?: number;
  oh?: number;
}

export interface SpriteManifest {
  version: string;
  assets: Record<string, SpriteRect>;
  /** Grey ("Inactive") variants of the icon sheets. */
  disabled: Record<string, SpriteRect>;
  sheets: Record<string, { w: number; h: number }>;
  missingSheets: string[];
  /** Standalone images PassiveTreeView loads by path (jewel radius rings), by its field name. */
  images?: Record<string, string>;
}

/** POB draws every tree sprite at its sheet size × 1.33 tree units. */
export const ART_SCALE = 1.33;

/** A baked node (see Sprites.drawNode): its cell on a page, and its half extents in tree units. */
interface BakedCell {
  page: BakePage;
  x: number;
  y: number;
  w: number;
  h: number;
  hw: number;
  hh: number;
}
interface BakePage {
  canvas: HTMLCanvasElement;
  ctx: CanvasRenderingContext2D;
  /** What to draw from: the canvas while cells are being added, a bitmap of it once they stop. */
  art: CanvasImageSource;
  timer: number;
  /** Where the next cell goes: rows of cells, left to right. */
  x: number;
  y: number;
  h: number;
}
const PAGE = 2048;

/**
 * How far art `from` pixels wide can be halved and still have twice the `to` pixels it
 * covers. Zoomed out, full size cells spread over so many pages that the tree stutters.
 */
function levelFor(from: number, to: number): number {
  const ratio = from / to;
  return ratio >= 8 ? 2 : ratio >= 4 ? 1 : 0;
}

export class Sprites {
  private baked = new Map<string, BakedCell>();
  /** The page being filled, by level: cells of one zoom stay together, so a frame switches page least. */
  private pages: BakePage[] = [];
  private disc: ImageBitmap | null = null;
  private discAsked = false;
  private tiled: { key: string; canvas: HTMLCanvasElement } | null = null;
  private images = new Map<string, { art: CanvasImageSource | null }>();

  constructor(
    readonly manifest: SpriteManifest,
    private repaint: () => void,
  ) {}

  // PassiveTreeView:LessLuminance, as art: hundreds of arc fills a frame stutter
  private makeDisc() {
    this.discAsked = true;
    const c = document.createElement("canvas");
    c.width = c.height = 128;
    const x = c.getContext("2d");
    if (!x) return;
    x.arc(64, 64, 64, 0, Math.PI * 2);
    x.fillStyle = "rgba(0,0,0,0.45)";
    x.fill();
    createImageBitmap(c).then((b) => (this.disc = b)).catch(() => {});
  }

  /** Darkens unallocated art. */
  dim(ctx: CanvasRenderingContext2D, x: number, y: number, r: number) {
    if (!this.discAsked) this.makeDisc();
    if (this.disc) {
      ctx.drawImage(this.disc, x - r, y - r, r * 2, r * 2);
      return;
    }
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2);
    ctx.fillStyle = "rgba(0,0,0,0.45)";
    ctx.fill();
  }

  private static forget: unknown;
  private static last: { version: string; sprites: Sprites } | null = null;

  static async load(version: string, repaint: () => void): Promise<Sprites> {
    // the tree's view is rebuilt on every visit; decoding the sheets again froze the first frame
    Sprites.forget ??= bridge.on("hello", () => (Sprites.last = null)); // a restarted engine may be another POB
    const kept = Sprites.last;
    if (kept?.version === version) {
      kept.sprites.repaint = repaint;
      return kept.sprites;
    }
    Sprites.last = null;
    const sprites = new Sprites(await api.treeAssets(version), repaint);
    if (!sprites.manifest.missingSheets.length) Sprites.last = { version, sprites };
    return sprites;
  }

  static url(file: string): string {
    // "cache:" = decoded by the engine into PobTools\cache (PoE2's DDS arrays)
    const enc = (p: string) => p.split("/").map(encodeURIComponent).join("/");
    if (file.startsWith("cache:")) return hostUrl("cache", enc(file.slice(6)));
    return hostUrl("pob", enc(file));
  }

  has(name: string): boolean {
    return name in this.manifest.assets;
  }

  rect(name: string, grey = false): SpriteRect | undefined {
    if (grey) return this.manifest.disabled[name] ?? this.manifest.assets[name];
    return this.manifest.assets[name];
  }

  private image(file: string): CanvasImageSource | null {
    let slot = this.images.get(file);
    if (!slot) {
      const img = new Image();
      slot = { art: null };
      this.images.set(file, slot);
      img.onload = () => {
        // A bitmap, not the <img>: Chromium re-decodes and rescales an <img> for every
        // new draw size, which is what made zooming the tree stutter.
        createImageBitmap(img)
          .then((bmp) => (slot!.art = bmp))
          .catch(() => (slot!.art = img))
          .finally(() => this.repaint());
      };
      img.onerror = () => {
        if (Sprites.last?.sprites === this) Sprites.last = null; // the next visit tries again
      };
      img.src = Sprites.url(file);
    }
    return slot.art;
  }

  warm(...names: string[]) {
    for (const n of names) {
      const r = this.rect(n);
      if (r) this.image(r.file);
    }
  }

  /** Draws `name` centred at (x, y) with half extents hw/hh in screen pixels. */
  draw(ctx: CanvasRenderingContext2D, name: string, x: number, y: number, hw: number, hh: number, grey = false): boolean {
    const r = this.rect(name, grey);
    if (!r) return false;
    const img = this.image(r.file);
    if (!img) return false;
    const level = levelFor(r.w, hw * 2 * (ctx.getTransform().a || 1));
    const c = level ? this.shrunk(name, r, img, grey, level) : null;
    if (c) ctx.drawImage(c.page.art, c.x, c.y, c.w, c.h, x - hw, y - hh, hw * 2, hh * 2);
    else ctx.drawImage(img, r.x, r.y, r.w, r.h, x - hw, y - hh, hw * 2, hh * 2);
    return true;
  }

  /** `name` at a half or a quarter of its size, on a baked page; null when it does not fit one. */
  private shrunk(name: string, r: SpriteRect, img: CanvasImageSource, grey: boolean, level: number): BakedCell | null {
    const key = `${name}|${grey ? 1 : 0}|${level}`;
    let c = this.baked.get(key);
    if (c) return c;
    const w = Math.ceil(r.w / 2 ** level);
    const h = Math.ceil(r.h / 2 ** level);
    const cell = this.cell(w, h, level);
    if (!cell) return null;
    const p = cell.page.ctx;
    const alpha = p.globalAlpha; // bake() may be half way through a node on this page
    p.globalAlpha = 1;
    p.drawImage(img, r.x, r.y, r.w, r.h, cell.x, cell.y, w, h);
    p.globalAlpha = alpha;
    this.baked.set(key, (c = { ...cell, hw: 0, hh: 0 }));
    return c;
  }

  /** Draws `name` at POB's DrawAsset size: the art's pixels × `scale` (PoE1 1.33, PoE2 scaleImage) × zoom. */
  drawArt(ctx: CanvasRenderingContext2D, name: string, x: number, y: number, zoom: number, mirrored = false, scale = ART_SCALE): boolean {
    const r = this.rect(name);
    if (!r) return false;
    const hw = (r.ow ?? r.w) * scale * zoom;
    const hh = (r.oh ?? r.h) * scale * zoom;
    if (!mirrored) return this.draw(ctx, name, x, y, hw, hh);
    // Half image: the top half as-is, the bottom half flipped (PoB's isHalf).
    const ok = this.draw(ctx, name, x, y - hh, hw, hh);
    ctx.save();
    ctx.translate(x, y + hh);
    ctx.scale(1, -1);
    this.draw(ctx, name, 0, 0, hw, hh);
    ctx.restore();
    return ok;
  }

  /**
   * Draws one of the standalone images (manifest.images) centred at (x, y)
   * as a `half`×2 square, rotated by `angle` radians — PassiveTreeView's
   * DrawImageRotated for the jewel radius rings.
   */
  drawImage(ctx: CanvasRenderingContext2D, key: string, x: number, y: number, half: number, angle = 0, alpha = 1): boolean {
    const file = this.manifest.images?.[key];
    if (!file) return false;
    const img = this.image(file);
    if (!img) return false;
    ctx.save();
    ctx.translate(x, y);
    if (angle) ctx.rotate(angle);
    ctx.globalAlpha = alpha;
    ctx.drawImage(img, -half, -half, half * 2, half * 2);
    ctx.restore();
    return true;
  }

  /**
   * Covers w×h with `name` repeated every `step` pixels, one drawImage per
   * tile. Not a CanvasPattern: filling with one during a window resize takes
   * WebView2's renderer down after a hundred or so steps.
   */
  cover(ctx: CanvasRenderingContext2D, name: string, w: number, h: number, step: number): boolean {
    const r = this.rect(name);
    if (!r) return false;
    const img = this.image(r.file);
    if (!img) return false;
    // Baked once per size: a tile per 96 px is some two hundred draws every frame.
    // The host's device pixel ratio is the context's own scale.
    const k = ctx.getTransform().a || 1;
    const key = `${name}:${w}:${h}:${step}:${k}`;
    if (this.tiled?.key !== key) {
      const canvas = document.createElement("canvas");
      canvas.width = Math.max(1, Math.floor(w * k));
      canvas.height = Math.max(1, Math.floor(h * k));
      const t = canvas.getContext("2d");
      if (!t) return false;
      t.scale(k, k);
      for (let y = 0; y < h; y += step) for (let x = 0; x < w; x += step) t.drawImage(img, r.x, r.y, r.w, r.h, x, y, step, step);
      this.tiled = { key, canvas };
    }
    ctx.drawImage(this.tiled.canvas, 0, 0, this.tiled.canvas.width / k, this.tiled.canvas.height / k);
    return true;
  }

  /**
   * An unallocated node as one draw: icon, optional dimming disc, frame, baked into a
   * shared page at the art's own resolution. Half extents are in tree units. False when
   * the art is not loaded yet or does not fit a page; the caller then draws the pieces.
   */
  drawNode(ctx: CanvasRenderingContext2D, x: number, y: number, zoom: number, icon: string, grey: boolean, iw: number, ih: number, dim: boolean, frame: string, fw: number, fh: number): boolean {
    const rf = this.rect(frame);
    const level = rf ? levelFor(rf.w, 2 * fw * zoom * (ctx.getTransform().a || 1)) : 0;
    const alpha = ctx.globalAlpha;
    const key = `${icon}|${frame}|${iw}|${ih}|${fw}|${fh}|${grey ? 1 : 0}${dim ? 1 : 0}${level}|${alpha}`;
    let c = this.baked.get(key);
    if (!c) {
      const made = this.bake(icon, grey, iw, ih, dim, frame, fw, fh, level, alpha);
      if (!made) return false;
      this.baked.set(key, (c = made));
    }
    // each piece was baked with the alpha, which gives the same pixels as drawing them one by one
    ctx.globalAlpha = 1;
    ctx.drawImage(c.page.art, c.x, c.y, c.w, c.h, x - c.hw * zoom, y - c.hh * zoom, c.hw * zoom * 2, c.hh * zoom * 2);
    ctx.globalAlpha = alpha;
    return true;
  }

  /** Room for a w×h cell on the page its level is filling; null when too large for one. */
  private cell(w: number, h: number, level: number): Omit<BakedCell, "hw" | "hh"> | null {
    if (!(w > 0 && h > 0) || w > 512 || h > 512) return null;
    let page: BakePage | undefined = this.pages[level];
    if (page && page.x + w + 2 > PAGE) {
      page.x = 0;
      page.y += page.h + 2;
      page.h = 0;
    }
    if (!page || page.y + h + 2 > PAGE) {
      const canvas = document.createElement("canvas");
      canvas.width = canvas.height = PAGE;
      const pc = canvas.getContext("2d");
      if (!pc) return null;
      page = this.pages[level] = { canvas, ctx: pc, art: canvas, timer: 0, x: 0, y: 0, h: 0 };
    }
    const filling = page;
    filling.art = filling.canvas;
    clearTimeout(filling.timer);
    const id = (filling.timer = window.setTimeout(() => {
      createImageBitmap(filling.canvas)
        .then((b) => {
          if (filling.timer !== id) return; // a cell was added while it was being copied
          filling.art = b;
          this.repaint();
        })
        .catch(() => {});
    }, 150));
    const c = { page: filling, x: filling.x + 1, y: filling.y + 1, w, h };
    filling.x += w + 2;
    filling.h = Math.max(filling.h, h);
    return c;
  }

  private bake(icon: string, grey: boolean, iw: number, ih: number, dim: boolean, frame: string, fw: number, fh: number, level: number, alpha: number): BakedCell | null {
    const ri = this.rect(icon, grey);
    const rf = this.rect(frame);
    if (!ri || !rf || !this.image(ri.file) || !this.image(rf.file)) return null;
    const k = Math.max(ri.w / (2 * iw), rf.w / (2 * fw)) / 2 ** level;
    const hw = Math.max(iw, fw);
    const hh = Math.max(ih, fh);
    const w = Math.ceil(hw * 2 * k);
    const h = Math.ceil(hh * 2 * k);
    const cell = this.cell(w, h, level);
    if (!cell) return null;
    const p = cell.page.ctx;
    const px = cell.x + w / 2;
    const py = cell.y + h / 2;
    const kx = w / (2 * hw);
    const ky = h / (2 * hh);
    p.globalAlpha = alpha;
    this.draw(p, icon, px, py, iw * kx, ih * ky, grey);
    if (dim) this.dim(p, px, py, iw * kx);
    this.draw(p, frame, px, py, fw * kx, fh * ky);
    return { ...cell, hw, hh };
  }
}
