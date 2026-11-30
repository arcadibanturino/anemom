package com.kelompok.anemom.ui.skrining.smartband

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.kelompok.anemom.data.remote.dto.PpgRequest
import com.kelompok.anemom.data.repository.ScreeningRepository
import com.kelompok.anemom.data.smartband.BandMeasurement
import com.kelompok.anemom.data.smartband.BandPhase
import com.kelompok.anemom.data.smartband.BandStatus
import com.kelompok.anemom.data.smartband.PpgQuality
import com.kelompok.anemom.data.smartband.PpgRecording
import com.kelompok.anemom.data.smartband.SmartbandInfo
import com.kelompok.anemom.data.smartband.SmartbandRepository
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Job
import kotlinx.coroutines.async
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.takeWhile
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull
import java.time.Instant
import java.util.UUID
import kotlin.math.roundToInt

/** Hitung mundur sebelum merekam (detik). Hanya mode lama (simulasi / firmware lama). */
const val PREPARE_SECONDS = 10

/** Lama rekaman PPG (detik). 30 detik sesuai asistensi 28 Nov 2026 (dataset PPG juga 30 detik). */
const val RECORD_SECONDS = 30

/** Lebar potongan gelombang yang tampil di layar (detik). */
private const val WINDOW_SECONDS = 4

/**
 * Batas tunggu hasil dari smartband (mode alat): menunggu sinyal stabil + 30 detik rekam + cek akhir.
 * Lewat dari ini dianggap gagal (mis. sensor kurang menempel), Bunda diminta mengulang.
 */
private const val DEVICE_RESULT_TIMEOUT_MS = 150_000L

enum class PpgStage {
    /** Mode lama: hitung mundur di aplikasi. */
    PREPARING,

    /** Mode alat: smartband menunggu jari menempel dan sinyal stabil. */
    WAITING_SIGNAL,

    RECORDING,

    /** Mode alat: rekaman selesai, smartband menunggu HR dan SpO2 stabil. */
    FINAL_CHECK,

    DONE, UPLOADING, UPLOADED, ERROR
}

data class PpgRecordUiState(
    val stage: PpgStage = PpgStage.PREPARING,
    val isSimulated: Boolean = false,
    /** true = smartband mengukur sendiri (firmware V11); tahap diambil dari [bandStatus]. */
    val deviceMode: Boolean = false,
    val device: SmartbandInfo? = null,
    val countdown: Int = PREPARE_SECONDS,
    val recordedSeconds: Int = 0,
    /** Sampel kanal merah terakhir (maks. [waveCapacity]) untuk digambar. */
    val wave: List<Float> = emptyList(),
    val waveCapacity: Int = 0,
    val quality: PpgQuality? = null,
    /** Status terakhir dari smartband (mode alat). */
    val bandStatus: BandStatus? = null,
    /** Hasil dari smartband (mode alat), siap dikirim. */
    val measurement: BandMeasurement? = null,
    val errorMessage: String? = null,
    val recordingId: String? = null,
    /** Estimasi Hb dari server (model eksperimental), diisi setelah terkirim. */
    val estimatedHb: Float? = null
) {
    val progress: Float get() = recordedSeconds / RECORD_SECONDS.toFloat()
}

/**
 * Rekam PPG, mulai otomatis saat layar dibuka.
 *
 * Mode alat (firmware V11, [SmartbandRepository.measuresOnDevice]): smartband menunggu sinyal stabil,
 * merekam 30 detik, mengecek kestabilan, lalu mengirim hasil berisi fitur (algoritma riset dosen).
 * Aplikasi menampilkan tahapnya, lalu hasil + fitur dikirim ke server (`POST screenings/ppg`).
 *
 * Mode lama (simulasi / firmware lama): hitung mundur [PREPARE_SECONDS] detik, rekam [RECORD_SECONDS]
 * detik di aplikasi, lalu disimpan lewat [SmartbandRepository.uploadRecording].
 */
