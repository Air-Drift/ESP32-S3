#include "player.h"
#include "config.h"
#include "directory.h"
#include "spectrum.h"
#include <Audio.h>
#include <WiFi.h>
#include <Preferences.h>
#ifdef ES8311_ADDR
#include "boards/es8311.h"
#endif

static Audio             audio;
static SemaphoreHandle_t lock;       // held while audio.loop() runs, and around connect/stop
static SemaphoreHandle_t titleLock;  // the stream title is written on the audio task
static Preferences       prefs;
static Station           cur;
static int               curIndex = -1;
static String            streamTitle, lastErr;
static uint32_t          bitrate = 0;
static bool              isPaused = false, wantPlaying = false;
static volatile bool     isConnecting = false;
static Station           pendingSt;             // a play request waiting for the audio task
static int               pendingIdx = -1;
static volatile bool     pendingSet = false;
static volatile bool     wantStop = false;       // stop, carried out by the audio task
static volatile bool     justConnected = false;  // a stream opened; the main loop notes it
static SemaphoreHandle_t pendLock;               // guards pendingSt between the two tasks
static bool              pendingToggle = false, volDirty = false;
static String            codecCache;
static unsigned long     pendingAt = 0, connectAt = 0;
static volatile bool     eofFlag = false;
// A stream that played and dropped is brought back: tries further and further
// apart, for up to RECOVER_FOR, as a busy server (a full listener slot, a
// moment of overload) often turns the first ones away. A station that never
// started is not retried: that one is the listener's to judge.
static const unsigned long RECOVER_FOR = 10UL * 60 * 1000;
static const unsigned long STEADY_AFTER = 60000;   // this long playing again and a drop is a new one
static volatile bool     recovering = false;     // read by the audio task when a connect fails
static unsigned long     dropAt = 0;
static unsigned long     retryFrom = 0, retryWait = 0;   // the next try, none while retryWait is 0
static volatile bool     openFailed = false;     // a retry's connect failed; the main loop schedules the next
static int               retries = 0;
// Every play, stop and give-up moves this on. An open can take many seconds,
// and one that ends after the listener has moved on must change nothing. It
// moves, and an open's result is judged by it, under pendLock, together with
// wantPlaying and isConnecting.
static volatile uint32_t wanted = 0;
static uint32_t          pendingFor = 0;         // the value the waiting request belongs to
static volatile uint32_t connectedFor = 0;       // the value the last opened stream belongs to
static volatile bool     hasPlayed = false;      // this stream has given sound
static volatile bool     opening = false;        // the audio task is inside connectNow
static int               vol = DEFAULT_VOLUME;
static bool              debug = false;   // print the decoder's own info lines

#define LOCK()   xSemaphoreTakeRecursive(lock, portMAX_DELAY)
#define UNLOCK() xSemaphoreGiveRecursive(lock)

// Events arrive on the task that calls audio.loop(), so share them under the lock.
// The stream has started, unless this is news of the one before it.
static void started() { if (!retryWait && !pendingSet) isConnecting = false; }

static bool discarding = false;   // the news still queued is of a station that is over; audio task only

static void setTitle(const char* t) {
  xSemaphoreTake(titleLock, portMAX_DELAY); streamTitle = t; xSemaphoreGive(titleLock);
}

static void setError(const char* e) {
  xSemaphoreTake(pendLock, portMAX_DELAY); lastErr = e; xSemaphoreGive(pendLock);
}

static void onAudio(Audio::msg_t m) {
  if ((discarding || pendingSet) && m.e != Audio::evt_log) return;
  switch (m.e) {
    case Audio::evt_streamtitle:
      setTitle(m.msg ? m.msg : "");
      started();
      Serial.printf("[now] %s\n", m.msg ? m.msg : "");
      break;
    case Audio::evt_name:
      if (m.msg && *m.msg && cur.name.isEmpty()) cur.name = m.msg;
      break;
    case Audio::evt_bitrate:
      bitrate = m.msg ? strtoul(m.msg, nullptr, 10) / 1000 : 0;
      started();
      break;
    case Audio::evt_eof:
      // The library closes a stream before it reports its end; if one is
      // running, this is the late report of the station before it.
      if (!audio.isRunning() && !pendingSet) eofFlag = true;
      break;
    case Audio::evt_log:
      Serial.printf("[audio] %s\n", m.msg ? m.msg : "");
      break;
    case Audio::evt_info:
      if (m.msg && strstr(m.msg, "stream ready")) started();
      if (debug) Serial.printf("[info] %s\n", m.msg ? m.msg : "");
      break;
    case Audio::evt_lasthost:
    case Audio::evt_icyurl:
    case Audio::evt_icydescription:
    default:
      break;
  }
}

