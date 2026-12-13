// The History tab: the vent's long record (GET /api/archive, webui/Archive.h), one graph per reading, all over the
// same time range. The area runs from the minimum to the maximum, with the average as a line.
// Loaded before app.js, whose helpers ($, API, cssVar, setHtml...) it uses.
'use strict';

const A_HOUR = 3600, A_DAY = 86400;
const A_FINE_MAX = 10 * A_DAY;                  // up to this range, the 5-minute records
const A_HOUR_MAX = 100 * A_DAY;                 // then the hourly ones; beyond, one point per day made from them
const A_MIN_SPAN = A_HOUR;                      // the closest zoom

// The records are arrays: 0 the time (UTC, s), then for each reading its minimum, average and maximum, then these.
const A_FAN = 16, A_OPEN = 17, A_COVER = 18, A_LEN = 19;
const A_READINGS = [1, 4, 7, 10, 13];           // co2, tin, tout, snd, rh: where each one's minimum is
const A_SND = 10;

const GRAPHS = [
  { at: 1, name: 'CO&#8322;', unit: ' ppm', dec: 0, colour: '--accent', pad: 20 },
  { at: 4, name: 'Indoor temperature', unit: ' &deg;C', dec: 1, colour: '--warm', pad: 0.5 },
  { at: 7, name: 'Outdoor temperature', unit: ' &deg;C', dec: 1, colour: '--cold', pad: 0.5 },
  { at: 13, name: 'Indoor humidity', unit: ' %', dec: 0, colour: '--wet', pad: 2, lo: 0, hi: 100 },
  { at: A_SND, name: 'Outdoor sound', unit: ' dBA', dec: 0, colour: '--poor', pad: 2 },
  { at: A_FAN, name: 'Fans', unit: ' %', dec: 0, colour: '--accent2', one: true },
  { at: A_OPEN, name: 'Damper: share of the time open', unit: ' %', dec: 0, colour: '--accent', one: true },
];

// What the page has of each ring: every record from `from` to `last`.
const RINGS = {
  fine: { res: '5m', iv: 300, from: 0, last: 0, rec: [], oldest: 0, newest: 0 },
  hour: { res: '1h', iv: A_HOUR, from: 0, last: 0, rec: [], oldest: 0, newest: 0 },
};

const aNow = () => Date.now() / 1000;
let view = null;                                // the range shown: { min, max } (s)
let span = 7 * A_DAY;                           // the preset chosen, s (0: everything), or null once zoomed or moved
try { span = +(localStorage.getItem('histSpan') ?? span); } catch (e) { /* private mode */ }
let lastSpan = span;                            // the preset to go back to
let aRows = [], aStep = 300;                    // what the graphs show, and the seconds per point
let aCharts = [];
let aSeq = 0, aLoading = false;                 // the last load asked for: an older one gives up
let aError = '';
let csvBusy = false;

// ------------------------------------------------------------------------------------------------
// Records from the vent
// ------------------------------------------------------------------------------------------------

async function archPage(ring, from, to) {
  const c = RINGS[ring];
  const r = await fetch(`${API}/api/archive?res=${c.res}&from=${Math.max(0, Math.floor(from))}&to=${Math.floor(to)}`);
  if (!r.ok) throw new Error(r.status === 404 ? 'This firmware keeps no long record (it needs 0.3.0)' : 'The vent answered ' + r.status);
  const v = new DataView(await r.arrayBuffer());
  const size = v.getUint32(4, true), limit = v.getUint32(24, true), rec = [];
  c.oldest = v.getUint32(16, true);
  c.newest = v.getUint32(20, true);
  const i16 = (o, k) => { const x = v.getInt16(o, true); return x === -32768 ? null : x / k; };
  const rh = (o) => { const x = v.getUint8(o); return x === 255 ? null : x / 2; };
  for (let o = 28; o + size <= v.byteLength; o += size) {
    const a = [v.getUint32(o, true)];
    for (let i = 0; i < 12; i++) a.push(i16(o + 4 + 2 * i, i < 3 ? 1 : 10));
    a.push(rh(o + 28), rh(o + 29), rh(o + 30), v.getUint8(o + 31), v.getUint8(o + 32), v.getUint8(o + 33));
    rec.push(a);
  }
  return { rec, more: rec.length >= limit };
}

