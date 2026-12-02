/* ============================================================================
 * Smart-Sanitation eSOS — 100% Offline Frontend Application
 * Zero External CDN Dependencies (Native Canvas 2D Charts + REST + WebSocket)
 * ============================================================================ */

(function () {
  'use strict';

  const TANK_MAX_CM = 13.5;
  const MAX_CHART_POINTS = 25;

  let activeView = 'dashboard';
  let targetNode = 'WC_01';
  let sidebarPinned = false;
  let sidebarHovered = false;
  let ws = null;
  let reconnectTimer = null;
  let filterDebounce = null;
  let dashRecentCache = [];
  let latestTableItems = [];
  let latestDataTimestampMs = null;

  const tableState = {
    node_code: 'ALL',
    status: 'all',
    sos: 'all',
    date_preset: 'all',
    from: '',
    to: '',
    search: '',
    min_water: '',
    min_nh3: '',
    min_h2s: '',
    sort_by: 'received_at',
    sort_dir: 'desc',
    page: 1,
    page_size: 25,
    total: 0,
  };

  const COLUMNS = [
    { key: 'received_at',     label: 'Waktu (WIB)',     visible: true },
    { key: 'sequence_no',     label: 'Seq #',           visible: true },
    { key: 'node_code',       label: 'Node',            visible: true },
    { key: 'water_level_cm',  label: 'Level Air (cm)',  visible: true },
    { key: 'ammonia_ppm',     label: 'Amonia NH3',      visible: true },
    { key: 'h2s_ppm',         label: 'H2S',             visible: true },
    { key: 'battery_voltage', label: 'Baterai / SCC',   visible: false },
    { key: 'status',          label: 'Status',          visible: true },
    { key: 'sos_triggered',   label: 'SOS',             visible: true },
    { key: 'action',          label: 'Aksi',            visible: true },
  ];

  // ==========================================================================
  // 1. NATIVE OFFLINE HIDPI CANVAS 2D LINE CHART (ZERO DEPENDENCIES)
  // ==========================================================================
  class OfflineLineChart {
    constructor(canvasId, tooltipId, config) {
      this.canvas = document.getElementById(canvasId);
      this.tooltip = document.getElementById(tooltipId);
      this.ctx = this.canvas ? this.canvas.getContext('2d') : null;
      this.series = config.series || []; // [{ name, color, fill, unit, data: [] }]
      this.labels = [];
      this.suggestedMax = config.suggestedMax || null;
      this.hoverIndex = -1;
      this.pad = { top: 14, right: 16, bottom: 30, left: 44 };

      if (this.canvas) {
        this.canvas.addEventListener('mousemove', (e) => this.onMouseMove(e));
        this.canvas.addEventListener('mouseleave', () => {
          this.hoverIndex = -1;
          if (this.tooltip) this.tooltip.classList.add('hidden');
          this.draw();
        });
        window.addEventListener('resize', () => this.draw());
      }
    }

    setData(labels, seriesValuesList) {
      this.labels = labels.slice(-MAX_CHART_POINTS);
      this.series.forEach((s, i) => {
        s.data = (seriesValuesList[i] || []).slice(-MAX_CHART_POINTS);
      });
      this.draw();
    }

    pushPoint(label, values) {
      this.labels.push(label);
      if (this.labels.length > MAX_CHART_POINTS) this.labels.shift();
      this.series.forEach((s, i) => {
        s.data.push(values[i]);
        if (s.data.length > MAX_CHART_POINTS) s.data.shift();
      });
      this.draw();
    }

    onMouseMove(e) {
      if (!this.canvas || this.labels.length === 0) return;
      const rect = this.canvas.getBoundingClientRect();
      const x = e.clientX - rect.left;
      const plotW = rect.width - this.pad.left - this.pad.right;
      if (plotW <= 0) return;

      const count = this.labels.length;
      let idx = 0;
      if (count > 1) {
        const rel = Math.max(0, Math.min(1, (x - this.pad.left) / plotW));
        idx = Math.round(rel * (count - 1));
      }
      this.hoverIndex = idx;
      this.draw();

      if (this.tooltip) {
        const lines = [`<strong>${this.labels[idx]} WIB</strong>`];
        this.series.forEach((s) => {
          const v = s.data[idx];
          const txt = v === null || v === undefined ? 'N/A' : `${Number(v).toFixed(2)} ${s.unit}`;
          lines.push(`${s.name}: ${txt}`);
        });
        this.tooltip.innerHTML = lines.join('<br>');
        const px = count === 1
          ? this.pad.left + plotW / 2
          : this.pad.left + (idx / (count - 1)) * plotW;
        this.tooltip.style.left = `${Math.max(70, Math.min(rect.width - 70, px))}px`;
        this.tooltip.style.top = `${Math.max(46, e.clientY - rect.top)}px`;
        this.tooltip.classList.remove('hidden');
      }
    }

    draw() {
      if (!this.canvas || !this.ctx) return;
      const rect = this.canvas.getBoundingClientRect();
      if (rect.width === 0 || rect.height === 0) return;

      const dpr = window.devicePixelRatio || 1;
      this.canvas.width = Math.round(rect.width * dpr);
      this.canvas.height = Math.round(rect.height * dpr);
      const ctx = this.ctx;
      ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

      const W = rect.width;
      const H = rect.height;
      const p = this.pad;
      const plotW = W - p.left - p.right;
      const plotH = H - p.top - p.bottom;

      ctx.clearRect(0, 0, W, H);

      // Compute Y max across all valid points
      let maxVal = this.suggestedMax || 10;
      let hasAnyValid = false;
      this.series.forEach((s) => {
        s.data.forEach((v) => {
          if (v !== null && v !== undefined && isFinite(v)) {
            hasAnyValid = true;
            if (v > maxVal) maxVal = v;
          }
        });
      });
      maxVal = maxVal <= 0 ? 10 : Math.ceil(maxVal * 1.15 * 10) / 10;

      // Grid lines & Y ticks
      const steps = 4;
      ctx.font = '10.5px "Segoe UI", sans-serif';
      ctx.textAlign = 'right';
      ctx.textBaseline = 'middle';

      for (let i = 0; i <= steps; i++) {
        const frac = i / steps;
        const y = p.top + plotH * (1 - frac);
        const val = maxVal * frac;

        ctx.strokeStyle = i === 0 ? '#CBD5E1' : '#E2E8F0';
        ctx.lineWidth = 1;
        ctx.setLineDash(i === 0 ? [] : [3, 3]);
        ctx.beginPath();
        ctx.moveTo(p.left, y);
        ctx.lineTo(W - p.right, y);
        ctx.stroke();

        ctx.fillStyle = '#64748B';
        ctx.fillText(val >= 10 ? val.toFixed(0) : val.toFixed(1), p.left - 8, y);
      }
      ctx.setLineDash([]);

      // Empty state message
      if (this.labels.length === 0 || !hasAnyValid) {
        ctx.fillStyle = '#94A3B8';
        ctx.font = '12px "Segoe UI", sans-serif';
        ctx.textAlign = 'center';
        ctx.textBaseline = 'middle';
        ctx.fillText(
          this.labels.length === 0
            ? 'Menunggu data telemetri...'
            : 'Sensor belum terbaca (nilai -1 / N/A)',
          p.left + plotW / 2,
          p.top + plotH / 2
        );
        return;
      }

      const n = this.labels.length;
      const xOf = (idx) => (n === 1 ? p.left + plotW / 2 : p.left + (idx / (n - 1)) * plotW);
      const yOf = (val) => p.top + plotH * (1 - Math.max(0, Math.min(1, val / maxVal)));

      // X-axis labels (max 6 labels)
      const labelStep = Math.max(1, Math.ceil(n / 6));
      ctx.fillStyle = '#64748B';
      ctx.font = '10px "Consolas", monospace';
      ctx.textAlign = 'center';
      ctx.textBaseline = 'top';
      for (let i = 0; i < n; i += labelStep) {
        ctx.fillText(this.labels[i], xOf(i), p.top + plotH + 8);
      }
      if (n > 1 && (n - 1) % labelStep !== 0) {
        ctx.fillText(this.labels[n - 1], xOf(n - 1), p.top + plotH + 8);
      }

      // Vertical hover crosshair
      if (this.hoverIndex >= 0 && this.hoverIndex < n) {
        const hx = xOf(this.hoverIndex);
        ctx.strokeStyle = 'rgba(15, 27, 61, 0.25)';
        ctx.lineWidth = 1;
        ctx.setLineDash([4, 3]);
        ctx.beginPath();
        ctx.moveTo(hx, p.top);
        ctx.lineTo(hx, p.top + plotH);
        ctx.stroke();
        ctx.setLineDash([]);
      }

      // Draw each series
      this.series.forEach((s) => {
        const pts = [];
        for (let i = 0; i < n; i++) {
          const v = s.data[i];
          if (v !== null && v !== undefined && isFinite(v)) {
            pts.push({ x: xOf(i), y: yOf(v), idx: i });
          }
        }
        if (pts.length === 0) return;

        // Area fill
        if (pts.length > 1) {
          ctx.fillStyle = s.fill;
          ctx.beginPath();
          ctx.moveTo(pts[0].x, p.top + plotH);
          pts.forEach((pt) => ctx.lineTo(pt.x, pt.y));
          ctx.lineTo(pts[pts.length - 1].x, p.top + plotH);
          ctx.closePath();
          ctx.fill();
        }

        // Line stroke
        ctx.strokeStyle = s.color;
        ctx.lineWidth = 2.2;
        ctx.lineJoin = 'round';
        ctx.lineCap = 'round';
        ctx.beginPath();
        pts.forEach((pt, idx) => {
          if (idx === 0) ctx.moveTo(pt.x, pt.y);
          else ctx.lineTo(pt.x, pt.y);
        });
        ctx.stroke();

        // Points
        pts.forEach((pt) => {
          const isHover = pt.idx === this.hoverIndex;
          ctx.fillStyle = isHover ? '#FFFFFF' : s.color;
          ctx.strokeStyle = s.color;
          ctx.lineWidth = isHover ? 2.5 : 1.5;
          ctx.beginPath();
          ctx.arc(pt.x, pt.y, isHover ? 4.5 : 2.8, 0, Math.PI * 2);
          ctx.fill();
          ctx.stroke();
        });
      });
    }
  }

  let gasChart = null;
  let waterChart = null;

  // ==========================================================================
  // 2. SIDEBAR & VIEW SWITCHING
  // ==========================================================================
  function renderSidebarState() {
    const sb = document.getElementById('app-sidebar');
    const icon = document.getElementById('sidebar-pin-icon');
    const open = sidebarPinned || sidebarHovered;
    sb.classList.toggle('is-open', open);
    if (icon) icon.style.transform = sidebarPinned ? 'rotate(180deg)' : 'rotate(0deg)';
  }

  window.setSidebarHover = function (val) {
    sidebarHovered = val;
    renderSidebarState();
  };

  window.toggleSidebarPin = function () {
    sidebarPinned = !sidebarPinned;
    renderSidebarState();
  };

  window.switchView = function (view) {
    activeView = view;
    const vDash = document.getElementById('view-dashboard');
    const vTable = document.getElementById('view-table');
    const nDash = document.getElementById('nav-dashboard');
    const nTable = document.getElementById('nav-table');
    const title = document.getElementById('topbar-title');

    if (view === 'dashboard') {
      vDash.classList.remove('hidden');
      vTable.classList.add('hidden');
      nDash.classList.add('active');
      nTable.classList.remove('active');
      title.innerText = 'Dashboard Monitoring';
      setTimeout(() => {
        if (gasChart) gasChart.draw();
        if (waterChart) waterChart.draw();
      }, 30);
    } else {
      vDash.classList.add('hidden');
      vTable.classList.remove('hidden');
      nTable.classList.add('active');
      nDash.classList.remove('active');
      title.innerText = 'Data Telemetri (PostgreSQL)';
      fetchTableRecords();
    }
  };

  // ==========================================================================
  // 3. FORMATTERS & CLASSIFIER
  // ==========================================================================
  function formatWIB(isoStr) {
    if (!isoStr) return '—';
    const d = new Date(isoStr);
    if (isNaN(d.getTime())) return isoStr;
    return d.toLocaleString('id-ID', {
      timeZone: 'Asia/Jakarta',
      year: 'numeric', month: '2-digit', day: '2-digit',
      hour: '2-digit', minute: '2-digit', second: '2-digit',
      hour12: false,
    }) + ' WIB';
  }

  function formatShortTime(isoStr) {
    const d = isoStr ? new Date(isoStr) : new Date();
    return d.toLocaleTimeString('id-ID', { timeZone: 'Asia/Jakarta', hour12: false });
  }

  function classifyRecord(rec) {
    const sos = rec.sos_triggered === true || rec.sos_triggered === 1;
    const w = Number(rec.water_level_cm);
    const n = Number(rec.ammonia_ppm);
    const h = Number(rec.h2s_ppm);
    if (sos || n > 25 || h > 5 || w >= 11) return { label: 'CRITICAL', cls: 'badge-crit' };
    if (n > 15 || h > 2 || w >= 8) return { label: 'WARNING', cls: 'badge-warn' };
    if (w < 0 && n < 0 && h < 0) return { label: 'NO SENSOR', cls: 'badge-muted' };
    return { label: 'NORMAL', cls: 'badge-ok' };
  }

  function fmtSensor(val, unit, decimals) {
    const n = Number(val);
    if (!isFinite(n) || n < 0) return '<span class="cell-na">— (N/A)</span>';
    return `<span class="cell-val">${n.toFixed(decimals)}</span> <span class="cell-unit">${unit}</span>`;
  }

  function normalizeTelemetry(raw) {
    return {
      record_id: raw.record_id || '',
      node_code: raw.node_code || raw.NodeCode || targetNode,
      sequence_no: raw.sequence_no ?? raw.SequenceNo ?? 0,
      water_level_cm: Number(raw.water_level_cm ?? raw.WaterLevelCM ?? -1),
      ammonia_ppm: Number(raw.ammonia_ppm ?? raw.AmmoniaPPM ?? -1),
      h2s_ppm: Number(raw.h2s_ppm ?? raw.H2SPPM ?? -1),
      battery_voltage: Number(raw.battery_voltage ?? raw.BatteryVoltage ?? -1),
      sos_triggered: Boolean(raw.sos_triggered === 1 || raw.sos_triggered === true || raw.SOSTriggered === true),
      received_at: raw.received_at || raw.ReceivedAt || new Date().toISOString(),
    };
  }

  // ==========================================================================
  // 4. DASHBOARD UPDATE & HISTORY LOAD
  // ==========================================================================
  function updateDashboardKPI(d) {
    document.getElementById('last-update').innerText = formatWIB(d.received_at);
    document.getElementById('val-seq').innerText = `#${d.sequence_no}`;

    const tsMs = d.received_at ? new Date(d.received_at).getTime() : NaN;
    if (!isNaN(tsMs)) {
      latestDataTimestampMs = tsMs;
      updateFreshnessIndicators();
    }

    // Water Level
    const barW = document.getElementById('bar-water');
    if (d.water_level_cm < 0) {
      document.getElementById('val-water').innerText = 'N/A';
      document.getElementById('unit-water').innerText = '(No Echo)';
      document.getElementById('txt-water-pct').innerText = '—';
      barW.style.width = '0%';
      barW.className = 'progress-fill';
    } else {
      const pct = Math.min(100, Math.max(0, Math.round((d.water_level_cm / TANK_MAX_CM) * 100)));
      document.getElementById('val-water').innerText = d.water_level_cm.toFixed(1);
      document.getElementById('unit-water').innerText = 'cm';
      document.getElementById('txt-water-pct').innerText = `${pct}%`;
      barW.style.width = `${pct}%`;
      barW.className = pct >= 80 ? 'progress-fill crit' : pct >= 60 ? 'progress-fill warn' : 'progress-fill';
    }

    // NH3
    const bNh3 = document.getElementById('badge-nh3');
    if (d.ammonia_ppm < 0) {
      document.getElementById('val-nh3').innerText = 'N/A';
      document.getElementById('unit-nh3').innerText = '(Belum Kalibrasi)';
      bNh3.className = 'badge badge-muted';
      bNh3.innerText = 'NO DATA';
    } else {
      document.getElementById('val-nh3').innerText = d.ammonia_ppm.toFixed(2);
      document.getElementById('unit-nh3').innerText = 'ppm';
      if (d.ammonia_ppm > 25) { bNh3.className = 'badge badge-crit'; bNh3.innerText = 'CRITICAL'; }
      else if (d.ammonia_ppm > 15) { bNh3.className = 'badge badge-warn'; bNh3.innerText = 'WARNING'; }
      else { bNh3.className = 'badge badge-ok'; bNh3.innerText = 'NORMAL'; }
    }

    // H2S
    const bH2s = document.getElementById('badge-h2s');
    if (d.h2s_ppm < 0) {
      document.getElementById('val-h2s').innerText = 'N/A';
      document.getElementById('unit-h2s').innerText = '(Belum Kalibrasi)';
      bH2s.className = 'badge badge-muted';
      bH2s.innerText = 'NO DATA';
    } else {
      document.getElementById('val-h2s').innerText = d.h2s_ppm.toFixed(2);
      document.getElementById('unit-h2s').innerText = 'ppm';
      if (d.h2s_ppm > 5) { bH2s.className = 'badge badge-crit'; bH2s.innerText = 'CRITICAL'; }
      else if (d.h2s_ppm > 2) { bH2s.className = 'badge badge-warn'; bH2s.innerText = 'WARNING'; }
      else { bH2s.className = 'badge badge-ok'; bH2s.innerText = 'NORMAL'; }
    }

    // Battery / SCC (opsional) & SOS
    const battEl = document.getElementById('val-batt-label');
    if (battEl) {
      battEl.innerText = d.battery_voltage < 0 ? 'Display LCD SCC' : `${d.battery_voltage.toFixed(2)} V`;
    }

    const bSos = document.getElementById('badge-sos');
    if (d.sos_triggered) {
      bSos.className = 'badge badge-crit';
      bSos.innerText = 'SOS AKTIF';
      setServoUIState('unlocked', 0);
      showEmergency(`PERINGATAN DARURAT: Tombol SOS pada ${d.node_code} aktif (Seq #${d.sequence_no})!`);
    } else {
      bSos.className = 'badge badge-ok';
      bSos.innerText = 'AMAN';
    }
  }

  function renderDashRecentRows(items) {
    const tbody = document.getElementById('dash-recent-body');
    if (!items || items.length === 0) {
      tbody.innerHTML = '<tr><td colspan="7" class="empty-cell">Belum ada data telemetri tersimpan di PostgreSQL.</td></tr>';
      return;
    }
    tbody.innerHTML = items.slice(0, 6).map((d) => {
      const st = classifyRecord(d);
      return `
        <tr>
          <td class="mono">${formatWIB(d.received_at)}</td>
          <td class="mono" style="color:#64748B">#${d.sequence_no}</td>
          <td class="cell-node">${d.node_code}</td>
          <td class="text-right">${fmtSensor(d.water_level_cm, 'cm', 1)}</td>
          <td class="text-right">${fmtSensor(d.ammonia_ppm, 'ppm', 2)}</td>
          <td class="text-right">${fmtSensor(d.h2s_ppm, 'ppm', 2)}</td>
          <td class="text-center"><span class="badge ${st.cls}">${st.label}</span></td>
        </tr>`;
    }).join('');
  }

  async function loadNodes() {
    try {
      const res = await fetch('/api/v1/nodes');
      if (!res.ok) return;
      const json = await res.json();
      const nodes = json.data || [];
      if (nodes.length === 0) return;

      document.getElementById('dash-node-select').innerHTML = nodes
        .map((n) => `<option value="${n.node_code}">${n.node_code} — ${n.node_label}</option>`).join('');
      document.getElementById('f-node').innerHTML = '<option value="ALL">Semua Node</option>' +
        nodes.map((n) => `<option value="${n.node_code}">${n.node_code} — ${n.node_label}</option>`).join('');
    } catch (e) {
      console.warn('Gagal memuat daftar node:', e);
    }
  }

  window.refreshDashboardHistory = async function () {
    try {
      const res = await fetch(`/api/v1/telemetry/history?node_code=${encodeURIComponent(targetNode)}&limit=${MAX_CHART_POINTS}`);
      if (!res.ok) return;
      const json = await res.json();
      const items = (json.data || []).map(normalizeTelemetry);

      const labels = items.map((d) => formatShortTime(d.received_at));
      const nh3Vals = items.map((d) => (d.ammonia_ppm >= 0 ? d.ammonia_ppm : null));
      const h2sVals = items.map((d) => (d.h2s_ppm >= 0 ? d.h2s_ppm : null));
      const waterVals = items.map((d) => (d.water_level_cm >= 0 ? d.water_level_cm : null));

      if (gasChart) gasChart.setData(labels, [nh3Vals, h2sVals]);
      if (waterChart) waterChart.setData(labels, [waterVals]);

      dashRecentCache = [...items].reverse();
      renderDashRecentRows(dashRecentCache);
      if (items.length > 0) {
        updateDashboardKPI(items[items.length - 1]);
      } else {
        latestDataTimestampMs = null;
        updateFreshnessIndicators();
      }
    } catch (e) {
      console.warn('Gagal memuat riwayat dashboard:', e);
    }
  };

  window.onDashboardNodeChange = function () {
    targetNode = document.getElementById('dash-node-select').value;
    window.refreshDashboardHistory();
  };

  // ==========================================================================
  // 5. POSTGRESQL FILTERABLE TABLE VIEW
  // ==========================================================================
  function initColumnMenu() {
    document.getElementById('col-checkboxes').innerHTML = COLUMNS.map((c, idx) => `
      <label class="col-check-item">
        <input type="checkbox" ${c.visible ? 'checked' : ''} onchange="toggleColumn(${idx}, this.checked)" />
        <span>${c.label}</span>
      </label>`).join('');
  }

  window.toggleColumnMenu = function () {
    document.getElementById('col-menu').classList.toggle('hidden');
  };

  document.addEventListener('click', (e) => {
    const menu = document.getElementById('col-menu');
    const btn = document.getElementById('btn-col-toggle');
    if (menu && !menu.classList.contains('hidden') && !menu.contains(e.target) && !btn.contains(e.target)) {
      menu.classList.add('hidden');
    }
  });

  window.toggleColumn = function (idx, visible) {
    COLUMNS[idx].visible = visible;
    applyColumnVisibility();
  };

  function applyColumnVisibility() {
    COLUMNS.forEach((c) => {
      document.querySelectorAll(`[data-col="${c.key}"]`).forEach((el) => {
        el.style.display = c.visible ? '' : 'none';
      });
    });
  }

  window.setDatePreset = function (preset) {
    tableState.date_preset = preset;
    tableState.from = '';
    tableState.to = '';
    document.getElementById('f-from').value = '';
    document.getElementById('f-to').value = '';
    document.querySelectorAll('.ui-segment').forEach((btn) => {
      btn.classList.toggle('active', btn.dataset.preset === preset);
    });
    window.applyFilters();
  };

  window.onCustomDateChange = function () {
    tableState.date_preset = 'custom';
    document.querySelectorAll('.ui-segment').forEach((btn) => btn.classList.remove('active'));
    window.applyFilters();
  };

  window.debouncedApplyFilters = function () {
    clearTimeout(filterDebounce);
    filterDebounce = setTimeout(window.applyFilters, 300);
  };

  window.applyFilters = function () {
    tableState.node_code = document.getElementById('f-node').value;
    tableState.status = document.getElementById('f-status').value;
    tableState.sos = document.getElementById('f-sos').value;
    tableState.search = document.getElementById('f-search').value.trim();
    tableState.from = document.getElementById('f-from').value;
    tableState.to = document.getElementById('f-to').value;
    tableState.min_water = document.getElementById('f-min-water').value.trim();
    tableState.min_nh3 = document.getElementById('f-min-nh3').value.trim();
    tableState.min_h2s = document.getElementById('f-min-h2s').value.trim();
    tableState.page = 1;
    fetchTableRecords();
  };

  window.resetTableFilters = function () {
    document.getElementById('f-node').value = 'ALL';
    document.getElementById('f-status').value = 'all';
    document.getElementById('f-sos').value = 'all';
    document.getElementById('f-search').value = '';
    document.getElementById('f-from').value = '';
    document.getElementById('f-to').value = '';
    document.getElementById('f-min-water').value = '';
    document.getElementById('f-min-nh3').value = '';
    document.getElementById('f-min-h2s').value = '';
    tableState.sort_by = 'received_at';
    tableState.sort_dir = 'desc';
    updateSortIndicators();
    window.setDatePreset('all');
  };

  window.toggleSort = function (col) {
    if (tableState.sort_by === col) {
      tableState.sort_dir = tableState.sort_dir === 'desc' ? 'asc' : 'desc';
    } else {
      tableState.sort_by = col;
      tableState.sort_dir = 'desc';
    }
    tableState.page = 1;
    updateSortIndicators();
    fetchTableRecords();
  };

  function updateSortIndicators() {
    document.querySelectorAll('.sort-ind').forEach((el) => {
      const col = el.dataset.sort;
      if (col === tableState.sort_by) {
        el.innerHTML = tableState.sort_dir === 'asc' ? '&#9650;' : '&#9660;';
        el.className = 'sort-ind active';
      } else {
        el.innerHTML = '&#8597;';
        el.className = 'sort-ind';
      }
    });
  }

  window.onPageSizeChange = function () {
    tableState.page_size = Number(document.getElementById('f-page-size').value) || 25;
    tableState.page = 1;
    fetchTableRecords();
  };

  window.changePage = function (delta) {
    const totalPages = Math.max(1, Math.ceil(tableState.total / tableState.page_size));
    const next = tableState.page + delta;
    if (next < 1 || next > totalPages) return;
    tableState.page = next;
    fetchTableRecords();
  };

  function buildTableQueryParams(overridePageSize) {
    const params = new URLSearchParams();
    if (tableState.node_code && tableState.node_code !== 'ALL') params.set('node_code', tableState.node_code);
    if (tableState.status && tableState.status !== 'all') params.set('status', tableState.status);
    if (tableState.sos && tableState.sos !== 'all') params.set('sos', tableState.sos);
    if (tableState.date_preset && tableState.date_preset !== 'all' && tableState.date_preset !== 'custom') params.set('date_preset', tableState.date_preset);
    if (tableState.from) params.set('from', tableState.from);
    if (tableState.to) params.set('to', tableState.to);
    if (tableState.search) params.set('search', tableState.search);
    if (tableState.min_water !== '') params.set('min_water', tableState.min_water);
    if (tableState.min_nh3 !== '') params.set('min_nh3', tableState.min_nh3);
    if (tableState.min_h2s !== '') params.set('min_h2s', tableState.min_h2s);
    params.set('sort_by', tableState.sort_by);
    params.set('sort_dir', tableState.sort_dir);
    params.set('page', String(overridePageSize ? 1 : tableState.page));
    params.set('page_size', String(overridePageSize || tableState.page_size));
    return params.toString();
  }

  async function fetchTableRecords() {
    const tbody = document.getElementById('pg-table-body');
    tbody.innerHTML = '<tr><td colspan="10" class="empty-cell">Mengambil data dari PostgreSQL...</td></tr>';

    try {
      const res = await fetch(`/api/v1/telemetry/records?${buildTableQueryParams()}`);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      const json = await res.json();
      const data = json.data || {};
      const items = data.items || [];
      const summary = data.summary || {};

      latestTableItems = items;
      tableState.total = Number(data.total || 0);

      document.getElementById('tbl-kpi-total').innerText = tableState.total.toLocaleString('id-ID');
      document.getElementById('tbl-kpi-sos').innerText = Number(summary.sos_count || 0).toLocaleString('id-ID');
      document.getElementById('tbl-kpi-water').innerText =
        summary.max_water_cm >= 0 ? `${Number(summary.max_water_cm).toFixed(1)} cm` : '— (N/A)';
      const nh3Txt = summary.max_nh3_ppm >= 0 ? `${Number(summary.max_nh3_ppm).toFixed(1)}` : '—';
      const h2sTxt = summary.max_h2s_ppm >= 0 ? `${Number(summary.max_h2s_ppm).toFixed(1)}` : '—';
      document.getElementById('tbl-kpi-gas').innerText = `${nh3Txt} / ${h2sTxt} ppm`;

      if (items.length === 0) {
        tbody.innerHTML = '<tr><td colspan="10" class="empty-cell">Tidak ada data cocok dengan kriteria filter. Klik <strong>Reset</strong> untuk menampilkan semua rekaman.</td></tr>';
      } else {
        tbody.innerHTML = items.map((rec, idx) => {
          const st = classifyRecord(rec);
          const battHtml = rec.battery_voltage < 0
            ? '<span class="cell-na">LCD SCC</span>'
            : `<span class="txt-ok">${Number(rec.battery_voltage).toFixed(2)} V</span>`;
          const sosHtml = rec.sos_triggered
            ? '<span class="badge badge-crit">SOS AKTIF</span>'
            : '<span class="cell-na">AMAN</span>';

          return `
            <tr>
              <td data-col="received_at" class="mono" style="white-space:nowrap">${formatWIB(rec.received_at)}</td>
              <td data-col="sequence_no" class="mono" style="color:#64748B">#${rec.sequence_no}</td>
              <td data-col="node_code" class="cell-node">${rec.node_code}</td>
              <td data-col="water_level_cm" class="text-right">${fmtSensor(rec.water_level_cm, 'cm', 1)}</td>
              <td data-col="ammonia_ppm" class="text-right">${fmtSensor(rec.ammonia_ppm, 'ppm', 2)}</td>
              <td data-col="h2s_ppm" class="text-right">${fmtSensor(rec.h2s_ppm, 'ppm', 2)}</td>
              <td data-col="battery_voltage" class="text-right">${battHtml}</td>
              <td data-col="status" class="text-center"><span class="badge ${st.cls}">${st.label}</span></td>
              <td data-col="sos_triggered" class="text-center">${sosHtml}</td>
              <td data-col="action" class="text-center">
                <button type="button" class="btn btn-secondary btn-sm" onclick="openDetailModal(${idx})">Detail</button>
              </td>
            </tr>`;
        }).join('');
      }

      applyColumnVisibility();

      const totalPages = Math.max(1, Math.ceil(tableState.total / tableState.page_size));
      const startRow = tableState.total === 0 ? 0 : (tableState.page - 1) * tableState.page_size + 1;
      const endRow = Math.min(tableState.total, tableState.page * tableState.page_size);
      document.getElementById('pg-pagination-info').innerText =
        `Menampilkan ${startRow}–${endRow} dari ${tableState.total.toLocaleString('id-ID')} rekaman PostgreSQL`;
      document.getElementById('pg-page-indicator').innerText = `${tableState.page} / ${totalPages}`;
      document.getElementById('btn-prev-page').disabled = tableState.page <= 1;
      document.getElementById('btn-next-page').disabled = tableState.page >= totalPages;
    } catch (err) {
      tbody.innerHTML = `<tr><td colspan="10" class="empty-cell txt-crit">Gagal memuat data dari API PostgreSQL: ${err.message}</td></tr>`;
    }
  }
  window.fetchTableRecords = fetchTableRecords;

  window.exportFilteredCSV = async function () {
    try {
      const res = await fetch(`/api/v1/telemetry/records?${buildTableQueryParams(200)}`);
      if (!res.ok) return;
      const json = await res.json();
      const items = (json.data && json.data.items) || [];
      if (items.length === 0) return;

      const headers = ['record_id', 'received_at_wib', 'sequence_no', 'node_code', 'water_level_cm', 'ammonia_ppm', 'h2s_ppm', 'battery_voltage', 'sos_triggered'];
      const lines = [
        headers.join(','),
        ...items.map((r) => [
          r.record_id, `"${formatWIB(r.received_at)}"`, r.sequence_no, r.node_code,
          r.water_level_cm, r.ammonia_ppm, r.h2s_ppm, r.battery_voltage, r.sos_triggered,
        ].join(',')),
      ];
      const blob = new Blob([lines.join('\n')], { type: 'text/csv;charset=utf-8;' });
      const url = URL.createObjectURL(blob);
      const a = document.createElement('a');
      a.href = url;
      a.download = `esos_telemetry_${new Date().toISOString().slice(0, 10)}.csv`;
      a.click();
      URL.revokeObjectURL(url);
    } catch (e) {
      console.error('Export CSV gagal:', e);
    }
  };

  window.openDetailModal = function (idx) {
    const rec = latestTableItems[idx];
    if (!rec) return;
    const st = classifyRecord(rec);
    document.getElementById('detail-modal-body').innerHTML = `
      <div class="modal-summary-grid">
        <div class="modal-stat-box">
          <div class="modal-stat-label">Node &amp; Sequence</div>
          <div class="modal-stat-val">${rec.node_code} &bull; #${rec.sequence_no}</div>
        </div>
        <div class="modal-stat-box">
          <div class="modal-stat-label">Status Operasional</div>
          <div style="margin-top:4px"><span class="badge ${st.cls}">${st.label}</span></div>
        </div>
      </div>
      <div class="modal-kv-list">
        <div class="modal-kv"><span>Record ID (UUIDv7)</span><span>${rec.record_id}</span></div>
        <div class="modal-kv"><span>Waktu Diterima (WIB)</span><span>${formatWIB(rec.received_at)}</span></div>
        <div class="modal-kv"><span>Level Air Tangki</span><span>${rec.water_level_cm < 0 ? 'N/A (-1)' : rec.water_level_cm + ' cm'}</span></div>
        <div class="modal-kv"><span>Amonia (NH3)</span><span>${rec.ammonia_ppm < 0 ? 'N/A (-1)' : rec.ammonia_ppm + ' ppm'}</span></div>
        <div class="modal-kv"><span>Hidrogen Sulfida (H2S)</span><span>${rec.h2s_ppm < 0 ? 'N/A (-1)' : rec.h2s_ppm + ' ppm'}</span></div>
        <div class="modal-kv"><span>Tegangan Baterai</span><span>${rec.battery_voltage < 0 ? 'Dipantau via LCD SCC (-1)' : rec.battery_voltage + ' V'}</span></div>
        <div class="modal-kv"><span>Tombol Darurat SOS</span><span>${rec.sos_triggered ? 'AKTIF (TRUE)' : 'NORMAL (FALSE)'}</span></div>
      </div>
      <div class="modal-stat-label">JSON Mentah PostgreSQL</div>
      <pre class="json-pre">${JSON.stringify(rec, null, 2)}</pre>
    `;
    document.getElementById('detail-modal').classList.remove('hidden');
  };

  window.closeDetailModal = function () {
    document.getElementById('detail-modal').classList.add('hidden');
  };

  // ==========================================================================
  // 6. ACTUATOR COMMAND & EMERGENCY BANNER
  // ==========================================================================
  function setServoUIState(mode, angleDeg) {
    const badge = document.getElementById('servo-state-badge');
    const btnLock = document.getElementById('btn-servo-lock');
    const btnUnlock = document.getElementById('btn-servo-unlock');
    const slider = document.getElementById('servo-angle-slider');
    const readout = document.getElementById('servo-angle-readout');

    if (mode === 'sending') {
      if (badge) {
        badge.className = 'badge badge-warn';
        badge.innerText = `MENGIRIM ${angleDeg}°...`;
      }
      return;
    }

    if (slider) slider.value = String(angleDeg);
    if (readout) readout.innerText = `${angleDeg}°`;

    if (mode === 'locked' || angleDeg >= 45) {
      if (badge) {
        badge.className = 'badge badge-info';
        badge.innerText = `TERKUNCI • ${angleDeg}°`;
      }
      if (btnLock) btnLock.className = 'act-btn act-btn-primary';
      if (btnUnlock) btnUnlock.className = 'act-btn act-btn-outline';
    } else {
      if (badge) {
        badge.className = 'badge badge-ok';
        badge.innerText = `TERBUKA • ${angleDeg}°`;
      }
      if (btnLock) btnLock.className = 'act-btn act-btn-outline';
      if (btnUnlock) btnUnlock.className = 'act-btn act-btn-primary';
    }
  }

  window.onAngleSliderChange = function (val) {
    const out = document.getElementById('servo-angle-readout');
    if (out) out.innerText = `${val}°`;
  };

  window.sendDirectAngle = function () {
    const slider = document.getElementById('servo-angle-slider');
    const deg = slider ? Number(slider.value) : 90;
    const dbType = deg >= 45 ? 'CLOSE_VALVE' : 'OPEN_VALVE';
    window.sendCommand(dbType, deg, true);
  };

  window.sendCommand = async function (commandType, angleDeg, isDirectAngle) {
    const box = document.getElementById('actuator-alert');
    const btnLock = document.getElementById('btn-servo-lock');
    const btnUnlock = document.getElementById('btn-servo-unlock');
    const btnApply = document.getElementById('btn-servo-apply');
    const deg = Number(angleDeg);

    const actionLabel = isDirectAngle
      ? `Atur Sudut (${deg}°)`
      : commandType === 'CLOSE_VALVE'
        ? `Kunci Pintu (${deg}°)`
        : `Buka Kunci (${deg}°)`;

    setServoUIState('sending', deg);
    if (btnLock) btnLock.disabled = true;
    if (btnUnlock) btnUnlock.disabled = true;
    if (btnApply) btnApply.disabled = true;

    box.className = 'actuator-alert info';
    box.innerText = `Mengirim perintah ${actionLabel} ke ${targetNode}...`;
    box.classList.remove('hidden');

    const idemKey = (window.crypto && crypto.randomUUID)
      ? crypto.randomUUID()
      : 'xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx'.replace(/[xy]/g, (c) => {
          const r = (Math.random() * 16) | 0;
          return (c === 'x' ? r : (r & 0x3) | 0x8).toString(16);
        });

    try {
      const res = await fetch('/api/v1/actuator/commands', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json', 'Idempotency-Key': idemKey },
        body: JSON.stringify({
          node_code: targetNode,
          command_type: commandType,
          target_angle_deg: deg,
          direct_angle: Boolean(isDirectAngle),
        }),
      });
      const json = await res.json();
      if (res.ok) {
        const nextMode = deg >= 45 ? 'locked' : 'unlocked';
        setServoUIState(nextMode, deg);
        box.className = 'actuator-alert ok';
        box.innerText = (json.data && json.data.message) || `Perintah ${actionLabel} terkirim ke Gateway.`;
      } else {
        box.className = 'actuator-alert err';
        box.innerText = `Gagal: ${(json.error && json.error.message) || res.statusText}`;
      }
    } catch (err) {
      box.className = 'actuator-alert err';
      box.innerText = `Kesalahan jaringan: ${err.message}`;
    } finally {
      if (btnLock) btnLock.disabled = false;
      if (btnUnlock) btnUnlock.disabled = false;
      if (btnApply) btnApply.disabled = false;
    }
  };

  function showEmergency(msg) {
    document.getElementById('emergency-text').innerText = msg;
    document.getElementById('emergency-banner').classList.remove('hidden');
  }
  window.dismissEmergency = function () {
    document.getElementById('emergency-banner').classList.add('hidden');
  };

  // ==========================================================================
  // 7. WEBSOCKET LIVE HUB & CLOCK
  // ==========================================================================
  function connectWebSocket() {
    const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:';
    const wsUrl = `${proto}//${window.location.host || 'localhost:8000'}/api/v1/ws`;
    ws = new WebSocket(wsUrl);

    ws.onopen = () => {
      document.getElementById('ws-dot').className = 'dot dot-ok pulse-dot';
      const txt = document.getElementById('ws-status-text');
      txt.className = 'txt-ok';
      txt.innerText = 'LIVE';
      if (reconnectTimer) clearTimeout(reconnectTimer);
    };

    ws.onmessage = (event) => {
      try {
        const msg = JSON.parse(event.data);
        if (msg.type === 'TELEMETRY_STREAM' && msg.payload) {
          const d = normalizeTelemetry(msg.payload);
          if (d.node_code === targetNode) {
            updateDashboardKPI(d);
            const lbl = formatShortTime(d.received_at);
            if (gasChart) gasChart.pushPoint(lbl, [d.ammonia_ppm >= 0 ? d.ammonia_ppm : null, d.h2s_ppm >= 0 ? d.h2s_ppm : null]);
            if (waterChart) waterChart.pushPoint(lbl, [d.water_level_cm >= 0 ? d.water_level_cm : null]);
            dashRecentCache.unshift(d);
            if (dashRecentCache.length > 6) dashRecentCache.pop();
            renderDashRecentRows(dashRecentCache);
          }
          if (activeView === 'table' && tableState.page === 1) {
            setTimeout(fetchTableRecords, 3200);
          }
        } else if (msg.type === 'EMERGENCY_ALERT') {
          showEmergency((msg.payload && msg.payload.message) || 'DARURAT: Tombol SOS aktif!');
        }
      } catch (e) {
        console.error('WS parse error:', e);
      }
    };

    ws.onclose = () => {
      document.getElementById('ws-dot').className = 'dot dot-warn';
      const txt = document.getElementById('ws-status-text');
      txt.className = 'txt-warn';
      txt.innerText = 'RECONNECT';
      reconnectTimer = setTimeout(connectWebSocket, 3000);
    };

    ws.onerror = () => ws.close();
  }

  function formatTimeAgo(diffSec) {
    if (diffSec < 60) return `${diffSec}s ago`;
    if (diffSec < 3600) {
      const m = Math.floor(diffSec / 60);
      const s = diffSec % 60;
      return s > 0 && m < 10 ? `${m}m ${s}s ago` : `${m}m ago`;
    }
    if (diffSec < 86400) {
      const h = Math.floor(diffSec / 3600);
      const m = Math.floor((diffSec % 3600) / 60);
      return m > 0 ? `${h}h ${m}m ago` : `${h}h ago`;
    }
    const days = Math.floor(diffSec / 86400);
    return `${days}d ago`;
  }

  function updateFreshnessIndicators() {
    const hdr = document.getElementById('header-freshness');
    const sec = document.getElementById('section-freshness');
    const dot = document.getElementById('freshness-dot');
    const bar = document.getElementById('section-accent-bar');

    if (latestDataTimestampMs === null || isNaN(latestDataTimestampMs)) {
      const waitingHtml = '<span class="fresh-state">waiting</span> <span class="fresh-ago">&middot; &mdash;</span>';
      if (hdr) hdr.innerHTML = waitingHtml;
      if (sec) sec.innerHTML = waitingHtml;
      if (dot) dot.className = 'dot dot-warn';
      return;
    }

    // Dihitung langsung dari selisih waktu sekarang terhadap timestamp received_at dari PostgreSQL/WS
    // sehingga tidak ter-reset ke 0 apabila halaman di-refresh.
    const diffSec = Math.max(0, Math.floor((Date.now() - latestDataTimestampMs) / 1000));
    const agoText = formatTimeAgo(diffSec);

    let statusText = 'live';
    let stateClass = 'is-live';
    let dotClass = 'dot dot-ok pulse-dot';
    let barColor = 'var(--status-ok)';

    if (diffSec > 120) {
      statusText = 'offline';
      stateClass = 'is-offline';
      dotClass = 'dot dot-crit';
      barColor = 'var(--status-crit)';
    } else if (diffSec > 25) {
      statusText = 'stale';
      stateClass = 'is-stale';
      dotClass = 'dot dot-warn';
      barColor = 'var(--status-warn)';
    }

    const html = `<span class="fresh-state ${stateClass}">${statusText}</span> <span class="fresh-ago">&middot; ${agoText}</span>`;
    if (hdr) hdr.innerHTML = html;
    if (sec) sec.innerHTML = html;
    if (dot) dot.className = dotClass;
    if (bar) bar.style.background = barColor;
  }

  function updateClock() {
    const el = document.getElementById('live-clock');
    if (el) el.innerText = new Date().toLocaleTimeString('id-ID', { timeZone: 'Asia/Jakarta', hour12: false }) + ' WIB';
    updateFreshnessIndicators();
  }

  window.addEventListener('DOMContentLoaded', async () => {
    gasChart = new OfflineLineChart('gasChart', 'gasTooltip', {
      suggestedMax: 30,
      series: [
        { name: 'NH3', color: '#B8791A', fill: 'rgba(184, 121, 26, 0.10)', unit: 'ppm', data: [] },
        { name: 'H2S', color: '#C0392B', fill: 'rgba(192, 57, 43, 0.10)', unit: 'ppm', data: [] },
      ],
    });
    waterChart = new OfflineLineChart('waterChart', 'waterTooltip', {
      suggestedMax: TANK_MAX_CM,
      series: [
        { name: 'Level Air', color: '#0F1B3D', fill: 'rgba(15, 27, 61, 0.10)', unit: 'cm', data: [] },
      ],
    });

    initColumnMenu();
    updateClock();
    setInterval(updateClock, 1000);
    await loadNodes();
    await window.refreshDashboardHistory();
    connectWebSocket();
  });
})();
