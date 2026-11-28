// SteadyCam – ESP32-CAM firmware focused on a steady, configurable frame rate.
//
// How the frame rate is kept steady:
//  * The sensor free-runs; its clock (XCLK) is derived from the ESP32 crystal, so the
//    sensor frame period is fixed and phase-locked to the ESP32 clock.
//  * A capture task reads every frame and publishes one whenever its *capture timestamp*
//    reaches the next deadline (deadline += period, absolute schedule, no drift).
//    If the target fps divides the sensor fps, the published intervals are exactly constant.
//  * Every frame carries X-Seq and X-Timestamp (capture time, µs). The web page plays
//    frames out by capture timestamp through a small buffer, which hides Wi-Fi jitter.

#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <Update.h>
#include "esp_camera.h"
#if __has_include("esp_camera_steady.h")
#include "esp_camera_steady.h"   // camera driver built from source (lib/esp32-camera-steady): tunable DMA / task prio
#define HAVE_STEADY_CAM 1
#else
#define HAVE_STEADY_CAM 0
#endif
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "lwip/sockets.h"
#include "soc/gpio_reg.h"
#include "soc/io_mux_reg.h"
#include "soc/rtc_io_reg.h"
#include "soc/gpio_sig_map.h"
#include "driver/rtc_io.h"
#include "driver/ledc.h"
#include "esp_idf_version.h"
#include "config.h"
#include "index_html.h"

// ---------- AI-Thinker ESP32-CAM pins ----------
#define PWDN_GPIO_NUM 32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 0
#define SIOD_GPIO_NUM 26
#define SIOC_GPIO_NUM 27
#define Y9_GPIO_NUM 35
#define Y8_GPIO_NUM 34
#define Y7_GPIO_NUM 39
#define Y6_GPIO_NUM 36
#define Y5_GPIO_NUM 21
#define Y4_GPIO_NUM 19
#define Y3_GPIO_NUM 18
#define Y2_GPIO_NUM 5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM 23
#define PCLK_GPIO_NUM 22
#define LAMP_PIN 4
#define LAMP_LEDC_CH 7   // timer 3 – keeps clear of the camera XCLK (LEDC timer 0 / channel 0)

static Preferences prefs;

// ---------- settings ----------
static volatile float   g_fps       = DEF_FPS;
static volatile int64_t g_period_us = (int64_t)(1e6f / DEF_FPS);
static volatile bool    g_resync    = true;
static int g_xclk = DEF_XCLK;
static int g_xclk_khz = 0;   // fine XCLK in kHz (0 = use whole-MHz g_xclk)
static int g_lamp = 0;
static int g_xclk_auto = 0;  // 0 = manual, 1 = auto (radio-clean clocks <= 24 MHz), 2 = auto incl. overclock
static int g_exp_us = 0;     // exposure time in µs, 0 = auto exposure
static int g_iso = 0;        // virtual ISO (100 = sensor gain 1x), 0 = auto gain
static int g_pclkfast = 1;   // JPEG pixel clock as fast as the ESP capture allows (see apply_pclk)
static int g_hs = 0;         // high-speed mode: sensor clock doubler on (CLKRC bit 7)
static const char *task_cores();
static char g_ap_ssid[33] = AP_SSID;
static char g_ap_pass[64] = AP_PASS;

// ---------- published frame ----------
static SemaphoreHandle_t g_frame_mtx;
static uint8_t *g_frame = nullptr;
static size_t   g_frame_len = 0;
static int64_t  g_frame_ts = 0;
static volatile uint32_t g_seq = 0;

// ---------- statistics ----------
static volatile int64_t  g_sensor_period_us = 0;  // EMA of sensor frame period
static volatile int64_t  g_pub_period_us = 0;     // EMA of published frame period
static volatile int64_t  g_pub_jitter_us = 0;     // EMA of |interval - period|
static volatile uint32_t g_missed = 0;            // deadlines missed (camera stalled)
static volatile uint32_t g_cam_errors = 0;
static volatile int      g_clients = 0;
static volatile uint32_t g_stream_gen = 0;   // bump to disconnect all stream clients
static bool g_cam_ok = false;
static int g_channel = 0;   // Wi-Fi channel in use

static inline int64_t tv_us(const struct timeval &tv) { return (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec; }

// =====================================================================
// Camera
// =====================================================================
// ---------- log ring buffer (served at /log, no serial needed) ----------
static char g_log[8192];
static size_t g_log_pos = 0;
static bool g_log_wrapped = false;
static portMUX_TYPE g_log_mux = portMUX_INITIALIZER_UNLOCKED;
static void log_append(const char *b, int n) {
  portENTER_CRITICAL(&g_log_mux);
  for (int i = 0; i < n; i++) { g_log[g_log_pos++] = b[i]; if (g_log_pos >= sizeof(g_log)) { g_log_pos = 0; g_log_wrapped = true; } }
  portEXIT_CRITICAL(&g_log_mux);
}
static int log_vprintf(const char *fmt, va_list ap) {
  char b[256];
  va_list ap2; va_copy(ap2, ap);
  int n = vsnprintf(b, sizeof(b), fmt, ap2);
  va_end(ap2);
  if (n > 0) log_append(b, n < (int)sizeof(b) ? n : sizeof(b) - 1);
  return vprintf(fmt, ap);
}
static void lprintf(const char *fmt, ...) {
  char b[256]; va_list ap; va_start(ap, fmt);
  int n = vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
  if (n > 0) { log_append(b, n < (int)sizeof(b) ? n : sizeof(b) - 1); Serial.print(b); }
}

static int g_fb_count = 2, g_grab = CAMERA_GRAB_LATEST;
// camera driver tuning (only with HAVE_STEADY_CAM): DMA nodes of 2 kB per half buffer, half buffer count, cam_task prio.
// Stored in NVS (cam_nodes / cam_cnt / cam_prio), changed via /reinit?nodes=..&cnt=..&prio=.. ; 0 = driver default.
static int g_cam_nodes = 0, g_cam_cnt = 0, g_cam_prio = 0, g_cam_sm2 = 0;
static int g_pix = PIXFORMAT_JPEG, g_init_fs = FRAMESIZE_SVGA, g_loc = CAMERA_FB_IN_PSRAM;
static volatile bool g_pause = false, g_capture_idle = true;

// The camera's DMA/VSYNC interrupts land on the core that calls esp_camera_init(). Keep them off the Wi-Fi core:
// stock framework = Wi-Fi on core 0 -> camera core 1; fast env pins Wi-Fi/lwIP to core 1 -> camera core 0.
#if CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_1 || CONFIG_ESP32_WIFI_TASK_PINNED_TO_CORE_1
static const int CAM_CORE = 0;
#else
static const int CAM_CORE = 1;
#endif
static bool camera_init_here();
static bool camera_init() {
  if ((int)xPortGetCoreID() == CAM_CORE) return camera_init_here();
  struct Job { SemaphoreHandle_t done; bool ok; } job = {xSemaphoreCreateBinary(), false};
  xTaskCreatePinnedToCore([](void *a) {
    Job *j = (Job *)a; j->ok = camera_init_here(); xSemaphoreGive(j->done); vTaskDelete(NULL);
  }, "caminit", 6144, &job, 5, nullptr, CAM_CORE);
  xSemaphoreTake(job.done, portMAX_DELAY);
  vSemaphoreDelete(job.done);
  return job.ok;
}
static void camera_recover_bus() {
  if (PWDN_GPIO_NUM >= 0) {
    gpio_reset_pin((gpio_num_t)PWDN_GPIO_NUM);
    gpio_set_direction((gpio_num_t)PWDN_GPIO_NUM, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)PWDN_GPIO_NUM, 1);
    vTaskDelay(pdMS_TO_TICKS(200));
  }
  gpio_num_t scl = (gpio_num_t)SIOC_GPIO_NUM, sda = (gpio_num_t)SIOD_GPIO_NUM;
  gpio_reset_pin(scl); gpio_reset_pin(sda);
  gpio_set_direction(sda, GPIO_MODE_INPUT); gpio_set_pull_mode(sda, GPIO_PULLUP_ONLY);
  gpio_set_direction(scl, GPIO_MODE_OUTPUT_OD); gpio_set_pull_mode(scl, GPIO_PULLUP_ONLY);
  for (int i = 0; i < 9; i++) { gpio_set_level(scl, 0); esp_rom_delay_us(10); gpio_set_level(scl, 1); esp_rom_delay_us(10); }
  gpio_set_direction(sda, GPIO_MODE_OUTPUT_OD);   // STOP: SDA low -> high while SCL high
  gpio_set_level(sda, 0); esp_rom_delay_us(10); gpio_set_level(sda, 1); esp_rom_delay_us(10);
  gpio_reset_pin(scl); gpio_reset_pin(sda);
  if (PWDN_GPIO_NUM >= 0) { gpio_set_level((gpio_num_t)PWDN_GPIO_NUM, 0); vTaskDelay(pdMS_TO_TICKS(50)); }
}
static bool camera_init_here() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM; c.pin_d1 = Y3_GPIO_NUM; c.pin_d2 = Y4_GPIO_NUM; c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM; c.pin_d5 = Y7_GPIO_NUM; c.pin_d6 = Y8_GPIO_NUM; c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM; c.pin_pclk = PCLK_GPIO_NUM; c.pin_vsync = VSYNC_GPIO_NUM;
  c.pin_href = HREF_GPIO_NUM; c.pin_sccb_sda = SIOD_GPIO_NUM; c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM; c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = g_xclk * 1000000;
  c.pixel_format = (pixformat_t)g_pix;
  c.frame_size = (framesize_t)g_init_fs;  // allocate generously; real size is set later
  c.jpeg_quality = DEF_QUALITY;
  c.fb_count = g_fb_count;
  c.fb_location = (camera_fb_location_t)g_loc;
  c.grab_mode = (camera_grab_mode_t)g_grab;  // LATEST: never block the sensor; timestamps tell the truth
