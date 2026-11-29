"""
export_runtime_model.py
Mengekspor model terlatih (Isolation Forest + Pattern Random Forest), baseline
dataset Kali Surabaya (jagakali_training_30hari.csv), dan hasil analisis
praproses untuk dataset demo (jagakali_demo_video_5detik.csv).

Keluaran:
  - vercel-app/lib/model_runtime.json.gz
  - web/model_runtime.json.gz
  - vercel-app/public/demo_analisis.json
  - web/demo_analisis.json
"""
from __future__ import annotations

import gzip
import json
from pathlib import Path

import joblib
import numpy as np
import pandas as pd

from jagakali_core import (
    DEFAULT_CFG,
    DSCALE,
    FLOOR,
    IF_FEATURES,
    PARAMS,
    RF_FEATURES,
    decide_status,
    flat_minutes,
    node_z,
    score_from_raw,
    spikes,
    to_grid,
)

ROOT = Path(__file__).resolve().parent.parent
HERE = Path(__file__).resolve().parent
MODELS = HERE / "models"
DATA = ROOT / "data"


def compute_dataset_baseline() -> dict:
    """Hitung statistik baseline normal HULU/HILIR & selisihnya dari dataset 30 hari."""
    df = pd.read_csv(DATA / "jagakali_training_30hari.csv")
    baseline = {"HULU": {}, "HILIR": {}, "delta_med": {}}
    normal = {}
    for node in ("HULU", "HILIR"):
        sub = df[(df["node_id"] == node) & (df["label"] == "normal")].copy()
        normal[node] = sub.set_index(pd.to_datetime(sub["timestamp"], format="ISO8601")).sort_index()
        for p in PARAMS:
            s = sub[p].dropna()
            baseline[node][p] = {
                "mean": round(float(s.mean()), 4),
                "median": round(float(s.median()), 4),
                "sd": round(float(max(s.std(), FLOOR[p])), 4),
                "min": round(float(s.min()), 4),
                "max": round(float(s.max()), 4),
            }
    tau_td = pd.Timedelta(minutes=DEFAULT_CFG["tau_min"])
    hu_shifted = normal["HULU"][PARAMS].copy()
    hu_shifted.index = hu_shifted.index + tau_td
    joined = normal["HILIR"][PARAMS].join(hu_shifted, lsuffix="_hi", rsuffix="_hu", how="inner")
    for p in PARAMS:
        d = (joined[f"{p}_hi"] - joined[f"{p}_hu"]).dropna()
        baseline["delta_med"][p] = round(float(d.median()), 4)
    return baseline


def pack_iso_trees(iso) -> list:
    trees = []
    for est in iso.estimators_:
        t = est.tree_
        trees.append([
            t.children_left.tolist(),
            t.children_right.tolist(),
            t.feature.tolist(),
            [round(float(x), 5) for x in t.threshold],
            t.n_node_samples.tolist(),
        ])
    return trees


def pack_rf_trees(rf, n_trees: int = 40) -> list:
    trees = []
    for est in rf.estimators_[:n_trees]:
        t = est.tree_
        probs = []
        for i in range(t.node_count):
            if t.children_left[i] == -1:
                v = t.value[i][0]
                s = float(v.sum()) or 1.0
                probs.append([round(float(x) / s, 3) for x in v])
            else:
                probs.append(None)
        trees.append([
            t.children_left.tolist(),
            t.children_right.tolist(),
            t.feature.tolist(),
            [round(float(x), 4) for x in t.threshold],
            probs,
        ])
    return trees


