package com.kelompok.anemom.ui.skrining.hasil

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.kelompok.anemom.data.model.HbResult
import com.kelompok.anemom.data.repository.HbRepository
import com.kelompok.anemom.data.repository.Screening
import com.kelompok.anemom.data.repository.ScreeningRepository
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.onStart
import kotlinx.coroutines.flow.stateIn
import java.time.LocalDate

data class HasilSkriningUiState(
    val isLoaded: Boolean = false,
    val summary: ScreeningSummary? = null,
    val lab: HbResult? = null,
    val eye: Screening? = null,
    /** Rekaman smartband terakhir yang selesai (boleh tanpa estimasi Hb). */
    val ppg: Screening? = null,
    val error: String? = null
)

/**
 * Hasil skrining: hasil TERBARU masing-masing pemeriksaan (Hb lab, AI Scan Mata, Smartband) beserta
 * ringkasan saran ([summarize]). Ikut diperbarui saat ada hasil baru (riwayat dimuat ulang).
 */
class HasilSkriningViewModel(
    hbRepository: HbRepository,
    screeningRepository: ScreeningRepository
) : ViewModel() {

    // Skrining boleh gagal dimuat tanpa menghalangi Hb lab, dan sebaliknya.
    private val screenings = screeningRepository.history.onStart { emit(emptyList()) }
    private val labs = hbRepository.results.onStart { emit(emptyList()) }

    val uiState: StateFlow<HasilSkriningUiState> = combine(
        labs,
        screenings,
        hbRepository.loadError,
        screeningRepository.historyError
    ) { hb, scans, hbError, scanError ->
        val lab = hb.maxByOrNull { it.date }
        val eye = scans.filter { it.isUsableEye() }.maxByOrNull { it.measuredAt.orEmpty() }
        val ppg = scans.filter { it.method == "ppg_band" && it.status == "done" }.maxByOrNull { it.measuredAt.orEmpty() }
        HasilSkriningUiState(
            isLoaded = true,
            summary = summarize(lab, eye, LocalDate.now()),
            lab = lab,
            eye = eye,
            ppg = ppg,
            error = scanError ?: hbError
        )
    }.stateIn(viewModelScope, SharingStarted.WhileSubscribed(5_000), HasilSkriningUiState())
}
