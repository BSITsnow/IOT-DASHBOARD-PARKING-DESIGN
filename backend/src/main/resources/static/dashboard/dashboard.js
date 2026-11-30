/**
 * Smart Parking Dashboard — Web Version (Mobile-First)
 * Renders lot map with route to nearest vacant slot, live metrics, and slot grid.
 * Polls /api/frame for live data and /api/layout for lot geometry.
 */

const $ = (id) => document.getElementById(id.replace(/^#/, ''));

// ─── Config ──────────────────────────────────────────────────────────────
const POLL_INTERVAL_MS = 2000;
const STALE_AFTER_MS = 5000;
const LAYOUT_ENDPOINT = '/api/layout';
const FRAME_ENDPOINT = '/api/frame';
const STATUS_ENDPOINT = '/api/client/status';

// ─── State ───────────────────────────────────────────────────────────────
let layout = null;
let currentFrame = null;
let lastValidUpdate = 0;
let pollTimer = null;
let canvas = null;
let ctx = null;
let dpr = 1;
let isPolling = false;
let legendExpanded = false;

// ─── DOM Elements ────────────────────────────────────────────────────────
const els = {
  liveBadge: $('#live-badge'),
  statVacant: $('#stat-vacant'),
  statOccupied: $('#stat-occupied'),
  refreshBtn: $('#refresh-btn'),
  mapCanvas: $('#map-canvas'),
  routeValue: $('#route-value'),
  routeBanner: $('#route-banner'),
  legendToggle: $('#legend-toggle'),
  legendPanel: $('#legend-panel'),
  metricTotal: $('#metric-total'),
  metricVacant: $('#metric-vacant'),
  metricOccupied: $('#metric-occupied'),
  metricPercent: $('#metric-percent'),
  occupancyFill: $('#occupancy-fill'),
  statusDot: $('#status-dot'),
  statusText: $('#status-text'),
  statusIndicator: $('#status-indicator'),
  lastUpdated: $('#last-updated'),
  slotGrid: $('#slot-grid'),
  slotSummary: $('#slot-summary'),
};

// ─── Utilities ───────────────────────────────────────────────────────────
function formatTime(ms) {
  if (!ms) return '—';
  const date = new Date(ms);
  return date.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' });
}

function setStatus(state, text) {
  // state: 'connecting' | 'live' | 'stale' | 'error'
  els.statusIndicator.className = 'status-indicator ' + state;
  els.statusText.textContent = text;
  els.liveBadge.hidden = state !== 'live';
}

function showError(message, retry = true) {
  els.slotGrid.innerHTML = '';
  const div = document.createElement('div');
  div.className = 'error-state';
  div.innerHTML = `
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.5" aria-hidden="true">
      <circle cx="12" cy="12" r="10"/>
      <line x1="12" y1="8" x2="12" y2="12"/>
      <line x1="12" y1="16" x2="12.01" y2="16"/>
    </svg>
    <p>${message}</p>
    ${retry ? '<button id="retry-btn">Try Again</button>' : ''}
  `;
  els.slotGrid.appendChild(div);
  if (retry) {
    $('#retry-btn').addEventListener('click', init);
  }
  setStatus('error', 'Error');
}

function showEmpty(message) {
  els.slotGrid.innerHTML = '';
  const div = document.createElement('div');
  div.className = 'empty-state';
  div.innerHTML = `
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.5" aria-hidden="true">
      <rect x="3" y="3" width="18" height="18" rx="2"/>
      <line x1="9" y1="9" x2="15" y2="15"/>
      <line x1="15" y1="9" x2="9" y2="15"/>
    </svg>
    <p>${message}</p>
  `;
  els.slotGrid.appendChild(div);
}

// ─── Layout Parsing ──────────────────────────────────────────────────────
async function fetchLayout() {
  try {
    const res = await fetch(LAYOUT_ENDPOINT, { cache: 'no-store' });
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    const data = await res.json();
    return data;
  } catch (e) {
    console.warn('Failed to fetch layout, using defaults:', e);
    return getDefaultLayout();
  }
}

function getDefaultLayout() {
  return {
    width: 680,
    height: 410,
    laneX: 20,
    laneY: 170,
    laneW: 640,
    laneH: 100,
    entranceX: 52,
    entranceY: 220,
    exitX: 632,
    exitY: 220,
    slots: [
      { id: 'P1', x: 110, y: 48, w: 130, h: 102, facingDown: true },
      { id: 'P2', x: 260, y: 48, w: 130, h: 102, facingDown: true },
    ],
  };
}

function parseFrame(text) {
  if (!text || typeof text !== 'string') return null;
  const s = text.trim().replace(/^S:/i, '').replace(/[, ]/g, '');
  if (!s || !/^[01]+$/.test(s)) return null;
  return s.split('').map(ch => ch === '1');
}

// ─── Canvas Setup ────────────────────────────────────────────────────────
function setupCanvas() {
  canvas = els.mapCanvas;
  ctx = canvas.getContext('2d');
  dpr = window.devicePixelRatio || 1;
  resizeCanvas();
  window.addEventListener('resize', resizeCanvas, { passive: true });
}

function resizeCanvas() {
  if (!canvas || !ctx) return;
  const rect = canvas.getBoundingClientRect();
  canvas.width = Math.round(rect.width * dpr);
  canvas.height = Math.round(rect.height * dpr);
  canvas.style.width = rect.width + 'px';
  canvas.style.height = rect.height + 'px';
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  if (layout && currentFrame) {
    renderMap();
  }
}

// ─── Map Rendering ───────────────────────────────────────────────────────
function renderMap() {
  if (!layout || !ctx) return;

  // Layout uses flat fields: width, height, laneX, laneY, laneW, laneH, entranceX, entranceY, exitX, exitY, slots[]
  const { width, height, laneX, laneY, laneW, laneH, entranceX, entranceY, exitX, exitY, slots } = layout;
  const canvasRect = canvas.getBoundingClientRect();
  const scaleX = canvasRect.width / width;
  const scaleY = canvasRect.height / height;
  const scale = Math.min(scaleX, scaleY);
  const offsetX = (canvasRect.width - width * scale) / 2;
  const offsetY = (canvasRect.height - height * scale) / 2;

  const tx = (x) => offsetX + x * scale;
  const ty = (y) => offsetY + y * scale;
  const ts = (s) => s * scale;

  // Clear
  ctx.clearRect(0, 0, canvas.width, canvas.height);

  // Lane
  ctx.fillStyle = '#5f5e5a';
  ctx.fillRect(tx(laneX), ty(laneY), ts(laneW), ts(laneH));

  // Lane center line (dashed)
  ctx.strokeStyle = '#d3d1c7';
  ctx.lineWidth = ts(2);
  ctx.setLineDash([ts(14), ts(10)]);
  ctx.beginPath();
  ctx.moveTo(tx(laneX), ty(laneY + laneH / 2));
  ctx.lineTo(tx(laneX + laneW), ty(laneY + laneH / 2));
  ctx.stroke();
  ctx.setLineDash([]);

  // Slots
  slots.forEach((slot, i) => {
    const occupied = currentFrame && currentFrame[i];
    const x = tx(slot.x);
    const y = ty(slot.y);
    const w = ts(slot.w);
    const h = ts(slot.h);
    const r = Math.min(ts(12), Math.min(w, h) * 0.15);

    // Slot rectangle
    ctx.beginPath();
    ctx.roundRect(x, y, w, h, r);
    ctx.fillStyle = occupied ? '#ef4444' : '#22c55e';
    ctx.fill();
    ctx.strokeStyle = '#fff';
    ctx.lineWidth = Math.max(ts(1.5), 1);
    ctx.stroke();

    // Car icon if occupied
    if (occupied) {
      drawCar(ctx, slot, x, y, w, h, ts);
    }

    // Slot label
    const fontSize = Math.max(ts(14), 12);
    ctx.font = `bold ${fontSize}px 'Space Grotesk', -apple-system, BlinkMacSystemFont, 'Segoe UI', sans-serif`;
    ctx.fillStyle = '#fff';
    ctx.textAlign = 'center';
    ctx.textBaseline = 'middle';
    ctx.fillText(slot.id, x + w / 2, y + h / 2);
  });

  // Route to nearest vacant
  const nearest = findNearestVacant();
  if (nearest) {
    drawRoute(nearest, tx, ty, ts, scale);
  }

  // Entrance "You" dot
  drawEntrance(tx, ty, ts);

  // Entrance/Exit labels
  const labelFontSize = Math.max(ts(11), 10);
  ctx.font = `bold ${labelFontSize}px 'Space Grotesk', -apple-system, BlinkMacSystemFont, 'Segoe UI', sans-serif`;
  ctx.fillStyle = '#fff';
  ctx.textAlign = 'center';

  // "You" label
  ctx.fillText('You', tx(entranceX) - ts(30), ty(entranceY) + ts(14));
  // "Entrance" label above lane
  ctx.fillText('Entrance', tx(entranceX) - ts(30), ty(laneY) - ts(20));
  // "Exit" label
  ctx.fillText('Exit', tx(exitX) - ts(30), ty(exitY) + ts(14));
}

function drawCar(ctx, slot, x, y, w, h, ts) {
  const cx = x + w / 2;
  const carW = ts(48);
  const carH = ts(50);
  const carX = cx - carW / 2;
  const carY = slot.facingDown ? y + ts(26) : y + h - ts(26) - carH;

  // Car body
  ctx.beginPath();
  const carR = Math.min(ts(14), Math.min(carW, carH) * 0.2);
  ctx.roundRect(carX, carY, carW, carH, carR);
  ctx.fillStyle = '#fecaca';
  ctx.fill();

  // Car glass
  const glassW = ts(32);
  const glassH = ts(13);
  const glassX = cx - glassW / 2;
  const glassY = slot.facingDown ? carY + ts(7) : carY + carH - glassH - ts(7);
  ctx.beginPath();
  const glassR = Math.min(ts(5), Math.min(glassW, glassH) * 0.2);
  ctx.roundRect(glassX, glassY, glassW, glassH, glassR);
  ctx.fillStyle = '#b91c1c';
  ctx.fill();
}

function findNearestVacant() {
  if (!layout || !currentFrame) return null;
  const { slots, entranceX, entranceY, laneY, laneH } = layout;
  const midY = laneY + laneH / 2;

  let best = null;
  let bestDist = Infinity;

  slots.forEach((slot, i) => {
    if (currentFrame[i]) return; // occupied
    const cx = slot.x + slot.w / 2;
    const cy = slot.y + slot.h / 2;
    // Manhattan distance: entrance -> lane center -> slot center
    const dist = Math.abs(cx - entranceX) +
                 Math.abs(entranceY - midY) +
                 Math.abs(cy - midY);
    if (dist < bestDist) {
      bestDist = dist;
      best = slot;
    }
  });

  return best;
}

function drawRoute(slot, tx, ty, ts, scale) {
  const { entranceX, entranceY, laneY, laneH } = layout;
  const midY = laneY + laneH / 2;
  const slotCx = slot.x + slot.w / 2;
  const slotCy = slot.y + slot.h / 2;
  const slotAboveLane = slotCy < midY;

  const arrowLen = ts(12);
  const arrowHalfW = ts(7);
  const tipY = slotCy;
  const baseY = slotAboveLane ? tipY + arrowLen : tipY - arrowLen;

  // Route line
  ctx.strokeStyle = '#00e5c7';
  ctx.lineWidth = ts(5);
  ctx.lineCap = 'round';
  ctx.lineJoin = 'round';
  ctx.setLineDash([ts(2), ts(10)]);

  ctx.beginPath();
  ctx.moveTo(tx(entranceX), ty(entranceY));
  if (entranceY !== midY) {
    ctx.lineTo(tx(entranceX), ty(midY));
  }
  ctx.lineTo(tx(slotCx), ty(midY));
  ctx.lineTo(tx(slotCx), ty(baseY));
  ctx.stroke();
  ctx.setLineDash([]);

  // Arrow head
  ctx.fillStyle = '#00e5c7';
  ctx.beginPath();
  ctx.moveTo(tx(slotCx), ty(tipY));
  ctx.lineTo(tx(slotCx) - arrowHalfW, ty(baseY));
  ctx.lineTo(tx(slotCx) + arrowHalfW, ty(baseY));
  ctx.closePath();
  ctx.fill();
}

function drawEntrance(tx, ty, ts) {
  const { entranceX, entranceY } = layout;
  const r = ts(10);
  const x = tx(entranceX);
  const y = ty(entranceY);

  // Outer glow
  ctx.beginPath();
  ctx.arc(x, y, r + ts(4), 0, Math.PI * 2);
  ctx.fillStyle = 'rgba(59,130,246,0.15)';
  ctx.fill();

  // White ring
  ctx.beginPath();
  ctx.arc(x, y, r + ts(2), 0, Math.PI * 2);
  ctx.strokeStyle = '#fff';
  ctx.lineWidth = ts(2);
  ctx.stroke();

  // Blue dot
  ctx.beginPath();
  ctx.arc(x, y, r, 0, Math.PI * 2);
  ctx.fillStyle = '#3b82f6';
  ctx.fill();
}

// ─── Data Fetching ───────────────────────────────────────────────────────
async function fetchFrame() {
  try {
    const res = await fetch(FRAME_ENDPOINT, { cache: 'no-store' });
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    const text = await res.text();
    return parseFrame(text);
  } catch (e) {
    console.warn('Frame fetch failed:', e);
    return null;
  }
}

async function fetchStatusFallback() {
  try {
    const res = await fetch(STATUS_ENDPOINT, { cache: 'no-store' });
    if (!res.ok) return null;
    const data = await res.json();
    if (!data.slots || !Array.isArray(data.slots)) return null;
    return data.slots.map(s => s.occupied);
  } catch (e) {
    console.warn('Status fallback failed:', e);
    return null;
  }
}

// ─── UI Updates ──────────────────────────────────────────────────────────
function updateUI() {
  if (!currentFrame || !layout) return;

  const occupied = currentFrame.filter(Boolean).length;
  const total = currentFrame.length;
  const vacant = total - occupied;
  const percent = total > 0 ? Math.round((occupied / total) * 100) : 0;

  // Header stats
  els.statVacant.querySelector('.stat-value').textContent = vacant;
  els.statOccupied.querySelector('.stat-value').textContent = occupied;
  els.statVacant.hidden = false;
  els.statOccupied.hidden = false;

  // Metrics row
  els.metricTotal.textContent = total;
  els.metricVacant.textContent = vacant;
  els.metricOccupied.textContent = occupied;
  els.metricPercent.textContent = percent + '%';
  els.occupancyFill.style.width = percent + '%';

  // Route banner
  const nearest = findNearestVacant();
  if (nearest) {
    els.routeValue.textContent = nearest.id;
    els.routeValue.classList.remove('full');
    els.routeBanner.hidden = false;
  } else {
    els.routeValue.textContent = 'Lot Full';
    els.routeValue.classList.add('full');
    els.routeBanner.hidden = false;
  }

  // Slot summary
  els.slotSummary.textContent = `${vacant} of ${total} available`;

  // Slot grid
  renderSlotGrid();

  // Status
  const now = Date.now();
  const age = now - lastValidUpdate;
  if (age <= STALE_AFTER_MS) {
    setStatus('live', 'Live');
  } else if (age <= STALE_AFTER_MS * 3) {
    setStatus('stale', 'Stale');
  } else {
    setStatus('error', 'Disconnected');
  }
  els.lastUpdated.textContent = `Last update: ${formatTime(lastValidUpdate)}`;
  els.lastUpdated.dateTime = new Date(lastValidUpdate).toISOString();
}

function renderSlotGrid() {
  if (!layout || !currentFrame) return;

  els.slotGrid.innerHTML = '';
  layout.slots.forEach((slot, i) => {
    const occupied = currentFrame[i];
    const tile = document.createElement('article');
    tile.className = `slot-tile ${occupied ? 'occupied' : 'vacant'}`;
    tile.setAttribute('role', 'listitem');
    tile.innerHTML = `
      <span class="slot-name">${slot.id}</span>
      <span class="slot-state">${occupied ? 'Occupied' : 'Vacant'}</span>
    `;
    els.slotGrid.appendChild(tile);
  });
}

function renderMapAndUI() {
  renderMap();
  updateUI();
}

// ─── Legend Toggle ───────────────────────────────────────────────────────
function toggleLegend() {
  legendExpanded = !legendExpanded;
  els.legendToggle.setAttribute('aria-expanded', legendExpanded);
  els.legendPanel.hidden = !legendExpanded;
}

// ─── Polling Loop ────────────────────────────────────────────────────────
async function poll() {
  if (isPolling) return;
  isPolling = true;
  els.refreshBtn.classList.add('refreshing');

  try {
    let frame = await fetchFrame();

    // Fallback to /api/client/status if frame is empty/old
    if (!frame) {
      frame = await fetchStatusFallback();
    }

    if (frame) {
      if (frame.length !== layout.slots.length) {
        console.warn('Frame length mismatch, ignoring');
      } else {
        currentFrame = frame;
        lastValidUpdate = Date.now();
      }
    }

    renderMapAndUI();
  } catch (e) {
    console.error('Poll error:', e);
  } finally {
    isPolling = false;
    els.refreshBtn.classList.remove('refreshing');
    if (pollTimer) clearTimeout(pollTimer);
    pollTimer = setTimeout(poll, POLL_INTERVAL_MS);
  }
}

function stopPolling() {
  if (pollTimer) {
    clearTimeout(pollTimer);
    pollTimer = null;
  }
}

// ─── Initialization ──────────────────────────────────────────────────────
async function init() {
  setStatus('connecting', 'Connecting…');
  showEmpty('Loading lot layout…');

  try {
    layout = await fetchLayout();
    setupCanvas();

    // Initial frame fetch
    let frame = await fetchFrame();
    if (!frame) {
      frame = await fetchStatusFallback();
    }
    if (frame && frame.length === layout.slots.length) {
      currentFrame = frame;
      lastValidUpdate = Date.now();
    }

    renderMapAndUI();

    // Legend toggle
    els.legendToggle.addEventListener('click', toggleLegend);

    // Start polling
    poll();

    // Manual refresh button
    els.refreshBtn.addEventListener('click', () => {
      if (!isPolling) poll();
    });

    // Visibility change handling
    document.addEventListener('visibilitychange', () => {
      if (document.visibilityState === 'visible') {
        poll();
      } else {
        stopPolling();
      }
    });

    // Prevent pull-to-refresh on mobile (optional, can be removed if needed)
    // document.body.addEventListener('touchmove', e => {}, { passive: true });

  } catch (e) {
    console.error('Init failed:', e);
    showError('Failed to initialize dashboard. Check console for details.');
  }
}

// ─── Start ───────────────────────────────────────────────────────────────
if (document.readyState === 'loading') {
  document.addEventListener('DOMContentLoaded', init);
} else {
  init();
}