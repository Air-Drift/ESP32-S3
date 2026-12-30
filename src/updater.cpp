#include "updater.h"
#include "config.h"
#include "player.h"
#include "display.h"
#include "net.h"
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <atomic>

static volatile bool wantInstall = false, busy = false;
static bool   installFailed = false;
static String offer;                          // main loop only

#if HAS_DISPLAY
// The daily look, on its own short-lived task with its stack in PSRAM, as the
// drift's: the answer can take seconds, and the screen must not wait for it.
static const unsigned long FIRST_LOOK = 60000, EVERY_DAY = 24UL * 3600 * 1000, AFTER_FAILURE = 3600UL * 1000;
static TaskHandle_t  lookHandle = nullptr;
static std::atomic<bool> looking{false};
static bool          dismissed = false;       // Later was tapped during a look: its answer is not offered
static bool          lookOk = false;          // the task's until looking is false, then the loop's
static String        lookFound;

static void lookTask(void*) {
  { String err; lookOk = updater::latest(lookFound, err); }   // gone before the end: a deleted task frees nothing
  looking = false;
  vTaskSuspend(nullptr);   // a stack made WithCaps is freed from outside
}

static void look() {
  static unsigned long from = 0, wait = FIRST_LOOK;
  static bool online = false;
  if (looking) return;
  if (lookHandle) {
    if (eTaskGetState(lookHandle) != eSuspended) return;   // done, but still on its way out
    vTaskDeleteWithCaps(lookHandle); lookHandle = nullptr;
    from = millis(); wait = lookOk ? EVERY_DAY : AFTER_FAILURE;
    if (lookOk) {
      installFailed = false;             // an old failure says nothing about this answer
      offer = updater::newer(lookFound) && !dismissed ? lookFound : String();
      Serial.printf("[update] newest release %s%s\n", lookFound.c_str(), offer.length() ? ": offered on the screen" : dismissed ? ", not now" : ", nothing to offer");
    }
    dismissed = false;
  }
  if (!net::connected() || net::portalOpen()) return;
  if (!online) { online = true; from = millis(); }   // the first minute is the station's
  if (millis() - from < wait) return;
  looking = true;
  if (xTaskCreatePinnedToCoreWithCaps(lookTask, "look", 12288, nullptr, 1, &lookHandle, tskNO_AFFINITY, MALLOC_CAP_SPIRAM) != pdPASS) {
    looking = false; lookHandle = nullptr; from = millis(); wait = AFTER_FAILURE;
  }
}
#endif

const String& updater::offered() { return offer; }
void updater::later() {
  offer = ""; installFailed = false;
#if HAS_DISPLAY
  dismissed = lookHandle != nullptr;
#endif
}
bool updater::failed() { return installFailed; }

bool updater::latest(String& version, String& error) {
  version = ""; error = "";
  if (!net::connected()) { error = "no WiFi"; return false; }
  WiFiClientSecure client; client.setInsecure();   // public release files; no CA bundle to keep current
  HTTPClient http;
  http.setUserAgent(AD_USER_AGENT);
  http.setTimeout(15000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, String(UPDATE_BASE) + "version.txt")) { error = "bad url"; return false; }
  int code = http.GET();
  if (code != 200) { error = code > 0 ? "HTTP " + String(code) : http.errorToString(code); http.end(); return false; }
  // A few bytes, read against the clock: getString() waits for as long as a
  // stalled server keeps the line open, and an install waits behind this.
  int size = http.getSize();
  if (size > 0 && size <= 40) {
    char text[41]; int got = 0;
    unsigned long t0 = millis();
    while (got < size && millis() - t0 < 10000) {
      int n = client.available() ? client.read((uint8_t*)text + got, size - got) : 0;
      if (n > 0) got += n; else delay(5);
    }
    text[got] = 0;
    if (got == size) version = text;
  }
  version.trim();
  http.end();
  if (version.isEmpty() || version.length() > 20) { error = "no version in the answer"; version = ""; return false; }
  return true;
}

// "0.3.10" is newer than "0.3.9": compare number by number.
bool updater::newer(const String& v) {
  int a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
  sscanf(v.c_str(), "%d.%d.%d", &a[0], &a[1], &a[2]);
  sscanf(AD_VERSION, "%d.%d.%d", &b[0], &b[1], &b[2]);
  for (int i = 0; i < 3; i++) if (a[i] != b[i]) return a[i] > b[i];
  return false;
}

void updater::install() { wantInstall = true; }
bool updater::installing() { return busy; }

void updater::loop() {
#if HAS_DISPLAY
  if (!wantInstall) look();
  if (looking) return;                 // one download at a time
#endif
  if (!wantInstall || busy) return;
  wantInstall = false; busy = true; installFailed = false;
  String url = String(UPDATE_BASE) + "airdrift-" AD_ENV ".bin";
  Serial.printf("[update] fetching %s\n", url.c_str());
  player::stop();                      // the decoder's CPU and RAM go to the download
  display::busy("Updating firmware");
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  http.setUserAgent(AD_USER_AGENT);
  http.setTimeout(30000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.begin(client, url);
  httpUpdate.rebootOnUpdate(false);
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);   // it resets the client's own setting; the release file is behind a redirect
  httpUpdate.onProgress([](int done, int total) {
    static int shown = -1;
    int pct = total > 0 ? done * 100 / total : 0;
    if (pct / 5 != shown / 5) { shown = pct; display::busy("Updating firmware " + String(pct) + "%"); }
  });
  t_httpUpdate_return r = httpUpdate.update(http, AD_VERSION);
  if (r == HTTP_UPDATE_OK) {
    Serial.println("[update] installed; restarting");
    display::busy("Restarting");
    delay(300);
    ESP.restart();
  }
  Serial.printf("[update] failed: %s\n", httpUpdate.getLastErrorString().c_str());
  installFailed = true;
  display::busy("");
  busy = false;
}
