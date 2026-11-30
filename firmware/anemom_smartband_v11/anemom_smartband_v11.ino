/*
=========================================================
 ANEMOM SMARTBAND - ESP32-C3 + MAX30102 (+ OLED SSD1306 opsional)
 Berdasarkan firmware dosen "V11.2 RESEARCH ACQUISITION" (ESP32_MAX30102_V11_3_Research_Acquisition.ino)
=========================================================

 YANG SAMA DENGAN FIRMWARE DOSEN (tidak diubah):
   - Konfigurasi sensor 100 Hz, deteksi jari, detrend, HR (autokorelasi),
     SpO2 empiris, SQI, quality gate sebelum rekam, akuisisi 30 detik
     (3000 sampel), cek stabil akhir, dan SEMUA fitur riset (67 field JSON).
   -> fitur yang dikirim dihitung dengan kode yang sama seperti dataset dosen.

 YANG DIUBAH:
   1. Bluetooth Classic (BluetoothSerial, tidak ada di ESP32-C3) -> Bluetooth LE
      dengan protokol aplikasi Anemom (BleSmartbandRepository):
        Service  6e0a0001-7a3b-4c1e-9f00-616e656d6f6d
        Control  6e0a0002 (write)  0x01 = mulai sesi dari aplikasi, 0x00 = berhenti
        PPG      6e0a0003 (notify) seq u16 LE, count u8, flags u8 (bit0 jari menempel,
                 bit1 jenuh), lalu per sampel red u24 LE + ir u24 LE. 10 sampel/paket, 100 Hz.
        Status   6e0a0004 (notify+read, BARU) 12 byte, lihat bleSendStatus().
        Result   6e0a0005 (notify, BARU) JSON yang SAMA dengan yang dulu dikirim lewat
                 SerialBT, dipotong per 180 byte, diakhiri '\n'.
   2. Pin dipindah ke ESP32-C3 (GPIO 22/23 tidak ada di C3). Lihat blok PIN di bawah.
   3. OLED opsional: bila tidak terpasang, alat tetap jalan (dulu berhenti total).
   4. Hasil hanya dikirim bila aplikasi sedang menjalankan sesi (sudah menulis 0x01).
      Tanpa aplikasi alat tetap mengukur dan menampilkan di OLED ("WAIT APP").

 Board Arduino: "ESP32C3 Dev Module" (core esp32 2.x atau 3.x).
 Library: SparkFun MAX3010x, Adafruit SSD1306, Adafruit GFX. BLE sudah bawaan core esp32.
 Untuk ESP32-C3 SuperMini: Tools > USB CDC On Boot = Enabled agar Serial Monitor tampil.

 SpO2 formula is empirical and NOT clinically validated.
 This is a research prototype and NOT a medical device.
=========================================================
*/

#include <Wire.h>
#include "MAX30105.h"
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

// ======================================================
// PIN ESP32-C3  >>> SESUAIKAN DENGAN RANGKAIAN SMARTBAND <<<
// ======================================================
// Bawaan Wire ESP32-C3: SDA 8, SCL 9. GPIO 22/23 dari firmware dosen tidak ada di C3.

#define SDA_PIN        8
#define SCL_PIN        9
#define FINGER_LED_PIN 3
#define BUZZER_PIN     4

// 1 = ada OLED SSD1306 di I2C. Bila tidak terpasang, alat tetap jalan tanpa layar.
#define USE_OLED       1

// ======================================================
// BLUETOOTH LOW ENERGY (protokol aplikasi Anemom)
// ======================================================

#define BLE_DEVICE_NAME "ANEMOM-BAND"

#define SERVICE_UUID "6e0a0001-7a3b-4c1e-9f00-616e656d6f6d"
#define CONTROL_UUID "6e0a0002-7a3b-4c1e-9f00-616e656d6f6d"
#define PPG_UUID     "6e0a0003-7a3b-4c1e-9f00-616e656d6f6d"
#define STATUS_UUID  "6e0a0004-7a3b-4c1e-9f00-616e656d6f6d"
#define RESULT_UUID  "6e0a0005-7a3b-4c1e-9f00-616e656d6f6d"

#define PPG_SAMPLES_PER_PACKET 10
#define RESULT_CHUNK_BYTES     180
#define STATUS_INTERVAL_MS     500UL
#define SATURATION_LEVEL       262000UL   // ADC 18 bit maks 262143

BLEServer *bleServer = nullptr;
BLECharacteristic *ppgChar = nullptr;
BLECharacteristic *statusChar = nullptr;
BLECharacteristic *resultChar = nullptr;

volatile bool bleConnected = false;
volatile bool bleRestartAdvertising = false;
// Perintah dari aplikasi ditulis callback BLE, dijalankan di loop() (bukan di task BLE).
volatile int pendingControl = -1;          // -1 tidak ada, 0 berhenti, 1 mulai
bool appSession = false;                   // aplikasi sedang merekam (sudah menulis 0x01)

uint8_t ppgPacket[4 + PPG_SAMPLES_PER_PACKET * 6];
int ppgPacketCount = 0;
uint8_t ppgPacketFlags = 0;
uint16_t ppgSeq = 0;
unsigned long lastStatusTime = 0;

bool oledReady = false;

// ======================================================
// SAMPLING DI TASK TERPISAH
// ======================================================
// ESP32-C3 tidak punya FPU: processSignal() (autokorelasi) jauh lebih lambat daripada di ESP32
// dosen, sementara library MAX30105 hanya menampung 4 sampel (40 ms). Uji 28 Nov: hanya ±55 dari
// 100 sampel/detik yang terbaca saat merekam. Task ini membaca FIFO tiap 10 ms ke antrian, jadi
// perhitungan boleh lambat tanpa sampel hilang. loop() mengolah sampel dari antrian dengan urutan sama.

#define SENSOR_POLL_MS      10
#define SAMPLE_QUEUE_LENGTH 512   // 5 detik pada 100 Hz

struct RawSample {
  uint32_t red;
  uint32_t ir;
};

QueueHandle_t sampleQueue = nullptr;
volatile uint32_t droppedSamples = 0;   // antrian penuh (seharusnya tetap 0)

// Lonjakan 1 sampel yang dibersihkan sejak alat menyala (lihat isSpike). 0 = tidak ada gangguan.
#define SPIKE_MIN_COUNTS 200
volatile uint32_t despikedSamples = 0;

// JSON hasil dibangun dengan Print yang sama seperti SerialBT dulu,
// sehingga format angka (jumlah desimal) identik dengan dataset dosen.
class JsonBuffer : public Print {
public:
  String text;
  size_t write(uint8_t c) override {
    text += (char)c;
    return 1;
  }
  void clear() {
    text = "";
  }
};

JsonBuffer jsonOut;

// ======================================================
// OUTPUT DEVICE
// ======================================================

// FINGER_LED_PIN dan BUZZER_PIN: lihat blok PIN ESP32-C3 di atas.

#define LED_BLINK_INTERVAL 500UL
#define BUZZER_DURATION    700UL

bool ledState = false;
bool buzzerActive = false;

unsigned long lastLEDBlinkTime = 0;
unsigned long buzzerStartTime = 0;

// ======================================================
// OLED
// ======================================================

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define OLED_ADDR 0x3C

Adafruit_SSD1306 display(
  SCREEN_WIDTH,
  SCREEN_HEIGHT,
  &Wire,
  OLED_RESET
);

// ======================================================
// MAX30102
// ======================================================

MAX30105 sensor;

// SDA_PIN dan SCL_PIN: lihat blok PIN ESP32-C3 di atas.

// ======================================================
// SENSOR CONFIGURATION
// ======================================================

#define SAMPLE_RATE       100
#define SAMPLE_AVERAGE    1
#define LED_MODE          2
#define PULSE_WIDTH       411
#define ADC_RANGE         4096
#define LED_CURRENT       60

// ======================================================
// HEART RATE
// ======================================================

#define HR_MIN 45.0
#define HR_MAX 150.0

#define MIN_LAG 40
#define MAX_LAG 133

// ======================================================
// FINGER DETECTION
// ======================================================

#define FINGER_THRESHOLD_LOW   5000
#define FINGER_THRESHOLD_HIGH  7000

#define NO_FINGER_LIMIT        100

int lowFingerCount = 0;
bool fingerDetected = false;

// ======================================================
// V11.2 SIGNAL GATE + 30 SECOND RESEARCH ACQUISITION
// ======================================================

#define ACQUISITION_SECONDS       30
#define ACQUISITION_TIME          30000UL
#define ACQUISITION_SAMPLES       (SAMPLE_RATE * ACQUISITION_SECONDS)

// Countdown baru dimulai setelah kualitas sinyal stabil.
#define PRE_SQI_THRESHOLD         40.0
#define PRE_PERIODICITY_THRESHOLD 0.70
#define PRE_STABLE_REQUIRED       3

unsigned long fingerDetectedStartTime = 0;
unsigned long measurementStartTime = 0;

bool measurementStarted = false;
bool acquisitionComplete = false;

// Dipertahankan untuk kompatibilitas struktur V10.
// Pada V11 nilainya TRUE setelah acquisition 30 detik selesai.
bool fingerStable30s = false;

int preStableCount = 0;

// ======================================================
// RAW 30 SECOND ACQUISITION
// ======================================================

uint32_t acquisitionRED[ACQUISITION_SAMPLES];
uint32_t acquisitionIR[ACQUISITION_SAMPLES];
int acquisitionCount = 0;

// ======================================================
// DERIVED FEATURE HISTORY DURING 30 SECOND ACQUISITION
// processSignal() berjalan setiap 500 ms -> ~60 points
// ======================================================

#define FEATURE_HISTORY_MAX 80

// Quality-control thresholds untuk DERIVED physiological features.
// Raw RED/IR tetap disimpan seluruhnya selama 3000 sampel.
// #define QUALITY_SQI_THRESHOLD          55.0
// #define QUALITY_PERIODICITY_THRESHOLD  0.70
// #define QUALITY_HR_MIN                 45.0
// #define QUALITY_HR_MAX                 130.0
// #define QUALITY_SPO2_MIN               85.0
// #define QUALITY_SPO2_MAX               100.0
// #define MIN_QUALITY_VALID_RATIO        0.90
// #define MIN_SAMPLE_COMPLETION_RATIO    0.98

// #define QUALITY_SQI_THRESHOLD          40.0
// #define QUALITY_PERIODICITY_THRESHOLD  0.65
// #define QUALITY_HR_MIN                 45.0
// #define QUALITY_HR_MAX                 130.0
// #define QUALITY_SPO2_MIN               85.0
// #define QUALITY_SPO2_MAX               100.0
// #define MIN_QUALITY_VALID_RATIO        0.70
// #define MIN_SAMPLE_COMPLETION_RATIO    0.78

#define QUALITY_SQI_THRESHOLD          40.0
#define QUALITY_PERIODICITY_THRESHOLD  0.55
#define QUALITY_HR_MIN                 45.0
#define QUALITY_HR_MAX                 130.0
#define QUALITY_SPO2_MIN               85.0
#define QUALITY_SPO2_MAX               100.0
#define MIN_QUALITY_VALID_RATIO        0.60
#define MIN_SAMPLE_COMPLETION_RATIO    0.78

// HR/SpO2/R hanya menyimpan point yang lolos quality gate.
float acquisitionHR[FEATURE_HISTORY_MAX];
float acquisitionSpO2[FEATURE_HISTORY_MAX];
float acquisitionR[FEATURE_HISTORY_MAX];
int validFeatureCount = 0;

// SQI/PER/STRENGTH menyimpan SEMUA process point selama acquisition
// agar penurunan kualitas tetap terlihat di dataset.
float acquisitionSQI[FEATURE_HISTORY_MAX];
float acquisitionPER[FEATURE_HISTORY_MAX];
float acquisitionStrength[FEATURE_HISTORY_MAX];
int qualityTotalPoints = 0;
int qualityGoodPoints = 0;
int qualityBadPoints = 0;

// ======================================================
// BLUETOOTH TRANSMISSION
// ======================================================

#define SQI_SEND_THRESHOLD 40.0

bool dataSent = false;

// ======================================================
// FINAL DATA STABILITY AFTER 30 SECOND ACQUISITION
// ======================================================

#define STABLE_DATA_REQUIRED 3

int stableDataCount = 0;

int lastStableHR = -1;
int lastStableSpO2 = -1;

bool stabilityStarted = false;

// ======================================================
// FINAL SENT DATA
// ======================================================

uint32_t finalSentRed = 0;
uint32_t finalSentIR = 0;

float finalSentHR = 0.0;
float finalSentSpO2 = 0.0;
float finalSentR = 0.0;
float finalSentSQI = 0.0;

