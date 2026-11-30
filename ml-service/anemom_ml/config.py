"""Konfigurasi dari environment. Semua jalur relatif terhadap folder ml-service/."""
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MODELS = ROOT / "models"

# Model segmentasi yang dipakai bila permintaan tidak menyebut `segmenter`.
DEFAULT_SEGMENTER = os.environ.get("DEFAULT_SEGMENTER", "unet")

# Segmenter yang dimuat saat server jalan. Contoh: "unet" atau "unet,yolo".
ENABLED_SEGMENTERS = [s.strip() for s in os.environ.get("ENABLED_SEGMENTERS", "unet").split(",") if s.strip()]

UNET_MODEL = Path(os.environ.get("UNET_MODEL", MODELS / "segmentation/unet/anemom_unet_fp32.tflite"))
YOLO_MODEL = Path(os.environ.get("YOLO_MODEL", MODELS / "segmentation/yolo/best.pt"))

# Bundle v2 (tools/train_eye_v2.py): klasifikasi RF_unet_balanced + regresi Hb RF_hb_unet.
# Kembali ke model lama: CLASSIFIER_BUNDLE=models/classifier/g2_two_candidates_RESEARCH_ONLY.joblib,
# CLASSIFIER_CANDIDATE=RF_legacy27, HB_REGRESSOR= (kosong).
CLASSIFIER_BUNDLE = Path(os.environ.get(
    "CLASSIFIER_BUNDLE", MODELS / "classifier/eye_v2_RESEARCH_ONLY.joblib"))
if not CLASSIFIER_BUNDLE.is_absolute():
    CLASSIFIER_BUNDLE = ROOT / CLASSIFIER_BUNDLE
# Kandidat di dalam bundle: v2 -> RF_unet_balanced; g2 -> RF_legacy27 atau LR_robust_extended.
CLASSIFIER_CANDIDATE = os.environ.get("CLASSIFIER_CANDIDATE", "RF_unet_balanced")
# Model estimasi Hb di bundle yang sama. Kosong = tidak ada estimasi Hb (est_hb null).
HB_REGRESSOR = os.environ.get("HB_REGRESSOR", "RF_hb_unet").strip()

# Pemeriksaan kualitas mask: SAMA dengan MaskQuality.kt di Android.
MIN_MASK_AREA = float(os.environ.get("MIN_MASK_AREA", "0.03"))
MAX_MASK_AREA = float(os.environ.get("MAX_MASK_AREA", "0.60"))

# Estimasi Hb dari fitur PPG smartband (JSON, lihat anemom_ml/ppg.py).
PPG_MODEL = Path(os.environ.get("PPG_MODEL", MODELS / "ppg/ppg_hb_ridge.json"))
