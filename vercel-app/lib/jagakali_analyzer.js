(function (global) {
  'use strict';

  const PARAMS = ['ph', 'temperature_c', 'turbidity_ntu', 'tds_ppm_est', 'water_level_cm'];
  const SHORT = {
    ph: 'pH',
    temperature_c: 'suhu',
    turbidity_ntu: 'kekeruhan',
    tds_ppm_est: 'TDS',
    water_level_cm: 'tinggi air',
  };

  function cFactor(n) {
    if (n <= 1) return 0;
    if (n === 2) return 1;
    return 2 * (Math.log(n - 1) + 0.5772156649015329) - (2 * (n - 1)) / n;
  }

  function median(arr) {
    const v = arr.filter(Number.isFinite).slice().sort((a, b) => a - b);
    if (!v.length) return NaN;
    const m = v.length >> 1;
    return v.length % 2 ? v[m] : (v[m - 1] + v[m]) / 2;
  }

  function clip(v, lo, hi) {
    return v < lo ? lo : v > hi ? hi : v;
  }

  function sign(v) {
    return v > 0 ? 1 : v < 0 ? -1 : 0;
  }

  function joinNames(arr) {
    const u = [];
    for (const x of arr) if (!u.includes(x)) u.push(x);
    if (!u.length) return '';
    const s = u.length === 1 ? u[0] : u.length === 2 ? `${u[0]} dan ${u[1]}` : `${u.slice(0, -1).join(', ')}, dan ${u[u.length - 1]}`;
    return s.startsWith('pH') || s.startsWith('TDS') ? s : s[0].toUpperCase() + s.slice(1);
  }

  function isValidReading(p, v) {
    if (!Number.isFinite(v)) return false;
    if (p === 'ph') return v >= 0 && v <= 14;
    if (p === 'temperature_c') return v > -100 && v <= 55;
    return v >= 0;
  }

  function normalizeRows(rows) {
    const map = new Map();
    for (const r of rows || []) {
      const t = Number.isFinite(r.t) ? r.t : Date.parse(r.timestamp);
      if (!Number.isFinite(t)) continue;
      const obj = { t };
      for (const p of PARAMS) {
        const v = r[p] == null || r[p] === '' ? NaN : Number(r[p]);
        obj[p] = Number.isFinite(v) ? v : NaN;
      }
      map.set(t, obj);
    }
    return [...map.values()].sort((a, b) => a.t - b.t);
  }

  function toGrid(rows, stepMs, startMs, endMs) {
    const clean = normalizeRows(rows);
    if (!clean.length) return [];
    const grid = [];
    let j = 0;
    for (let t = startMs; t <= endMs; t += stepMs) {
      while (j + 1 < clean.length && Math.abs(clean[j + 1].t - t) <= Math.abs(clean[j].t - t)) j++;
      const best = Math.abs(clean[j].t - t) <= stepMs ? clean[j] : null;
      const row = { t };
      for (const p of PARAMS) row[p] = best ? best[p] : NaN;
      grid.push(row);
    }
    return grid;
  }

  function createAnalyzer(runtime) {
    const cfg = runtime.config;
    const base = runtime.dataset_baseline;
    const stepMs = cfg.step_s * 1000;
    const cMax = cFactor(cfg.max_samples);

    function evalIso(xIf) {
      let depthSum = 0;
      const trees = runtime.iso_trees;
      for (let ti = 0; ti < trees.length; ti++) {
        const [left, right, feat, thr, nsamp] = trees[ti];
        let node = 0;
        let d = 0;
        while (left[node] !== -1) {
          node = xIf[feat[node]] <= thr[node] ? left[node] : right[node];
          d++;
        }
        depthSum += d + cFactor(nsamp[node]);
      }
      const meanDepth = depthSum / trees.length;
      const raw = Math.pow(2, -meanDepth / cMax);
      return 1 / (1 + Math.exp(-(raw - cfg.score_c) / cfg.score_k));
    }

    function evalRf(xRf) {
      const nCls = cfg.classes.length;
      const sum = new Array(nCls).fill(0);
      const trees = runtime.rf_trees;
      for (let ti = 0; ti < trees.length; ti++) {
        const [left, right, feat, thr, probs] = trees[ti];
        let node = 0;
        while (left[node] !== -1) {
          node = xRf[feat[node]] <= thr[node] ? left[node] : right[node];
        }
        const p = probs[node];
        for (let c = 0; c < nCls; c++) sum[c] += p[c];
      }
      let bestIdx = 0;
      for (let c = 0; c < nCls; c++) {
        sum[c] /= trees.length;
        if (sum[c] > sum[bestIdx]) bestIdx = c;
      }
      return { label: cfg.classes[bestIdx], proba: sum[bestIdx] };
    }

    function buildFeatures(huRaw, hiRaw, rulesOverride) {
      const rules = Object.assign({}, cfg.rules, rulesOverride || {});
      const huClean = normalizeRows(huRaw);
      const hiClean = normalizeRows(hiRaw);
      if (!huClean.length || !hiClean.length) return [];

      const tStart = Math.floor(Math.max(huClean[0].t, hiClean[0].t) / stepMs) * stepMs;
      const tEnd = Math.floor(Math.min(huClean[huClean.length - 1].t, hiClean[hiClean.length - 1].t) / stepMs) * stepMs;
      if (tEnd < tStart) return [];

      // Keep at most last 30 hours to bound runtime on huge CSVs
      const maxStart = Math.max(tStart, tEnd - 30 * 60 * 60 * 1000);
      const hu = toGrid(huClean, stepMs, maxStart, tEnd);
      const hi = toGrid(hiClean, stepMs, maxStart, tEnd);
      const N = hi.length;
      if (!N) return [];

      const tau = Math.max(1, Math.round((rules.tau_min * 60) / cfg.step_s));
      const look = Math.max(1, Math.round(((rules.tau_min + 2) * 60) / cfg.step_s));
      const lag = Math.max(1, Math.round((3 * 60) / cfg.step_s));
      const win27 = Math.max(1, Math.round((27 * 60) / cfg.step_s));
      const win30 = Math.max(1, Math.round((30 * 60) / cfg.step_s));
      const win5 = Math.max(1, Math.round((5 * 60) / cfg.step_s));
      const win24h = Math.max(1, Math.round((24 * 60 * 60) / cfg.step_s));
      const mp27 = Math.max(3, Math.floor(win27 / 3));
      const mp24h = Math.max(1, Math.round((60 * 60) / cfg.step_s));

      const rangebadH = new Array(N).fill(0);
      const rangebadU = new Array(N).fill(0);
      const hiSan = {};
      const huSan = {};
      const hiFilt = {};
      const huFilt = {};

      for (const p of PARAMS) {
        hiSan[p] = new Array(N);
        huSan[p] = new Array(N);
        hiFilt[p] = new Array(N);
        huFilt[p] = new Array(N);
      }

      for (let i = 0; i < N; i++) {
        const hp = hi[i].ph, ht = hi[i].temperature_c;
        const up = hu[i].ph, ut = hu[i].temperature_c;
        if ((Number.isFinite(hp) && (hp < 0 || hp > 14)) || (Number.isFinite(ht) && (ht <= -100 || ht > 55))) rangebadH[i] = 1;
        if ((Number.isFinite(up) && (up < 0 || up > 14)) || (Number.isFinite(ut) && (ut <= -100 || ut > 55))) rangebadU[i] = 1;
        for (const p of PARAMS) {
          hiSan[p][i] = isValidReading(p, hi[i][p]) ? hi[i][p] : NaN;
          huSan[p][i] = isValidReading(p, hu[i][p]) ? hu[i][p] : NaN;
        }
      }

      for (const p of PARAMS) {
        for (let i = 0; i < N; i++) {
          const i0 = Math.max(0, i - 4);
          hiFilt[p][i] = median(hiSan[p].slice(i0, i + 1));
          huFilt[p][i] = median(huSan[p].slice(i0, i + 1));
        }
      }

      const feat = {
        rangebad_h: rangebadH,
        rangebad_u: rangebadU,
      };

      const computeFlat = (arr) => {
        const out = new Array(N).fill(0);
        let run = 0;
        for (let i = 0; i < N; i++) {
          if (i > 0 && Number.isFinite(arr[i]) && arr[i] === arr[i - 1]) run++;
          else run = 0;
          out[i] = Math.min(600, (run * cfg.step_s) / 60);
        }
        return out;
      };

      const computeSpikesRolling = (arr, thr) => {
        const sp = new Array(N).fill(0);
        for (let i = 2; i < N; i++) {
          const a = arr[i - 2], b = arr[i - 1], c = arr[i];
          if ((b - a > thr && b - c > thr) || (a - b > thr && c - b > thr)) sp[i] = 1;
        }
        const out = new Array(N).fill(0);
        let s = 0;
        for (let i = 0; i < N; i++) {
          s += sp[i];
          if (i >= win30) s -= sp[i - win30];
          out[i] = s;
        }
        return out;
      };

      const computeMiss5 = (arr) => {
        const out = new Array(N).fill(0);
        let s = 0;
        for (let i = 0; i < N; i++) {
          s += Number.isFinite(arr[i]) ? 0 : 1;
          if (i >= 5) s -= Number.isFinite(arr[i - 5]) ? 0 : 1;
          out[i] = s;
        }
        return out;
      };

      const computePriorZ = (arr, node, p) => {
        const out = new Array(N).fill(0);
        const priorMean = base[node][p].mean;
        const priorSd = base[node][p].sd;
        for (let i = 0; i < N; i++) {
          if (!Number.isFinite(arr[i])) {
            out[i] = 0;
            continue;
          }
          const end = i - lag;
          const start = Math.max(0, end - win27 + 1);
          const vals = [];
          const diffs = [];
          if (end >= 0) {
            for (let k = start; k <= end; k++) {
              if (Number.isFinite(arr[k])) vals.push(arr[k]);
              if (k > 0 && Number.isFinite(arr[k]) && Number.isFinite(arr[k - 1])) diffs.push(Math.abs(arr[k] - arr[k - 1]));
            }
          }
          const mean = vals.length >= mp27 ? vals.reduce((a, b) => a + b, 0) / vals.length : priorMean;
          const sd = diffs.length >= mp27 ? (median(diffs) * 1.4826) / Math.SQRT2 : priorSd;
          out[i] = (arr[i] - mean) / Math.max(sd, cfg.floor[p]);
        }
        return out;
      };

      for (const p of PARAMS) {
        feat[`spkh_${p}`] = computeSpikesRolling(hiSan[p], 10 * cfg.dscale[p]);
        feat[`spku_${p}`] = computeSpikesRolling(huSan[p], 10 * cfg.dscale[p]);
        feat[`missh_${p}`] = computeMiss5(hiSan[p]);
        feat[`missu_${p}`] = computeMiss5(huSan[p]);
        feat[`flath_${p}`] = computeFlat(hiSan[p]);
        feat[`flatu_${p}`] = computeFlat(huSan[p]);

        const zhRaw = computePriorZ(hiFilt[p], 'HILIR', p);
        const zuRaw = computePriorZ(huFilt[p], 'HULU', p);
        const zh = zhRaw.map((v) => clip(v, -60, 60));
        const zuSel = new Array(N).fill(0);
        const exArr = new Array(N).fill(0);
        const dArr = new Array(N).fill(NaN);
        const dnArr = new Array(N).fill(0);
        const slhArr = new Array(N).fill(0);
        const zlArr = new Array(N).fill(0);

        const zuSelRaw = new Array(N).fill(0);
        for (let i = 0; i < N; i++) {
          const l0 = Math.max(0, i - look + 1);
          let zMax = -Infinity, zMin = Infinity;
          for (let k = l0; k <= i; k++) {
            if (zuRaw[k] > zMax) zMax = zuRaw[k];
            if (zuRaw[k] < zMin) zMin = zuRaw[k];
          }
          const zs = zhRaw[i] >= 0 ? zMax : zMin;
          zuSelRaw[i] = zs;
          zuSel[i] = clip(zs, -60, 60);

          const huLagIdx = i >= tau ? i - tau : i;
          const huVal = Number.isFinite(huFilt[p][huLagIdx]) ? huFilt[p][huLagIdx] : huFilt[p][i];
          const d = Number.isFinite(hiFilt[p][i]) && Number.isFinite(huVal) ? hiFilt[p][i] - huVal : NaN;
          dArr[i] = d;
        }

        for (let i = 0; i < N; i++) {
          const w0 = Math.max(0, i - win24h + 1);
          const dWin = [];
          const hWin = [];
          for (let k = w0; k <= i; k++) {
            if (Number.isFinite(dArr[k])) dWin.push(dArr[k]);
            if (Number.isFinite(hiFilt[p][k])) hWin.push(hiFilt[p][k]);
          }
          const dMed = dWin.length >= mp24h ? median(dWin) : base.delta_med[p];
          const hMed = hWin.length >= mp24h ? median(hWin) : base.HILIR[p].median;
          const dn = Number.isFinite(dArr[i]) ? clip((dArr[i] - dMed) / cfg.dscale[p], -60, 60) : 0;
          dnArr[i] = dn;

          const ex = sign(zhRaw[i]) * Math.max(0, Math.abs(zhRaw[i]) - Math.max(0, sign(zhRaw[i]) * zuSelRaw[i]));
          exArr[i] = Math.abs(dn) > 1.0 ? clip(ex, -60, 60) : 0;
          slhArr[i] = i >= win5 && Number.isFinite(hiFilt[p][i]) && Number.isFinite(hiFilt[p][i - win5])
            ? clip((hiFilt[p][i] - hiFilt[p][i - win5]) / cfg.dscale[p], -60, 60)
            : 0;
          zlArr[i] = Number.isFinite(hiFilt[p][i]) ? clip((hiFilt[p][i] - hMed) / cfg.dscale[p], -60, 60) : 0;
        }

        feat[`hi_${p}`] = hiFilt[p];
        feat[`hu_${p}`] = huFilt[p];
        feat[`d_${p}`] = dArr;
        feat[`zh_${p}`] = zh;
        feat[`zu_${p}`] = zuSel;
        feat[`ex_${p}`] = exArr;
        feat[`dn_${p}`] = dnArr;
        feat[`slh_${p}`] = slhArr;
        feat[`zl_${p}`] = zlArr;
      }

      const rows = [];
      for (let i = 0; i < N; i++) {
        const row = { t: hi[i].t };
        for (const k of Object.keys(feat)) row[k] = feat[k][i];
        rows.push(row);
      }
      return { rows, rules, nPoints: N };
    }

    function sensorBadForNode(row, node, rules) {
      const key = node === 'HILIR' ? 'h' : 'u';
      const raw = node === 'HILIR' ? 'hi' : 'hu';
      const hardBad = new Set();
      const flatParams = [];
      const notes = [];

      for (const p of PARAMS) {
        const v = row[`${raw}_${p}`];
        if (!Number.isFinite(v) || row[`miss${key}_${p}`] >= 3 || ((p === 'ph' || p === 'temperature_c') && row[`rangebad_${key}`] && row[`miss${key}_${p}`] >= 1)) {
          hardBad.add(p);
          notes.push(`${SHORT[p]} (tidak valid/putus)`);
        } else if (p === 'ph' && (v < 0 || v > 14)) {
          hardBad.add(p);
          notes.push('pH (di luar 0–14)');
        } else if (p === 'temperature_c' && (v <= -100 || v > 55)) {
          hardBad.add(p);
          notes.push('suhu (di luar rentang wajar)');
        } else if ((p === 'turbidity_ntu' || p === 'tds_ppm_est' || p === 'water_level_cm') && v < 0) {
          hardBad.add(p);
          notes.push(`${SHORT[p]} (negatif)`);
        } else if (row[`spk${key}_${p}`] >= 3) {
          hardBad.add(p);
          notes.push(`${SHORT[p]} (lonjakan sesaat)`);
        } else if (p === 'tds_ppm_est' && v >= 1000) {
          continue;
        } else if (row[`flat${key}_${p}`] >= rules.flat_min) {
          flatParams.push(p);
        }
      }

      // Bila >= 3 sensor pada node sama-sama bernilai datar (mis. slider simulator Cirkit),
      // anggap mode uji statis agar deteksi pencemaran tetap berjalan.
      const staticMode = flatParams.length >= 3;
      if (!staticMode) {
        for (const p of flatParams) {
          hardBad.add(p);
          notes.push(SHORT[p]);
        }
      }
      return { bad: hardBad, notes, staticMode, flatCount: flatParams.length };
    }

    function decideStatus(row, score, theta, patternMl, probaMl, rules) {
      const k = rules.sd_k;
      const huHealth = sensorBadForNode(row, 'HULU', rules);
      const hiHealth = sensorBadForNode(row, 'HILIR', rules);
      const badU = huHealth.bad;
      const badH = hiHealth.bad;

      let dev = PARAMS.filter((p) => {
        if (badH.has(p)) return false;
        const ex = row[`ex_${p}`];
        const dn = row[`dn_${p}`];
        const zl = row[`zl_${p}`];
        const zu = row[`zu_${p}`];
        return (Math.abs(ex) > k && Math.abs(dn) > rules.dn_min) ||
          (Math.abs(dn) > rules.dn_strong && sign(zl) === sign(dn) && Math.abs(zl) > rules.dn_min && !(sign(zu) === sign(dn) && Math.abs(zu) > k));
      });

      let A = [];
      for (const [node, raw, bad] of [['HULU', 'hu', badU], ['HILIR', 'hi', badH]]) {
        const ph = row[`${raw}_ph`];
        if (!bad.has('ph') && Number.isFinite(ph) && (ph < rules.ph_min || ph > rules.ph_max)) {
          A.push(['ph', node]);
        }
      }
      if (!badH.has('tds_ppm_est') && Number.isFinite(row.hi_tds_ppm_est) && row.hi_tds_ppm_est >= rules.tds_max) {
        A.push(['tds_ppm_est', 'HILIR']);
      }
      if (!badH.has('temperature_c') && !badU.has('temperature_c') && Number.isFinite(row.hu_temperature_c) && row.hu_temperature_c > -100 && row.hu_temperature_c <= 55 && row.d_temperature_c > rules.dtemp_max && row.d_temperature_c < 20) {
        A.push(['temperature_c', 'HILIR']);
      }

      const rain = row.zh_turbidity_ntu > k && row.zu_turbidity_ntu > k && row.zh_water_level_cm > k && row.zu_water_level_cm > k;
      if (rain && dev.every((p) => p === 'turbidity_ntu' || p === 'water_level_cm')) dev = [];

      let N = dev.length;
      const affected = new Set([...dev, ...A.map((a) => a[0])]);
      const sensorSuspect = patternMl === 'sensor_rusak' && probaMl >= (rules.sensor_gate || 0.6) && affected.size <= 1 && !hiHealth.staticMode && !huHealth.staticMode;
      if (sensorSuspect) {
        dev = [];
        A = [];
        N = 0;
        score = Math.min(score, theta);
      }

      let status;
      if (A.length || N >= 2) status = 'BAHAYA';
      else if (N === 1 || (score > theta && !rain)) status = 'WASPADA';
      else if (rain) status = 'INFO';
      else status = 'AMAN';

      let pattern, msg;
      if (status === 'INFO') {
        pattern = 'hujan_limpasan';
        msg = 'Kekeruhan dan tinggi air naik di kedua node. Pola mengarah ke hujan atau limpasan, bukan dugaan pembuangan.';
      } else if (status === 'BAHAYA' && N >= 2) {
        pattern = 'anomali_multiparameter_hilir';
        msg = `${joinNames(dev.map((p) => SHORT[p]))} berubah bersamaan hanya di HILIR. Prioritas inspeksi: segmen antara Node HULU dan HILIR.`;
      } else if (status === 'BAHAYA') {
        pattern = 'ambang_acuan_terlampaui';
        msg = 'Ambang acuan terlampaui: ' + A.map(([p, n]) => `${SHORT[p]} ${n}`).join(', ') + '.';
      } else if (status === 'WASPADA' && N === 1) {
        pattern = 'perubahan_tunggal_hilir';
        msg = `${joinNames([SHORT[dev[0]]])} HILIR menyimpang dari baseline dataset/30 menit terakhir, HULU stabil. Pantau perkembangan.`;
      } else if (status === 'WASPADA') {
        pattern = patternMl || 'skor_anomali_di_atas_ambang';
        msg = 'Skor anomali model Isolation Forest melewati ambang. Pantau perkembangan.';
      } else if (sensorSuspect) {
        pattern = 'sensor_perlu_perawatan';
        msg = 'Perubahan hanya di satu sensor dan polanya mirip gangguan alat. Periksa dan kalibrasi sensor sebelum menyimpulkan.';
      } else {
        pattern = 'normal';
        msg = 'Tidak ada penyimpangan.';
      }

      const healthText = (h) => {
        if (h.notes.length) return 'perlu perawatan: ' + h.notes.join(', ');
        if (h.staticMode) return `mode uji statis (${h.flatCount} sensor bernilai tetap)`;
        return 'ok';
      };

      const delta = {};
      for (const p of PARAMS) delta[p] = Number.isFinite(row[`d_${p}`]) ? +row[`d_${p}`].toFixed(2) : null;

      return {
        timestamp: new Date(row.t + 7 * 3600 * 1000).toISOString().slice(0, 19) + '+07:00',
        t: row.t,
        status,
        anomaly_score: +score.toFixed(3),
        threshold: theta,
        A_t: A.length ? 1 : 0,
        N_t: N,
        tau_min: rules.tau_min,
        delta,
        pattern,
        pattern_ml: patternMl,
        pattern_ml_confidence: +probaMl.toFixed(2),
        sensor_health: { HULU: healthText(huHealth), HILIR: healthText(hiHealth) },
        params: [...new Set([...dev, ...A.map((a) => a[0])])],
        message: msg,
        source: 'model_dataset',
      };
    }

    function evaluateRow(row, rules) {
      const xIf = cfg.if_features.map((k) => row[k] || 0);
      const xRf = cfg.rf_features.map((k) => row[k] || 0);
      const score = evalIso(xIf);
      const rfOut = evalRf(xRf);
      return decideStatus(row, score, cfg.threshold, rfOut.label, rfOut.proba, rules);
    }

    function analyzeLatest(huRaw, hiRaw, rulesOverride) {
      const built = buildFeatures(huRaw, hiRaw, rulesOverride);
      if (!built.rows || !built.rows.length) return null;
      const last = built.rows[built.rows.length - 1];
      const out = evaluateRow(last, built.rules);
      out.warm = built.nPoints >= Math.round(((built.rules.tau_min + 30) * 60) / cfg.step_s);
      return out;
    }

    function analyzeTimeline(huRaw, hiRaw, rulesOverride) {
      const built = buildFeatures(huRaw, hiRaw, rulesOverride);
      if (!built.rows || !built.rows.length) return [];
      return built.rows.map((row) => evaluateRow(row, built.rules));
    }

    return {
      config: cfg,
      baseline: base,
      analyzeLatest,
      analyzeTimeline,
    };
  }

  const api = { createAnalyzer, PARAMS, SHORT };
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
  else global.JagakaliAnalyzer = api;
})(typeof window !== 'undefined' ? window : globalThis);
