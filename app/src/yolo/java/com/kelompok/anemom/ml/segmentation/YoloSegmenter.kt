package com.kelompok.anemom.ml.segmentation

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import org.tensorflow.lite.Interpreter
import java.io.FileInputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.MappedByteBuffer
import java.nio.channels.FileChannel
import kotlin.math.exp
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * Segmentasi konjungtiva dengan YOLOv8n-seg (konjungtiva_v1_best.pt -> TFLite float32). Hanya di flavor `yolo`.
 *
 * Model hasil ekspor Ultralytics:
 *  - input   float32 [1, 3, 640, 640] (NCHW, RGB, 0..1), foto di-letterbox (rasio dipertahankan, sisi dilapisi abu 114)
 *  - output0 float32 [1, 37, 8400]: 4 kotak (cx, cy, w, h) + 1 skor kelas + 32 koefisien mask
 *  - output1 float32 [1, 32, 160, 160]: prototipe mask
 * Susunan tensor dibaca dari model (NCHW/NHWC, kotak ternormalisasi atau piksel), jadi tahan terhadap beda versi ekspor.
 *
 * Hasil: mask 256 x 256 atas SELURUH foto (sama geometrinya dengan U-Net dan dengan yolo.py di server).
 * Tanpa deteksi -> mask nol (MaskQuality menolaknya sebagai TOO_SMALL).
 */
class YoloSegmenter(context: Context) : ConjunctivaSegmenter {

    override val info = SegmenterInfo(
        segmenter = "yolo",
        architecture = "yolov8n-seg",
        modelName = "conjunctiva-yolov8-tflite",
        modelVersion = "0.0.1"
    )

    private val interpreter = Interpreter(
        loadModel(context, MODEL_ASSET),
        Interpreter.Options().setNumThreads(Runtime.getRuntime().availableProcessors().coerceIn(2, 4))
    )

    private val inputNchw: Boolean
    private val detIndex: Int
    private val protoIndex: Int
    private val detChannelsFirst: Boolean   // [1, 37, 8400] (true) atau [1, 8400, 37] (false)
    private val protoChannelsFirst: Boolean // [1, 32, 160, 160] (true) atau [1, 160, 160, 32] (false)
    private val numAnchors: Int
    private val numCh: Int                  // 4 + kelas + koefisien
    private val numCoef: Int
    private val protoSize: Int

    private val input: ByteBuffer
    private val detBuf: ByteBuffer
    private val protoBuf: ByteBuffer
    private val letterbox = Bitmap.createBitmap(SIZE, SIZE, Bitmap.Config.ARGB_8888)
    private val pixels = IntArray(SIZE * SIZE)

    init {
        val inShape = interpreter.getInputTensor(0).shape()
        require(inShape.size == 4) { "Input YOLO tidak terduga: ${inShape.toList()}" }
        inputNchw = inShape[1] == 3
        val hw = if (inputNchw) inShape[2] to inShape[3] else inShape[1] to inShape[2]
        require(hw.first == SIZE && hw.second == SIZE) { "Input YOLO harus ${SIZE}x$SIZE: ${inShape.toList()}" }

        var det = -1
        var proto = -1
        for (i in 0 until interpreter.outputTensorCount) {
            val s = interpreter.getOutputTensor(i).shape()
            if (s.size == 3) det = i else if (s.size == 4) proto = i
        }
        require(det >= 0 && proto >= 0) { "Output YOLO-seg tidak terduga (butuh deteksi dan prototipe)." }
        detIndex = det
        protoIndex = proto

        val d = interpreter.getOutputTensor(det).shape()
        detChannelsFirst = d[1] < d[2]
        numCh = if (detChannelsFirst) d[1] else d[2]
        numAnchors = if (detChannelsFirst) d[2] else d[1]

        val p = interpreter.getOutputTensor(proto).shape()
        protoChannelsFirst = p[1] < p[2]
        numCoef = if (protoChannelsFirst) p[1] else p[3]
        protoSize = if (protoChannelsFirst) p[2] else p[1]
        require(numCh == 4 + 1 + numCoef) { "Kolom deteksi $numCh != 4 + 1 kelas + $numCoef koefisien." }

        input = ByteBuffer.allocateDirect(4 * 3 * SIZE * SIZE).order(ByteOrder.nativeOrder())
        detBuf = ByteBuffer.allocateDirect(4 * numCh * numAnchors).order(ByteOrder.nativeOrder())
        protoBuf = ByteBuffer.allocateDirect(4 * numCoef * protoSize * protoSize).order(ByteOrder.nativeOrder())
    }