// A station that sends in bursts, or no faster than it plays, keeps the buffer
// at the decoder's minimum and stutters at every gap. So once a stream has run
// dry, the sound waits until some seconds are in hand, more each time it
// happens again. A station that never runs dry starts as fast as ever.
//
// The wait is on the library's decoding task, inside its locks, while the audio
// task goes on filling the buffer. Whatever needs those locks must end it well
// within the library's own timeouts (300 ms for a pause, 1 s for a stop).
static const uint8_t     HOLD_SECONDS[] = {4, 8, 12};
static const unsigned long DRY_AFTER = 120;       // ms without sound; the I2S buffers hold about 90
static volatile bool     holdOff = true;          // no waiting: nothing is playing, or it is being closed
static volatile bool     gapExpected = true;      // the next gap is a start or a pause, not a dry stream
static volatile uint8_t  holdLevel = 0;           // how often this stream has run dry
static volatile unsigned long aliveAt = 0;        // sound last handed over, or being waited for
static volatile uint32_t heldMs = 0, heldBytes = 0;   // the last wait, for the main loop to print

// The library's own "stop decoding, I am closing this" flag, which it raises
// before it waits for the decoding task. It is private and there is no getter;
// an explicit instantiation may name it, and stops compiling if it goes.
static bool Audio::* libraryStopping();
template <bool Audio::* M> struct Peek { friend bool Audio::* libraryStopping() { return M; } };
template struct Peek<&Audio::m_f_lockInBuffer>;
// And the call that hands out its queued news, private too.
using NewsCall = bool (Audio::*)();
static NewsCall libraryNews();
template <NewsCall M> struct PeekNews { friend NewsCall libraryNews() { return M; } };
template struct PeekNews<&Audio::get_info>;

void player::beforeSound() {
  static unsigned long last = 0;
  static uint32_t left = 0;     // bytes in hand when sound was last handed over
  unsigned long now = millis();
  // A gap with plenty in hand is some other hiccup, and waiting would only
  // lengthen it. The decoder stops at its largest block: 16 to 18 KB, or
  // 64 KB for the codecs with big frames.
  int codec = audio.getCodec();
  bool big = codec >= 5 && codec <= 7;   // FLAC, Opus, Vorbis: the library keeps the names private
  bool dry = !gapExpected && !holdOff && now - last > DRY_AFTER && left < (big ? 70000 : 22000);
  gapExpected = false;
  if (dry) {
    uint32_t rate = audio.getBitRate() / 8;
    if (rate < 2000 || rate > 200000) rate = 16000;
    uint32_t seconds = HOLD_SECONDS[min((int)holdLevel, (int)sizeof(HOLD_SECONDS) - 1)];
    if (holdLevel < sizeof(HOLD_SECONDS)) holdLevel = holdLevel + 1;
    uint32_t want = min(audio.inBufferFilled() + seconds * rate, audio.getInBufferSize() / 4 * 3);
    unsigned long most = seconds * 1500 + 1000;   // a stream slower than it plays never gets there
    while (audio.inBufferFilled() < want && millis() - now < most) {
      if (holdOff || gapExpected || wantStop || pendingSet || !audio.isRunning()) break;
      if (audio.*libraryStopping()) break;        // the library is closing the stream itself, and waits for this task
      aliveAt = millis();
      vTaskDelay(pdMS_TO_TICKS(10));
    }
    heldBytes = audio.inBufferFilled(); heldMs = millis() - now;
  }
  last = millis();
  aliveAt = last;
  if (!holdOff) hasPlayed = true;
  left = audio.inBufferFilled();
}

static void connectNow();

