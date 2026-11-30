-- Model mata v2: klasifikasi risiko + estimasi Hb dari warna konjungtiva (ml-service /predict/eye).
-- Berkas: ml-service/models/classifier/eye_v2_RESEARCH_ONLY.joblib (dibuat tools/train_eye_v2.py).
-- Dilatih 184 subjek Eyes-defy-anemia (mask U-Net, bobot seimbang per negara); diuji 33 subjek Jalur D.
-- Estimasi Hb (RF_hb_unet) dicatat di metrics baris ini; tabel ai_models belum punya task khusus estimasi Hb mata.
-- Model lama g2-rf27 dinonaktifkan tetapi barisnya tetap ada (riwayat lama tetap menunjuk ke sana).
INSERT INTO ai_models (name, task, architecture, version, runtime, file_path, metrics, is_active) VALUES
  ('conjunctiva-color-rf', 'eye_anemia_cls', 'random_forest', 'eye-v2-rf27', 'sklearn_server',
   'ml-service/models/classifier/eye_v2_RESEARCH_ONLY.joblib#RF_unet_balanced',
   JSON_OBJECT('n_train', 184, 'n_test', 33, 'threshold', 0.4279,
               'test_sensitivity', 0.846, 'test_specificity', 0.8, 'test_auc', 0.858,
               'hb_model', 'RF_hb_unet / eye-v2-hb27', 'hb_test_mae_g_dl', 1.272,
               'hb_baseline_mean_mae_g_dl', 2.081, 'hb_test_pearson_r', 0.697,
               'label_rule', 'adult F<12, M<13', 'research_only', TRUE), 1)
ON DUPLICATE KEY UPDATE file_path = VALUES(file_path), metrics = VALUES(metrics), is_active = 1;

UPDATE ai_models SET is_active = 0
WHERE task = 'eye_anemia_cls' AND runtime = 'sklearn_server'
  AND NOT (name = 'conjunctiva-color-rf' AND version = 'eye-v2-rf27');

-- KEMBALI ke model lama (jalankan bila ml-service dikembalikan ke g2):
-- UPDATE ai_models SET is_active = (version = 'g2-rf27')
-- WHERE task = 'eye_anemia_cls' AND runtime = 'sklearn_server';