def build_features_with_prior(hu: pd.DataFrame, hi: pd.DataFrame, step_s: int, cfg: dict, baseline: dict) -> pd.DataFrame:
    """Versi build_features dengan prior baseline dataset saat masa pemanasan < 42 menit."""
    idx = hi.index.intersection(hu.index)
    hu, hi = hu.loc[idx], hi.loc[idx]
    tau = max(1, int(round(cfg["tau_min"] * 60 / step_s)))
    look = max(1, int(round((cfg["tau_min"] + 2) * 60 / step_s)))
    lag, w = max(1, int(round(3 * 60 / step_s))), max(1, int(round(27 * 60 / step_s)))
    mp = max(3, w // 3)
    win = max(1, int(round(30 * 60 / step_s)))

    f = pd.DataFrame(index=idx)
    f["rangebad_h"] = ((hi.ph < 0) | (hi.ph > 14) | (hi.temperature_c <= -100)).astype(int)
    f["rangebad_u"] = ((hu.ph < 0) | (hu.ph > 14) | (hu.temperature_c <= -100)).astype(int)

    hi_s, hu_s = hi.copy(), hu.copy()
    for d in (hi_s, hu_s):
        d.loc[(d.ph < 0) | (d.ph > 14), "ph"] = np.nan
        d.loc[d.temperature_c <= -100, "temperature_c"] = np.nan
        for p in ("turbidity_ntu", "tds_ppm_est", "water_level_cm"):
            d.loc[d[p] < 0, p] = np.nan

    hif = hi_s.rolling(5, min_periods=1).median()
    huf = hu_s.rolling(5, min_periods=1).median()

    for p in PARAMS:
        f[f"spkh_{p}"] = spikes(hi_s[p], 10 * DSCALE[p]).rolling(win, min_periods=1).sum()
        f[f"spku_{p}"] = spikes(hu_s[p], 10 * DSCALE[p]).rolling(win, min_periods=1).sum()
        f[f"missh_{p}"] = hi_s[p].isna().astype(int).rolling(5, min_periods=1).sum()
        f[f"missu_{p}"] = hu_s[p].isna().astype(int).rolling(5, min_periods=1).sum()

    def prior_z(ser: pd.Series, node: str, p: str) -> pd.Series:
        mean = ser.shift(lag).rolling(w, min_periods=mp).mean()
        sd = ser.diff().abs().shift(lag).rolling(w, min_periods=mp).median() * 1.4826 / np.sqrt(2)
        mean = mean.fillna(baseline[node][p]["mean"])
        sd = sd.fillna(baseline[node][p]["sd"])
        return ((ser - mean) / np.maximum(sd, FLOOR[p])).fillna(0.0)

    for p in PARAMS:
        zh = prior_z(hif[p], "HILIR", p)
        zu = prior_z(huf[p], "HULU", p)
        zu_max = zu.rolling(look, min_periods=1).max()
        zu_min = zu.rolling(look, min_periods=1).min()
        zu_sel = np.where(zh >= 0, zu_max, zu_min)
        ex = np.sign(zh) * np.maximum(0.0, np.abs(zh) - np.maximum(0.0, np.sign(zh) * zu_sel))

        hu_lagged = huf[p].shift(tau).fillna(huf[p])
        d = hif[p] - hu_lagged
        d_med = d.rolling(max(1, int(round(24 * 60 * 60 / step_s))), min_periods=max(1, int(round(60 * 60 / step_s)))).median()
        d_med = d_med.fillna(baseline["delta_med"][p])

        hmed = hif[p].rolling(max(1, int(round(24 * 60 * 60 / step_s))), min_periods=max(1, int(round(60 * 60 / step_s)))).median()
        hmed = hmed.fillna(baseline["HILIR"][p]["median"])

        dn = ((d - d_med) / DSCALE[p]).clip(-60, 60).fillna(0.0)
        f[f"hi_{p}"] = hif[p]
        f[f"hu_{p}"] = huf[p]
        f[f"d_{p}"] = d
        f[f"zh_{p}"] = zh.clip(-60, 60)
        f[f"zu_{p}"] = pd.Series(zu_sel, index=idx).clip(-60, 60)
        f[f"ex_{p}"] = pd.Series(np.where(dn.abs() > 1.0, ex, 0.0), index=idx).clip(-60, 60)
        f[f"dn_{p}"] = dn
        f[f"slh_{p}"] = (hif[p].diff(max(1, int(round(5 * 60 / step_s)))) / DSCALE[p]).clip(-60, 60).fillna(0.0)
        f[f"zl_{p}"] = ((hif[p] - hmed) / DSCALE[p]).clip(-60, 60).fillna(0.0)
        f[f"flath_{p}"] = flat_minutes(hi_s[p], step_s).clip(0, 600)
        f[f"flatu_{p}"] = flat_minutes(hu_s[p], step_s).clip(0, 600)

    keep = [c for c in f.columns if c.startswith(("hi_", "hu_", "d_"))]
    rest = [c for c in f.columns if c not in keep]
    f[rest] = f[rest].fillna(0.0)
    return f


def compute_demo_analysis(cfg: dict, iso, rf, baseline: dict) -> dict:
    df = pd.read_csv(DATA / "jagakali_demo_video_5detik.csv")
    hu = to_grid(df[df["node_id"] == "HULU"], cfg["step_s"])
    hi = to_grid(df[df["node_id"] == "HILIR"], cfg["step_s"])
    f = build_features_with_prior(hu, hi, cfg["step_s"], cfg["rules"], baseline)

    x_if = f[cfg["if_features"]].values.astype(float)
    x_rf = f[cfg["rf_features"]].values.astype(float)
    scores = score_from_raw(-iso.score_samples(x_if), cfg["score_c"], cfg["score_k"])
    proba = rf.predict_proba(x_rf)
    preds = rf.classes_[proba.argmax(1)]
    confs = proba.max(1)

    timeline = []
    for ts, (_, row), sc, pm, cf in zip(f.index, f.iterrows(), scores, preds, confs):
        d = decide_status(row, float(sc), cfg["threshold"], str(pm), cfg["rules"], float(cf))
        timeline.append({
            "t": int(ts.timestamp() * 1000),
            "timestamp": ts.isoformat(),
            "status": d["status"],
            "anomaly_score": round(float(sc), 3),
            "threshold": cfg["threshold"],
            "A_t": d["A_t"],
            "N_t": d["N_t"],
            "tau_min": cfg["rules"]["tau_min"],
            "delta": {p: (round(float(row[f"d_{p}"]), 2) if np.isfinite(row[f"d_{p}"]) else None) for p in PARAMS},
            "pattern": d["pattern"],
            "pattern_ml": str(pm),
            "pattern_ml_confidence": round(float(cf), 2),
            "sensor_health": d["sensor_health"],
            "params": d["params"],
            "message": d["message"],
            "source": "dataset_model",
        })

    # Temukan waktu mulai setiap skenario langsung dari kolom label CSV
    hi_raw = df[df["node_id"] == "HILIR"].copy()
    hi_raw["t"] = (pd.to_datetime(hi_raw["timestamp"], format="ISO8601").astype("int64") // 10**6)
    scenarios = {"normal": int(hi_raw["t"].iloc[0])}
    for csv_lab, key in (("hujan", "hujan"), ("pembuangan", "buang"), ("sensor_rusak", "rusak")):
        m = hi_raw[hi_raw["label"] == csv_lab]
        if not m.empty:
            # Mulai sedikit sebelum transisi (3 menit) agar konteks perubahan terlihat
            scenarios[key] = max(int(hi_raw["t"].iloc[0]), int(m["t"].iloc[0]) - 2 * 60 * 1000)

    return {
        "dataset": "jagakali_demo_video_5detik.csv",
        "model": "IsolationForest + PatternRF (jagakali_training_30hari + v2)",
        "threshold": cfg["threshold"],
        "scenarios": scenarios,
        "timeline": timeline,
    }


def main():
    cfg = json.loads((MODELS / "model_config.json").read_text(encoding="utf-8"))
    iso = joblib.load(MODELS / "isolation_forest.joblib")
    rf = joblib.load(MODELS / "pattern_rf.joblib")
    baseline = compute_dataset_baseline()

    runtime = {
        "config": {
            "step_s": cfg["step_s"],
            "threshold": cfg["threshold"],
            "score_c": cfg["score_c"],
            "score_k": cfg["score_k"],
            "max_samples": int(iso._max_samples),
            "if_features": cfg["if_features"],
            "rf_features": cfg["rf_features"],
            "classes": cfg["classes"],
            "rules": cfg["rules"],
            "params": PARAMS,
            "floor": FLOOR,
            "dscale": DSCALE,
        },
        "dataset_baseline": baseline,
        "iso_trees": pack_iso_trees(iso),
        "rf_trees": pack_rf_trees(rf, n_trees=40),
    }

    rt_bytes = gzip.compress(json.dumps(runtime, separators=(",", ":")).encode("utf-8"), compresslevel=9)
    for out_dir in (ROOT / "vercel-app" / "lib", ROOT / "web"):
        out_dir.mkdir(parents=True, exist_ok=True)
        (out_dir / "model_runtime.json.gz").write_bytes(rt_bytes)

    demo = compute_demo_analysis(cfg, iso, rf, baseline)
    demo_text = json.dumps(demo, separators=(",", ":"), ensure_ascii=False)
    for out_dir in (ROOT / "vercel-app" / "public", ROOT / "web"):
        out_dir.mkdir(parents=True, exist_ok=True)
        (out_dir / "demo_analisis.json").write_text(demo_text, encoding="utf-8")

    print(f"model_runtime.json.gz: {len(rt_bytes)/1024:.1f} KB")
    print(f"demo_analisis.json: {len(demo_text)/1024:.1f} KB, {len(demo['timeline'])} menit")
    print("scenarios:", demo["scenarios"])
    for item in demo["timeline"]:
        if item["status"] != "AMAN" or item["timestamp"].endswith(("09:00:00+07:00", "11:45:00+07:00")):
            if item["timestamp"].endswith(("09:00:00+07:00", "10:05:00+07:00", "10:43:00+07:00", "11:13:00+07:00", "11:40:00+07:00", "11:45:00+07:00")):
                print(" ", item["timestamp"][11:16], item["status"], item["anomaly_score"], item["pattern"], item["sensor_health"])


if __name__ == "__main__":
    main()
