package com.kelompok.anemom.ui.skrining.hasil

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Visibility
import androidx.compose.material.icons.outlined.Watch
import androidx.compose.material.icons.outlined.WaterDrop
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.kelompok.anemom.data.model.HbResult
import com.kelompok.anemom.data.model.HbRisk
import com.kelompok.anemom.data.repository.Screening
import com.kelompok.anemom.ui.AppViewModelProvider
import com.kelompok.anemom.ui.components.AnemomCard
import com.kelompok.anemom.ui.components.AnemomChip
import com.kelompok.anemom.ui.components.AnemomOutlinedButton
import com.kelompok.anemom.ui.components.AnemomScreen
import com.kelompok.anemom.ui.components.NoteCard
import com.kelompok.anemom.ui.components.RiskChip
import com.kelompok.anemom.ui.riwayat.hbErrorText
import com.kelompok.anemom.ui.riwayat.hbText
import com.kelompok.anemom.ui.riwayat.indonesian
import com.kelompok.anemom.ui.theme.AmberBg
import com.kelompok.anemom.ui.theme.AmberText
import com.kelompok.anemom.ui.theme.GreenBg
import com.kelompok.anemom.ui.theme.GreenText
import com.kelompok.anemom.ui.theme.Maroon
import com.kelompok.anemom.ui.theme.MutedText
import com.kelompok.anemom.ui.theme.Pink100
import com.kelompok.anemom.ui.theme.Pink500
import java.time.Instant
import java.time.LocalDate
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.time.temporal.ChronoUnit
import kotlin.math.roundToInt

private val dateFormat = DateTimeFormatter.ofPattern("d MMM yyyy", indonesian)
private val dateTimeFormat = DateTimeFormatter.ofPattern("d MMM yyyy · HH.mm", indonesian)

/**
 * Hasil skrining: satu ringkasan saran + kartu Hb darah (lab), AI Scan Mata, dan Smartband (PPG).
 * Saran mengikuti Hb lab (<= 30 hari) atau AI Scan Mata ([summarize]); smartband eksperimental.
 */
@Composable
fun HasilSkriningScreen(
    onBack: () -> Unit,
    onInputHb: () -> Unit,
    onAiScan: () -> Unit,
    onSmartband: () -> Unit,
    viewModel: HasilSkriningViewModel = viewModel(factory = AppViewModelProvider.Factory)
) {
    val state by viewModel.uiState.collectAsStateWithLifecycle()

    AnemomScreen(title = "Hasil skrining", subtitle = "Ringkasan pemeriksaan terbaru Bunda", onBack = onBack) {
        Spacer(Modifier.height(8.dp))
        if (!state.isLoaded) {
            Text("Memuat hasil...", style = MaterialTheme.typography.bodyMedium, color = MutedText)
            return@AnemomScreen
        }
        state.summary?.let { SummaryCard(it) }
        state.error?.let {
            Spacer(Modifier.height(8.dp))
            Text("Sebagian hasil belum bisa dimuat: $it", style = MaterialTheme.typography.bodySmall, color = AmberText)
        }

        Spacer(Modifier.height(16.dp))
        LabCard(state.lab, onInputHb)
        Spacer(Modifier.height(12.dp))
        EyeCard(state.eye, onAiScan)
        Spacer(Modifier.height(12.dp))
        PpgCard(state.ppg, onSmartband)

        Spacer(Modifier.height(16.dp))
        NoteCard(
            "Hasil skrining bukan diagnosis. Kadar Hb darah hanya dapat dipastikan dengan tes darah " +
                "di puskesmas atau laboratorium."
        )
    }
}