float finalSentDCRED = 0.0;
float finalSentACRED = 0.0;
float finalSentDCIR = 0.0;
float finalSentACIR = 0.0;

float finalSentPER = 0.0;
float finalSentStrength = 0.0;

// ======================================================
// V11.2 EXTRACTED RESEARCH FEATURES
// ======================================================

struct FeatureStats {
  float mean;
  float stddev;
  float minimum;
  float maximum;
  float range;
  float median;
  float rms;
  float skewness;
  float kurtosis;
};

FeatureStats redStats;
FeatureStats irStats;
FeatureStats hrStats;
FeatureStats spo2Stats;
FeatureStats rStats;
FeatureStats sqiStats;
FeatureStats perStats;
FeatureStats strengthStats;

float finalRedPI = 0.0;
float finalIrPI = 0.0;
float finalACRedIRRatio = 0.0;
float finalDCRedIRRatio = 0.0;
float finalValidRatio = 0.0; // alias kompatibilitas = qualityValidRatio
float sampleCompletionRatio = 0.0;
float qualityValidRatio = 0.0;
float effectiveSampleRate = 0.0;
unsigned long actualAcquisitionDurationMs = 0;

// ======================================================
// BUFFER
// ======================================================

#define WINDOW_SIZE 500

float irBuffer[WINDOW_SIZE];
float redBuffer[WINDOW_SIZE];

float irACBuffer[WINDOW_SIZE];
float redACBuffer[WINDOW_SIZE];

float irDetrended[WINDOW_SIZE];
float redDetrended[WINDOW_SIZE];

int bufferIndex = 0;
int samplesCollected = 0;

// ======================================================
// RAW DATA
// ======================================================

uint32_t redValue = 0;
uint32_t irValue = 0;

// ======================================================
// FILTER
// ======================================================

float dcIR = 0.0;
float dcRED = 0.0;

float filteredIR = 0.0;
float filteredRED = 0.0;

const float DC_ALPHA = 0.01;
const float LP_ALPHA = 0.15;

// ======================================================
// HR SMOOTHING
// ======================================================

#define HR_EMA_ALPHA   0.25
#define HR_MAX_JUMP    20.0

float emaHR = 0.0;
bool emaHRInitialized = false;

float pendingHR = 0.0;
int pendingHRCount = 0;

// ======================================================
// SPO2 / RATIO SMOOTHING
// ======================================================

#define R_EMA_ALPHA     0.30
#define SPO2_EMA_ALPHA  0.25
#define SPO2_MAX_JUMP   4.0

float emaR = 0.0;
bool emaRInitialized = false;

float emaSpO2 = 0.0;
bool emaSpO2Initialized = false;

float pendingSpO2 = 0.0;
int pendingSpO2Count = 0;

// ======================================================
// RESULTS
// ======================================================

float heartRate = 0.0;
float spo2 = 0.0;
float sqi = 0.0;

float ratioR = 0.0;

float dcIRValue = 0.0;
float dcREDValue = 0.0;

float acIRValue = 0.0;
float acREDValue = 0.0;

float periodicity = 0.0;
float signalStrength = 0.0;

String signalStatus = "NO FINGER";

// ======================================================
// SPO2 HOLD
// ======================================================

float lastValidSpO2 = 0.0;
unsigned long lastValidSpO2Time = 0;

#define SPO2_HOLD_TIME 3000UL

// ======================================================
// HR HISTORY
// ======================================================

#define HR_HISTORY_SIZE 9

float hrHistory[HR_HISTORY_SIZE];

int hrHistoryIndex = 0;
int hrHistoryCount = 0;

// ======================================================
// SPO2 HISTORY
// ======================================================

#define SPO2_HISTORY_SIZE 9

float spo2History[SPO2_HISTORY_SIZE];

int spo2HistoryIndex = 0;
int spo2HistoryCount = 0;

// ======================================================
// MEDIAN
// ======================================================

#define MEDIAN_MAX_SIZE 9

// ======================================================
// TIMING
// ======================================================

unsigned long lastProcessTime = 0;
unsigned long lastDisplayTime = 0;
unsigned long lastSerialTime = 0;

// ======================================================
// FUNCTION DECLARATIONS
// ======================================================

void processSignal();

float calculateHeartRate();

void calculateSpO2();

void calculateSQI();

void updateOLED();

void printSerial();

void sendBluetooth();

void resetMeasurements();

void updateLED();

void updateBuzzer();

void updateMeasurementTimer();

void updateStability();

void startResearchAcquisition();
void collectDerivedFeaturePoint();
void extractResearchFeatures();
void resetResearchAcquisition();

FeatureStats calculateStatsUInt32(uint32_t *data, int n);
FeatureStats calculateStatsFloat(float *data, int n);
float calculateMedianUInt32(uint32_t *data, int n);
float calculateMedianFloatDynamic(float *data, int n);
int compareUInt32(const void *a, const void *b);
int compareFloat(const void *a, const void *b);

float calculateMedian(
  float *data,
  int n
);

int getBufferIndex(
  int offset
);

void detrendSignals();

void setupBle();
void handleBleControl();
void blePushSample(uint32_t red, uint32_t ir);
void bleSendStatus();
void bleSendResult(const String &json);
void beginNewSession();
void startSensorTask();

// ======================================================
// SETUP
// ======================================================

void setup() {

  Serial.begin(115200);

  delay(1000);

  // ====================================================
  // OUTPUT DEVICE
  // ====================================================

  pinMode(
    FINGER_LED_PIN,
    OUTPUT
  );

  pinMode(
    BUZZER_PIN,
    OUTPUT
  );

  digitalWrite(
    FINGER_LED_PIN,
    LOW
  );

  digitalWrite(
    BUZZER_PIN,
    LOW
  );

  // ====================================================
  // BLUETOOTH LOW ENERGY
  // ====================================================

  setupBle();

  // ====================================================
  // I2C
  // ====================================================

  Wire.begin(
    SDA_PIN,
    SCL_PIN
  );

  // ====================================================
  // OLED
  // ====================================================

  // Firmware dosen berhenti total bila OLED tidak ada; di smartband OLED opsional.
  oledReady = USE_OLED && display.begin(
        SSD1306_SWITCHCAPVCC,
        OLED_ADDR
      );

  if (!oledReady) {

    Serial.println(
      "OLED TIDAK ADA - LANJUT TANPA LAYAR"
    );
  }

  if (oledReady) {

  display.clearDisplay();

  display.setTextColor(
    SSD1306_WHITE
  );

  display.setTextSize(1);

  display.setCursor(
    15,
    20
  );

  display.println(
    "MAX30102 V11.2"
  );

  display.setCursor(
    15,
    35
  );

  display.println(
    "Initializing..."
  );

  display.display();

  delay(1500);

  }

  // ====================================================
  // MAX30102
  // ====================================================

  if (!sensor.begin(
        Wire,
        I2C_SPEED_FAST
      )) {

    Serial.println(
      "MAX30102 NOT FOUND"
    );

    if (oledReady) {

    display.clearDisplay();

    display.setCursor(
      10,
      25
    );

    display.println(
      "MAX30102 ERROR"
    );

    display.display();

    }

    while (1) {

      delay(100);
    }
  }

  Serial.println(
    "MAX30102 detected"
  );

  // ====================================================
  // SENSOR SETUP
  // ====================================================

  sensor.setup(
    LED_CURRENT,
    SAMPLE_AVERAGE,
    LED_MODE,
    SAMPLE_RATE,
    PULSE_WIDTH,
    ADC_RANGE
  );

  sensor.setPulseAmplitudeRed(
    LED_CURRENT
  );

  sensor.setPulseAmplitudeIR(
    LED_CURRENT
  );

  sensor.setPulseAmplitudeGreen(
    0
  );

  // ====================================================
  // RESET
  // ====================================================

  resetMeasurements();

  // Mulai membaca sensor di task terpisah (setelah sensor siap).
  startSensorTask();

  // ====================================================
  // OLED INITIAL
  // ====================================================

  if (oledReady) {

  display.clearDisplay();

  display.setTextSize(1);

  display.setCursor(
    20,
    20
  );

  display.println(
    "Place finger"
  );

  display.setCursor(
    20,
    35
  );

  display.println(
    "on MAX30102"
  );

  display.display();

  }

  // ====================================================
  // SERIAL INFORMATION
  // ====================================================

  Serial.println(
    "================================"
  );

  Serial.println(
    "MAX30102 V11.2 READY"
  );

  Serial.println(
    "SAMPLE RATE : 100 Hz"
  );

  Serial.println(
    "AVERAGE     : 1"
  );

  Serial.println(
    "ADC RANGE   : 4096"
  );

  Serial.println(
    "LED LEVEL   : 60"
  );

  Serial.println(
    "HR RANGE    : 45-150 BPM"
  );

  Serial.println(
    "AC METHOD   : LINEAR DETREND"
  );

  Serial.println(
    "BLUETOOTH   : BLE (protokol Anemom)"
  );

  Serial.println(
    "BLE NAME    : " BLE_DEVICE_NAME
  );

  Serial.println(
    "MEASURE TIME: 30s AFTER SIGNAL READY"
  );

  Serial.println(
    "FINAL STABLE: 3 CONSECUTIVE"
  );

  Serial.println(
    "PRE SQI >=60 / SEND >55"
  );

  Serial.print("I2C SDA/SCL : ");
  Serial.print(SDA_PIN);
  Serial.print("/");
  Serial.println(SCL_PIN);

  Serial.print("LED PIN     : ");
  Serial.println(FINGER_LED_PIN);

  Serial.print("BUZZER PIN  : ");
  Serial.println(BUZZER_PIN);

  Serial.println(
    "TX MODE     : ONCE"
  );

  Serial.println(
    "================================"
  );
}

// ======================================================
// LOOP
// ======================================================

