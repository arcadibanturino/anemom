# ml-service: layanan AI mata Anemom

Proses Python terpisah di VPS, hanya mendengarkan `127.0.0.1:8001`. Dipanggil API PHP (`INFERENCE_URL`), bukan oleh aplikasi.

```
app.py                       endpoint /health, /segment/eye, /predict/eye, /predict/ppg (BERSAMA)
anemom_ml/config.py          pengaturan lewat environment                         (BERSAMA)
anemom_ml/segmenters/base.py kontrak segmenter (mask 256 x 256)                   (BERSAMA)
anemom_ml/features.py        fitur warna G1 (tahap 2)                             (BERSAMA, belum diisi)
anemom_ml/classifier.py      klasifikasi + estimasi Hb dari bundle joblib         (BERSAMA)
anemom_ml/ppg.py             estimasi Hb dari fitur PPG smartband (model JSON)    (BERSAMA)
anemom_ml/segmenters/unet.py U-Net (.tflite yang sama dengan di HP)               (tim U-Net)
anemom_ml/segmenters/yolo.py YOLOv8-seg (konjungtiva_v1_best.pt, models/segmentation/yolo/best.pt)  (tim YOLO)
tools/compare_segmenters.py  Dice/IoU/waktu tiap segmenter pada data uji yang sama
tools/train_eye_v2.py        latih ulang model mata v2 dari dataset Eyes-defy-anemia
models/                      berkas model (dataset TIDAK disimpan di repo)
```

## Menjalankan

```bash
python3 -m venv .venv && . .venv/bin/activate
pip install -r requirements.txt            # eksperimen YOLO: pip install -r requirements-yolo.txt
uvicorn app:app --host 127.0.0.1 --port 8001
curl -s localhost:8001/health
curl -s -F image=@foto_mata.jpg localhost:8001/predict/eye
```

| Environment | Bawaan | Keterangan |
|---|---|---|
| `ENABLED_SEGMENTERS` | `unet` | Dimuat saat start, mis. `unet,yolo` |
| `DEFAULT_SEGMENTER` | `unet` | Dipakai bila permintaan tidak mengirim `segmenter` |
| `CLASSIFIER_BUNDLE` | `models/classifier/eye_v2_RESEARCH_ONLY.joblib` | Model lama: `models/classifier/g2_two_candidates_RESEARCH_ONLY.joblib` |
| `CLASSIFIER_CANDIDATE` | `RF_unet_balanced` | Bundle lama: `RF_legacy27` atau `LR_robust_extended` |
| `HB_REGRESSOR` | `RF_hb_unet` | Estimasi Hb dari warna; kosongkan untuk bundle lama (est_hb null) |
| `UNET_MODEL`, `YOLO_MODEL` | folder `models/` | Jalur berkas model |
| `MIN_MASK_AREA`, `MAX_MASK_AREA` | `0.03`, `0.60` | Harus sama dengan `MaskQuality.kt` |

## Status saat ini

- `/segment/eye` dan `/predict/eye` berjalan di VPS (diuji 25 Nov 2026).
- Fitur warna: `anemom_ml/g1_feature_extraction.py` disalin APA ADANYA dari tim AI (`Anemom_G1_Untuk_Backend.zip`);
  `features.py` hanya pembungkus (resize `cv2.INTER_AREA`, komponen mask terbesar, minimal 80 piksel).
- **Model mata v2 (30 Nov 2026, bawaan):** `eye_v2_RESEARCH_ONLY.joblib` dari `tools/train_eye_v2.py`.
  Fitur dari mask U-Net (sama dengan saat dipakai), bobot seimbang per negara (data latih India 75% anemia,
  Italia 17%: model g2 belajar jalan pintas "foto India = anemia"), ambang Youden dari CV latih 0,4279.
  Uji 33 subjek Jalur D lewat `/predict/eye`: sensitivitas 11/13, spesifisitas 16/20, AUC 0,86
  (g2: 10/13, 12/20, AUC 0,82; India spesifisitas 0/7 -> 3/7).
  **Estimasi Hb** (`est_hb`, RandomForestRegressor): MAE uji 1,27 g/dL (menebak rata-rata 2,08), r = 0,70;
  cenderung ke tengah (rentang 9,7-15,5), anemia berat bisa diremehkan. Label/saran tetap dari klasifikasi.
- Model lama `RF_legacy27` (g2, ambang 0,2848) tetap ada; cara kembali ada di `deploy/anemom-ml.service`.
- **scikit-learn harus 1.6.1** (versi saat bundle joblib dibuat). `/health` menampilkan `sklearn_warning` bila beda.
- Model `research_only`, label dewasa (F Hb<12, M Hb<13), dilatih dari foto beralat bantu. Hasil adalah skor
  skrining, bukan diagnosis. Foto berbeda dari mata yang sama bisa memberi skor berbeda (10% vs 37% pada uji).
- Setelah menyalin berkas ke VPS: `sudo chmod -R a+rX /opt/anemom/ml-service` (layanan berjalan sebagai user
  `anemom-ml`; berkas yang tidak bisa dibaca membuat layanan gagal start).
- Unit systemd: `deploy/anemom-ml.service`.

## Estimasi Hb dari smartband (PPG)

`POST /predict/ppg` JSON `{"features": {...}}` (67 fitur firmware V11) -> `{"est_hb", "model_name", "model_version", "research_only": true, "missing_features", ...}`.
Dipanggil server saat aplikasi mengirim `POST screenings/ppg`. Model: `models/ppg/ppg_hb_ridge.json` (Ridge dari dataset dosen,
110 pengukuran; JSON, bukan pickle, jadi tidak bergantung versi scikit-learn). **Eksperimental:** MAE CV 1,86 g/dL,
sama dengan menebak rata-rata (1,82); estimasi selalu sekitar 13 g/dL. Tidak dipakai untuk saran.
Ganti model: taruh JSON baru dengan format sama, atur `PPG_MODEL`, restart layanan.

## Membandingkan U-Net dan YOLO

```bash
ENABLED_SEGMENTERS=unet,yolo python tools/compare_segmenters.py /data/eyes-defy-anemia/India \
    --ids data_uji_ids.txt --out hasil_perbandingan.csv
```
`--ids` berisi nama folder data **uji** (satu per baris). Pakai daftar yang sama untuk kedua model, dan jangan memasukkan folder yang dipakai melatih model mana pun.
