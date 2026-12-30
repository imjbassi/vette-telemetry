// SIM7670G (SIMCom A76xx command set) backend: LTE data, HTTPS via the modem's own
// HTTP stack, GNSS position, network time. Everything runs on the net task.
#if HAS_MODEM
#include "net_common.h"
#include "config.h"
#include "coord.h"
#include "net_policy.h"
#include "secrets.h"
#include "tls_ca.h"

#define MODEM Serial1

namespace net {

static bool s_ready = false;
static bool s_uartUp = false;    // MODEM.begin() has run. begin() can be called again.
static bool s_settingsFresh = false;  // settings were applied since the modem last answered begin()
static bool s_tlsReady = false;  // CA uploaded and authmode=1 accepted. Uploads wait for this.
static netpol::RestartWatch s_restart;  // notices a modem that restarted by its echo. See net_policy.h
static uint32_t s_lastGnss = 0, s_lastCsq = 0, s_lastClk = 0, s_lastReg = 0, s_lastTls = 0;

static String readLine(uint32_t deadline) {
  String line;
  while ((int32_t)(deadline - millis()) > 0) {
    while (MODEM.available()) {
      char c = (char)MODEM.read();
      if (c == '\n') { line.trim(); if (line.length()) return line; continue; }
      if (c != '\r') line += c;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  line.trim();
  return line;
}

// Sends cmd, collects lines until "OK", "ERROR" or `expect`. ok is true only on expect.
static String at(const String& cmd, uint32_t timeoutMs = 2000, const char* expect = "OK", bool* ok = nullptr) {
  while (MODEM.available()) MODEM.read();
  MODEM.print(cmd);
  MODEM.print("\r");
  String all;
  uint32_t deadline = millis() + timeoutMs;
  bool good = false;
  while ((int32_t)(deadline - millis()) > 0) {
    String l = readLine(deadline);
    if (!l.length()) continue;
    if (l == cmd) {
      // Echo: ATE0 not sent yet, or lost in a modem restart. A restarted modem has forgotten
      // the TLS context (it comes back with authmode 0, no verification), so uploads are
      // switched off until applyTlsAndGnss() has configured it again.
      s_restart.onEcho();
      s_tlsReady = false;
      continue;
    }
    all += l; all += '\n';
    if (l.startsWith(expect)) { good = true; break; }
    if (l.indexOf("ERROR") >= 0) break;
  }
  if (ok) *ok = good;
  return all;
}

static bool atOk(const String& cmd, uint32_t timeoutMs = 2000) {
  bool ok;
  at(cmd, timeoutMs, "OK", &ok);
  return ok;
}

// Wait for an unsolicited line starting with prefix.
static String waitUrc(const char* prefix, uint32_t timeoutMs) {
  uint32_t deadline = millis() + timeoutMs;
  while ((int32_t)(deadline - millis()) > 0) {
    String l = readLine(deadline);
    if (l.startsWith(prefix)) return l;
  }
  return String();
}

static int field(const String& s, char sep, int idx, String& out) {
  int start = 0;
  for (int i = 0; i < idx; i++) {
    start = s.indexOf(sep, start);
    if (start < 0) return -1;
    start++;
  }
  int end = s.indexOf(sep, start);
  out = s.substring(start, end < 0 ? s.length() : end);
  out.trim();
  return 0;
}

// Echo off and verbose errors.
static void applyBasics() {
  atOk("ATE0");
  atOk("AT+CMEE=2");
}

// ---- Root CA provisioning ----
// Server-certificate verification needs the issuing root on the modem. It lives in the
// modem's filesystem and survives reboots; flash a new firmware if the root changes
// (tls_ca.h names the current one and how to check). at() cannot drive the upload:
// AT+CCERTDOWN answers with a bare '>' (no newline) and then takes exactly len bytes, with
// each PEM line ended by LF only.
static bool certListed(const char* name) {
  String r = at("AT+CCERTLIST", 3000);
  return r.indexOf(String("\"") + name + "\"") >= 0;
}

static bool uploadCaFile(const char* name, const char* pem, size_t len) {
  while (MODEM.available()) MODEM.read();
  String cmd = String("AT+CCERTDOWN=\"") + name + "\"," + (unsigned long)len;
  MODEM.print(cmd);
  MODEM.print("\r");
  uint32_t deadline = millis() + 5000;
  bool prompt = false;
  while ((int32_t)(deadline - millis()) > 0) {
    while (MODEM.available()) {
      if ((char)MODEM.read() == '>') { prompt = true; break; }
    }
    if (prompt) break;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  if (!prompt) {
    Serial.println("[modem] no prompt for AT+CCERTDOWN");
    return false;
  }
  MODEM.write((const uint8_t*)pem, len);
  String all;
  deadline = millis() + 15000;
  bool ok = false;
  while ((int32_t)(deadline - millis()) > 0) {
    String l = readLine(deadline);
    if (!l.length()) continue;
    all += l; all += '\n';
    if (l == cmd) continue;  // echo, if ATE0 was lost
    if (l.startsWith("OK")) { ok = true; break; }
    if (l.indexOf("ERROR") >= 0) break;
  }
  if (!ok) Serial.printf("[modem] CA upload failed: %s\n", all.c_str());
  return ok;
}

static bool ensureModemCa() {
  if (certListed(tls_ca::kModemCaFile)) return true;
  Serial.printf("[modem] uploading CA %s (%u bytes)\n", tls_ca::kModemCaFile,
                (unsigned)(sizeof(tls_ca::kModemCaPem) - 1));
  if (!uploadCaFile(tls_ca::kModemCaFile, tls_ca::kModemCaPem, sizeof(tls_ca::kModemCaPem) - 1)) return false;
  if (!certListed(tls_ca::kModemCaFile)) {
    Serial.println("[modem] CA upload not listed; TLS cannot be verified");
    return false;
  }
  return true;
}

// TLS context and GNSS power. The modem does not keep these across a reset.
// TLS context 0 for the modem's HTTP stack: any TLS version, server certificate
// verification against the pinned GTS Root R4 (authmode 1 = server authentication, needs
// the CA file), SNI on (Cloudflare needs it), and certificate validity dates checked
// against the modem clock (ignorelocaltime 0; the clock comes from NITZ/GNSS via
// AT+CTZU=1 and AT+CCLK). Any refused setting or a failed CA upload leaves s_tlsReady
// false, and net::ready() keeps uploads off until the next attempt succeeds. There is no
// insecure fallback.
//
// Returns true only when GNSS power and TLS are both configured. The caller uses that to
// decide whether to try again, so a TLS failure is retried instead of being forgotten.
static bool applyTlsAndGnss() {
  bool tls = ensureModemCa();
  const char* ssl[] = {
      "AT+CSSLCFG=\"sslversion\",0,4",
      "AT+CSSLCFG=\"authmode\",0,1",
      "AT+CSSLCFG=\"cacert\",0,\"vette_gtsr4.pem\"",
      "AT+CSSLCFG=\"enableSNI\",0,1",
      "AT+CSSLCFG=\"ignorelocaltime\",0,0",
  };
  for (auto* c : ssl) {
    if (!atOk(c)) {
      Serial.printf("[modem] %s not accepted\n", c);
      tls = false;
    }
  }
  s_tlsReady = tls;
  if (!tls) Serial.println("[modem] TLS verification is not configured; uploads stay off");

  bool gnss = atOk("AT+CGNSSPWR=1", 5000);
  if (!gnss) Serial.println("[modem] GNSS power-on not accepted");
  return gnss && tls;
}

// Echo off, clock update, TLS and GNSS once more, for a modem that may have forgotten them.
static void reapplySettings(const char* why) {
  Serial.printf("[modem] %s, applying modem settings again\n", why);
  applyBasics();
  atOk("AT+CTZU=1");
  s_restart.applied(millis(), applyTlsAndGnss());
}

// Called every NET_BEGIN_RETRY_MS by the net task until it returns true.
bool begin() {
  if (!s_uartUp) {
    MODEM.setRxBufferSize(4096);
    MODEM.begin(MODEM_BAUD, SERIAL_8N1, MODEM_RX_PIN, MODEM_TX_PIN);
    s_uartUp = true;
  }
  Serial.println("[modem] waiting for AT");
  uint32_t t0 = millis();
  while (!atOk("AT", 500)) {
    if (millis() - t0 > 30000) { Serial.println("[modem] no response"); return false; }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  applyBasics();
  Serial.printf("[modem] %s", at("ATI").c_str());
  Serial.printf("[modem] ICCID %s", at("AT+CICCID").c_str());  // EIOTCLUB APN depends on prefix
  String pin = at("AT+CPIN?", 5000);
  if (pin.indexOf("READY") < 0) Serial.printf("[modem] SIM not ready: %s", pin.c_str());
  atOk("AT+CTZU=1");  // let NITZ update the RTC

  // The APN is stored in the modem and used when it attaches. If ours is not there yet,
  // set it and bounce the radio so the attach is redone with it.
  String ctx = at("AT+CGDCONT?");
  if (ctx.indexOf(String("\"") + MODEM_APN + "\"") < 0) {
    Serial.printf("[modem] setting APN \"%s\" and re-attaching\n", MODEM_APN);
    atOk(String("AT+CGDCONT=1,\"IP\",\"") + MODEM_APN + "\"");
    atOk("AT+CFUN=0", 10000);
    atOk("AT+CFUN=1", 10000);
  } else {
    Serial.printf("[modem] APN \"%s\" already set\n", MODEM_APN);
  }

  applyTlsAndGnss();
  s_lastTls = millis();
  s_settingsFresh = true;
  s_restart.clear();  // the first AT of a fresh modem is echoed. Everything was set after it.
  s_lastReg = 0;
  return true;
}

// Both the data link and verified-TLS setup are needed. A link with the modem's default
// (unverified) TLS context is not a usable upload path.
bool ready() { return s_ready && s_tlsReady; }

static void readCsqNow() {
  String r = at("AT+CSQ");  // +CSQ: 20,99
  int c = r.indexOf("+CSQ:");
  if (c >= 0) state::csq = (uint8_t)r.substring(c + 5).toInt();
}

static void checkRegistration() {
  String r = at("AT+CEREG?");  // +CEREG: 0,1  (1 home, 5 roaming)
  int c = r.indexOf("+CEREG:");
  bool reg = false;
  int st = -1;
  if (c >= 0) {
    String stat;
    field(r.substring(c + 7), ',', 1, stat);
    st = stat.toInt();
    reg = st == 1 || st == 5;
  }
  if (!reg) {
    // 0 idle, 2 searching, 3 denied (SIM not active or wrong plan), 4 unknown
    static uint8_t n = 0;
    if (n++ % 4 == 0) {
      readCsqNow();
      Serial.printf("[modem] not registered yet (state %d%s, signal %u/31)\n", st,
                    st == 3 ? " = denied: is the SIM plan active?" : st == 2 ? " = searching" : "", state::csq);
    }
    s_ready = false;
    return;
  }
  if (!s_ready) {
    atOk("AT+CGATT=1", 10000);
    atOk("AT+CGACT=1,1", 15000);
    String ip = at("AT+CGPADDR=1");
    s_ready = ip.indexOf('.') > 0;
    Serial.printf("[modem] data %s: %s", s_ready ? "up" : "down", ip.c_str());
    if (s_ready) {
      // The link was lost and is back. The modem may have restarted in between (a voltage
      // dip while cranking is enough) and then it has forgotten echo, TLS, SNI and GNSS
      // power. Setting them again costs a second and is harmless when nothing was lost.
      // Skipped once right after begin(), which has just set them, unless an echo since
      // then shows that the modem restarted after begin().
      if (!s_settingsFresh || s_restart.seen()) reapplySettings("data link is back");
      s_settingsFresh = false;
    }
  }
}

static void readCsq() { readCsqNow(); }

// +CCLK: "24/11/09,12:34:56-32"  (tz in quarter hours, local time)
static void readClock() {
  String r = at("AT+CCLK?");
  int q = r.indexOf('"');
  if (q < 0) return;
  int yy, MM, dd, hh, mm, ss, tz = 0;
  char sign = '+';
  if (sscanf(r.c_str() + q + 1, "%d/%d/%d,%d:%d:%d%c%d", &yy, &MM, &dd, &hh, &mm, &ss, &sign, &tz) < 6) return;
  if (yy < 24 || yy > 60) return;  // RTC not synced yet
  // On the SIM7670G (V1.9.05) the clock fields are already UTC and the zone suffix is only
  // informational. Applying the offset put every record 8 h in the future. GNSS time, when
  // it arrives, replaces this anyway.
  (void)sign; (void)tz;
  if (epochBase() == 0) Serial.println("[time] provisional time from the cell network clock");
  state::setEpochNow(state::toUnix(2000 + yy, MM, dd, hh, mm, ss));
}

// The text-to-number step is coordToE7() in coord.h. It handles NMEA ddmm.mmmm and the
// plain decimal degrees the SIM7670G sends.

// +CGNSSINFO: 3,08,,04,00,37.819900,N,122.478300,W,010126,120000.00,...   (SIM7670G)
// +CGNSSINFO: 2,09,05,00,3113.330650,N,12121.262554,E,131117,091918.0,...  (older A76xx)
// Firmware revisions differ in how many satellite-count fields precede lat, so anchor on N/S.
static void readGnss() {
  String r = at("AT+CGNSSINFO", 3000);
  int c = r.indexOf("+CGNSSINFO:");
  if (c < 0) return;
  String body = r.substring(c + 11);
  body = body.substring(0, body.indexOf('\n'));
  String tok[24];
  int n = 0, start = 0;
  while (n < 24) {
    int e = body.indexOf(',', start);
    tok[n] = body.substring(start, e < 0 ? body.length() : e);
    tok[n].trim();
    n++;
    if (e < 0) break;
    start = e + 1;
  }
  int ns = -1;
  for (int i = 1; i < n; i++) if (tok[i] == "N" || tok[i] == "S") { ns = i; break; }
  Fix f;
  if (ns >= 1 && ns + 4 < n && tok[ns - 1].length()) {
    f.valid = true;
    f.lat_e7 = coordToE7(tok[ns - 1].c_str(), tok[ns] == "S", true);
    f.lon_e7 = coordToE7(tok[ns + 1].c_str(), tok[ns + 2] == "W", false);
    static bool logged = false;
    if (!logged) {
      logged = true;
      Serial.printf("[gnss] first fix %.6f, %.6f (%s)\n", f.lat_e7 / 1e7, f.lon_e7 / 1e7, tok[ns - 1].c_str());
    }
    int sats = 0;
    for (int i = 1; i < ns - 1; i++) sats += tok[i].toInt();
    // A valid fix with every count field empty keeps the last count of this power-up.
    static uint8_t lastSats = 0;
    f.sats = lastSats = netpol::fixSats(sats, lastSats);
    // date ddmmyy, time hhmmss.s (UTC)
    const String& d = tok[ns + 3];
    const String& t = tok[ns + 4];
    if (d.length() >= 6 && t.length() >= 6) {
      uint32_t u = state::toUnix(2000 + d.substring(4, 6).toInt(), d.substring(2, 4).toInt(), d.substring(0, 2).toInt(),
                                 t.substring(0, 2).toInt(), t.substring(2, 4).toInt(), t.substring(4, 6).toInt());
      if (u > 1700000000) state::setEpochNow(u);
    }
  }
  portENTER_CRITICAL(&state::mux);
  state::fix = f;
  portEXIT_CRITICAL(&state::mux);
}

void service() {
  uint32_t now = millis();
  if (!s_ready && now - s_lastReg > 5000) { s_lastReg = now; checkRegistration(); }
  // A modem that restarted while the data link looks up is only noticed here. Without
  // this, uploads could go on with the modem's defaults and GNSS would stay off.
  if (s_restart.due(now)) reapplySettings("the modem restarted");
  // A TLS setup that failed at begin() (CA upload refused, modem busy) gets another go
  // without waiting for a restart echo.
  if (!s_tlsReady && now - s_lastTls > 10000) {
    s_lastTls = now;
    Serial.println("[modem] TLS setup failed earlier, retrying");
    applyTlsAndGnss();
  }
  if (now - s_lastGnss > GNSS_PERIOD_MS) { s_lastGnss = now; readGnss(); }
  if (now - s_lastCsq > 30000) { s_lastCsq = now; readCsq(); }
  if (epochBase() == 0 && now - s_lastClk > 10000) { s_lastClk = now; readClock(); }
}

int post(const uint8_t* body, size_t len, const char* query) {
  if (!s_ready || !s_tlsReady) return -1;
  // A modem that restarted since the last command still carries s_tlsReady from before.
  // One cheap AT probe exposes the echo a restart leaves (ATE0 lost) before any data goes
  // out; at() clears s_tlsReady when it sees it. Fail closed and let service() re-apply.
  atOk("AT");
  if (!s_tlsReady) {
    Serial.println("[modem] restart seen before upload; TLS settings are being re-applied");
    return -1;
  }
  at("AT+HTTPTERM");  // clear any stale session, ignore result
  if (!atOk("AT+HTTPINIT", 5000)) { s_ready = false; return -2; }
  int code = -3;
  do {
    atOk("AT+HTTPPARA=\"SSLCFG\",0");  // use TLS context 0 from begin(). Optional on some firmware.
    // The query holds only digits, letters and ? & = , . - so it needs no escaping here.
    if (!atOk(String("AT+HTTPPARA=\"URL\",\"https://") + INGEST_HOST + INGEST_PATH + query + "\"")) break;
    if (!atOk("AT+HTTPPARA=\"CONTENT\",\"application/octet-stream\"")) break;
    if (!atOk(String("AT+HTTPPARA=\"USERDATA\",\"Authorization: Bearer ") + DEVICE_TOKEN + "\"")) break;
    bool ok;
    at(String("AT+HTTPDATA=") + len + ",20000", 5000, "DOWNLOAD", &ok);
    if (!ok) { code = -4; break; }
    MODEM.write(body, len);
    if (waitUrc("OK", 20000).length() == 0) { code = -5; break; }
    if (!atOk("AT+HTTPACTION=1", 5000)) { code = -6; break; }
    String urc = waitUrc("+HTTPACTION:", 60000);  // +HTTPACTION: 1,200,17
    String st;
    if (!urc.length() || field(urc, ',', 1, st) < 0) { code = -7; break; }
    code = st.toInt();
  } while (false);
  at("AT+HTTPTERM");
  // 7xx are modem-side network/TLS errors. Force a registration re-check.
  if (code < 0 || code >= 700) s_ready = false;
  return code;
}

// GET /health over the same HTTPS path the uploads use. Lets a desk test prove the TLS
// and backend side before any car data exists.
int checkBackend() {
  if (!s_ready || !s_tlsReady) return -1;
  atOk("AT");
  if (!s_tlsReady) return -1;
  at("AT+HTTPTERM");
  if (!atOk("AT+HTTPINIT", 5000)) return -2;
  int code = -3;
  do {
    atOk("AT+HTTPPARA=\"SSLCFG\",0");
    if (!atOk(String("AT+HTTPPARA=\"URL\",\"https://") + INGEST_HOST + "/health\"")) break;
    if (!atOk("AT+HTTPACTION=0", 5000)) { code = -6; break; }
    String urc = waitUrc("+HTTPACTION:", 60000);  // +HTTPACTION: 0,200,11
    String st;
    if (!urc.length() || field(urc, ',', 1, st) < 0) { code = -7; break; }
    code = st.toInt();
  } while (false);
  at("AT+HTTPTERM");
  return code;
}

}  // namespace net
#endif
