// Mosaic-only multiview: the video is the server's tiles only; this page draws the tile
// borders, UMDs, tally, meters, alarms and clocks from the multiviewer's feed
// (/api/v1/feed), aligned to the picture with requestVideoFrameCallback: the RTP timestamp
// of each picture is grain index x ticks (mxl-mv-encode), so each painted frame knows the
// output grain it shows and takes the layout, state and meters of that grain.
//
// URL parameters:
//   feed=ws://host:8110/api/v1/feed   (default: this host, port 8110)
//   align=1|0      1: by grain index (default). 0: newest message wins (no alignment)
//   overlay=1|0    0: no drawing (to measure the cost of drawing)
//   probe=1        sample the picture each frame (ground truth for the sync measurements)
//   hud=1          show counters
//   hold=1|0       versioned layouts: keep the old geometry until its first frame (default 1)
'use strict';

const params = new URLSearchParams(location.search);
const FEED = params.get('feed') || `ws://${location.hostname}:8110/api/v1/feed`;
const ALIGN = params.get('align') !== '0';
const DRAW = params.get('overlay') !== '0';
const PROBE = params.get('probe') === '1';
const HOLD = params.get('hold') !== '0';
const HUD = params.get('hud') === '1';

// Same as tools/testsrc.cpp kPalette: the colour of input n's picture.
const PALETTE = [[200, 40, 40], [40, 160, 40], [40, 60, 200], [200, 180, 30], [160, 40, 160], [30, 170, 170], [220, 120, 30], [110, 110, 110],
  [120, 30, 30], [30, 90, 30], [30, 30, 110], [120, 110, 20], [90, 20, 90], [20, 100, 100], [230, 160, 160], [160, 200, 230]];
const TALLY = [null, '#e02020', '#20c040', '#e0a020'];
const TWO32 = 4294967296;

const video = document.getElementById('video');
const canvas = document.getElementById('overlay');
const ctx = canvas.getContext('2d');
const hud = document.getElementById('hud');
if (HUD) hud.style.display = 'block';

// ---- feed state ----
const layouts = [];   // {v, i, ...msg}, ascending by i
const states = [];    // {i, inputs: Map}, ascending
const meters = [];    // {i, at, v, levels: Map input -> {first, ch: [[ppm, hold, rms]]}}
let newestIndex = 0;  // newest grain index the feed has stamped
let newestAt = 0;     // performance.now() when it arrived
const stats = {
  feedBytes: 0, feedMsgs: 0, meterMsgs: 0, frames: 0, drawMs: [], drawSamples: 0,
  layoutArrivals: [], stateArrivals: [], presented: [], start: performance.now(),
};
window.__mv = { stats, layouts, states, meters, align: ALIGN, probe: PROBE };

function keep(list, max) { while (list.length > max) list.shift(); }

function onMessage(msg) {
  const now = performance.now();
  if (msg.t === 'welcome') { msg.msgs.forEach(m => onMessage(m)); return; }
  if (msg.i > newestIndex) { newestIndex = msg.i; newestAt = now; }
  if (msg.t === 'layout') {
    if (!layouts.some(l => l.v === msg.v && l.h === msg.h)) {
      layouts.push(msg);
      layouts.sort((a, b) => a.i - b.i);
      keep(layouts, 20);
      stats.layoutArrivals.push({ v: msg.v, i: msg.i, at: now, name: msg.name });
    }
  } else if (msg.t === 'state') {
    const inputs = new Map(msg.inputs.map(x => [x.n, x]));
    states.push({ i: msg.i, inputs });
    keep(states, 300);
    if (msg.changed) stats.stateArrivals.push({ i: msg.i, at: now, tally: msg.inputs.map(x => x.tally) });
  } else if (msg.t === 'm') {
    const levels = new Map();
    for (const row of msg.l) {
      const ch = [];
      for (let k = 2; k + 2 < row.length + 1; k += 3) ch.push([row[k], row[k + 1], row[k + 2]]);
      levels.set(row[0], { first: row[1], ch });
    }
    pushMeters({ i: msg.i, at: msg.at, v: msg.v, levels });
  }
}