// Everything that talks to the stream runs here: opening one takes DNS, a
// TCP (often TLS) handshake and the headers, seconds in which the main loop
// must keep drawing and answering taps.
static void audioTask(void*) {
  for (;;) {
    if (wantStop) {
      wantStop = false; holdOff = true;
      LOCK(); audio.stopSong(); UNLOCK();
    }
    if (pendingSet && millis() - pendingAt >= 120) connectNow();
    LOCK();
    audio.loop();
    UNLOCK();
    vTaskDelay(1);
  }
}

// The play report goes to Radio Browser: its own short-lived task, so neither
// the decoder nor the screen waits for it. Its stack in PSRAM, as the drift and
// cover tasks: 12 KB of internal RAM taken and given back at every station
// start broke the heap up.
static volatile bool reporting = false;   // one report at a time: quick drifts must not pile them up
static TaskHandle_t reportHandle = nullptr;   // the last one, finished or not; player::loop deletes it
static void reportTask(void* p) {
  String* id = (String*)p;
  directory::reportPlay(*id);
  delete id;
  reporting = false;
  vTaskSuspend(nullptr);   // a stack made WithCaps is freed from outside
}

static void remember() {
  prefs.putString("id", cur.id);
  prefs.putString("name", cur.name);
  prefs.putString("url", cur.url);
  prefs.putString("codec", cur.codec);
  prefs.putString("country", cur.country);
  prefs.putString("icon", cur.icon);
  prefs.putUShort("bitrate", cur.bitrate);
}

void player::forgetState() { prefs.clear(); }

void player::begin() {
  lock = xSemaphoreCreateRecursiveMutex();
  titleLock = xSemaphoreCreateMutex();
  pendLock = xSemaphoreCreateMutex();
  prefs.begin("airdrift", false);
  vol = prefs.getInt("vol", DEFAULT_VOLUME);
  Audio::audio_info_callback = onAudio;
#ifdef ES8311_ADDR
  // Waveshare 1.85C: codec first, then the amplifier, and a fixed 48 kHz so
  // the codec's clock setup holds for every stream.
  bool codec = es8311Init(ES8311_ADDR);
  if (codec) {
    Serial.println("[player] ES8311 codec up (1.85C)");
  } else {
    Serial.println("[player] no ES8311: plain PCM5101 board (1.85)");
  }
#endif
#if PIN_PA_EN >= 0
  pinMode(PIN_PA_EN, OUTPUT);
  digitalWrite(PIN_PA_EN, HIGH);
#endif
#ifdef PIN_DAC_SEL
  // The knob's DAC is wired to both of its chips through a CH445P switch:
  // its IN pin connects the PCM5100A to the S3's I2S lines (S2) or the second
  // ESP32's (S1). GPIO 0 is a strapping pin with a pull-up, so driving it
  // once booted is safe.
  pinMode(PIN_DAC_SEL, OUTPUT);
  digitalWrite(PIN_DAC_SEL, DAC_SEL_S3);
#endif
  audio.setPinout(PIN_I2S_BCLK, PIN_I2S_LRC, PIN_I2S_DOUT, PIN_I2S_MCLK >= 0 ? PIN_I2S_MCLK : I2S_GPIO_UNUSED);
  // The codec follows the master clock at any rate, so streams play at their
  // own rate: the library's resampler falls behind real time (`resample on`
  // to try it).
  // Ask for streams as the library's 4.0.1 did, and radios up to 0.5.2 with it:
  // as a browser, and without checking certificates. Many small stations have
  // one that is expired or their own, and this is public radio.
  audio.setRequestPolicy(Audio::POLICY_V4_0_1);
  audio.setVolume(vol);
  audio.setConnectionTimeout(6000, 12000);
  // Core 1 does audio; WiFi, the web page and the console share core 0.
  xTaskCreatePinnedToCore(audioTask, "audio", 8192, nullptr, 2, nullptr, 1);
  Serial.printf("[player] I2S on BCLK %d, LRC %d, DOUT %d; volume %d\n", PIN_I2S_BCLK, PIN_I2S_LRC, PIN_I2S_DOUT, vol);
}

// Nothing is wanted any more, and whatever is still opening is nobody's.
static void wantNothing() {
  xSemaphoreTake(pendLock, portMAX_DELAY);
  wantPlaying = false; isConnecting = false; pendingSet = false;
  recovering = false; retryWait = 0;
  wanted = wanted + 1;
  xSemaphoreGive(pendLock);
}

