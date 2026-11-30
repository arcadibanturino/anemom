"""Latih model mata versi 2 (klasifikasi risiko + estimasi Hb) dari dataset Eyes-defy-anemia.

Perbedaan dengan bundle g2 (tim AI):
  - Fitur dihitung dari mask U-Net (sama dengan saat dipakai di server), bukan mask buatan tangan.
  - Bobot seimbang per negara: di India dan Italia, anemia dan tidak-anemia sama berat. Data latih India
    75% anemia dan Italia 17%, sehingga model g2 belajar jalan pintas "foto bergaya India = anemia".
  - Tambahan regresi Hb (RandomForestRegressor) untuk `est_hb`.
  - Ambang dipilih dengan indeks Youden pada CV data latih, bukan pada data uji.

33 subjek uji Jalur D TIDAK dipakai untuk melatih; metrik uji dihitung pada mereka.

Pemakaian (di folder ml-service, venv dengan scikit-learn==1.6.1):
  python tools/train_eye_v2.py <folder_India> <folder_Italy> models/classifier/eye_v2_RESEARCH_ONLY.joblib
Folder negara berisi subfolder per subjek (foto .jpg) dan India.xlsx / Italy.xlsx (Number, Hgb, Gender).
"""
from __future__ import annotations

import glob
import os
import sys
from datetime import date
from pathlib import Path

import cv2
import joblib
import numpy as np
import pandas as pd
import sklearn
from sklearn.ensemble import RandomForestClassifier, RandomForestRegressor
from sklearn.impute import SimpleImputer
from sklearn.metrics import roc_auc_score
from sklearn.model_selection import KFold, StratifiedKFold
from sklearn.pipeline import Pipeline

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from anemom_ml import features, segmenters  # noqa: E402
from anemom_ml import g1_feature_extraction as g1  # noqa: E402

TEST = {("India", n) for n in [10, 11, 29, 39, 43, 47, 53, 57, 64, 67, 75, 78, 89, 94]} | \
       {("Italy", n) for n in [1, 2, 18, 19, 25, 28, 30, 31, 47, 66, 68, 89, 94, 98, 104, 105, 108, 109, 123]}
FEATS = list(g1.LEGACY)
SEED = 42


def load(country: str, folder: str, seg) -> pd.DataFrame:
    xl = pd.read_excel(glob.glob(os.path.join(folder, "*.xlsx"))[0]).set_index("Number")
    rows = []
    for d in sorted(glob.glob(os.path.join(folder, "*")), key=lambda p: (len(p), p)):
        if not os.path.isdir(d):
            continue
        n = int(os.path.basename(d))
        try:
            hgb = float(str(xl.loc[n, "Hgb"]).replace(",", "."))
        except (KeyError, ValueError):
            print(f"  {country} {n}: Hgb tidak ada, dilewati")
            continue
        jpg = [f for f in glob.glob(os.path.join(d, "*")) if f.lower().endswith((".jpg", ".jpeg"))]
        if not jpg:
            print(f"  {country} {n}: tanpa foto, dilewati")
            continue
        rgb = cv2.cvtColor(cv2.imread(jpg[0], cv2.IMREAD_COLOR), cv2.COLOR_BGR2RGB)  # EXIF diterapkan
        try:
            f = features.extract(rgb, seg.segment(rgb).binary)  # SAMA dengan /predict/eye
        except features.MaskRejected as e:
            print(f"  {country} {n}: mask ditolak ({e}), dilewati")
            continue
        gender = str(xl.loc[n, "Gender"]).strip().upper()
        rows.append({"country": country, "subject": n, "hgb": hgb, "gender": gender,
                     "test": (country, n) in TEST, **{k: f[k] for k in FEATS}})
    return pd.DataFrame(rows)


def country_weights(d: pd.DataFrame) -> np.ndarray:
    w = np.ones(len(d))
    for c in d.country.unique():
        for a in (True, False):
            sel = ((d.country == c) & (d.anemia == a)).to_numpy()
            if sel.sum():
                w[sel] = 1.0 / sel.sum()
    return w * len(d) / w.sum()


def classifier() -> Pipeline:
    return Pipeline([("impute", SimpleImputer(strategy="median")),
                     ("clf", RandomForestClassifier(class_weight="balanced_subsample", max_depth=5, max_features=0.6,
                                                    min_samples_leaf=5, n_estimators=500, n_jobs=-1,
                                                    random_state=SEED))])


def regressor() -> Pipeline:
    return Pipeline([("impute", SimpleImputer(strategy="median")),
                     ("reg", RandomForestRegressor(n_estimators=500, max_depth=6, min_samples_leaf=5, max_features=0.6,
                                                   n_jobs=-1, random_state=SEED))])


def youden(y: np.ndarray, p: np.ndarray) -> float:
    best, bt = -2.0, 0.5
    for t in np.unique(p):
        pr = p >= t
        j = (pr & y).sum() / max(y.sum(), 1) + (~pr & ~y).sum() / max((~y).sum(), 1) - 1
        if j > best:
            best, bt = j, float(t)
    return bt