// Every record from `from` to `to`, page by page; null if live() says nobody waits for them any more.
async function archGet(ring, from, to, live) {
  let out = [];
  for (;;) {
    const p = await archPage(ring, from, to);
    if (!live()) return null;
    out = out.concat(p.rec);
    if (!p.more) return out;
    from = p.rec[p.rec.length - 1][0] + 1;
  }
}

// Completes what the page has of a ring, to cover from..to; false if given up.
async function archNeed(ring, from, to, live) {
  const c = RINGS[ring];
  if (!c.rec.length || to < c.from || from > c.last + 2 * c.iv) {       // nothing in common: start again
    const r = await archGet(ring, from, to, live);
    if (!r) return false;
    Object.assign(c, { rec: r, from, last: r.length ? r[r.length - 1][0] : 0 });
    return true;
  }
  if (from < c.from) {
    const r = await archGet(ring, from, c.from - 1, live);
    if (!r) return false;
    c.rec = r.concat(c.rec);
    c.from = from;
  }
  if (to >= c.last + 2 * c.iv) {                                        // a record comes at the end of its interval
    const r = await archGet(ring, c.last + 1, to, live);
    if (!r) return false;
    c.rec = c.rec.concat(r);
    c.last = c.rec[c.rec.length - 1][0];
  }
  return true;
}

const energy = (db) => 10 ** (db / 10);

// Several records as one: the lowest minimum, the highest maximum, and the average weighted by the time each one
// covers (for the sound, the average of its energy, as the vent does).
function merge(recs, t) {
  const out = new Array(A_LEN).fill(null);
  let cover = 0, fan = 0, open = 0;
  for (const r of recs) { cover += r[A_COVER]; fan += r[A_FAN] * r[A_COVER]; open += r[A_OPEN] * r[A_COVER]; }
  out[0] = t;
  out[A_COVER] = cover;
  out[A_FAN] = cover ? fan / cover : null;
  out[A_OPEN] = cover ? open / cover : null;
  for (const i of A_READINGS) {
    let lo = Infinity, hi = -Infinity, sum = 0, w = 0;
    for (const r of recs) {
      if (r[i + 1] === null) continue;
      lo = Math.min(lo, r[i]);
      hi = Math.max(hi, r[i + 2]);
      sum += (i === A_SND ? energy(r[i + 1]) : r[i + 1]) * r[A_COVER];
      w += r[A_COVER];
    }
    if (w) { out[i] = lo; out[i + 1] = i === A_SND ? 10 * Math.log10(sum / w) : sum / w; out[i + 2] = hi; }
  }
  return out;
}

// One record per local day, from the hourly ones.
function days(recs) {
  const out = [];
  let group = [], key = '', start = 0;
  const flush = () => { if (group.length) out.push(merge(group, start)); };
  for (const r of recs) {
    const d = new Date(r[0] * 1000), k = d.toDateString();
    if (k !== key) {
      flush();
      group = [];
      key = k;
      start = new Date(d.getFullYear(), d.getMonth(), d.getDate()).getTime() / 1000;
    }
    group.push(r);
  }
  flush();
  return out;
}

// ------------------------------------------------------------------------------------------------
// The time range
// ------------------------------------------------------------------------------------------------

const oldest = () => Math.min(RINGS.fine.oldest || Infinity, RINGS.hour.oldest || Infinity);

// Keeps a range inside what the vent has, and not closer than A_MIN_SPAN.
function clampView(min, max) {
  const now = aNow(), from = Math.min(oldest(), now - A_MIN_SPAN);
  const len = Math.min(Math.max(max - min, A_MIN_SPAN), now - from);
  if (max - min < A_MIN_SPAN) min = (min + max - len) / 2;
  min = Math.min(Math.max(min, from), now - len);
  return { min, max: min + len };
}

const presetView = (s) => { const now = aNow(); return clampView(s ? now - s : oldest(), now); };
const following = () => view && view.max >= aNow() - 90;        // the range ends now: it moves on with the time

function setPreset(s) {
  lastSpan = s;
  try { localStorage.setItem('histSpan', s); } catch (e) { /* private mode */ }
  setView(presetView(s), s);
}

// Shows a range: at once with the points already there, then with the right ones.
function setView(v, preset = null) {
  view = v;
  span = preset;
  scaleCharts();
  return loadView();
}