@Composable
private fun SummaryCard(s: ScreeningSummary) {
    val (bg, fg) = when (s.tone) {
        SummaryTone.GOOD -> GreenBg to GreenText
        SummaryTone.WARN -> AmberBg to AmberText
        SummaryTone.NEUTRAL -> Pink100 to Maroon
    }
    AnemomCard(Modifier.fillMaxWidth(), containerColor = bg) {
        Text(
            text = when (s.source) {
                SummarySource.HB_LAB -> "Berdasarkan Hb darah (lab)"
                SummarySource.AI_EYE -> "Berdasarkan AI Scan Mata"
                SummarySource.NONE -> "Ringkasan"
            },
            style = MaterialTheme.typography.labelMedium,
            color = fg
        )
        Spacer(Modifier.height(4.dp))
        Text(
            text = s.headline,
            style = MaterialTheme.typography.titleLarge.copy(fontSize = 20.sp, lineHeight = 26.sp),
            fontWeight = FontWeight.Bold,
            color = fg
        )
        Spacer(Modifier.height(6.dp))
        Text(s.detail, style = MaterialTheme.typography.bodyMedium, color = fg)
        s.note?.let {
            Spacer(Modifier.height(8.dp))
            Text(it, style = MaterialTheme.typography.bodySmall, color = fg)
        }
    }
}

@Composable
private fun CardHeader(icon: ImageVector, title: String, tag: String, tagBg: Color, tagFg: Color) {
    Row(verticalAlignment = Alignment.CenterVertically) {
        Icon(icon, contentDescription = null, tint = Pink500, modifier = Modifier.size(22.dp))
        Spacer(Modifier.width(8.dp))
        Text(
            text = title,
            style = MaterialTheme.typography.titleMedium,
            fontWeight = FontWeight.Bold,
            color = Maroon,
            modifier = Modifier.weight(1f)
        )
        AnemomChip(text = tag, containerColor = tagBg, contentColor = tagFg)
    }
    Spacer(Modifier.height(12.dp))
}

@Composable
private fun BigValue(value: String, unit: String?) {
    Row(verticalAlignment = Alignment.Bottom) {
        Text(value, fontSize = 32.sp, fontWeight = FontWeight.Bold, color = Maroon)
        if (unit != null) {
            Spacer(Modifier.width(6.dp))
            Text(unit, style = MaterialTheme.typography.bodyMedium, color = MutedText, modifier = Modifier.padding(bottom = 6.dp))
        }
    }
}

@Composable
private fun Caption(text: String) {
    Text(text, style = MaterialTheme.typography.bodySmall, color = MutedText)
}

@Composable
private fun EmptyState(text: String, action: String, onClick: () -> Unit) {
    Caption(text)
    Spacer(Modifier.height(12.dp))
    AnemomOutlinedButton(text = action, onClick = onClick)
}

@Composable
private fun LabCard(lab: HbResult?, onInputHb: () -> Unit) {
    AnemomCard(Modifier.fillMaxWidth()) {
        CardHeader(Icons.Outlined.WaterDrop, "Hb darah (lab)", "Acuan utama", GreenBg, GreenText)
        if (lab == null) {
            EmptyState("Belum ada hasil Hb dari laboratorium.", "Input Hb darah", onInputHb)
            return@AnemomCard
        }
        val risk = lab.risk ?: HbRisk.classify(lab.value)
        Row(verticalAlignment = Alignment.CenterVertically) {
            Column(Modifier.weight(1f)) { BigValue(hbText(lab.value), "g/dL") }
            RiskChip(risk)
        }
        Spacer(Modifier.height(6.dp))
        Caption(
            listOfNotNull(
                lab.date.format(dateFormat),
                lab.facility.ifBlank { null },
                lab.source.ifBlank { null }
            ).joinToString(" · ")
        )
        val age = ChronoUnit.DAYS.between(lab.date, LocalDate.now())
        if (age > FRESH_LAB_DAYS) {
            Spacer(Modifier.height(6.dp))
            Text("Lebih dari $FRESH_LAB_DAYS hari lalu ($age hari).", style = MaterialTheme.typography.bodySmall, color = AmberText)
        }
    }
}