def binary_stats(y: np.ndarray, pred: np.ndarray, score: np.ndarray) -> dict:
    return {"n": int(len(y)), "anemia": int(y.sum()),
            "sensitivity": round(float((pred & y).sum() / max(y.sum(), 1)), 3),
            "specificity": round(float((~pred & ~y).sum() / max((~y).sum(), 1)), 3),
            "auc": round(float(roc_auc_score(y, score)), 3) if len(set(y)) == 2 else None}


def main(india: str, italy: str, out: str) -> None:
    os.chdir(Path(__file__).resolve().parent.parent)
    seg = segmenters.get("unet")
    print("Menghitung fitur (U-Net) ...")
    d = pd.concat([load("India", india, seg), load("Italy", italy, seg)], ignore_index=True)
    d["anemia"] = ((d.gender == "F") & (d.hgb < 12)) | ((d.gender == "M") & (d.hgb < 13))
    tr, te = d[~d.test].reset_index(drop=True), d[d.test].reset_index(drop=True)
    if len(te) != len(TEST):
        print(f"PERINGATAN: subjek uji hanya {len(te)} dari {len(TEST)}")
    Xtr, Xte = tr[FEATS].to_numpy(), te[FEATS].to_numpy()
    ytr, yte = tr.anemia.to_numpy(), te.anemia.to_numpy()
    w = country_weights(tr)

    # --- klasifikasi: ambang dari CV latih (5-fold x 3) ---
    oof, cnt = np.zeros(len(tr)), np.zeros(len(tr))
    for rep in range(3):
        for a, b in StratifiedKFold(5, shuffle=True, random_state=rep).split(Xtr, ytr):
            m = classifier().fit(Xtr[a], ytr[a], clf__sample_weight=w[a])
            oof[b] += m.predict_proba(Xtr[b])[:, 1]
            cnt[b] += 1
    oof /= cnt
    thr = youden(ytr, oof)
    clf = classifier().fit(Xtr, ytr, clf__sample_weight=w)
    p = clf.predict_proba(Xte)[:, list(clf.classes_).index(1)]
    cls_test = {"all": binary_stats(yte, p >= thr, p)}
    for c in ("India", "Italy"):
        s = (te.country == c).to_numpy()
        cls_test[c] = binary_stats(yte[s], (p >= thr)[s], p[s])

    # --- regresi Hb ---
    htr, hte = tr.hgb.to_numpy(), te.hgb.to_numpy()
    roof, rcnt = np.zeros(len(tr)), np.zeros(len(tr))
    for rep in range(3):
        for a, b in KFold(5, shuffle=True, random_state=rep).split(Xtr):
            roof[b] += regressor().fit(Xtr[a], htr[a]).predict(Xtr[b])
            rcnt[b] += 1
    roof /= rcnt
    reg = regressor().fit(Xtr, htr)
    hp = reg.predict(Xte)
    reg_metrics = {
        "cv_mae": round(float(np.abs(roof - htr).mean()), 3),
        "test_mae": round(float(np.abs(hp - hte).mean()), 3),
        "test_mae_predict_mean": round(float(np.abs(hte - htr.mean()).mean()), 3),
        "test_pearson_r": round(float(np.corrcoef(hp, hte)[0, 1]), 3),
        "test_within_1gdl": round(float((np.abs(hp - hte) <= 1).mean()), 3),
        "test_pred_range": [round(float(hp.min()), 2), round(float(hp.max()), 2)],
    }

    bundle = {
        "research_only": True,
        "image_size": 256,
        "segmentation_threshold": 0.5,
        "feature_extraction": features.FEATURE_VERSION,
        "mask_source": "unet (anemom_unet_fp32.tflite)",
        "label_rule": "adult dataset: F Hb<12; M Hb<13",
        "training": (f"Eyes-defy-anemia, {len(tr)} subjek non-uji (India {int((tr.country == 'India').sum())}, "
                     f"Italy {int((tr.country == 'Italy').sum())}); 33 subjek uji Jalur D tidak dipakai; "
                     f"bobot seimbang per negara; dibuat {date.today().isoformat()}"),
        "sklearn_version": sklearn.__version__,
        "classifiers": {"RF_unet_balanced": {"model": clf, "feature_names": FEATS, "threshold_exploratory": thr,
                                             "metrics": {"cv_auc": round(float(roc_auc_score(ytr, oof)), 3),
                                                         "test": cls_test}}},
        "regressors": {"RF_hb_unet": {"model": reg, "feature_names": FEATS, "metrics": reg_metrics}},
        "warning": ("Bukan alat diagnosis. Dilatih pada dewasa India/Italia, belum divalidasi pada ibu hamil "
                    "Indonesia. Galat estimasi Hb rata-rata sekitar 1,3 g/dL; anemia berat bisa diremehkan."),
    }
    Path(out).parent.mkdir(parents=True, exist_ok=True)
    joblib.dump(bundle, out, compress=3)
    print(f"\nTersimpan: {out} ({os.path.getsize(out) / 1e6:.1f} MB)")
    print(f"Ambang klasifikasi (Youden, CV latih): {thr:.4f}")
    for k, v in cls_test.items():
        print(f"Uji klasifikasi {k}: {v}")
    print(f"Regresi Hb: {reg_metrics}")


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:4])