#if HAVE_STEADY_CAM
  steady_cam_jpeg_nodes_per_half = g_cam_nodes > 0 ? constrain(g_cam_nodes, 1, 16) : 2;
  steady_cam_jpeg_half_cnt = g_cam_cnt > 0 ? constrain(g_cam_cnt, 2, 16) : 8;
  steady_cam_jpeg_sm2 = g_cam_sm2;
  steady_cam_task_prio = g_cam_prio > 0 ? constrain(g_cam_prio, 1, configMAX_PRIORITIES - 1) : configMAX_PRIORITIES - 2;
  lprintf("cam driver: half buffer %u x %u B, task prio %u\n", (unsigned)steady_cam_jpeg_half_cnt,
          (unsigned)(steady_cam_jpeg_nodes_per_half * 2048), (unsigned)steady_cam_task_prio);
#endif
  esp_err_t err = esp_camera_init(&c);
  if (err != ESP_OK) {
    // Sensor wedged (e.g. SCCB stuck after the XCLK was stopped mid-transfer): esp_camera_init only drives PWDN low,
    // it never power-cycles the sensor. Hold PWDN high, clock 9 SCL pulses to release a slave holding SDA, retry once.
    lprintf("camera init failed (0x%x): PWDN cycle + SCCB bus recovery, retry\n", err);
    esp_camera_deinit();
    camera_recover_bus();
    err = esp_camera_init(&c);
  }
  lprintf("camera init xclk=%d fb=%d grab=%d -> 0x%x\n", g_xclk, g_fb_count, g_grab, err);
  if (err != ESP_OK) return false;
  sensor_t *s = esp_camera_sensor_get();
  if (s) lprintf("sensor PID 0x%x\n", s->id.PID);
  return true;
}

