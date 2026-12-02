"""YOLOv8-seg (`konjungtiva_v1_best.pt`) di server.

Bobot: 1 kelas ("conjunctiva"), yolov8n-seg, dilatih imgsz 640. Taruh di models/segmentation/yolo/best.pt
(atau set env YOLO_MODEL). Kontrak sama dengan U-Net: foto asli masuk, mask 256 x 256 (seluruh foto
diperkecil langsung ke 256 x 256, rasio tidak dipertahankan) keluar.

Catatan: pengklasifikasi (features.py + bundle joblib) dilatih dari mask U-Net. Mengganti segmenter
mengubah fitur warna, jadi hasil label/est_hb dengan YOLO harus divalidasi dulu (tools/compare_segmenters.py)
atau pengklasifikasi dilatih ulang dengan mask YOLO.
"""
from __future__ import annotations

from pathlib import Path

import numpy as np
from PIL import Image

from .base import MASK_SIZE, SegmenterInfo, SegResult

IMGSZ = 640
CONF = 0.25
THRESHOLD = 0.5


class YoloSegmenter:
    info = SegmenterInfo(
        segmenter="yolo",
        architecture="yolov8n-seg",
        model_name="conjunctiva-yolov8-server",
        model_version="0.0.1",
    )

    def __init__(self, model_path: Path):
        from ultralytics import YOLO  # impor di sini: hanya dibutuhkan bila 'yolo' diaktifkan

        if not Path(model_path).is_file():
            raise FileNotFoundError(f"Bobot YOLO tidak ada: {model_path}")
        self._model = YOLO(str(model_path), task="segment")

    def segment(self, image_rgb: np.ndarray) -> SegResult:
        # ultralytics memakai BGR untuk array numpy. retina_masks=True -> mask berukuran foto asli,
        # sehingga perubahan ke 256 x 256 sama geometrinya dengan U-Net (tanpa padding letterbox).
        r = self._model.predict(
            np.ascontiguousarray(image_rgb[..., ::-1]),
            imgsz=IMGSZ, conf=CONF, retina_masks=True, verbose=False,
        )[0]
        if r.masks is None or len(r.masks) == 0:
            return SegResult(mask=np.zeros((MASK_SIZE, MASK_SIZE), np.float32), threshold=THRESHOLD)

        best = int(r.boxes.conf.argmax())          # deteksi dengan skor tertinggi
        m = r.masks.data[best].cpu().numpy().astype(np.float32)  # [H, W], 0..1
        m = np.asarray(Image.fromarray(m, mode="F").resize((MASK_SIZE, MASK_SIZE), Image.BILINEAR), np.float32)
        return SegResult(mask=np.clip(m, 0.0, 1.0), threshold=THRESHOLD)