void loop() {

  // Perintah aplikasi (mulai/berhenti) dan iklan ulang setelah terputus.
  handleBleControl();

  // Sampel dibaca oleh sensorTask(); di sini diolah sesuai urutan masuk.
  RawSample raw;

  while (
    xQueueReceive(sampleQueue, &raw, 0) == pdTRUE
  ) {

    redValue =
      raw.red;

    irValue =
      raw.ir;

    // Gelombang mentah ke aplikasi (hanya selama sesi aplikasi berjalan).
    blePushSample(
      redValue,
      irValue
    );

    // ==================================================
    // FINGER DETECTION
    // ==================================================

    if (
      irValue <
      FINGER_THRESHOLD_LOW
    ) {

      lowFingerCount++;

      if (
        lowFingerCount >=
        NO_FINGER_LIMIT
      ) {

        if (fingerDetected) {

          fingerDetected =
            false;

          Serial.println();
          Serial.println(
            "FINGER REMOVED"
          );

          resetMeasurements();
        }

        signalStatus =
          "NO FINGER";
      }

      continue;
    }

    // ==================================================
    // FINGER PRESENT
    // ==================================================

    lowFingerCount = 0;

    if (!fingerDetected) {

      fingerDetected = true;
      fingerDetectedStartTime = millis();

      measurementStarted = false;
      acquisitionComplete = false;
      fingerStable30s = false;
      dataSent = false;
      preStableCount = 0;

      // ------------------------------------------------
      // FINAL STABILITY RESET
      // ------------------------------------------------

      stableDataCount = 0;
      lastStableHR = -1;
      lastStableSpO2 = -1;
      stabilityStarted = false;

      // ------------------------------------------------
      // RESEARCH ACQUISITION RESET
      // ------------------------------------------------

      resetResearchAcquisition();

      // ------------------------------------------------
      // LED START
      // ------------------------------------------------

      ledState = true;
      digitalWrite(FINGER_LED_PIN, HIGH);
      lastLEDBlinkTime = millis();

      // ------------------------------------------------
      // RESET SIGNAL PROCESSING
      // ------------------------------------------------

      bufferIndex = 0;
      samplesCollected = 0;

      dcIR = (float)irValue;
      dcRED = (float)redValue;

      filteredIR = 0;
      filteredRED = 0;

      heartRate = 0;
      spo2 = 0;
      ratioR = 0;
      sqi = 0;
      periodicity = 0;
      signalStrength = 0;

      lastValidSpO2 = 0;
      lastValidSpO2Time = 0;

      hrHistoryIndex = 0;
      hrHistoryCount = 0;
      spo2HistoryIndex = 0;
      spo2HistoryCount = 0;

      emaHR = 0;
      emaHRInitialized = false;
      pendingHR = 0;
      pendingHRCount = 0;

      emaR = 0;
      emaRInitialized = false;
      emaSpO2 = 0;
      emaSpO2Initialized = false;
      pendingSpO2 = 0;
      pendingSpO2Count = 0;

      signalStatus = "WAIT SIGNAL";

      Serial.println();
      Serial.println("================================");
      Serial.println("FINGER DETECTED");
      Serial.println("WAITING FOR STABLE SIGNAL");
      Serial.println("QUALITY GATE:");
      Serial.println("SQI >= 60%, PER >= 0.70");
      Serial.println("HR + SpO2 VALID x3");
      Serial.println("COUNTDOWN STARTS AFTER GATE");
      Serial.println("================================");
    }

    // ==================================================
    // STORE RAW DATA ONLY DURING VALID 30s ACQUISITION
    // ==================================================

    if (
      measurementStarted &&
      !acquisitionComplete &&
      acquisitionCount < ACQUISITION_SAMPLES
    ) {
      acquisitionRED[acquisitionCount] = redValue;
      acquisitionIR[acquisitionCount] = irValue;
      acquisitionCount++;
    }

    // ==================================================
    // DC TRACKING
    // ==================================================

    dcIR =
      (1.0 - DC_ALPHA) * dcIR
      +
      DC_ALPHA * (float)irValue;

    dcRED =
      (1.0 - DC_ALPHA) * dcRED
      +
      DC_ALPHA * (float)redValue;

    // ==================================================
    // AC
    // ==================================================

    float irAC =
      (float)irValue -
      dcIR;

    float redAC =
      (float)redValue -
      dcRED;

    // ==================================================
    // LOW PASS
    // ==================================================

    filteredIR =
      (1.0 - LP_ALPHA) * filteredIR
      +
      LP_ALPHA * irAC;

    filteredRED =
      (1.0 - LP_ALPHA) * filteredRED
      +
      LP_ALPHA * redAC;

    // ==================================================
    // STORE
    // ==================================================

    irBuffer[bufferIndex] =
      (float)irValue;

    redBuffer[bufferIndex] =
      (float)redValue;

    irACBuffer[bufferIndex] =
      filteredIR;

    redACBuffer[bufferIndex] =
      filteredRED;

    // ==================================================
    // INDEX
    // ==================================================

    bufferIndex++;

    if (
      bufferIndex >=
      WINDOW_SIZE
    ) {

      bufferIndex = 0;
    }

    if (
      samplesCollected <
      WINDOW_SIZE
    ) {

      samplesCollected++;
    }

  }

  // ====================================================
  // PROCESS SIGNAL AFTER FIFO HAS BEEN DRAINED
  // ====================================================
  // V11.2: proses detrending/autocorrelation tidak lagi dijalankan
  // di dalam while(sensor.available()). FIFO MAX30102 dikosongkan
  // terlebih dahulu agar proses berat, OLED, dan serial tidak
  // menghambat pengambilan sampel sensor.

  if (
    samplesCollected >= WINDOW_SIZE
    &&
    millis() - lastProcessTime >= 500
  ) {

    lastProcessTime = millis();
    processSignal();
    updateStability();
  }

  // ====================================================
  // LED
  // ====================================================

  updateLED();

  // ====================================================
  // BUZZER
  // ====================================================

  updateBuzzer();

  // ====================================================
  // TIMER
  // ====================================================

  updateMeasurementTimer();

  // ====================================================
  // OLED
  // ====================================================

  if (
    millis() - lastDisplayTime >=
    100
  ) {

    lastDisplayTime =
      millis();

    updateOLED();
  }

  // ====================================================
  // SERIAL
  // ====================================================

  if (
    millis() - lastSerialTime >=
    1000
  ) {

    lastSerialTime =
      millis();

    printSerial();

    sendBluetooth();
  }

  // ====================================================
  // STATUS KE APLIKASI
  // ====================================================

  if (
    millis() - lastStatusTime >=
    STATUS_INTERVAL_MS
  ) {

    lastStatusTime =
      millis();

    bleSendStatus();
  }
}

// ======================================================
// LED CONTROL
// ======================================================

void updateLED() {

  if (
    fingerDetected &&
    !dataSent
  ) {

    if (
      millis() - lastLEDBlinkTime >=
      LED_BLINK_INTERVAL
    ) {

      lastLEDBlinkTime =
        millis();

      ledState =
        !ledState;

      digitalWrite(
        FINGER_LED_PIN,
        ledState
      );
    }
  }

  else {

    ledState =
      false;

    digitalWrite(
      FINGER_LED_PIN,
      LOW
    );
  }
}

// ======================================================
// BUZZER CONTROL
// ======================================================

void updateBuzzer() {

  if (!buzzerActive) {

    return;
  }

  if (
    millis() - buzzerStartTime >=
    BUZZER_DURATION
  ) {

    buzzerActive =
      false;

    digitalWrite(
      BUZZER_PIN,
      LOW
    );
  }
}

// ======================================================
// MEASUREMENT TIMER
// ======================================================

void updateMeasurementTimer() {

  if (!fingerDetected || dataSent) {
    return;
  }

  if (!measurementStarted || acquisitionComplete) {
    return;
  }

  unsigned long elapsed = millis() - measurementStartTime;

  // V11.2: acquisition selesai berdasarkan JUMLAH SAMPEL,
  // bukan semata-mata millis(). Ini menjaga setiap measurement
  // mendekati tepat 3000 sampel pada SAMPLE_RATE 100 Hz.
  // Safety timeout mencegah menunggu tanpa batas jika FIFO bermasalah.
  const unsigned long ACQUISITION_SAFETY_TIMEOUT = 36000UL;

  bool targetSamplesReached = (acquisitionCount >= ACQUISITION_SAMPLES);
  bool safetyTimeoutReached = (elapsed >= ACQUISITION_SAFETY_TIMEOUT);

  if (targetSamplesReached || safetyTimeoutReached) {

    acquisitionComplete = true;
    fingerStable30s = true;
    stabilityStarted = true;
    actualAcquisitionDurationMs = elapsed;

    stableDataCount = 0;
    lastStableHR = -1;
    lastStableSpO2 = -1;

    extractResearchFeatures();

    signalStatus = "FINAL CHECK";

    Serial.println();
    Serial.println("================================");
    Serial.println("RESEARCH ACQUISITION COMPLETE");
    Serial.print("RAW SAMPLES : " );
    Serial.println(acquisitionCount);
    Serial.print("DURATION MS : " );
    Serial.println(actualAcquisitionDurationMs);
    Serial.print("EFFECTIVE Hz: " );
    Serial.println(effectiveSampleRate, 3);
    Serial.print("QUALITY PTS : " );
    Serial.println(qualityTotalPoints);
    Serial.print("GOOD PTS    : " );
    Serial.println(qualityGoodPoints);
    Serial.print("VALID FEAT  : " );
    Serial.println(validFeatureCount);
    Serial.println("WAIT FINAL STABILITY x3");
    Serial.println("================================");
  }
}

// ======================================================
// STABILITY CHECK
// ======================================================

void updateStability() {

  if (!fingerDetected || dataSent) {
    return;
  }

  bool hrValid = (
    heartRate >= HR_MIN &&
    heartRate <= HR_MAX &&
    periodicity >= 0.30
  );

  bool spo2Valid = (
    spo2 >= 70.0 &&
    spo2 <= 100.0 &&
    ratioR > 0.0 &&
    ratioR < 2.0
  );

  // ====================================================
  // PHASE 1 : PRE-ACQUISITION QUALITY GATE
  // ====================================================

  if (!measurementStarted) {

    bool signalReady = (
      samplesCollected >= WINDOW_SIZE &&
      heartRate >= QUALITY_HR_MIN &&
      heartRate <= QUALITY_HR_MAX &&
      spo2 >= QUALITY_SPO2_MIN &&
      spo2 <= QUALITY_SPO2_MAX &&
      ratioR > 0.0 && ratioR < 2.0 &&
      sqi >= PRE_SQI_THRESHOLD &&
      periodicity >= PRE_PERIODICITY_THRESHOLD
    );

    if (signalReady) {
      preStableCount++;
      signalStatus = "PRE STABLE";

      Serial.print("PRE-STABLE ");
      Serial.print(preStableCount);
      Serial.print("/");
      Serial.print(PRE_STABLE_REQUIRED);
      Serial.print(" HR=");
      Serial.print(heartRate, 1);
      Serial.print(" SpO2=");
      Serial.print(spo2, 1);
      Serial.print(" SQI=");
      Serial.print(sqi, 1);
      Serial.print(" PER=");
      Serial.println(periodicity, 3);

      if (preStableCount >= PRE_STABLE_REQUIRED) {
        startResearchAcquisition();
      }
    }
    else {
      preStableCount = 0;
      signalStatus = "WAIT SIGNAL";
    }

    return;
  }

  // ====================================================
  // PHASE 2 : DURING 30 SECOND ACQUISITION
  // ====================================================

  if (!acquisitionComplete) {
    collectDerivedFeaturePoint();

    bool currentQualityGood = (
      sqi >= QUALITY_SQI_THRESHOLD &&
      periodicity >= QUALITY_PERIODICITY_THRESHOLD &&
      heartRate >= QUALITY_HR_MIN &&
      heartRate <= QUALITY_HR_MAX &&
      spo2 >= QUALITY_SPO2_MIN &&
      spo2 <= QUALITY_SPO2_MAX &&
      ratioR > 0.0 && ratioR < 2.0
    );

    signalStatus = currentQualityGood ? "MEASURING" : "LOW QUALITY";
    return;
  }

  // ====================================================
  // PHASE 3 : FINAL STABILITY AFTER 30s
  // ====================================================

  if (sqi <= SQI_SEND_THRESHOLD) {
    stableDataCount = 0;
    lastStableHR = -1;
    lastStableSpO2 = -1;
    signalStatus = "WAIT SQI";
    return;
  }

  bool finalQualityValid = (
    heartRate >= QUALITY_HR_MIN &&
    heartRate <= QUALITY_HR_MAX &&
    spo2 >= QUALITY_SPO2_MIN &&
    spo2 <= QUALITY_SPO2_MAX &&
    ratioR > 0.0 && ratioR < 2.0 &&
    periodicity >= QUALITY_PERIODICITY_THRESHOLD
  );

  if (!finalQualityValid) {
    stableDataCount = 0;
    lastStableHR = -1;
    lastStableSpO2 = -1;
    signalStatus = "FINAL CHECK";
    return;
  }

  int currentHR = (int)round(heartRate);
  int currentSpO2 = (int)round(spo2);

  if (stableDataCount == 0) {
    lastStableHR = currentHR;
    lastStableSpO2 = currentSpO2;
    stableDataCount = 1;
    signalStatus = "FINAL 1/3";
    return;
  }

  if (
    currentHR == lastStableHR &&
    currentSpO2 == lastStableSpO2
  ) {
    if (stableDataCount < STABLE_DATA_REQUIRED) {
      stableDataCount++;
    }

    if (stableDataCount >= STABLE_DATA_REQUIRED) {
      signalStatus = "STABLE";
    }
  }
  else {
    stableDataCount = 1;
    lastStableHR = currentHR;
    lastStableSpO2 = currentSpO2;
    signalStatus = "FINAL 1/3";
  }
}

// ======================================================
// PROCESS SIGNAL
// ======================================================