static void set_fps(float fps) {
  if (fps < 0.5f) fps = 0.5f;
  if (fps > 240.f) fps = 240.f;
  g_fps = fps;
  g_period_us = (int64_t)(1e6f / fps + 0.5f);
  g_resync = true;
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void lamp_init() { ledcAttachChannel(LAMP_PIN, 5000, 8, LAMP_LEDC_CH); ledcWrite(LAMP_PIN, 0); }
static void lamp_write(int duty) { ledcWrite(LAMP_PIN, duty); }
#else
static void lamp_init() { ledcSetup(LAMP_LEDC_CH, 5000, 8); ledcAttachPin(LAMP_PIN, LAMP_LEDC_CH); ledcWrite(LAMP_LEDC_CH, 0); }
static void lamp_write(int duty) { ledcWrite(LAMP_LEDC_CH, duty); }
#endif

static void set_lamp(int pct) {
  g_lamp = constrain(pct, 0, 100);
  lamp_write((g_lamp * 255) / 100);
}

// Offered resolutions. Stored/compared by symbol and width x height, never by raw enum number:
// esp32-camera >= 2.0.x inserted FRAMESIZE_128X128 / FRAMESIZE_320X320, which shifts all values
// (raw "7" = HVGA on Arduino 2.x but 320x320 on 3.x - and 320x320 gives no VSYNC on the OV2640).
struct FsEntry { framesize_t fs; const char *name; };
static const FsEntry FS_TABLE[] = {
    {FRAMESIZE_QVGA, "QVGA 320x240"}, {FRAMESIZE_CIF, "CIF 400x296"}, {FRAMESIZE_HVGA, "HVGA 480x320"},
    {FRAMESIZE_VGA, "VGA 640x480"},   {FRAMESIZE_SVGA, "SVGA 800x600"}};
static bool fs_allowed(int v) {
  for (auto &e : FS_TABLE) if (e.fs == v) return true;
  return false;
}
static framesize_t fs_from_wh(int w, int h) {
  for (auto &e : FS_TABLE) if (resolution[e.fs].width == w && resolution[e.fs].height == h) return e.fs;
  return DEF_FRAMESIZE;
}

// The camera driver runs XCLK on LEDC timer 0. Find its speed mode so we can retune it in Hz:
// set_xclk() only accepts whole MHz, but e.g. 18 fps exactly needs 14.4 MHz (HVGA) or 7.2 MHz (CIF).
static ledc_mode_t xclk_ledc_mode() {
#if SOC_LEDC_SUPPORT_HS_MODE
  if (ledc_get_freq(LEDC_HIGH_SPEED_MODE, LEDC_TIMER_0) > 1000000) return LEDC_HIGH_SPEED_MODE;
#endif
  return LEDC_LOW_SPEED_MODE;
}
static uint32_t xclk_actual_hz() { return ledc_get_freq(xclk_ledc_mode(), LEDC_TIMER_0); }
static bool set_xclk_khz(int khz) {
  khz = constrain(khz, 4000, 32000);
  esp_err_t e = ledc_set_freq(xclk_ledc_mode(), LEDC_TIMER_0, (uint32_t)khz * 1000);
  if (e != ESP_OK) return false;
  g_xclk_khz = khz;
  g_xclk = (khz + 500) / 1000;
  g_resync = true;
  return true;
}

// ---------- exposure time and ISO ----------
// The OV2640 counts exposure in sensor lines: AEC[15:0] = REG45[5:0] : AEC(0x10)[7:0] : REG04[1:0].
// Line time = sensor frame period / lines per frame. Lines per frame depend only on the sensor mode
// (QVGA/CIF -> CIF mode, HVGA/VGA/SVGA -> SVGA mode), so the line time follows XCLK automatically.
// Exposure longer than (lines - margin) stretches the frame and would break the steady frame rate,
// so it is clamped there. Constants measured on the board (tools/expcal.py).
static const int LINES_SVGA_MODE = 672;
static const int LINES_CIF_MODE = 336;
static const int EXP_MARGIN = 2;
static bool cif_mode() { sensor_t *s = esp_camera_sensor_get(); return s && s->status.framesize <= FRAMESIZE_CIF; }
static int frame_lines() { return cif_mode() ? LINES_CIF_MODE : LINES_SVGA_MODE; }

// ---------- high-speed mode ----------
// The OV2640 has an internal clock doubler (CLKRC bit 7) that the driver leaves off. It doubles the sensor
// frame rate (CIF 84 fps at 16.8 MHz). Above ~35 MHz internal clock the image gets striped, so XCLK is
// limited to HS_MAX_KHZ while it is on. The driver rewrites CLKRC on every framesize change -> apply_hs().
static const int HS_MAX_KHZ = 17600;
static void set_xclk_safe_for_hs();
static void apply_hs() {
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return;
  if (g_hs) set_xclk_safe_for_hs();
  s->set_reg(s, 0x100 | 0x11, 0xff, g_hs ? 0x80 : 0x00);
  g_resync = true;
}
static float rate_per_mhz() { return (cif_mode() ? 2.5f : 1.25f) * (g_hs ? 2 : 1); }
static float sensor_rate_hz() { return rate_per_mhz() * xclk_actual_hz() / 1e6f; }
static float line_us() { float r = sensor_rate_hz(); return r > 0 ? 1e6f / (r * frame_lines()) : 0; }
static int max_exp_lines() { return frame_lines() - EXP_MARGIN; }
static int sreg(int r) { sensor_t *s = esp_camera_sensor_get(); int v = s ? s->get_reg(s, 0x100 | r, 0xff) : 0; return v < 0 ? 0 : v; }
static int exp_lines_live() { return ((sreg(0x45) & 0x3f) << 10) | (sreg(0x10) << 2) | (sreg(0x04) & 3); }

// Sensor gain register 0x00: each of bits 7..4 doubles, bits 3..0 add 1/16 steps.
static float gain_from_reg(int g) {
  return (1 + ((g >> 7) & 1)) * (1 + ((g >> 6) & 1)) * (1 + ((g >> 5) & 1)) * (1 + ((g >> 4) & 1)) * (1 + (g & 15) / 16.f);
}
static int reg_from_gain(float G) {
  if (G < 1) G = 1;
  int n = 0;
  while (n < 4 && G >= 2.f) { G /= 2; n++; }
  int lo = (int)lroundf((G - 1) * 16);
  if (lo > 15) lo = 15;
  return (((1 << n) - 1) << 4) | lo;
}

// ---------- fast pixel clock ----------
// The Wi-Fi throughput drops with the share of each frame time during which the sensor pushes JPEG data over the
// ribbon cable (measured: not bytes/s - a slower sensor clock stretches frame and transfer alike and changes nothing).
// The driver uses DSP R_DVP_SP (0xD3) = 8 for JPEG; a smaller divider sends each frame in a shorter burst.
// SVGA q4 stream: 23 -> 29 fps. Limit: the ESP capture (4 DMA bytes per sample) loses frames above ~6 MHz PCLK,
// i.e. internal sensor clock / divider <= 6 MHz, even dividers only, at least 4 (24 MHz -> 4, high-speed 2 x 16.8 -> 6).
// UXGA keeps the driver value.
static const float PCLK_MAX_MHZ = 6.0f;
static int g_pclk_div = 0;   // divider written by apply_pclk, 0 = driver default
static void apply_pclk() {
  sensor_t *s = esp_camera_sensor_get();
  if (!s || s->pixformat != PIXFORMAT_JPEG || s->status.framesize >= FRAMESIZE_UXGA) { g_pclk_div = 0; return; }
  if (!g_pclkfast) { if (g_pclk_div) s->set_reg(s, 0xd3, 0xff, 8); g_pclk_div = 0; return; }
  uint32_t hz = xclk_actual_hz();   // 0 early at boot (LEDC not readable yet) -> use the configured clock
  if (!hz) hz = g_xclk_khz ? (uint32_t)g_xclk_khz * 1000 : (uint32_t)g_xclk * 1000000;
  float mhz = hz / 1e6f * (g_hs ? 2 : 1);
  int div = (int)ceilf(mhz / PCLK_MAX_MHZ - 0.01f);
  div = constrain(div + (div & 1), 4, 8);   // even only: 3 was flaky at 16.8 and 24 MHz, 2 lost frames; 4/6 always clean
  s->set_reg(s, 0xd3, 0xff, div);
  g_pclk_div = div;
}
static void apply_exposure() {
  apply_pclk();   // runs after every framesize / hs / xclk change, all of which reset or affect the divider
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return;
  if (g_exp_us <= 0) { s->set_exposure_ctrl(s, 1); return; }
  s->set_exposure_ctrl(s, 0);
  float lu = line_us();
  int lines = lu > 0 ? (int)lroundf(g_exp_us / lu) : 1;
  s->set_aec_value(s, constrain(lines, 1, max_exp_lines()));
}
static void apply_iso() {
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return;
  if (g_iso <= 0) { s->set_gain_ctrl(s, 1); return; }
  s->set_gain_ctrl(s, 0);
  s->set_reg(s, 0x100 | 0x00, 0xff, reg_from_gain(g_iso / 100.f));
}

// ---------- automatic XCLK ----------
// Picks a clock that makes the target fps an exact divisor of the sensor rate, but only clocks that
// were measured radio-clean on this hardware (10/16/20/32 MHz jam Wi-Fi). Falls back to 24 MHz.
static const int CLEAN_KHZ[] = {8000, 12000, 14400, 24000, 26000, 28760, 30030};
// with the doubler on: clocks whose doubled value stays <= 35.2 MHz and that left Wi-Fi alone (ping 4-9 ms)
static const int CLEAN_KHZ_HS[] = {8000, 12000, 14400, 15000, 16800, 17600};
static void set_xclk_safe_for_hs() {
  if (xclk_actual_hz() > (uint32_t)(HS_MAX_KHZ + 100) * 1000) set_xclk_khz(16800);
}
static void auto_xclk() {
  if (!g_xclk_auto || g_fps <= 0) return;
  float per = rate_per_mhz();
  float low = 0, oc = 0;
  for (int k = 1; k <= 24; k++) {
    float x = g_fps * k / per * 1000.f;   // kHz
    if (g_hs) {
      for (int c : CLEAN_KHZ_HS) if (fabsf(x - c) <= 200 && x > low) low = x;
      continue;
    }
    for (int c : CLEAN_KHZ) {
      if (fabsf(x - c) > 200) continue;
      if (c <= 24000) { if (x > low) low = x; }
      else if (g_xclk_auto == 2 && (!oc || x < oc)) oc = x;
    }
  }
  float pick = low ? low : (oc ? oc : (g_hs ? 16800 : 24000));
  int khz = (int)lroundf(pick);
  if (abs((int)(xclk_actual_hz() / 1000) - khz) > 1) set_xclk_khz(khz);
  else { g_xclk_khz = khz; g_xclk = (khz + 500) / 1000; }
  lprintf("auto xclk: %.2f fps -> %d kHz\n", (float)g_fps, khz);
}

// Returns true if the variable was known.
static bool apply_setting(const char *var, int val) {
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return false;
  int r = 0;
  if (!strcmp(var, "framesize"))      { if (!fs_allowed(val)) return false; r = s->set_framesize(s, (framesize_t)val); g_resync = true;
                                        apply_hs(); auto_xclk(); apply_exposure(); }
  else if (!strcmp(var, "hs"))        { g_hs = val ? 1 : 0; apply_hs(); auto_xclk(); apply_exposure(); }
  else if (!strcmp(var, "quality"))   { r = s->set_quality(s, val); apply_pclk(); }
  else if (!strcmp(var, "pclkfast"))  { g_pclkfast = val ? 1 : 0; apply_pclk(); }
  else if (!strcmp(var, "xclk"))      { g_xclk_auto = 0; g_xclk = constrain(val, 2, 32); g_xclk_khz = 0; r = s->set_xclk(s, LEDC_TIMER_0, g_xclk);
                                        g_resync = true; if (g_hs) set_xclk_safe_for_hs(); apply_exposure(); }
  else if (!strcmp(var, "xclk_khz"))  { g_xclk_auto = 0; if (!set_xclk_khz(val)) return false; if (g_hs) set_xclk_safe_for_hs();
                                        apply_exposure(); }
  else if (!strcmp(var, "xclk_auto")) { g_xclk_auto = constrain(val, 0, 2); auto_xclk(); apply_exposure(); }
  else if (!strcmp(var, "exp_us"))    { g_exp_us = max(0, val); apply_exposure(); }
  else if (!strcmp(var, "iso"))       { g_iso = val <= 0 ? 0 : constrain(val, 100, 3200); apply_iso(); }
  else if (!strcmp(var, "brightness"))r = s->set_brightness(s, val);
  else if (!strcmp(var, "contrast"))  r = s->set_contrast(s, val);
  else if (!strcmp(var, "saturation"))r = s->set_saturation(s, val);
  else if (!strcmp(var, "effect"))    r = s->set_special_effect(s, val);
  else if (!strcmp(var, "awb"))       r = s->set_whitebal(s, val);
  else if (!strcmp(var, "aec"))       { if (val) g_exp_us = 0; r = s->set_exposure_ctrl(s, val); }
  else if (!strcmp(var, "aec2"))      r = s->set_aec2(s, val);       // night mode: can lower sensor fps!
  else if (!strcmp(var, "ae_level"))  r = s->set_ae_level(s, val);
  else if (!strcmp(var, "aec_value")) r = s->set_aec_value(s, val);
  else if (!strcmp(var, "agc"))       { if (val) g_iso = 0; r = s->set_gain_ctrl(s, val); }
  else if (!strcmp(var, "agc_gain"))  r = s->set_agc_gain(s, val);
  else if (!strcmp(var, "gainceiling")) r = s->set_gainceiling(s, (gainceiling_t)val);
  else if (!strcmp(var, "vflip"))     r = s->set_vflip(s, val);
  else if (!strcmp(var, "hmirror"))   r = s->set_hmirror(s, val);
  else if (!strcmp(var, "lenc"))      r = s->set_lenc(s, val);
  else if (!strcmp(var, "lamp"))      set_lamp(val);
  else if (!strcmp(var, "txpower")) {  // quarter-dBm units 8..80, 0 = driver default; applies live
    if (val) esp_wifi_set_max_tx_power(constrain(val, 8, 80));
    prefs.begin("steadycam", false); prefs.putInt("txpower", val); prefs.end();
  }
  else if (!strcmp(var, "bw")) {       // 20 / 40 MHz, 0 = default; applies after reboot
    prefs.begin("steadycam", false); prefs.putInt("bw", val); prefs.end();
  }
  else if (!strcmp(var, "stopstreams")) g_stream_gen++;
  else if (!strcmp(var, "channel")) {  // 0 = auto, 1..13 fixed; takes effect after reboot
    prefs.begin("steadycam", false); prefs.putInt("channel", constrain(val, 0, 13)); prefs.end();
  }
  else return false;
  return r == 0;
}

static const char *SAVED_KEYS[] = {"framesize", "quality", "xclk", "brightness", "contrast", "saturation",
                                   "effect", "awb", "aec", "aec2", "ae_level", "aec_value", "agc",
                                   "agc_gain", "gainceiling", "vflip", "hmirror", "lenc"};

static int current_value(const char *k) {
  sensor_t *s = esp_camera_sensor_get();
  camera_status_t &st = s->status;
  if (!strcmp(k, "framesize")) return s->status.framesize;
  if (!strcmp(k, "quality")) return st.quality;
  if (!strcmp(k, "xclk")) return g_xclk;
  if (!strcmp(k, "brightness")) return st.brightness;
  if (!strcmp(k, "contrast")) return st.contrast;
  if (!strcmp(k, "saturation")) return st.saturation;
  if (!strcmp(k, "effect")) return st.special_effect;
  if (!strcmp(k, "awb")) return st.awb;
  if (!strcmp(k, "aec")) return st.aec;
  if (!strcmp(k, "aec2")) return st.aec2;
  if (!strcmp(k, "ae_level")) return st.ae_level;
  if (!strcmp(k, "aec_value")) return st.aec_value;
  if (!strcmp(k, "agc")) return st.agc;
  if (!strcmp(k, "agc_gain")) return st.agc_gain;
  if (!strcmp(k, "gainceiling")) return st.gainceiling;
  if (!strcmp(k, "vflip")) return st.vflip;
  if (!strcmp(k, "hmirror")) return st.hmirror;
  if (!strcmp(k, "lenc")) return st.lenc;
  return 0;
}

static void load_settings() {
  prefs.begin("steadycam", true);
  set_fps(prefs.getFloat("fps", DEF_FPS));
  g_hs = prefs.getInt("hs", 0);   // before framesize: apply_hs() runs inside it
  g_pclkfast = prefs.getInt("pclkfast", 1);
  // Defaults chosen for a constant sensor frame rate: night mode (aec2) off.
  apply_setting("framesize", fs_from_wh(prefs.getInt("fs_w", 0), prefs.getInt("fs_h", 0)));
  apply_setting("quality", prefs.getInt("quality", DEF_QUALITY));
  apply_setting("aec2", prefs.getInt("aec2", 0));
  for (const char *k : SAVED_KEYS) {
    if (!strcmp(k, "framesize") || !strcmp(k, "quality") || !strcmp(k, "aec2") || !strcmp(k, "xclk")) continue;
    if (prefs.isKey(k)) apply_setting(k, prefs.getInt(k, 0));
  }
  g_xclk_auto = prefs.getInt("xclk_auto", 0);
  g_exp_us = prefs.getInt("exp_us", 0);
  g_iso = prefs.getInt("iso", 0);
  prefs.end();
  apply_exposure();
  apply_iso();
}

static void save_settings() {
  prefs.begin("steadycam", false);
  prefs.putFloat("fps", g_fps);
  prefs.putInt("xclk", g_xclk);
  prefs.putInt("xclk_khz", g_xclk_khz);
  prefs.putInt("xclk_auto", g_xclk_auto);
  prefs.putInt("exp_us", g_exp_us);
  prefs.putInt("iso", g_iso);
  prefs.putInt("hs", g_hs);
  prefs.putInt("pclkfast", g_pclkfast);
  for (const char *k : SAVED_KEYS) if (strcmp(k, "xclk") && strcmp(k, "framesize")) prefs.putInt(k, current_value(k));
  framesize_t fs = esp_camera_sensor_get()->status.framesize;
  prefs.putInt("fs_w", resolution[fs].width);
  prefs.putInt("fs_h", resolution[fs].height);
  prefs.remove("framesize");   // legacy raw enum value
  prefs.end();
}

// =====================================================================
// Capture task: absolute schedule on capture timestamps
// =====================================================================
static void capture_task(void *) {
  int64_t last_ts = 0, next_due = 0, last_pub = 0;
  for (;;) {
    if (g_pause || !g_cam_ok) { g_capture_idle = true; vTaskDelay(10); continue; }
    g_capture_idle = false;
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) { g_cam_errors++; lprintf("fb_get failed (%lu)\n", (unsigned long)g_cam_errors); vTaskDelay(1); continue; }
    int64_t ts = tv_us(fb->timestamp);
    if (last_ts) {
      int64_t d = ts - last_ts;
      if (d > 0 && d < 500000) g_sensor_period_us = g_sensor_period_us ? (g_sensor_period_us * 15 + d) / 16 : d;
    }
    last_ts = ts;

    int64_t period = g_period_us;
    int64_t half = g_sensor_period_us ? g_sensor_period_us / 2 : 5000;
    if (g_resync) { next_due = ts; g_resync = false; last_pub = 0; }

    // Locked mode: target is (within 2 %) an integer divisor of the sensor rate ->
    // publish every k-th sensor frame. No drift, intervals exactly k sensor periods.
    bool due;
    int64_t sp = g_sensor_period_us;
    int64_t k = sp ? (period + sp / 2) / sp : 0;
    if (k >= 1 && llabs(period - k * sp) * 50 < period && last_pub) due = (ts - last_pub) + half >= k * sp;
    else due = ts + half >= next_due;

    if (due && fb->len <= MAX_JPEG_BYTES) {
      xSemaphoreTake(g_frame_mtx, portMAX_DELAY);
      memcpy(g_frame, fb->buf, fb->len);
      g_frame_len = fb->len;
      g_frame_ts = ts;
      g_seq++;
      xSemaphoreGive(g_frame_mtx);

      if (last_pub) {
        int64_t d = ts - last_pub;
        g_pub_period_us = g_pub_period_us ? (g_pub_period_us * 15 + d) / 16 : d;
        int64_t j = llabs(d - period);
        if (period < g_sensor_period_us) j = 0;  // target faster than sensor: sensor rate is the limit
        g_pub_jitter_us = (g_pub_jitter_us * 15 + j) / 16;
      }
      last_pub = ts;
      next_due += period;
      if (ts - next_due > period) {            // stalled: skip forward, don't burst
        g_missed += (uint32_t)((ts - next_due) / period);
        next_due = ts + period;
      }
    }
    esp_camera_fb_return(fb);
  }
}

