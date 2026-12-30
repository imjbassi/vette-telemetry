// Pinned trust roots for the backend (include/tls_ca.h). No network here: these checks
// guard the shape of the PEM bundle the firmware flashes, so a truncated or CRLF-mangled
// certificate (the modem wants LF only) is caught before it can break TLS on the car.
#include <cstring>
#include <string>
#include <vector>
#include "check.h"
#include "tls_ca.h"

static int count(const char* hay, const char* needle) {
  int n = 0;
  for (const char* p = hay; (p = std::strstr(p, needle)) != nullptr; p += std::strlen(needle)) n++;
  return n;
}

// Counts certificates and checks every line: LF-only line endings, base64/pem characters,
// a line at most 64 base64 characters, and a DER body that starts with an ASN.1 SEQUENCE.
static bool validPem(const char* pem, int wantCerts) {
  const std::string text(pem);
  if (text.find('\r') != std::string::npos) return false;
  if (count(pem, "-----BEGIN CERTIFICATE-----") != wantCerts) return false;
  if (count(pem, "-----END CERTIFICATE-----\n") != wantCerts) return false;
  if (text.empty() || text.back() != '\n') return false;

  size_t pos = 0;
  int seen = 0;
  while ((pos = text.find("-----BEGIN CERTIFICATE-----\n", pos)) != std::string::npos) {
    pos += std::strlen("-----BEGIN CERTIFICATE-----\n");
    std::string b64;
    size_t lineStart = pos;
    bool ended = false;
    while (lineStart < text.size()) {
      size_t nl = text.find('\n', lineStart);
      if (nl == std::string::npos) return false;
      std::string line = text.substr(lineStart, nl - lineStart);
      lineStart = nl + 1;
      if (line == "-----END CERTIFICATE-----") { ended = true; break; }
      if (line.empty() || line.size() > 64) return false;
      for (char c : line) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
        if (!ok) return false;
      }
      b64 += line;
    }
    if (!ended || b64.size() < 4 || b64.size() % 4 != 0) return false;
    // Decode just the first four characters to see the first bytes of the DER cert.
    unsigned v = 0;
    int bits = 0;
    std::vector<unsigned char> head;
    for (char c : b64) {
      unsigned d = (c >= 'A' && c <= 'Z') ? (unsigned)(c - 'A')
                 : (c >= 'a' && c <= 'z') ? (unsigned)(c - 'a' + 26)
                 : (c >= '0' && c <= '9') ? (unsigned)(c - '0' + 52)
                 : (c == '+') ? 62u : (c == '/') ? 63u : 0u;
      v = (v << 6) | d;
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        head.push_back((unsigned char)((v >> bits) & 0xFF));
        if (head.size() == 2) break;
      }
    }
    // A DER certificate starts with SEQUENCE (0x30) and a length byte; the body is well
    // over 128 bytes, so the long-form length must be 0x82.
    if (head.size() < 2 || head[0] != 0x30 || head[1] != 0x82) return false;
    seen++;
    pos = lineStart;
  }
  return seen == wantCerts;
}

int main() {
  // The modem gets exactly the root that signs the current workers.dev chain.
  CHECK(std::strcmp(tls_ca::kModemCaPem, tls_ca::kGtsRootR4) == 0);
  CHECK(validPem(tls_ca::kModemCaPem, 1));
  CHECK(validPem(tls_ca::kGtsRootR4, 1));
  CHECK(validPem(tls_ca::kGtsRootR1, 1));
  CHECK(validPem(tls_ca::kIsrgRootX1, 1));
  CHECK(validPem(tls_ca::kIsrgRootX2, 1));

  // WiFi trusts all four; the modem root must be part of that bundle too.
  CHECK(validPem(tls_ca::kWifiCaBundlePem, 4));
  CHECK(std::strstr(tls_ca::kWifiCaBundlePem, tls_ca::kGtsRootR4) != nullptr);
  CHECK(std::strstr(tls_ca::kWifiCaBundlePem, tls_ca::kGtsRootR1) != nullptr);
  CHECK(std::strstr(tls_ca::kWifiCaBundlePem, tls_ca::kIsrgRootX1) != nullptr);
  CHECK(std::strstr(tls_ca::kWifiCaBundlePem, tls_ca::kIsrgRootX2) != nullptr);

  // SIMCom file-name limits: 1-53 bytes, ".pem" suffix.
  const size_t nameLen = std::strlen(tls_ca::kModemCaFile);
  CHECK(nameLen >= 6 && nameLen <= 53);
  CHECK(nameLen > 4 && std::strcmp(tls_ca::kModemCaFile + nameLen - 4, ".pem") == 0);

  // The modem accepts at most 10240 bytes in AT+CCERTDOWN.
  CHECK(std::strlen(tls_ca::kModemCaPem) <= 10240);

  return finish("test_tls_ca");
}
