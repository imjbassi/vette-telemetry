// WiFi backend for desk testing on the AtomS3. No GNSS. Time from SNTP.
#if HAS_WIFI
#include "net_common.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>
#include "tls_ca.h"
#include "secrets.h"

namespace net {

static uint32_t s_lastTry = 0;

bool begin() {
  if (strlen(WIFI_SSID) == 0) {
    // The net task calls this again every NET_BEGIN_RETRY_MS. Say it once.
    static bool said = false;
    if (!said) Serial.println("[wifi] no SSID configured, upload disabled");
    said = true;
    return false;
  }
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
  s_lastTry = millis();
  return true;
}

// A link alone is not enough to upload: TLS verifies the server certificate against the
// pinned roots, and that check needs a sane clock. SNTP starts in begin(), and ready()
// only comes true once the time is set. No clock, no upload: a certificate it cannot check
// is not one it should trust.
static bool linkUp() { return WiFi.status() == WL_CONNECTED; }
bool ready() { return linkUp() && time(nullptr) > 1700000000; }

void service() {
  if (strlen(WIFI_SSID) == 0) return;
  if (!linkUp() && millis() - s_lastTry > 15000) { WiFi.reconnect(); s_lastTry = millis(); }
  time_t now = time(nullptr);
  if (now > 1700000000 && epochBase() == 0) state::setEpochNow((uint32_t)now);
  if (linkUp() && now <= 1700000000) {
    // Without the time, certificate validity cannot be checked. Say it once a minute.
    static uint32_t lastSaid = 0;
    if (millis() - lastSaid > 60000) {
      lastSaid = millis();
      Serial.println("[wifi] waiting for SNTP time before TLS uploads");
    }
  }
  int rssi = WiFi.RSSI();  // map dBm to a CSQ-like 0..31 scale
  state::csq = linkUp() ? (uint8_t)constrain((rssi + 113) / 2, 0, 31) : 99;
}

int checkBackend() {
  if (!ready()) return -1;
  WiFiClientSecure tls;
  tls.setCACert(tls_ca::kWifiCaBundlePem);  // verification on, pinned roots; fail closed
  HTTPClient http;
  if (!http.begin(tls, String("https://") + INGEST_HOST + "/health")) return -2;
  http.setTimeout(15000);
  int code = http.GET();
  http.end();
  return code;
}

int post(const uint8_t* body, size_t len, const char* query) {
  if (!ready()) return -1;
  WiFiClientSecure tls;
  tls.setCACert(tls_ca::kWifiCaBundlePem);  // verification on, pinned roots; fail closed
  HTTPClient http;
  String url = String("https://") + INGEST_HOST + INGEST_PATH + query;
  if (!http.begin(tls, url)) return -2;
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
  http.setTimeout(15000);
  int code = http.POST(const_cast<uint8_t*>(body), len);
  http.end();
  // HTTPClient's negative codes mean other things than the modem's in net.h (its -3 is a body
  // that did not go out, its -4 and -5 a lost connection). The upload policy and diagnostics
  // read the modem's, so every transport error here counts as no answer.
  return code < 0 ? -7 : code;
}

}  // namespace net
#endif
