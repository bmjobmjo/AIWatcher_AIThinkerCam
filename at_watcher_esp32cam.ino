#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <DNSServer.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include "esp_camera.h"
#include "img_converters.h"
#include <esp_task_wdt.h> // Include WDT library

/* =========================================================
   CAMERA PINS - FOR AI-THINKER ESP32-CAM
   ========================================================= */
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

#define LED_PIN           33    // Red onboard LED
#define LED_ACTIVE_LOW    1
#define FLASH_LED_PIN     4     // Bright white flash

/* =========================================================
   API & GLOBALS
   ========================================================= */
const char* API_HOST = "aiwatcher-api-160403254713.asia-south1.run.app";
const int   API_PORT = 443;
const char* API_PATH = "/process-image";
const char* HARDCODED_APP_KEY = "9d025fcc-0050-4b47-ae85-52608257f9f4";

// Provisioning Config
const char* AP_SSID = "AIWatcher-Setup";
const char* AP_PASS = "12345678";
const byte DNS_PORT = 53;

enum LedMode { LED_PROVISIONING, LED_CAPTURE_SOLID, LED_NORMAL_IDLE, LED_HOTSPOT_FAST };
LedMode ledMode = LED_PROVISIONING;
unsigned long lastLedToggle = 0;
bool ledState = false;

WebServer server(80);
DNSServer dns;
Preferences prefs;
const char* DEFAULT_SERIAL = "1111222233334444";

unsigned long lastCaptureTime = 0;
unsigned long nextCaptureDelay = 10000UL;
bool provisioningMode = false;
bool motionDetectionEnabled = false;
bool cameraInitialized = false;

// Button Debounce
const int BUTTON_PIN = 0;
uint8_t* prev_thumb = NULL;
unsigned long lastMotionCheck = 0;

/* =========================================================
   LED HANDLER
   ========================================================= */
void setLedMode(LedMode mode) {
  ledMode = mode;
  if (mode == LED_NORMAL_IDLE) digitalWrite(LED_PIN, HIGH);
  if (mode == LED_CAPTURE_SOLID) digitalWrite(LED_PIN, LOW);
}

void handleLed() {
  unsigned long now = millis();
  if (ledMode == LED_PROVISIONING || ledMode == LED_HOTSPOT_FAST) {
    if (now - lastLedToggle >= 300) {
      ledState = !ledState;
      digitalWrite(LED_PIN, ledState ? LOW : HIGH);
      lastLedToggle = now;
    }
  }
}

/* =========================================================
   PROVISIONING PORTAL
   ========================================================= */
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html><head><meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>AIWatcher Setup</title>
<style>body{font-family:sans-serif;padding:20px;} input{display:block;margin:10px 0;width:100%;padding:8px;}</style>
</head><body>
<h2>AIWatcher Setup</h2>
<form action="/save" method="POST">
SSID: <input name="s" placeholder="WiFi Name">
Pass: <input name="p" placeholder="WiFi Password">
Serial: <input name="sn" placeholder="Device Serial">
AppKey: <input name="k" placeholder="App Key">
<input type="submit" value="Save & Restart">
</form>
</body></html>
)rawliteral";

void startProvisioningPortal() {
  if (provisioningMode) return; 

  Serial.println("\n[SYSTEM] Starting Provisioning Portal...");
  provisioningMode = true;
  setLedMode(LED_HOTSPOT_FAST);

  // Robust Mode Switch Sequence
  WiFi.disconnect(true);   // Clear credentials
  WiFi.mode(WIFI_OFF);     // Turn off radio completely
  delay(1000);             // Allow hardware to settle
  
  WiFi.mode(WIFI_AP);      // Turn on AP mode
  WiFi.softAP(AP_SSID, AP_PASS);
  delay(500); 
  
  // Start DNS (DISABLED FOR STABILITY DEBUGGING)
  // dns.setErrorReplyCode(DNSReplyCode::NoError);
  // dns.start(DNS_PORT, "*", WiFi.softAPIP());

  Serial.print("[AP] IP Address: ");
  Serial.println(WiFi.softAPIP());

  // Handlers
  server.on("/", HTTP_GET, []() {
    // Inject current values into the template (basic string replacement)
    // We construct a new string here but the base is in Flash
    String html = String(INDEX_HTML);
    // Simple way to populate fields if needed, or just let user type.
    server.send(200, "text/html", html);
  });

  server.on("/save", HTTP_POST, []() {
    String s = server.arg("s");
    String p = server.arg("p");
    String sn = server.arg("sn");
    String k = server.arg("k");

    if (s.length() > 0 && p.length() > 0) {
      prefs.putString("ssid", s);
      prefs.putString("password", p);
      if (sn.length() > 0) prefs.putString("serial", sn);
      if (k.length() > 0) prefs.putString("app_key", k);

      server.send(200, "text/html", "<h1>Saved!</h1><p>Restarting...</p>");
      delay(1000);
      ESP.restart();
    } else {
      server.send(200, "text/html", "<h1>Error</h1><p>SSID Required.</p><a href='/'>Back</a>");
    }
  });

  server.on("/generate_204", []() { server.sendHeader("Location", "/", true); server.send(302, "text/plain", ""); });
  server.on("/fwlink", []() { server.sendHeader("Location", "/", true); server.send(302, "text/plain", ""); });
  server.onNotFound([]() { server.sendHeader("Location", "/", true); server.send(302, "text/plain", "Redirecting..."); });

  server.begin();
  Serial.println("[WEB] Portal Started.");
}

