/**
 * Conveyor Control — Clean ESP32-C3 USB-C Web Serial Controller
 */

const state = {
  connected: false,
  transport: null,       // 'bridge' | 'webserial' | null
  portName: null,
  telemetryConfirmed: false,
  telemetryCheckTimer: null,
  eventSource: null,
  port: null,
  reader: null,
  writer: null,
  reading: false,

  isRunning: false,
  isEStopped: false,
  direction: 'FWD',      // 'FWD' | 'REV'
  targetSpeed: 50,       // 0 - 100%
  actualSpeed: 0,        // 0 - 100%
  pwmDuty: 0,            // 0 - 255

  // Timed Run
  timerActive: false,
  timerStartMs: 0,
  timerTotalMs: 0,

  // Hardware Pins
  driverMode: 3,
  pinIN1: 4,
  pinIN2: 5,
  pinENA: 6,

  // Animation
  beltOffset: 0,
  rollerAngle: 0
};

// ===================== USB-C CONNECTION (BRIDGE + WEB SERIAL) ===============
async function isBridgeAvailable() {
  if (location.protocol === 'file:') return false;
  try {
    const res = await fetch('/api/ports', { cache: 'no-store' });
    return res.ok;
  } catch (_) {
    return false;
  }
}

async function toggleConnection() {
  if (state.connected) {
    await disconnectSerial();
    return;
  }

  // 1. Prefer Local USB-C Serial Bridge (works in Firefox, Chrome, Edge, Safari)
  if (await isBridgeAvailable()) {
    await connectViaBridge();
    return;
  }

  // 2. Fallback to browser Web Serial API (Chrome / Edge / Brave)
  if (!('serial' in navigator)) {
    alert('Please start server.py (or open in Chrome/Edge/Brave for Web Serial).');
    return;
  }

  try {
    const port = await navigator.serial.requestPort();
    await port.open({ baudRate: 115200 });

    state.port = port;
    state.transport = 'webserial';
    state.portName = 'USB-C';
    state.connected = true;
    state.telemetryConfirmed = false;
    updateUI();

    const encoder = new TextEncoderStream();
    encoder.readable.pipeTo(port.writable);
    state.writer = encoder.writable.getWriter();

    readSerialLoop(port);
    scheduleInitialSync();
  } catch (err) {
    console.warn('Serial connection cancelled or failed:', err);
  }
}

async function connectViaBridge() {
  try {
    const res = await fetch('/api/connect', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({})
    });
    const data = await res.json();
    if (!res.ok || !data.ok) {
      alert(data.error || 'Could not open ESP32-C3 USB-C port.');
      return;
    }

    state.transport = 'bridge';
    state.portName = data.port || '/dev/ttyACM0';
    state.connected = true;
    state.telemetryConfirmed = false;

    const es = new EventSource('/api/stream');
    state.eventSource = es;

    es.addEventListener('serial', evt => {
      parseTelemetry(evt.data);
    });

    es.addEventListener('status', evt => {
      try {
        const info = JSON.parse(evt.data);
        if (!info.connected && state.connected) {
          disconnectSerial();
        }
      } catch (_) {}
    });

    es.onerror = () => {
      if (state.connected && es.readyState === EventSource.CLOSED) {
        disconnectSerial();
      }
    };

    updateUI();
    scheduleInitialSync();
  } catch (err) {
    alert(`Failed to reach local USB-C bridge: ${err.message}`);
  }
}

function scheduleInitialSync() {
  clearTimeout(state.telemetryCheckTimer);
  setTimeout(async () => {
    await sendCmd(`PINS:${state.driverMode},${state.pinIN1},${state.pinIN2},${state.pinENA},7`);
    await sendCmd(`SPD:${state.targetSpeed}`);
    await sendCmd(`DIR:${state.direction}`);
    await sendCmd('STATUS');
  }, 250);

  state.telemetryCheckTimer = setTimeout(() => {
    if (state.connected && !state.telemetryConfirmed) {
      updateUI();
    }
  }, 1800);
}