function onBinary(buf) {
  const d = new DataView(buf);
  if (d.getUint8(0) !== 0x4d) return;
  const v = d.getUint16(2, true);
  const i = Number(d.getBigUint64(4, true));
  const at = Number(d.getBigUint64(20, true));
  const count = d.getUint8(28);
  let o = 29;
  const levels = new Map();
  for (let k = 0; k < count; k++) {
    const input = d.getUint8(o), first = d.getUint8(o + 1), n = d.getUint8(o + 2);
    o += 3;
    const ch = [];
    for (let c = 0; c < n; c++, o += 6) ch.push([d.getInt16(o, true) / 100, d.getInt16(o + 2, true) / 100, d.getInt16(o + 4, true) / 100]);
    levels.set(input, { first, ch });
  }
  if (i > newestIndex) { newestIndex = i; newestAt = performance.now(); }
  pushMeters({ i, at, v, levels });
}

function pushMeters(m) { meters.push(m); stats.meterMsgs++; keep(meters, 300); }

function connectFeed() {
  const ws = new WebSocket(FEED);
  ws.binaryType = 'arraybuffer';
  ws.onmessage = ev => {
    stats.feedMsgs++;
    if (typeof ev.data === 'string') { stats.feedBytes += ev.data.length; onMessage(JSON.parse(ev.data)); } else { stats.feedBytes += ev.data.byteLength; onBinary(ev.data); }
  };
  ws.onclose = () => setTimeout(connectFeed, 1000);
}

// ---- WebRTC (server offers) ----
async function connectVideo() {
  const pc = new RTCPeerConnection({ iceServers: [] });
  pc.ontrack = ev => { video.srcObject = ev.streams[0] || new MediaStream([ev.track]); };
  const offer = await (await fetch('/offer', { method: 'POST' })).json();
  await pc.setRemoteDescription({ type: 'offer', sdp: offer.sdp });
  const answer = await pc.createAnswer();
  await pc.setLocalDescription(answer);
  await new Promise(resolve => {
    if (pc.iceGatheringState === 'complete') return resolve();
    pc.onicegatheringstatechange = () => pc.iceGatheringState === 'complete' && resolve();
    setTimeout(resolve, 3000);
  });
  await fetch(`/answer/${offer.id}`, { method: 'POST', body: pc.localDescription.sdp });
  window.__mv.pc = pc;
  addEventListener('beforeunload', () => navigator.sendBeacon && fetch(`/session/${offer.id}`, { method: 'DELETE', keepalive: true }));
}

// ---- picture -> grain index ----
function rateOf() { const l = layouts[layouts.length - 1]; return l ? l.rate[0] / l.rate[1] : 50; }
function indexOfRtp(rtp) {
  const ticks = 90000 / rateOf();
  // The newest feed index, moved on by the time since it arrived, is near the picture's index.
  const ref = newestIndex;
  const refRtp = (ref * ticks) % TWO32;
  let diff = rtp - refRtp;
  if (diff >= TWO32 / 2) diff -= TWO32;
  if (diff < -TWO32 / 2) diff += TWO32;
  return ref + Math.round(diff / ticks);
}

function latestAtOrBefore(list, index) {
  let found = null;
  for (const item of list) { if (item.i <= index) found = item; else break; }
  return found;
}

function pick(index) {
  if (!ALIGN) {
    return { layout: layouts[layouts.length - 1], state: states[states.length - 1], meter: meters[meters.length - 1] };
  }
  let layout = HOLD ? latestAtOrBefore(layouts, index) : layouts[layouts.length - 1];
  if (!layout) layout = layouts[0];
  const state = latestAtOrBefore(states, index) || states[0];
  // A picture of grain N shows inputs from N - offset; take the meters of that audio time.
  let meter = null;
  if (layout) {
    const frameNs = 1e9 * layout.rate[1] / layout.rate[0];
    const want = layout.ptp + (index - layout.i - layout.offset_grains) * frameNs;
    for (const m of meters) { if (m.at && m.at <= want) meter = m; }
    if (!meter) meter = meters[0];
  }
  return { layout, state, meter };
}

// ---- drawing ----
function fitCanvas(layout) {
  const vw = video.videoWidth || (layout ? layout.w : 1920);
  const vh = video.videoHeight || (layout ? layout.hgt : 1080);
  const bw = video.clientWidth, bh = video.clientHeight;
  const scale = Math.min(bw / vw, bh / vh);
  const w = vw * scale, h = vh * scale;
  const x = (bw - w) / 2, y = (bh - h) / 2;
  const dpr = window.devicePixelRatio || 1;
  canvas.style.left = `${x}px`; canvas.style.top = `${y}px`;
  canvas.style.width = `${w}px`; canvas.style.height = `${h}px`;
  const cw = Math.round(w * dpr), ch = Math.round(h * dpr);
  if (canvas.width !== cw || canvas.height !== ch) { canvas.width = cw; canvas.height = ch; }
  return cw / (layout ? layout.w : vw);  // device pixels per head pixel
}

