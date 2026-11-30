-- Model estimasi Hb dari fitur PPG smartband (firmware V11, dataset dosen 110 pengukuran).
-- Berkas: ml-service/models/ppg/ppg_hb_ridge.json (dibaca ml-service, endpoint POST /predict/ppg).
-- EKSPERIMENTAL: MAE CV 1,86 g/dL vs menebak rata-rata 1,82 g/dL. Estimasi ditampilkan berlabel,
-- tidak mengisi risk/label skrining dan tidak dipakai untuk saran.
INSERT INTO ai_models (name, task, architecture, version, runtime, file_path, metrics, is_active) VALUES
  ('ppg-hb-ridge', 'ppg_hb', 'ridge', 'dosen-ridge-1', 'sklearn_server', 'ml-service/models/ppg/ppg_hb_ridge.json',
   JSON_OBJECT('n_train', 110, 'mae_g_dl', 1.862, 'baseline_mean_mae_g_dl', 1.822, 'auc_hb_below_11', 0.43,
               'research_only', TRUE), 1)
ON DUPLICATE KEY UPDATE file_path = VALUES(file_path), metrics = VALUES(metrics), is_active = 1;

UPDATE ai_models SET is_active = 0 WHERE task = 'ppg_hb' AND NOT (name = 'ppg-hb-ridge' AND version = 'dosen-ridge-1');