// =====================================================================
// Stream server (port 81): raw sockets, one task per client
// =====================================================================
static bool send_all(int sock, const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  while (len) {
    int n = send(sock, p, len, 0);
    if (n <= 0) return false;
    p += n; len -= n;
  }
  return true;
}

// =====================================================================
// Air / CPU diagnostics (/air on port 81): Wi-Fi TX-done callback counters + per-task CPU share
// =====================================================================
extern "C" esp_err_t esp_wifi_set_tx_done_cb(void (*cb)(uint8_t ifidx, uint8_t *data, uint16_t *data_len, bool ok));
static volatile uint32_t s_air_ok = 0, s_air_fail = 0, s_air_bytes = 0, s_air_last_us = 0;
static volatile uint32_t s_air_gap[6] = {0};   // gaps between TX-done callbacks: <50us <200us <1ms <5ms <20ms >=20ms
IRAM_ATTR static void air_tx_done(uint8_t ifidx, uint8_t *data, uint16_t *data_len, bool ok) {
  (void)data;
  uint32_t now = (uint32_t)esp_timer_get_time();
  uint32_t gap = now - s_air_last_us;
  s_air_last_us = now;
  int b = gap < 50 ? 0 : gap < 200 ? 1 : gap < 1000 ? 2 : gap < 5000 ? 3 : gap < 20000 ? 4 : 5;
  s_air_gap[b] = s_air_gap[b] + 1;
  if (ok) { s_air_ok = s_air_ok + 1; if (data_len) s_air_bytes = s_air_bytes + *data_len; }
  else s_air_fail = s_air_fail + 1;
}
#define AIR_MAX_TASKS 40
static TaskStatus_t s_ts0[AIR_MAX_TASKS], s_ts1[AIR_MAX_TASKS];
// Snapshot counters + tasks, wait ms, snapshot again; print deltas into out.
static int air_report(char *out, size_t cap, int ms) {
  uint32_t ok0 = s_air_ok, fail0 = s_air_fail, by0 = s_air_bytes, g0[6];
  for (int i = 0; i < 6; i++) g0[i] = s_air_gap[i];
  uint32_t tot0 = 0, tot1 = 0;
  UBaseType_t n0 = uxTaskGetSystemState(s_ts0, AIR_MAX_TASKS, &tot0);
  int64_t t0 = esp_timer_get_time();
  vTaskDelay(pdMS_TO_TICKS(ms));
  UBaseType_t n1 = uxTaskGetSystemState(s_ts1, AIR_MAX_TASKS, &tot1);
  int64_t t1 = esp_timer_get_time();
  uint32_t ok = s_air_ok - ok0, fail = s_air_fail - fail0, by = s_air_bytes - by0;
  double sec = (t1 - t0) / 1e6;
  int len = snprintf(out, cap, "window %.2f s" "\n" "air ok %lu fail %lu (%.2f%%) frames/s %.0f  air Mbit/s %.2f" "\n" "gaps <50us %lu <200us %lu <1ms %lu <5ms %lu <20ms %lu >=20ms %lu" "\n" "cpu%% (100 = one core):\n",
      sec, (unsigned long)ok, (unsigned long)fail, ok + fail ? 100.0 * fail / (ok + fail) : 0.0, ok / sec, by * 8.0 / sec / 1e6,
      (unsigned long)(s_air_gap[0] - g0[0]), (unsigned long)(s_air_gap[1] - g0[1]), (unsigned long)(s_air_gap[2] - g0[2]),
      (unsigned long)(s_air_gap[3] - g0[3]), (unsigned long)(s_air_gap[4] - g0[4]), (unsigned long)(s_air_gap[5] - g0[5]));
  uint32_t dtot = tot1 - tot0;
  for (UBaseType_t i = 0; i < n1 && dtot && len < (int)cap - 64; i++) {
    uint32_t prev = 0;
    for (UBaseType_t j = 0; j < n0; j++) if (s_ts0[j].xHandle == s_ts1[i].xHandle) { prev = s_ts0[j].ulRunTimeCounter; break; }
    uint32_t d = s_ts1[i].ulRunTimeCounter - prev;
    double pct = 100.0 * d / dtot;
    if (pct < 0.3) continue;
    BaseType_t core = s_ts1[i].xCoreID;
    len += snprintf(out + len, cap - len, "  %-16s %5.1f  prio %u core %d\n", s_ts1[i].pcTaskName, pct,
                    (unsigned)s_ts1[i].uxCurrentPriority, core > 1 ? -1 : (int)core);
  }
  return len;
}