void processSignal() {

  if (!fingerDetected) {

    signalStatus =
      "NO FINGER";

    return;
  }

  // ====================================================
  // MEAN
  // ====================================================

  float meanIR = 0;
  float meanRED = 0;

  for (
    int i = 0;
    i < WINDOW_SIZE;
    i++
  ) {

    int idx =
      getBufferIndex(i);

    meanIR +=
      irBuffer[idx];

    meanRED +=
      redBuffer[idx];
  }

  meanIR /=
    WINDOW_SIZE;

  meanRED /=
    WINDOW_SIZE;

  // ====================================================
  // FINGER VALIDATION
  // ====================================================

  if (
    meanIR <
    FINGER_THRESHOLD_LOW
  ) {

    signalStatus =
      "WEAK";

    return;
  }

  // ====================================================
  // DETREND
  // ====================================================

  detrendSignals();

  // ====================================================
  // HEART RATE
  // ====================================================

  float newHR =
    calculateHeartRate();

  if (
    newHR >= HR_MIN &&
    newHR <= HR_MAX
  ) {

    bool acceptHR =
      true;

    if (
      hrHistoryCount > 0 &&
      heartRate > 0
    ) {

      float jump =
        fabs(
          newHR -
          heartRate
        );

      if (
        jump >
        HR_MAX_JUMP
      ) {

        if (
          fabs(
            newHR -
            pendingHR
          ) < 5.0
        ) {

          pendingHRCount++;
        }

        else {

          pendingHR =
            newHR;

          pendingHRCount =
            1;
        }

        if (
          pendingHRCount < 2
        ) {

          acceptHR =
            false;
        }

        else {

          pendingHRCount =
            0;
        }
      }

      else {

        pendingHRCount =
          0;
      }
    }

    if (acceptHR) {

      hrHistory[
        hrHistoryIndex
      ] =
        newHR;

      hrHistoryIndex++;

      if (
        hrHistoryIndex >=
        HR_HISTORY_SIZE
      ) {

        hrHistoryIndex =
          0;
      }

      if (
        hrHistoryCount <
        HR_HISTORY_SIZE
      ) {

        hrHistoryCount++;
      }

      float medianHR =
        calculateMedian(
          hrHistory,
          hrHistoryCount
        );

      if (!emaHRInitialized) {

        emaHR =
          medianHR;

        emaHRInitialized =
          true;
      }

      else {

        emaHR =
          (1.0 - HR_EMA_ALPHA) *
          emaHR
          +
          HR_EMA_ALPHA *
          medianHR;
      }

      heartRate =
        emaHR;
    }
  }

  // ====================================================
  // SPO2
  // ====================================================

  calculateSpO2();

  // ====================================================
  // SQI
  // ====================================================

  calculateSQI();

  // ====================================================
  // VALIDATION
  // ====================================================

  bool hrValid =
    (
      heartRate >= HR_MIN &&
      heartRate <= HR_MAX &&
      periodicity >= 0.30
    );

  bool spo2Valid =
    (
      ratioR > 0 &&
      ratioR < 2.0 &&
      spo2 >= 70 &&
      spo2 <= 100
    );

  // ====================================================
  // STATUS
  // ====================================================

  if (
    periodicity < 0.30
  ) {

    signalStatus =
      "WEAK";
  }

  else if (
    !hrValid &&
    !spo2Valid
  ) {

    signalStatus =
      "PROCESSING";
  }

  else if (
    periodicity >= 0.70 &&
    (hrValid || spo2Valid)
  ) {

    signalStatus =
      "GOOD";
  }

  else if (
    signalStrength < 0.10
  ) {

    signalStatus =
      "WEAK";
  }

  else if (
    !spo2Valid
  ) {

    signalStatus =
      "INVALID";
  }

  else {

    signalStatus =
      "GOOD";
  }
}

// ======================================================
// DETREND SIGNALS
// ======================================================

void detrendSignals() {

  float sumX = 0;
  float sumX2 = 0;

  float sumIR = 0;
  float sumRED = 0;

  float sumXIR = 0;
  float sumXRED = 0;

  for (
    int i = 0;
    i < WINDOW_SIZE;
    i++
  ) {

    int idx =
      getBufferIndex(i);

    float x =
      (float)i;

    float ir =
      irBuffer[idx];

    float red =
      redBuffer[idx];

    sumX +=
      x;

    sumX2 +=
      x * x;

    sumIR +=
      ir;

    sumRED +=
      red;

    sumXIR +=
      x * ir;

    sumXRED +=
      x * red;
  }

  float n =
    (float)WINDOW_SIZE;

  float denominator =
    n * sumX2 -
    sumX * sumX;

  float slopeIR = 0;
  float interceptIR = 0;

  float slopeRED = 0;
  float interceptRED = 0;

  if (
    fabs(denominator) >
    0.000001
  ) {

    slopeIR =
      (
        n * sumXIR -
        sumX * sumIR
      )
      /
      denominator;

    interceptIR =
      (
        sumIR -
        slopeIR * sumX
      )
      /
      n;

    slopeRED =
      (
        n * sumXRED -
        sumX * sumRED
      )
      /
      denominator;

    interceptRED =
      (
        sumRED -
        slopeRED * sumX
      )
      /
      n;
  }

  for (
    int i = 0;
    i < WINDOW_SIZE;
    i++
  ) {

    int idx =
      getBufferIndex(i);

    float x =
      (float)i;

    float trendIR =
      interceptIR +
      slopeIR * x;

    float trendRED =
      interceptRED +
      slopeRED * x;

    irDetrended[idx] =
      irBuffer[idx] -
      trendIR;

    redDetrended[idx] =
      redBuffer[idx] -
      trendRED;
  }

  for (
    int i = 0;
    i < WINDOW_SIZE;
    i++
  ) {

    int idx =
      getBufferIndex(i);

    irACBuffer[idx] =
      irDetrended[idx];

    redACBuffer[idx] =
      redDetrended[idx];
  }
}

// ======================================================
// BUFFER INDEX
// ======================================================

int getBufferIndex(
  int offset
) {

  int idx =
    bufferIndex +
    offset;

  while (
    idx >= WINDOW_SIZE
  ) {

    idx -=
      WINDOW_SIZE;
  }

  while (
    idx < 0
  ) {

    idx +=
      WINDOW_SIZE;
  }

  return idx;
}

// ======================================================
// HEART RATE
// ======================================================

float calculateHeartRate() {

  float mean = 0;

  for (
    int i = 0;
    i < WINDOW_SIZE;
    i++
  ) {

    int idx =
      getBufferIndex(i);

    mean +=
      irDetrended[idx];
  }

  mean /=
    WINDOW_SIZE;

  float variance = 0;

  for (
    int i = 0;
    i < WINDOW_SIZE;
    i++
  ) {

    int idx =
      getBufferIndex(i);

    float x =
      irDetrended[idx] -
      mean;

    variance +=
      x * x;
  }

  variance /=
    WINDOW_SIZE;

  if (
    variance < 0.5
  ) {

    periodicity =
      0;

    return 0;
  }

  float bestCorrelation =
    -1.0;

  int bestLag =
    0;

  for (
    int lag = MIN_LAG;
    lag <= MAX_LAG;
    lag++
  ) {

    float numerator =
      0;

    float denominator1 =
      0;

    float denominator2 =
      0;

    for (
      int i = 0;
      i < WINDOW_SIZE - lag;
      i++
    ) {

      int idx1 =
        getBufferIndex(i);

      int idx2 =
        getBufferIndex(
          i + lag
        );

      float x =
        irDetrended[idx1] -
        mean;

      float y =
        irDetrended[idx2] -
        mean;

      numerator +=
        x * y;

      denominator1 +=
        x * x;

      denominator2 +=
        y * y;
    }

    if (
      denominator1 > 0 &&
      denominator2 > 0
    ) {

      float correlation =
        numerator /
        sqrt(
          denominator1 *
          denominator2
        );

      if (
        correlation >
        bestCorrelation
      ) {

        bestCorrelation =
          correlation;

        bestLag =
          lag;
      }
    }
  }

  if (
    bestCorrelation < 0 ||
    bestLag <= 0
  ) {

    periodicity =
      0;

    return 0;
  }

  periodicity =
    bestCorrelation;

  if (
    bestCorrelation < 0.30
  ) {

    return 0;
  }

  float refinedLag =
    (float)bestLag;

  if (
    bestLag - 1 >= MIN_LAG &&
    bestLag + 1 <= MAX_LAG
  ) {

    float corrMinus =
      0;

    float corrPlus =
      0;

    // --------------------------------------------------
    // bestLag - 1
    // --------------------------------------------------

    {

      int lag =
        bestLag - 1;

      float numerator =
        0;

      float denominator1 =
        0;

      float denominator2 =
        0;

      for (
        int i = 0;
        i < WINDOW_SIZE - lag;
        i++
      ) {

        int idx1 =
          getBufferIndex(i);

        int idx2 =
          getBufferIndex(
            i + lag
          );

        float x =
          irDetrended[idx1] -
          mean;

        float y =
          irDetrended[idx2] -
          mean;

        numerator +=
          x * y;

        denominator1 +=
          x * x;

        denominator2 +=
          y * y;
      }

      if (
        denominator1 > 0 &&
        denominator2 > 0
      ) {

        corrMinus =
          numerator /
          sqrt(
            denominator1 *
            denominator2
          );
      }
    }

    // --------------------------------------------------
    // bestLag + 1
    // --------------------------------------------------

    {

      int lag =
        bestLag + 1;

      float numerator =
        0;

      float denominator1 =
        0;

      float denominator2 =
        0;

      for (
        int i = 0;
        i < WINDOW_SIZE - lag;
        i++
      ) {

        int idx1 =
          getBufferIndex(i);

        int idx2 =
          getBufferIndex(
            i + lag
          );

        float x =
          irDetrended[idx1] -
          mean;

        float y =
          irDetrended[idx2] -
          mean;

        numerator +=
          x * y;

        denominator1 +=
          x * x;

        denominator2 +=
          y * y;
      }

      if (
        denominator1 > 0 &&
        denominator2 > 0
      ) {

        corrPlus =
          numerator /
          sqrt(
            denominator1 *
            denominator2
          );
      }
    }

    float denom =
      corrMinus -
      2.0 *
      bestCorrelation +
      corrPlus;

    if (
      fabs(denom) >
      0.0001
    ) {

      float delta =
        0.5 *
        (
          corrMinus -
          corrPlus
        )
        /
        denom;

      if (
        delta > 0.5
      ) {

        delta =
          0.5;
      }

      if (
        delta < -0.5
      ) {

        delta =
          -0.5;
      }

      refinedLag =
        (float)bestLag +
        delta;
    }
  }

  float bpm =
    (
      60.0 *
      SAMPLE_RATE
    )
    /
    refinedLag;

  if (
    bpm < HR_MIN ||
    bpm > HR_MAX
  ) {

    return 0;
  }

  return bpm;
}

// ======================================================
// SPO2
// ======================================================

void calculateSpO2() {

  float meanRED =
    0;

  float meanIR =
    0;

  // ====================================================
  // DC
  // ====================================================

  for (
    int i = 0;
    i < WINDOW_SIZE;
    i++
  ) {

    int idx =
      getBufferIndex(i);

    meanRED +=
      redBuffer[idx];

    meanIR +=
      irBuffer[idx];
  }

  meanRED /=
    WINDOW_SIZE;

  meanIR /=
    WINDOW_SIZE;

  // ====================================================
  // AC RMS
  // ====================================================

  float sumRED =
    0;

  float sumIR =
    0;

  for (
    int i = 0;
    i < WINDOW_SIZE;
    i++
  ) {

    int idx =
      getBufferIndex(i);

    float r =
      redDetrended[idx];

    float ir =
      irDetrended[idx];

    sumRED +=
      r * r;

    sumIR +=
      ir * ir;
  }

  float rmsRED =
    sqrt(
      sumRED /
      WINDOW_SIZE
    );

  float rmsIR =
    sqrt(
      sumIR /
      WINDOW_SIZE
    );

  // ====================================================
  // STORE
  // ====================================================

  dcREDValue =
    meanRED;

  dcIRValue =
    meanIR;

  acREDValue =
    rmsRED;

  acIRValue =
    rmsIR;

  // ====================================================
  // VALIDATE
  // ====================================================

  if (
    meanRED <= 0 ||
    meanIR <= 0 ||
    rmsRED <= 0 ||
    rmsIR <= 0
  ) {

    return;
  }

  // ====================================================
  // PI
  // ====================================================

  float redPI =
    rmsRED /
    meanRED;

  float irPI =
    rmsIR /
    meanIR;

  if (
    irPI <=
    0.000001
  ) {

    return;
  }

  // ====================================================
  // RATIO
  // ====================================================

  float newR =
    redPI /
    irPI;

  if (
    newR <= 0 ||
    newR >= 2.0
  ) {

    if (
      lastValidSpO2 > 0 &&
      millis() -
      lastValidSpO2Time <
      SPO2_HOLD_TIME
    ) {

      spo2 =
        lastValidSpO2;
    }

    return;
  }

  // ====================================================
  // R SMOOTHING
  // ====================================================

  if (
    !emaRInitialized
  ) {

    emaR =
      newR;

    emaRInitialized =
      true;
  }

  else {

    emaR =
      (1.0 - R_EMA_ALPHA) *
      emaR
      +
      R_EMA_ALPHA *
      newR;
  }

  ratioR =
    emaR;

  // ====================================================
  // EMPIRICAL SPO2
  // ====================================================

  float calculatedSpO2 =
    110.0 -
    25.0 *
    emaR;

  // ====================================================
  // VALIDATE
  // ====================================================

  if (
    calculatedSpO2 < 70.0 ||
    calculatedSpO2 > 100.0
  ) {

    if (
      lastValidSpO2 > 0 &&
      millis() -
      lastValidSpO2Time <
      SPO2_HOLD_TIME
    ) {

      spo2 =
        lastValidSpO2;
    }

    return;
  }

  // ====================================================
  // OUTLIER REJECTION
  // ====================================================

  bool acceptSpO2 =
    true;

  if (
    spo2HistoryCount > 0 &&
    spo2 > 0
  ) {

    float jump =
      fabs(
        calculatedSpO2 -
        spo2
      );

    if (
      jump >
      SPO2_MAX_JUMP
    ) {

      if (
        fabs(
          calculatedSpO2 -
          pendingSpO2
        ) < 1.0
      ) {

        pendingSpO2Count++;
      }

      else {

        pendingSpO2 =
          calculatedSpO2;

        pendingSpO2Count =
          1;
      }

      if (
        pendingSpO2Count <
        2
      ) {

        acceptSpO2 =
          false;
      }

      else {

        pendingSpO2Count =
          0;
      }
    }

    else {

      pendingSpO2Count =
        0;
    }
  }

  if (!acceptSpO2) {

    if (
      lastValidSpO2 > 0 &&
      millis() -
      lastValidSpO2Time <
      SPO2_HOLD_TIME
    ) {

      spo2 =
        lastValidSpO2;
    }

    return;
  }

  // ====================================================
  // MEDIAN
  // ====================================================

  spo2History[
    spo2HistoryIndex
  ] =
    calculatedSpO2;

  spo2HistoryIndex++;

  if (
    spo2HistoryIndex >=
    SPO2_HISTORY_SIZE
  ) {

    spo2HistoryIndex =
      0;
  }

  if (
    spo2HistoryCount <
    SPO2_HISTORY_SIZE
  ) {

    spo2HistoryCount++;
  }

  float medianSpO2 =
    calculateMedian(
      spo2History,
      spo2HistoryCount
    );

  // ====================================================
  // EMA
  // ====================================================

  if (
    !emaSpO2Initialized
  ) {

    emaSpO2 =
      medianSpO2;

    emaSpO2Initialized =
      true;
  }

  else {

    emaSpO2 =
      (1.0 - SPO2_EMA_ALPHA) *
      emaSpO2
      +
      SPO2_EMA_ALPHA *
      medianSpO2;
  }

  spo2 =
    emaSpO2;

  // ====================================================
  // SAVE VALID SPO2
  // ====================================================

  lastValidSpO2 =
    spo2;

  lastValidSpO2Time =
    millis();
}

