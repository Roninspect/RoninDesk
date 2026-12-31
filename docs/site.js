// The app's own moving background (remote/app/src/dither.blood), for the web:
// flat inks traded square by square after an ordered 4 x 4 pattern. Grey until
// someone presses Connect, then colour spreads out from the button.
(() => {
  const BAYER = [0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5];
  const abgr = c => (0xff000000 | ((c & 255) << 16) | (c & 0xff00) | (c >> 16)) >>> 0;
  const [INK, PAPER] = [0x05070d, 0xeaf6f6].map(abgr);
  const BANDS = [0x05070d, 0x22c1f1, 0x0b61cd, 0x05070d, 0xe93471, 0x05070d, 0x05070d].map(abgr);
  const GREYS = [0x05070d, 0x46525e, 0x202831, 0x05070d, 0x323c46, 0x05070d, 0x05070d].map(abgr);
  const still = matchMedia('(prefers-reduced-motion: reduce)');
  const toward = (a, b, s) => b > a ? Math.min(b, a + s) : Math.max(b, a - s);
  const noise = (c, r, b) => { const n = (c * 7349 + r * 9151 + b * 6271) % 65521; return (Math.floor(n * n / 97) + n * 31) % 1000; };
  let live = false;

  class Wave {
    constructor(canvas, slant) {
      this.canvas = canvas; this.ctx = canvas.getContext('2d'); this.slant = slant;
      Object.assign(this, { t: 5, x: 0, y: 0, stir: 0, glow: 0, ring: 99, rx: 0, ry: 0, hx: 0, hy: 0, clear: [] });
    }
    size(cols, rows) {
      if (cols === this.cols && rows === this.rows) return;
      this.cols = this.canvas.width = cols; this.rows = this.canvas.height = rows;
      this.img = this.ctx.createImageData(cols, rows); this.px = new Uint32Array(this.img.data.buffer);
    }
    step(dt, mouse) {
      if (!still.matches) this.t += dt;
      this.ring += dt;
      this.glow = still.matches ? +live : toward(this.glow, +live, dt * .9);
      if (mouse && !still.matches) {
        const k = this.stir < .02 ? 1 : Math.min(1, dt * 11);
        this.x += (mouse[0] - this.x) * k; this.y += (mouse[1] - this.y) * k;
        this.stir = toward(this.stir, 1, dt * 4);
      } else this.stir = toward(this.stir, 0, dt * 1.6);
    }
    paint() {
      const { cols, rows, t, px, clear, stir, ring } = this, reach = Math.hypot(cols, rows) + 16;
      for (let y = 0, i = 0; y < rows; y++) for (let x = 0; x < cols; x++, i++) {
        const level = BAYER[(y & 3) * 4 + (x & 3)] / 16;
        let calm = 0;
        for (const c of clear) {
          const d = Math.hypot(Math.max(c[0] - x, 0, x - c[2]), Math.max(c[1] - y, 0, y - c[3]));
          calm = Math.max(calm, 1 - Math.min(1, d / c[4]));
        }
        if (calm > level + .03) { px[i] = INK; continue; }
        let p = (y + x * this.slant + 4 * Math.sin(x * .09 + t * .55) + 2.2 * Math.sin(x * .2 - t * .8 + y * .06)) / 5.4 - t * .16;
        if (stir > 0) {
          const d = Math.hypot(x - this.x, y - this.y);
          if (d < 26) {
            if (d < 7 && noise(x, y, Math.floor(t * 9)) < stir * 130 * (1 - d / 7)) { px[i] = PAPER; continue; }
            p += stir * (1.5 * Math.exp(-d * d / 55) + .3 * Math.sin(d * .9 - t * 7) * Math.exp(-d * .13));
          }
        }
        if (ring < 2.2) {
          const off = (Math.hypot(x - this.rx, y - this.ry) - ring * 40) / 3.2;
          if (off < 3 && off > -3) p += 1.6 * Math.exp(-off * off - ring * 1.1);
        }
        const up = p + 7000, band = Math.floor(up), part = up - band;
        const pick = (part - .28) / .72 > level + .03 ? (band + 1) % 7 : band % 7;
        px[i] = (this.glow > 0 && Math.hypot(x - this.hx, y - this.hy) + level * 14 < this.glow * reach ? BANDS : GREYS)[pick];
      }
      this.ctx.putImageData(this.img, 0, 0);
    }
  }

  const $ = s => document.querySelector(s);
  const button = $('#connect'), skyEl = $('#sky'), appEl = $('#mini');
  const sky = new Wave(skyEl, .1), mini = new Wave(appEl, .24);
  const calm = [...document.querySelectorAll('[data-calm]')], solid = [...document.querySelectorAll('[data-solid]')];
  let mouse = null, last = 0, cell = 14;
  mini.size(53, 80); mini.clear = [[-9, -9, 31, 20, 9]];

  // Where a point on the page falls, counted in squares.
  const inSky = (x, y) => [x / cell, y / cell];
  const inMini = (x, y) => { const r = appEl.getBoundingClientRect(); return [(x - r.left) / r.width * 53, (y - r.top) / r.height * 80]; };
  const over = (r, x, y) => x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;

  function frame(now) {
    requestAnimationFrame(frame);
    if (now - last < 40) return;
    const dt = Math.min((now - last) / 1000, .1); last = now;
    const w = skyEl.clientWidth, h = skyEl.clientHeight;
    cell = w < 700 ? 10 : 14;
    sky.size(Math.ceil(w / cell), Math.ceil(h / cell));
    skyEl.style.width = sky.cols * cell + 'px'; skyEl.style.height = sky.rows * cell + 'px';
    const boxes = solid.map(e => e.getBoundingClientRect()), seen = innerHeight;
    // Nothing of the background shows: no need to draw it.
    const hidden = boxes.some(r => r.top <= 0 && r.bottom >= seen);
    const box = appEl.getBoundingClientRect(), on = box.bottom > 0 && box.top < seen;
    const inside = mouse && on && over(box, ...mouse);
    sky.step(dt, mouse && !inside ? inSky(...mouse) : null);
    mini.step(dt, inside ? inMini(...mouse) : null);
    if (!hidden) {
      const near = r => r.bottom > -200 && r.top < seen + 200;
      sky.clear = [
        ...calm.map(e => e.getBoundingClientRect()).filter(near).map(r => [r.left / cell - 1, r.top / cell - 1, r.right / cell + 1, r.bottom / cell + 1, 7]),
        ...boxes.filter(near).map(r => [-99, r.top / cell, 9999, r.bottom / cell - 1, 6])];
      sky.paint();
    }
    if (on) mini.paint();
  }

  function press(on) {
    const r = button.getBoundingClientRect(), a = appEl.getBoundingClientRect();
    const at = on ? [r.left + r.width / 2, r.top + r.height / 2] : [a.left + a.width / 2, a.top + a.height / 2];
    live = on;
    [sky.hx, sky.hy] = [sky.rx, sky.ry] = inSky(...at); [mini.hx, mini.hy] = [mini.rx, mini.ry] = inMini(...at);
    if (!still.matches) sky.ring = mini.ring = 0;
    $('#state').textContent = on ? 'You are controlling it now.' : 'Online and ready.';
    button.hidden = on; $('#how').hidden = !on; $('#again').hidden = !on; $('#hint').hidden = on;
    (on ? $('#again') : button).focus({ preventScroll: true });
  }
  button.addEventListener('click', () => press(true));
  $('#again').addEventListener('click', () => press(false));
  addEventListener('pointermove', e => { if (e.pointerType === 'mouse') mouse = [e.clientX, e.clientY]; }, { passive: true });
  document.documentElement.addEventListener('pointerleave', () => { mouse = null; });
  addEventListener('pointerdown', e => {
    if (still.matches) return;
    const r = appEl.getBoundingClientRect(), hit = over(r, e.clientX, e.clientY), w = hit ? mini : sky;
    [w.rx, w.ry] = (hit ? inMini : inSky)(e.clientX, e.clientY); w.ring = 0;
  }, { passive: true });
  requestAnimationFrame(frame);
})();