static void client_task(void *arg) {
  int sock = (int)(intptr_t)arg;
  char req[512];
  int n = recv(sock, req, sizeof(req) - 1, 0);  // request line + headers; content ignored
  (void)n;
  int one = 1;
  setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  struct timeval to = {5, 0};
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof(to));

  // /air?ms=3000 : Wi-Fi TX-done counters and per-task CPU share over a window (camera and other streams keep running)
  if (n > 0 && !strncmp(req, "GET /air", 8)) {
    req[n] = 0;
    const char *p = strstr(req, "ms=");
    int ms = p ? constrain(atoi(p + 3), 200, 20000) : 3000;
    static char out[3072];
    int len = air_report(out, sizeof(out), ms);
    const char *hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n";
    send_all(sock, hdr, strlen(hdr));
    send_all(sock, out, len);
    shutdown(sock, SHUT_RDWR); close(sock); g_clients--; vTaskDelete(NULL);
    return;
  }

  // /udpblast?port=5005&kb=8192&len=1460&mbit=0 : UDP throughput test to the requesting host. Datagrams carry a
  // 32-bit sequence number; mbit>0 paces the sender, 0 = as fast as lwIP accepts (ENOMEM -> short wait, counted).
  // Five end markers (seq 0xFFFFFFFF), then a text summary on the TCP connection. Camera keeps running.
  if (n > 0 && !strncmp(req, "GET /udpblast", 13)) {
    req[n] = 0;
    const char *p;
    int port = (p = strstr(req, "port=")) ? atoi(p + 5) : 5005;
    int kb = (p = strstr(req, "kb=")) ? atoi(p + 3) : 8192;
    int len = (p = strstr(req, "len=")) ? constrain(atoi(p + 4), 64, 1472) : 1460;
    float mbit = (p = strstr(req, "mbit=")) ? atof(p + 5) : 0;
    struct sockaddr_in peer; socklen_t pl = sizeof(peer);
    getpeername(sock, (struct sockaddr *)&peer, &pl);
    peer.sin_port = htons(port);
    int us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    static uint8_t pkt[1472];
    uint32_t total = (uint32_t)kb * 1024 / len, sent = 0, nomem = 0;
    int64_t t0 = esp_timer_get_time();
    double per_pkt_us = mbit > 0 ? len * 8.0 / mbit : 0;
    for (uint32_t i = 0; i < total; i++) {
      if (per_pkt_us > 0) { int64_t due = t0 + (int64_t)(i * per_pkt_us); while (esp_timer_get_time() < due) { if (due - esp_timer_get_time() > 2000) vTaskDelay(1); } }
      memcpy(pkt, &i, 4);
      for (int tries = 0; tries < 200; tries++) {
        if (sendto(us, pkt, len, 0, (struct sockaddr *)&peer, sizeof(peer)) == len) { sent++; break; }
        nomem++; vTaskDelay(1);
      }
    }
    int64_t dt = esp_timer_get_time() - t0;
    uint32_t endm = 0xFFFFFFFF; memcpy(pkt, &endm, 4);
    for (int k = 0; k < 5; k++) { sendto(us, pkt, 8, 0, (struct sockaddr *)&peer, sizeof(peer)); vTaskDelay(20); }
    close(us);
    char out[160];
    int m = snprintf(out, sizeof(out), "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nsent %lu of %lu x %d B in %lld us, nomem %lu, %.2f Mbit/s offered\n",
                     (unsigned long)sent, (unsigned long)total, len, (long long)dt, (unsigned long)nomem, dt > 0 ? sent * len * 8.0 / dt : 0);
    send_all(sock, out, m);
    shutdown(sock, SHUT_RDWR); close(sock); g_clients--; vTaskDelete(NULL);
  }

  // /blast?kb=4096&pause=1&xoff=1 : network throughput test without the camera path
  // (pause = stop capture task, xoff = also stop XCLK to rule out radio interference)
  if (n > 0 && !strncmp(req, "GET /blast", 10)) {
    req[n] = 0;
    const char *p;
    int kb = (p = strstr(req, "kb=")) ? atoi(p + 3) : 4096;
    bool pause = strstr(req, "pause=1"), xoff = strstr(req, "xoff=1");
    if (pause || xoff) { g_pause = true; for (int i = 0; i < 100 && !g_capture_idle; i++) vTaskDelay(5); }
    bool deinit = strstr(req, "deinit=1");   // camera driver fully off (clean reference), re-initialised afterwards
    if (deinit && g_cam_ok) {
      g_pause = true; for (int i = 0; i < 100 && !g_capture_idle; i++) vTaskDelay(5);
      esp_camera_deinit(); g_cam_ok = false;
      ledc_timer_pause(xclk_ledc_mode(), LEDC_TIMER_0);
    }
    // keepclk=1 (with deinit): driver off, but a plain 24 MHz clock keeps running on the XCLK pin -> radio interference only
    bool keepclk = deinit && strstr(req, "keepclk=1");
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    if (keepclk) { ledcAttach(XCLK_GPIO_NUM, 24000000, 1); ledcWrite(XCLK_GPIO_NUM, 1); }
#endif
    bool slp = strstr(req, "sleep=1");   // sensor soft sleep: XCLK keeps running, but no data / no DMA load
    sensor_t *cs = esp_camera_sensor_get();
    if (slp && cs) { g_pause = true; for (int i = 0; i < 100 && !g_capture_idle; i++) vTaskDelay(5); cs->set_reg(cs, 0x100 | 0x09, 0x10, 0x10); }
    if (xoff) ledc_timer_pause(xclk_ledc_mode(), LEDC_TIMER_0);
    static const char BH[] = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nConnection: close\r\n\r\n";
    send_all(sock, BH, sizeof(BH) - 1);
    static uint8_t zeros[8192];
    // psram=1: send 32 kB chunks from a PSRAM buffer, like the stream does with frames
    uint8_t *pbuf = strstr(req, "psram=1") ? (uint8_t *)ps_calloc(1, 32768) : nullptr;
    if (pbuf) { for (int i = 0; i < kb / 32 && send_all(sock, pbuf, 32768); i++) {} free(pbuf); }
    else for (int i = 0; i < kb / 8 && send_all(sock, zeros, sizeof(zeros)); i++) {}
    if (xoff) ledc_timer_resume(xclk_ledc_mode(), LEDC_TIMER_0);
    if (slp && cs) cs->set_reg(cs, 0x100 | 0x09, 0x10, 0x00);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    if (keepclk) ledcDetach(XCLK_GPIO_NUM);
#endif
    if (deinit) {
      ledc_timer_resume(xclk_ledc_mode(), LEDC_TIMER_0);
      g_cam_ok = camera_init();
      if (g_cam_ok) { load_settings(); prefs.begin("steadycam", true); int khz = prefs.getInt("xclk_khz", 0); prefs.end();
                      if (khz) set_xclk_khz(khz); apply_hs(); auto_xclk(); apply_exposure(); apply_iso(); }
      g_cam_errors = 0; g_sensor_period_us = 0; g_resync = true;
    }
    g_pause = false;
    shutdown(sock, SHUT_RDWR); close(sock); g_clients--; vTaskDelete(NULL);
  }

  static const char HDR[] =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: multipart/x-mixed-replace;boundary=frame\r\n"
      "Access-Control-Allow-Origin: *\r\n"
      "Cache-Control: no-store\r\n"
      "Connection: close\r\n\r\n";
  // One buffer per client: part header + JPEG + CRLF go out in a single send() -> full-size TCP segments,
  // no tiny header packets (TCP_NODELAY is on).
  static const size_t PART_MAX = 160;
  uint8_t *buf = (uint8_t *)ps_malloc(PART_MAX + MAX_JPEG_BYTES + 2);
  bool ok = buf && send_all(sock, HDR, sizeof(HDR) - 1);
  uint32_t last = g_seq;
  uint32_t gen = g_stream_gen;
  char part[PART_MAX];
  while (ok && gen == g_stream_gen) {
    if (g_seq == last) { vTaskDelay(1); continue; }
    xSemaphoreTake(g_frame_mtx, portMAX_DELAY);
    size_t len = g_frame_len;
    int64_t ts = g_frame_ts;
    last = g_seq;
    int h = snprintf(part, sizeof(part),
                     "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\nX-Seq: %lu\r\nX-Timestamp: %lld\r\n\r\n",
                     (unsigned)len, (unsigned long)last, (long long)ts);
    memcpy(buf, part, h);
    memcpy(buf + h, g_frame, len);
    xSemaphoreGive(g_frame_mtx);
    buf[h + len] = '\r'; buf[h + len + 1] = '\n';
    ok = send_all(sock, buf, h + len + 2);
  }
  free(buf);
  shutdown(sock, SHUT_RDWR);
  close(sock);
  g_clients--;
  vTaskDelete(NULL);
}

static void stream_server_task(void *) {
  int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(81);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  bind(ls, (struct sockaddr *)&addr, sizeof(addr));
  listen(ls, 4);
  for (;;) {
    int s = accept(ls, nullptr, nullptr);
    if (s < 0) { vTaskDelay(10); continue; }
    if (g_clients >= MAX_STREAM_CLIENTS) {
      static const char BUSY[] = "HTTP/1.1 503 Busy\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\ntoo many streams";
      send(s, BUSY, sizeof(BUSY) - 1, 0);
      close(s);
      continue;
    }
    g_clients++;
    if (xTaskCreatePinnedToCore(client_task, "stream", 4096, (void *)(intptr_t)s, 5, nullptr, tskNO_AFFINITY) != pdPASS) {
      g_clients--;
      close(s);
    }
  }
}

// =====================================================================
// HTTP server (port 80): UI, status, control, snapshot, OTA
// =====================================================================
static esp_err_t index_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static int8_t txp_now() { int8_t p = 0; esp_wifi_get_max_tx_power(&p); return p; }

static void json_escape(const char *in, char *out, size_t cap) {
  size_t o = 0;
  for (; *in && o + 7 < cap; in++) {
    unsigned char c = *in;
    if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = c; }
    else if (c < 0x20) o += snprintf(out + o, cap - o, "\\u%04x", c);
    else out[o++] = c;
  }
  out[o] = 0;
}

// %XX and '+' decoding for query values (httpd_query_key_value returns them raw)
static void url_decode(char *s) {
  char *o = s;
  for (; *s; s++) {
    if (*s == '+') *o++ = ' ';
    else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
      char h[3] = {s[1], s[2], 0};
      *o++ = (char)strtol(h, nullptr, 16);
      s += 2;
    } else *o++ = *s;
  }
  *o = 0;
}