/* =========================================================
   BUTTON CHECK HELPER
   ========================================================= */
bool isButtonSolidLow() {
  for (int i = 0; i < 100; i++) {
    if (digitalRead(BUTTON_PIN) == HIGH) return false;
  }
  return true;
}

bool checkProvisioningButton() {
  if (provisioningMode) return true;

  if (digitalRead(BUTTON_PIN) == LOW) {
    if (isButtonSolidLow()) {
       unsigned long startPress = millis();
       Serial.print("[BTN] Solid Press detected... ");
       
       while (isButtonSolidLow()) { 
         delay(10); 
         if (millis() - startPress > 2000) { 
            Serial.println("CONFIRMED! Switching to Provisioning Mode...");
            startProvisioningPortal();
            return true;
         }
       }
       Serial.println("Released or Clock Noise.");
    }
  }
  return false;
}

/* =========================================================
   CAMERA & MOTION
   ========================================================= */
void startCamera() {
  Serial.println("[CAM] Starting Camera Init...");
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sscb_sda = SIOD_GPIO_NUM;
  config.pin_sscb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 10000000;
  config.pixel_format = PIXFORMAT_JPEG;

  if (psramFound()) {
    config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 12;
    config.fb_count = 1;
    Serial.println("[CAM] PSRAM Found. High Res Enabled.");
  } else {
    config.frame_size = FRAMESIZE_QQVGA;
    config.fb_count = 1;
    Serial.println("[WARN] No PSRAM. Using Low Res.");
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("[ERR] Camera init failed: 0x%x\n", err);
    return;
  }
  
  sensor_t * s = esp_camera_sensor_get();
  if (s) {
    s->set_brightness(s, 0);
    s->set_contrast(s, 0);
    s->set_saturation(s, 0);
  }

  cameraInitialized = true;
  Serial.println("[OK] Camera System Online.");
}

bool checkMotion() {
  if (!cameraInitialized) return false;
  if (millis() - lastMotionCheck < 250) return false; 
  lastMotionCheck = millis();

  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) return false;

  if (fb->len == 0 || fb->len > 100000) { 
      esp_camera_fb_return(fb);
      return false; 
  }

  size_t thumb_w = fb->width / 8;
  size_t thumb_h = fb->height / 8;
  uint8_t* curr_thumb = (uint8_t*)malloc(thumb_w * thumb_h * 2);

  if (!curr_thumb) {
    Serial.println("[ERR] Motion Alloc Failed");
    esp_camera_fb_return(fb);
    return false;
  }

  if (!jpg2rgb565(fb->buf, fb->len, curr_thumb, JPG_SCALE_8X)) {
    free(curr_thumb);
    esp_camera_fb_return(fb);
    return false;
  }

  if (prev_thumb == NULL) {
    prev_thumb = curr_thumb;
    esp_camera_fb_return(fb);
    return false;
  }

  int changed = 0;
  uint16_t* c16 = (uint16_t*)curr_thumb;
  uint16_t* p16 = (uint16_t*)prev_thumb;
  for (int i = 0; i < (thumb_w * thumb_h); i++) {
    if (abs((c16[i] & 0x1F) - (p16[i] & 0x1F)) > 10) changed++;
  }

  float diff = (float)changed / (thumb_w * thumb_h) * 100.0;
  free(prev_thumb);
  prev_thumb = curr_thumb;
  esp_camera_fb_return(fb);

  if (diff > 10.0) {
    Serial.printf("[MOTION] Delta: %.2f%%\n", diff);
    return true;
  }
  return false;
}

/* =========================================================
   CAPTURE & UPLOAD
   ========================================================= */
