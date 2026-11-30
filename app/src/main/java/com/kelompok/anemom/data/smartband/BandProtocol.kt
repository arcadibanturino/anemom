package com.kelompok.anemom.data.smartband

/**
 * Protokol tambahan firmware smartband V11 (`firmware/anemom_smartband_v11`, algoritma dari firmware
 * riset dosen). Di firmware ini smartband sendiri yang menunggu sinyal stabil, merekam 30 detik,
 * menghitung fitur, lalu mengirim SATU hasil. Aplikasi menampilkan tahapnya dan meneruskan hasilnya ke server.
 *
 * Kotlin murni (tanpa Android) supaya bisa diuji tanpa HP.
 */

/** Tahap pengukuran di smartband (byte ke-1 karakteristik status). */
enum class BandPhase {
    /** Sensor belum menempel jari/kulit. */
    NO_FINGER,

    /** Menunggu sinyal stabil sebelum mulai merekam 30 detik. */
    WAIT_SIGNAL,

    /** Merekam 30 detik (3000 sampel). */
    MEASURING,

    /** Rekaman selesai, menunggu HR dan SpO2 stabil sebelum hasil dikirim. */
    FINAL_CHECK,

    /** Hasil sudah dikirim. */
    DONE
}

/** Status smartband, dikirim tiap ±0,5 detik. */
data class BandStatus(
    val phase: BandPhase,
    /** Sisa detik rekam (30..0). */
    val secondsLeft: Int,
    /** Signal Quality Index 0..100. */
    val sqi: Int,
    /** Denyut jantung (bpm), null bila belum valid. */
    val heartRate: Float?,
    /** SpO2 perkiraan (%), null bila belum valid. Rumus empiris, belum tervalidasi klinis. */
    val spo2: Float?,
    val sampleRateHz: Int,
    val fingerOn: Boolean,
    val resultSent: Boolean,
    /** Rekaman selesai tetapi jumlah sampel kurang: hasil tidak akan dikirim. */
    val lowSample: Boolean,
    /** Rekaman selesai tetapi terlalu banyak bagian berkualitas rendah: hasil tidak akan dikirim. */
    val lowQuality: Boolean,
    val appSession: Boolean,
    /** Hitungan sinyal stabil sebelum rekam (dari [BandProtocol.PRE_STABLE_REQUIRED]). */
    val preStable: Int,
    /** Hitungan stabil akhir (dari [BandProtocol.FINAL_STABLE_REQUIRED]). */
    val finalStable: Int
) {
    /** Rekaman sudah selesai tetapi smartband menolak mengirim hasil: perlu diulang. */
    val rejected: Boolean get() = phase == BandPhase.FINAL_CHECK && (lowSample || lowQuality)
}

/**
 * Hasil satu pengukuran dari smartband: JSON yang sama dengan firmware riset dosen
 * (67 fitur di dataset + beberapa field informasi).
 */
class BandMeasurement(
    /** JSON asli dari smartband. */
    val json: String,
    /** Semua field angka di JSON, mis. `hr_final`, `r_mean`, `ir_kurtosis`. */
    val values: Map<String, Double>,
    val version: String?
) {
    val heartRate: Double? get() = values["hr_final"]
    val spo2: Double? get() = values["spo2_final"]
    val sqi: Double? get() = values["sqi_final"]
    val sampleRateHz: Int get() = values["sample_rate"]?.toInt() ?: 100
    val sampleCount: Int? get() = values["sample_count"]?.toInt()
    val durationSeconds: Int get() = values["duration_sec"]?.toInt() ?: 30

    /** Bagian rekaman yang lolos quality gate (0..1). */
    val qualityValidRatio: Double? get() = values["quality_valid_ratio"]

    /** Fitur untuk model di server: semua field angka kecuali informasi transport/versi. */
    val features: Map<String, Double> get() = values - INFO_FIELDS

    private companion object {
        val INFO_FIELDS = setOf("firmware")
    }
}