@Composable
private fun EyeCard(eye: Screening?, onAiScan: () -> Unit) {
    AnemomCard(Modifier.fillMaxWidth()) {
        CardHeader(Icons.Outlined.Visibility, "AI Scan Mata", "Skrining awal", Pink100, Pink500)
        if (eye == null) {
            EmptyState("Belum ada hasil AI Scan Mata.", "Mulai AI Scan Mata", onAiScan)
            return@AnemomCard
        }
        val anemia = eye.label == "anemia"
        AnemomChip(
            text = if (anemia) "Disarankan cek Hb darah" else "Tidak ada tanda anemia",
            containerColor = if (anemia) AmberBg else GreenBg,
            contentColor = if (anemia) AmberText else GreenText
        )
        eye.estHb?.let { est ->
            Spacer(Modifier.height(10.dp))
            Text("Perkiraan Hb dari foto", style = MaterialTheme.typography.labelMedium, color = MutedText)
            BigValue(hbText(est), "g/dL")
            hbErrorText(eye.estHbError)?.let { Caption("Rata-rata meleset $it pada data uji") }
        }
        eye.score?.let { score ->
            Spacer(Modifier.height(8.dp))
            Text(
                text = "Skor AI ${(score * 100).roundToInt()}/100" +
                    (eye.scoreThreshold?.let { " · batas ${(it * 100).roundToInt()}/100" } ?: ""),
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.SemiBold,
                color = Maroon
            )
        }
        Spacer(Modifier.height(6.dp))
        Caption(
            listOfNotNull(
                eye.atText(),
                if (eye.estHb != null) "perkiraan dari warna konjungtiva, bukan Hb darah" else null,
                "model dilatih pada orang dewasa, belum khusus ibu hamil"
            ).joinToString(" · ")
        )
    }
}

@Composable
private fun PpgCard(ppg: Screening?, onSmartband: () -> Unit) {
    AnemomCard(Modifier.fillMaxWidth()) {
        CardHeader(Icons.Outlined.Watch, "Smartband (PPG)", "Eksperimental", AmberBg, AmberText)
        if (ppg == null) {
            EmptyState("Belum ada rekaman smartband.", "Rekam smartband", onSmartband)
            return@AnemomCard
        }
        val est = ppg.estHb
        Text("Estimasi Hb", style = MaterialTheme.typography.labelMedium, color = MutedText)
        if (est != null) {
            BigValue(hbText(est), "g/dL")
        } else {
            Text("Belum tersedia", style = MaterialTheme.typography.titleMedium, color = Maroon)
        }
        val s = ppg.ppg
        val vitals = listOfNotNull(
            s?.heartRate?.let { "Denyut $it bpm" },
            s?.spo2?.let { "SpO2 ±${it.roundToInt()}% (perkiraan)" },
            s?.sqi?.let { "Kualitas sinyal ${it.roundToInt()}%" }
        )
        if (vitals.isNotEmpty()) {
            Spacer(Modifier.height(6.dp))
            Text(vitals.joinToString(" · "), style = MaterialTheme.typography.bodyMedium, color = Maroon)
        }
        Spacer(Modifier.height(6.dp))
        Caption(listOfNotNull(ppg.atText(), s?.durationSeconds?.let { "rekaman $it detik" }).joinToString(" · "))
        Spacer(Modifier.height(8.dp))
        Text(
            text = "Estimasi Hb dari smartband memakai model penelitian yang belum tervalidasi dan " +
                "tidak dipakai untuk saran. Jangan gunakan sebagai pengganti tes darah.",
            style = MaterialTheme.typography.bodySmall,
            color = AmberText
        )
    }
}

private fun Screening.atText(): String? = measuredAt?.let {
    runCatching { Instant.parse(it).atZone(ZoneId.systemDefault()).format(dateTimeFormat) }.getOrNull()
}