async function loadView() {
  const seq = ++aSeq, live = () => seq === aSeq;
  aLoading = true;
  paintBar();
  try {
    if (!RINGS.fine.newest) {                           // first time: only what there is (the answers' headers)
      await archPage('fine', 4e9, 4e9);
      await archPage('hour', 4e9, 4e9);
      if (!live()) return;
      view = span === null ? clampView(view.min, view.max) : presetView(span);
    }
    const len = view.max - view.min;
    const fine = len <= A_FINE_MAX && (view.min >= RINGS.fine.oldest - A_HOUR || !RINGS.hour.newest);
    const ring = fine ? 'fine' : 'hour', step = fine ? 300 : len <= A_HOUR_MAX ? A_HOUR : A_DAY;
    const a = Math.floor(view.min / step - 1) * step, b = Math.ceil(view.max / step + 1) * step;   // a point past each edge
    if (!await archNeed(ring, a, b, live) || !live()) return;
    const rec = RINGS[ring].rec.filter((r) => r[0] >= a && r[0] <= b);
    aRows = step === A_DAY ? days(rec) : rec;
    aStep = step;
    aError = '';
  } catch (e) {
    if (!live()) return;
    aError = e instanceof TypeError ? 'No answer from the vent' : e.message;
  }
  aLoading = false;
  drawHistory();
}

// ------------------------------------------------------------------------------------------------
// Graphs
// ------------------------------------------------------------------------------------------------

const dateText = (t, year) => new Date(t * 1000).toLocaleDateString('en-CA', { month: 'short', day: 'numeric', ...(year ? { year: 'numeric' } : {}) });
const timeText = (t) => uPlot.fmtDate('{h}:{mm}{aa}')(new Date(t * 1000));
const numText = (g, v) => v.toFixed(g.dec);

function rangeText(g, r) {
  const v = r[g.one ? g.at : g.at + 1];                 // the average
  if (v === null || v === undefined) return 'no reading';
  if (g.one) return `<b>${numText(g, v)}${g.unit}</b> on average`;
  return `<b>${numText(g, r[g.at])}</b> to <b>${numText(g, r[g.at + 2])}${g.unit}</b>, average <b>${numText(g, v)}${g.unit}</b>`;
}

// Beside a graph's name: the point under the cursor (the same time on every graph), else the whole range.
function paintReadout(c) {
  const row = c.u.cursor.idx == null ? null : c.rows[c.u.cursor.idx];
  let h = '';
  if (row) {
    const when = aStep === A_DAY ? dateText(row[0], true) : dateText(row[0]) + ', ' + timeText(row[0]);
    h = `<span class="when">${when}</span> ` + rangeText(c.g, row);
  } else if (c.sum) h = rangeText(c.g, c.sum);
  setHtml(c.out, h);
}

function makeHistory() {
  const box = $('histCharts');
  box.innerHTML = '';
  const axis = { stroke: cssVar('--muted'), grid: { stroke: cssVar('--line'), width: 1 }, ticks: { stroke: cssVar('--line') } };
  // as uPlot's own, with the months' names: [from this step, label, what to add at a new year, month, day, ...]
  const xLabels = [
    [A_DAY * 365, '{YYYY}', null, null, null, null, null, null, 1],
    [A_DAY * 28, '{MMM}', '\n{YYYY}', null, null, null, null, null, 1],
    [A_DAY, '{MMM} {D}', '\n{YYYY}', null, null, null, null, null, 1],
    [A_HOUR, '{h}{aa}', '\n{MMM} {D}', null, '\n{MMM} {D}', null, null, null, 1],
    [60, '{h}:{mm}{aa}', '\n{MMM} {D}', null, '\n{MMM} {D}', null, null, null, 1],
  ];
  aCharts = GRAPHS.map((g) => {
    const el = document.createElement('div');
    el.className = 'hist';
    el.innerHTML = `<div class="hist-head"><h3><i style="background:var(${g.colour})"></i>${g.name}</h3>`
      + '<div class="hist-out"></div></div><div class="hist-plot"></div>';
    box.append(el);
    const plot = el.lastChild, colour = cssVar(g.colour), points = { show: false };
    const edge = { scale: 'y', stroke: colour + '70', width: 1, points };
    const c = { g, el, plot, out: el.querySelector('.hist-out'), rows: [], sum: null, u: null };
    c.u = new uPlot({
      width: plot.clientWidth || box.clientWidth || 600, height: 170,
      legend: { show: false },
      cursor: {
        y: false,
        drag: { x: true, y: false, setScale: false, dist: 6 },
        // the cursor is shared, not the zoom: that goes through setView
        sync: { key: 'hist', filters: { pub: (type) => type === 'mousemove' || type === 'mouseleave', sub: () => true } },
        bind: { dblclick: () => () => setPreset(lastSpan) },
      },
      scales: {
        x: { time: true },
        y: { range: g.one ? [0, 100] : (u, lo, hi) => (lo == null ? [0, 1]
          : [Math.max(g.lo ?? -Infinity, lo - g.pad), Math.min(g.hi ?? Infinity, hi + g.pad)]) },
      },
      series: g.one ? [{}, { scale: 'y', stroke: colour, width: 1.5, fill: colour + '30', points }]
        : [{}, { ...edge }, { ...edge }, { scale: 'y', stroke: colour, width: 2, points }],
      bands: g.one ? [] : [{ series: [2, 1], fill: colour + '30' }],
      axes: [{ ...axis, values: xLabels, space: 64 }, { ...axis, scale: 'y', size: 56, space: 28 }],
      hooks: {
        setCursor: [() => { if (c.u) paintReadout(c); }],
        setSelect: [(u) => {
          const s = u.select;
          if (s.width < 6) return;
          const a = u.posToVal(s.left, 'x'), b = u.posToVal(s.left + s.width, 'x');
          u.setSelect({ left: 0, top: 0, width: 0, height: 0 }, false);
          setView(clampView(a, b));
        }],
      },
    }, g.one ? [[], []] : [[], [], [], []], plot);
    c.u.ctx.canvas.addEventListener('contextrestored', () => setTimeout(checkCharts, 0));
    touchZoom(c.u.over);
    return c;
  });
}

