/* ==========================================================================
   Grill Monitor — vanilla JS dashboard for the ToGrill / Firebase RTDB bridge.

   Sections
     1. Config & boot
     2. Channels, data store & state
     3. Auth
     4. Live telemetry, status & control
     5. History load + live append
     6. View building (dynamic bucketing) & canvas chart
     7. Sensor grid
     8. Target control
     9. Retention fallback
    10. Errors

   No build step and no chart library: the chart is drawn on a canvas, so the
   page's only dependency is the Firebase SDK.
   ========================================================================== */

(function () {
  'use strict';

  /* ======================================================================
     1. Config & boot
     ====================================================================== */

  var DEFAULT_DEVICE_ID = 'grill-01';
  var HISTORY_WINDOW_S = 86400;   // 24h is all the device keeps
  var ONLINE_TIMEOUT_S = 30;      // lastSeen older than this => offline
  var TICK_MS = 5000;             // re-evaluate "online" / relative times
  var PURGE_LIMIT = 500;          // max keys removed per retention pass
  var TARGET_MIN = 0;
  var TARGET_MAX = 300;
  var MIN_SPAN_MS = 5 * 60 * 1000;             // deepest zoom: 5 minutes
  var MAX_SPAN_MS = HISTORY_WINDOW_S * 1000;   // widest: the whole window

  // Registered before the boot checks, so a failed boot still gets updates.
  if ('serviceWorker' in navigator) {
    navigator.serviceWorker.register('/sw.js').catch(function (err) {
      console.warn('service worker not registered:', err);
    });
  }

  function $(id) { return document.getElementById(id); }
  function show(el, visible) { if (el) el.hidden = !visible; }

  function bootError(message) {
    var msg = $('boot-error-msg');
    if (msg) msg.textContent = message;
    show($('boot-error'), true);
    show($('auth-screen'), false);
    show($('dashboard'), false);
  }

  if (typeof firebase === 'undefined' || !firebase.initializeApp) {
    bootError('The Firebase SDK did not load. Check the network connection — ' +
              'this page pulls the SDK from gstatic.com.');
    return;
  }

  if (!window.firebaseConfig || !window.firebaseConfig.databaseURL) {
    bootError('Missing firebase-config.js. Copy web/firebase-config.js.example to ' +
              'web/firebase-config.js and fill in the values from the Firebase console.');
    return;
  }

  var params = new URLSearchParams(window.location.search);
  var deviceId = params.get('device') || window.defaultDeviceId || DEFAULT_DEVICE_ID;
  // Firebase keys cannot contain .#$[]/ — a bad id would build a broken ref.
  if (!/^[A-Za-z0-9_-]{1,64}$/.test(deviceId)) deviceId = DEFAULT_DEVICE_ID;

  firebase.initializeApp(window.firebaseConfig);
  var auth = firebase.auth();
  var db = firebase.database();
  var baseRef = db.ref('devices/' + deviceId);
  var refs = {
    telemetry: baseRef.child('telemetry'),
    status: baseRef.child('status'),
    control: baseRef.child('control'),
    history: baseRef.child('history')
  };

  document.title = 'Grill Monitor — ' + deviceId;
  $('devicePill').textContent = deviceId;
  $('auth-device').textContent = deviceId;

  /* ======================================================================
     2. Channels, data store & state
     ====================================================================== */

  // Order is the order of the 4x2 chip grid. `dev`/`ch` is where the value
  // lives in a telemetry or history record; dev1.ch3 is the grill/ambient
  // channel, the one the target drives.
  var CHANNELS = [
    { id: 'grill',  label: 'Grill',  color: '#10b981', dev: 'dev1', ch: 'ch3' },
    { id: 'target', label: 'Target', color: '#e2e8f0', isTarget: true },
    { id: 'd1p1',   label: 'D1·P1',  color: '#3b82f6', dev: 'dev1', ch: 'ch1' },
    { id: 'd1p2',   label: 'D1·P2',  color: '#f97316', dev: 'dev1', ch: 'ch2' },
    { id: 'd2p1',   label: 'D2·P1',  color: '#38bdf8', dev: 'dev2', ch: 'ch1' },
    { id: 'd2p2',   label: 'D2·P2',  color: '#ef4444', dev: 'dev2', ch: 'ch2' },
    { id: 'd2p3',   label: 'D2·P3',  color: '#14b8a6', dev: 'dev2', ch: 'ch3' },
    { id: 'd2p4',   label: 'D2·P4',  color: '#f59e0b', dev: 'dev2', ch: 'ch4' }
  ];

  var SERIES = CHANNELS.filter(function (c) { return !c.isTarget; });

  // Raw samples exactly as the device published them, one row per 10s window.
  var raw = { t: [] };
  SERIES.forEach(function (c) { raw[c.id] = []; });

  var visible = {};
  CHANNELS.forEach(function (c) { visible[c.id] = true; });

  var state = {
    sessionEpoch: 0,
    sessionActive: false,
    user: null,

    latest: {},          // id -> newest live reading (null when unplugged)
    telemetryTs: null,   // epoch seconds of the newest telemetry write
    lastSeen: null,
    rssi: null,
    target: null,
    targetMeta: null,
    accessError: null,

    spanMs: 6 * 3600 * 1000,
    endMs: null,         // right edge; null while following live
    following: true,
    mode: 'cursor',
    cursorIdx: null,

    pointerDown: false,
    panStartX: 0,
    panStartEndMs: 0,
    targetDirty: false
  };

  function clamp(v, lo, hi) { return Math.max(lo, Math.min(hi, v)); }
  function nowSec() { return Math.floor(Date.now() / 1000); }
  function num(v) { return typeof v === 'number' && isFinite(v) ? v : null; }

  function formatTime(ms) {
    var d = new Date(ms);
    var h = d.getHours();
    var m = String(d.getMinutes()).padStart(2, '0');
    var ampm = h >= 12 ? 'PM' : 'AM';
    h = h % 12 || 12;
    return h + ':' + m + ' ' + ampm;
  }

  function relativeAge(sec) {
    if (sec == null) return 'no data';
    var d = Math.max(0, nowSec() - sec);
    if (d < 60) return d + 's ago';
    if (d < 3600) return Math.floor(d / 60) + 'm ago';
    if (d < 86400) return Math.floor(d / 3600) + 'h ago';
    return Math.floor(d / 86400) + 'd ago';
  }

  var toastEl = $('toast');
  var toastTimer = null;
  function showToast(message, isError) {
    toastEl.textContent = message;
    toastEl.classList.toggle('is-error', !!isError);
    toastEl.classList.add('show');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(function () { toastEl.classList.remove('show'); }, 2600);
  }

  function latestMs() {
    if (raw.t.length) return raw.t[raw.t.length - 1];
    if (state.telemetryTs) return state.telemetryTs * 1000;
    return Date.now();
  }

  /* ======================================================================
     3. Auth
     ====================================================================== */

  var listeners = [];

  function listen(ref, event, handler, label) {
    var epoch = state.sessionEpoch;
    var cb = ref.on(event, function (snap) {
      if (epoch !== state.sessionEpoch) return;
      handler(snap.val());
    }, function (err) {
      if (epoch !== state.sessionEpoch) return;
      reportAccessError(label, err);
    });
    listeners.push({ ref: ref, event: event, cb: cb });
  }

  function startSession(user) {
    state.sessionEpoch++;
    state.sessionActive = true;
    state.user = user;
    state.accessError = null;

    show($('auth-screen'), false);
    show($('boot-error'), false);
    show($('dashboard'), true);

    listen(refs.telemetry, 'value', onTelemetry, 'telemetry');
    listen(refs.status, 'value', onStatus, 'status');
    listen(refs.control, 'value', onControl, 'the target');

    loadHistory();
    renderAll();
    requestAnimationFrame(resizeCanvas);
  }

  function stopSession() {
    state.sessionEpoch++;      // in-flight reads from the old session bail out
    state.sessionActive = false;
    state.user = null;

    listeners.forEach(function (l) { l.ref.off(l.event, l.cb); });
    listeners = [];

    raw.t.length = 0;
    SERIES.forEach(function (c) { raw[c.id].length = 0; });
    state.latest = {};
    state.telemetryTs = null;
    state.lastSeen = null;
    state.rssi = null;
    state.target = null;
    state.targetMeta = null;
    state.accessError = null;
    state.cursorIdx = null;
    state.following = true;
    state.endMs = null;
    state.targetDirty = false;

    show($('dashboard'), false);
    show($('auth-screen'), true);
    show($('auth-note'), false);
  }

  $('signInBtn').addEventListener('click', function () {
    var provider = new firebase.auth.GoogleAuthProvider();
    auth.signInWithPopup(provider).catch(function (err) {
      var note = $('auth-note');
      note.textContent = 'Sign-in failed: ' + ((err && err.message) || 'unknown error');
      show(note, true);
    });
  });

  $('signOutBtn').addEventListener('click', function () { auth.signOut(); });

  auth.onAuthStateChanged(function (user) {
    if (user) startSession(user);
    else stopSession();
  });

  /* ======================================================================
     4. Live telemetry, status & control
     ====================================================================== */

  function readRow(value) {
    var row = {};
    var v = value || {};
    SERIES.forEach(function (c) {
      var devNode = v[c.dev] || {};
      row[c.id] = num(devNode[c.ch]);
    });
    return row;
  }

  function onTelemetry(value) {
    if (!state.sessionActive) return;
    var v = value || {};
    state.latest = readRow(v);
    state.telemetryTs = num(v.timestamp);
    appendLivePoint();
    renderAll();
  }

  function onStatus(value) {
    if (!state.sessionActive) return;
    var v = value || {};
    state.lastSeen = num(v.lastSeen);
    state.rssi = num(v.rssi);
    renderStatusStrip();
  }

  function onControl(value) {
    if (!state.sessionActive) return;
    var v = value || {};
    state.target = num(v.target);
    state.targetMeta = {
      by: typeof v.updatedBy === 'string' ? v.updatedBy : null,
      at: num(v.updatedAt)
    };
    if (!state.targetDirty) syncTargetInputs(state.target);
    renderTargetMeta();
    renderSensorGrid();
    drawChart();
  }

  function renderStatusStrip() {
    var line = $('statusLine');
    var dot = $('liveDot');
    var text = $('statusText');

    // A rules rejection outranks staleness: "Offline" would be a lie about
    // the grill when the real problem is this account's access.
    if (state.accessError) {
      line.classList.add('is-error');
      dot.className = 'live-dot is-error';
      text.textContent = 'Access denied';
      return;
    }
    line.classList.remove('is-error');

    var age = state.lastSeen != null ? nowSec() - state.lastSeen : null;
    var online = age != null && age < ONLINE_TIMEOUT_S;
    var stale = age != null && !online && age < 300;

    dot.className = 'live-dot' + (online ? '' : stale ? ' is-stale' : ' is-offline');
    text.textContent = online ? 'Online' : state.lastSeen == null ? 'Connecting' : 'Offline';

    $('statusRssi').textContent = state.rssi != null ? state.rssi + ' dBm' : '-- dBm';
    $('statusAge').textContent = relativeAge(state.lastSeen);
  }

  setInterval(function () {
    if (!state.sessionActive) return;
    renderStatusStrip();
    renderTargetMeta();
    if (state.following) drawChart();
  }, TICK_MS);

  /* ======================================================================
     5. History load + live append
     ====================================================================== */

  function pushRow(tsSec, value) {
    var ms = tsSec * 1000;
    if (raw.t.length && ms <= raw.t[raw.t.length - 1]) return;  // dedupe
    var row = readRow(value);
    raw.t.push(ms);
    SERIES.forEach(function (c) { raw[c.id].push(row[c.id]); });
  }

  // The telemetry listener answers before the history query does, so by the
  // time history lands there are already one or two newer live points in the
  // arrays. Appending history behind them would be rejected as out of order,
  // so the history goes in first and the live points are replayed on top.
  function mergeHistory(entries) {
    var live = { t: raw.t.slice() };
    SERIES.forEach(function (c) { live[c.id] = raw[c.id].slice(); });

    raw.t.length = 0;
    SERIES.forEach(function (c) { raw[c.id].length = 0; });

    Object.keys(entries).sort().forEach(function (key) {
      var ts = parseInt(key, 10);
      if (isFinite(ts)) pushRow(ts, entries[key]);
    });

    for (var i = 0; i < live.t.length; i++) {
      var ms = live.t[i];
      if (raw.t.length && ms <= raw.t[raw.t.length - 1]) continue;
      raw.t.push(ms);
      SERIES.forEach(function (c) { raw[c.id].push(live[c.id][i]); });
    }
  }

  // The telemetry node is the newest 10s window, so it becomes a chart point
  // immediately instead of waiting for a history re-read.
  function appendLivePoint() {
    if (state.telemetryTs == null) return;
    var ms = state.telemetryTs * 1000;
    if (raw.t.length && ms <= raw.t[raw.t.length - 1]) return;
    raw.t.push(ms);
    SERIES.forEach(function (c) {
      raw[c.id].push(state.latest[c.id] != null ? state.latest[c.id] : null);
    });
    trimHistoryWindow();
  }

  function trimHistoryWindow() {
    var cutoff = Date.now() - HISTORY_WINDOW_S * 1000;
    var drop = 0;
    while (drop < raw.t.length && raw.t[drop] < cutoff) drop++;
    if (!drop) return;
    raw.t.splice(0, drop);
    SERIES.forEach(function (c) { raw[c.id].splice(0, drop); });
  }

  // One bounded read per session: keys are epoch seconds, so the 24h window
  // is a key range. Everything newer arrives on the telemetry listener.
  function loadHistory() {
    var epoch = state.sessionEpoch;
    var cutoff = nowSec() - HISTORY_WINDOW_S;

    refs.history.orderByKey().startAt(String(cutoff)).once('value').then(function (snap) {
      if (epoch !== state.sessionEpoch) return;
      mergeHistory(snap.val() || {});
      appendLivePoint();
      renderAll();
      resizeCanvas();
      purgeOldHistory(epoch);
    }).catch(function (err) {
      if (epoch !== state.sessionEpoch) return;
      reportAccessError('history', err);
    });
  }

  /* ======================================================================
     6. View building (dynamic bucketing) & canvas chart
     ====================================================================== */

  // Zoomed out, 10s samples are far denser than the pixels available, so the
  // window is averaged into buckets; zoom in and the bucket shrinks until the
  // chart is drawing the raw samples.
  function bucketMsFor(spanMs) {
    if (spanMs <= 3600 * 1000) return 10 * 1000;    // 1h  -> raw 10s
    if (spanMs <= 21600 * 1000) return 60 * 1000;   // 6h  -> 1 min
    return 300 * 1000;                               // 24h -> 5 min
  }

  function viewEndMs() { return state.following ? latestMs() : state.endMs; }

  function lowerBound(arr, value) {
    var lo = 0, hi = arr.length;
    while (lo < hi) {
      var mid = (lo + hi) >> 1;
      if (arr[mid] < value) lo = mid + 1;
      else hi = mid;
    }
    return lo;
  }

  // Bucketed arrays for the visible window. A bucket with no sample stays
  // null, which the renderer draws as a gap rather than a line through
  // nothing — an unplugged probe never becomes a flat line at zero.
  function buildView() {
    var endMs = viewEndMs();
    var startMs = endMs - state.spanMs;
    var bucketMs = bucketMsFor(state.spanMs);
    var count = Math.max(2, Math.round(state.spanMs / bucketMs));

    var times = new Array(count);
    var sums = {}, hits = {}, out = {};
    SERIES.forEach(function (c) {
      sums[c.id] = new Float64Array(count);
      hits[c.id] = new Int32Array(count);
      out[c.id] = new Array(count).fill(null);
    });
    for (var j = 0; j < count; j++) times[j] = startMs + (j + 0.5) * bucketMs;

    for (var i = lowerBound(raw.t, startMs); i < raw.t.length; i++) {
      var t = raw.t[i];
      if (t > endMs) break;
      var b = Math.floor((t - startMs) / bucketMs);
      if (b < 0 || b >= count) continue;
      for (var k = 0; k < SERIES.length; k++) {
        var id = SERIES[k].id;
        var v = raw[id][i];
        if (v == null) continue;
        sums[id][b] += v;
        hits[id][b]++;
      }
    }

    SERIES.forEach(function (c) {
      for (var b = 0; b < count; b++) {
        if (hits[c.id][b]) out[c.id][b] = sums[c.id][b] / hits[c.id][b];
      }
    });

    return { times: times, series: out, count: count, bucketMs: bucketMs };
  }

  var canvasWrap = $('canvasWrap');
  var canvas = $('tempChart');
  var ctx = canvas.getContext('2d');
  var chartHint = $('chartHint');
  var liveResetBtn = $('liveResetBtn');
  var zoomInBtn = $('zoomInBtn');
  var zoomOutBtn = $('zoomOutBtn');

  var PAD = { top: 18, right: 12, bottom: 24, left: 38 };
  var cssWidth = 360;
  var cssHeight = 200;
  var lastView = null;

  function resizeCanvas() {
    var rect = canvasWrap.getBoundingClientRect();
    if (rect.width < 10 || rect.height < 10) return;
    cssWidth = rect.width;
    cssHeight = rect.height;
    var dpr = window.devicePixelRatio || 1;
    canvas.width = Math.round(cssWidth * dpr);
    canvas.height = Math.round(cssHeight * dpr);
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    drawChart();
  }

  function updateLiveButton() {
    var atLive = state.following && state.cursorIdx === null;
    liveResetBtn.classList.toggle('is-live', atLive);
    liveResetBtn.textContent = atLive ? '● Live' : '↺ Live';
  }

  function updateZoomButtons() {
    zoomInBtn.disabled = state.spanMs <= MIN_SPAN_MS;
    zoomOutBtn.disabled = state.spanMs >= MAX_SPAN_MS;
  }

  function drawChart() {
    var plotW = Math.max(10, cssWidth - PAD.left - PAD.right);
    var plotH = Math.max(10, cssHeight - PAD.top - PAD.bottom);
    var view = buildView();
    lastView = view;

    // Auto-scale Y across the visible channels only, so hiding the grill
    // rescales to the food probes instead of flattening them.
    var minY = Infinity, maxY = -Infinity;
    CHANNELS.forEach(function (ch) {
      if (!visible[ch.id]) return;
      if (ch.isTarget) {
        if (state.target == null) return;
        if (state.target < minY) minY = state.target;
        if (state.target > maxY) maxY = state.target;
        return;
      }
      var arr = view.series[ch.id];
      for (var i = 0; i < view.count; i++) {
        var v = arr[i];
        if (v == null) continue;
        if (v < minY) minY = v;
        if (v > maxY) maxY = v;
      }
    });

    if (!isFinite(minY) || !isFinite(maxY)) { minY = 10; maxY = 45; }

    var span = Math.max(4, maxY - minY);
    var yMin = Math.floor(minY - span * 0.12);
    var yMax = Math.ceil(maxY + span * 0.12);
    var yRange = Math.max(1, yMax - yMin);

    var xFor = function (idx) { return PAD.left + (idx / Math.max(1, view.count - 1)) * plotW; };
    var yFor = function (val) { return PAD.top + plotH - ((val - yMin) / yRange) * plotH; };

    ctx.clearRect(0, 0, cssWidth, cssHeight);

    var yTicks = 4;
    ctx.font = '10px ui-monospace, SFMono-Regular, Menlo, monospace';
    ctx.textBaseline = 'middle';
    for (var i = 0; i <= yTicks; i++) {
      var val = yMin + (yRange * i) / yTicks;
      var y = yFor(val);
      ctx.strokeStyle = 'rgba(255, 255, 255, 0.06)';
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.moveTo(PAD.left, y);
      ctx.lineTo(PAD.left + plotW, y);
      ctx.stroke();
      ctx.fillStyle = '#6b7280';
      ctx.textAlign = 'right';
      ctx.fillText(Math.round(val) + '°', PAD.left - 6, y);
    }

    var xTicks = 4;
    ctx.textBaseline = 'top';
    ctx.fillStyle = '#6b7280';
    for (var n = 0; n <= xTicks; n++) {
      var idx = Math.round((view.count - 1) * n / xTicks);
      var x = xFor(idx);
      ctx.strokeStyle = 'rgba(255, 255, 255, 0.04)';
      ctx.beginPath();
      ctx.moveTo(x, PAD.top);
      ctx.lineTo(x, PAD.top + plotH);
      ctx.stroke();
      if (n === 0) ctx.textAlign = 'left';
      else if (n === xTicks) ctx.textAlign = 'right';
      else ctx.textAlign = 'center';
      ctx.fillText(formatTime(view.times[idx]), x, PAD.top + plotH + 7);
    }

    ctx.save();
    ctx.beginPath();
    ctx.rect(PAD.left, PAD.top, plotW, plotH);
    ctx.clip();

    CHANNELS.forEach(function (ch) {
      if (ch.isTarget || !visible[ch.id]) return;
      var arr = view.series[ch.id];
      ctx.strokeStyle = ch.color;
      ctx.lineWidth = ch.id === 'grill' ? 2.5 : 1.85;
      ctx.lineJoin = 'round';
      ctx.lineCap = 'round';
      ctx.setLineDash([]);
      ctx.beginPath();
      var started = false;
      for (var i = 0; i < view.count; i++) {
        var v = arr[i];
        if (v == null) { started = false; continue; }
        var x = xFor(i), y = yFor(v);
        if (!started) { ctx.moveTo(x, y); started = true; }
        else ctx.lineTo(x, y);
      }
      ctx.stroke();
    });

    // Target: one dashed horizontal line at the value the controller holds.
    if (visible.target && state.target != null) {
      var ty = yFor(state.target);
      ctx.strokeStyle = '#e2e8f0';
      ctx.lineWidth = 1.6;
      ctx.setLineDash([5, 5]);
      ctx.beginPath();
      ctx.moveTo(PAD.left, ty);
      ctx.lineTo(PAD.left + plotW, ty);
      ctx.stroke();
      ctx.setLineDash([]);
    }

    ctx.restore();

    if (state.cursorIdx !== null && state.cursorIdx >= 0 && state.cursorIdx < view.count) {
      var cx = xFor(state.cursorIdx);
      ctx.strokeStyle = 'rgba(255, 255, 255, 0.45)';
      ctx.lineWidth = 1;
      ctx.setLineDash([3, 3]);
      ctx.beginPath();
      ctx.moveTo(cx, PAD.top);
      ctx.lineTo(cx, PAD.top + plotH);
      ctx.stroke();
      ctx.setLineDash([]);

      CHANNELS.forEach(function (ch) {
        if (!visible[ch.id]) return;
        var v = ch.isTarget ? state.target : view.series[ch.id][state.cursorIdx];
        if (v == null) return;
        var cy = yFor(v);
        if (cy < PAD.top - 4 || cy > PAD.top + plotH + 4) return;
        ctx.fillStyle = ch.color;
        ctx.beginPath();
        ctx.arc(cx, cy, 4, 0, Math.PI * 2);
        ctx.fill();
        ctx.strokeStyle = '#0a0a0c';
        ctx.lineWidth = 1.5;
        ctx.stroke();
      });

      var label = formatTime(view.times[state.cursorIdx]);
      ctx.font = 'bold 10px ui-monospace, SFMono-Regular, Menlo, monospace';
      var pillW = ctx.measureText(label).width + 12;
      var pillH = 17;
      var pillX = clamp(cx - pillW / 2, PAD.left, PAD.left + plotW - pillW);
      ctx.fillStyle = '#3b82f6';
      ctx.beginPath();
      if (ctx.roundRect) ctx.roundRect(pillX, 1, pillW, pillH, 5);
      else ctx.rect(pillX, 1, pillW, pillH);
      ctx.fill();
      ctx.fillStyle = '#ffffff';
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      ctx.fillText(label, pillX + pillW / 2, 1 + pillH / 2 + 0.5);
    }

    updateLiveButton();
    updateZoomButtons();
  }

  /* --- pointer: crosshair & pan --- */

  function indexFromClientX(clientX) {
    var rect = canvas.getBoundingClientRect();
    var plotW = Math.max(1, cssWidth - PAD.left - PAD.right);
    var ratio = clamp((clientX - rect.left - PAD.left) / plotW, 0, 1);
    var count = lastView ? lastView.count : 2;
    return Math.round(ratio * (count - 1));
  }

  canvas.addEventListener('pointerdown', function (e) {
    state.pointerDown = true;
    try { canvas.setPointerCapture(e.pointerId); } catch (_) {}
    if (state.mode === 'cursor') {
      state.cursorIdx = indexFromClientX(e.clientX);
      renderSensorGrid();
      drawChart();
    } else {
      state.panStartX = e.clientX;
      state.panStartEndMs = viewEndMs();
    }
  });

  canvas.addEventListener('pointermove', function (e) {
    if (state.mode === 'cursor') {
      if (!state.pointerDown && e.pointerType !== 'mouse') return;
      state.cursorIdx = indexFromClientX(e.clientX);
      renderSensorGrid();
      drawChart();
      return;
    }
    if (!state.pointerDown) return;
    var plotW = Math.max(1, cssWidth - PAD.left - PAD.right);
    var deltaMs = -((e.clientX - state.panStartX) / plotW) * state.spanMs;
    setEndMs(state.panStartEndMs + deltaMs);
    drawChart();
  });

  function endPointer(e) {
    state.pointerDown = false;
    try {
      if (e && canvas.hasPointerCapture && canvas.hasPointerCapture(e.pointerId)) {
        canvas.releasePointerCapture(e.pointerId);
      }
    } catch (_) {}
  }

  canvas.addEventListener('pointerup', endPointer);
  canvas.addEventListener('pointercancel', endPointer);
  canvas.addEventListener('pointerleave', function (e) {
    if (state.mode === 'cursor' && e.pointerType === 'mouse' && !state.pointerDown) {
      state.cursorIdx = null;
      renderSensorGrid();
      drawChart();
    }
  });

  // Panning back to the newest sample re-arms live following, so the window
  // keeps sliding instead of drifting into empty future space.
  function setEndMs(ms) {
    var newest = latestMs();
    var oldest = raw.t.length ? raw.t[0] : newest - MAX_SPAN_MS;
    var floor = Math.min(oldest + state.spanMs, newest);
    var end = clamp(ms, floor, newest);
    if (newest - end < bucketMsFor(state.spanMs)) {
      state.following = true;
      state.endMs = null;
    } else {
      state.following = false;
      state.endMs = end;
    }
  }

  /* --- toolbar --- */

  var rangeButtons = document.querySelectorAll('[data-range]');
  var modeButtons = document.querySelectorAll('[data-mode]');

  rangeButtons.forEach(function (btn) {
    btn.addEventListener('click', function () {
      rangeButtons.forEach(function (b) { b.classList.remove('active'); });
      btn.classList.add('active');
      state.spanMs = Number(btn.dataset.range) * 1000;
      state.following = true;
      state.endMs = null;
      state.cursorIdx = null;
      renderSensorGrid();
      drawChart();
    });
  });

  modeButtons.forEach(function (btn) {
    btn.addEventListener('click', function () {
      modeButtons.forEach(function (b) { b.classList.remove('active'); });
      btn.classList.add('active');
      state.mode = btn.dataset.mode;
      canvas.classList.toggle('mode-pan', state.mode === 'pan');
      chartHint.textContent = state.mode === 'pan' ? 'Drag to pan time' : 'Drag for crosshair';
    });
  });

  liveResetBtn.addEventListener('click', function () {
    state.following = true;
    state.endMs = null;
    state.cursorIdx = null;
    renderSensorGrid();
    drawChart();
  });

  function applyZoom(factor) {
    var anchorEnd = viewEndMs();
    state.spanMs = clamp(Math.round(state.spanMs * factor), MIN_SPAN_MS, MAX_SPAN_MS);
    // A range button stays lit only while it still matches the window.
    rangeButtons.forEach(function (b) {
      b.classList.toggle('active', Number(b.dataset.range) * 1000 === state.spanMs);
    });
    if (!state.following) setEndMs(anchorEnd);
    state.cursorIdx = null;
    renderSensorGrid();
    drawChart();
  }

  zoomInBtn.addEventListener('click', function () { applyZoom(0.65); });
  zoomOutBtn.addEventListener('click', function () { applyZoom(1.5); });

  /* ======================================================================
     7. Sensor grid
     ====================================================================== */

  var sensorGrid = $('sensorGrid');
  var gridTimestamp = $('gridTimestamp');

  function renderSensorGrid() {
    var scrubbing = state.cursorIdx !== null && lastView !== null;

    if (scrubbing) {
      gridTimestamp.textContent = formatTime(lastView.times[state.cursorIdx]);
    } else if (state.telemetryTs != null) {
      gridTimestamp.textContent = 'LIVE · ' + formatTime(state.telemetryTs * 1000);
    } else {
      gridTimestamp.textContent = 'LIVE';
    }
    gridTimestamp.classList.toggle('scrubbing', scrubbing);

    sensorGrid.innerHTML = '';

    CHANNELS.forEach(function (ch) {
      var value;
      if (ch.isTarget) value = state.target;
      else if (scrubbing) value = lastView.series[ch.id][state.cursorIdx];
      else value = state.latest[ch.id] != null ? state.latest[ch.id] : null;

      var btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'sensor-chip' +
        (visible[ch.id] ? '' : ' hidden-channel') +
        (scrubbing && visible[ch.id] ? ' scrub-active' : '');
      btn.setAttribute('aria-pressed', String(visible[ch.id]));
      btn.title = 'Toggle ' + ch.label;

      var row = document.createElement('span');
      row.className = 'chip-label-row';
      var dot = document.createElement('span');
      dot.className = ch.isTarget ? 'chip-dot dashed' : 'chip-dot';
      if (!ch.isTarget) dot.style.backgroundColor = ch.color;
      var name = document.createElement('span');
      name.className = 'chip-name';
      name.textContent = ch.label;
      row.appendChild(dot);
      row.appendChild(name);

      var val = document.createElement('span');
      val.className = 'chip-value' + (value == null ? ' disconnected' : '');
      val.textContent = value == null ? '--' : value.toFixed(1) + '°C';

      btn.appendChild(row);
      btn.appendChild(val);

      btn.addEventListener('click', function () {
        visible[ch.id] = !visible[ch.id];
        renderSensorGrid();
        drawChart();
      });

      sensorGrid.appendChild(btn);
    });
  }

  /* ======================================================================
     8. Target control
     ====================================================================== */

  var targetInput = $('targetInput');
  var targetSlider = $('targetSlider');
  var saveTargetBtn = $('saveTargetBtn');
  var targetMetaEl = $('targetMeta');

  function syncTargetInputs(value) {
    if (value == null) return;
    var rounded = String(Math.round(value));
    targetInput.value = rounded;
    targetSlider.value = rounded;
  }

  function renderTargetMeta() {
    if (state.target == null) {
      targetMetaEl.textContent = 'not set yet';
      return;
    }
    var meta = state.targetMeta || {};
    var who = meta.by ? meta.by.split('@')[0] : 'device';
    targetMetaEl.textContent = 'by ' + who + ' · ' + relativeAge(meta.at);
  }

  targetSlider.addEventListener('input', function (e) {
    state.targetDirty = true;
    targetInput.value = e.target.value;
  });

  targetInput.addEventListener('input', function (e) {
    state.targetDirty = true;
    if (e.target.value !== '') targetSlider.value = e.target.value;
  });

  targetInput.addEventListener('keydown', function (e) {
    if (e.key === 'Enter') { e.preventDefault(); saveTarget(); }
  });

  var savedTimer = null;
  function saveTarget() {
    var rawValue = String(targetInput.value).trim();
    var v = Number(rawValue);

    if (rawValue === '' || !isFinite(v)) {
      showToast('Enter a number between ' + TARGET_MIN + ' and ' + TARGET_MAX + ' °C', true);
      return;
    }
    if (v < TARGET_MIN || v > TARGET_MAX) {
      showToast('Target must be between ' + TARGET_MIN + ' and ' + TARGET_MAX + ' °C', true);
      return;
    }

    var value = Math.round(v * 10) / 10;
    var user = state.user;

    saveTargetBtn.disabled = true;
    refs.control.update({
      target: value,
      updatedAt: nowSec(),
      updatedBy: (user && (user.email || user.uid)) || 'unknown'
    }).then(function () {
      state.targetDirty = false;
      syncTargetInputs(value);
      saveTargetBtn.textContent = 'Saved ✓';
      saveTargetBtn.classList.add('saved');
      showToast('Target saved: ' + value.toFixed(1) + ' °C');
      clearTimeout(savedTimer);
      savedTimer = setTimeout(function () {
        saveTargetBtn.textContent = 'Save';
        saveTargetBtn.classList.remove('saved');
      }, 1600);
    }).catch(function (err) {
      showToast('Could not save: ' + ((err && err.message) || 'unknown error'), true);
    }).then(function () {
      saveTargetBtn.disabled = false;
    });
  }

  saveTargetBtn.addEventListener('click', saveTarget);

  /* ======================================================================
     9. Retention fallback
     ====================================================================== */

  // The device prunes its own history; this only covers what it missed while
  // offline or mid-reboot. The rules allow deletes here and nothing else.
  function purgeOldHistory(epoch) {
    var cutoff = nowSec() - HISTORY_WINDOW_S;
    refs.history.orderByKey().endAt(String(cutoff)).limitToFirst(PURGE_LIMIT)
      .once('value').then(function (snap) {
        if (epoch !== state.sessionEpoch) return;
        var stale = snap.val();
        if (!stale) return;
        var updates = {};
        Object.keys(stale).forEach(function (key) { updates[key] = null; });
        var n = Object.keys(updates).length;
        if (!n) return;
        return refs.history.update(updates).then(function () {
          console.info('pruned ' + n + ' history keys older than 24h');
        });
      }).catch(function (err) {
        console.warn('history prune skipped:', (err && err.message) || err);
      });
  }

  /* ======================================================================
     10. Errors
     ====================================================================== */

  function reportAccessError(label, err) {
    var code = ((err && (err.code || err.message)) || '').toString().toLowerCase();
    var denied = code.indexOf('permission_denied') !== -1 || code.indexOf('permission denied') !== -1;
    var who = state.user && state.user.email ? state.user.email : 'this account';

    state.accessError = denied
      ? 'Permission denied reading ' + label + ' for "' + deviceId + '". ' + who +
        ' is signed in but the database rules do not grant it access — check the ' +
        'email allowlist in database.rules.json and that the device id is right.'
      : 'Could not read ' + label + ': ' + ((err && err.message) || 'unknown error');

    renderStatusStrip();
    showToast(state.accessError, true);
  }

  /* ====================================================================== */

  function renderAll() {
    renderStatusStrip();
    renderTargetMeta();
    renderSensorGrid();
    drawChart();
  }

  if (typeof ResizeObserver !== 'undefined') {
    new ResizeObserver(function () { resizeCanvas(); }).observe(canvasWrap);
  }
  window.addEventListener('resize', resizeCanvas);

  renderSensorGrid();
  updateZoomButtons();
  updateLiveButton();
})();