object BandProtocol {

    const val PRE_STABLE_REQUIRED = 3
    const val FINAL_STABLE_REQUIRED = 3
    const val ACQUISITION_SECONDS = 30

    /** Status 12 byte; lihat `bleSendStatus()` di firmware. null bila format tidak dikenal. */
    fun parseStatus(b: ByteArray): BandStatus? {
        if (b.size < 12 || u8(b, 0) != 1) return null
        val phase = BandPhase.entries.getOrNull(u8(b, 1)) ?: return null
        val hr10 = u8(b, 4) or (u8(b, 5) shl 8)
        val spo210 = u8(b, 6) or (u8(b, 7) shl 8)
        val flags = u8(b, 9)
        return BandStatus(
            phase = phase,
            secondsLeft = u8(b, 2).coerceAtMost(ACQUISITION_SECONDS),
            sqi = u8(b, 3).coerceAtMost(100),
            heartRate = hr10.takeIf { it > 0 }?.let { it / 10f },
            spo2 = spo210.takeIf { it > 0 }?.let { it / 10f },
            sampleRateHz = u8(b, 8).takeIf { it > 0 } ?: 100,
            fingerOn = flags and 0x01 != 0,
            resultSent = flags and 0x02 != 0,
            lowSample = flags and 0x04 != 0,
            lowQuality = flags and 0x08 != 0,
            appSession = flags and 0x10 != 0,
            preStable = u8(b, 10),
            finalStable = u8(b, 11)
        )
    }

    /**
     * Baca JSON hasil (objek datar: kunci -> angka atau teks). Field angka masuk [BandMeasurement.values].
     * null bila bukan JSON hasil smartband.
     */
    fun parseMeasurement(json: String): BandMeasurement? {
        val text = json.trim()
        if (!text.startsWith("{") || !text.endsWith("}")) return null
        val values = LinkedHashMap<String, Double>()
        var version: String? = null
        for (m in FIELD.findAll(text)) {
            val key = m.groupValues[1]
            val str = m.groupValues[2]
            val num = m.groupValues[3]
            when {
                num.isNotEmpty() -> num.toDoubleOrNull()?.takeIf { it.isFinite() }?.let { values[key] = it }
                key == "version" -> version = str
            }
        }
        // JSON hasil smartband selalu punya "version" dan field fitur; angka nan/inf dibuang per field.
        if (version == null || values.isEmpty()) return null
        return BandMeasurement(text, values, version)
    }

    /** Pola `"kunci": "teks"` atau `"kunci": angka` (termasuk nan/inf yang dibuang). */
    private val FIELD = Regex(
        "\"([A-Za-z0-9_]+)\"\\s*:\\s*(?:\"([^\"]*)\"|(-?[0-9]+(?:\\.[0-9]+)?(?:[eE][-+]?[0-9]+)?|nan|inf|-inf|ovf))"
    )

    private fun u8(b: ByteArray, i: Int) = b[i].toInt() and 0xFF
}

/**
 * Menyambung potongan karakteristik hasil (maks. 180 byte per notifikasi) sampai '\n'.
 * Tidak thread-safe; panggil dari satu thread (callback GATT).
 */
class ResultAssembler(private val maxBytes: Int = 16_384) {
    private val buffer = StringBuilder()

    /** Tambah satu potongan. Mengembalikan baris JSON utuh bila sudah lengkap. */
    fun add(chunk: ByteArray): String? {
        buffer.append(String(chunk, Charsets.UTF_8))
        if (buffer.length > maxBytes) {
            buffer.setLength(0)
            return null
        }
        val end = buffer.indexOf("\n")
        if (end < 0) return null
        val line = buffer.substring(0, end).trim()
        buffer.delete(0, end + 1)
        return line.takeIf { it.isNotEmpty() }
    }

    fun reset() = buffer.setLength(0)
}