void captureAndSendImage() {
  if (checkProvisioningButton()) return; 

  if (WiFi.status() != WL_CONNECTED || !cameraInitialized) return;

  Serial.println("[API] Capturing Image...");
  setLedMode(LED_CAPTURE_SOLID);
  
  camera_fb_t* fb = esp_camera_fb_get();
  if (fb) {
      esp_camera_fb_return(fb); 
      fb = esp_camera_fb_get();
  }
  
  if (!fb) {
    Serial.println("[ERR] Frame Buffer Null");
    setLedMode(LED_NORMAL_IDLE);
    return;
  }

  if (checkProvisioningButton()) {
    esp_camera_fb_return(fb);
    return;
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(15000); 
  Serial.printf("[API] JPEG Size: %d bytes. Connecting to Host...\n", fb->len);

  if (client.connect(API_HOST, API_PORT)) {
    if (checkProvisioningButton()) { client.stop(); esp_camera_fb_return(fb); return; }

    String serial = prefs.getString("serial", DEFAULT_SERIAL);
    String key = prefs.getString("app_key", HARDCODED_APP_KEY);
    String boundary = "----WebKitFormBoundary7MA4YWxkTrZu0gW";
    
    String head = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"serialNumber\"\r\n\r\n" + serial + "\r\n--" + boundary + "\r\nContent-Disposition: form-data; name=\"apiKey\"\r\n\r\n" + key + "\r\n--" + boundary + "\r\nContent-Disposition: form-data; name=\"image\"; filename=\"a.jpg\"\r\nContent-Type: image/jpeg\r\n\r\n";
    String tail = "\r\n--" + boundary + "--\r\n";

    client.printf("POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: multipart/form-data; boundary=%s\r\nContent-Length: %d\r\n\r\n", 
                  API_PATH, API_HOST, boundary.c_str(), head.length() + fb->len + tail.length());
    client.print(head);

    uint8_t* ptr = fb->buf;
    size_t remaining = fb->len;
    const size_t chunkSize = 1024; 

    while (remaining > 0) {
      if (checkProvisioningButton()) {
        Serial.println("[API] Upload Aborted by User.");
        client.stop();
        esp_camera_fb_return(fb);
        return;
      }

      size_t toSend = (remaining > chunkSize) ? chunkSize : remaining;
      client.write(ptr, toSend);
      ptr += toSend;
      remaining -= toSend;
    }
    
    client.print(tail);

    unsigned long timeout = millis();
    while (client.connected() && millis() - timeout < 10000) {
       if (client.available()) break;
       if (checkProvisioningButton()) { client.stop(); esp_camera_fb_return(fb); return; }
       delay(10);
    }

    while (client.connected()) {
      String line = client.readStringUntil('\n');
      if (line == "\r") break;
    }
    String response = client.readString();
    Serial.println("[API] Server Response: " + response);

    DynamicJsonDocument doc(1024);
    if (!deserializeJson(doc, response)) {
      if (doc["instructions"].containsKey("next_interval")) {
        nextCaptureDelay = (unsigned long)doc["instructions"]["next_interval"] * 1000UL;
      }
      if (doc["instructions"].containsKey("motion")) {
        motionDetectionEnabled = doc["instructions"]["motion"];
      }
    }
    client.stop(); 
  } else {
    Serial.println("[ERR] Cloud Connection Failed.");
  }
  
  esp_camera_fb_return(fb);
  lastCaptureTime = millis();
  setLedMode(LED_NORMAL_IDLE);
}

/* =========================================================
   SETUP & LOOP
   ========================================================= */
void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  pinMode(FLASH_LED_PIN, OUTPUT);
  digitalWrite(FLASH_LED_PIN, LOW); 
  
  pinMode(BUTTON_PIN, INPUT_PULLUP);

  // WDT Setup (30 Seconds)
  esp_task_wdt_init(30, true);
  esp_task_wdt_add(NULL); // Add current thread

  prefs.begin("aiwatcher", false);

  Serial.println("\n[SYSTEM] Booting...");

  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("password", "");

  if (ssid == "") {
    Serial.println("[INFO] No WiFi Configured. Starting Portal.");
    startProvisioningPortal();
    return;
  }

  WiFi.begin(ssid.c_str(), pass.c_str());

  int retry = 0;
  Serial.print("[WIFI] Connecting to " + ssid);
  while (WiFi.status() != WL_CONNECTED && retry < 20) {
    if (checkProvisioningButton()) return; 
    delay(500);
    Serial.print(".");
    retry++;
    esp_task_wdt_reset(); // Feed dog
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[OK] WiFi Connected.");
    setLedMode(LED_NORMAL_IDLE);
    startCamera();
  } else {
    Serial.println("\n[ERR] WiFi Failed. Entering Hotspot Mode.");
    startProvisioningPortal();
  }
}

void loop() {
  handleLed();
  esp_task_wdt_reset(); // Feed WDT in main loop
  
  if (provisioningMode) {
    server.handleClient();
    // dns.processNextRequest(); // DISABLED
    delay(5); // Increased yield
  } else {
    if (checkProvisioningButton()) return;

    if (WiFi.status() == WL_CONNECTED) {
      if (motionDetectionEnabled) {
        if (checkMotion()) captureAndSendImage();
      } else {
        if (millis() - lastCaptureTime >= nextCaptureDelay) captureAndSendImage();
      }
    } else {
        delay(100);
    }
  }
}