// /wifi?ssid=..&pass=..&channel=..  -> stored in NVS, applied after reboot. Omitted keys stay unchanged.
static esp_err_t wifi_handler(httpd_req_t *req) {
  char q[400], v[200];
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no parameters");
  char ssid[33] = "", pass[64] = "";
  bool has_ssid = false, has_pass = false;
  if (httpd_query_key_value(q, "ssid", v, sizeof(v)) == ESP_OK) {
    url_decode(v);
    if (!strlen(v) || strlen(v) > 32) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "network name: 1 to 32 characters");
    strcpy(ssid, v); has_ssid = true;
  }
  if (httpd_query_key_value(q, "pass", v, sizeof(v)) == ESP_OK && strlen(v)) {
    url_decode(v);
    if (strlen(v) < 8 || strlen(v) > 63) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "password: 8 to 63 characters");
    strcpy(pass, v); has_pass = true;
  }
  prefs.begin("steadycam", false);
  if (has_ssid) prefs.putString("ap_ssid", ssid);
  if (has_pass) prefs.putString("ap_pass", pass);
  if (httpd_query_key_value(q, "channel", v, sizeof(v)) == ESP_OK) prefs.putInt("channel", constrain(atoi(v), 0, 13));
  prefs.end();
  return httpd_resp_sendstr(req, "saved, takes effect after restart");
}

static esp_err_t status_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json; charset=utf-8");
  if (!g_cam_ok) return httpd_resp_sendstr(req, "{\"error\":\"camera init failed\"}");
  char json[2304];
  int n = snprintf(json, sizeof(json),
                   "{\"fps\":%.3f,\"sensor_fps\":%.2f,\"actual_fps\":%.2f,\"jitter_ms\":%.2f,\"missed\":%lu,"
                   "\"cam_errors\":%lu,\"clients\":%d,\"frame_bytes\":%u,\"temp\":%.1f,\"heap\":%u,\"psram\":%u,"
                   "\"uptime\":%llu,\"rssi_or_stations\":%d,\"lamp\":%d,\"channel\":%d,\"txpower\":%d,\"xclk_hz\":%lu",
                   g_fps, g_sensor_period_us ? 1e6 / g_sensor_period_us : 0.0,
                   g_pub_period_us ? 1e6 / g_pub_period_us : 0.0, g_pub_jitter_us / 1000.0,
                   (unsigned long)g_missed, (unsigned long)g_cam_errors, g_clients, (unsigned)g_frame_len,
                   temperatureRead(), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram(),
                   (unsigned long long)(esp_timer_get_time() / 1000000),
                   WiFi.getMode() == WIFI_AP ? WiFi.softAPgetStationNum() : WiFi.RSSI(), g_lamp, g_channel, (int)txp_now(), (unsigned long)xclk_actual_hz());
  for (const char *k : SAVED_KEYS) n += snprintf(json + n, sizeof(json) - n, ",\"%s\":%d", k, current_value(k));
  float lu = line_us();
  char ssid_esc[80];
  json_escape(g_ap_ssid, ssid_esc, sizeof(ssid_esc));
  n += snprintf(json + n, sizeof(json) - n,
                ",\"xclk_auto\":%d,\"exp_us\":%d,\"iso\":%d,\"exp_live_us\":%.1f,\"iso_live\":%d,\"line_us\":%.2f,"
                "\"exp_max_us\":%d,\"ap_ssid\":\"%s\",\"hs\":%d,\"pclkfast\":%d,\"pclk_div\":%d,\"clkrc\":%d,\"cores\":\"%s\"",
                g_xclk_auto, g_exp_us, g_iso, exp_lines_live() * lu, (int)lroundf(100 * gain_from_reg(sreg(0x00))), lu,
                (int)(max_exp_lines() * lu), ssid_esc, g_hs, g_pclkfast, g_pclk_div, sreg(0x11), task_cores());
#if HAVE_STEADY_CAM
  {  // camera driver interrupt rates since the previous /status call
    static uint32_t last_eof = 0, last_vs = 0; static int64_t last_t = 0;
    int64_t now = esp_timer_get_time();
    uint32_t eof = steady_cam_dma_eof_count, vs = steady_cam_vsync_count;
    float dt = last_t ? (now - last_t) / 1e6f : 0;
    n += snprintf(json + n, sizeof(json) - n,
                  ",\"cam_drv\":{\"half_kb\":%.1f,\"cnt\":%u,\"prio\":%u,\"sm2\":%d,\"eof_s\":%.0f,\"vsync_s\":%.1f}",
                  steady_cam_jpeg_nodes_per_half * 2.f, (unsigned)steady_cam_jpeg_half_cnt, (unsigned)steady_cam_task_prio, steady_cam_jpeg_sm2,
                  dt > 0 ? (eof - last_eof) / dt : 0.f, dt > 0 ? (vs - last_vs) / dt : 0.f);
    last_eof = eof; last_vs = vs; last_t = now;
  }
#endif
  n += snprintf(json + n, sizeof(json) - n, ",\"framesizes\":[");
  for (size_t i = 0; i < sizeof(FS_TABLE) / sizeof(FS_TABLE[0]); i++)
    n += snprintf(json + n, sizeof(json) - n, "%s[%d,\"%s\"]", i ? "," : "", FS_TABLE[i].fs, FS_TABLE[i].name);
  n += snprintf(json + n, sizeof(json) - n, "],\"core\":\"%d.%d.%d\"}", ESP_ARDUINO_VERSION_MAJOR, ESP_ARDUINO_VERSION_MINOR, ESP_ARDUINO_VERSION_PATCH);
  httpd_resp_set_type(req, "application/json; charset=utf-8");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t control_handler(httpd_req_t *req) {
  char q[128], var[32], val[32];
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
      httpd_query_key_value(q, "var", var, sizeof(var)) != ESP_OK ||
      httpd_query_key_value(q, "val", val, sizeof(val)) != ESP_OK)
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "var/val missing");
  bool ok;
  if (!strcmp(var, "fps")) { set_fps(atof(val)); auto_xclk(); apply_exposure(); ok = true; }
  else ok = apply_setting(var, atoi(val));
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  if (!ok) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown var or failed");
  return httpd_resp_sendstr(req, "OK");
}

static esp_err_t save_handler(httpd_req_t *req) {
  if (!g_cam_ok) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera not running");
  save_settings();
  return httpd_resp_sendstr(req, "saved");
}

static esp_err_t capture_handler(httpd_req_t *req) {
  if (!g_cam_ok || !g_frame_len) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no frame");
  uint8_t *buf = (uint8_t *)ps_malloc(MAX_JPEG_BYTES);
  if (!buf) return httpd_resp_send_500(req);
  xSemaphoreTake(g_frame_mtx, portMAX_DELAY);
  size_t len = g_frame_len;
  int64_t ts = g_frame_ts;
  memcpy(buf, g_frame, len);
  xSemaphoreGive(g_frame_mtx);
  char tsb[24];
  snprintf(tsb, sizeof(tsb), "%lld", (long long)ts);
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "X-Timestamp", tsb);
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  esp_err_t r = httpd_resp_send(req, (const char *)buf, len);
  free(buf);
  return r;
}

static esp_err_t log_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/plain");
  portENTER_CRITICAL(&g_log_mux);
  size_t pos = g_log_pos; bool wr = g_log_wrapped;
  portEXIT_CRITICAL(&g_log_mux);
  if (wr) httpd_resp_send_chunk(req, g_log + pos, sizeof(g_log) - pos);
  httpd_resp_send_chunk(req, g_log, pos);
  return httpd_resp_send_chunk(req, nullptr, 0);
}

// /reinit?fb=2&grab=1&xclk=20  -> re-initialise the camera driver with other parameters
// /diag: count edges on VSYNC/HREF/PCLK for 200 ms by polling GPIO_IN (works while I2S owns the pins)
static esp_err_t diag_handler(httpd_req_t *req) {
  uint32_t ev = 0, eh = 0, ep = 0, n = 0;
  uint32_t prev = REG_READ(GPIO_IN_REG);
  int64_t end = esp_timer_get_time() + 200000;
  while (esp_timer_get_time() < end) {
    for (int i = 0; i < 64; i++) {
      uint32_t cur = REG_READ(GPIO_IN_REG), x = cur ^ prev;
      ev += (x >> VSYNC_GPIO_NUM) & 1; eh += (x >> HREF_GPIO_NUM) & 1; ep += (x >> PCLK_GPIO_NUM) & 1;
      prev = cur; n++;
    }
  }
  char b[320];
  int avail = -1;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  if (g_cam_ok) avail = esp_camera_available_frames();
#endif
  snprintf(b, sizeof(b),
           "{\"core\":\"%d.%d.%d\",\"idf\":\"%s\",\"cam_ok\":%d,\"samples\":%lu,\"vsync_edges\":%lu,\"href_edges\":%lu,"
           "\"pclk_edges\":%lu,\"cam_errors\":%lu,\"available\":%d,\"pix\":%d,\"fb\":%d,\"grab\":%d,\"loc\":%d,\"xclk\":%d}",
           ESP_ARDUINO_VERSION_MAJOR, ESP_ARDUINO_VERSION_MINOR, ESP_ARDUINO_VERSION_PATCH, esp_get_idf_version(), g_cam_ok,
           (unsigned long)n, (unsigned long)ev, (unsigned long)eh, (unsigned long)ep, (unsigned long)g_cam_errors, avail,
           g_pix, g_fb_count, g_grab, g_loc, g_xclk);
  httpd_resp_set_type(req, "application/json; charset=utf-8");
  httpd_resp_send_chunk(req, b, strlen(b) - 1);  // drop closing brace, append registers
  snprintf(b, sizeof(b),
           ",\"iomux25\":\"0x%08lx\",\"iomux23\":\"0x%08lx\",\"rtc_dac1\":\"0x%08lx\",\"gpio_pin25\":\"0x%08lx\","
           "\"gpio_enable\":\"0x%08lx\",\"out_sel25\":\"0x%08lx\",\"in_sel_vsync\":\"0x%08lx\",\"in_sel_href\":\"0x%08lx\"}",
           (unsigned long)REG_READ(IO_MUX_GPIO25_REG), (unsigned long)REG_READ(IO_MUX_GPIO23_REG),
           (unsigned long)REG_READ(RTC_IO_PAD_DAC1_REG), (unsigned long)REG_READ(GPIO_PIN25_REG),
           (unsigned long)REG_READ(GPIO_ENABLE_REG), (unsigned long)REG_READ(GPIO_FUNC0_OUT_SEL_CFG_REG + 4 * 25),
           (unsigned long)REG_READ(GPIO_FUNC0_IN_SEL_CFG_REG + 4 * I2S0I_V_SYNC_IDX),
           (unsigned long)REG_READ(GPIO_FUNC0_IN_SEL_CFG_REG + 4 * I2S0I_H_SYNC_IDX));
  httpd_resp_send_chunk(req, b, HTTPD_RESP_USE_STRLEN);
  return httpd_resp_send_chunk(req, nullptr, 0);
}