// The points, with an empty one where records are missing, so that the line stops there.
function drawHistory() {
  if (!aCharts.length || !view) return;
  const rows = [];
  let prev = null;
  for (const r of aRows) {
    if (prev && r[0] - prev[0] > aStep * 1.5) rows.push([prev[0] + aStep]);
    rows.push(r);
    prev = r;
  }
  const x = rows.map((r) => r[0] + aStep / 2);          // in the middle of their interval
  const col = (i) => rows.map((r) => r[i] ?? null);
  const inside = aRows.filter((r) => r[0] + aStep > view.min && r[0] < view.max);
  const sum = inside.length ? merge(inside, 0) : null;
  for (const c of aCharts) {
    c.rows = rows;
    c.sum = sum;
    c.el.hidden = c.g.at === A_SND && !chartSound && inside.every((r) => r[A_SND + 1] === null);    // no microphone
    c.u.setData(c.g.one ? [x, col(c.g.at)] : [x, col(c.g.at), col(c.g.at + 2), col(c.g.at + 1)], false);
  }
  scaleCharts();
  for (const c of aCharts) paintReadout(c);
  paintBar();
}

function scaleCharts() {
  if (view) for (const c of aCharts) c.u.setScale('x', { min: view.min, max: view.max });
}

function fitHistory() {
  for (const c of aCharts) {
    const w = c.plot.clientWidth;
    if (w > 0 && w !== c.u.width) c.u.setSize({ width: w, height: c.u.height });
  }
}

function rebuildHistory() {                              // new colours or theme, or a canvas that lost its state
  if (!aCharts.length) return;
  aCharts.forEach((c) => c.u.destroy());
  makeHistory();
  drawHistory();
}