async function disconnectSerial() {
  clearTimeout(state.telemetryCheckTimer);
  state.reading = false;

  if (state.transport === 'bridge') {
    if (state.eventSource) {
      state.eventSource.close();
      state.eventSource = null;
    }
    try {
      await fetch('/api/disconnect', { method: 'POST' });
    } catch (_) {}
  } else {
    try {
      if (state.reader) { await state.reader.cancel(); state.reader = null; }
      if (state.writer) { await state.writer.close(); state.writer = null; }
      if (state.port) { await state.port.close(); state.port = null; }
    } catch (_) {}
  }

  state.connected = false;
  state.transport = null;
  state.portName = null;
  state.telemetryConfirmed = false;
  updateUI();
}

async function readSerialLoop(port) {
  state.reading = true;
  const decoder = new TextDecoderStream();
  const closed = port.readable.pipeTo(decoder.writable);
  const reader = decoder.readable.getReader();
  state.reader = reader;

  let buffer = '';
  try {
    while (state.reading) {
      const { value, done } = await reader.read();
      if (done) break;
      if (value) {
        buffer += value;
        const lines = buffer.split(/\r?\n/);
        buffer = lines.pop();
        for (const line of lines) {
          parseTelemetry(line.trim());
        }
      }
    }
  } catch (_) {
  } finally {
    reader.releaseLock();
    await closed.catch(() => {});
    if (state.connected) await disconnectSerial();
  }
}

let sendQueue = Promise.resolve();
let speedSendTimer = null;

async function sendCmd(cmd) {
  if (!state.connected) return;
  if (state.transport === 'bridge') {
    sendQueue = sendQueue.then(() =>
      fetch('/api/send', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ cmd })
      })
    ).catch(() => {});
    return sendQueue;
  } else if (state.writer) {
    sendQueue = sendQueue.then(() => state.writer.write(cmd + '\n')).catch(() => {});
    return sendQueue;
  }
}

function sendSpeedCmd(pct, immediate = false) {
  clearTimeout(speedSendTimer);
  if (immediate) {
    sendCmd(`SPD:${pct}`);
  } else {
    speedSendTimer = setTimeout(() => sendCmd(`SPD:${pct}`), 35);
  }
}

function parseTelemetry(line) {
  if (!line || !line.startsWith('{')) return;
  try {
    const data = JSON.parse(line);
    if (data.type === 'telemetry') {
      state.telemetryConfirmed = true;
      state.isRunning = Boolean(data.run);
      state.isEStopped = Boolean(data.estop);
      state.direction = data.dir === 'REV' ? 'REV' : 'FWD';
      state.actualSpeed = Number(data.actual) || 0;
      state.pwmDuty = Number(data.pwm) || 0;
      // Keep the slider in sync with the board's target speed (reconnect, multi-session edits)
      if (data.target !== undefined) state.targetSpeed = Math.max(0, Math.min(100, Math.round(Number(data.target))));
      updateUI();
    }
  } catch (_) {}
}

// ===================== CONVEYOR CONTROLS ====================================
function startBelt(fromTimer = false) {
  if (state.isEStopped) return;
  if (!fromTimer) cancelTimer();
  state.isRunning = true;
  sendSpeedCmd(state.targetSpeed, true);
  sendCmd('START');
  updateUI();
}

function stopBelt() {
  cancelTimer();
  state.isRunning = false;
  sendCmd('STOP');
  updateUI();
}

function toggleEStop() {
  if (!state.isEStopped) {
    cancelTimer();
    state.isEStopped = true;
    state.isRunning = false;
    state.actualSpeed = 0;
    state.pwmDuty = 0;
    sendCmd('ESTOP');
  } else {
    state.isEStopped = false;
    state.isRunning = false;
    sendCmd('RESET');
  }
  updateUI();
}

function setDirection(dir) {
  if (state.direction === dir) return;
  state.direction = dir;
  state.actualSpeed = 0;
  sendCmd(`DIR:${dir}`);
  updateUI();
}

function setSpeed(val, immediate = true) {
  const pct = Math.max(0, Math.min(100, Math.round(Number(val))));
  state.targetSpeed = pct;

  const slider = document.getElementById('speedSlider');
  slider.value = pct;
  slider.style.background = `linear-gradient(90deg, var(--primary) ${pct}%, var(--border) ${pct}%)`;
  document.getElementById('targetSpeedNum').textContent = pct;

  document.querySelectorAll('.preset-btn').forEach(btn => {
    btn.classList.toggle('active', Number(btn.dataset.speed) === pct);
  });

  sendSpeedCmd(pct, immediate);
}