// /regs: dump OV2640 sensor bank (1) and DSP bank (0) registers as hex lines
static esp_err_t regs_handler(httpd_req_t *req) {
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return httpd_resp_sendstr(req, "no sensor");
  httpd_resp_set_type(req, "text/plain");
  char line[8 + 16 * 3 + 2];
  for (int bank = 1; bank >= 0; bank--) {
    for (int base = 0; base < 256; base += 16) {
      int n = snprintf(line, sizeof(line), "%d:%02x ", bank, base);
      for (int i = 0; i < 16; i++) n += snprintf(line + n, sizeof(line) - n, "%02x ", s->get_reg(s, (bank << 8) | (base + i), 0xff) & 0xff);
      line[n - 1] = 10;  // newline
      httpd_resp_send_chunk(req, line, n);
    }
  }
  return httpd_resp_send_chunk(req, nullptr, 0);
}

// Core affinity of the busy tasks (diagnosis: camera DMA task vs. Wi-Fi/lwIP on the same core)
static const char *task_cores() {
  static char out[96];
  const char *names[] = {"cam_task", "wifi", "tiT", "capture", "stream"};
  int n = 0;
  for (const char *nm : names) {
    TaskHandle_t h = xTaskGetHandle(nm);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    int c = h ? (int)xTaskGetCoreID(h) : -2;   // tskNO_AFFINITY shows as a large value
#else
    int c = h ? (int)xTaskGetAffinity(h) : -2;
#endif
    n += snprintf(out + n, sizeof(out) - n, "%s%s:%d", n ? " " : "", nm, c > 1 ? -1 : c);
  }
  return out;
}

// /reg?b=1&r=0x11[&v=0x80[&m=0xff]]: read or write one OV2640 register (b: 1 = sensor bank, 0 = DSP bank)
static esp_err_t reg_handler(httpd_req_t *req) {
  sensor_t *s = esp_camera_sensor_get();
  char q[96], v[16];
  if (!s || httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return httpd_resp_sendstr(req, "usage: /reg?b=1&r=0x11[&v=..&m=..]");
  int b = 1, r = -1, val = -1, m = 0xff;
  if (httpd_query_key_value(q, "b", v, sizeof(v)) == ESP_OK) b = strtol(v, nullptr, 0) ? 1 : 0;
  if (httpd_query_key_value(q, "r", v, sizeof(v)) == ESP_OK) r = strtol(v, nullptr, 0) & 0xff;
  if (httpd_query_key_value(q, "v", v, sizeof(v)) == ESP_OK) val = strtol(v, nullptr, 0) & 0xff;
  if (httpd_query_key_value(q, "m", v, sizeof(v)) == ESP_OK) m = strtol(v, nullptr, 0) & 0xff;
  if (r < 0) return httpd_resp_sendstr(req, "missing r");
  int addr = (b << 8) | r, rc = 0;
  if (val >= 0) rc = s->set_reg(s, addr, m, val);
  char out[48];
  snprintf(out, sizeof(out), "%d:%02x = %02x%s", b, r, s->get_reg(s, addr, 0xff) & 0xff, rc ? " (write failed)" : "");
  return httpd_resp_sendstr(req, out);
}

// /rf?pin=0[&cap=0..3][&phy=-1|0x10..0x1f]: RF diagnostics, not persisted.
// cap = ESP32 pad drive strength (0 ~5 mA, 1 ~10, 2 ~20 default, 3 ~40), default pin = XCLK.
// phy = fixed AP data rate (0x10..0x17 MCS0..7 long GI, 0x18..0x1f short GI), -1 = automatic rate control.
extern "C" esp_err_t esp_wifi_internal_set_fix_rate(wifi_interface_t ifx, bool en, wifi_phy_rate_t rate);
static int g_fix_phy = -1;
static esp_err_t gpiodrv_handler(httpd_req_t *req) {
  char q[64], v[8];
  int pin = XCLK_GPIO_NUM, cap = -1;
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
      httpd_query_key_value(q, "phy", v, sizeof(v)) == ESP_OK) {
    int r = strtol(v, nullptr, 0);
    if (r < 0) { esp_wifi_internal_set_fix_rate(WIFI_IF_AP, false, WIFI_PHY_RATE_MCS7_SGI); g_fix_phy = -1; }
    else if (esp_wifi_internal_set_fix_rate(WIFI_IF_AP, true, (wifi_phy_rate_t)r) == ESP_OK) g_fix_phy = r;
  }
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
    if (httpd_query_key_value(q, "pin", v, sizeof(v)) == ESP_OK) pin = atoi(v);
    if (httpd_query_key_value(q, "cap", v, sizeof(v)) == ESP_OK) cap = atoi(v);
  }
  if (pin < 0 || pin > 33) return httpd_resp_sendstr(req, "bad pin");
  if (cap >= 0 && cap <= 3) gpio_set_drive_capability((gpio_num_t)pin, (gpio_drive_cap_t)cap);
  gpio_drive_cap_t cur = GPIO_DRIVE_CAP_DEFAULT;
  gpio_get_drive_capability((gpio_num_t)pin, &cur);
  char out[48];
  snprintf(out, sizeof(out), "gpio %d drive %d phy %d", pin, (int)cur, g_fix_phy);
  return httpd_resp_sendstr(req, out);
}

// /fixvsync: route GPIO25 pad back to the digital GPIO matrix and enable its input buffer
static esp_err_t fixvsync_handler(httpd_req_t *req) {
  rtc_gpio_deinit((gpio_num_t)VSYNC_GPIO_NUM);
  PIN_INPUT_ENABLE(IO_MUX_GPIO25_REG);
  return httpd_resp_sendstr(req, "done");
}

static esp_err_t reinit_handler(httpd_req_t *req) {
  char q[96], v[16];
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
    if (httpd_query_key_value(q, "fb", v, sizeof(v)) == ESP_OK) g_fb_count = constrain(atoi(v), 1, 4);
    if (httpd_query_key_value(q, "grab", v, sizeof(v)) == ESP_OK) g_grab = atoi(v) ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY;
    if (httpd_query_key_value(q, "xclk", v, sizeof(v)) == ESP_OK) g_xclk = constrain(atoi(v), 2, 32);
    if (httpd_query_key_value(q, "pix", v, sizeof(v)) == ESP_OK) g_pix = atoi(v);
    if (httpd_query_key_value(q, "fs", v, sizeof(v)) == ESP_OK) g_init_fs = atoi(v);
    if (httpd_query_key_value(q, "loc", v, sizeof(v)) == ESP_OK) g_loc = atoi(v);
    bool tune = false;
    if (httpd_query_key_value(q, "nodes", v, sizeof(v)) == ESP_OK) { g_cam_nodes = atoi(v); tune = true; }
    if (httpd_query_key_value(q, "cnt", v, sizeof(v)) == ESP_OK)   { g_cam_cnt = atoi(v); tune = true; }
    if (httpd_query_key_value(q, "prio", v, sizeof(v)) == ESP_OK)  { g_cam_prio = atoi(v); tune = true; }
    if (httpd_query_key_value(q, "sm2", v, sizeof(v)) == ESP_OK)   { g_cam_sm2 = atoi(v) ? 1 : 0; tune = true; }
    if (tune) {
      prefs.begin("steadycam", false);
      prefs.putInt("cam_nodes", g_cam_nodes); prefs.putInt("cam_cnt", g_cam_cnt); prefs.putInt("cam_prio", g_cam_prio); prefs.putInt("cam_sm2", g_cam_sm2);
      prefs.end();
    }
  }
  g_pause = true;
  for (int i = 0; i < 600 && !g_capture_idle; i++) vTaskDelay(10);
  if (g_cam_ok) esp_camera_deinit();
  g_cam_ok = camera_init();
  if (g_cam_ok) load_settings();
  g_cam_errors = 0; g_sensor_period_us = 0; g_resync = true;
  g_pause = false;
  return httpd_resp_sendstr(req, g_cam_ok ? "reinit OK" : "reinit FAILED");
}

static esp_err_t reboot_handler(httpd_req_t *req) {
  httpd_resp_sendstr(req, "rebooting");
  delay(300);
  ESP.restart();
  return ESP_OK;
}

