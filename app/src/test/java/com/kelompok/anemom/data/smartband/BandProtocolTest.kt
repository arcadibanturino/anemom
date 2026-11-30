package com.kelompok.anemom.data.smartband

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Protokol firmware smartband V11. Data uji diambil dari keluaran firmware
 * `firmware/anemom_smartband_v11` yang dijalankan di PC (stub Arduino/BLE).
 */
class BandProtocolTest {

    private fun hex(s: String) = ByteArray(s.length / 2) { s.substring(it * 2, it * 2 + 2).toInt(16).toByte() }

    /** JSON hasil dari firmware (sama formatnya dengan dataset dosen). */
    private val firmwareJson = "{\"version\":\"V11.2\",\"duration_sec\":30,\"actual_duration_sec\":31.256,\"sample_rate\":100,\"effective_sample_rate\":95.982,\"sample_count\":3000,\"expected_samples\":3000,\"sample_completion_ratio\":1.0000,\"acquisition_duration_ms\":31256,\"quality_total_points\":62,\"quality_good_points\":62,\"quality_bad_points\":0,\"quality_valid_ratio\":1.0000,\"valid_feature_points\":62,\"valid_ratio\":1.0000,\"red_final\":190591,\"ir_final\":228180,\"hr_final\":76.51,\"spo2_final\":99.00,\"sqi_final\":65.04,\"r_final\":0.448770,\"dc_red\":191217.234,\"ac_red\":264.208,\"dc_ir\":229729.922,\"ac_ir\":707.003,\"per_final\":0.9278,\"strength_final\":0.3078,\"red_pi\":0.00138172,\"ir_pi\":0.00307754,\"ac_red_ir_ratio\":0.373701,\"dc_red_ir_ratio\":0.832357,\"red_mean\":190416.500,\"red_std\":245.325,\"red_min\":190000,\"red_max\":190833,\"red_range\":833,\"red_median\":190416.500,\"red_rms\":190416.656,\"red_skew\":0.00000,\"red_kurtosis\":1.79904,\"ir_mean\":225527.797,\"ir_std\":311.529,\"ir_min\":225000,\"ir_max\":226058,\"ir_range\":1058,\"ir_median\":225529.000,\"ir_rms\":225528.016,\"ir_skew\":0.00323,\"ir_kurtosis\":1.80190,\"hr_mean\":76.781,\"hr_std\":0.568,\"hr_median\":76.800,\"hr_min\":76.000,\"hr_max\":77.600,\"spo2_mean\":97.197,\"spo2_std\":0.163,\"spo2_median\":97.200,\"spo2_min\":97.000,\"spo2_max\":97.400,\"r_mean\":0.484403,\"r_std\":0.003353,\"r_min\":0.480000,\"r_max\":0.489000,\"r_median\":0.483000,\"sqi_mean\":65.435,\"sqi_std\":1.719,\"sqi_median\":65.000,\"sqi_min\":63.000,\"sqi_max\":68.000,\"per_mean\":0.90984,\"per_std\":0.00813,\"per_median\":0.91000,\"strength_mean\":0.21468,\"strength_std\":0.01118,\"feature_points\":62,\"feature_valid_points\":62,\"firmware\":\"anemom-ble-1\"}"

    @Test
    fun status_dari_firmware() {
        val s = BandProtocol.parseStatus(hex("01030041fd02de0364110003"))!!
        assertEquals(BandPhase.FINAL_CHECK, s.phase)
        assertEquals(0, s.secondsLeft)
        assertEquals(65, s.sqi)
        assertEquals(76.5f, s.heartRate!!, 0.01f)
        assertEquals(99.0f, s.spo2!!, 0.01f)
        assertEquals(100, s.sampleRateHz)
        assertTrue(s.fingerOn)
        assertTrue(s.appSession)
        assertEquals(3, s.finalStable)
        assertFalse(s.rejected)
    }

    @Test
    fun status_ditolak_bila_kualitas_kurang() {
        val b = hex("01030041fd02de0364110003")
        b[9] = (b[9].toInt() or 0x08).toByte()
        assertTrue(BandProtocol.parseStatus(b)!!.rejected)
    }

    @Test
    fun status_format_salah() {
        assertNull(BandProtocol.parseStatus(ByteArray(5)))
        val b = hex("01030041fd02de0364110003")
        b[0] = 9
        assertNull(BandProtocol.parseStatus(b))
    }

    @Test
    fun hasil_disambung_dari_potongan_180_byte() {
        val bytes = (firmwareJson + "\r\n").toByteArray()
        val asm = ResultAssembler()
        var line: String? = null
        bytes.toList().chunked(180).forEach { chunk ->
            val r = asm.add(chunk.toByteArray())
            if (r != null) line = r
        }
        assertEquals(firmwareJson, line)
    }

    @Test
    fun hasil_berisi_fitur_dataset() {
        val m = BandProtocol.parseMeasurement(firmwareJson)
        assertNotNull(m)
        m!!
        assertEquals("V11.2", m.version)
        assertEquals(76.51, m.heartRate!!, 1e-9)
        assertEquals(3000, m.sampleCount)
        assertEquals(100, m.sampleRateHz)
        // Kolom fitur dataset dosen (67) harus ada semua.
        for (k in DATASET_COLUMNS) assertTrue("fitur $k hilang", k in m.features)
    }

    @Test
    fun angka_nan_dibuang_per_field() {
        val m = BandProtocol.parseMeasurement("{\"version\":\"V11.2\",\"hr_final\":nan,\"r_mean\":0.5}")!!
        assertFalse("hr_final" in m.values)
        assertEquals(0.5, m.values["r_mean"]!!, 1e-9)
        assertNull(BandProtocol.parseMeasurement("bukan json"))
    }

    private companion object {
        val DATASET_COLUMNS = listOf(
            "sample_rate",
            "effective_sample_rate",
            "quality_total_points",
            "quality_good_points",
            "quality_bad_points",
            "quality_valid_ratio",
            "valid_feature_points",
            "valid_ratio",
            "red_final",
            "ir_final",
            "hr_final",
            "spo2_final",
            "sqi_final",
            "r_final",
            "dc_red",
            "ac_red",
            "dc_ir",
            "ac_ir",
            "per_final",
            "strength_final",
            "red_pi",
            "ir_pi",
            "ac_red_ir_ratio",
            "dc_red_ir_ratio",
            "red_mean",
            "red_std",
            "red_min",
            "red_max",
            "red_range",
            "red_median",
            "red_rms",
            "red_skew",
            "red_kurtosis",
            "ir_mean",
            "ir_std",
            "ir_min",
            "ir_max",
            "ir_range",
            "ir_median",
            "ir_rms",
            "ir_skew",
            "ir_kurtosis",
            "hr_mean",
            "hr_std",
            "hr_median",
            "hr_min",
            "hr_max",
            "spo2_mean",
            "spo2_std",
            "spo2_median",
            "spo2_min",
            "spo2_max",
            "r_mean",
            "r_std",
            "r_min",
            "r_max",
            "r_median",
            "sqi_mean",
            "sqi_std",
            "sqi_median",
            "sqi_min",
            "sqi_max",
            "per_mean",
            "per_std",
            "per_median",
            "strength_mean",
            "strength_std",
        )
    }
}