function startTimedRun() {
  if (state.isEStopped) return;
  const sec = Math.max(1, Number(document.getElementById('timerSecInput').value) || 10);
  const ms = Math.round(sec * 1000);

  state.timerActive = true;
  state.timerStartMs = Date.now();
  state.timerTotalMs = ms;
  state.isRunning = true;

  sendCmd(`TIMER:${ms}`);
  updateUI();
}

function cancelTimer() {
  state.timerActive = false;
  document.getElementById('timerProgressWrap').classList.add('hidden');
  const badge = document.getElementById('timerStatusBadge');
  badge.textContent = 'Idle';
  badge.classList.remove('active');
}

// ===================== UI UPDATES ===========================================
function updateUI() {
  // Connection status
  const connDot = document.getElementById('connDot');
  const connLabel = document.getElementById('connLabel');
  const connectBtn = document.getElementById('connectBtn');

  if (state.connected) {
    connDot.classList.toggle('connected', state.telemetryConfirmed);
    connLabel.textContent = state.telemetryConfirmed
      ? `Connected (${state.portName || 'USB-C'})`
      : `Port open (${state.portName || 'USB-C'}) — Waiting for sketch...`;
    connectBtn.textContent = 'Disconnect';
    connectBtn.classList.add('is-connected');
  } else {
    connDot.classList.remove('connected');
    connLabel.textContent = 'Disconnected (Preview)';
    connectBtn.textContent = 'Connect USB-C';
    connectBtn.classList.remove('is-connected');
  }

  // Status text
  const statusText = document.getElementById('statusText');
  if (state.isEStopped) {
    statusText.textContent = 'Emergency Stop';
    statusText.className = 'metric-value status-estop';
  } else if (state.isRunning) {
    statusText.textContent = 'Running';
    statusText.className = 'metric-value status-running';
  } else {
    statusText.textContent = 'Stopped';
    statusText.className = 'metric-value status-idle';
  }

  // Drive & Direction buttons
  document.getElementById('startBtn').classList.toggle('is-active', state.isRunning && !state.isEStopped);
  document.getElementById('stopBtn').classList.toggle('is-active', !state.isRunning && !state.isEStopped);
  document.getElementById('estopBtn').classList.toggle('latched', state.isEStopped);
  document.getElementById('estopBtn').textContent = state.isEStopped ? 'Release Emergency Stop' : 'Emergency Stop';
  document.getElementById('estopBanner').classList.toggle('hidden', !state.isEStopped);

  document.getElementById('dirFwdBtn').classList.toggle('active', state.direction === 'FWD');
  document.getElementById('dirRevBtn').classList.toggle('active', state.direction === 'REV');
  document.getElementById('directionText').textContent = state.direction === 'FWD' ? 'Forward →' : '← Reverse';

  // Timer UI
  if (state.timerActive) {
    document.getElementById('timerProgressWrap').classList.remove('hidden');
    const badge = document.getElementById('timerStatusBadge');
    badge.textContent = 'Running';
    badge.classList.add('active');
  }

  // Belt speed UI — kept in sync when telemetry changes the target (reconnect, multi-session)
  const slider = document.getElementById('speedSlider');
  if (Number(slider.value) !== state.targetSpeed) {
    slider.value = state.targetSpeed;
    slider.style.background = `linear-gradient(90deg, var(--primary) ${state.targetSpeed}%, var(--border) ${state.targetSpeed}%)`;
    document.getElementById('targetSpeedNum').textContent = state.targetSpeed;
    document.querySelectorAll('.preset-btn').forEach(btn => {
      btn.classList.toggle('active', Number(btn.dataset.speed) === state.targetSpeed);
    });
  }
}

// ===================== CLEAN CONVEYOR ANIMATION =============================
const canvas = document.getElementById('beltCanvas');
const ctx = canvas.getContext('2d');
let lastTime = performance.now();

