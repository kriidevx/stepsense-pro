#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

// ── Credentials ───────────────────────────────────────────────────────────────
const char* WIFI_SSID = "<YOUR_WIFI_SSID>";
const char* WIFI_PASS = "<YOUR_WIFI_PASSWORD>";
const char* SUPABASE_KEY =
  "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6InJmemlwYWJzaHhwdXl6b3Vwd2J3Iiwicm9sZSI6ImFub24iLCJpYXQiOjE3NzgzMTUxMTQsImV4cCI6MjA5Mzg5MTExNH0.oM67P07W2NVxDH31o6NSmQPLqkXeSX2MYvYEgu1T2Bs";

// Pre-built once in setup() — no String heap churn inside FreeRTOS task
char ENDPOINT[96];
char AUTH_HDR[320];

// ── FSR pins ──────────────────────────────────────────────────────────────────
#define S1_BIG_TOE   36
#define S2_2ND_TOE   39
#define S3_BALL_IN   33
#define S4_BALL_OUT  32
#define S5_ARCH      35
#define S6_HEEL      34

// ── Config ────────────────────────────────────────────────────────────────────
#define SAMPLE_MS        200
#define SWING_THRESHOLD  600
#define MIN_CONTACT      100

// ── Packet sent through queue ─────────────────────────────────────────────────
struct SensorData {
  int   s1, s2, s3, s4, s5, s6;
  float k1, k2, k3, k4, k5, k6;
  char  state[16];
  int   stepCount;
};

QueueHandle_t     uploadQueue;
SemaphoreHandle_t serialMux;   // guards Serial across both cores

char sessionId[37];
int  stepCount = 0;
bool inSwing   = false;

// ── Thread-safe serial macro ──────────────────────────────────────────────────
#define LOG(fmt, ...) do { \
  if (xSemaphoreTake(serialMux, pdMS_TO_TICKS(40)) == pdTRUE) { \
    Serial.printf(fmt, ##__VA_ARGS__); \
    xSemaphoreGive(serialMux); \
  } \
} while(0)

// ── UUID v4 ───────────────────────────────────────────────────────────────────
void generateSessionId() {
  uint8_t b[16];
  for (int i = 0; i < 16; i++) b[i] = (uint8_t)(esp_random() & 0xFF);
  b[6] = (b[6] & 0x0F) | 0x40;
  b[8] = (b[8] & 0x3F) | 0x80;
  snprintf(sessionId, 37,
    "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
    b[0],b[1],b[2],b[3], b[4],b[5], b[6],b[7],
    b[8],b[9], b[10],b[11],b[12],b[13],b[14],b[15]);
}

// ── ADC → kPa (FSR 402 + 4.7kΩ divider, 3.3V supply) ────────────────────────
// Circuit: 3.3V → FSR → node(ADC) → 4.7kΩ → GND
// R_FSR  = 4700 × (3.3 - Vout) / Vout
// Force  = 1044.7 × R^(-0.677)   [Interlink FSR 402 power law, N]
// kPa    = Force / 2.627e-4 m²   [FSR 402 active area 262.7 mm²]
float toKpa(int adc) {
  if (adc <= 10) return 0.0f;
  float vOut = (float)adc * 3.3f / 4095.0f;
  if (vOut <= 0.05f || vOut >= 3.29f) return 0.0f;   // rail guard
  float rFsr  = 4700.0f * (3.3f - vOut) / vOut;
  if (rFsr <= 0.0f) return 0.0f;
  float force = 1044.7f * powf(rFsr, -0.677f);       // Newtons
  return (force / 2.627e-4f) / 1000.0f;              // Pa → kPa
}

// ── Gait FSM ──────────────────────────────────────────────────────────────────
const char* detectGait(int s1, int s2, int s3, int s4, int s5, int s6) {
  int total = s1 + s2 + s3 + s4 + s5 + s6;
  if (total < SWING_THRESHOLD) { inSwing = true; return "SWING"; }
  if (inSwing) { inSwing = false; stepCount++;   return "HEEL_STRIKE"; }
  if ((s1 + s2) > s6 * 2)                        return "TOE_OFF";
  if (s6 > (s1 + s2))                            return "HEEL_STRIKE";
  return "STANCE";
}