    @Synchronized
    override fun segment(image: Bitmap): SegmentationResult {
        // 1) Letterbox ke 640 x 640 (rasio dipertahankan, sisi abu 114), RGB 0..1.
        val r = min(SIZE.toFloat() / image.width, SIZE.toFloat() / image.height)
        val newW = (image.width * r).roundToInt().coerceIn(1, SIZE)
        val newH = (image.height * r).roundToInt().coerceIn(1, SIZE)
        val dx = (SIZE - newW) / 2
        val dy = (SIZE - newH) / 2
        val canvas = Canvas(letterbox)
        canvas.drawColor(Color.rgb(PAD, PAD, PAD))
        val scaled = Bitmap.createScaledBitmap(image, newW, newH, true)
        canvas.drawBitmap(scaled, dx.toFloat(), dy.toFloat(), Paint(Paint.FILTER_BITMAP_FLAG))
        if (scaled !== image) scaled.recycle()
        letterbox.getPixels(pixels, 0, SIZE, 0, 0, SIZE, SIZE)

        input.rewind()
        val fb = input.asFloatBuffer()
        if (inputNchw) {
            for (p in pixels) fb.put(((p shr 16) and 0xFF) / 255f)
            for (p in pixels) fb.put(((p shr 8) and 0xFF) / 255f)
            for (p in pixels) fb.put((p and 0xFF) / 255f)
        } else {
            for (p in pixels) {
                fb.put(((p shr 16) and 0xFF) / 255f)
                fb.put(((p shr 8) and 0xFF) / 255f)
                fb.put((p and 0xFF) / 255f)
            }
        }
        input.rewind(); detBuf.rewind(); protoBuf.rewind()

        interpreter.runForMultipleInputsOutputs(
            arrayOf<Any>(input),
            mapOf(detIndex to detBuf as Any, protoIndex to protoBuf as Any)
        )

        // 2) Deteksi dengan skor tertinggi (satu konjungtiva per foto, jadi NMS tidak perlu).
        detBuf.rewind()
        val det = FloatArray(numCh * numAnchors)
        detBuf.asFloatBuffer().get(det)
        fun at(ch: Int, a: Int) = if (detChannelsFirst) det[ch * numAnchors + a] else det[a * numCh + ch]

        var best = -1
        var bestScore = CONF
        for (a in 0 until numAnchors) {
            val s = at(4, a)
            if (s >= bestScore) { bestScore = s; best = a }
        }
        if (best < 0) return empty()

        var cx = at(0, best); var cy = at(1, best); var bw = at(2, best); var bh = at(3, best)
        if (max(max(cx, cy), max(bw, bh)) <= 1.5f) { // kotak ternormalisasi 0..1 -> piksel 640
            cx *= SIZE; cy *= SIZE; bw *= SIZE; bh *= SIZE
        }
        val x1 = cx - bw / 2f; val x2 = cx + bw / 2f
        val y1 = cy - bh / 2f; val y2 = cy + bh / 2f
        val coef = FloatArray(numCoef) { at(5 + it, best) }

        // 3) Koefisien x prototipe -> sigmoid, dipotong ke dalam kotak (ruang prototipe 160 x 160).
        protoBuf.rewind()
        val proto = FloatArray(numCoef * protoSize * protoSize)
        protoBuf.asFloatBuffer().get(proto)
        val ps = protoSize
        val scale = ps.toFloat() / SIZE
        val m = FloatArray(ps * ps)
        for (y in 0 until ps) {
            val py = (y + 0.5f) / scale
            if (py < y1 || py > y2) continue
            for (x in 0 until ps) {
                val px = (x + 0.5f) / scale
                if (px < x1 || px > x2) continue
                var acc = 0f
                if (protoChannelsFirst) {
                    for (k in 0 until numCoef) acc += coef[k] * proto[(k * ps + y) * ps + x]
                } else {
                    for (k in 0 until numCoef) acc += coef[k] * proto[(y * ps + x) * numCoef + k]
                }
                m[y * ps + x] = 1f / (1f + exp(-acc))
            }
        }

        // 4) Buang lapisan letterbox lalu ubah ke 256 x 256 atas seluruh foto (bilinear).
        val rx0 = dx * scale; val ry0 = dy * scale
        val rw = newW * scale; val rh = newH * scale
        val out = FloatArray(MASK * MASK)
        for (v in 0 until MASK) {
            val sy = (ry0 + (v + 0.5f) / MASK * rh - 0.5f).coerceIn(0f, ps - 1f)
            val y0 = sy.toInt(); val y1i = min(y0 + 1, ps - 1); val fy = sy - y0
            for (u in 0 until MASK) {
                val sx = (rx0 + (u + 0.5f) / MASK * rw - 0.5f).coerceIn(0f, ps - 1f)
                val x0 = sx.toInt(); val x1i = min(x0 + 1, ps - 1); val fx = sx - x0
                val top = m[y0 * ps + x0] * (1 - fx) + m[y0 * ps + x1i] * fx
                val bot = m[y1i * ps + x0] * (1 - fx) + m[y1i * ps + x1i] * fx
                out[v * MASK + u] = top * (1 - fy) + bot * fy
            }
        }
        return SegmentationResult(out, MASK, MASK, THRESHOLD)
    }

    private fun empty() = SegmentationResult(FloatArray(MASK * MASK), MASK, MASK, THRESHOLD)

    override fun close() = interpreter.close()

    private companion object {
        /** Taruh hasil ekspor di app/src/yolo/assets/models/segmentation/yolo/ dengan nama ini. */
        const val MODEL_ASSET = "models/segmentation/yolo/best_float32.tflite"
        const val SIZE = 640
        const val MASK = 256
        const val PAD = 114
        const val CONF = 0.25f
        const val THRESHOLD = 0.5f

        fun loadModel(context: Context, asset: String): MappedByteBuffer =
            context.assets.openFd(asset).use { fd ->
                FileInputStream(fd.fileDescriptor).use { stream ->
                    stream.channel.map(FileChannel.MapMode.READ_ONLY, fd.startOffset, fd.declaredLength)
                }
            }
    }
}