function dbY(db, top, bottom) {
  const v = Math.max(-60, Math.min(0, db));
  return bottom - (v + 60) / 60 * (bottom - top);
}

function drawTile(tile, px, state, meter, s, layout, index) {
  const [x, y, w, h] = px.rect.map(v => v * s);
  const input = tile.content === 'input' ? tile.input : 0;
  const st = state && input ? state.inputs.get(input) : null;
  // Thin tile border (the layout).
  ctx.strokeStyle = '#3a3a3a';
  ctx.lineWidth = Math.max(1, s);
  ctx.strokeRect(x + 0.5, y + 0.5, w - 1, h - 1);
  if (tile.content === 'clock') {
    const tai = layout.ptp + (index - layout.i) * 1e9 * layout.rate[1] / layout.rate[0];
    const d = new Date((tai - (layout.tai_minus_utc_ns || 0)) / 1e6);  // the head's TAI - UTC
    const ff = String(Math.floor((tai / 1e9 % 1) * layout.rate[0] / layout.rate[1])).padStart(2, '0');
    const text = d.toISOString().slice(11, 19) + ':' + ff;  // clock_zone utc, as the layout's clock tile
    ctx.fillStyle = '#fff';
    ctx.font = `600 ${Math.round(h * 0.22)}px "DejaVu Sans Mono", monospace`;
    ctx.textAlign = 'center'; ctx.textBaseline = 'middle';
    ctx.fillText(text, x + w / 2, y + h / 2);
    ctx.textAlign = 'left';
    return;
  }
  if (!input) return;
  if (st && st.slate) {
    ctx.fillStyle = '#ddd';
    ctx.font = `700 ${Math.round(Math.min(h * 0.12, w * 0.08))}px "DejaVu Sans", sans-serif`;
    ctx.textAlign = 'center'; ctx.textBaseline = 'middle';
    ctx.fillText(st.slate, x + w / 2, y + h / 2);
    ctx.textAlign = 'left';
  }
  // Meters, right edge, over the picture (audio_bar_position right / overlay true).
  const font = px.font * s;
  const band = Math.round(font * 1.4);
  const umdTop = tile.umd_position === 'top' ? y : y + h - band;
  if (tile.audio_bars && meter) {
    const lv = meter.levels.get(input);
    const n = tile.audio_bar_channels || 2;
    const bw = Math.max(2, Math.round(8 * s)), gap = Math.max(1, Math.round(2 * s)), margin = Math.round(6 * s);
    const top = (tile.umd_position === 'top' ? y + band : y) + margin;
    const bottom = (tile.umd_position === 'top' ? y + h : umdTop) - margin;
    const x0 = x + w - margin - n * (bw + gap);
    ctx.fillStyle = 'rgba(0,0,0,0.55)';
    ctx.fillRect(x0 - gap, top - gap, n * (bw + gap) + gap, bottom - top + 2 * gap);
    // PPM scale beside the bars, as the burned-in meters (audio_bar_scale).
    // Only when the labels can be read at this display size; the bars keep their zones.
    if (tile.audio_bar_scale !== false && bottom - top > 120 * s && 14 * s >= 9) {
      const fs = Math.max(8, Math.round(14 * s));
      ctx.font = `${fs}px "DejaVu Sans", sans-serif`;
      ctx.textAlign = 'right'; ctx.textBaseline = 'middle';
      ctx.fillStyle = 'rgba(0,0,0,0.55)';
      ctx.fillRect(x0 - gap - 34 * s, top - gap, 34 * s, bottom - top + 2 * gap);
      ctx.fillStyle = '#ddd';
      for (const mark of [0, -6, -12, -18, -24, -36, -48, -60]) ctx.fillText(String(mark), x0 - 4 * s, dbY(mark, top, bottom));
      ctx.textAlign = 'left';
    }
    const g = tile.zone_green ?? -18, a = tile.zone_amber ?? -9;
    const yG = dbY(g, top, bottom), yA = dbY(a, top, bottom);
    for (let c = 0; c < n; c++) {
      const bx = x0 + c * (bw + gap);
      ctx.fillStyle = '#202020';
      ctx.fillRect(bx, top, bw, bottom - top);
      const chIdx = (tile.audio_bar_first || 0) + c - (lv ? lv.first : 0);
      const v = lv && lv.ch[chIdx] ? lv.ch[chIdx] : null;
      if (!v) continue;
      const yl = dbY(v[0], top, bottom);
      ctx.fillStyle = '#28be46'; ctx.fillRect(bx, Math.max(yl, yG), bw, bottom - Math.max(yl, yG));
      if (yl < yG) { ctx.fillStyle = '#dcaa28'; ctx.fillRect(bx, Math.max(yl, yA), bw, yG - Math.max(yl, yA)); }
      if (yl < yA) { ctx.fillStyle = '#dc2828'; ctx.fillRect(bx, yl, bw, yA - yl); }
      if (v[1] > -60) { ctx.fillStyle = '#fff'; ctx.fillRect(bx, dbY(v[1], top, bottom) - 1, bw, Math.max(1, s * 2)); }
    }
  }
  // Tally border.
  const tally = st ? st.tally : 0;
  if (tile.tally_border !== false && tally) {
    const bw = Math.max(2, 8 * s);
    ctx.strokeStyle = TALLY[tally];
    ctx.lineWidth = bw;
    ctx.strokeRect(x + bw / 2, y + bw / 2, w - bw, h - bw);
  }
  // Alarms (top, stacked).
  if (st && st.alarms && st.alarms.length && !st.slate) {
    ctx.font = `600 ${Math.round(font * 0.75)}px "DejaVu Sans", sans-serif`;
    ctx.textBaseline = 'middle';
    let ay = y + Math.max(2, 8 * s) + 2;
    for (const name of st.alarms) {
      const label = name.replace('_', ' ').toUpperCase();
      const tw = ctx.measureText(label).width + 10 * s;
      const red = name !== 'silence' && name !== 'format';
      ctx.fillStyle = red ? '#c01818' : '#c08a10';
      ctx.fillRect(x + w / 2 - tw / 2, ay, tw, font);
      ctx.fillStyle = '#fff';
      ctx.textAlign = 'center';
      ctx.fillText(label, x + w / 2, ay + font / 2);
      ctx.textAlign = 'left';
      ay += font + 2 * s;
    }
  }
  // Format caption (top left).
  if (st && st.fmt && tile.format_label !== false) {
    ctx.font = `${Math.round(font * 0.6)}px "DejaVu Sans", sans-serif`;
    ctx.textBaseline = 'top';
    ctx.fillStyle = 'rgba(255,255,255,0.85)';
    ctx.fillText(st.fmt, x + 12 * s, y + 12 * s);
  }
  // UMD band with lamps.
  if (tile.umd !== false) {
    ctx.fillStyle = 'rgba(0,0,0,0.75)';
    ctx.fillRect(x, umdTop, w, band);
    const lamp = Math.max(6 * s, band / 2);
    if (st && st.lh) { ctx.fillStyle = TALLY[st.lh]; ctx.fillRect(x + 4 * s, umdTop + (band - lamp) / 2, lamp, lamp); }
    if (st && st.rh) { ctx.fillStyle = TALLY[st.rh]; ctx.fillRect(x + w - lamp - 4 * s, umdTop + (band - lamp) / 2, lamp, lamp); }
    ctx.font = `${Math.round(font)}px "DejaVu Sans", sans-serif`;
    ctx.textBaseline = 'middle';
    ctx.fillStyle = tally ? TALLY[tally] : '#fff';
    const text = st ? st.text : `MV In ${input}`;
    const room = w - 2 * (lamp + 8 * s);
    let t = text;
    while (t.length > 1 && ctx.measureText(t).width > room) t = t.slice(0, -2) + '…';
    ctx.fillText(t, x + lamp + 8 * s, umdTop + band / 2);
  }
}