// ======================================================
// SQI
// ======================================================

void calculateSQI() {

  // ====================================================
  // SIGNAL STRENGTH
  // ====================================================

  if (
    dcIRValue <= 0
  ) {

    signalStrength =
      0;
  }

  else {

    float PI_IR =
      acIRValue /
      dcIRValue;

    signalStrength =
      PI_IR *
      100.0;

    if (
      signalStrength > 100
    ) {

      signalStrength =
        100;
    }

    if (
      signalStrength < 0
    ) {

      signalStrength =
        0;
    }
  }

  // ====================================================
  // PERIODICITY
  // ====================================================

  float periodicityScore =
    periodicity *
    100.0;

  if (
    periodicityScore < 0
  ) {

    periodicityScore =
      0;
  }

  if (
    periodicityScore > 100
  ) {

    periodicityScore =
      100;
  }

  // ====================================================
  // SQI
  // ====================================================

  sqi =
    0.70 *
    periodicityScore
    +
    0.30 *
    signalStrength;

  if (
    sqi > 100
  ) {

    sqi =
      100;
  }

  if (
    sqi < 0
  ) {

    sqi =
      0;
  }
}

// ======================================================
// OLED
// ======================================================

void updateOLED() {

  if (!oledReady) {
    return;
  }

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // ====================================================
  // SCREEN DATA BERHASIL DIKIRIM
  // Layout V10/V11 dipertahankan, posisi diperbaiki agar tidak overlap.
  // ====================================================
  if (dataSent) {

    display.setTextSize(1);
    display.setCursor(1, 0);
    display.print("DATA BERHASIL DIKIRIM");

    display.setCursor(2, 15);
    display.print("SpO2 :");
    display.setTextSize(2);
    display.setCursor(43, 11);
    display.print((int)round(finalSentSpO2));
    display.print("%");

    display.setTextSize(1);
    display.setCursor(2, 32);
    display.print("HR   :");
    display.setTextSize(2);
    display.setCursor(43, 28);
    display.print((int)round(finalSentHR));
    display.print(" BPM");

    // Bottom line dibagi jelas kiri/kanan.
    display.setTextSize(1);
    display.setCursor(2, 49);
    display.print("R:");
    display.print(finalSentR, 4);

    display.setCursor(62, 49);
    display.print("IR:");
    display.print(finalSentIR);

    display.display();
    return;
  }

  // ====================================================
  // NORMAL MEASUREMENT SCREEN - struktur visual V10/V11
  // ====================================================

  // HEADER SpO2
  display.setTextSize(1);
  display.setCursor(2, 0);
  display.print("SpO2");

  display.setTextSize(2);
  display.setCursor(35, 0);
  bool spo2DisplayValid = (
    spo2 >= 70 && spo2 <= 100 && fingerDetected
  );
  if (spo2DisplayValid) display.print((int)round(spo2));
  else display.print("--");

  // HEADER HR
  display.setTextSize(1);
  display.setCursor(70, 0);
  display.print("HR");

  display.setTextSize(2);
  display.setCursor(92, 0);
  if (heartRate >= HR_MIN && heartRate <= HR_MAX && periodicity >= 0.30) {
    display.print((int)round(heartRate));
  }
  else display.print("---");

  // ====================================================
  // BARIS 2: SQI kiri, countdown kanan.
  // Tidak ada signalStatus di baris ini sehingga tidak overlap.
  // ====================================================
  display.setTextSize(1);
  display.setCursor(2, 21);
  display.print("SQI:");
  display.print((int)round(sqi));
  display.print("%");

  if (fingerDetected && !dataSent) {
    display.fillRect(92, 20, 36, 9, SSD1306_BLACK);
    display.setCursor(98, 21);

    if (!measurementStarted) {
      display.print("--s");
    }
    else if (!acquisitionComplete) {
      // Countdown mengikuti jumlah sample agar 0s bertepatan dengan ~3000 sample.
      int samplesRemaining = ACQUISITION_SAMPLES - acquisitionCount;
      if (samplesRemaining < 0) samplesRemaining = 0;
      int remainingSeconds = (samplesRemaining + SAMPLE_RATE - 1) / SAMPLE_RATE;
      if (remainingSeconds > ACQUISITION_SECONDS) remainingSeconds = ACQUISITION_SECONDS;
      display.print(remainingSeconds);
      display.print("s");
    }
    else {
      display.print("0s");
    }
  }

  // ====================================================
  // BARIS 3: STATUS KHUSUS, max 21 karakter / 126 px.
  // Waveform baru mulai y=37, jadi tidak bertumpuk.
  // ====================================================
  if (fingerDetected && !dataSent) {
    display.setCursor(2, 29);

    if (!measurementStarted) {
      display.print("WAIT SIGNAL " );
      display.print(preStableCount);
      display.print("/");
      display.print(PRE_STABLE_REQUIRED);
    }
    else if (!acquisitionComplete) {
      int qPercent = 0;
      if (qualityTotalPoints > 0) {
        qPercent = (int)round(100.0 * qualityGoodPoints / qualityTotalPoints);
      }
      // Contoh: REC 2873 Q:93% -> aman dalam 128 px.
      display.print("REC " );
      display.print(acquisitionCount);
      display.print(" Q:");
      display.print(qPercent);
      display.print("%");
    }
    else if (sampleCompletionRatio < MIN_SAMPLE_COMPLETION_RATIO) {
      display.print("LOW SAMPLE DATA");
    }
    else if (qualityValidRatio < MIN_QUALITY_VALID_RATIO) {
      display.print("LOW QUALITY DATA");
    }
    else if (stableDataCount >= STABLE_DATA_REQUIRED) {
      display.print("STABLE - READY");
    }
    else if (sqi <= SQI_SEND_THRESHOLD) {
      display.print("WAIT SQI >55%");
    }
    else {
      display.print("FINAL CHECK " );
      display.print(stableDataCount);
      display.print("/");
      display.print(STABLE_DATA_REQUIRED);
    }
  }

  // ====================================================
  // WAVEFORM - posisi asli dipertahankan
  // ====================================================
  int graphTop = 37;
  int graphBottom = 50;
  int graphHeight = graphBottom - graphTop;

  float minVal = 999999.0;
  float maxVal = -999999.0;

  for (int x = 0; x < 128; x++) {
    int offset = WINDOW_SIZE - 128 + x;
    if (offset < 0) offset = 0;
    int idx = getBufferIndex(offset);
    float value = irACBuffer[idx];
    if (value < minVal) minVal = value;
    if (value > maxVal) maxVal = value;
  }

  float graphRange = maxVal - minVal;
  if (graphRange < 0.001) graphRange = 1.0;

  for (int x = 1; x < 128; x++) {
    int offset1 = WINDOW_SIZE - 128 + x - 1;
    int offset2 = WINDOW_SIZE - 128 + x;
    if (offset1 < 0) offset1 = 0;
    if (offset2 < 0) offset2 = 0;

    int idx1 = getBufferIndex(offset1);
    int idx2 = getBufferIndex(offset2);
    float v1 = irACBuffer[idx1];
    float v2 = irACBuffer[idx2];

    int y1 = graphBottom - (int)(((v1 - minVal) / graphRange) * graphHeight);
    int y2 = graphBottom - (int)(((v2 - minVal) / graphRange) * graphHeight);
    if (y1 < graphTop) y1 = graphTop;
    if (y1 > graphBottom) y1 = graphBottom;
    if (y2 < graphTop) y2 = graphTop;
    if (y2 > graphBottom) y2 = graphBottom;

    display.drawLine(x - 1, y1, x, y2, SSD1306_WHITE);
  }

  // RAW VALUES - posisi asli dipertahankan
  display.setTextSize(1);
  display.setCursor(2, 53);
  display.print("R:");
  display.print(redValue);

  display.setCursor(70, 53);
  display.print("IR:");
  display.print(irValue);

  display.display();
}

// ======================================================
// SERIAL
// ======================================================

void printSerial() {

  Serial.print(
    "RED="
  );

  Serial.print(
    redValue
  );

  Serial.print(
    ",IR="
  );

  Serial.print(
    irValue
  );

  Serial.print(
    ",HR="
  );

  Serial.print(
    heartRate,
    1
  );

  Serial.print(
    ",SpO2="
  );

  Serial.print(
    spo2,
    1
  );

  Serial.print(
    ",SQI="
  );

  Serial.print(
    sqi,
    1
  );

  Serial.print(
    ",R="
  );

  Serial.print(
    ratioR,
    4
  );

  Serial.print(
    ",DC_RED="
  );

  Serial.print(
    dcREDValue,
    2
  );

  Serial.print(
    ",AC_RED="
  );

  Serial.print(
    acREDValue,
    2
  );

  Serial.print(
    ",DC_IR="
  );

  Serial.print(
    dcIRValue,
    2
  );

  Serial.print(
    ",AC_IR="
  );

  Serial.print(
    acIRValue,
    2
  );

  Serial.print(
    ",PER="
  );

  Serial.print(
    periodicity,
    3
  );

  Serial.print(
    ",STRENGTH="
  );

  Serial.print(
    signalStrength,
    3
  );

  Serial.print(
    ",BUF="
  );

  Serial.print(
    samplesCollected
  );

  Serial.print(
    ",STABLE="
  );

  Serial.print(
    stableDataCount
  );

  Serial.print(
    "/"
  );

  Serial.print(
    STABLE_DATA_REQUIRED
  );

  Serial.print(
    ",ACQ="
  );

  Serial.print(acquisitionCount);

  // Sampel hilang karena antrian penuh (harus 0; bila naik, olahan terlalu lambat).
  Serial.print(",DROP=");
  Serial.print(droppedSamples);

  // Lonjakan 1 sampel yang dibersihkan sejak alat menyala.
  Serial.print(",SPIKE=");
  Serial.print(despikedSamples);

  Serial.print(
    ",PHASE="
  );

  if (!fingerDetected) Serial.print("NO_FINGER");
  else if (!measurementStarted) Serial.print("WAIT_SIGNAL");
  else if (!acquisitionComplete) Serial.print("MEASURING");
  else if (!dataSent) Serial.print("FINAL_CHECK");
  else Serial.print("DONE");

  Serial.print(
    ",STATUS="
  );

  Serial.println(
    signalStatus
  );
}

// ======================================================
// BLUETOOTH CLASSIC
// ======================================================