// Touch screens: a sideways swipe moves along the time, two fingers zoom; a vertical swipe scrolls the page as usual.
function touchZoom(over) {
  const at = new Map();                                  // the fingers' places across the graph, 0 to 1
  let from = null, moved = false, frame = 0;
  const place = (e) => { const r = over.getBoundingClientRect(); return (e.clientX - r.left) / r.width; };
  const begin = () => { from = { min: view.min, max: view.max, at: new Map(at) }; };
  const apply = () => {
    frame = 0;
    if (!from || !at.size) return;
    const len = from.max - from.min, ids = [...at.keys()];
    if (ids.length === 1) {
      const d = at.get(ids[0]) - from.at.get(ids[0]);
      if (!moved && Math.abs(d) * over.clientWidth < 8) return;
      view = clampView(from.min - d * len, from.max - d * len);
    } else {
      const [p0, p1] = ids.map((i) => from.at.get(i)), [q0, q1] = ids.map((i) => at.get(i));
      const k = (p1 - p0) / (q1 - q0);                  // the range's new length over the old one
      if (!(k > 0.01 && k < 100)) return;
      const min = from.min + p0 * len - q0 * len * k;    // the time under the first finger stays under it
      view = clampView(min, min + len * k);
    }
    moved = true;
    span = null;
    scaleCharts();
    paintBar();
  };
  over.addEventListener('pointerdown', (e) => {
    if (e.pointerType === 'mouse' || !view) return;
    if (!at.size) moved = false;
    at.set(e.pointerId, place(e));
    begin();
  });
  over.addEventListener('pointermove', (e) => {
    if (!at.has(e.pointerId)) return;
    at.set(e.pointerId, place(e));
    if (!frame) frame = requestAnimationFrame(apply);
  });
  const end = (e) => {
    if (!at.delete(e.pointerId)) return;
    if (at.size) begin();
    else {
      from = null;
      if (moved) setView(view);
    }
  };
  over.addEventListener('pointerup', end);
  over.addEventListener('pointercancel', end);
}

// ------------------------------------------------------------------------------------------------
// The bar above the graphs
// ------------------------------------------------------------------------------------------------

function paintBar() {
  const any = isFinite(oldest());
  document.querySelectorAll('#histSeg button').forEach((b) => b.classList.toggle('on', +b.dataset.s === span && span !== null));
  $('histReset').hidden = span !== null;
  let label = '', note = '';
  if (aError) note = aError;
  else if (aLoading && !any) note = 'Loading...';
  else if (!any) note = 'Nothing recorded yet. The first record comes 5 to 10 minutes after the vent starts, once it has the time; nothing is recorded while the simulation is on.';
  if (view && any) {
    const year = (t) => new Date(t * 1000).getFullYear();
    const day = dateText(view.max);
    label = view.max - view.min < 2 * A_DAY
      ? dateText(view.min) + ', ' + timeText(view.min) + ' to ' + (day === dateText(view.min) ? '' : day + ', ') + timeText(view.max)
      : dateText(view.min, year(view.min) !== year(view.max)) + ' to ' + dateText(view.max, true);
  }
  $('histPrev').disabled = !view || !any || view.min <= oldest() + 1;
  $('histNext').disabled = !view || !any || following();
  setText($('histLabel'), label);
  setText($('histNote'), note);
  $('histNote').hidden = !note;
  setText($('histStep'), aLoading ? 'Loading...' : aRows.length ? 'A point every ' + (aStep === A_DAY ? 'day' : aStep === A_HOUR ? 'hour' : '5 minutes') : '');
  $('csvBtn').hidden = !any;
  $('histCard').hidden = !any;
  $('histCharts').classList.toggle('busy', aLoading);
}

function moveView(dir) {
  const len = view.max - view.min, v = clampView(view.min + dir * len, view.max + dir * len);
  const back = dir > 0 && v.max >= aNow() - 90 && Math.abs(len - lastSpan) < 60;       // at the end again
  setView(v, back ? lastSpan : null);
}

// When the tab opens, then every 30 s: the range follows the time, and the new records come in.
function tickHistory() {
  if ($('tab-history').hidden || document.hidden || aLoading || csvBusy) return;
  if (view && !following() && !aError) return;
  if (!view || span !== null) view = presetView(span ?? lastSpan);
  else if (following()) view = clampView(view.min + aNow() - view.max, aNow());
  loadView();
}

function showHistory() {
  if (!aCharts.length) makeHistory();
  fitHistory();
  if (view && span !== null) view = presetView(span);
  tickHistory();
}

// ------------------------------------------------------------------------------------------------
// CSV
// ------------------------------------------------------------------------------------------------

const CSV_COLS = [
  ['CO2 min (ppm)', 1, 0], ['CO2 avg (ppm)', 2, 0], ['CO2 max (ppm)', 3, 0],
  ['Indoor min (C)', 4, 1], ['Indoor avg (C)', 5, 1], ['Indoor max (C)', 6, 1],
  ['Outdoor min (C)', 7, 1], ['Outdoor avg (C)', 8, 1], ['Outdoor max (C)', 9, 1],
  ['Humidity min (%)', 13, 1], ['Humidity avg (%)', 14, 1], ['Humidity max (%)', 15, 1],
  ['Sound min (dBA)', 10, 1], ['Sound avg (dBA)', 11, 1], ['Sound max (dBA)', 12, 1],
  ['Fans (%)', A_FAN, 0], ['Damper open (%)', A_OPEN, 0], ['Covered (%)', A_COVER, 0],
];