// Hands a station to the audio task, which opens it.
static void request(const Station& s, int index) {
  cur = s; curIndex = index;
  setTitle(""); bitrate = 0;
  xSemaphoreTake(pendLock, portMAX_DELAY);
  lastErr = "";
  isPaused = false; eofFlag = false; openFailed = false;
  wantPlaying = true; isConnecting = true;
  pendingSt = s; pendingIdx = index;
  wanted = wanted + 1; pendingFor = wanted;
  pendingAt = millis(); pendingSet = true;
  xSemaphoreGive(pendLock);
}

// A play request: noted at once so the screen and the page can show
// "connecting", and carried out by the audio task, so the connect (which
// can take seconds) blocks nobody who is drawing.
bool player::play(const Station& s, int index) {
  if (!pendLock) return false;   // not begun yet: the charge screen
  if (s.url.isEmpty()) { setError("station has no stream"); return false; }
  wantNothing();   // whatever was opening or being brought back is over
  retries = 0;
  request(s, index);
  return true;
}

// On the audio task.
static void connectNow() {
  xSemaphoreTake(pendLock, portMAX_DELAY);
  Station s = pendingSt;
  uint32_t mine = pendingFor;
  if (recovering && millis() - dropAt >= RECOVER_FOR) {   // asked for in time, but its turn came too late
    openFailed = true; pendingSet = false;                // the main loop gives up
    xSemaphoreGive(pendLock);
    return;
  }
  connectAt = millis();   // the connect itself can take a while: time it from here
  opening = true;         // both before pendingSet goes: the main loop times by them once it has
  pendingSet = false;
  xSemaphoreGive(pendLock);
  LOCK();
  holdOff = true;
  audio.stopSong();
  discarding = true; (audio.*libraryNews())(); discarding = false;   // the library's queue outlives the stream
  setTitle(""); bitrate = 0;
  eofFlag = false; hasPlayed = false;   // those were the last stream's
  Serial.printf("[player] %s  (%s %s %u kbps)\n", s.name.c_str(), s.country.c_str(), s.codec.c_str(), s.bitrate);
  Serial.printf("[player] %s\n", s.url.c_str());
  bool ok = audio.connecttohost(s.url.c_str());
  // Judged and noted in one piece: a stop or another station asked for while
  // it was opening makes it nobody's.
  xSemaphoreTake(pendLock, portMAX_DELAY);
  bool stale = mine != wanted;
  if (!stale) {
    connectAt = millis();
    if (ok) {
      holdLevel = 0; gapExpected = true; holdOff = false;
      connectedFor = mine; justConnected = true;
    } else if (recovering) {
      openFailed = true;   // the main loop waits and tries again
    } else {
      wantPlaying = false; isConnecting = false;
      lastErr = "Couldn't open this station";
    }
  }
  xSemaphoreGive(pendLock);
  if (ok && stale) audio.stopSong();
  UNLOCK();
  if (!ok && !stale) Serial.println("[player] could not open it");
  opening = false;
}

bool player::playIndex(int i) {
  if (!pendLock) return false;
  if (i < 0 || i >= (int)directory::stations.size()) { setError("no such station number"); return false; }
  return play(directory::stations[i], i);
}

void player::stop() {
  if (!pendLock) return;
  wantNothing();
  wantStop = true;                       // the audio task stops it; never wait behind a connect here
  isPaused = false; setTitle("");
  Serial.println("[player] stopped");
}

// Pause and volume are noted at once and applied on the next loop, so a tap
// or a click never waits behind the decoder's network reads.
void player::togglePause() {
  if (retryWait) { retryWait = 1; return; }   // waiting to try again: a tap tries now
  if (wantPlaying || isPaused) {
    if (isConnecting || pendingSet || opening) return;
    gapExpected = true; isPaused = !isPaused; pendingToggle = !pendingToggle;
  }
  else if (!cur.url.isEmpty()) play(cur, curIndex);
}

void player::next() {
  int n = directory::stations.size();
  if (!n) return;
  playIndex(curIndex < 0 ? 0 : (curIndex + 1) % n);
}