void sendBluetooth() {

  if (!fingerDetected || dataSent) {
    return;
  }

  if (!measurementStarted || !acquisitionComplete) {
    return;
  }

  if (sqi <= SQI_SEND_THRESHOLD) {
    return;
  }

  if (
    heartRate < QUALITY_HR_MIN ||
    heartRate > QUALITY_HR_MAX ||
    periodicity < QUALITY_PERIODICITY_THRESHOLD
  ) {
    return;
  }

  if (
    spo2 < QUALITY_SPO2_MIN ||
    spo2 > QUALITY_SPO2_MAX ||
    ratioR <= 0.0 ||
    ratioR >= 2.0
  ) {
    return;
  }

  if (stableDataCount < STABLE_DATA_REQUIRED) {
    return;
  }

  // Hasil hanya dikirim ke aplikasi yang sedang menjalankan sesi rekam.
  if (!bleConnected || !appSession) {
    signalStatus = "WAIT APP";
    return;
  }

  // ====================================================
  // SIMPAN FINAL DISPLAY VALUES
  // ====================================================

  finalSentRed = redValue;
  finalSentIR = irValue;
  finalSentHR = heartRate;
  finalSentSpO2 = spo2;
  finalSentSQI = sqi;
  finalSentR = ratioR;
  finalSentDCRED = dcREDValue;
  finalSentACRED = acREDValue;
  finalSentDCIR = dcIRValue;
  finalSentACIR = acIRValue;
  finalSentPER = periodicity;
  finalSentStrength = signalStrength;

  finalRedPI = (finalSentDCRED > 0.0) ?
    (finalSentACRED / finalSentDCRED) : 0.0;

  finalIrPI = (finalSentDCIR > 0.0) ?
    (finalSentACIR / finalSentDCIR) : 0.0;

  finalACRedIRRatio = (finalSentACIR > 0.0) ?
    (finalSentACRED / finalSentACIR) : 0.0;

  finalDCRedIRRatio = (finalSentDCIR > 0.0) ?
    (finalSentDCRED / finalSentDCIR) : 0.0;

  // Ratios sudah dihitung saat extractResearchFeatures().
  if (sampleCompletionRatio < MIN_SAMPLE_COMPLETION_RATIO) {
    signalStatus = "LOW SAMPLE";
    Serial.print("SAMPLE COMPLETION TOO LOW: " );
    Serial.println(sampleCompletionRatio, 3);
    return;
  }

  if (qualityValidRatio < MIN_QUALITY_VALID_RATIO) {
    signalStatus = "LOW QUALITY";
    Serial.print("QUALITY VALID RATIO TOO LOW: " );
    Serial.println(qualityValidRatio, 3);
    return;
  }

  if (validFeatureCount <= 0) {
    signalStatus = "NO VALID FEAT";
    return;
  }

  // ====================================================
  // SEND ONE-LINE JSON
  // Android cukup membaca sampai '\n'
  // (dibangun di jsonOut dengan format yang sama seperti SerialBT, lalu dikirim lewat BLE)
  // ====================================================

  jsonOut.clear();
  jsonOut.print("{");
  jsonOut.print("\"version\":\"V11.2\"");
  jsonOut.print(",\"duration_sec\":30");
  jsonOut.print(",\"actual_duration_sec\":"); jsonOut.print(actualAcquisitionDurationMs / 1000.0, 3);
  jsonOut.print(",\"sample_rate\":"); jsonOut.print(SAMPLE_RATE);
  jsonOut.print(",\"effective_sample_rate\":"); jsonOut.print(effectiveSampleRate, 3);
  jsonOut.print(",\"sample_count\":"); jsonOut.print(acquisitionCount);
  jsonOut.print(",\"expected_samples\":"); jsonOut.print(ACQUISITION_SAMPLES);
  jsonOut.print(",\"sample_completion_ratio\":"); jsonOut.print(sampleCompletionRatio, 4);
  jsonOut.print(",\"acquisition_duration_ms\":"); jsonOut.print(actualAcquisitionDurationMs);
  jsonOut.print(",\"quality_total_points\":"); jsonOut.print(qualityTotalPoints);
  jsonOut.print(",\"quality_good_points\":"); jsonOut.print(qualityGoodPoints);
  jsonOut.print(",\"quality_bad_points\":"); jsonOut.print(qualityBadPoints);
  jsonOut.print(",\"quality_valid_ratio\":"); jsonOut.print(qualityValidRatio, 4);
  jsonOut.print(",\"valid_feature_points\":"); jsonOut.print(validFeatureCount);
  jsonOut.print(",\"valid_ratio\":"); jsonOut.print(qualityValidRatio, 4);

  // Final snapshot kompatibel dengan V10
  jsonOut.print(",\"red_final\":"); jsonOut.print(finalSentRed);
  jsonOut.print(",\"ir_final\":"); jsonOut.print(finalSentIR);
  jsonOut.print(",\"hr_final\":"); jsonOut.print(finalSentHR, 2);
  jsonOut.print(",\"spo2_final\":"); jsonOut.print(finalSentSpO2, 2);
  jsonOut.print(",\"sqi_final\":"); jsonOut.print(finalSentSQI, 2);
  jsonOut.print(",\"r_final\":"); jsonOut.print(finalSentR, 6);
  jsonOut.print(",\"dc_red\":"); jsonOut.print(finalSentDCRED, 3);
  jsonOut.print(",\"ac_red\":"); jsonOut.print(finalSentACRED, 3);
  jsonOut.print(",\"dc_ir\":"); jsonOut.print(finalSentDCIR, 3);
  jsonOut.print(",\"ac_ir\":"); jsonOut.print(finalSentACIR, 3);
  jsonOut.print(",\"per_final\":"); jsonOut.print(finalSentPER, 4);
  jsonOut.print(",\"strength_final\":"); jsonOut.print(finalSentStrength, 4);

  // Ratios
  jsonOut.print(",\"red_pi\":"); jsonOut.print(finalRedPI, 8);
  jsonOut.print(",\"ir_pi\":"); jsonOut.print(finalIrPI, 8);
  jsonOut.print(",\"ac_red_ir_ratio\":"); jsonOut.print(finalACRedIRRatio, 6);
  jsonOut.print(",\"dc_red_ir_ratio\":"); jsonOut.print(finalDCRedIRRatio, 6);

  // RED statistics
  jsonOut.print(",\"red_mean\":"); jsonOut.print(redStats.mean, 3);
  jsonOut.print(",\"red_std\":"); jsonOut.print(redStats.stddev, 3);
  jsonOut.print(",\"red_min\":"); jsonOut.print(redStats.minimum, 0);
  jsonOut.print(",\"red_max\":"); jsonOut.print(redStats.maximum, 0);
  jsonOut.print(",\"red_range\":"); jsonOut.print(redStats.range, 0);
  jsonOut.print(",\"red_median\":"); jsonOut.print(redStats.median, 3);
  jsonOut.print(",\"red_rms\":"); jsonOut.print(redStats.rms, 3);
  jsonOut.print(",\"red_skew\":"); jsonOut.print(redStats.skewness, 5);
  jsonOut.print(",\"red_kurtosis\":"); jsonOut.print(redStats.kurtosis, 5);

  // IR statistics
  jsonOut.print(",\"ir_mean\":"); jsonOut.print(irStats.mean, 3);
  jsonOut.print(",\"ir_std\":"); jsonOut.print(irStats.stddev, 3);
  jsonOut.print(",\"ir_min\":"); jsonOut.print(irStats.minimum, 0);
  jsonOut.print(",\"ir_max\":"); jsonOut.print(irStats.maximum, 0);
  jsonOut.print(",\"ir_range\":"); jsonOut.print(irStats.range, 0);
  jsonOut.print(",\"ir_median\":"); jsonOut.print(irStats.median, 3);
  jsonOut.print(",\"ir_rms\":"); jsonOut.print(irStats.rms, 3);
  jsonOut.print(",\"ir_skew\":"); jsonOut.print(irStats.skewness, 5);
  jsonOut.print(",\"ir_kurtosis\":"); jsonOut.print(irStats.kurtosis, 5);

  // Derived statistics during 30 s
  jsonOut.print(",\"hr_mean\":"); jsonOut.print(hrStats.mean, 3);
  jsonOut.print(",\"hr_std\":"); jsonOut.print(hrStats.stddev, 3);
  jsonOut.print(",\"hr_median\":"); jsonOut.print(hrStats.median, 3);
  jsonOut.print(",\"hr_min\":"); jsonOut.print(hrStats.minimum, 3);
  jsonOut.print(",\"hr_max\":"); jsonOut.print(hrStats.maximum, 3);

  jsonOut.print(",\"spo2_mean\":"); jsonOut.print(spo2Stats.mean, 3);
  jsonOut.print(",\"spo2_std\":"); jsonOut.print(spo2Stats.stddev, 3);
  jsonOut.print(",\"spo2_median\":"); jsonOut.print(spo2Stats.median, 3);
  jsonOut.print(",\"spo2_min\":"); jsonOut.print(spo2Stats.minimum, 3);
  jsonOut.print(",\"spo2_max\":"); jsonOut.print(spo2Stats.maximum, 3);

  jsonOut.print(",\"r_mean\":"); jsonOut.print(rStats.mean, 6);
  jsonOut.print(",\"r_std\":"); jsonOut.print(rStats.stddev, 6);
  jsonOut.print(",\"r_min\":"); jsonOut.print(rStats.minimum, 6);
  jsonOut.print(",\"r_max\":"); jsonOut.print(rStats.maximum, 6);
  jsonOut.print(",\"r_median\":"); jsonOut.print(rStats.median, 6);

  jsonOut.print(",\"sqi_mean\":"); jsonOut.print(sqiStats.mean, 3);
  jsonOut.print(",\"sqi_std\":"); jsonOut.print(sqiStats.stddev, 3);
  jsonOut.print(",\"sqi_median\":"); jsonOut.print(sqiStats.median, 3);
  jsonOut.print(",\"sqi_min\":"); jsonOut.print(sqiStats.minimum, 3);
  jsonOut.print(",\"sqi_max\":"); jsonOut.print(sqiStats.maximum, 3);

  jsonOut.print(",\"per_mean\":"); jsonOut.print(perStats.mean, 5);
  jsonOut.print(",\"per_std\":"); jsonOut.print(perStats.stddev, 5);
  jsonOut.print(",\"per_median\":"); jsonOut.print(perStats.median, 5);
  jsonOut.print(",\"strength_mean\":"); jsonOut.print(strengthStats.mean, 5);
  jsonOut.print(",\"strength_std\":"); jsonOut.print(strengthStats.stddev, 5);
  jsonOut.print(",\"feature_points\":"); jsonOut.print(qualityTotalPoints);
  jsonOut.print(",\"feature_valid_points\":"); jsonOut.print(validFeatureCount);
  jsonOut.print(",\"firmware\":\"anemom-ble-1\"");
  jsonOut.println("}");

  bleSendResult(jsonOut.text);

  // ====================================================
  // TANDA DATA SUDAH DIKIRIM
  // ====================================================

  dataSent = true;
  signalStatus = "DATA SENT";

  ledState = false;
  digitalWrite(FINGER_LED_PIN, LOW);

  digitalWrite(BUZZER_PIN, HIGH);
  buzzerStartTime = millis();
  buzzerActive = true;

  Serial.println();
  Serial.println("================================");
  Serial.println("DATA BERHASIL DIKIRIM - JSON");
  Serial.print("RAW SAMPLE : "); Serial.println(acquisitionCount);
  Serial.print("QUALITY PT : "); Serial.println(qualityTotalPoints);
  Serial.print("VALID FEAT : "); Serial.println(validFeatureCount);
  Serial.print("QUALITY %  : "); Serial.println(qualityValidRatio * 100.0, 1);
  Serial.print("SAMPLE %   : "); Serial.println(sampleCompletionRatio * 100.0, 1);
  Serial.print("RED MEAN   : "); Serial.println(redStats.mean, 2);
  Serial.print("IR MEAN    : "); Serial.println(irStats.mean, 2);
  Serial.print("R MEAN     : "); Serial.println(rStats.mean, 5);
  Serial.print("HR MEAN    : "); Serial.println(hrStats.mean, 2);
  Serial.print("SpO2 MEAN  : "); Serial.println(spo2Stats.mean, 2);
  Serial.print("SQI MEAN   : "); Serial.println(sqiStats.mean, 2);
  Serial.println("OLED       : RESULT SCREEN");
  Serial.println("================================");
}

// ======================================================
// RESET
// ======================================================

