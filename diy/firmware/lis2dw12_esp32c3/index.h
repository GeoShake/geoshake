const char HTML_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>Seismo Alert - Local Seismic Monitor</title>
<script src="https://cdn.jsdelivr.net/npm/chart.js"></script>
<style>
  :root {
    --bg: #070b14;
    --panel-bg: #0f172a;
    --card-bg: #1e293b;
    --border: #334155;
    --accent: #38bdf8;
    --text: #f8fafc;
    --text-muted: #94a3b8;
    --light: #22c55e;
    --moderate: #eab308;
    --strong: #f97316;
    --very-strong: #ef4444;
  }
  * { box-sizing: border-box; }
  body {
    font-family: system-ui, -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
    background: var(--bg);
    color: var(--text);
    margin: 0;
    padding: 16px;
    display: flex;
    flex-direction: column;
    align-items: center;
    min-height: 100vh;
  }
  .wrapper { width: 100%; max-width: 1280px; }
  header {
    display: flex;
    justify-content: space-between;
    align-items: center;
    background: var(--panel-bg);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 16px 24px;
    margin-bottom: 16px;
    box-shadow: 0 10px 15px -3px rgba(0, 0, 0, 0.3);
  }
  .brand { display: flex; align-items: center; gap: 12px; }
  .logo-icon { font-size: 2rem; }
  h1 { font-size: 1.5rem; margin: 0; color: var(--accent); font-weight: 800; letter-spacing: 0.05em; }
  .subtitle { font-size: 0.85rem; color: var(--text-muted); margin: 2px 0 0 0; }
  .status-badge {
    display: flex; align-items: center; gap: 8px;
    background: rgba(34, 197, 94, 0.15);
    border: 1px solid rgba(34, 197, 94, 0.4);
    padding: 6px 14px; border-radius: 20px;
    font-size: 0.85rem; font-weight: 600; color: var(--light);
  }
  .pulse-dot {
    width: 10px; height: 10px; background-color: var(--light);
    border-radius: 50%; box-shadow: 0 0 10px var(--light);
    animation: pulse 1.5s infinite;
  }
  @keyframes pulse {
    0% { transform: scale(0.9); opacity: 0.7; }
    50% { transform: scale(1.3); opacity: 1; }
    100% { transform: scale(0.9); opacity: 0.7; }
  }
  .grid-container {
    display: grid; grid-template-columns: 1fr; gap: 16px;
  }
  @media(min-width: 1024px) {
    .grid-container { grid-template-columns: 380px 1fr; }
  }
  .panel {
    background: var(--panel-bg); border: 1px solid var(--border);
    border-radius: 12px; padding: 20px; box-shadow: 0 4px 6px -1px rgba(0, 0, 0, 0.2);
  }
  .panel-title {
    font-size: 0.95rem; font-weight: 700; margin-bottom: 14px;
    color: var(--text-muted); text-transform: uppercase; letter-spacing: 0.08em;
    display: flex; justify-content: space-between; align-items: center;
  }
  .sim-grid { display: grid; grid-template-columns: repeat(2, 1fr); gap: 8px; margin-bottom: 12px; }
  button {
    background: var(--card-bg); color: var(--text); border: 1px solid var(--border);
    padding: 10px 12px; border-radius: 8px; cursor: pointer; font-weight: 600; font-size: 0.85rem;
    transition: all 0.2s ease; display: flex; align-items: center; justify-content: center; gap: 6px;
  }
  button:hover { background: #334155; border-color: var(--accent); transform: translateY(-1px); }
  button.danger { background: rgba(239, 68, 68, 0.15); border-color: rgba(239, 68, 68, 0.4); color: #fca5a5; }
  button.danger:hover { background: rgba(239, 68, 68, 0.3); }
  .history-list { max-height: 480px; overflow-y: auto; padding-right: 4px; }
  .history-list::-webkit-scrollbar { width: 6px; }
  .history-list::-webkit-scrollbar-thumb { background: var(--border); border-radius: 3px; }
  .event-card {
    background: var(--card-bg); border: 1px solid var(--border); border-radius: 10px;
    padding: 12px 16px; margin-bottom: 10px; cursor: pointer; border-left: 6px solid #64748b;
    transition: all 0.15s ease;
  }
  .event-card:hover { background: #253349; border-color: var(--accent); transform: translateX(3px); }
  .event-card.Light { border-color: var(--light); }
  .event-card.Moderate { border-color: var(--moderate); }
  .event-card.Strong { border-color: var(--strong); }
  .event-card.Very { border-color: var(--very-strong); }
  .row { display: flex; justify-content: space-between; align-items: center; }
  .badge { font-weight: 700; font-size: 0.95rem; }
  .Light-text { color: var(--light); }
  .Moderate-text { color: var(--moderate); }
  .Strong-text { color: var(--strong); }
  .Very-text { color: var(--very-strong); }
  .chart-panel { display: flex; flex-direction: column; height: 100%; }
  .chart-header { display: flex; justify-content: space-between; align-items: center; margin-bottom: 12px; }
  .chart-title { font-weight: 700; font-size: 1.05rem; color: var(--accent); }
  .close-btn { background: transparent; border: none; color: var(--text-muted); font-size: 1.4rem; cursor: pointer; padding: 0 6px; }
  .close-btn:hover { color: var(--text); background: transparent; transform: none; }
  .chart-wrapper {
    position: relative; flex-grow: 1; min-height: 320px; background: var(--card-bg);
    border: 1px solid var(--border); border-radius: 10px; padding: 12px;
    display: flex; align-items: center; justify-content: center;
  }
  .empty-state { text-align: center; padding: 40px; color: var(--text-muted); font-style: italic; }
  footer { margin-top: 16px; text-align: center; font-size: 0.8rem; color: var(--text-muted); }
</style>
<style>
  /* Minimal theme */
  :root { --bg:#0b0d10; --panel-bg:#12151a; --card-bg:#1a1e24; --border:transparent; --accent:#e8eaed; --text:#e8eaed; --text-muted:#8b929c; }
  body { align-items:stretch; padding:14px; }
  body > * { width:100%; max-width:560px; margin-left:auto; margin-right:auto; }
  header, .panel { border:0; border-radius:20px; box-shadow:none; }
  header { padding:18px 20px; }
  .logo-icon, .subtitle { display:none; }
  h1 { font-size:1.35rem; font-weight:600; letter-spacing:0; }
  .grid-container { grid-template-columns:minmax(0,1fr) !important; }
  .wrapper, .grid-container, .grid-container *, .panel { min-width:0; }
  .sim-grid { grid-template-columns:repeat(2,minmax(0,1fr)); }
  .panel { width:100%; overflow-wrap:anywhere; }
  canvas { max-width:100%; }
  .panel-title { font-size:.8rem; font-weight:600; letter-spacing:.02em; text-transform:none; }
  button { border:0; border-radius:12px; font-weight:500; }
  .status-badge { border:0; background:transparent; }
</style>
</head>
<body>
<div class="wrapper">
  <header>
    <div class="brand">
      <div class="logo-icon">&#128200;</div>
      <div>
        <h1>Seismo Alert</h1>
        <div class="subtitle">Local seismic monitor</div>
      </div>
    </div>
    <div class="status-badge">
      <div class="pulse-dot"></div>
      <span>ONLINE</span>
    </div>
  </header>


  <div class="panel" style="margin-bottom:16px;">
    <div class="panel-title">
      <span>24/7 Seismogram</span>
      <span id="sgInfo" style="text-transform:none; letter-spacing:0; font-weight:600;"></span>
    </div>
    <div style="display:flex; gap:8px; margin-bottom:12px; flex-wrap:wrap;">
      <button id="sgBtnlive" onclick="sgSetMode('live')">Live (20 s)</button>
      <button id="sgBtnmedium" onclick="sgSetMode('medium')">10 minutes</button>
      <button id="sgBtnlong" onclick="sgSetMode('long')">24 hours</button>
      <button onclick="location.href='/api/download'">Download 24 h image</button>
      <button onclick="fetch('/api/send')">Send to phone</button>
      <button id="sgBtnCleanup" onclick="sgToggleCleanup()">Noise cleanup</button>
    </div>
    <div style="background:var(--card-bg); border:1px solid var(--border); border-radius:10px; padding:8px;">
      <canvas id="sgCanvas" style="width:100%; height:240px; display:block;"></canvas>
    </div>
    
  </div>

  <div class="grid-container">
    <div style="display:flex; flex-direction:column; gap:16px;">
      <div class="panel">
        <div class="panel-title">Alert Simulator</div>
        <div class="sim-grid">
          <button onclick="simulate(10)">&#128994; Light (10 mg)</button>
          <button onclick="simulate(32)">&#128993; Moderate (32 mg)</button>
          <button onclick="simulate(95)">&#128992; Strong (95 mg)</button>
          <button onclick="simulate(210)">&#128308; Very strong (210 mg)</button>
        </div>
      </div>

      <div class="panel">
        <div class="panel-title">Sensor (live)</div>
        <div id="sensorStatus" style="font-size:0.9rem; font-weight:600; margin-bottom:6px;">Checking sensor...</div>
        <div id="sensorDetails" style="font-size:0.8rem; color:var(--text-muted); line-height:1.5;"></div>
      </div>

      <div class="panel">
        <div class="panel-title">Siren</div>
        <div id="muteStatus" style="font-size:0.85rem; color:var(--text-muted); margin-bottom:10px;">Checking status...</div>
        <div class="sim-grid">
          <button onclick="muteSiren(10)">&#128263; Mute 10 min</button>
          <button onclick="muteSiren(60)">&#128263; Mute 1 h</button>
        </div>
        <button onclick="muteSiren(0)" style="width:100%;">&#128266; Enable siren</button>
      </div>

      <div class="panel" style="flex-grow:1;">
        <div class="panel-title">
          <span>Event History</span>
          <button class="danger" onclick="clearAll()" style="padding:4px 8px; font-size:0.75rem;">Clear</button>
        </div>
        <div id="eventList" class="history-list">
          <div class="empty-state">Loading events...</div>
        </div>
      </div>
    </div>

    <div class="panel chart-panel">
      <div class="chart-header">
        <div id="chartTitle" class="chart-title">Select an event from the history to view its waveform</div>
        <button id="closeBtn" class="close-btn" style="display:none;" onclick="closeChart()">&times;</button>
      </div>
      <div class="chart-wrapper">
        <div id="chartPlaceholder" class="empty-state">
          <div style="font-size:2.5rem; margin-bottom:8px;">&#128202;</div>
          <div>Waveform view inactive<br><span style="font-size:0.8rem;">Tap an event in the history</span></div>
        </div>
        <canvas id="waveChart" style="max-height:360px;"></canvas>
      </div>
    </div>
  </div>

  <footer>
    Seismo Alert &bull; Direct connection to the device over the local network
  </footer>
</div>

<script>
let chartInstance = null;

async function loadEvents() {
  try {
    const res = await fetch('/api/events');
    const data = await res.json();
    const container = document.getElementById('eventList');
    
    if (!data.length) {
      container.innerHTML = '<div class="empty-state">No seismic events recorded.</div>';
      return;
    }
    
    container.innerHTML = '';
    data.forEach(s => {
      const cssClass = s.level.split(' ')[0];
      const card = document.createElement('div');
      card.className = `event-card ${cssClass}`;
      card.innerHTML = `
      <div class="row">
        <span class="badge ${cssClass}-text">${s.level}</span>
        <span style="font-weight:700;">&#9889; ${s.peak} mg</span>
      </div>
      <div style="color:var(--text-muted); font-size:0.8rem; margin-top:6px; display:flex; justify-content:space-between;">
        <span>${s.date}</span>
        <span style="color:var(--accent);">Waveform &rarr;</span>
      </div>`;
      card.onclick = () => showWaveform(s);
      container.appendChild(card);
    });
  } catch (err) {
    document.getElementById('eventList').innerHTML = '<div class="empty-state" style="color:#fca5a5;">Could not reach the ESP32.</div>';
  }
}

function showWaveform(s) {
  document.getElementById('chartPlaceholder').style.display = 'none';
  document.getElementById('closeBtn').style.display = 'block';
  document.getElementById('chartTitle').innerText = `Waveform: ${s.level} — ${s.peak} mg (${s.date})`;
  
  const ctx = document.getElementById('waveChart').getContext('2d');
  if (chartInstance) chartInstance.destroy();
  
  chartInstance = new Chart(ctx, {
    type: 'line',
    data: {
      labels: s.waveform.map((_, i) => (i * 0.02).toFixed(2) + 's'),
      datasets: [{
        label: 'Ground acceleration (mg)',
        data: s.waveform,
        borderColor: '#38bdf8',
        backgroundColor: 'rgba(56, 189, 248, 0.1)',
        borderWidth: 2,
        pointRadius: 0,
        fill: true,
        tension: 0.2
      }]
    },
    options: {
      responsive: true,
      maintainAspectRatio: false,
      scales: {
        x: { ticks: { color: '#94a3b8', font: { size: 11 } }, grid: { color: '#334155' } },
        y: { ticks: { color: '#94a3b8', font: { size: 11 } }, grid: { color: '#334155' }, title: { display: true, text: 'Acceleration (mg)', color: '#94a3b8' } }
      }
    }
  });
}

function closeChart() {
  if (chartInstance) { chartInstance.destroy(); chartInstance = null; }
  document.getElementById('chartPlaceholder').style.display = 'block';
  document.getElementById('closeBtn').style.display = 'none';
  document.getElementById('chartTitle').innerText = 'Select an event from the history to view its waveform';
}

async function simulate(mg) {
  await fetch('/api/simulate?mg=' + mg);
  setTimeout(loadEvents, 6000);
}

async function clearAll() {
  if (confirm("Delete all recorded events?")) {
    await fetch('/api/clear');
    closeChart();
    loadEvents();
  }
}

async function loadStatus() {
  try {
    const res = await fetch('/api/status');
    const e = await res.json();
    const sensorEl = document.getElementById('sensorStatus');
    const detailEl = document.getElementById('sensorDetails');
    if (e.sensorOk) {
      sensorEl.innerText = 'Sensor OK: ' + e.sensor;
      sensorEl.style.color = '#86efac';
    } else {
      sensorEl.innerText = 'Sensor fault: ' + e.sensorState;
      sensorEl.style.color = '#fca5a5';
    }
    // Threshold and cleanup values come from the firmware
    if (e.staMin) SG_THRESHOLD_MG = e.staMin;
    if (e.floorPct) sgFloor = { pct: e.floorPct, factor: e.floorFactor, max: e.floorMax };
    detailEl.innerText = 'Current motion: ' + e.mg + ' mg\n' +
      'STA: ' + e.sta + ' mg · Ratio STA/LTA: ' + e.ratio + ' · LTA: ' + e.lta + ' mg\n' +
      'Chip ID: ' + e.id + ' · address ' + e.address + '\n' +
      'I2C devices: ' + e.scan + '\n' +
      'Samples: ' + e.samples + ' · errors: ' + e.errors + ' · alerts: ' + e.alerts;
    const txt = document.getElementById('muteStatus');
    if (e.muted) {
      txt.innerText = 'Muted: re-enables in ' + Math.ceil(e.remaining / 60) + ' min';
      txt.style.color = '#fca5a5';
    } else {
      txt.innerText = 'Siren armed: sounds on a detected event';
      txt.style.color = '#86efac';
    }
  } catch (err) {
    document.getElementById('muteStatus').innerText = 'No connection to the ESP32';
  }
}

async function muteSiren(min) {
  await fetch('/api/mute?min=' + min);
  loadStatus();
}


// 24/7 seismogram
let sgCurrentMode = 'live';
let SG_THRESHOLD_MG = 2.4;
let sgFloor = { pct: 50, factor: 1.5, max: 5 };
let sgCleanup = false;
let sgZoom = false;   // toggled by tapping the graph
const SG_LABELS = { live: ['-20 s', '-10 s'], medium: ['-10 min', '-5 min'], long: ['-24 h', '-12 h'] };

function sgSetMode(m) {
  sgCurrentMode = m;
  ['live', 'medium', 'long'].forEach(function (k) {
    const b = document.getElementById('sgBtn' + k);
    b.style.borderColor = (k === m) ? 'var(--accent)' : 'var(--border)';
    b.style.background = (k === m) ? '#334155' : 'var(--card-bg)';
  });
  sgLoad();
}

function sgToggleCleanup() {
  sgCleanup = !sgCleanup;
  document.getElementById('sgBtnCleanup').style.background = sgCleanup ? '#334155' : 'var(--card-bg)';
  sgLoad();
}

document.getElementById('sgCanvas').onclick = function () {
  sgZoom = !sgZoom;
  sgLoad();
};

async function sgLoad() {
  const mode = sgCurrentMode;
  try {
    const res = await fetch('/api/seismogram?r=' + mode + (sgCleanup ? '&clean=1' : ''), { cache: 'no-store' });
    const step = parseInt(res.headers.get('X-Step-Ms')) || 1000;
    const buf = await res.arrayBuffer();
    if (mode !== sgCurrentMode) return;
    sgDraw(new DataView(buf), step, mode);
  } catch (err) {
    document.getElementById('sgInfo').innerText = 'No connection to the ESP32';
  }
}

function sgDraw(dv, stepMs, mode) {
  const cv = document.getElementById('sgCanvas');
  const dpr = window.devicePixelRatio || 1;
  const W = cv.clientWidth, H = cv.clientHeight;
  cv.width = Math.round(W * dpr);
  cv.height = Math.round(H * dpr);
  const c = cv.getContext('2d');
  c.setTransform(dpr, 0, 0, dpr, 0, 0);
  c.clearRect(0, 0, W, H);

  const n = dv.byteLength / 2;
  const padLeft = 44, padRight = 8, padTop = 8, padBottom = 24;
  const plotWidth = W - padLeft - padRight;
  const midY = padTop + (H - padTop - padBottom) / 2;
  const colMax = new Array(plotWidth).fill(-1);
  const colAlert = new Array(plotWidth).fill(false);
  let peak = 0, peakIdx = -1;

  // Sorted window values, used for the noise floor and zoom
  const values = [];
  for (let i = 0; i < n; i++) {
    const v = dv.getUint16(i * 2, true);
    if (v !== 0xFFFF) values.push((v & 0x7FFF) / 10);
  }
  values.sort(function (a, b) { return a - b; });
  const percentile = function (p) {
    return values.length ? values[Math.min(values.length - 1, Math.floor(values.length * p / 100))] : 0;
  };
  const cutoff = sgCleanup ? Math.min(percentile(sgFloor.pct) * sgFloor.factor, sgFloor.max) : 0;

  for (let i = 0; i < n; i++) {
    const v = dv.getUint16(i * 2, true);
    if (v === 0xFFFF) continue;
    const mg = (v & 0x7FFF) / 10;
    const x = Math.min(plotWidth - 1, Math.floor(i * plotWidth / n));
    const visible = (mg <= cutoff && !(v & 0x8000)) ? 0 : mg;
    if (visible > colMax[x]) colMax[x] = visible;
    if (v & 0x8000) colAlert[x] = true;
    if (mg > peak) { peak = mg; peakIdx = i; }
  }
  let ymax = Math.max(20, peak * 1.15);
  ymax = Math.ceil(ymax / 10) * 10;
  // Zoomed: isolated peaks are clipped so they do not flatten the trace
  if (sgZoom) ymax = Math.ceil(Math.max(4, percentile(95) * 1.5));
  const yScale = (midY - padTop) / ymax;

  c.fillStyle = '#94a3b8';
  c.font = '11px system-ui, sans-serif';
  c.textBaseline = 'middle';
  c.textAlign = 'right';
  c.fillText('+' + ymax, padLeft - 6, padTop + 6);
  c.fillText('0', padLeft - 6, midY);
  c.fillText('-' + ymax, padLeft - 6, H - padBottom - 6);
  c.strokeStyle = '#334155';
  c.lineWidth = 1;
  c.beginPath(); c.moveTo(padLeft, midY); c.lineTo(W - padRight, midY); c.stroke();

  c.setLineDash([4, 4]);
  c.strokeStyle = '#eab308';
  [SG_THRESHOLD_MG, -SG_THRESHOLD_MG].forEach(function (u) {
    const y = midY - u * yScale;
    c.beginPath(); c.moveTo(padLeft, y); c.lineTo(W - padRight, y); c.stroke();
  });
  c.setLineDash([]);

  for (let x = 0; x < plotWidth; x++) {
    const mg = colMax[x];
    if (mg < 0) continue;
    const px = padLeft + x + 0.5;
    const barHeight = Math.max(1, Math.min(mg, ymax) * yScale);
    c.strokeStyle = colAlert[x] ? '#ef4444' : (mg >= SG_THRESHOLD_MG ? '#f97316' : '#38bdf8');
    c.lineWidth = colAlert[x] ? 2 : 1;
    c.beginPath(); c.moveTo(px, midY - barHeight); c.lineTo(px, midY + barHeight); c.stroke();
  }

  c.fillStyle = '#94a3b8';
  c.textBaseline = 'alphabetic';
  c.textAlign = 'left';
  c.fillText(SG_LABELS[mode][0], padLeft, H - 6);
  c.textAlign = 'center';
  c.fillText(SG_LABELS[mode][1], padLeft + plotWidth / 2, H - 6);
  c.textAlign = 'right';
  c.fillText('now', W - padRight, H - 6);

  const info = document.getElementById('sgInfo');
  if (peakIdx >= 0) {
    const ago = Math.round((n - peakIdx) * stepMs / 1000);
    const txt = ago < 90 ? ago + ' s' : (ago < 5400 ? Math.round(ago / 60) + ' min' : (ago / 3600).toFixed(1) + ' h');
    info.innerText = 'Peak: ' + peak.toFixed(1) + ' mg (' + txt + ' ago)' + (sgZoom ? ' · zoom' : '');
  } else {
    info.innerText = 'No data yet';
  }
}

sgSetMode('live');
loadEvents();
loadStatus();
setInterval(loadEvents, 5000);
setInterval(loadStatus, 1500);
let sgTick = 0;
setInterval(function () {
  sgTick++;
  const every = { live: 1, medium: 3, long: 15 }[sgCurrentMode];
  if (sgTick % every === 0) sgLoad();
}, 1000);
</script>
</body>
</html>
)rawliteral";
