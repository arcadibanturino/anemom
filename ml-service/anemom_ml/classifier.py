"""Klasifikasi anemia dan estimasi Hb dari fitur warna (tahap 2), memakai bundle joblib.

Bundle `eye_v2_RESEARCH_ONLY.joblib` (bawaan, dibuat `tools/train_eye_v2.py`) berisi `classifiers` dan
`regressors`. Bundle lama `g2_two_candidates_RESEARCH_ONLY.joblib` hanya berisi `classifiers` (tanpa
estimasi Hb) dan tetap bisa dipakai lewat CLASSIFIER_BUNDLE + CLASSIFIER_CANDIDATE.

Berkas joblib adalah pickle: hanya muat berkas dari tim sendiri, jangan dari sumber lain.
"""
from __future__ import annotations

import math
import warnings
from dataclasses import dataclass
from pathlib import Path

import joblib
import numpy as np
import sklearn

# Nama dan versi di tabel ai_models untuk tiap kandidat.
DB_MODELS = {
    "RF_legacy27": ("conjunctiva-color-rf", "g2-rf27"),
    "LR_robust_extended": ("conjunctiva-color-lr", "g2-lr35"),
    "RF_unet_balanced": ("conjunctiva-color-rf", "eye-v2-rf27"),
    "RF_hb_unet": ("conjunctiva-hb-rf", "eye-v2-hb27"),
}

# TODO(tim AI): pastikan kelas 1 = anemia (label_rule: F Hb<12; M Hb<13).
ANEMIA_CLASS = 1


@dataclass
class Prediction:
    label: str            # "anemia" / "non_anemia"
    confidence: float     # keyakinan terhadap label yang dipilih, 0..1
    p_anemia: float
    threshold: float


_BUNDLES: dict[Path, tuple[dict, set]] = {}


def _load_bundle(path: Path) -> tuple[dict, set]:
    """Muat bundle sekali per proses. -> (bundle, versi scikit-learn saat bundle dibuat)."""
    path = Path(path).resolve()
    if path not in _BUNDLES:
        # sklearn membuang _sklearn_version saat memuat; versi asal hanya terlihat dari peringatannya.
        with warnings.catch_warnings(record=True) as caught:
            warnings.simplefilter("always")
            bundle = joblib.load(path)
        trained = {getattr(w.message, "original_sklearn_version", None) for w in caught} - {None}
        if bundle.get("sklearn_version"):
            trained.add(bundle["sklearn_version"])
        _BUNDLES[path] = (bundle, trained)
    return _BUNDLES[path]


def _version_warning(trained: set) -> tuple[str, str | None]:
    version = next(iter(trained), sklearn.__version__)
    if version != sklearn.__version__:
        return version, (f"Model dibuat dengan scikit-learn {version}, server memakai "
                         f"{sklearn.__version__}. Pasang scikit-learn=={version}.")
    return version, None


class ColorClassifier:
    def __init__(self, bundle_path: Path, candidate: str):
        bundle, trained = _load_bundle(bundle_path)
        if candidate not in bundle["classifiers"]:
            raise KeyError(f"Kandidat {candidate!r} tidak ada; pilihan: {list(bundle['classifiers'])}")
        c = bundle["classifiers"][candidate]
        self.candidate = candidate
        self.model = c["model"]
        self.feature_names: list[str] = list(c["feature_names"])
        self.threshold = float(c["threshold_exploratory"])
        self.feature_version = bundle.get("feature_extraction")
        self.research_only = bool(bundle.get("research_only", True))
        self.warning = bundle.get("warning")
        self.db_name, self.db_version = DB_MODELS.get(candidate, (candidate, "unknown"))
        classes = list(self.model.classes_)
        if ANEMIA_CLASS not in classes:
            raise ValueError(f"Kelas {ANEMIA_CLASS} tidak ada di model: {classes}")
        self._idx = classes.index(ANEMIA_CLASS)
        # Pickle sklearn hanya aman dipakai dengan versi yang sama saat model dibuat.
        self.trained_sklearn, self.version_warning = _version_warning(trained)

    def predict(self, features: dict[str, float]) -> Prediction:
        # Fitur yang tidak ada -> NaN; SimpleImputer di pipeline mengisinya dengan median data latih.
        x = np.array([[features.get(n, math.nan) for n in self.feature_names]], dtype=np.float64)
        p = float(self.model.predict_proba(x)[0, self._idx])
        anemia = p >= self.threshold
        return Prediction(
            label="anemia" if anemia else "non_anemia",
            confidence=round(p if anemia else 1.0 - p, 3),
            p_anemia=round(p, 4),
            threshold=self.threshold,
        )


class HbRegressor:
    """Estimasi Hb (g/dL) dari fitur warna yang sama dengan klasifikasi. Hanya ada di bundle v2."""

    def __init__(self, bundle_path: Path, name: str):
        bundle, trained = _load_bundle(bundle_path)
        regs = bundle.get("regressors") or {}
        if name not in regs:
            raise KeyError(f"Regresi {name!r} tidak ada di {Path(bundle_path).name}; pilihan: {list(regs)}")
        r = regs[name]
        self.name = name
        self.model = r["model"]
        self.feature_names: list[str] = list(r["feature_names"])
        metrics = r.get("metrics") or {}
        # Galat rata-rata pada 33 subjek uji; ditampilkan aplikasi sebagai "meleset rata-rata ±x g/dL".
        self.mae = metrics.get("test_mae")
        self.metrics = metrics
        self.db_name, self.db_version = DB_MODELS.get(name, (name, "unknown"))
        self.trained_sklearn, self.version_warning = _version_warning(trained)

    def predict(self, features: dict[str, float]) -> float:
        x = np.array([[features.get(n, math.nan) for n in self.feature_names]], dtype=np.float64)
        return round(float(self.model.predict(x)[0]), 1)