void resetMeasurements() {

  resetResearchAcquisition();

  heartRate =
    0;

  spo2 =
    0;

  sqi =
    0;

  ratioR =
    0;

  dcIRValue =
    0;

  dcREDValue =
    0;

  acIRValue =
    0;

  acREDValue =
    0;

  periodicity =
    0;

  signalStrength =
    0;

  signalStatus =
    "NO FINGER";

  bufferIndex =
    0;

  samplesCollected =
    0;

  lowFingerCount =
    0;

  fingerDetectedStartTime =
    0;

  measurementStartTime = 0;
  measurementStarted = false;
  acquisitionComplete = false;
  preStableCount = 0;

  fingerStable30s =
    false;

  dataSent =
    false;

  // ====================================================
  // STABILITY RESET
  // ====================================================

  stableDataCount =
    0;

  lastStableHR =
    -1;

  lastStableSpO2 =
    -1;

  stabilityStarted =
    false;

  // ====================================================
  // FINAL DATA RESET
  // ====================================================

  finalSentRed =
    0;

  finalSentIR =
    0;

  finalSentHR =
    0;

  finalSentSpO2 =
    0;

  finalSentR =
    0;

  finalSentSQI =
    0;

  finalSentDCRED =
    0;

  finalSentACRED =
    0;

  finalSentDCIR =
    0;

  finalSentACIR =
    0;

  finalSentPER =
    0;

  finalSentStrength =
    0;

  // ====================================================
  // LED RESET
  // ====================================================

  ledState =
    false;

  digitalWrite(
    FINGER_LED_PIN,
    LOW
  );

  lastLEDBlinkTime =
    millis();

  // ====================================================
  // BUZZER RESET
  // ====================================================

  buzzerActive =
    false;

  digitalWrite(
    BUZZER_PIN,
    LOW
  );

  buzzerStartTime =
    0;

  // ====================================================
  // FILTER RESET
  // ====================================================

  dcIR =
    0;

  dcRED =
    0;

  filteredIR =
    0;

  filteredRED =
    0;

  // ====================================================
  // SPO2 RESET
  // ====================================================

  lastValidSpO2 =
    0;

  lastValidSpO2Time =
    0;

  // ====================================================
  // HR HISTORY
  // ====================================================

  hrHistoryIndex =
    0;

  hrHistoryCount =
    0;

  // ====================================================
  // SPO2 HISTORY
  // ====================================================

  spo2HistoryIndex =
    0;

  spo2HistoryCount =
    0;

  // ====================================================
  // EMA HR
  // ====================================================

  emaHR =
    0;

  emaHRInitialized =
    false;

  pendingHR =
    0;

  pendingHRCount =
    0;

  // ====================================================
  // EMA R
  // ====================================================

  emaR =
    0;

  emaRInitialized =
    false;

  // ====================================================
  // EMA SPO2
  // ====================================================

  emaSpO2 =
    0;

  emaSpO2Initialized =
    false;

  pendingSpO2 =
    0;

  pendingSpO2Count =
    0;

  // ====================================================
  // HISTORY ARRAY
  // ====================================================

  for (
    int i = 0;
    i < HR_HISTORY_SIZE;
    i++
  ) {

    hrHistory[i] =
      0;
  }

  for (
    int i = 0;
    i < SPO2_HISTORY_SIZE;
    i++
  ) {

    spo2History[i] =
      0;
  }

  // ====================================================
  // BUFFER RESET
  // ====================================================

  for (
    int i = 0;
    i < WINDOW_SIZE;
    i++
  ) {

    irBuffer[i] =
      0;

    redBuffer[i] =
      0;

    irACBuffer[i] =
      0;

    redACBuffer[i] =
      0;

    irDetrended[i] =
      0;

    redDetrended[i] =
      0;
  }
}

// ======================================================
// V11.2 RESEARCH ACQUISITION HELPERS
// ======================================================

void resetResearchAcquisition() {

  measurementStartTime = 0;
  measurementStarted = false;
  acquisitionComplete = false;
  fingerStable30s = false;
  preStableCount = 0;

  acquisitionCount = 0;
  validFeatureCount = 0;
  qualityTotalPoints = 0;
  qualityGoodPoints = 0;
  qualityBadPoints = 0;

  redStats = {0,0,0,0,0,0,0,0,0};
  irStats = {0,0,0,0,0,0,0,0,0};
  hrStats = {0,0,0,0,0,0,0,0,0};
  spo2Stats = {0,0,0,0,0,0,0,0,0};
  rStats = {0,0,0,0,0,0,0,0,0};
  sqiStats = {0,0,0,0,0,0,0,0,0};
  perStats = {0,0,0,0,0,0,0,0,0};
  strengthStats = {0,0,0,0,0,0,0,0,0};

  finalRedPI = 0.0;
  finalIrPI = 0.0;
  finalACRedIRRatio = 0.0;
  finalDCRedIRRatio = 0.0;
  finalValidRatio = 0.0;
  sampleCompletionRatio = 0.0;
  qualityValidRatio = 0.0;
  actualAcquisitionDurationMs = 0;

  for (int i = 0; i < FEATURE_HISTORY_MAX; i++) {
    acquisitionHR[i] = 0;
    acquisitionSpO2[i] = 0;
    acquisitionR[i] = 0;
    acquisitionSQI[i] = 0;
    acquisitionPER[i] = 0;
    acquisitionStrength[i] = 0;
  }
}

void startResearchAcquisition() {

  measurementStarted = true;
  acquisitionComplete = false;
  fingerStable30s = false;

  measurementStartTime = millis();
  acquisitionCount = 0;
  validFeatureCount = 0;
  qualityTotalPoints = 0;
  qualityGoodPoints = 0;
  qualityBadPoints = 0;

  stableDataCount = 0;
  lastStableHR = -1;
  lastStableSpO2 = -1;

  signalStatus = "MEASURING";

  Serial.println();
  Serial.println("================================");
  Serial.println("SIGNAL STABLE - ACQUISITION START");
  Serial.println("COUNTDOWN : 30 SECONDS");
  Serial.println("TARGET    : 3000 RED + 3000 IR");
  Serial.println("================================");
}

void collectDerivedFeaturePoint() {

  if (!measurementStarted || acquisitionComplete) {
    return;
  }

  // Simpan quality metrics untuk SEMUA process point.
  if (qualityTotalPoints < FEATURE_HISTORY_MAX) {
    acquisitionSQI[qualityTotalPoints] = sqi;
    acquisitionPER[qualityTotalPoints] = periodicity;
    acquisitionStrength[qualityTotalPoints] = signalStrength;
  }

  bool qualityGood = (
    sqi >= QUALITY_SQI_THRESHOLD &&
    periodicity >= QUALITY_PERIODICITY_THRESHOLD &&
    heartRate >= QUALITY_HR_MIN &&
    heartRate <= QUALITY_HR_MAX &&
    spo2 >= QUALITY_SPO2_MIN &&
    spo2 <= QUALITY_SPO2_MAX &&
    ratioR > 0.0 &&
    ratioR < 2.0
  );

  if (qualityTotalPoints < FEATURE_HISTORY_MAX) {
    qualityTotalPoints++;
  }

  if (!qualityGood) {
    qualityBadPoints++;
    return;
  }

  qualityGoodPoints++;

  if (validFeatureCount >= FEATURE_HISTORY_MAX) {
    return;
  }

  // Hanya point berkualitas yang masuk HR/SpO2/R statistics.
  // Ini mencegah outlier algoritmik seperti HR=150 merusak mean/std.
  acquisitionHR[validFeatureCount] = heartRate;
  acquisitionSpO2[validFeatureCount] = spo2;
  acquisitionR[validFeatureCount] = ratioR;
  validFeatureCount++;
}

void extractResearchFeatures() {

  if (acquisitionCount > 0) {
    redStats = calculateStatsUInt32(acquisitionRED, acquisitionCount);
    irStats = calculateStatsUInt32(acquisitionIR, acquisitionCount);
  }

  if (validFeatureCount > 0) {
    hrStats = calculateStatsFloat(acquisitionHR, validFeatureCount);
    spo2Stats = calculateStatsFloat(acquisitionSpO2, validFeatureCount);
    rStats = calculateStatsFloat(acquisitionR, validFeatureCount);
  }

  // Quality statistics menggunakan semua points, termasuk LOW QUALITY.
  if (qualityTotalPoints > 0) {
    sqiStats = calculateStatsFloat(acquisitionSQI, qualityTotalPoints);
    perStats = calculateStatsFloat(acquisitionPER, qualityTotalPoints);
    strengthStats = calculateStatsFloat(acquisitionStrength, qualityTotalPoints);
  }

  sampleCompletionRatio = (float)acquisitionCount / (float)ACQUISITION_SAMPLES;
  if (sampleCompletionRatio > 1.0) sampleCompletionRatio = 1.0;

  if (actualAcquisitionDurationMs > 0) {
    effectiveSampleRate = ((float)acquisitionCount * 1000.0f) / (float)actualAcquisitionDurationMs;
  }
  else {
    effectiveSampleRate = 0.0;
  }

  if (qualityTotalPoints > 0) {
    qualityValidRatio = (float)qualityGoodPoints / (float)qualityTotalPoints;
  }
  else {
    qualityValidRatio = 0.0;
  }

  finalValidRatio = qualityValidRatio;
}

int compareUInt32(const void *a, const void *b) {
  uint32_t va = *(const uint32_t*)a;
  uint32_t vb = *(const uint32_t*)b;
  if (va < vb) return -1;
  if (va > vb) return 1;
  return 0;
}

int compareFloat(const void *a, const void *b) {
  float va = *(const float*)a;
  float vb = *(const float*)b;
  if (va < vb) return -1;
  if (va > vb) return 1;
  return 0;
}

float calculateMedianUInt32(uint32_t *data, int n) {

  if (n <= 0) return 0.0;

  uint32_t *temp = (uint32_t*)malloc(sizeof(uint32_t) * n);
  if (temp == NULL) return 0.0;

  memcpy(temp, data, sizeof(uint32_t) * n);
  qsort(temp, n, sizeof(uint32_t), compareUInt32);

  float result;
  if (n % 2 == 1) {
    result = (float)temp[n / 2];
  }
  else {
    result = ((float)temp[n / 2 - 1] + (float)temp[n / 2]) / 2.0;
  }

  free(temp);
  return result;
}

float calculateMedianFloatDynamic(float *data, int n) {

  if (n <= 0) return 0.0;

  float *temp = (float*)malloc(sizeof(float) * n);
  if (temp == NULL) return 0.0;

  memcpy(temp, data, sizeof(float) * n);
  qsort(temp, n, sizeof(float), compareFloat);

  float result;
  if (n % 2 == 1) {
    result = temp[n / 2];
  }
  else {
    result = (temp[n / 2 - 1] + temp[n / 2]) / 2.0;
  }

  free(temp);
  return result;
}

FeatureStats calculateStatsUInt32(uint32_t *data, int n) {

  FeatureStats s = {0,0,0,0,0,0,0,0,0};
  if (n <= 0) return s;

  double sum = 0.0;
  double sumSquares = 0.0;
  uint32_t minV = data[0];
  uint32_t maxV = data[0];

  for (int i = 0; i < n; i++) {
    double x = (double)data[i];
    sum += x;
    sumSquares += x * x;
    if (data[i] < minV) minV = data[i];
    if (data[i] > maxV) maxV = data[i];
  }

  double mean = sum / n;
  double m2 = 0.0;
  double m3 = 0.0;
  double m4 = 0.0;

  for (int i = 0; i < n; i++) {
    double d = (double)data[i] - mean;
    double d2 = d * d;
    m2 += d2;
    m3 += d2 * d;
    m4 += d2 * d2;
  }

  m2 /= n;
  m3 /= n;
  m4 /= n;

  double sd = sqrt(m2);

  s.mean = (float)mean;
  s.stddev = (float)sd;
  s.minimum = (float)minV;
  s.maximum = (float)maxV;
  s.range = (float)(maxV - minV);
  s.median = calculateMedianUInt32(data, n);
  s.rms = (float)sqrt(sumSquares / n);

  if (sd > 0.000001) {
    s.skewness = (float)(m3 / (sd * sd * sd));
    s.kurtosis = (float)(m4 / (m2 * m2));
  }

  return s;
}

FeatureStats calculateStatsFloat(float *data, int n) {

  FeatureStats s = {0,0,0,0,0,0,0,0,0};
  if (n <= 0) return s;

  double sum = 0.0;
  double sumSquares = 0.0;
  float minV = data[0];
  float maxV = data[0];

  for (int i = 0; i < n; i++) {
    double x = data[i];
    sum += x;
    sumSquares += x * x;
    if (data[i] < minV) minV = data[i];
    if (data[i] > maxV) maxV = data[i];
  }

  double mean = sum / n;
  double m2 = 0.0;
  double m3 = 0.0;
  double m4 = 0.0;

  for (int i = 0; i < n; i++) {
    double d = data[i] - mean;
    double d2 = d * d;
    m2 += d2;
    m3 += d2 * d;
    m4 += d2 * d2;
  }

  m2 /= n;
  m3 /= n;
  m4 /= n;

  double sd = sqrt(m2);

  s.mean = (float)mean;
  s.stddev = (float)sd;
  s.minimum = minV;
  s.maximum = maxV;
  s.range = maxV - minV;
  s.median = calculateMedianFloatDynamic(data, n);
  s.rms = (float)sqrt(sumSquares / n);

  if (sd > 0.000001) {
    s.skewness = (float)(m3 / (sd * sd * sd));
    s.kurtosis = (float)(m4 / (m2 * m2));
  }

  return s;
}