function draw(index) {
  const { layout, state, meter } = pick(index);
  if (!layout || !layout.layout) return null;
  const s = fitCanvas(layout);
  if (!DRAW) return { layout, state, meter };
  const t0 = performance.now();
  ctx.clearRect(0, 0, canvas.width, canvas.height);
  const tiles = layout.layout.tiles;
  for (let k = 0; k < tiles.length; k++) drawTile(tiles[k], layout.px[k], state, meter, s, layout, index);
  const dt = performance.now() - t0;
  stats.drawSamples++;
  stats.drawMs.push(dt);
  keep(stats.drawMs, 3000);
  return { layout, state, meter };
}

// ---- probes (ground truth from the picture) ----
const probeCanvas = document.createElement('canvas');
probeCanvas.width = 192; probeCanvas.height = 108;
const probeCtx = probeCanvas.getContext('2d', { willReadFrequently: true });
function nearestPalette(r, g, b) {
  let best = -1, bestD = 1e9;
  PALETTE.forEach((p, k) => { const d = (p[0] - r) ** 2 + (p[1] - g) ** 2 + (p[2] - b) ** 2; if (d < bestD) { bestD = d; best = k; } });
  return best + 1;
}
// Which of the layouts we know is in the picture: the one whose tile positions show the
// colours of their inputs.
function probeLayout() {
  probeCtx.drawImage(video, 0, 0, 192, 108);
  const img = probeCtx.getImageData(0, 0, 192, 108).data;
  const centre = (() => { const o = (54 * 192 + 96) * 4; return [img[o], img[o + 1], img[o + 2]]; })();
  let best = null, bestScore = -1;
  for (const l of layouts) {
    let ok = 0, n = 0;
    l.layout.tiles.forEach(t => {
      if (t.content !== 'input') return;
      const px = Math.min(191, Math.floor((t.rect.x + t.rect.w * 0.5) * 192));
      const py = Math.min(107, Math.floor((t.rect.y + t.rect.h * 0.35) * 108));
      const o = (py * 192 + px) * 4;
      n++;
      if (nearestPalette(img[o], img[o + 1], img[o + 2]) === t.input) ok++;
    });
    const score = n ? ok / n : 0;
    if (score > bestScore) { bestScore = score; best = l; }
  }
  // Input 1's tile in the layout found: white while the source flashes (meter latency).
  let f1 = null;
  const t1 = best ? best.layout.tiles.find(t => t.content === 'input' && t.input === 1) : null;
  if (t1) {
    const px = Math.min(191, Math.floor((t1.rect.x + t1.rect.w * 0.5) * 192));
    const py = Math.min(107, Math.floor((t1.rect.y + t1.rect.h * 0.35) * 108));
    const o = (py * 192 + px) * 4;
    f1 = Math.round((img[o] + img[o + 1] + img[o + 2]) / 3);
  }
  return { v: best ? best.v : 0, name: best ? best.name : '', score: bestScore, centre, f1 };
}