void player::prev() {
  int n = directory::stations.size();
  if (!n) return;
  playIndex(curIndex <= 0 ? n - 1 : curIndex - 1);
}

void player::setVolume(int v) {
  vol = constrain(v, 0, 21);
  volDirty = true;
}

int  player::volume()       { return vol; }
bool player::running()      { return (wantPlaying && !isConnecting) || isPaused; }
bool player::paused()       { return isPaused; }
bool player::connecting()   { return isConnecting; }
bool player::comingBack()   { return recovering; }
const Station& player::current() { return cur; }
int  player::currentIndex() { return curIndex; }
String player::title()      { if (!titleLock) return String(); xSemaphoreTake(titleLock, portMAX_DELAY); String t = streamTitle; xSemaphoreGive(titleLock); return t; }
String player::lastError() {
  if (!pendLock) return lastErr;   // the charge screen: the player has not begun
  xSemaphoreTake(pendLock, portMAX_DELAY); String e = lastErr; xSemaphoreGive(pendLock); return e;
}
uint32_t player::buffered()  { return audio.inBufferFilled(); }
uint32_t player::bufferSize(){ return audio.getInBufferSize(); }
uint32_t player::sampleRate(){ return audio.getSampleRate(); }
void player::setDebug(bool on) { debug = on; }
static int decodeCoreId = 0;
int  player::decodeCore() { return decodeCoreId; }
void player::setDecodeCore(int core) {
  decodeCoreId = core;
  gapExpected = true;
  LOCK(); audio.setAudioTaskCore(core); UNLOCK();
  Serial.printf("[player] decoding on core %d\n", core);
}
void player::setResample(bool on) {
  LOCK(); audio.setOutputSampleRate(on ? Audio::SR_48000 : Audio::SR_ORIGIN); UNLOCK();  // reconfigures I2S: keep the lock
  Serial.printf("[player] output %s\n", on ? "resampled to 48 kHz" : "at the stream's own rate");
}

String player::codec()      { return codecCache; }

static void refreshCodec() {
  String c = audio.isRunning() ? audio.getCodecname() : cur.codec;
  uint32_t br = bitrate ? bitrate : audio.getBitRate() / 1000;
  if (!br) br = cur.bitrate;
  codecCache = c.isEmpty() ? String() : (br ? c + " " + br + " kbps" : c);
}

void player::resumeLast() {
  if (!prefs.isKey("url")) return;
  Station s;
  s.id = prefs.getString("id", ""); s.name = prefs.getString("name", ""); s.url = prefs.getString("url", "");
  s.codec = prefs.getString("codec", ""); s.country = prefs.getString("country", ""); s.icon = prefs.getString("icon", "");
  s.bitrate = prefs.getUShort("bitrate", 0);
  if (s.url.length()) play(s);
}

static void giveUp(const char* why) {
  wantNothing();
  setError(why);
  wantStop = true;   // the audio task stops it
  Serial.printf("[player] %s; stopped\n", why);
}

// A failure while a dropped stream is being brought back: another try,
// later, until RECOVER_FOR has passed since the drop.
static void retryLater(const char* why) {
  if (!wantPlaying || cur.url.isEmpty()) return;
  unsigned long now = millis();
  if (!recovering) { recovering = true; dropAt = now; retries = 0; }
  static const uint8_t waits[] = {4, 10, 20, 30, 60};   // seconds; the last one repeats
  unsigned long wait = waits[min(retries, (int)sizeof(waits) - 1)] * 1000UL;
  if (now - dropAt + wait >= RECOVER_FOR) {   // no try is asked for after the deadline
    Serial.printf("[player] %s; giving up after %lu min\n", why, RECOVER_FOR / 60000);
    giveUp(why);
    return;
  }
  retryWait = wait;
  retryFrom = now;
  retries++;
  isConnecting = true;   // the screen and the page show it coming back
  wantStop = true;       // whatever is left of the old stream lets go of its slot meanwhile
  Serial.printf("[player] %s; trying again in %lu s (try %d)\n", why, retryWait / 1000, retries);
}