// ======================================================
// MEDIAN
// ======================================================

float calculateMedian(
  float *data,
  int n
) {

  if (
    n <= 0
  ) {

    return 0;
  }

  if (
    n > MEDIAN_MAX_SIZE
  ) {

    n =
      MEDIAN_MAX_SIZE;
  }

  float temp[
    MEDIAN_MAX_SIZE
  ];

  for (
    int i = 0;
    i < n;
    i++
  ) {

    temp[i] =
      data[i];
  }

  // ====================================================
  // SORT
  // ====================================================

  for (
    int i = 0;
    i < n - 1;
    i++
  ) {

    for (
      int j = 0;
      j < n - i - 1;
      j++
    ) {

      if (
        temp[j] >
        temp[j + 1]
      ) {

        float t =
          temp[j];

        temp[j] =
          temp[j + 1];

        temp[j + 1] =
          t;
      }
    }
  }

  // ====================================================
  // MEDIAN
  // ====================================================

  if (
    n % 2 == 1
  ) {

    return temp[
      n / 2
    ];
  }

  return (
    temp[
      n / 2 - 1
    ]
    +
    temp[
      n / 2
    ]
  )
  /
  2.0;
}

// ======================================================
// BLUETOOTH LOW ENERGY (protokol aplikasi Anemom)
// ======================================================

class AnemomServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *server) override {
    bleConnected = true;
  }

  void onDisconnect(BLEServer *server) override {
    bleConnected = false;
    bleRestartAdvertising = true;
    pendingControl = 0;
  }
};

class ControlCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    auto value = characteristic->getValue();   // std::string (core 2.x) atau String (core 3.x)
    if (value.length() > 0) {
      pendingControl = ((uint8_t)value[0] == 0x01) ? 1 : 0;
    }
  }
};

void setupBle() {

  BLEDevice::init(BLE_DEVICE_NAME);
  BLEDevice::setMTU(247);

  bleServer = BLEDevice::createServer();
  bleServer->setCallbacks(new AnemomServerCallbacks());

  BLEService *service = bleServer->createService(BLEUUID(SERVICE_UUID), 20);

  BLECharacteristic *control = service->createCharacteristic(
    CONTROL_UUID,
    BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR
  );
  control->setCallbacks(new ControlCallbacks());

  ppgChar = service->createCharacteristic(
    PPG_UUID,
    BLECharacteristic::PROPERTY_NOTIFY
  );
  ppgChar->addDescriptor(new BLE2902());

  statusChar = service->createCharacteristic(
    STATUS_UUID,
    BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_READ
  );
  statusChar->addDescriptor(new BLE2902());

  resultChar = service->createCharacteristic(
    RESULT_UUID,
    BLECharacteristic::PROPERTY_NOTIFY
  );
  resultChar->addDescriptor(new BLE2902());

  service->start();

  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->addServiceUUID(SERVICE_UUID);
  advertising->setScanResponse(true);
  BLEDevice::startAdvertising();

  Serial.println("BLE READY - menunggu aplikasi Anemom");
}

/** Sesi baru dari aplikasi: ukur ulang dari awal, seolah jari baru diletakkan. */
void beginNewSession() {

  resetMeasurements();
  fingerDetected = false;

  ppgPacketCount = 0;
  ppgPacketFlags = 0;
  ppgSeq = 0;
}

void handleBleControl() {

  if (bleRestartAdvertising) {
    bleRestartAdvertising = false;
    delay(100);
    BLEDevice::startAdvertising();
  }

  int command = pendingControl;
  if (command < 0) {
    return;
  }
  pendingControl = -1;

  if (command == 1) {
    appSession = true;
    beginNewSession();
    Serial.println("APP: MULAI SESI");
  }
  else {
    appSession = false;
    // Hasil yang sudah terkirim tetap tampil di OLED; selain itu ukur ulang dari awal.
    if (!dataSent) {
      beginNewSession();
    }
    Serial.println("APP: BERHENTI");
  }
}

static void putU24(uint8_t *p, uint32_t v) {
  p[0] = v & 0xFF;
  p[1] = (v >> 8) & 0xFF;
  p[2] = (v >> 16) & 0xFF;
}

void blePushSample(uint32_t red, uint32_t ir) {

  if (!bleConnected || !appSession) {
    ppgPacketCount = 0;
    ppgPacketFlags = 0;
    return;
  }

  if (ppgPacketCount == 0) {
    // bit0 = jari menempel (semua sampel paket), bit1 = jenuh (salah satu sampel)
    ppgPacketFlags = 0x01;
  }
  if (ir < FINGER_THRESHOLD_LOW) {
    ppgPacketFlags &= ~0x01;
  }
  if (red >= SATURATION_LEVEL || ir >= SATURATION_LEVEL) {
    ppgPacketFlags |= 0x02;
  }

  uint8_t *p = &ppgPacket[4 + ppgPacketCount * 6];
  putU24(p, red & 0xFFFFFF);
  putU24(p + 3, ir & 0xFFFFFF);
  ppgPacketCount++;

  if (ppgPacketCount >= PPG_SAMPLES_PER_PACKET) {
    ppgPacket[0] = ppgSeq & 0xFF;
    ppgPacket[1] = (ppgSeq >> 8) & 0xFF;
    ppgPacket[2] = (uint8_t)ppgPacketCount;
    ppgPacket[3] = ppgPacketFlags;
    ppgChar->setValue(ppgPacket, 4 + ppgPacketCount * 6);
    ppgChar->notify();
    ppgSeq++;
    ppgPacketCount = 0;
  }
}

/**
 * Status 12 byte (little endian):
 *  [0] versi = 1
 *  [1] tahap: 0 tanpa jari, 1 menunggu sinyal stabil, 2 merekam 30 dtk, 3 cek akhir, 4 hasil terkirim
 *  [2] sisa detik rekam (0-30)
 *  [3] SQI (0-100)
 *  [4..5] HR x10 (u16, 0 = tidak valid)
 *  [6..7] SpO2 x10 (u16, 0 = tidak valid)
 *  [8] frekuensi sampel (Hz)
 *  [9] flag: bit0 jari menempel, bit1 hasil terkirim, bit2 sampel kurang, bit3 kualitas kurang,
 *            bit4 sesi aplikasi aktif
 *  [10] hitungan stabil awal (dari PRE_STABLE_REQUIRED)
 *  [11] hitungan stabil akhir (dari STABLE_DATA_REQUIRED)
 */
void bleSendStatus() {

  if (!bleConnected || statusChar == nullptr) {
    return;
  }

  uint8_t phase;
  if (!fingerDetected) phase = 0;
  else if (!measurementStarted) phase = 1;
  else if (!acquisitionComplete) phase = 2;
  else if (!dataSent) phase = 3;
  else phase = 4;

  int secondsLeft = ACQUISITION_SECONDS;
  if (phase == 2) {
    int samplesRemaining = ACQUISITION_SAMPLES - acquisitionCount;
    if (samplesRemaining < 0) samplesRemaining = 0;
    secondsLeft = (samplesRemaining + SAMPLE_RATE - 1) / SAMPLE_RATE;
    if (secondsLeft > ACQUISITION_SECONDS) secondsLeft = ACQUISITION_SECONDS;
  }
  else if (phase >= 3) {
    secondsLeft = 0;
  }

  bool hrValid = fingerDetected && heartRate >= HR_MIN && heartRate <= HR_MAX && periodicity >= 0.30;
  bool spo2Valid = fingerDetected && spo2 >= 70 && spo2 <= 100;
  uint16_t hr10 = hrValid ? (uint16_t)round(heartRate * 10.0) : 0;
  uint16_t spo210 = spo2Valid ? (uint16_t)round(spo2 * 10.0) : 0;

  uint8_t flags = 0;
  if (fingerDetected) flags |= 0x01;
  if (dataSent) flags |= 0x02;
  if (acquisitionComplete && sampleCompletionRatio < MIN_SAMPLE_COMPLETION_RATIO) flags |= 0x04;
  if (acquisitionComplete && qualityValidRatio < MIN_QUALITY_VALID_RATIO) flags |= 0x08;
  if (appSession) flags |= 0x10;

  int sqiByte = (int)round(sqi);
  if (sqiByte < 0) sqiByte = 0;
  if (sqiByte > 100) sqiByte = 100;

  uint8_t b[12];
  b[0] = 1;
  b[1] = phase;
  b[2] = (uint8_t)secondsLeft;
  b[3] = (uint8_t)sqiByte;
  b[4] = hr10 & 0xFF;
  b[5] = (hr10 >> 8) & 0xFF;
  b[6] = spo210 & 0xFF;
  b[7] = (spo210 >> 8) & 0xFF;
  b[8] = SAMPLE_RATE;
  b[9] = flags;
  b[10] = (uint8_t)preStableCount;
  b[11] = (uint8_t)stableDataCount;

  statusChar->setValue(b, sizeof(b));
  statusChar->notify();
}

/** JSON hasil dipotong per RESULT_CHUNK_BYTES; aplikasi menyambung sampai '\n'. */
void bleSendResult(const String &json) {

  if (!bleConnected || resultChar == nullptr) {
    return;
  }

  int length = json.length();
  for (int offset = 0; offset < length; offset += RESULT_CHUNK_BYTES) {
    int n = length - offset;
    if (n > RESULT_CHUNK_BYTES) n = RESULT_CHUNK_BYTES;
    resultChar->setValue((uint8_t *)(json.c_str() + offset), n);
    resultChar->notify();
    delay(10);   // beri waktu antrian notifikasi BLE
  }

  Serial.print("RESULT JSON TERKIRIM VIA BLE: ");
  Serial.print(length);
  Serial.println(" byte");

  bleSendStatus();
}

// ======================================================
// SAMPLING TASK
// ======================================================

// Lonjakan 1 sampel: menyimpang dari KEDUA tetangga ke arah yang sama, sementara kedua tetangga
// saling dekat. Uji 28 Nov: muncul tiap +-0,9 detik (bukan irama denyut), red dan IR bersamaan,
// 300-2.900 hitungan -> gangguan listrik (mis. arus radio BLE/OLED), bukan sinyal tubuh.
// Tepi denyut asli turun beruntun di banyak sampel, jadi tidak tersentuh.
static bool isSpike(int32_t before, int32_t value, int32_t after) {
  int32_t d1 = value - before;
  int32_t d2 = value - after;
  if ((d1 > 0) != (d2 > 0)) return false;
  int32_t a1 = d1 < 0 ? -d1 : d1;
  int32_t a2 = d2 < 0 ? -d2 : d2;
  int32_t m = a1 < a2 ? a1 : a2;
  int32_t gap = before - after;
  if (gap < 0) gap = -gap;
  return m > SPIKE_MIN_COUNTS && gap < m;
}

void sensorTask(void *arg) {

  RawSample incoming;
  RawSample previous = {0, 0};
  RawSample pending = {0, 0};
  int held = 0;   // 0 = belum ada sampel, 1 = ada pending, 2 = ada previous + pending

  for (;;) {

    sensor.check();

    while (sensor.available()) {
      incoming.red = sensor.getFIFORed();
      incoming.ir = sensor.getFIFOIR();
      sensor.nextSample();

      // Tunda 1 sampel (10 ms) agar sampel bisa dibandingkan dengan sesudahnya.
      if (held == 2 &&
          (isSpike((int32_t)previous.red, (int32_t)pending.red, (int32_t)incoming.red) ||
           isSpike((int32_t)previous.ir, (int32_t)pending.ir, (int32_t)incoming.ir))) {
        pending.red = (previous.red + incoming.red) / 2;
        pending.ir = (previous.ir + incoming.ir) / 2;
        despikedSamples++;
      }

      if (held >= 1) {
        if (xQueueSend(sampleQueue, &pending, 0) != pdTRUE) {
          droppedSamples++;
        }
        previous = pending;
        held = 2;
      }
      else {
        held = 1;
      }
      pending = incoming;
    }

    vTaskDelay(pdMS_TO_TICKS(SENSOR_POLL_MS));
  }
}

void startSensorTask() {

  sampleQueue = xQueueCreate(SAMPLE_QUEUE_LENGTH, sizeof(RawSample));

  // Prioritas di atas loop() (1) supaya tetap membaca sensor saat processSignal() berjalan.
  xTaskCreate(sensorTask, "max30102", 4096, nullptr, 3, nullptr);

  Serial.println("SENSOR TASK: baca FIFO tiap 10 ms, buang lonjakan 1 sampel");
}