function animate(now) {
  const dt = Math.min(0.1, (now - lastTime) / 1000);
  lastTime = now;

  // Simulate smooth speed ramping when in preview mode
  if (!state.connected) {
    const goal = (!state.isEStopped && state.isRunning) ? state.targetSpeed : 0;
    const rate = 120 * dt;
    if (state.actualSpeed < goal) state.actualSpeed = Math.min(goal, state.actualSpeed + rate);
    else if (state.actualSpeed > goal) state.actualSpeed = Math.max(goal, state.actualSpeed - rate);

    state.pwmDuty = state.actualSpeed <= 0.3 ? 0 : Math.round(135 + (state.actualSpeed / 100) * 120);
  }

  // Update timer progress
  if (state.timerActive) {
    const elapsed = Date.now() - state.timerStartMs;
    const rem = Math.max(0, state.timerTotalMs - elapsed);
    const pct = Math.min(100, (elapsed / state.timerTotalMs) * 100);
    document.getElementById('timerRemainingText').textContent = (rem / 1000).toFixed(1) + 's';
    document.getElementById('timerProgressBar').style.width = `${pct}%`;
    if (rem <= 0) {
      stopBelt();
    }
  }

  // Update live metrics
  document.getElementById('actualSpeedText').textContent = `${Math.round(state.actualSpeed)}%`;
  document.getElementById('pwmText').textContent = `${state.pwmDuty} / 255`;

  // Advance belt animation
  const dirSign = state.direction === 'FWD' ? 1 : -1;
  const speedPx = (state.actualSpeed / 100) * 180 * dirSign;
  state.beltOffset = (state.beltOffset + speedPx * dt) % 36;
  state.rollerAngle += (speedPx * dt) / 36;

  drawConveyor();
  requestAnimationFrame(animate);
}

function drawConveyor() {
  const W = canvas.width;
  const H = canvas.height;
  ctx.clearRect(0, 0, W, H);

  const leftX = 95;
  const rightX = W - 95;
  const centerY = H / 2 + 4;
  const radius = 38;
  const topY = centerY - radius;
  const botY = centerY + radius;

  // Inner chassis bar
  ctx.fillStyle = '#101319';
  ctx.strokeStyle = '#232836';
  ctx.lineWidth = 1.5;
  ctx.beginPath();
  ctx.roundRect(leftX, centerY - 18, rightX - leftX, 36, 8);
  ctx.fill();
  ctx.stroke();

  // Support rollers inside chassis
  for (let x = leftX + 85; x < rightX - 60; x += 85) {
    ctx.beginPath();
    ctx.arc(x, centerY, 7, 0, Math.PI * 2);
    ctx.fillStyle = '#1b1f2a';
    ctx.fill();
    ctx.strokeStyle = '#2e3547';
    ctx.stroke();
  }

  // Outer belt loop
  const activeColor = state.isEStopped ? '#ef4444' : (state.actualSpeed > 0.5 ? '#3b82f6' : '#32394c');
  ctx.strokeStyle = activeColor;
  ctx.lineWidth = 5;
  ctx.beginPath();
  ctx.arc(leftX, centerY, radius, Math.PI * 0.5, Math.PI * 1.5);
  ctx.lineTo(rightX, topY);
  ctx.arc(rightX, centerY, radius, Math.PI * 1.5, Math.PI * 0.5);
  ctx.lineTo(leftX, botY);
  ctx.closePath();
  ctx.stroke();

  // Moving cleats along top & bottom of belt
  const spacing = 36;
  const offset = ((state.beltOffset % spacing) + spacing) % spacing;
  ctx.fillStyle = state.actualSpeed > 0.5 ? '#60a5fa' : '#4b5563';

  for (let x = leftX + offset; x < rightX; x += spacing) {
    ctx.fillRect(x - 3, topY - 4, 6, 4);
    const bx = rightX - (x - leftX);
    ctx.fillRect(bx - 3, botY, 6, 4);
  }

  // Left & Right Pulleys
  drawRoller(leftX, centerY, radius - 5, state.rollerAngle, true);
  drawRoller(rightX, centerY, radius - 5, state.rollerAngle, false);
}

function drawRoller(cx, cy, r, angle, isDrive) {
  ctx.save();
  ctx.translate(cx, cy);
  ctx.rotate(angle);

  ctx.beginPath();
  ctx.arc(0, 0, r, 0, Math.PI * 2);
  ctx.fillStyle = '#161a24';
  ctx.fill();
  ctx.lineWidth = 2;
  ctx.strokeStyle = isDrive ? '#3b82f6' : '#32394c';
  ctx.stroke();

  for (let i = 0; i < 4; i++) {
    const a = (i * Math.PI) / 2;
    ctx.beginPath();
    ctx.moveTo(0, 0);
    ctx.lineTo(Math.cos(a) * (r - 3), Math.sin(a) * (r - 3));
    ctx.strokeStyle = '#262c3d';
    ctx.lineWidth = 2;
    ctx.stroke();
  }

  ctx.beginPath();
  ctx.arc(0, 0, 7, 0, Math.PI * 2);
  ctx.fillStyle = isDrive ? '#3b82f6' : '#6b7280';
  ctx.fill();
  ctx.restore();
}