static void watchdog() {
  // Paused, nothing is brought back: that would start the sound again. The
  // flag waits for the listener.
  if (eofFlag && !isPaused && !pendingSet && !opening) {
    eofFlag = false;
    if (hasPlayed || recovering) retryLater("stream ended");
    else if (wantPlaying) giveUp("The station stopped");
  }
  if (openFailed) { openFailed = false; retryLater("Couldn't open this station"); }
  // Without WiFi a try is wasted; the moment it is back is the time for one.
  static bool offline = false;
  if (!retryWait) offline = false;
  else {
    if (millis() - dropAt >= RECOVER_FOR) giveUp("The station stopped");
    else if (WiFi.status() != WL_CONNECTED) offline = true;
    else if (offline || millis() - retryFrom >= retryWait) {
      offline = false; retryWait = 0;
      Serial.printf("[player] reconnecting (try %d)\n", retries);
      request(cur, curIndex);
    }
  }
  // Playing steadily again: the drop is over, and the next one starts afresh.
  static unsigned long steadyFrom = 0;
  bool sounding = wantPlaying && !isPaused && !isConnecting && !pendingSet && !opening && !retryWait &&
                  hasPlayed && millis() - aliveAt < 2000;
  if (!recovering || !sounding) steadyFrom = millis();
  else if (millis() - steadyFrom > STEADY_AFTER) {
    recovering = false; retries = 0;
    Serial.println("[player] stream back");
  }
}

namespace player {
void loop() {
  if (pendingToggle) {
    pendingToggle = false;
    gapExpected = true;
    bool done = audio.pauseResume();   // a flag in the library; safe from here, as its examples do
    if (!isPaused) {
      aliveAt = millis();         // the silence of the pause is not a dropped stream
      if (!done) eofFlag = true;  // but the stream ended during it: bring it back now
    }
    Serial.println(isPaused ? "[player] paused" : "[player] playing");
  }
  if (volDirty) {
    volDirty = false;
    audio.setVolume(vol);
    prefs.putInt("vol", vol);
  }
  if (heldMs) { Serial.printf("[player] ran dry: waited %lu ms, %lu KB in hand\n", (unsigned long)heldMs, (unsigned long)heldBytes / 1024); heldMs = 0; }
  static unsigned long codecAt = 0;
  if (millis() - codecAt > 500) { codecAt = millis(); refreshCodec(); }
  if (!reporting && reportHandle) { vTaskDeleteWithCaps(reportHandle); reportHandle = nullptr; }
  if (justConnected) {
    justConnected = false;
    bool fresh = connectedFor == wanted && !recovering;   // coming back, it is remembered and reported already
    if (fresh) remember();
    if (fresh && !reporting) {
      if (reportHandle) { vTaskDeleteWithCaps(reportHandle); reportHandle = nullptr; }   // finished during remember(): deleted now, not overwritten
      reporting = true;
      String* id = new String(cur.id);
      // In PSRAM where the board has it; a board without keeps internal RAM.
      uint32_t caps = psramFound() ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
      if (xTaskCreatePinnedToCoreWithCaps(reportTask, "report", 12288, id, 1, &reportHandle, tskNO_AFFINITY, caps) != pdPASS) { delete id; reporting = false; reportHandle = nullptr; }
    }
  }
  if (isConnecting && !pendingSet && !retryWait && !openFailed && millis() - connectAt > 1500) {
    bool running = audio.isRunning() && audio.inBufferFilled() > 4096;
    if (running) isConnecting = false;
    else if (millis() - connectAt > 15000) {
      // Bringing one back, an open still under way is waited for: a second
      // behind it would only take its late result for its own.
      if (!recovering) giveUp("This station isn't answering");
      else if (!opening) retryLater("This station isn't answering");
    }
  }
  // Connected is not the same as playing: a station can open and then send
  // nothing the decoder can use, or stop sending. Silence from the start is
  // a station that does not work; silence later is a drop, retried as one.
  if (wantPlaying && !isConnecting && !isPaused && !pendingSet && !opening && !retryWait && !eofFlag && millis() - connectAt > 9000) {
    unsigned long heard = aliveAt;
    if (!hasPlayed) { if (recovering) retryLater("No sound from this station"); else giveUp("No sound from this station"); }
    else if (millis() - heard > 8000) { Serial.println("[player] no sound for 8 s"); eofFlag = true; }
  }
  watchdog();
}
}
