package com.kelompok.anemom.ui.skrining.hasil

import com.kelompok.anemom.data.model.HbResult
import com.kelompok.anemom.data.repository.Screening
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Test
import java.time.LocalDate

/** Aturan ringkasan layar Hasil skrining. */
class ScreeningSummaryTest {

    private val today = LocalDate.of(2026, 11, 30)

    private fun lab(value: Float, daysAgo: Long) =
        HbResult(date = today.minusDays(daysAgo), value = value, facility = "", source = "Laboratorium")

    private fun eye(label: String?, status: String = "done") = Screening(
        id = 1, method = "ai_eye", status = status, measuredAt = "2026-11-29T02:00:00Z", label = label,
        estHb = null, confidence = null, score = 0.4f, scoreThreshold = 0.28f, inferenceSource = "server"
    )

    @Test
    fun hb_lab_baru_menentukan_saran() {
        val s = summarize(lab(12.4f, 5), eye("non_anemia"), today)
        assertEquals(SummarySource.HB_LAB, s.source)
        assertEquals(SummaryTone.GOOD, s.tone)
        assertNull(s.note)
    }

    @Test
    fun hb_lab_rendah_menang_atas_scan_mata_dan_dicatat() {
        val s = summarize(lab(9.8f, 3), eye("non_anemia"), today)
        assertEquals(SummarySource.HB_LAB, s.source)
        assertEquals(SummaryTone.WARN, s.tone)
        assertNotNull(s.note)
    }

    @Test
    fun hb_lab_lama_saran_dari_scan_mata() {
        val s = summarize(lab(12.4f, 45), eye("anemia"), today)
        assertEquals(SummarySource.AI_EYE, s.source)
        assertEquals(SummaryTone.WARN, s.tone)
        assertNotNull(s.note) // Hb lab sudah 45 hari
    }

    @Test
    fun batas_30_hari_masih_dianggap_baru() {
        assertEquals(SummarySource.HB_LAB, summarize(lab(12f, 30), null, today).source)
        assertEquals(SummarySource.NONE, summarize(lab(12f, 31), null, today).source)
    }

    @Test
    fun scan_mata_belum_selesai_diabaikan() {
        assertEquals(SummarySource.NONE, summarize(null, eye(null, status = "processing"), today).source)
        assertEquals(SummaryTone.NEUTRAL, summarize(null, null, today).tone)
    }
}
