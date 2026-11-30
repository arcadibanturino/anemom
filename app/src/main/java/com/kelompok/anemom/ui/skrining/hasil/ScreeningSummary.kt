package com.kelompok.anemom.ui.skrining.hasil

import com.kelompok.anemom.data.model.HbResult
import com.kelompok.anemom.data.model.HbRisk
import com.kelompok.anemom.data.repository.Screening
import java.time.LocalDate
import java.time.temporal.ChronoUnit

/**
 * Aturan ringkasan layar Hasil skrining (keputusan 28-30 Nov 2026):
 *  1. Hb lab <= [FRESH_LAB_DAYS] hari -> saran mengikuti Hb lab (hasil terukur).
 *  2. Selain itu -> saran mengikuti AI Scan Mata terakhir.
 *  3. Smartband (PPG) TIDAK ikut menentukan saran: estimasi Hb dari model eksperimental.
 * Bila AI Scan Mata berbeda dengan Hb lab, Hb lab yang dipakai dan perbedaannya dicatat.
 *
 * Kotlin murni supaya bisa diuji tanpa Android.
 */
const val FRESH_LAB_DAYS = 30L

enum class SummaryTone { GOOD, WARN, NEUTRAL }

enum class SummarySource { HB_LAB, AI_EYE, NONE }

data class ScreeningSummary(
    val source: SummarySource,
    val tone: SummaryTone,
    val headline: String,
    val detail: String,
    /** Catatan tambahan (hasil berbeda, Hb lab sudah lama), null bila tidak ada. */
    val note: String? = null
)

/** Hasil AI Scan Mata yang sudah selesai dan berlabel. */
fun Screening.isUsableEye(): Boolean = method == "ai_eye" && status == "done" && label != null

fun summarize(latestLab: HbResult?, latestEye: Screening?, today: LocalDate): ScreeningSummary {
    val eye = latestEye?.takeIf { it.isUsableEye() }
    val labAgeDays = latestLab?.let { ChronoUnit.DAYS.between(it.date, today) }
    val labFresh = labAgeDays != null && labAgeDays in 0..FRESH_LAB_DAYS

    if (latestLab != null && labFresh) {
        val risk = latestLab.risk ?: HbRisk.classify(latestLab.value)
        val low = risk != HbRisk.NORMAL
        val eyeDiffers = eye != null && (eye.label == "anemia") != low
        return ScreeningSummary(
            source = SummarySource.HB_LAB,
            tone = if (low) SummaryTone.WARN else SummaryTone.GOOD,
            headline = if (low) "Hb darah Bunda di bawah normal" else "Hb darah Bunda normal",
            detail = if (low) {
                "Konsultasikan dengan bidan atau dokter dan minum TTD sesuai anjuran."
            } else {
                "Tetap minum TTD sesuai anjuran dan periksa Hb sesuai jadwal kontrol."
            },
            note = if (eyeDiffers) {
                "Hasil AI Scan Mata berbeda dengan hasil lab. Yang dipakai adalah hasil lab karena terukur langsung."
            } else {
                null
            }
        )
    }

    val staleNote = labAgeDays?.let { "Hasil Hb lab terakhir sudah $it hari lalu. Sebaiknya periksa ulang." }
    if (eye != null) {
        val anemia = eye.label == "anemia"
        return ScreeningSummary(
            source = SummarySource.AI_EYE,
            tone = if (anemia) SummaryTone.WARN else SummaryTone.GOOD,
            headline = if (anemia) "Disarankan cek Hb darah" else "Belum ada tanda anemia",
            detail = if (anemia) {
                "Skor AI Scan Mata di atas batas skrining. Periksa Hb di puskesmas atau laboratorium."
            } else {
                "Berdasarkan AI Scan Mata. Ini skrining awal, bukan diagnosis; tetap periksa Hb sesuai jadwal."
            },
            note = staleNote
        )
    }

    return ScreeningSummary(
        source = SummarySource.NONE,
        tone = SummaryTone.NEUTRAL,
        headline = if (latestLab != null) "Belum ada skrining terbaru" else "Belum ada hasil skrining",
        detail = "Mulai AI Scan Mata atau masukkan hasil Hb darah dari laboratorium.",
        note = staleNote
    )
}