// ── Upload task — core 0 ──────────────────────────────────────────────────────
void uploadTask(void* param) {
  SensorData d;
  char body[512];   // stack-allocated — no heap

  for (;;) {
    if (xQueueReceive(uploadQueue, &d, portMAX_DELAY) != pdTRUE) continue;

    if (WiFi.status() != WL_CONNECTED) {
      LOG("[WiFi] offline — dropped\n");
      continue;
    }

    // JSON into stack buffer — no heap allocation
    StaticJsonDocument<512> doc;
    doc["session_id"]    = sessionId;
    doc["s1_big_toe"]    = d.s1;
    doc["s2_second_toe"] = d.s2;
    doc["s3_ball_in"]    = d.s3;
    doc["s4_ball_out"]   = d.s4;
    doc["s5_midfoot"]    = d.s5;
    doc["s6_heel"]       = d.s6;
    doc["s1_kpa"]        = round(d.k1 * 100) / 100.0;
    doc["s2_kpa"]        = round(d.k2 * 100) / 100.0;
    doc["s3_kpa"]        = round(d.k3 * 100) / 100.0;
    doc["s4_kpa"]        = round(d.k4 * 100) / 100.0;
    doc["s5_kpa"]        = round(d.k5 * 100) / 100.0;
    doc["s6_kpa"]        = round(d.k6 * 100) / 100.0;
    doc["gait_state"]    = d.state;
    doc["step_count"]    = d.stepCount;
    serializeJson(doc, body, sizeof(body));

    HTTPClient http;
    http.begin(ENDPOINT);           // char* — no String object
    http.setTimeout(4000);
    http.addHeader("Content-Type",  "application/json");
    http.addHeader("apikey",        SUPABASE_KEY);
    http.addHeader("Authorization", AUTH_HDR);  // char* — no String object
    http.addHeader("Prefer",        "return=minimal");

    int code = http.POST((uint8_t*)body, strlen(body));
    http.end();

    LOG("[cloud] %s  state=%-12s steps=%d\n",
        code == 201 ? "OK " : "ERR", d.state, d.stepCount);

    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}

// ── Setup ─────────────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(1000);

  serialMux = xSemaphoreCreateMutex();

  // Build strings once — never reallocated
  snprintf(ENDPOINT, sizeof(ENDPOINT),
           "https://rfzipabshxpuyzoupwbw.supabase.co/rest/v1/fsr_readings");
  snprintf(AUTH_HDR, sizeof(AUTH_HDR), "Bearer %s", SUPABASE_KEY);

  Serial.println("StepSense Pro — booting");

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(400); Serial.print("."); }
  Serial.printf(" connected (%s)\n", WiFi.localIP().toString().c_str());

  generateSessionId();
  Serial.printf("Session: %s\n", sessionId);
  Serial.println("------------------------------------------------");

  uploadQueue = xQueueCreate(10, sizeof(SensorData));
  xTaskCreatePinnedToCore(uploadTask, "upload", 8192, NULL, 1, NULL, 0);
}

// ── Sensor loop — core 1, never blocked ──────────────────────────────────────
void loop() {
  int s1 = analogRead(S1_BIG_TOE);
  int s2 = analogRead(S2_2ND_TOE);
  int s3 = analogRead(S3_BALL_IN);
  int s4 = analogRead(S4_BALL_OUT);
  int s5 = analogRead(S5_ARCH);
  int s6 = analogRead(S6_HEEL);

  float k1 = toKpa(s1), k2 = toKpa(s2), k3 = toKpa(s3);
  float k4 = toKpa(s4), k5 = toKpa(s5), k6 = toKpa(s6);

  const char* state = detectGait(s1, s2, s3, s4, s5, s6);

  LOG("BigToe:%4d(%5.1f) 2ndToe:%4d(%5.1f) BallIn:%4d(%5.1f) "
      "BallOut:%4d(%5.1f) Arch:%4d(%5.1f) Heel:%4d(%5.1f) kPa"
      " | %-12s | steps:%d\n",
      s1,k1, s2,k2, s3,k3, s4,k4, s5,k5, s6,k6, state, stepCount);

  if ((s1 + s2 + s3 + s4 + s5 + s6) > MIN_CONTACT) {
    SensorData d;
    d.s1=s1; d.s2=s2; d.s3=s3; d.s4=s4; d.s5=s5; d.s6=s6;
    d.k1=k1; d.k2=k2; d.k3=k3; d.k4=k4; d.k5=k5; d.k6=k6;
    d.stepCount = stepCount;
    strncpy(d.state, state, sizeof(d.state) - 1);
    d.state[sizeof(d.state) - 1] = '\0';
    xQueueSend(uploadQueue, &d, 0);
  }

  delay(SAMPLE_MS);
}