// ===================== EVENT BINDINGS =======================================
document.getElementById('connectBtn').addEventListener('click', toggleConnection);
document.getElementById('startBtn').addEventListener('click', () => startBelt(false));
document.getElementById('stopBtn').addEventListener('click', stopBelt);
document.getElementById('estopBtn').addEventListener('click', toggleEStop);
document.getElementById('resetEstopBannerBtn').addEventListener('click', toggleEStop);

document.getElementById('dirFwdBtn').addEventListener('click', () => setDirection('FWD'));
document.getElementById('dirRevBtn').addEventListener('click', () => setDirection('REV'));

const speedSlider = document.getElementById('speedSlider');
speedSlider.addEventListener('input', e => setSpeed(e.target.value, false));
speedSlider.addEventListener('change', e => setSpeed(e.target.value, true));

document.querySelectorAll('.preset-btn').forEach(btn => {
  btn.addEventListener('click', () => setSpeed(btn.dataset.speed));
});

document.querySelectorAll('.time-chip').forEach(chip => {
  chip.addEventListener('click', () => {
    document.querySelectorAll('.time-chip').forEach(c => c.classList.remove('active'));
    chip.classList.add('active');
    document.getElementById('timerSecInput').value = chip.dataset.sec;
  });
});

document.getElementById('runTimerBtn').addEventListener('click', startTimedRun);

// Hardware Setup Modal
const setupModal = document.getElementById('setupModal');
document.getElementById('openSetupBtn').addEventListener('click', () => setupModal.classList.remove('hidden'));
document.getElementById('closeSetupBtn').addEventListener('click', () => setupModal.classList.add('hidden'));
setupModal.addEventListener('click', e => {
  if (e.target === setupModal) setupModal.classList.add('hidden');
});

document.getElementById('cfgDriverMode').addEventListener('change', e => {
  document.getElementById('enaFieldWrap').style.opacity = e.target.value === '3' ? '1' : '0.35';
});

document.getElementById('savePinsBtn').addEventListener('click', () => {
  state.driverMode = Number(document.getElementById('cfgDriverMode').value);
  state.pinIN1 = Number(document.getElementById('cfgPinIN1').value);
  state.pinIN2 = Number(document.getElementById('cfgPinIN2').value);
  state.pinENA = Number(document.getElementById('cfgPinENA').value);
  sendCmd(`PINS:${state.driverMode},${state.pinIN1},${state.pinIN2},${state.pinENA},7`);
  setupModal.classList.add('hidden');
});

document.getElementById('copyInoBtn').addEventListener('click', async () => {
  const btn = document.getElementById('copyInoBtn');
  try {
    const res = await fetch('esp32c3_conveyor/esp32c3_conveyor.ino');
    const txt = await res.text();
    await navigator.clipboard.writeText(txt);
    btn.textContent = 'Copied to Clipboard!';
    setTimeout(() => { btn.textContent = 'Copy Arduino Sketch (.ino)'; }, 2000);
  } catch (_) {}
});

// Keyboard shortcuts
window.addEventListener('keydown', e => {
  // When the Hardware Setup modal is open, Escape closes it — never fire belt controls
  const setupModal = document.getElementById('setupModal');
  if (setupModal && !setupModal.classList.contains('hidden')) {
    if (e.code === 'Escape') setupModal.classList.add('hidden');
    return;
  }
  if (['INPUT', 'SELECT'].includes(document.activeElement.tagName)) return;
  if (e.code === 'Space') {
    e.preventDefault();
    state.isRunning ? stopBelt() : startBelt(false);
  } else if (e.code === 'Escape') {
    e.preventDefault();
    toggleEStop();
  } else if (e.code === 'ArrowUp') {
    e.preventDefault();
    setSpeed(state.targetSpeed + 5);
  } else if (e.code === 'ArrowDown') {
    e.preventDefault();
    setSpeed(state.targetSpeed - 5);
  }
});

setSpeed(50);
updateUI();
requestAnimationFrame(animate);