// POST raw firmware.bin to /update  (e.g. curl --data-binary @firmware.bin http://192.168.4.1/update)
static esp_err_t update_handler(httpd_req_t *req) {
  if (!Update.begin(req->content_len > 0 ? req->content_len : UPDATE_SIZE_UNKNOWN))
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Update.begin failed");
  char buf[2048];
  int remaining = req->content_len;
  while (remaining > 0) {
    int n = httpd_req_recv(req, buf, remaining < (int)sizeof(buf) ? remaining : sizeof(buf));
    if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
    if (n <= 0) { Update.abort(); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv failed"); }
    if (Update.write((uint8_t *)buf, n) != (size_t)n) { Update.abort(); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write failed"); }
    remaining -= n;
  }
  if (!Update.end(true)) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, Update.errorString());
  httpd_resp_sendstr(req, "Update OK, rebooting");
  delay(500);
  ESP.restart();
  return ESP_OK;
}

static void start_http() {
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = 80;
  cfg.ctrl_port = 32768;
  cfg.max_uri_handlers = 16;
  cfg.stack_size = 8192;
  cfg.recv_wait_timeout = 30;
  httpd_handle_t h = nullptr;
  if (httpd_start(&h, &cfg) != ESP_OK) { Serial.println("httpd start failed"); return; }
  httpd_uri_t uris[] = {
      {"/", HTTP_GET, index_handler, nullptr},
      {"/status", HTTP_GET, status_handler, nullptr},
      {"/control", HTTP_GET, control_handler, nullptr},
      {"/save", HTTP_GET, save_handler, nullptr},
      {"/capture", HTTP_GET, capture_handler, nullptr},
      {"/update", HTTP_POST, update_handler, nullptr},
      {"/log", HTTP_GET, log_handler, nullptr},
      {"/reinit", HTTP_GET, reinit_handler, nullptr},
      {"/reboot", HTTP_GET, reboot_handler, nullptr},
      {"/diag", HTTP_GET, diag_handler, nullptr},
      {"/fixvsync", HTTP_GET, fixvsync_handler, nullptr},
      {"/rf", HTTP_GET, gpiodrv_handler, nullptr},
      {"/regs", HTTP_GET, regs_handler, nullptr},
      {"/reg", HTTP_GET, reg_handler, nullptr},
      {"/wifi", HTTP_GET, wifi_handler, nullptr},
  };
  for (auto &u : uris) httpd_register_uri_handler(h, &u);
}

// =====================================================================
// Channel 0 = auto: scan and take the least occupied of 1/6/11 (overlap-weighted).
// Safety net: a fixed channel that nobody can join (interference) would lock everyone out.
// If no station joins within 90 s, reboot once into auto channel (flag survives the soft reset).
RTC_NOINIT_ATTR static uint32_t g_force_auto_magic;
static const uint32_t FORCE_AUTO = 0xA570CA11;
static bool g_channel_fixed = false;

static int pick_channel() {
  prefs.begin("steadycam", true);
  int ch = prefs.getInt("channel", AP_CHANNEL);
  prefs.end();
  if (g_force_auto_magic == FORCE_AUTO) { g_force_auto_magic = 0; ch = 0; lprintf("fallback: fixed channel unreachable -> auto%c", 10); }
  if (ch >= 1 && ch <= 13) { g_channel = ch; g_channel_fixed = true; return ch; }
  WiFi.mode(WIFI_STA);
  int n = WiFi.scanNetworks(false, true);
  float load[14] = {0};
  for (int i = 0; i < n; i++) {
    int c = WiFi.channel(i);
    float w = powf(10.f, (WiFi.RSSI(i) + 100) / 20.f);     // stronger neighbours weigh more
    for (int k = 1; k <= 13; k++) if (abs(k - c) <= 4) load[k] += w * (1.f - abs(k - c) / 5.f);
    lprintf("scan: ch %d rssi %d %s\n", c, WiFi.RSSI(i), WiFi.SSID(i).c_str());
  }
  WiFi.scanDelete();
  const int cand[] = {1, 6, 11};
  int best = 1;
  for (int c : cand) if (load[c] < load[best]) best = c;
  lprintf("auto channel -> %d\n", best);
  WiFi.mode(WIFI_AP);
  g_channel = best;
  return best;
}

static void wifi_start() {
  // Wi-Fi config left in NVS by another firmware (here: easytarget on Arduino 2.x) is loaded by esp_wifi_init even
  // with persistent(false) - a stale cached AP PMK made Windows report "PSK mismatch". SteadyCam keeps its own
  // settings in the "steadycam" namespace, so the IDF Wi-Fi namespace can simply be wiped before Wi-Fi starts.
  nvs_handle_t wh;
  if (nvs_open("nvs.net80211", NVS_READWRITE, &wh) == ESP_OK) { nvs_erase_all(wh); nvs_commit(wh); nvs_close(wh); }
  WiFi.persistent(false);
  if (strlen(STA_SSID)) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(STA_SSID, STA_PASS);
    for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) delay(250);
    if (WiFi.status() == WL_CONNECTED) Serial.printf("STA IP %s\n", WiFi.localIP().toString().c_str());
  }
  if (WiFi.status() != WL_CONNECTED) {
    prefs.begin("steadycam", true);
    if (prefs.isKey("ap_ssid")) prefs.getString("ap_ssid", g_ap_ssid, sizeof(g_ap_ssid));
    if (prefs.isKey("ap_pass")) prefs.getString("ap_pass", g_ap_pass, sizeof(g_ap_pass));
    prefs.end();
    WiFi.mode(WIFI_AP);
    int ch = pick_channel();
    // Bandwidth must be set before the AP starts, otherwise the beacon keeps advertising HT40.
    // HT20 keeps the 24 MHz XCLK harmonics (2424/2448/2472 MHz) out of the band on channels 1 and 6.
    prefs.begin("steadycam", true); int bwp = prefs.getInt("bw", 0); prefs.end();
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    if (bwp) WiFi.softAPbandwidth(bwp == 40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
#else
    (void)bwp;
#endif
    WiFi.softAP(g_ap_ssid, strlen(g_ap_pass) ? g_ap_pass : nullptr, ch, 0, 4);
    lprintf("AP '%s' IP %s\n", g_ap_ssid, WiFi.softAPIP().toString().c_str());
  }
  WiFi.setSleep(false);                 // no modem sleep -> no latency spikes
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_tx_done_cb(air_tx_done);   // counters for /air
  // TX power / bandwidth: driver defaults unless set in the UI (stored in NVS)
  prefs.begin("steadycam", true);
  int txp = prefs.getInt("txpower", 0), bw = prefs.getInt("bw", 0);
  prefs.end();
  if (txp) esp_wifi_set_max_tx_power(txp);
  if (bw) esp_wifi_set_bandwidth(WIFI_IF_AP, bw == 40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
  wifi_bandwidth_t bwnow = WIFI_BW_HT20;
  esp_wifi_get_bandwidth(WIFI_IF_AP, &bwnow);
  lprintf("Wi-Fi ch %d bw %s\n", g_channel, bwnow == WIFI_BW_HT40 ? "HT40" : "HT20");
}

void setup() {
  Serial.begin(115200);
  esp_log_set_vprintf(log_vprintf);
  esp_log_level_set("*", ESP_LOG_WARN);
  esp_log_level_set("cam_hal", ESP_LOG_DEBUG);
  esp_log_level_set("camera", ESP_LOG_DEBUG);
  esp_log_level_set("ov2640", ESP_LOG_DEBUG);
  lprintf("SteadyCam booting, reset reason %d\n", (int)esp_reset_reason());

  g_frame_mtx = xSemaphoreCreateMutex();
  g_frame = (uint8_t *)ps_malloc(MAX_JPEG_BYTES);
  // Rescue: power the board on 3 times in a row, each time for less than 10 s ->
  // Wi-Fi name, password and channel return to the defaults from config.h.
  prefs.begin("steadycam", false);
  int boots = prefs.getInt("quickboots", 0) + 1;
  if (boots >= 3) {
    prefs.remove("ap_ssid"); prefs.remove("ap_pass"); prefs.remove("channel");
    boots = 0;
    lprintf("3 quick restarts: Wi-Fi settings reset to defaults\n");
  }
  prefs.putInt("quickboots", boots);
  g_xclk = prefs.getInt("xclk", DEF_XCLK);
  g_cam_nodes = prefs.getInt("cam_nodes", 0);
  g_cam_cnt = prefs.getInt("cam_cnt", 0);
  g_cam_prio = prefs.getInt("cam_prio", 0);
  g_cam_sm2 = prefs.getInt("cam_sm2", 0);
  prefs.end();

  // Same order as Espressif's CameraWebServer: camera first, then LED, then Wi-Fi.
  // Wi-Fi + HTTP (incl. /update) start in every case, so the board stays updatable.
  if (!psramFound() || !g_frame) lprintf("PSRAM missing\n");
  else g_cam_ok = camera_init();
  if (g_cam_ok) {
    load_settings();
    prefs.begin("steadycam", true);
    int khz = prefs.getInt("xclk_khz", 0);
    prefs.end();
    if (khz) set_xclk_khz(khz);
    apply_hs();
    auto_xclk();
    apply_exposure();   // line time depends on the final XCLK
    apply_iso();
  }

  lamp_init();

  wifi_start();
  start_http();

  // keep the frame copying away from the Wi-Fi core (fast env pins Wi-Fi/lwIP to core 1, stock to core 0)
  xTaskCreatePinnedToCore(capture_task, "capture", 4096, nullptr, 10, nullptr, CAM_CORE);
  xTaskCreatePinnedToCore(stream_server_task, "streamsrv", 4096, nullptr, 5, nullptr, tskNO_AFFINITY);
}

void loop() {
  static bool had_station = false, boots_cleared = false;
  if (WiFi.getMode() == WIFI_AP && WiFi.softAPgetStationNum() > 0) had_station = true;
  if (!boots_cleared && millis() > 10000) {
    Preferences p;   // own handle: the shared one may be in use by the HTTP task
    p.begin("steadycam", false); p.putInt("quickboots", 0); p.end();
    boots_cleared = true;
  }
  if (g_channel_fixed && !had_station && millis() > 90000) {
    g_force_auto_magic = FORCE_AUTO;
    ESP.restart();
  }
  vTaskDelay(1000);
}
