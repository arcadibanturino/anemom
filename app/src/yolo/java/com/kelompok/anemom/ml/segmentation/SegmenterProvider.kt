package com.kelompok.anemom.ml.segmentation

import android.content.Context

/**
 * Pintu masuk model segmentasi untuk flavor `yolo` (pasangan berkas yang sama di app/src/unet).
 *
 * Pembagian tugas:
 *  - [create]     : YOLO, untuk foto akhir (satu kali jalan per foto, jadi berat tidak masalah).
 *  - [createLive] : U-Net yang ringan, untuk petunjuk live kamera (belasan frame per detik) dan untuk
 *                   mencari potongan ketat di sekitar konjungtiva. Foto akhir sudah dipotong oleh petunjuk
 *                   live itu, jadi konjungtiva memenuhi bingkai, ukuran yang paling cocok untuk YOLO.
 */
object SegmenterProvider {
    fun create(context: Context): ConjunctivaSegmenter = YoloSegmenter(context.applicationContext)

    @Suppress("UNUSED_PARAMETER")
    fun createLive(context: Context, final: ConjunctivaSegmenter): ConjunctivaSegmenter =
        UnetTfliteSegmenter(context.applicationContext)
}
