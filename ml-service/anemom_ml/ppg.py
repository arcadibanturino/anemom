"""Estimasi Hb dari fitur PPG smartband (firmware V11, algoritma riset dosen).

Model disimpan sebagai JSON (regresi linear + standardisasi), bukan pickle: tidak bergantung pada
versi scikit-learn dan aman dimuat. Fitur yang tidak dikirim diisi rata-rata data latih.

EKSPERIMENTAL: dari 110 pengukuran dataset dosen, model belum lebih baik daripada menebak rata-rata
(lihat `metrics` di berkas model). Hasil hanya untuk ditampilkan berlabel, tidak untuk saran.
"""
from __future__ import annotations

import json
import math
from dataclasses import dataclass
from pathlib import Path

import numpy as np


@dataclass
class PpgEstimate:
    est_hb: float
    missing: list[str]
    out_of_range: list[str]


class PpgHbModel:
    def __init__(self, path: Path):
        m = json.loads(Path(path).read_text(encoding="utf-8"))
        self.name: str = m["name"]
        self.version: str = m["version"]
        self.research_only: bool = bool(m.get("research_only", True))
        self.metrics: dict = m.get("metrics", {})
        self.features: list[str] = list(m["features"])
        self._impute = np.array([float(m["impute"][f]) for f in self.features])
        self._mean = np.array(m["scaler_mean"], dtype=float)
        self._scale = np.array(m["scaler_scale"], dtype=float)
        self._coef = np.array(m["coef"], dtype=float)
        self._intercept = float(m["intercept"])
        self._clip = tuple(m.get("clip", [3.0, 20.0]))
        n = len(self.features)
        if not (len(self._mean) == len(self._scale) == len(self._coef) == n):
            raise ValueError("Ukuran berkas model PPG tidak konsisten")

    def predict(self, features: dict) -> PpgEstimate:
        x = self._impute.copy()
        missing: list[str] = []
        for i, name in enumerate(self.features):
            v = features.get(name)
            if isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v):
                x[i] = float(v)
            else:
                missing.append(name)
        z = (x - self._mean) / self._scale
        # Fitur jauh di luar data latih (> 6 simpangan baku) dicatat agar mudah dilacak.
        out = [self.features[i] for i in np.where(np.abs(z) > 6)[0]]
        hb = float(z @ self._coef + self._intercept)
        hb = min(max(hb, self._clip[0]), self._clip[1])
        return PpgEstimate(round(hb, 1), missing, out)