class PpgRecordViewModel(
    private val repository: SmartbandRepository,
    private val screeningRepository: ScreeningRepository
) : ViewModel() {

    private val _uiState = MutableStateFlow(
        PpgRecordUiState(
            isSimulated = repository.isSimulated,
            device = repository.connectedDevice.value
        )
    )
    val uiState: StateFlow<PpgRecordUiState> = _uiState.asStateFlow()

    private var recordJob: Job? = null
    private var recording: PpgRecording? = null
    private var startedAtMillis: Long = 0

    init {
        viewModelScope.launch {
            repository.connectedDevice.collect { d -> _uiState.update { it.copy(device = d) } }
        }
        start()
    }

    /** Mulai (atau ulangi) pengukuran. */
    fun start() {
        recordJob?.cancel()
        recording = null
        val deviceMode = repository.measuresOnDevice
        recordJob = viewModelScope.launch {
            _uiState.update {
                it.copy(
                    stage = if (deviceMode) PpgStage.WAITING_SIGNAL else PpgStage.PREPARING,
                    deviceMode = deviceMode,
                    countdown = PREPARE_SECONDS,
                    recordedSeconds = 0,
                    wave = emptyList(),
                    quality = null,
                    bandStatus = null,
                    measurement = null,
                    errorMessage = null,
                    recordingId = null,
                    estimatedHb = null
                )
            }

            val device = repository.connectedDevice.value
            if (device == null) {
                fail("Smartband belum tersambung. Sambungkan dulu di Koneksi Bluetooth.")
                return@launch
            }
            if (deviceMode) recordOnDevice(device) else recordInApp(device)
        }
    }

    // ---------------- Mode alat (firmware V11) ----------------

    private suspend fun recordOnDevice(device: SmartbandInfo) {
        val rate = repository.sampleRateHz
        val window = rate * WINDOW_SECONDS
        // Sampel mentah selama smartband merekam 30 detik, disimpan di HP sebagai cadangan.
        val red = ArrayList<Float>(rate * RECORD_SECONDS)
        val ir = ArrayList<Float>(rate * RECORD_SECONDS)
        val wave = ArrayDeque<Float>(window)
        startedAtMillis = System.currentTimeMillis()
        _uiState.update { it.copy(waveCapacity = window) }

        val result: BandMeasurement? = try {
            coroutineScope {
                // Dengarkan hasil dan status SEBELUM aliran dimulai (aliran yang menulis "mulai").
                val resultDeferred = async { repository.measurements.first() }
                val statusJob = launch {
                    repository.bandStatus.collect { s ->
                        if (s.phase == BandPhase.MEASURING && _uiState.value.bandStatus?.phase != BandPhase.MEASURING) {
                            // Rekaman 30 detik di smartband baru mulai: ulangi cadangan sampel dari sini.
                            red.clear()
                            ir.clear()
                            startedAtMillis = System.currentTimeMillis()
                        }
                        _uiState.update {
                            it.copy(
                                bandStatus = s,
                                stage = stageOf(s),
                                recordedSeconds = when (s.phase) {
                                    BandPhase.MEASURING -> RECORD_SECONDS - s.secondsLeft
                                    BandPhase.FINAL_CHECK, BandPhase.DONE -> RECORD_SECONDS
                                    else -> 0
                                }
                            )
                        }
                        if (s.rejected) {
                            throw DeviceRejected(
                                if (s.lowSample) "Data rekaman smartband tidak lengkap."
                                else "Kualitas sinyal selama rekaman kurang baik."
                            )
                        }
                    }
                }
                val streamJob = launch {
                    repository.streamPpg().collect { chunk ->
                        chunk.red.forEach {
                            if (wave.size >= window) wave.removeFirst()
                            wave.addLast(it)
                        }
                        if (_uiState.value.bandStatus?.phase == BandPhase.MEASURING) {
                            red.addAll(chunk.red)
                            ir.addAll(chunk.ir)
                        }
                        _uiState.update { it.copy(wave = wave.toList(), quality = chunk.quality) }
                    }
                }
                val m = withTimeoutOrNull(DEVICE_RESULT_TIMEOUT_MS) { resultDeferred.await() }
                // Berhenti mengalir = aplikasi menulis "berhenti" ke smartband.
                streamJob.cancel()
                statusJob.cancel()
                resultDeferred.cancel()
                m
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: DeviceRejected) {
            fail("${e.message} Pastikan sensor menempel pas dan tetap diam, lalu ulangi.")
            return
        } catch (e: Exception) {
            fail(e.message ?: "Rekaman terhenti.")
            return
        }

        if (result == null) {
            fail(
                "Smartband belum mendapat sinyal yang stabil. Pastikan jari/kulit menempel pas pada sensor, " +
                    "duduk tenang, lalu ulangi."
            )
            return
        }
        recording = PpgRecording(
            deviceId = device.id,
            sampleRateHz = rate,
            startedAtMillis = startedAtMillis,
            red = red.toFloatArray(),
            ir = ir.toFloatArray()
        )
        _uiState.update {
            it.copy(stage = PpgStage.DONE, measurement = result, recordedSeconds = RECORD_SECONDS)
        }
    }

    private fun stageOf(s: BandStatus): PpgStage = when (s.phase) {
        BandPhase.NO_FINGER, BandPhase.WAIT_SIGNAL -> PpgStage.WAITING_SIGNAL
        BandPhase.MEASURING -> PpgStage.RECORDING
        BandPhase.FINAL_CHECK, BandPhase.DONE -> PpgStage.FINAL_CHECK
    }

    private class DeviceRejected(message: String) : Exception(message)

    // ---------------- Mode lama (simulasi / firmware lama) ----------------

    private suspend fun recordInApp(device: SmartbandInfo) {
        for (s in PREPARE_SECONDS downTo 1) {
            _uiState.update { it.copy(countdown = s) }
            delay(1_000)
        }

        val rate = repository.sampleRateHz
        val target = rate * RECORD_SECONDS
        val window = rate * WINDOW_SECONDS
        val red = ArrayList<Float>(target)
        val ir = ArrayList<Float>(target)
        startedAtMillis = System.currentTimeMillis()
        _uiState.update { it.copy(stage = PpgStage.RECORDING, waveCapacity = window) }

        try {
            repository.streamPpg()
                .takeWhile { red.size < target }
                .collect { chunk ->
                    val take = minOf(chunk.red.size, target - red.size)
                    red.addAll(chunk.red.subList(0, take))
                    ir.addAll(chunk.ir.subList(0, minOf(take, chunk.ir.size)))
                    _uiState.update {
                        it.copy(
                            recordedSeconds = red.size / rate,
                            wave = red.takeLast(window),
                            quality = chunk.quality
                        )
                    }
                }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            fail(e.message ?: "Rekaman terhenti.")
            return
        }

        recording = PpgRecording(
            deviceId = device.id,
            sampleRateHz = rate,
            startedAtMillis = startedAtMillis,
            red = red.toFloatArray(),
            ir = ir.toFloatArray()
        )
        _uiState.update { it.copy(stage = PpgStage.DONE, recordedSeconds = RECORD_SECONDS) }
    }

    // ---------------- Kirim ----------------

    /**
     * Mode alat: hasil + fitur dari smartband dikirim ke server; sampel mentah disimpan di HP.
     * Mode lama: rekaman disimpan lewat [SmartbandRepository.uploadRecording].
     */
    fun upload() {
        val rec = recording ?: return
        val state = _uiState.value
        if (state.stage != PpgStage.DONE) return
        val measurement = state.measurement
        viewModelScope.launch {
            _uiState.update { it.copy(stage = PpgStage.UPLOADING, errorMessage = null) }
            var estimate: Float? = null
            val sent: Result<String> = if (measurement != null) {
                // Cadangan sinyal mentah di HP; gagal menyimpan tidak menghalangi pengiriman hasil.
                repository.uploadRecording(rec)
                screeningRepository.submitPpg(requestOf(measurement, rec))
                    .map { s -> estimate = s.estHb; s.id.toString() }
            } else {
                repository.uploadRecording(rec)
            }
            sent
                .onSuccess { id ->
                    _uiState.update { it.copy(stage = PpgStage.UPLOADED, recordingId = id, estimatedHb = estimate) }
                }
                .onFailure { e ->
                    _uiState.update { it.copy(stage = PpgStage.DONE, errorMessage = "Gagal mengirim: ${e.message}") }
                }
        }
    }

    private fun requestOf(m: BandMeasurement, rec: PpgRecording): PpgRequest {
        val sqi = m.sqi
        return PpgRequest(
            clientUuid = UUID.randomUUID().toString(),
            deviceUid = rec.deviceId,
            startedAt = Instant.ofEpochMilli(rec.startedAtMillis).toString(),
            durationSeconds = m.durationSeconds,
            sampleRateHz = m.sampleRateHz,
            sampleCount = m.sampleCount,
            heartRate = m.heartRate?.roundToInt()?.takeIf { it in 20..250 },
            spo2 = m.spo2?.toFloat()?.takeIf { it in 50f..100f },
            signalQuality = when {
                sqi == null -> null
                sqi >= 60 -> "baik"
                sqi >= 40 -> "cukup"
                else -> "buruk"
            },
            qualityScore = m.qualityValidRatio?.toFloat()?.coerceIn(0f, 1f),
            features = m.features
            // result tidak diisi: server menghitung estimasi Hb dari fitur (ml-service /predict/ppg).
        )
    }

    private fun fail(message: String) {
        _uiState.update { it.copy(stage = PpgStage.ERROR, errorMessage = message) }
    }
}