const two = (n) => String(n).padStart(2, '0');
const isoDay = (t) => { const d = new Date(t * 1000); return `${d.getFullYear()}-${two(d.getMonth() + 1)}-${two(d.getDate())}`; };

function csvLines(recs, comma) {
  return recs.map((r) => {
    const d = new Date(r[0] * 1000);
    const cells = [`${isoDay(r[0])} ${two(d.getHours())}:${two(d.getMinutes())}`, d.toISOString().slice(0, 16).replace('T', ' ')];
    for (const [, i, dec] of CSV_COLS) {
      const t = r[i] === null ? '' : r[i].toFixed(dec);
      cells.push(comma ? t.replace('.', ',') : t);
    }
    return cells.join(comma ? ';' : ',') + '\r\n';
  }).join('');
}

// Page by page, straight into text: years of records would take too much memory as arrays.
async function saveCsv(all) {
  if (csvBusy) return;
  csvBusy = true;
  const msg = $('csvMsg'), comma = $('csvComma').checked;
  const ring = document.querySelector('#csvSeg button.on').dataset.ring, c = RINGS[ring];
  const buttons = [$('csvAll'), $('csvView')];
  buttons.forEach((b) => (b.disabled = true));
  try {
    const parts = [['Local time', 'UTC', ...CSV_COLS.map((x) => x[0])].join(comma ? ';' : ',') + '\r\n'];
    const to = all ? 4e9 : view.max;
    let from = all ? 0 : view.min, n = 0, first = 0, last = 0;
    msg.textContent = 'Reading the record...';
    for (;;) {
      const p = await archPage(ring, from, to);
      if (p.rec.length) {
        first = first || p.rec[0][0];
        last = p.rec[p.rec.length - 1][0];
        n += p.rec.length;
        parts.push(csvLines(p.rec, comma));
      }
      if (!p.more) break;
      msg.textContent = 'Reading the record: ' + Math.round((last - first) * 100 / Math.max(1, Math.min(to, c.newest) - first)) + ' %';
      from = last + 1;
    }
    if (!n) { msg.textContent = 'No record in this range'; return; }
    const a = document.createElement('a');
    a.href = URL.createObjectURL(new Blob(parts, { type: 'text/csv' }));
    a.download = `window-vent_${isoDay(first)}_${isoDay(last)}_${ring === 'fine' ? '5min' : 'hourly'}.csv`;
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 60000);
    msg.textContent = n + (n > 1 ? ' lines' : ' line') + ' saved: ' + a.download;
  } catch (e) {
    msg.textContent = 'Not saved: ' + (e instanceof TypeError ? 'no answer from the vent' : e.message);
  } finally {
    csvBusy = false;
    buttons.forEach((b) => (b.disabled = false));
  }
}

function initHistory() {
  document.querySelectorAll('#histSeg button').forEach((b) => (b.onclick = () => setPreset(+b.dataset.s)));
  $('histPrev').onclick = () => moveView(-1);
  $('histNext').onclick = () => moveView(1);
  $('histReset').onclick = () => setPreset(lastSpan);
  $('csvBtn').onclick = () => {
    $('csvRow').hidden = !$('csvRow').hidden;
    $('csvBtn').setAttribute('aria-expanded', String(!$('csvRow').hidden));
  };
  const seg = document.querySelectorAll('#csvSeg button');
  seg.forEach((b) => (b.onclick = () => seg.forEach((x) => x.classList.toggle('on', x === b))));
  let comma = (1.5).toLocaleString().includes(',');      // as this browser's language writes numbers, until chosen
  try { const s = localStorage.getItem('csvComma'); if (s !== null) comma = s === '1'; } catch (e) { /* private mode */ }
  $('csvComma').checked = comma;
  $('csvComma').onchange = () => { try { localStorage.setItem('csvComma', $('csvComma').checked ? '1' : '0'); } catch (e) { /* private mode */ } };
  $('csvView').onclick = () => saveCsv(false);
  $('csvAll').onclick = () => saveCsv(true);
  new ResizeObserver(fitHistory).observe($('histCharts'));
  setInterval(tickHistory, 30000);
  document.addEventListener('visibilitychange', tickHistory);
}