// ---- frame loop ----
function onFrame(now, md) {
  stats.frames++;
  const index = md.rtpTimestamp !== undefined ? indexOfRtp(md.rtpTimestamp) : newestIndex;
  const used = draw(index);
  if (PROBE && used) {
    const p = probeLayout();
    stats.presented.push({
      idx: index, t: now, edt: md.expectedDisplayTime, rtp: md.rtpTimestamp,
      dv: used.layout ? used.layout.v : 0, dn: used.layout ? used.layout.name : '', pv: p.v, pn: p.name, ps: p.score, f1: p.f1,
      tally1: used.state && used.state.inputs.get(1) ? used.state.inputs.get(1).tally : -1,
      m1: used.meter && used.meter.levels.get(1) ? used.meter.levels.get(1).ch[0][0] : null,
      newest: newestIndex,
    });
    keep(stats.presented, 20000);
  }
  if (HUD && stats.frames % 10 === 0) {
    const dm = stats.drawMs.slice(-250);
    const avg = dm.reduce((a, b) => a + b, 0) / Math.max(1, dm.length);
    hud.textContent = `frame ${index}  feed ${newestIndex} (${newestIndex - index} ahead)\nlayout v${used && used.layout ? used.layout.v : '-'} ${used && used.layout ? used.layout.name : ''}  draw ${avg.toFixed(2)} ms  align=${ALIGN}`;
  }
  video.requestVideoFrameCallback(onFrame);
}

addEventListener('resize', () => draw(newestIndex));
connectFeed();
connectVideo().catch(e => { console.error(e); hud.style.display = 'block'; hud.textContent = String(e); });
video.requestVideoFrameCallback(onFrame);
