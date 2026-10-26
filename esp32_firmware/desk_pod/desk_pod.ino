/*
  Desk Pod - desk assistant firmware
  ESP32-WROOM-32 + 2.4" ILI9341 SPI TFT + rotary encoder + MAX98357A speaker.

  - Animated card UI (gfx.h): flicker-free strip renderer, icons, rings, themed particle backgrounds.
  - Joins your Wi-Fi (defaults below). If it can't, a Wi-Fi setup screen lets you scan for networks,
    type the name/password with an on-screen keyboard, or continue in Offline mode.
  - Finds the Windows PC agent automatically and runs your Websites / Apps / Shortcuts.
  - Speaks (SAM text-to-speech) and plays synthesized sound effects through the MAX98357A.
  - Status & clock (NTP time + PC CPU / RAM / battery), focus timer, "what time is it", 7 themes.

  The ESP32 has no microphone, so voice is output only. It only ever sends an action ID plus
  the bearer token to the PC; what the PC does is decided by the agent's validated config.

  Libraries: Adafruit GFX, Adafruit ILI9341, ArduinoJson 7, ESP8266Audio, ESP8266SAM.
  Board: "ESP32 Dev Module", Tools > Partition Scheme: "Huge APP (3MB No OTA/1MB SPIFFS)".
*/
#include <WiFi.h>
#include <WiFiUdp.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <time.h>
#include <sys/time.h>
#include <math.h>
#include <SPI.h>
#include <Adafruit_ILI9341.h>
#include "mbedtls/md.h"
#include "AudioOutputI2S.h"
#include "ESP8266SAM.h"
#include "AudioFileSourceBuffer.h"   // on-device music (music.ino)
#include "AudioGeneratorMP3.h"
#include <TJpg_Decoder.h>   // decodes the mirrored video frames (cast.ino)
#include "gfx.h"
#include "logo.h"   // the Desk Pod logo bitmaps

// ============================== USER CONFIG ==============================
const char*    WIFI_SSID      = "";             // default Wi-Fi name (used until you save another); "" = ask on first start
const char*    WIFI_PASSWORD  = "";             // default Wi-Fi password
const char*    AGENT_HOST     = "";             // "" = auto-discover the PC; or e.g. "192.168.1.50"
const uint16_t AGENT_PORT     = 8765;
const uint16_t DISCOVERY_PORT = 8766;
const char*    DEFAULT_TOKEN  = "";             // "" = pair with the PC app on first start (see pairing.ino); or a fixed token for development
char           apiToken[72]   = "";             // the PC token actually in use: from flash, or learned while pairing
#define API_TOKEN apiToken
volatile bool  pairRequested  = false;          // set when the Desk Pod has no (or a rejected) token
volatile int   authFails      = 0;
bool           pairSkipped    = false;          // the owner chose offline use at the pairing screen
const char*    DEFAULT_TZ_HOURS = "5.5";        // UTC offset in hours; editable in Settings > Zone

const bool     ENC_INVERT     = false;          // set true if turning clockwise goes the wrong way
const uint32_t LONG_PRESS_MS  = 800;
const uint32_t CONNECT_TIMEOUT_MS = 20000;
const uint32_t AUTO_OFFLINE_MS    = 30000;      // idle time on the Wi-Fi setup screen before Offline mode
const uint32_t TFT_SPI_HZ     = 40000000;       // lower to 27000000 if the picture shows noise/glitches
// ========================================================================

// Pins
#define PIN_TFT_CS   21
#define PIN_TFT_DC   25
#define PIN_TFT_RST  22
// SCK=18, MOSI=23, MISO=19 are the default VSPI pins.
#define PIN_ENC_CLK  16
#define PIN_ENC_DT    4
#define PIN_ENC_SW   17
// MAX98357A I2S amplifier (SD -> 3.3V, GAIN unconnected, VIN -> 5V)
#define PIN_I2S_DIN  13
#define PIN_I2S_BCLK 27
#define PIN_I2S_LRC  14

#define MAX_ACTIONS 24
#define MAX_SSID 32
#define MAX_PASS 63
#define MAX_HOST 39

#define SCR_W 320
#define SCR_H 240
#define STRIP_H 60    // the scene is drawn once per strip; taller strips barely help and fragment the heap
#define STRIPS (SCR_H / STRIP_H)

// ---------------------------------------------------------------- themes
struct Theme {
  const char* name;
  const char* title;     // top-bar text on the home screen
  uint16_t bg, fg, dim, accent, onAccent, selbg, key, ok, bad, warn;
  const GFXfont *fs, *fm, *fb, *fclock;   // small, medium, big, clock fonts
  uint8_t radius;        // corner radius of cards / buttons
  uint8_t pstyle;        // background particle style
  bool heart;
};

#define SANS  &FreeSans9pt7b, &FreeSansBold9pt7b, &FreeSansBold12pt7b, &FreeSansBold24pt7b
#define MONO  &FreeMono9pt7b, &FreeMonoBold9pt7b, &FreeMonoBold12pt7b, &FreeMonoBold24pt7b

const Theme THEMES[] = {
  {"Classic",    "DESK POD",  RGB(0, 0, 0),     RGB(255, 255, 255), RGB(130, 130, 130), RGB(40, 170, 255), RGB(0, 0, 0),
                 RGB(16, 16, 16),  RGB(32, 32, 32),  RGB(0, 255, 0),     RGB(255, 0, 0),    RGB(255, 165, 0), SANS, 14, 0, false},
  {"Cute Pink",  "DESK POD",  RGB(255, 238, 246), RGB(110, 30, 80), RGB(190, 120, 160), RGB(255, 100, 175), RGB(255, 255, 255),
                 RGB(255, 205, 228), RGB(255, 220, 236), RGB(30, 160, 110), RGB(225, 40, 80), RGB(235, 130, 30), SANS, 22, 1, true},
  {"Hacker Red", "ROOT@POD",  RGB(10, 0, 0),    RGB(255, 60, 60),   RGB(140, 30, 30),   RGB(255, 30, 30),  RGB(0, 0, 0),
                 RGB(60, 0, 0),    RGB(35, 0, 0),    RGB(0, 255, 80),    RGB(255, 255, 0),  RGB(255, 140, 0), MONO, 3, 2, false},
  {"Matrix",     "WAKE UP",   RGB(0, 8, 0),     RGB(60, 255, 100),  RGB(0, 120, 40),    RGB(0, 220, 70),   RGB(0, 0, 0),
                 RGB(0, 50, 12),   RGB(0, 32, 8),    RGB(190, 255, 190), RGB(255, 70, 70),  RGB(255, 210, 0), MONO, 3, 3, false},
  {"Cyberpunk",  "DESK//POD", RGB(10, 0, 25),   RGB(0, 255, 240),   RGB(130, 90, 170),  RGB(255, 0, 200),  RGB(0, 0, 0),
                 RGB(50, 0, 80),   RGB(32, 0, 52),   RGB(0, 255, 140),   RGB(255, 70, 70),  RGB(255, 225, 0), SANS, 6, 4, false},
  {"Ocean",      "DESK POD",  RGB(0, 16, 36),   RGB(225, 245, 255), RGB(100, 150, 185), RGB(0, 170, 225),  RGB(0, 16, 36),
                 RGB(0, 48, 86),   RGB(0, 34, 62),   RGB(80, 235, 170),  RGB(255, 90, 90),  RGB(255, 195, 60), SANS, 16, 5, false},
  {"Sunset",     "DESK POD",  RGB(28, 8, 22),   RGB(255, 238, 218), RGB(175, 115, 105), RGB(255, 125, 55), RGB(28, 8, 22),
                 RGB(75, 26, 38),  RGB(52, 18, 30),  RGB(140, 235, 120), RGB(255, 75, 95),  RGB(255, 210, 60), SANS, 14, 6, false},
};
#define THEME_COUNT ((int)(sizeof(THEMES) / sizeof(THEMES[0])))
int themeIdx = 0;
const Theme* T = &THEMES[0];

#define C_BG     (T->bg)
#define C_FG     (T->fg)
#define C_DIM    (T->dim)
#define C_ACCENT (T->accent)
#define C_ONACC  (T->onAccent)
#define C_SELBG  (T->selbg)
#define C_KEY    (T->key)
#define C_OK     (T->ok)
#define C_BAD    (T->bad)
#define C_WARN   (T->warn)

Adafruit_ILI9341 tft(PIN_TFT_CS, PIN_TFT_DC, PIN_TFT_RST);
Preferences prefs;
View* gv = nullptr;
uint32_t rowHash[SCR_H];

struct Action {
  char id[20];
  char name[28];
  char type[12];
  char icon[12];     // "auto", a built-in icon id, or "custom" (image uploaded in the web dashboard)
  char ih[10];       // content hash of the custom image, so a changed upload is noticed
  int8_t iconId;     // resolved built-in icon (cached: resolving it from the name is slow)
  bool iconReady;    // custom image is stored in flash
};

// Custom icons live in flash (LittleFS) and the most recently used few are cached in RAM.
#define ICON_PX 48
#define ICON_BYTES (ICON_PX * ICON_PX * 3)   // 48x48 RGB565 (4608 B) + 8-bit alpha (2304 B)
#define ICON_SLOTS 7
struct IconSlot { char id[20]; char ih[10]; uint16_t* px; uint8_t* al; uint32_t used; };
IconSlot iconSlots[ICON_SLOTS];
bool fsOk = false;

Action actions[MAX_ACTIONS];
int actionCount = 0;
int selected = 0;
int actionsRev = -1;          // change counter from the PC agent; the list is only rebuilt when it moves
uint32_t lastInputMs = 0;     // last encoder/button activity (live list polling waits for quiet)

enum Screen { SCREEN_SPLASH, SCREEN_CONNECTING, SCREEN_WIFI_SETUP, SCREEN_SCAN, SCREEN_WIFI_MENU, SCREEN_KEYBOARD,
              SCREEN_MENU, SCREEN_STATUS, SCREEN_TIMER, SCREEN_CLOCK,   // SCREEN_CLOCK = idle live clock
              SCREEN_CAST_MENU, SCREEN_CAST_VIDEO, SCREEN_CAST_MUSIC, SCREEN_PAIR };  // second screen / remote (cast.ino)
Screen screen = SCREEN_SPLASH;

// Built-in assistant entries, listed after your PC actions
enum Builtin { BI_STATUS, BI_FOCUS, BI_TIME, BI_CAST, BI_SETTINGS, BI_COUNT };
const char* const BI_LABEL[BI_COUNT] = {"Status & clock", "Focus timer", "What time is it?", "Music & screen", "Settings"};
const char* const BI_TAG[BI_COUNT]   = {"PC", "TIMER", "SPEAK", "SCREEN", "SETUP"};
const int BI_ICON[BI_COUNT] = {IC_CLOCK, IC_TIMER, IC_SAY, IC_CAST, IC_GEAR};

// Settings (RAM copy; Wi-Fi values reach flash only on "Connect & save")
String cfgSsid, cfgPass, cfgHost, cfgTz;
String agentHost;             // resolved host in use
uint16_t agentPort = AGENT_PORT;
int soundLevel = 2;           // 0 off, 1 low, 2 med, 3 high
bool voiceOn = true;
bool animBg = false;          // moving background particles (Settings > Background); still by default
// Idle clock: after this long without any dial/button input the home screen turns into a big live clock.
const uint32_t IDLE_MS[6] = {0, 15000, 30000, 60000, 120000, 300000};
const char* const IDLE_NAMES[6] = {"Off", "15 s", "30 s", "1 min", "2 min", "5 min"};
int idleIdx = 2;              // saved in flash
int clockFace = 0;            // idle clock style: 0 digital (LED), 1 analog; saved in flash
bool entryFast = false;       // next screen change fades in quickly (used when waking from the clock)
bool offlineMode = false;
bool pcLinkOk = false;

String lastError = "";
bool fetchedOnce = false;
uint32_t lastFetchAttempt = 0;
uint32_t connectStart = 0, connectedAt = 0;

// ---- UI state
String toastMsg;
uint16_t toastCol = 0;
uint32_t toastStart = 0, toastDur = 0;
String busyMsg;
uint32_t screenStart = 0, splashT0 = 0;
Screen lastScreen = SCREEN_SPLASH;
uint8_t baseAlpha = 255;
Smooth sCard, sSel, sScroll, sRing[3];

// list rows (settings / wifi setup / scan)
struct Row { String label, value; bool action = false; int8_t bars = -1; bool lock = false; };
Row rows[24];
int rowCount = 0, rowSel = 0;

struct Particle { float x, y, vx, vy; uint8_t k, ch; };

// ---- background network worker (see the NETWORK section)
struct StageAction { char id[20]; char name[28]; char type[12]; char icon[12]; char ih[10]; };
struct NetState {
  bool listReady, listOk, listForced; int listRev, listCount; StageAction list[MAX_ACTIONS]; char listErr[56];
  bool statusReady, statusOk; int cpu, ram, battery; bool charging;
  bool execReady; int execCode; char execMsg[64]; char execName[28];
  bool infoReady, infoOk; char infoTitle[100]; int infoVolume; char infoSource[24]; int infoDelay; char infoPreset[12];
  bool infoVideo, infoAudio;                                                       // cast: what the PC can do
  bool cmdReady; int cmdCode, cmdVolume, cmdDelay; char cmdMsg[64], cmdTag[12], cmdSource[24], cmdPreset[12];
};
enum JobKind : uint8_t { J_LIST, J_STATUS, J_EXEC, J_INFO, J_CMD };
struct NetJob { JobKind kind; bool force; char id[20]; char name[28]; char path[40]; char body[72]; };
NetState ns;
SemaphoreHandle_t nsMux = nullptr;
QueueHandle_t netQueue = nullptr;
volatile bool jobListPending = false, jobStatusPending = false, jobExecPending = false, agentReset = false;
volatile bool jobInfoPending = false, jobCmdPending = false;
char agentHostSafe[40] = "";      // the PC's address as found by the worker, readable by the video/equalizer tasks (guarded by nsMux)
uint16_t agentPortSafe = AGENT_PORT;
volatile bool simDown = false;   // bench-test switch ('d' on USB serial): pretend the PC is unreachable
bool pcOnline = false, refreshRequested = false, greeted = false;
uint32_t nextListAt = 0, nextStatusAt = 0;   // declared up here so Arduino's auto-prototypes see it

// ---------------------------------------------------------------- audio: effects + speech
// One background task owns the I2S output, so the UI never blocks on audio.
#define AUDIO_RATE 22050   // SAM speech is fixed at 22.05 kHz, effects use the same rate
const float SND_GAIN[4] = {0.0f, 0.10f, 0.25f, 0.60f};
const char* const SND_NAMES[4] = {"Off", "Low", "Med", "High"};

struct Note { uint16_t freq; uint16_t ms; };           // freq 0 = silence
struct Sound { const Note* notes; uint8_t count; };
enum SoundId { SND_BOOT, SND_TICK, SND_CLICK, SND_KEY, SND_DEL, SND_OK, SND_ERR, SND_CONNECT, SND_ALARM, SND_COUNT };

const Note N_BOOT[]    = {{523, 90}, {659, 90}, {784, 90}, {1047, 160}};
const Note N_TICK[]    = {{2400, 6}};
const Note N_CLICK[]   = {{1500, 18}};
const Note N_KEY[]     = {{2000, 10}};
const Note N_DEL[]     = {{900, 16}};
const Note N_OK[]      = {{880, 70}, {1319, 130}};
const Note N_ERR[]     = {{300, 130}, {0, 30}, {220, 220}};
const Note N_CONNECT[] = {{660, 60}, {880, 60}, {1100, 60}, {1320, 120}};
const Note N_ALARM[]   = {{1047, 120}, {0, 70}, {1047, 120}, {0, 70}, {1047, 120}, {0, 70}, {1568, 350}};
#define SND_DEF(arr) {arr, (uint8_t)(sizeof(arr) / sizeof(arr[0]))}
const Sound SOUNDS[SND_COUNT] = {SND_DEF(N_BOOT), SND_DEF(N_TICK), SND_DEF(N_CLICK), SND_DEF(N_KEY), SND_DEF(N_DEL),
                                 SND_DEF(N_OK), SND_DEF(N_ERR), SND_DEF(N_CONNECT), SND_DEF(N_ALARM)};

enum AudioKind : uint8_t { AK_SOUND, AK_SPEECH };
struct AudioMsg { AudioKind kind; uint8_t id; char text[100]; };

// On-device music (music.ino): while it plays it owns the I2S output; UI blips and speech stay silent.
volatile bool musicActive = false;
volatile bool sfxYielded = false;     // the effects task has closed the output and will not touch it
int musVol = 70;                      // music volume 0-100, saved in flash
volatile uint8_t musBands[8];         // equalizer levels 0-255, measured on the samples being played

// Lets ESP8266SAM::Say() call begin() while the output is already open, so the amp stays locked
// on the I2S clock between sounds (closing it every time clips the first syllable).
class SafeOut : public AudioOutputI2S {
 public:
  bool begin() override { if (open_) return true; open_ = AudioOutputI2S::begin(); return open_; }
  bool stop() override { open_ = false; return AudioOutputI2S::stop(); }
  // SAM spins on ConsumeSample() with yield() when the DMA buffer is full. On this core that starves the
  // idle task and trips the task watchdog during long sentences, so sleep 1 tick whenever the buffer is full.
  bool ConsumeSample(int16_t sample[2]) override {
    bool ok = AudioOutputI2S::ConsumeSample(sample);
    if (!ok) vTaskDelay(1);
    else if (analyze_) feed(((int)sample[0] + sample[1]) >> 1);
    return ok;
  }
  bool SetRate(int hz) override { setupBands(hz); return AudioOutputI2S::SetRate(hz); }
  void analyze(bool on) { analyze_ = on; n_ = 0; for (int i = 0; i < 8; i++) { s1_[i] = s2_[i] = 0; musBands[i] = 0; } }

 private:
  // Goertzel filters at eight frequencies: a cheap spectrum for the equalizer (about 1% of one core at 44.1 kHz).
  static const int BLOCK = 512;
  bool open_ = false, analyze_ = false;
  float coef_[8] = {0}, s1_[8] = {0}, s2_[8] = {0};
  int n_ = 0;
  void setupBands(int hz) {
    static const float F[8] = {60, 150, 310, 620, 1200, 2500, 5000, 10000};
    for (int i = 0; i < 8; i++) coef_[i] = F[i] < hz * 0.45f ? 2.0f * cosf(2.0f * PI * F[i] / hz) : 0.0f;
    n_ = 0;
    for (int i = 0; i < 8; i++) s1_[i] = s2_[i] = 0;
  }
  void feed(int x) {
    float v = (float)x;
    for (int i = 0; i < 8; i++) {
      float s0 = v + coef_[i] * s1_[i] - s2_[i];
      s2_[i] = s1_[i];
      s1_[i] = s0;
    }
    if (++n_ < BLOCK) return;
    for (int i = 0; i < 8; i++) {
      float p = s1_[i] * s1_[i] + s2_[i] * s2_[i] - coef_[i] * s1_[i] * s2_[i];
      float a = coef_[i] == 0.0f ? 0.0f : sqrtf(max(p, 0.0f)) / (BLOCK / 2) / 32768.0f;   // 1.0 = full-scale sine
      float db = 20.0f * log10f(a + 1e-5f);
      float lvl = (db + 52.0f) * (255.0f / 46.0f) * (1.0f + i * 0.04f);                    // the highs are quieter: lift them a little
      musBands[i] = (uint8_t)constrain(lvl, 0.0f, 255.0f);
      s1_[i] = s2_[i] = 0;
    }
    n_ = 0;
  }
};

// Speech is louder than the effects: SAM is quiet and thin on a small speaker.
const float SPEECH_GAIN[4] = {0.0f, 0.30f, 0.60f, 1.00f};
const ESP8266SAM::SAMVoice VOICES[6] = {ESP8266SAM::VOICE_SAM, ESP8266SAM::VOICE_ELF, ESP8266SAM::VOICE_ROBOT,
                                        ESP8266SAM::VOICE_STUFFY, ESP8266SAM::VOICE_OLDLADY, ESP8266SAM::VOICE_ET};
const char* const VOICE_NAMES[6] = {"Sam", "Elf", "Robot", "Stuffy", "Old lady", "ET"};
const uint8_t SPEED_VALS[3] = {72, 90, 110};           // SAM: higher = slower, clearer
const char* const SPEED_NAMES[3] = {"Normal", "Slow", "Slower"};
int vType = 0, vSpeed = 1;                             // saved in flash

QueueHandle_t audioQueue = nullptr;
SafeOut* aout = nullptr;
ESP8266SAM* sam = nullptr;
volatile bool speaking = false;
bool audioOn = false;       // audio-task private: is the I2S channel open

void emitSample(int16_t s) {
  int16_t frame[2] = {s, s};
  while (!aout->ConsumeSample(frame)) vTaskDelay(1);   // DMA full: let the I2S drain
}

void emitTone(uint16_t freq, uint16_t ms) {
  static float phase = 0;
  int total = (AUDIO_RATE * ms) / 1000;
  int fade = (AUDIO_RATE * 3) / 1000;                  // 3 ms fade in/out avoids clicks
  float step = 2.0f * PI * freq / AUDIO_RATE;
  for (int i = 0; i < total; i++) {
    float env = min(1.0f, (float)min(i, total - i) / fade);
    emitSample(freq ? (int16_t)(sinf(phase) * 20000.0f * env) : 0);
    phase += step;
    if (phase > 2.0f * PI) phase -= 2.0f * PI;
  }
}

void audioOpen(int leadInMs) {
  if (audioOn) return;
  aout->SetRate(AUDIO_RATE);
  aout->SetChannels(1);
  aout->begin();
  audioOn = true;
  for (int i = 0; i < AUDIO_RATE * leadInMs / 1000; i++) emitSample(0);  // let the amp lock onto the clock
}

void audioClose() {
  if (!audioOn) return;
  aout->stop();
  audioOn = false;
}

void applyVoice() {
  sam->SetVoice(VOICES[constrain(vType, 0, 5)]);
  sam->SetSpeed(SPEED_VALS[constrain(vSpeed, 0, 2)]);  // after SetVoice, which sets its own speed
}

void audioTask(void*) {
  AudioMsg m;
  for (;;) {
    // After 1.5 s idle, close the output. While open it stays fed with silence (see tail below).
    bool got = xQueueReceive(audioQueue, &m, pdMS_TO_TICKS(1500)) == pdTRUE;
    if (musicActive) {                  // the music player owns the output: let go of it and drop pending blips
      while (xQueueReceive(audioQueue, &m, 0) == pdTRUE) {}
      audioClose();
      sfxYielded = true;
      continue;
    }
    sfxYielded = false;
    if (!got || soundLevel == 0) { audioClose(); continue; }
    if (m.kind == AK_SPEECH) {
      aout->SetGain(SPEECH_GAIN[soundLevel]);
      audioOpen(90);
      applyVoice();
      speaking = true;
      sam->Say(aout, m.text);
      speaking = false;
    } else if (m.id < SND_COUNT) {
      aout->SetGain(SND_GAIN[soundLevel]);
      audioOpen(40);
      const Sound& s = SOUNDS[m.id];
      for (uint8_t i = 0; i < s.count; i++) emitTone(s.notes[i].freq, s.notes[i].ms);
    }
    // Silence tail longer than the DMA depth, so an idle output never replays the last audio.
    for (int i = 0; i < AUDIO_RATE / 10; i++) emitSample(0);
  }
}

void initAudio() {
  aout = new SafeOut();
  aout->SetPinout(PIN_I2S_BCLK, PIN_I2S_LRC, PIN_I2S_DIN);
  aout->SetBuffers(4, 512);   // ~23 ms of buffering instead of the library default (~260 ms)
  sam = new ESP8266SAM();
  audioQueue = xQueueCreate(8, sizeof(AudioMsg));
  xTaskCreatePinnedToCore(audioTask, "audio", 16384, NULL, 1, NULL, 0);
}

void playSound(SoundId id) {
  if (!audioQueue || soundLevel == 0 || musicActive) return;
  bool minor = (id == SND_TICK || id == SND_CLICK || id == SND_KEY || id == SND_DEL);
  if (minor && (speaking || uxQueueMessagesWaiting(audioQueue) > 1)) return;  // never pile up UI blips
  AudioMsg m = {AK_SOUND, (uint8_t)id, ""};
  xQueueSend(audioQueue, &m, 0);
}

void speak(const String& text) {
  if (!audioQueue || soundLevel == 0 || !voiceOn || musicActive) return;
  AudioMsg m = {AK_SPEECH, 0, ""};
  strlcpy(m.text, text.c_str(), sizeof(m.text));
  xQueueSend(audioQueue, &m, 0);
}

// ---------------------------------------------------------------- time helpers
float tzHours() { return cfgTz.toFloat(); }

void syncTime() {
  configTime((long)(tzHours() * 3600), 0, "pool.ntp.org", "time.google.com");
}

// getLocalTime() sleeps 10 ms per call until NTP has set the clock, which stalled every frame. Read it directly.
bool getTime(struct tm& t) {
  time_t now;
  time(&now);
  if (now < 1700000000) return false;   // clock not set yet (before late 2023)
  localtime_r(&now, &t);
  return true;
}

// Small strftime replacement. The C library's strftime/strptime are placed in the ESP32's scarce IRAM (about 5 KB),
// which the Bluetooth stack needs, so we format the few fields we use ourselves.
size_t fmtTime(char* out, size_t cap, const char* fmt, const struct tm* t) {
  static const char* const DAYS[7] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
  static const char* const MONTHS[12] = {"January", "February", "March", "April", "May", "June", "July",
                                         "August", "September", "October", "November", "December"};
  size_t n = 0;
  auto put = [&](const char* s, int maxChars = 99) { for (int i = 0; s[i] && i < maxChars && n + 1 < cap; i++) out[n++] = s[i]; };
  auto num2 = [&](int v) { char b[4]; b[0] = '0' + (v / 10) % 10; b[1] = '0' + v % 10; b[2] = 0; put(b); };
  for (const char* f = fmt; *f && n + 1 < cap; f++) {
    if (*f != '%' || !f[1]) { out[n++] = *f; continue; }
    switch (*++f) {
      case 'H': num2(t->tm_hour); break;
      case 'M': num2(t->tm_min); break;
      case 'S': num2(t->tm_sec); break;
      case 'I': num2(t->tm_hour % 12 == 0 ? 12 : t->tm_hour % 12); break;
      case 'p': put(t->tm_hour >= 12 ? "PM" : "AM"); break;
      case 'd': num2(t->tm_mday); break;
      case 'm': num2(t->tm_mon + 1); break;
      case 'Y': { char b[8]; snprintf(b, sizeof(b), "%d", t->tm_year + 1900); put(b); break; }
      case 'a': put(DAYS[t->tm_wday % 7], 3); break;
      case 'A': put(DAYS[t->tm_wday % 7]); break;
      case 'b': put(MONTHS[t->tm_mon % 12], 3); break;
      case 'B': put(MONTHS[t->tm_mon % 12]); break;
      case '%': out[n++] = '%'; break;
      default: out[n++] = '%'; if (n + 1 < cap) out[n++] = *f; break;
    }
  }
  out[n] = 0;
  return n;
}

String numWords(int n) {
  static const char* ones[] = {"zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine", "ten",
                               "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen", "seventeen",
                               "eighteen", "nineteen"};
  static const char* tens[] = {"", "", "twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety"};
  if (n < 0) n = 0;
  if (n >= 100) return String("one hundred") + (n % 100 ? String(" ") + numWords(n % 100) : String(""));
  if (n < 20) return ones[n];
  String s = tens[n / 10];
  if (n % 10) s += String(" ") + ones[n % 10];
  return s;
}

String timeSpeech() {
  struct tm t;
  if (!getTime(t)) return "I do not know the time yet.";
  int h = t.tm_hour % 12;
  if (h == 0) h = 12;
  String s = String("It is ") + numWords(h);
  if (t.tm_min == 0) s += " o clock";
  else if (t.tm_min < 10) s += String(" oh ") + numWords(t.tm_min);
  else s += String(" ") + numWords(t.tm_min);
  s += t.tm_hour >= 12 ? " p m" : " a m";
  return s;
}

// ---------------------------------------------------------------- encoder
volatile int32_t encAccum = 0;
volatile uint8_t encState = 0;
// Quadrature transition table indexed by (prev<<2 | curr).
const int8_t ENC_TABLE[16] = {0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};

volatile int64_t encLastEdgeUs = 0;
volatile uint32_t encGlitches = 0;   // edges rejected as electrical noise (printed in the perf log)

void IRAM_ATTR encoderISR() {
  // Noise filter: real turns have edges milliseconds apart, while contact bounce and interference from the
  // speaker amplifier / Wi-Fi radio arrive microseconds apart. Edges closer than 300 us are ignored.
  int64_t now = esp_timer_get_time();
  if (now - encLastEdgeUs < 300) { encGlitches++; return; }
  encLastEdgeUs = now;
  encState = ((encState << 2) | (digitalRead(PIN_ENC_CLK) << 1) | digitalRead(PIN_ENC_DT)) & 0x0F;
  encAccum += ENC_TABLE[encState];
}

// Dial sensitivity 1..10 (Settings > Dial, saved in flash). Level 1 = 1 step per 4 quadrature
// transitions (one full click on most modules); level 10 = 1 step per transition; smooth in between.
int dialLevel = 4;       // old "Med" behaviour (2 transitions per step)
bool dialEdit = false;   // while editing the level itself, a fixed rate is used so it stays controllable
int32_t encFrac = 0;     // leftover, in thousandths of a step

int dialRateMilli() {    // steps per transition, x1000
  return dialEdit ? 500 : 250 + (dialLevel - 1) * 750 / 9;
}

int readEncoderSteps() {
  noInterrupts();
  int32_t a = encAccum;
  encAccum = 0;
  interrupts();
  encFrac += a * dialRateMilli();
  int32_t steps = encFrac / 1000;
  encFrac -= steps * 1000;
  return ENC_INVERT ? -(int)steps : (int)steps;
}

void flushEncoder() {
  noInterrupts();
  encAccum = 0;
  interrupts();
  encFrac = 0;
}

bool btnDown = false, longFired = false;
uint32_t btnT = 0, btnEdgeT = 0;

// ---------------------------------------------------------------- settings storage
void loadCreds() {
  prefs.begin("deskpod", true);
  cfgSsid = prefs.getString("ssid", WIFI_SSID);
  cfgPass = prefs.getString("pass", WIFI_PASSWORD);
  cfgHost = prefs.getString("host", AGENT_HOST);
  cfgTz = prefs.getString("tz", DEFAULT_TZ_HOURS);
  soundLevel = constrain(prefs.getInt("snd", 2), 0, 3);
  voiceOn = prefs.getBool("voice", true);
  vType = constrain(prefs.getInt("vtype", 0), 0, 5);
  vSpeed = constrain(prefs.getInt("vspeed", 1), 0, 2);
  dialLevel = constrain(prefs.getInt("dial10", 4), 1, 10);
  themeIdx = constrain(prefs.getInt("theme", 0), 0, THEME_COUNT - 1);
  T = &THEMES[themeIdx];
  animBg = prefs.getBool("anim", false);
  idleIdx = constrain(prefs.getInt("idle", 2), 0, 5);
  clockFace = constrain(prefs.getInt("face", 0), 0, 1);
  musVol = constrain(prefs.getInt("mvol2", 70), 0, 100);
  strlcpy(apiToken, prefs.getString("token", DEFAULT_TOKEN).c_str(), sizeof(apiToken));
  prefs.end();
}

void saveCreds() {
  prefs.begin("deskpod", false);
  prefs.putString("ssid", cfgSsid);
  prefs.putString("pass", cfgPass);
  prefs.putString("host", cfgHost);
  prefs.end();
}

void saveMisc() {  // sound, voice, dial, theme, time zone: saved the moment they change
  prefs.begin("deskpod", false);
  prefs.putInt("snd", soundLevel);
  prefs.putBool("voice", voiceOn);
  prefs.putInt("vtype", vType);
  prefs.putInt("vspeed", vSpeed);
  prefs.putInt("dial10", dialLevel);
  prefs.putInt("theme", themeIdx);
  prefs.putBool("anim", animBg);
  prefs.putInt("idle", idleIdx);
  prefs.putInt("face", clockFace);
  prefs.putString("tz", cfgTz);
  prefs.putInt("mvol2", musVol);
  prefs.end();
}

void resetCreds() {
  prefs.begin("deskpod", false);
  prefs.clear();
  prefs.end();
  loadCreds();
  syncTime();
  pairSkipped = false;
  if (!apiToken[0]) pairRequested = true;
}

// ================================================================ UI ENGINE
bool wifiUp() { return WiFi.status() == WL_CONNECTED; }

// Trim `s` so it fits in `maxW` pixels with font `f`.
String fitText(View& g, const GFXfont* f, String s, int maxW) {
  if (g.tw(f, s.c_str()) <= maxW) return s;
  while (s.length() > 1 && g.tw(f, (s + "~").c_str()) > maxW) s.remove(s.length() - 1);
  return s + "~";
}

// Toast notification (replaces the old status line). Green/red toasts also play a sound.
void setStatus(const String& msg, uint16_t color, uint32_t ms = 3000) {
  toastMsg = msg;
  toastCol = color;
  toastStart = millis();
  toastDur = ms;
  if (color == C_OK) playSound(SND_OK);
  else if (color == C_BAD) playSound(SND_ERR);
}

void clearToast() { toastMsg = ""; }

// ---- particles (background life)
#define NPART 26
Particle parts[NPART];
const char RAIN_CHARS[] = "01ABCDEF<>/\\|%$#";

float frand() { return random(1000) / 1000.0f; }

void resetParticle(Particle& p, bool fresh) {
  p.k = random(3);
  p.ch = RAIN_CHARS[random(16)];
  switch (T->pstyle) {
    case 2: case 3:  // code rain
      p.x = random(40) * 8; p.y = fresh ? random(SCR_H) : -random(80); p.vx = 0; p.vy = 0.9f + frand() * 1.8f; break;
    case 4:          // neon dashes
      p.x = fresh ? random(SCR_W) : -40; p.y = 34 + random(190); p.vx = 2 + frand() * 4; p.vy = 0; p.k = 12 + random(24); break;
    case 5:          // bubbles
      p.x = random(SCR_W); p.y = fresh ? random(SCR_H) : SCR_H + 8; p.vx = 0; p.vy = -(0.3f + frand() * 0.8f); p.k = 2 + random(5); break;
    case 6:          // twinkling stars
      p.x = random(SCR_W); p.y = random(SCR_H); p.vx = 0.05f; p.vy = 0; p.k = random(255); break;
    default:         // dust / hearts
      p.x = random(SCR_W); p.y = fresh ? random(SCR_H) : SCR_H + 8; p.vx = (frand() - 0.5f) * 0.2f; p.vy = -(0.2f + frand() * 0.6f); break;
  }
}

uint16_t bgLut[SCR_H];   // background gradient, one colour per screen row (rebuilt when the theme changes)

void initParticles() {
  for (auto& p : parts) resetParticle(p, true);
  uint16_t glow = mix565(C_BG, C_ACCENT, 46);
  for (int y = 0; y < SCR_H; y++) bgLut[y] = mix565(C_BG, glow, (uint8_t)(y * 255 / SCR_H));
}

void stepParticles(float dt) {
  float m = dt * 33.0f;   // velocities are tuned per 30 ms frame
  for (auto& p : parts) {
    p.x += p.vx * m; p.y += p.vy * m;
    if (T->pstyle == 6) { p.k += (uint8_t)(3 * m); continue; }
    if ((T->pstyle == 2 || T->pstyle == 3) && random(10) == 0) p.ch = RAIN_CHARS[random(16)];
    if (p.y > SCR_H + 24 || p.y < -30 || p.x > SCR_W + 40 || p.x < -40) resetParticle(p, false);
  }
}

void drawParticles(View& g) {
  uint8_t keep = g.alpha;
  g.setFont(NULL);
  g.setTextSize(1);
  for (auto& p : parts) {
    int x = (int)p.x, y = (int)p.y;
    if (!g.visible(y - 32, y + 14)) continue;   // not in this strip: skip all of its drawing work
    switch (T->pstyle) {
      case 1:  // hearts + sparkles
        g.alpha = 90;
        if (p.k < 2) heart(g, x + (int)(sinf(p.y * 0.05f + p.x) * 6), y, 2 + p.k * 2, C_ACCENT);
        else { g.drawFastHLine(x - 3, y, 7, C_WARN); g.drawFastVLine(x, y - 3, 7, C_WARN); }
        break;
      case 2: case 3:  // code rain with fading trail
        for (int t = 0; t < 4; t++) {
          g.alpha = (uint8_t)(t == 0 ? 190 : 120 - t * 30);
          uint16_t c = t == 0 ? C_FG : C_DIM;
          g.drawChar(x, y - t * 9, t == 0 ? p.ch : RAIN_CHARS[(p.ch + t * 5) & 15], c, c, 1);
        }
        break;
      case 4:  // neon dashes
        g.alpha = 150;
        g.drawFastHLine(x, y, p.k, (p.k & 1) ? C_ACCENT : C_FG);
        g.alpha = 60;
        g.drawFastHLine(x - 8, y, 8, C_ACCENT);
        break;
      case 5:  // bubbles
        g.alpha = 110;
        g.drawCircle(x + (int)(sinf(p.y * 0.04f + p.x) * 5), y, p.k, C_ACCENT);
        break;
      case 6: {  // stars
        g.alpha = (uint8_t)(sinf(p.k * 0.0246f) * 60 + 70);
        g.drawFastHLine(x - 2, y, 5, C_FG);
        g.drawFastVLine(x, y - 2, 5, C_FG);
        break;
      }
      default:
        g.alpha = 100;
        g.fillCircle(x, y, 1 + (p.k >> 1), C_ACCENT);
    }
  }
  g.alpha = keep;
}

void drawBackground(View& g) {
  int y0 = g.stripY();
  for (int r = 0; r < g.stripH(); r++) g.rawRow(r, r + 1, bgLut[y0 + r]);
  if (animBg || screen == SCREEN_SPLASH) drawParticles(g);
}

// ---- top bar
String kbTitle;

String topTitle() {
  switch (screen) {
    case SCREEN_MENU: return T->title;
    case SCREEN_STATUS: return "STATUS";
    case SCREEN_TIMER: return "FOCUS TIMER";
    case SCREEN_WIFI_MENU: return "SETTINGS";
    case SCREEN_WIFI_SETUP: return "WI-FI SETUP";
    case SCREEN_SCAN: return "PICK NETWORK";
    case SCREEN_KEYBOARD: return kbTitle;
    case SCREEN_CAST_MENU: return castMenuTitle();
    case SCREEN_PAIR: return "PAIRING";
    case SCREEN_CAST_MUSIC: return "NOW PLAYING";
    default: return T->title;
  }
}

String clockStr;
bool timeOk = false;
int wifiBars = 0;

void drawTopBar(View& g) {
  if (!g.visible(0, 28)) return;
  g.alpha = 120;
  g.fillRect(0, 0, SCR_W, 26, mix565(C_BG, C_ACCENT, 40));
  g.alpha = 150;
  g.fillRect(0, 26, SCR_W, 1, C_ACCENT);
  g.alpha = 255;
  String title = fitText(g, T->fm, topTitle(), 190);
  g.text(T->fm, title, 10, 19, C_ACCENT);
  int tx = 10 + g.tw(T->fm, title.c_str());
  if (screen == SCREEN_MENU && T->heart) heart(g, tx + 14, 12, 4, C_ACCENT);
  if ((T->pstyle == 2 || T->pstyle == 3) && ((millis() / 500) & 1)) g.fillRect(tx + 4, 8, 8, 12, C_ACCENT);  // blinking cursor
  if (timeOk && screen != SCREEN_KEYBOARD) g.text(T->fs, clockStr, 200, 18, C_DIM, 1);
  for (int i = 0; i < 4; i++) {  // Wi-Fi bars
    uint16_t c = (i < wifiBars) ? C_FG : mix565(C_BG, C_DIM, 90);
    g.fillRect(292 + i * 5, 20 - (4 + i * 3), 3, 4 + i * 3, c);
  }
  if (!wifiUp()) { g.drawLine(289, 5, 313, 21, C_BAD); g.drawLine(289, 6, 313, 22, C_BAD); }
  else g.fillCircle(278, 14, 3, pcOnline ? C_OK : C_WARN);
}

void drawHint(View& g, const String& s) {
  g.text(T->fs, s, 160, 236, mix565(C_BG, C_DIM, 200), 1);
}

// ---- toast + busy overlay
void drawToast(View& g) {
  if (!toastMsg.length()) return;
  uint32_t age = millis() - toastStart;
  if (age > toastDur + 250) { toastMsg = ""; return; }
  if (!g.visible(196, 246)) return;
  float in = easeOutBack(age / 240.0f);
  float out = age > toastDur ? 1 - (age - toastDur) / 250.0f : 1;
  int w = min(304, g.tw(T->fs, toastMsg.c_str()) + 44);
  int x = 160 - w / 2;
  int y = (int)(244 - 38 * in * clamp01(out));
  g.alpha = (uint8_t)(255 * clamp01(out));
  g.fillRoundRect(x, y, w, 26, 13, mix565(C_BG, toastCol, 60));
  g.drawRoundRect(x, y, w, 26, 13, toastCol);
  g.fillCircle(x + 15, y + 13, 5, toastCol);
  g.text(T->fs, fitText(g, T->fs, toastMsg, w - 44), x + 28, y + 18, C_FG);
  g.alpha = 255;
}

void drawBusy(View& g) {
  g.alpha = 170;
  g.fillRect(0, 0, SCR_W, SCR_H, C_BG);
  g.alpha = 255;
  float a = (millis() % 1000) / 1000.0f * 360.0f;
  ringArc(g, 160, 98, 26, 6, 0, 360, mix565(C_BG, C_ACCENT, 70));
  ringArc(g, 160, 98, 26, 6, a, a + 110, C_ACCENT);
  g.text(T->fb, busyMsg, 160, 160, C_FG, 1);
}

// ---- items on the home carousel
int itemCount() { return actionCount + BI_COUNT; }

String itemName(int i) { return i < actionCount ? String(actions[i].name) : String(BI_LABEL[i - actionCount]); }

const char* itemTag(int i) {
  if (i >= actionCount) return BI_TAG[i - actionCount];
  const char* t = actions[i].type;
  return !strcmp(t, "website") ? "WEBSITE" : (!strcmp(t, "app") ? "APP" : "SHORTCUT");
}

int itemIcon(int i) { return i >= actionCount ? BI_ICON[i - actionCount] : actions[i].iconId; }

// Resolve the built-in icon for an action (done once when the list is fetched, not on every frame).
int computeActionIcon(int i) {
  static const char* const ICON_NAMES[] = {"web", "app", "key", "youtube", "ai", "calc", "note", "task", "lock", "shot",
                                           "desk", "vol", "clock", "timer", "say", "gear", "search", "music", "folder", "term"};
  if (actions[i].icon[0] && strcmp(actions[i].icon, "auto") != 0)   // icon chosen on the dashboard (order matches IconId)
    for (int k = 0; k < (int)(sizeof(ICON_NAMES) / sizeof(ICON_NAMES[0])); k++)
      if (!strcmp(actions[i].icon, ICON_NAMES[k])) return k;
  String n = String(actions[i].name);
  n.toLowerCase();
  auto has = [&](const char* k) { return n.indexOf(k) >= 0; };
  if (has("youtube")) return IC_YT;
  if (has("gpt") || has("chat") || has("claude") || has("gemini") || has("copilot")) return IC_AI;
  if (has("calc")) return IC_CALC;
  if (has("note")) return IC_NOTE;
  if (has("task") || has("monitor") || has("perf")) return IC_TASK;
  if (has("lock")) return IC_LOCK;
  if (has("shot") || has("snip") || has("capture")) return IC_SHOT;
  if (has("desktop") || has("minim")) return IC_DESK;
  if (has("mute") || has("volume") || has("sound")) return IC_VOL;
  if (has("google") || has("search") || has("bing")) return IC_SEARCH;
  if (has("music") || has("spotify") || has("song")) return IC_MUSIC;
  if (has("explorer") || has("folder") || has("file")) return IC_FOLDER;
  if (has("term") || has("cmd") || has("power") || has("shell") || has("code")) return IC_TERM;
  const char* t = actions[i].type;
  return !strcmp(t, "website") ? IC_WEB : (!strcmp(t, "app") ? IC_APP : IC_KEY);
}

uint16_t itemTint(int i) {
  if (i >= actionCount) return mix565(C_ACCENT, C_FG, 90);
  const char* t = actions[i].type;
  return !strcmp(t, "website") ? C_ACCENT : (!strcmp(t, "app") ? C_OK : C_WARN);
}

String iconFilePath(const Action& a) { return String("/i_") + a.id + "_" + a.ih + ".bin"; }

// RAM copy of an action's custom icon (loaded from flash on first use, least-recently-used slot evicted).
IconSlot* customIcon(int i) {
  if (i < 0 || i >= actionCount) return nullptr;
  Action& a = actions[i];
  if (!fsOk || !a.iconReady || strcmp(a.icon, "custom") != 0) return nullptr;
  IconSlot* victim = &iconSlots[0];
  for (auto& s : iconSlots) {
    if (s.px && !strcmp(s.id, a.id) && !strcmp(s.ih, a.ih)) { s.used = millis(); return &s; }
    if (!s.px) victim = &s;
    else if (victim->px && s.used < victim->used) victim = &s;
  }
  File f = LittleFS.open(iconFilePath(a), "r");
  if (!f || f.size() != ICON_BYTES) { if (f) f.close(); a.iconReady = false; return nullptr; }   // will be re-downloaded
  free(victim->px); free(victim->al);
  victim->px = (uint16_t*)malloc(ICON_PX * ICON_PX * 2);
  victim->al = (uint8_t*)malloc(ICON_PX * ICON_PX);
  if (!victim->px || !victim->al) {
    free(victim->px); free(victim->al);
    victim->px = nullptr; victim->al = nullptr;
    f.close();
    return nullptr;
  }
  f.read((uint8_t*)victim->px, ICON_PX * ICON_PX * 2);
  f.read(victim->al, ICON_PX * ICON_PX);
  f.close();
  strlcpy(victim->id, a.id, sizeof(victim->id));
  strlcpy(victim->ih, a.ih, sizeof(victim->ih));
  victim->used = millis();
  return victim;
}

// Give the cached custom icons back to the heap (they reload from flash when next drawn). Music needs a large free block.
void freeIconCache() {
  for (auto& s : iconSlots) { free(s.px); free(s.al); s.px = nullptr; s.al = nullptr; s.id[0] = 0; s.ih[0] = 0; s.used = 0; }
}

void drawCard(View& g, int i, float d) {
  float ad = fabsf(d);
  float sc = ad < 1 ? 1 - 0.30f * ad : 0.70f - 0.20f * (ad - 1);
  if (sc < 0.3f) sc = 0.3f;
  float off = ad <= 1 ? 108 * ad : 108 + 62 * (ad - 1);
  int cx = 160 + (d < 0 ? -1 : 1) * (int)off, cy = 100;
  int half = (int)(50 * sc), w = half * 2, x = cx - half, y = cy - half;
  if (!g.visible(y - 24, y + w + 24)) return;   // glow and corner brackets reach ~20 px outside the card
  int r = max(3, (int)(T->radius * sc));
  uint16_t tint = itemTint(i);
  bool sel = ad < 0.5f;
  g.alpha = (uint8_t)(baseAlpha * constrain(255 - 80 * ad, 50, 255) / 255);
  uint16_t fill = mix565(C_BG, tint, sel ? 64 : 34);
  if (sel) {
    for (int k = 3; k >= 1; k--) {   // soft glow
      uint8_t keep = g.alpha;
      g.alpha = keep / (k + 2);
      g.drawRoundRect(x - k * 2, y - k * 2, w + k * 4, w + k * 4, r + k * 2, tint);
      g.alpha = keep;
    }
  }
  g.fillRoundRect(x, y, w, w, r, fill);
  g.fillRoundRect(x + 2, y + 2, w - 4, w / 2 - 2, max(2, r - 2), mix565(fill, C_FG, 16));   // gloss
  rrect(g, x, y, w, w, r, sel ? 2 : 1, sel ? tint : mix565(C_BG, tint, 120));
  if (sel && r <= 6) {   // sharp themes get corner brackets
    for (int sx = -1; sx <= 1; sx += 2) for (int sy = -1; sy <= 1; sy += 2) {
      int bx = cx + sx * (half + 7), by = cy + sy * (half + 7);
      thickLine(g, bx, by, bx - sx * 10, by, 2, tint);
      thickLine(g, bx, by, bx, by - sy * 10, 2, tint);
    }
  }
  IconSlot* custom = customIcon(i);
  if (custom) {
    g.blit(custom->px, custom->al, ICON_PX, ICON_PX, cx, cy, (int)(58 * sc));
  } else {
    uint16_t c1 = sel ? mix565(tint, C_FG, 60) : tint;
    drawIcon(g, itemIcon(i), cx, cy, (int)(26 * sc), c1, C_FG, fill);
  }
}

void renderHome(View& g) {
  int n = itemCount();
  float pos = sCard.v;
  bool wrap = n >= 6;
  for (int pass = 0; pass < 2; pass++) {
    for (int i = 0; i < n; i++) {
      float d = i - pos;
      if (wrap) d -= n * roundf(d / n);
      float ad = fabsf(d);
      if (ad > 2.7f) continue;
      if ((pass == 0) == (ad < 0.5f)) continue;   // far cards first, the centre card on top
      drawCard(g, i, d);
    }
  }
  // label of the nearest card, cross-faded while moving
  int nearest = ((int)roundf(pos) % n + n) % n;
  float frac = fabsf(pos - roundf(pos));
  g.alpha = (uint8_t)(baseAlpha * clamp01(1 - frac * 2.4f));
  if (g.visible(164, 214)) {
    String name = fitText(g, T->fb, itemName(nearest), 300);
    g.text(T->fb, name, 160, 184, C_FG, 1);
    const char* tag = itemTag(nearest);
    int tw = g.tw(T->fs, tag) + 22;
    g.fillRoundRect(160 - tw / 2, 193, tw, 18, 9, mix565(C_BG, itemTint(nearest), 70));
    g.text(T->fs, tag, 160, 206, C_FG, 1);
  }
  g.alpha = baseAlpha;
  if (g.visible(216, 240)) {
    // position bar
    int bw = 160, bx = 80;
    g.fillRoundRect(bx, 219, bw, 3, 1, mix565(C_BG, C_DIM, 90));
    int kw = max(12, bw / n);
    int kx = bx + (int)((bw - kw) * clamp01(n > 1 ? (float)nearest / (n - 1) : 0));
    g.fillRoundRect(kx, 218, kw, 5, 2, C_ACCENT);
    drawHint(g, !wifiUp() ? "Offline - clock, timer and settings still work"
               : (!pcOnline ? "PC not connected - retrying in the background" : "Turn: browse   Press: open   Hold: refresh"));
  }
}

// ---- list screens (settings, Wi-Fi setup, network scan)
#define LIST_Y0 34
#define LIST_RH 29
#define LIST_VIS 6

void renderList(View& g, const String& hint) {
  float scroll = sScroll.v;
  int hy = (int)(LIST_Y0 + (sSel.v - scroll) * LIST_RH);
  int rr = min(10, (int)T->radius);
  // selection highlight
  uint8_t keep = g.alpha;
  if (g.visible(hy - 2, hy + LIST_RH + 2)) {
    g.alpha = keep / 3;
    g.drawRoundRect(5, hy - 1, 302, LIST_RH + 2, rr + 2, C_ACCENT);
    g.alpha = keep;
    g.fillRoundRect(8, hy + 1, 296, LIST_RH - 2, rr, C_SELBG);
    rrect(g, 8, hy + 1, 296, LIST_RH - 2, rr, 2, C_ACCENT);
    g.fillRoundRect(11, hy + 6, 4, LIST_RH - 12, 2, C_ACCENT);
  }
  for (int i = 0; i < rowCount; i++) {
    int y = (int)(LIST_Y0 + (i - scroll) * LIST_RH);
    if (y < LIST_Y0 - LIST_RH || y > LIST_Y0 + LIST_VIS * LIST_RH) continue;
    if (!g.visible(y, y + LIST_RH)) continue;   // row is in another strip
    float edge = min(clamp01((y + LIST_RH - LIST_Y0 + 4) / (float)LIST_RH), clamp01((LIST_Y0 + LIST_VIS * LIST_RH - y + 4) / (float)LIST_RH));
    g.alpha = (uint8_t)(baseAlpha * edge);
    bool sel = (i == rowSel);
    const Row& r = rows[i];
    uint16_t lc = r.action ? C_ACCENT : (sel ? C_FG : mix565(C_BG, C_FG, 170));
    int base = y + 19;
    int vw = 0;
    if (r.bars >= 0) {  // scan row: signal bars + lock
      for (int b = 0; b < 4; b++) g.fillRect(272 + b * 6, base - 4 - b * 3, 4, 4 + b * 3, b < r.bars ? C_OK : mix565(C_BG, C_DIM, 90));
      if (r.lock) { g.fillRoundRect(250, base - 8, 11, 9, 2, C_WARN); g.drawCircle(255, base - 9, 3, C_WARN); }
      vw = 56;
    } else if (r.value.length()) {
      String v = fitText(g, T->fm, r.value, 150);
      g.text(T->fm, v, 292, base, sel ? C_ACCENT : mix565(C_BG, C_ACCENT, 200), 2);
      vw = g.tw(T->fm, v.c_str()) + 8;
    }
    String lab = fitText(g, T->fm, r.label, 270 - vw);
    g.text(T->fm, r.action ? String("> ") + lab : lab, 22, base, lc);
  }
  g.alpha = baseAlpha;
  // scrollbar
  if (rowCount > LIST_VIS) {
    int th = LIST_VIS * LIST_RH;
    g.fillRoundRect(313, LIST_Y0, 3, th, 1, mix565(C_BG, C_DIM, 70));
    int kh = max(14, th * LIST_VIS / rowCount);
    int ky = LIST_Y0 + (int)((th - kh) * clamp01(scroll / (float)(rowCount - LIST_VIS)));
    g.fillRoundRect(312, ky, 5, kh, 2, C_ACCENT);
  }
  drawHint(g, hint);
}

// ---- status & clock
struct PcStats { int cpu = -1, ram = -1, battery = -1; bool charging = false, ok = false; } pc;
uint32_t lastStatFetch = 0;

void drawGauge(View& g, int cx, int cy, const char* label, float pct, const String& val, uint16_t col, bool dimmed) {
  int r = 38;
  ringArc(g, cx, cy, r, 9, 0, 360, mix565(C_BG, C_FG, 36));
  if (!dimmed) {
    ringArc(g, cx, cy, r, 9, 0, 360 * clamp01(pct / 100.0f), col);
    uint8_t keep = g.alpha;
    g.alpha = keep / 4;
    ringArc(g, cx, cy, r + 3, 3, 0, 360 * clamp01(pct / 100.0f), col);
    g.alpha = keep;
  }
  g.text(T->fm, val, cx, cy + 6, dimmed ? C_DIM : C_FG, 1);
  g.text(T->fs, label, cx, cy + r + 20, C_DIM, 1);
}

void renderStatus(View& g) {
  struct tm t;
  if (timeOk && getTime(t)) {
    char b[8], m[8], sbuf[4];
    fmtTime(b, sizeof(b), "%H:%M", &t);
    g.text(T->fclock, b, 16, 82, C_FG);
    int w = g.tw(T->fclock, b);
    snprintf(sbuf, sizeof(sbuf), "%02d", t.tm_sec);
    g.text(T->fb, sbuf, 16 + w + 8, 82, C_ACCENT);
    fmtTime(b, sizeof(b), "%a %d", &t);
    fmtTime(m, sizeof(m), "%b", &t);
    g.text(T->fb, String(b) + " " + m, 16, 108, C_DIM);
  } else {
    g.text(T->fclock, "--:--", 16, 82, C_DIM);
    g.text(T->fm, wifiUp() ? "Syncing time..." : "No time (offline)", 16, 108, C_WARN);
  }
  bool off = !pc.ok;
  uint16_t cc = sRing[0].v < 60 ? C_OK : (sRing[0].v < 85 ? C_WARN : C_BAD);
  uint16_t rc = sRing[1].v < 60 ? C_OK : (sRing[1].v < 85 ? C_WARN : C_BAD);
  uint16_t bc = pc.battery < 0 ? C_OK : (sRing[2].v > 40 ? C_OK : (sRing[2].v > 15 ? C_WARN : C_BAD));
  drawGauge(g, 56, 160, "CPU", sRing[0].v, off ? String("--") : String((int)roundf(sRing[0].v)) + "%", cc, off);
  drawGauge(g, 160, 160, "RAM", sRing[1].v, off ? String("--") : String((int)roundf(sRing[1].v)) + "%", rc, off);
  drawGauge(g, 264, 160, pc.battery < 0 ? "POWER" : (pc.charging ? "BATTERY +" : "BATTERY"), sRing[2].v,
            off ? String("--") : (pc.battery < 0 ? String("AC") : String((int)roundf(sRing[2].v)) + "%"), bc, off);
  if (off) g.text(T->fm, wifiUp() ? "PC not reachable" : "No Wi-Fi", 160, 128, C_WARN, 1);
  drawHint(g, "Press: speak summary   Hold: back");
}

// ---- focus timer
const uint8_t TM_PRESETS[] = {1, 5, 10, 15, 20, 25, 30, 45, 60, 90, 120};
#define TM_PRESET_COUNT (sizeof(TM_PRESETS) / sizeof(TM_PRESETS[0]))
enum TimerState { TM_SET, TM_RUN, TM_DONE };
int tmIdx = 5;                       // 25 min
TimerState tmState = TM_SET;
uint32_t tmStart = 0, tmDurMs = 0;
bool tmWarned = false;

void renderTimer(View& g) {
  int cx = 160, cy = 126, r = 80;
  float frac = 1;
  uint32_t elapsed = millis() - tmStart;
  if (tmState == TM_RUN) frac = clamp01(1.0f - (float)elapsed / tmDurMs);
  uint16_t col = tmState == TM_DONE ? C_OK : C_ACCENT;
  ringArc(g, cx, cy, r, 12, 0, 360, mix565(C_BG, C_FG, 34));
  uint8_t keep = g.alpha;
  if (tmState == TM_DONE) g.alpha = (uint8_t)(keep * (0.55f + 0.45f * sinf(millis() * 0.008f)));
  else if (tmState == TM_SET) g.alpha = keep / 2;
  ringArc(g, cx, cy, r, 12, 0, 360 * frac, col);
  g.alpha = keep / 4;
  ringArc(g, cx, cy, r + 4, 3, 0, 360 * frac, col);
  g.alpha = keep;
  if (tmState == TM_RUN) {  // glowing tip
    float a = (360 * frac - 90) * 0.0174533f;
    g.fillCircle(cx + (int)((r - 6) * cosf(a)), cy + (int)((r - 6) * sinf(a)), 8, C_FG);
    g.fillCircle(cx + (int)((r - 6) * cosf(a)), cy + (int)((r - 6) * sinf(a)), 5, col);
  }
  if (tmState == TM_SET) {
    g.text(T->fclock, String(TM_PRESETS[tmIdx]), cx, cy + 14, C_FG, 1);
    g.text(T->fm, TM_PRESETS[tmIdx] == 1 ? "minute" : "minutes", cx, cy + 40, C_DIM, 1);
    drawHint(g, "Turn: minutes   Press: start   Hold: exit");
  } else if (tmState == TM_RUN) {
    int remain = (tmDurMs - min(elapsed, tmDurMs) + 999) / 1000;
    char b[8];
    snprintf(b, sizeof(b), "%02d:%02d", remain / 60, remain % 60);
    g.text(T->fclock, b, cx, cy + 14, C_FG, 1);
    g.text(T->fm, "FOCUS", cx, cy + 40, C_ACCENT, 1);
    drawHint(g, "Press: stop   Hold: exit");
  } else {
    g.text(T->fb, "TIME'S UP!", cx, cy + 6, C_OK, 1);
    g.text(T->fm, "Take a break", cx, cy + 34, C_DIM, 1);
    drawHint(g, "Press: reset   Hold: exit");
  }
}

// ---- keyboard
#define KB_Y0 84
#define KB_KW 31
#define KB_KH 27
#define KB_CTRL_COUNT 6

const char* KB_PAGES[3][4] = {
  {"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm._@"},
  {"1234567890", "QWERTYUIOP", "ASDFGHJKL-", "ZXCVBNM._@"},
  {"!@#$%^&*()", "-_=+[]{}\\|", ";:'\",.<>/?", "`~"},
};
enum KbCtrl { KC_SHIFT, KC_SYM, KC_SPACE, KC_DEL, KC_OK, KC_ESC };

int kbPage = 0, kbSel = 0, kbTarget = 0, kbMax = 32;
String kbBuf;
float kbHX = 0, kbHY = 0;

int kbCharCount() {
  int n = 0;
  for (int r = 0; r < 4; r++) n += strlen(KB_PAGES[kbPage][r]);
  return n;
}
int kbTotal() { return kbCharCount() + KB_CTRL_COUNT; }

void kbCellRect(int idx, int& x, int& y, int& w, int& h) {
  int chars = kbCharCount();
  if (idx >= chars) {
    int c = idx - chars;
    w = 320 / KB_CTRL_COUNT;
    x = c * w;
    y = KB_Y0 + 4 * KB_KH + 6;
    h = KB_KH;
    return;
  }
  int r = 0, i = idx;
  while (i >= (int)strlen(KB_PAGES[kbPage][r])) { i -= strlen(KB_PAGES[kbPage][r]); r++; }
  x = 5 + i * KB_KW;
  y = KB_Y0 + r * KB_KH;
  w = KB_KW;
  h = KB_KH;
}

String kbCtrlLabel(int c) {
  switch (c) {
    case KC_SHIFT: return kbPage == 1 ? "abc" : "ABC";
    case KC_SYM:   return kbPage == 2 ? "abc" : "#+=";
    case KC_SPACE: return "SPACE";
    case KC_DEL:   return "DEL";
    case KC_OK:    return "OK";
    default:       return "ESC";
  }
}

String kbKeyLabel(int idx) {
  int chars = kbCharCount();
  if (idx >= chars) return kbCtrlLabel(idx - chars);
  int r = 0, i = idx;
  while (i >= (int)strlen(KB_PAGES[kbPage][r])) { i -= strlen(KB_PAGES[kbPage][r]); r++; }
  return String(KB_PAGES[kbPage][r][i]);
}

void renderKeyboard(View& g) {
  // text field
  g.fillRoundRect(8, 32, 304, 36, 10, mix565(C_BG, C_FG, 20));
  rrect(g, 8, 32, 304, 36, 10, 1, mix565(C_BG, C_ACCENT, 160));
  const GFXfont* mf = T->fb;
  String shown = kbBuf;
  while (shown.length() > 1 && g.tw(mf, shown.c_str()) > 280) shown.remove(0, 1);
  if (shown.length() < kbBuf.length() && shown.length() > 2) shown = String("..") + shown.substring(2);
  g.text(mf, shown, 18, 57, C_FG);
  if ((millis() / 450) & 1) g.fillRect(18 + g.tw(mf, shown.c_str()) + 2, 41, 2, 20, C_ACCENT);
  g.text(T->fs, String(kbBuf.length()) + "/" + kbMax, 310, 80, C_DIM, 2);
  // keys
  int total = kbTotal();
  int chars = kbCharCount();
  for (int i = 0; i < total; i++) {
    if (i == kbSel) continue;
    int x, y, w, h;
    kbCellRect(i, x, y, w, h);
    if (!g.visible(y, y + h)) continue;
    uint16_t fg = C_FG;
    if (i >= chars) { int c = i - chars; fg = c == KC_OK ? C_OK : (c == KC_ESC ? C_BAD : C_WARN); }
    g.fillRoundRect(x + 1, y + 1, w - 2, h - 2, 6, C_KEY);
    g.text(i >= chars ? T->fs : T->fm, kbKeyLabel(i), x + w / 2, y + 19, fg, 1);
  }
  // animated selection (drawn last so it pops above its neighbours)
  int x, y, w, h;
  kbCellRect(kbSel, x, y, w, h);
  int hx = (int)kbHX, hyy = (int)kbHY;
  uint8_t keep = g.alpha;
  g.alpha = keep / 3;
  g.drawRoundRect(hx - 3, hyy - 3, w + 6, h + 6, 9, C_ACCENT);
  g.alpha = keep;
  g.fillRoundRect(hx - 1, hyy - 1, w + 2, h + 2, 7, C_ACCENT);
  g.text(kbSel >= chars ? T->fs : T->fm, kbKeyLabel(kbSel), hx + w / 2, hyy + 19, C_ONACC, 1);
  drawHint(g, "Turn: move   Press: type   Hold: delete");
}

// ---- connecting + splash
void drawPod(View& g, int cx, int cy, int R, int waves, float waveT) {
  for (int k = 3; k >= 1; k--) {   // glow
    g.alpha = 22;
    g.fillCircle(cx, cy, R + k * 6, C_ACCENT);
  }
  g.alpha = 255;
  g.fillCircle(cx, cy, R, C_SELBG);
  circ(g, cx, cy, R, 3, C_ACCENT);
  g.fillCircle(cx, cy, R * 55 / 100, C_ACCENT);
  g.fillCircle(cx, cy, R * 32 / 100, C_BG);
  g.fillCircle(cx, cy, R * 14 / 100 + 1, C_ACCENT);
  g.fillCircle(cx - R * 12 / 100, cy - R * 14 / 100, max(1, R * 7 / 100), C_FG);
  g.fillRoundRect(cx - R * 11 / 10, cy + R + 4, R * 22 / 10, max(3, R / 7), 2, C_ACCENT);
  for (int k = 1; k <= waves; k++) {
    float p = clamp01(waveT * waves - (k - 1));
    if (p <= 0) continue;
    int r = R + max(4, R / 6) * k + 4;
    g.alpha = (uint8_t)(255 * p);
    uint16_t col = (k == 1) ? C_ACCENT : (k == 2 ? C_FG : C_DIM);
    for (int d = 0; d < 2; d++) {
      for (int side = 0; side < 2; side++) {
        float a0 = side ? 142 : -38, a1 = side ? 218 : 38;
        int px = 0, py = 0;
        bool have = false;
        for (float a = a0; a <= a1 + 0.1f; a += 4) {
          float rad = a * 0.0174533f;
          int x = cx + (int)((r + d) * cosf(rad)), y = cy - (int)((r + d) * sinf(rad));
          if (have) g.drawLine(px, py, x, y, col);
          px = x; py = y; have = true;
        }
      }
    }
  }
  g.alpha = 255;
}

void renderSplash(View& g) {
  float t = (millis() - splashT0) / 1000.0f;
  g.blit(LOGO_BIG_PX, LOGO_BIG_AL, LOGO_BIG, LOGO_BIG, 160, 86, max(2, (int)(LOGO_BIG * easeOutBack(t / 0.7f))));
  const char* word = "DESK POD";
  int cw = min(g.tw(T->fclock, "W") - 2, 34);   // 8 cells must fit the 320 px screen
  for (int i = 0; i < 8; i++) {
    float p = clamp01((t - 0.9f - i * 0.07f) / 0.25f);
    if (p <= 0) continue;
    g.alpha = (uint8_t)(255 * p);
    g.ty = (int)((1 - easeOutCubic(p)) * 16);
    char s[2] = {word[i], 0};
    g.text(T->fclock, s, 160 - 4 * cw + i * cw + cw / 2, 178, i < 4 ? C_ACCENT : C_FG, 1);
  }
  g.ty = 0;
  g.alpha = (uint8_t)(255 * clamp01((t - 1.7f) / 0.4f));
  g.text(T->fs, "your desk assistant", 160, 204, C_DIM, 1);
  g.text(T->fs, T->name, 160, 226, mix565(C_BG, C_ACCENT, 160), 1);
  g.alpha = 255;
}

void renderConnecting(View& g) {
  uint32_t elapsed = millis() - connectStart;
  bool done = connectedAt != 0;
  float spin = (millis() % 1400) / 1400.0f * 360.0f;
  int cx = 76, cy = 108;
  g.blit(LOGO_SMALL_PX, LOGO_SMALL_AL, LOGO_SMALL, LOGO_SMALL, cx, cy, LOGO_SMALL);
  if (!done) {
    ringArc(g, cx, cy, 46, 5, 0, 360, mix565(C_BG, C_ACCENT, 50));
    ringArc(g, cx, cy, 46, 5, spin, spin + 100, C_ACCENT);
  } else {
    ringArc(g, cx, cy, 46, 5, 0, 360, C_OK);
  }
  g.text(T->fb, done ? "Connected" : "Connecting", 142, 92, done ? C_OK : C_FG);
  g.text(T->fm, fitText(g, T->fm, cfgSsid, 170), 142, 118, C_ACCENT);
  if (done) g.text(T->fs, WiFi.localIP().toString(), 142, 142, C_DIM);
  else g.text(T->fs, String(max(0, (int)((CONNECT_TIMEOUT_MS - min(elapsed, CONNECT_TIMEOUT_MS)) / 1000))) + " s", 142, 142, C_DIM);
  g.fillRoundRect(20, 176, 280, 6, 3, mix565(C_BG, C_FG, 30));
  g.fillRoundRect(20, 176, (int)(280 * clamp01(done ? 1.0f : (float)elapsed / CONNECT_TIMEOUT_MS)), 6, 3, done ? C_OK : C_ACCENT);
  drawHint(g, "Press the encoder: scan / change Wi-Fi / offline");
}

// ---- idle clock: shown when the assistant is left alone. Two faces, both drawn with shapes (no scaled bitmap fonts).
const uint8_t SEG_MASK[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};   // bit0..6 = segments a,b,c,d,e,f,g

// One seven-segment digit made of rounded bars. digit < 0 shows only the middle bar (a dash).
void drawSevenSeg(View& g, int x, int y, int w, int h, int t, int digit, uint16_t on, uint16_t off, uint16_t glow) {
  if (!g.visible(y - 8, y + h + 8)) return;
  uint8_t m = digit < 0 ? 0x40 : SEG_MASK[digit % 10];
  int hw = w - t - 4, hx = x + t / 2 + 2;                 // horizontal bars
  int vl = h / 2 - t - 4;                                  // vertical bars
  int yu = y + t / 2 + 2, yl = y + h / 2 + t / 2 + 2;
  const int sx[7] = {hx, x + w - t, x + w - t, hx, x, x, hx};
  const int sy[7] = {y, yu, yl, y + h - t, yl, yu, y + h / 2 - t / 2};
  const int sw[7] = {hw, t, t, hw, t, t, hw};
  const int sh[7] = {t, vl, vl, t, vl, vl, t};
  uint8_t keep = g.alpha;
  for (int i = 0; i < 7; i++) {
    if (m & (1 << i)) {
      g.alpha = keep / 4;                                  // coloured halo behind lit bars
      g.fillRoundRect(sx[i] - 3, sy[i] - 3, sw[i] + 6, sh[i] + 6, t / 2 + 3, glow);
      g.alpha = keep;
      g.fillRoundRect(sx[i], sy[i], sw[i], sh[i], t / 2, on);
    } else {
      g.fillRoundRect(sx[i], sy[i], sw[i], sh[i], t / 2, off);
    }
  }
}

void clockDigital(View& g, bool have, struct tm& t) {
  const int dw = 54, dh = 104, th = 11, gap = 8, colonGap = 36;
  const int total = dw * 4 + gap * 2 + colonGap;
  const int x0 = (SCR_W - total) / 2, y0 = 56;
  const uint16_t on = C_FG, off = mix565(C_BG, C_FG, 26);
  int d[4] = {-1, -1, -1, -1};
  if (have) { d[0] = t.tm_hour / 10; d[1] = t.tm_hour % 10; d[2] = t.tm_min / 10; d[3] = t.tm_min % 10; }
  int xs[4] = {x0, x0 + dw + gap, x0 + dw * 2 + gap + colonGap, x0 + dw * 3 + gap * 2 + colonGap};
  for (int i = 0; i < 4; i++) drawSevenSeg(g, xs[i], y0, dw, dh, th, d[i], on, off, C_ACCENT);
  // colon
  uint8_t keep = g.alpha;
  if (!have || (t.tm_sec & 1)) g.alpha = keep / 4;
  int cxm = x0 + dw * 2 + gap + colonGap / 2;
  g.fillCircle(cxm, y0 + dh * 33 / 100, 6, C_ACCENT);
  g.fillCircle(cxm, y0 + dh * 67 / 100, 6, C_ACCENT);
  g.alpha = keep;
  if (have) {
    char s[40];
    fmtTime(s, sizeof(s), "%A  %d %B", &t);
    for (char* p = s; *p; p++) *p = toupper((unsigned char)*p);
    if (g.tw(T->fm, s) > 300) { fmtTime(s, sizeof(s), "%a %d %b", &t); for (char* p = s; *p; p++) *p = toupper((unsigned char)*p); }
    g.text(T->fm, s, 160, 34, C_ACCENT, 1);
    // seconds: 60 small bars, the current second stands taller and brighter
    for (int i = 0; i < 60; i++) {
      bool lit = i <= t.tm_sec, now = (i == t.tm_sec);
      uint16_t c = now ? C_FG : (lit ? C_ACCENT : mix565(C_BG, C_FG, 34));
      g.fillRoundRect(40 + i * 4, now ? 184 : 188, 2, now ? 16 : 8, 1, c);
    }
  } else {
    g.text(T->fm, wifiUp() ? "WAITING FOR NETWORK TIME" : "NO TIME (OFFLINE)", 160, 34, C_WARN, 1);
  }
}

// A tapered hand: a blade from the centre to the tip plus a short tail behind it.
void drawHand(View& g, int cx, int cy, float deg, int len, int halfW, int tail, uint16_t col) {
  float a = deg * 0.0174533f, sn = sinf(a), cs = cosf(a);
  int tipx = cx + (int)(len * sn), tipy = cy - (int)(len * cs);
  int px = (int)(halfW * cs), py = (int)(halfW * sn);
  int tx = cx - (int)(tail * sn), ty = cy + (int)(tail * cs);
  g.fillTriangle(tipx, tipy, cx + px, cy + py, cx - px, cy - py, col);
  g.fillTriangle(tx, ty, cx + px, cy + py, cx - px, cy - py, col);
}

void clockAnalog(View& g, bool have, struct tm& t) {
  const int cx = 160, cy = 120, R = 102;
  // dial
  g.fillCircle(cx, cy, R, mix565(C_BG, C_ACCENT, 22));
  uint8_t keep = g.alpha;
  g.alpha = keep / 4;
  circ(g, cx, cy, R + 4, 2, C_ACCENT);
  g.alpha = keep;
  circ(g, cx, cy, R, 3, C_ACCENT);
  for (int i = 0; i < 60; i++) {   // ticks
    float a = i * 6 * 0.0174533f, sn = sinf(a), cs = cosf(a);
    bool hour = (i % 5 == 0);
    int r1 = R - (hour ? 17 : 10), r2 = R - 6;
    int x1 = cx + (int)(r1 * sn), y1 = cy - (int)(r1 * cs), x2 = cx + (int)(r2 * sn), y2 = cy - (int)(r2 * cs);
    if (hour) thickLine(g, x1, y1, x2, y2, 3, C_FG); else g.drawLine(x1, y1, x2, y2, mix565(C_BG, C_FG, 110));
  }
  for (int n = 1; n <= 12; n++) {   // numerals
    float a = n * 30 * 0.0174533f;
    int nx = cx + (int)((R - 33) * sinf(a)), ny = cy - (int)((R - 33) * cosf(a));
    g.text(T->fm, String(n), nx, ny + 6, mix565(C_BG, C_FG, 210), 1);
  }
  if (!have) {
    g.text(T->fm, wifiUp() ? "Waiting for network time" : "No time (offline)", cx, cy + 40, C_WARN, 1);
  } else {
    char s[16];   // date window
    fmtTime(s, sizeof(s), "%a %d", &t);
    for (char* p = s; *p; p++) *p = toupper((unsigned char)*p);
    g.fillRoundRect(cx - 34, cy + 30, 68, 22, 6, C_SELBG);
    rrect(g, cx - 34, cy + 30, 68, 22, 6, 1, mix565(C_BG, C_ACCENT, 160));
    g.text(T->fm, s, cx, cy + 46, C_FG, 1);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    float sec = t.tm_sec + tv.tv_usec / 1000000.0f;   // smooth sweep
    float minutes = t.tm_min + sec / 60.0f;
    float hr = (t.tm_hour % 12) + minutes / 60.0f;
    drawHand(g, cx, cy, hr * 30.0f, 50, 5, 10, C_FG);
    drawHand(g, cx, cy, minutes * 6.0f, 76, 4, 10, C_FG);
    float a = sec * 6.0f * 0.0174533f, sn = sinf(a), cs = cosf(a);
    thickLine(g, cx - (int)(18 * sn), cy + (int)(18 * cs), cx + (int)(86 * sn), cy - (int)(86 * cs), 2, C_ACCENT);
    g.fillCircle(cx - (int)(18 * sn), cy + (int)(18 * cs), 4, C_ACCENT);
  }
  g.fillCircle(cx, cy, 8, C_ACCENT);
  g.fillCircle(cx, cy, 3, C_BG);
}

void renderIdleClock(View& g) {
  struct tm t;
  bool have = timeOk && getTime(t);
  if (clockFace == 1) clockAnalog(g, have, t); else clockDigital(g, have, t);
  g.text(T->fs, "Turn the dial to wake", 160, 236, mix565(C_BG, C_DIM, 230), 1);
}

// ---- scene
extern uint32_t wsAutoOfflineAt;

uint32_t profBg = 0, profMain = 0, profBar = 0;   // microseconds per section, printed with the perf line

void renderScene(View& g) {
  uint32_t p0 = micros();
  g.tx = 0; g.ty = 0; g.alpha = 255;
  drawBackground(g);
  profBg += micros() - p0;
  if (screen == SCREEN_SPLASH) { renderSplash(g); return; }
  p0 = micros();
  float e = easeOutCubic((millis() - screenStart) / 320.0f);
  baseAlpha = (uint8_t)(40 + 215 * e);
  g.alpha = baseAlpha;
  g.ty = (int)((1 - e) * 14);
  switch (screen) {
    case SCREEN_MENU: renderHome(g); break;
    case SCREEN_CLOCK: renderIdleClock(g); break;
    case SCREEN_STATUS: renderStatus(g); break;
    case SCREEN_TIMER: renderTimer(g); break;
    case SCREEN_KEYBOARD: renderKeyboard(g); break;
    case SCREEN_CONNECTING: renderConnecting(g); break;
    case SCREEN_PAIR: renderPair(g); break;
    case SCREEN_WIFI_SETUP:
      if (wsAutoOfflineAt && millis() >= toastStart + toastDur)
        renderList(g, String("Offline mode in ") + max(0, (int)((int32_t)(wsAutoOfflineAt - millis()) / 1000)) + " s - turn or press to stay");
      else
        renderList(g, "Turn: select   Press: choose");
      break;
    case SCREEN_SCAN: renderList(g, "Turn: select   Press: choose   Hold: back"); break;
    case SCREEN_WIFI_MENU: renderList(g, dialEdit ? "Turn: set 1-10 (10 = most sensitive)   Press: save" : "Turn: select   Press: choose"); break;
    case SCREEN_CAST_MENU: renderList(g, castMenuHint()); break;
    case SCREEN_CAST_MUSIC: castRenderMusic(g); break;
    default: break;
  }
  g.alpha = 255; g.ty = 0; baseAlpha = 255;
  profMain += micros() - p0;
  if (screen == SCREEN_CLOCK) return;   // the idle clock has no top bar or notifications: just the time
  p0 = micros();
  drawTopBar(g);
  drawToast(g);
  if (busyMsg.length()) drawBusy(g);
  profBar += micros() - p0;
}

// ---- per-frame state + strip pump
void fillRows();

void prepareFrame() {
  // Easing is time-based, so animations take the same wall-clock time at 10 fps or 30 fps.
  static uint32_t lastPrep = 0;
  uint32_t nowMs = millis();
  float dt = lastPrep ? (nowMs - lastPrep) / 1000.0f : 0.03f;
  lastPrep = nowMs;
  if (dt > 0.25f) dt = 0.25f;
  float kCard = 1 - expf(-dt * 13), kSel = 1 - expf(-dt * 15), kScroll = 1 - expf(-dt * 13);
  float kRing = 1 - expf(-dt * 5), kKey = 1 - expf(-dt * 24);

  if (screen != lastScreen) {
    lastScreen = screen;
    screenStart = millis() - (entryFast ? 230 : 0);   // waking from the clock: almost no fade, the panel is just there
    entryFast = false;
    sCard.snap(selected);
    sSel.snap(rowSel);
    sScroll.snap(0);
  }
  struct tm t;
  timeOk = getTime(t);
  if (timeOk) { char b[8]; fmtTime(b, sizeof(b), "%H:%M", &t); clockStr = b; }
  if (wifiUp()) { int r = WiFi.RSSI(); wifiBars = r > -55 ? 4 : (r > -65 ? 3 : (r > -75 ? 2 : 1)); } else wifiBars = 0;
  // Background particles rest while you interact: that way only the part of the screen that is animating
  // has to be redrawn and sent to the display, which keeps the UI responsive.
  if ((animBg || screen == SCREEN_SPLASH) && nowMs - lastInputMs > 900 && nowMs - screenStart > 500) stepParticles(dt);
  if (screen == SCREEN_KEYBOARD) {
    int x, y, w, h;
    kbCellRect(kbSel, x, y, w, h);
    kbHX += (x - kbHX) * kKey;
    kbHY += (y - kbHY) * kKey;
  }
  // carousel (wraps the short way round)
  int n = itemCount();
  sCard.t = selected;
  float d = sCard.t - sCard.v;
  if (n >= 6) { if (d > n / 2.0f) sCard.v += n; else if (d < -n / 2.0f) sCard.v -= n; }
  sCard.step(kCard);
  // lists
  if (screen == SCREEN_WIFI_SETUP || screen == SCREEN_SCAN || screen == SCREEN_WIFI_MENU || screen == SCREEN_CAST_MENU) {
    fillRows();
    sSel.t = rowSel;
    sScroll.t = constrain(rowSel - 2, 0, max(0, rowCount - LIST_VIS));
    sSel.step(kSel);
    sScroll.step(kScroll);
  }
  // gauges
  sRing[0].t = max(0, pc.cpu); sRing[1].t = max(0, pc.ram); sRing[2].t = pc.battery >= 0 ? pc.battery : 100;
  for (auto& s : sRing) s.step(kRing);
}

void renderFrame(bool force = false) {
  static uint32_t last = 0;
  uint32_t now = millis();
  if (!force && now - last < 28) return;
  last = now;
  if (!gv) return;
  if (screen == SCREEN_CAST_VIDEO) return;   // the video path draws straight on the TFT
  static uint32_t statT = 0, frames = 0, gapMax = 0, prevEnd = 0, pushed = 0;
  static uint64_t drawUs = 0, pushUs = 0, prepUs = 0;
  uint32_t t0 = micros();
  prepareFrame();
  prepUs += micros() - t0;
  for (int s = 0; s < STRIPS; s++) {
    uint32_t a = micros();
    gv->setStrip(s * STRIP_H);
    renderScene(*gv);
    // Hash every row; only rows that differ from what is already on the display are sent (in merged runs).
    bool changed[STRIP_H];
    for (int r = 0; r < STRIP_H; r++) {
      const uint32_t* w = (const uint32_t*)(gv->buf() + r * SCR_W);
      uint32_t h = 2166136261u;
      for (int i = 0; i < SCR_W / 2; i++) h = (h ^ w[i]) * 16777619u;
      changed[r] = (h != rowHash[s * STRIP_H + r]);
      rowHash[s * STRIP_H + r] = h;
    }
    uint32_t b = micros();
    drawUs += b - a;
    int r = 0;
    while (r < STRIP_H) {
      if (!changed[r]) { r++; continue; }
      int first = r, last = r;
      for (;;) {   // extend the run over small gaps: one bigger transfer beats several small ones
        int n = last + 1;
        while (n < STRIP_H && !changed[n] && n - last <= 3) n++;
        if (n < STRIP_H && changed[n]) last = n; else break;
      }
      tft.startWrite();
      tft.setAddrWindow(0, s * STRIP_H + first, SCR_W, last - first + 1);
      tft.writePixels(gv->buf() + first * SCR_W, SCR_W * (last - first + 1));
      tft.endWrite();
      pushed += last - first + 1;
      r = last + 1;
    }
    pushUs += micros() - b;
  }
  // Performance log (serial, 115200): fps, time spent drawing vs pushing to the TFT, longest stall between frames.
  frames++;
  uint32_t endMs = millis();
  if (prevEnd && endMs - prevEnd > gapMax) gapMax = endMs - prevEnd;
  prevEnd = endMs;
  if (endMs - statT >= 2000 && frames) {
    Serial.printf("[perf] screen=%d fps=%.1f prep=%luus draw=%luus push=%luus rows/frame=%.0f longest_gap=%lums heap=%u/%u\n",
                  (int)screen, frames * 1000.0f / (endMs - statT), (unsigned long)(prepUs / frames), (unsigned long)(drawUs / frames),
                  (unsigned long)(pushUs / frames), (float)pushed / frames, (unsigned long)gapMax,
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    Serial.printf("[prof] per frame: background=%luus scene=%luus topbar+toast=%luus  dial-noise-edges-rejected=%lu\n",
                  (unsigned long)(profBg / frames), (unsigned long)(profMain / frames), (unsigned long)(profBar / frames),
                  (unsigned long)encGlitches);
    profBg = profMain = profBar = 0;
    statT = endMs; frames = 0; gapMax = 0; pushed = 0; drawUs = pushUs = prepUs = 0;
  }
}

// Show a spinner overlay and push it to the screen right now (used before blocking network calls).
void busy(const String& msg) { busyMsg = msg; renderFrame(true); }
void unbusy() { busyMsg = ""; }

// ================================================================ NETWORK (background worker)
// All PC communication runs on a worker task, so an unreachable PC (connect timeouts, the PC search) can never
// freeze the screen. The worker owns agentHost/agentPort and writes only into `ns` (under nsMux); the UI thread
// picks results up in applyNetResults() and does all drawing and state changes itself.
String hmacHex(const String& key, const String& msg) {
  uint8_t out[32];
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                  (const uint8_t*)key.c_str(), key.length(),
                  (const uint8_t*)msg.c_str(), msg.length(), out);
  String hex;
  char b[3];
  for (int i = 0; i < 32; i++) { snprintf(b, sizeof(b), "%02x", out[i]); hex += b; }
  return hex;
}

String netErr;   // worker-only: why the last request failed

// Broadcast a nonce; only a host that answers with HMAC(token, nonce) is trusted.
bool discoverAgent() {
  WiFiUDP udp;
  if (!udp.begin(DISCOVERY_PORT + 1)) return false;
  bool sawOtherToken = false;          // a Desk Pod PC app answered, but with a different token than ours
  for (int attempt = 0; attempt < 3; attempt++) {
    char nonce[17];
    snprintf(nonce, sizeof(nonce), "%08x%08x", (unsigned)esp_random(), (unsigned)esp_random());
    String expected = hmacHex(API_TOKEN, nonce);
    udp.beginPacket(WiFi.broadcastIP(), DISCOVERY_PORT);
    udp.print(String("DPD1:") + nonce);
    udp.endPacket();
    uint32_t t0 = millis();
    while (millis() - t0 < 1200) {
      int n = udp.parsePacket();
      if (n > 0) {
        char buf[128];
        int len = udp.read(buf, sizeof(buf) - 1);
        buf[len > 0 ? len : 0] = 0;
        String r(buf);                       // DPA1:<port>:<hmac>
        int c = r.indexOf(':', 5);
        if (r.startsWith("DPA1:") && c > 5 && r.substring(c + 1) == expected) {
          int p = r.substring(5, c).toInt();
          agentPort = (p > 0 && p < 65536) ? p : AGENT_PORT;
          agentHost = udp.remoteIP().toString();
          Serial.printf("Agent found at %s:%u\n", agentHost.c_str(), agentPort);
          udp.stop();
          authFails = 0;
          return true;
        }
        if (r.startsWith("DPA1:") && c > 5) sawOtherToken = true;
      }
      delay(10);
    }
  }
  udp.stop();
  if (sawOtherToken) pairRequested = true;   // the PC app was reinstalled or replaced: pair again
  return false;
}

String snapshotCfgHost() {   // cfgHost is edited on the UI thread
  String h;
  xSemaphoreTake(nsMux, portMAX_DELAY);
  h = cfgHost;
  xSemaphoreGive(nsMux);
  return h;
}

bool ensureAgent(const String& manual) {
  if (manual.length()) { agentHost = manual; agentPort = AGENT_PORT; return true; }
  if (agentHost.length()) return true;
  return discoverAgent();
}

// Lets the video/equalizer tasks (other threads) know where the agent is.
void publishAgent() {
  xSemaphoreTake(nsMux, portMAX_DELAY);
  strlcpy(agentHostSafe, agentHost.c_str(), sizeof(agentHostSafe));
  agentPortSafe = agentPort;
  xSemaphoreGive(nsMux);
}

// Worker only. Returns HTTP status (>0) or <=0 on transport error; netErr is set on failure.
int agentRequestInner(bool post, const char* path, const String& payload, String& resp) {
  pcLinkOk = false;
  if (simDown) { delay(3600); netErr = "PC agent not found"; return -1; }   // test switch: behave like an unreachable PC
  if (agentReset) { agentHost = ""; agentReset = false; }
  if (!wifiUp()) { netErr = "No Wi-Fi"; return -1; }
  if (!apiToken[0]) { netErr = "Not paired"; return -1; }     // no PC token: do not even look for a PC
  String manual = snapshotCfgHost();
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!ensureAgent(manual)) { netErr = "PC agent not found"; return -1; }
    publishAgent();
    HTTPClient http;
    http.setConnectTimeout(2000);
    http.setTimeout(5000);
    if (!http.begin(String("http://") + agentHost + ":" + agentPort + path)) { netErr = "bad URL"; return -1; }
    http.addHeader("Authorization", String("Bearer ") + API_TOKEN);
    int code;
    if (post) { http.addHeader("Content-Type", "application/json"); code = http.POST(payload); }
    else      { code = http.GET(); }
    if (code > 0) {
      resp = http.getString();
      http.end();
      pcLinkOk = (code == 200);
      if (code == 401) { if (++authFails >= 2) pairRequested = true; }   // token rejected: pair again
      else authFails = 0;
      return code;
    }
    netErr = http.errorToString(code);
    http.end();
    if (manual.length()) return code;   // manual host: don't rediscover
    agentHost = "";                      // auto mode: rediscover and retry once
  }
  return -1;
}

int agentRequest(bool post, const char* path, const String& payload, String& resp) {
  uint32_t t0 = millis();
  int r = agentRequestInner(post, path, payload, resp);
  Serial.printf("[net] %s %s -> %d in %lu ms\n", post ? "POST" : "GET", path, r, (unsigned long)(millis() - t0));
  return r;
}

// ---- custom icons: stored in flash, downloaded by the worker
String iconPathFor(const char* id, const char* ih) { return String("/i_") + id + "_" + ih + ".bin"; }

bool downloadIcon(const char* id, const char* ih) {
  if (!fsOk || !agentHost.length()) return false;
  HTTPClient http;
  http.setConnectTimeout(2000);
  http.setTimeout(4000);
  if (!http.begin(String("http://") + agentHost + ":" + agentPort + "/api/icon/" + id)) return false;
  http.addHeader("Authorization", String("Bearer ") + API_TOKEN);
  if (http.GET() != 200 || http.getSize() != ICON_BYTES) { http.end(); return false; }
  String path = iconPathFor(id, ih), tmp = path + ".tmp";
  File f = LittleFS.open(tmp, "w");
  if (!f) { http.end(); return false; }
  WiFiClient* s = http.getStreamPtr();
  uint8_t buf[256];
  int left = ICON_BYTES;
  uint32_t t0 = millis();
  while (left > 0 && millis() - t0 < 4000) {
    int n = s->readBytes(buf, min(left, (int)sizeof(buf)));
    if (n <= 0) break;
    f.write(buf, n);
    left -= n;
  }
  f.close();
  http.end();
  if (left != 0) { LittleFS.remove(tmp); return false; }
  LittleFS.remove(path);
  LittleFS.rename(tmp, path);
  Serial.printf("[icon] stored %s\n", path.c_str());
  return true;
}

// Remove stored icons that no longer belong to any action (deleted actions, replaced images). UI thread.
void cleanupIcons() {
  if (!fsOk) return;
  String stale[16];
  int cnt = 0;
  File root = LittleFS.open("/");
  for (File e = root.openNextFile(); e && cnt < 16; e = root.openNextFile()) {
    String name = e.name();
    if (name.startsWith("/")) name.remove(0, 1);
    if (!name.startsWith("i_")) continue;
    bool keep = false;
    for (int i = 0; i < actionCount; i++) if (name == iconFilePath(actions[i]).substring(1)) keep = true;
    if (!keep) stale[cnt++] = "/" + name;
  }
  root.close();
  for (int i = 0; i < cnt; i++) LittleFS.remove(stale[i]);
}

// ---- jobs
void doListJob(bool force) {
  String body;
  int code = agentRequest(false, "/api/actions", "", body);
  StageAction tmp[MAX_ACTIONS];
  int n = 0, rev = -1;
  char err[56] = "";
  bool ok = false;
  if (code == 200) {
    JsonDocument doc;
    if (deserializeJson(doc, body)) {
      strlcpy(err, "bad JSON", sizeof(err));
    } else {
      rev = doc["rev"] | -1;
      for (JsonObject a : doc["actions"].as<JsonArray>()) {
        if (n >= MAX_ACTIONS) break;
        strlcpy(tmp[n].id,   a["id"]   | "", sizeof(tmp[n].id));
        strlcpy(tmp[n].name, a["name"] | "", sizeof(tmp[n].name));
        strlcpy(tmp[n].type, a["type"] | "", sizeof(tmp[n].type));
        strlcpy(tmp[n].icon, a["icon"] | "auto", sizeof(tmp[n].icon));
        strlcpy(tmp[n].ih,   a["ih"]   | "", sizeof(tmp[n].ih));
        if (tmp[n].id[0]) n++;
      }
      ok = true;
    }
  } else if (code > 0) {
    snprintf(err, sizeof(err), "HTTP %d%s", code, code == 401 ? " (wrong token)" : "");
  } else {
    strlcpy(err, netErr.c_str(), sizeof(err));
  }
  if (ok && fsOk) {   // fetch any custom icons that are not in flash yet (a few per round)
    int budget = 3;
    for (int i = 0; i < n && budget > 0; i++) {
      if (strcmp(tmp[i].icon, "custom") != 0 || !tmp[i].ih[0]) continue;
      if (LittleFS.exists(iconPathFor(tmp[i].id, tmp[i].ih))) continue;
      budget--;
      downloadIcon(tmp[i].id, tmp[i].ih);
    }
  }
  xSemaphoreTake(nsMux, portMAX_DELAY);
  ns.listReady = true; ns.listOk = ok; ns.listForced = force; ns.listRev = rev; ns.listCount = n;
  memcpy(ns.list, tmp, sizeof(StageAction) * n);
  strlcpy(ns.listErr, err, sizeof(ns.listErr));
  xSemaphoreGive(nsMux);
  jobListPending = false;
}

void doStatusJob() {
  String body;
  int code = agentRequest(false, "/api/status", "", body);
  JsonDocument d;
  bool ok = (code == 200) && !deserializeJson(d, body);
  xSemaphoreTake(nsMux, portMAX_DELAY);
  ns.statusReady = true; ns.statusOk = ok;
  if (ok) {
    ns.cpu = d["cpu"] | -1;
    ns.ram = d["ram"] | -1;
    ns.battery = d["battery"].is<int>() ? d["battery"].as<int>() : -1;
    ns.charging = d["charging"] | false;
  }
  xSemaphoreGive(nsMux);
  jobStatusPending = false;
}

void doExecJob(const NetJob& j) {
  JsonDocument req;
  req["id"] = j.id;
  String payload, resp;
  serializeJson(req, payload);
  int code = agentRequest(true, "/api/execute", payload, resp);
  char msg[64] = "";
  if (code == 200) {
    JsonDocument ok;
    if (!deserializeJson(ok, resp) && ok["message"].is<const char*>()) strlcpy(msg, ok["message"] | "", sizeof(msg));
  } else if (code > 0) {
    JsonDocument res;
    snprintf(msg, sizeof(msg), "HTTP %d", code);
    if (!deserializeJson(res, resp) && res["error"].is<const char*>()) strlcpy(msg, res["error"] | "", sizeof(msg));
  } else {
    strlcpy(msg, netErr.c_str(), sizeof(msg));
  }
  xSemaphoreTake(nsMux, portMAX_DELAY);
  ns.execReady = true; ns.execCode = code;
  strlcpy(ns.execMsg, msg, sizeof(ns.execMsg));
  strlcpy(ns.execName, j.name, sizeof(ns.execName));
  xSemaphoreGive(nsMux);
  jobExecPending = false;
}

void doInfoJob() {
  String body;
  int code = agentRequest(false, "/api/cast/info", "", body);
  JsonDocument d;
  bool ok = (code == 200) && !deserializeJson(d, body);
  xSemaphoreTake(nsMux, portMAX_DELAY);
  ns.infoReady = true;
  ns.infoOk = ok;
  if (ok) {
    strlcpy(ns.infoTitle, d["title"] | "", sizeof(ns.infoTitle));
    ns.infoVolume = d["volume"] | -1;
    strlcpy(ns.infoSource, d["settings"]["source"] | "screen", sizeof(ns.infoSource));
    ns.infoDelay = d["settings"]["video_delay_ms"] | 250;
    strlcpy(ns.infoPreset, d["settings"]["preset"] | "balanced", sizeof(ns.infoPreset));
    ns.infoVideo = d["video"] | true;
    ns.infoAudio = d["audio"] | true;
  }
  xSemaphoreGive(nsMux);
  jobInfoPending = false;
}

void doCmdJob(const NetJob& j) {
  String resp;
  int code = agentRequest(true, j.path, j.body, resp);
  char msg[64] = "";
  int vol = -1, delay = -1;
  char src[24] = "", preset[12] = "";
  JsonDocument d;
  bool parsed = code > 0 && !deserializeJson(d, resp);
  if (code == 200 && parsed) {
    vol = d["volume"] | -1;
    delay = d["video_delay_ms"] | -1;
    strlcpy(src, d["source"] | "", sizeof(src));
    strlcpy(preset, d["preset"] | "", sizeof(preset));
  } else if (code > 0) {
    snprintf(msg, sizeof(msg), "HTTP %d", code);
    if (parsed && d["error"].is<const char*>()) strlcpy(msg, d["error"] | "", sizeof(msg));
  } else {
    strlcpy(msg, netErr.c_str(), sizeof(msg));
  }
  xSemaphoreTake(nsMux, portMAX_DELAY);
  ns.cmdReady = true; ns.cmdCode = code; ns.cmdVolume = vol; ns.cmdDelay = delay;
  strlcpy(ns.cmdMsg, msg, sizeof(ns.cmdMsg));
  strlcpy(ns.cmdTag, j.name, sizeof(ns.cmdTag));
  strlcpy(ns.cmdSource, src, sizeof(ns.cmdSource));
  strlcpy(ns.cmdPreset, preset, sizeof(ns.cmdPreset));
  xSemaphoreGive(nsMux);
  jobCmdPending = false;
}

void netTask(void*) {
  NetJob j;
  for (;;) {
    if (xQueueReceive(netQueue, &j, portMAX_DELAY) != pdTRUE) continue;
    if (j.kind == J_LIST) doListJob(j.force);
    else if (j.kind == J_STATUS) doStatusJob();
    else if (j.kind == J_INFO) doInfoJob();
    else if (j.kind == J_CMD) doCmdJob(j);
    else doExecJob(j);
  }
}

void initNet() {
  nsMux = xSemaphoreCreateMutex();
  netQueue = xQueueCreate(4, sizeof(NetJob));
  xTaskCreatePinnedToCore(netTask, "net", 12288, NULL, 1, NULL, 0);
}

// Returns false when a job of that kind is already running (or the worker isn't up).
bool queueJob(JobKind kind, bool force = false, const char* id = "", const char* name = "", const char* path = "", const char* body = "") {
  if (!netQueue) return false;
  volatile bool* pending = kind == J_LIST ? &jobListPending : (kind == J_STATUS ? &jobStatusPending :
                           (kind == J_EXEC ? &jobExecPending : (kind == J_INFO ? &jobInfoPending : &jobCmdPending)));
  if (*pending) return false;
  NetJob j;
  memset(&j, 0, sizeof(j));
  j.kind = kind;
  j.force = force;
  strlcpy(j.id, id, sizeof(j.id));
  strlcpy(j.name, name, sizeof(j.name));
  strlcpy(j.path, path, sizeof(j.path));
  strlcpy(j.body, body, sizeof(j.body));
  *pending = true;
  if (xQueueSend(netQueue, &j, 0) != pdTRUE) { *pending = false; return false; }
  return true;
}

// ================================================================ ACTIONS / HOME (UI thread)
void applyList(NetState& r) {
  if (r.listOk) {
    pcOnline = true;
    lastError = "";
    bool changed = !fetchedOnce || r.listRev < 0 || r.listRev != actionsRev;
    if (changed) {
      String prevId = (selected < actionCount) ? String(actions[selected].id) : "";
      int oldSel = selected, oldCount = actionCount;
      for (int i = 0; i < r.listCount; i++) {
        strlcpy(actions[i].id, r.list[i].id, sizeof(actions[i].id));
        strlcpy(actions[i].name, r.list[i].name, sizeof(actions[i].name));
        strlcpy(actions[i].type, r.list[i].type, sizeof(actions[i].type));
        strlcpy(actions[i].icon, r.list[i].icon, sizeof(actions[i].icon));
        strlcpy(actions[i].ih, r.list[i].ih, sizeof(actions[i].ih));
      }
      actionCount = r.listCount;
      selected = 0;
      for (int i = 0; i < actionCount; i++) if (prevId == actions[i].id) selected = i;   // keep position
      if (prevId.length() == 0 && oldSel >= actionCount && fetchedOnce)
        selected = actionCount + (oldSel - oldCount);   // a built-in card (Settings...) was selected: stay on it
      if (selected != oldSel || !fetchedOnce) sCard.snap(selected);
      if (selected != oldSel) Serial.printf("[list] selection moved %d -> %d after a list change\n", oldSel, selected);
      actionsRev = r.listRev;
      fetchedOnce = true;
      cleanupIcons();
    }
    for (int i = 0; i < actionCount; i++) {   // (re)check the icon files, also when the list itself didn't change
      if (changed) actions[i].iconId = computeActionIcon(i);
      actions[i].iconReady = fsOk && !strcmp(actions[i].icon, "custom") && actions[i].ih[0] &&
                             LittleFS.exists(iconFilePath(actions[i]));
    }
    if (refreshRequested) setStatus(changed ? String("Loaded ") + actionCount + " actions" : String("Up to date"), C_OK);
    if (!greeted) { greeted = true; speak("Hello. Desk pod is ready."); }
    nextListAt = millis() + 4000;
  } else {
    pcOnline = false;
    lastError = r.listErr;
    if (refreshRequested) setStatus(lastError.length() ? lastError : "PC not reachable", C_BAD);
    if (!greeted) { greeted = true; speak("Hello. I cannot reach the PC yet."); }
    nextListAt = millis() + 12000;   // retry quietly in the background
  }
  refreshRequested = false;
}

void applyNetResults() {
  if (!nsMux || xSemaphoreTake(nsMux, 0) != pdTRUE) return;
  if (ns.listReady) { ns.listReady = false; applyList(ns); }
  if (ns.statusReady) {
    ns.statusReady = false;
    pc.ok = ns.statusOk;
    if (ns.statusOk) { pc.cpu = ns.cpu; pc.ram = ns.ram; pc.battery = ns.battery; pc.charging = ns.charging; }
    pcOnline = ns.statusOk;
    nextStatusAt = millis() + (ns.statusOk ? 3000 : 8000);
  }
  if (ns.execReady) {
    ns.execReady = false;
    if (ns.execCode == 200) {
      String m = String(ns.execName);
      if (ns.execMsg[0]) m += String(": ") + ns.execMsg;   // e.g. "Volume up: Volume 80%"
      else m = String("Done: ") + m;
      setStatus(m, C_OK);
    } else if (ns.execCode > 0) {
      setStatus(ns.execMsg, C_BAD, 4000);
      speak("That did not work.");
    } else {
      setStatus(ns.execMsg[0] ? ns.execMsg : "PC not reachable", C_BAD, 4000);
      speak("I cannot reach the PC.");
      pcOnline = false;
    }
  }
  if (ns.infoReady) { ns.infoReady = false; castOnInfo(ns); }
  if (ns.cmdReady) { ns.cmdReady = false; castOnCmd(ns); }
  xSemaphoreGive(nsMux);
}

// Ask the worker for fresh data when it is due. Never blocks.
void scheduleNet() {
  if (!wifiUp()) { pcOnline = false; return; }
  uint32_t now = millis();
  if (screen == SCREEN_MENU && now >= nextListAt && queueJob(J_LIST)) nextListAt = now + 60000;   // real time set when the result arrives
  if (screen == SCREEN_STATUS && now >= nextStatusAt && queueJob(J_STATUS)) nextStatusAt = now + 60000;
}

void refreshActions() {
  if (!wifiUp()) { setStatus("No Wi-Fi - still reconnecting", C_BAD); return; }
  if (jobListPending) { setStatus("Already refreshing...", C_WARN); return; }
  refreshRequested = true;
  setStatus("Refreshing...", C_WARN, 15000);
  queueJob(J_LIST, true);
}

void openWifiMenu(const String& msg);
void openStatus();
void openTimer();

void runAction(Action& a) {
  if (jobExecPending) { setStatus("Still working on the last action...", C_WARN); return; }
  const char* verb = !strcmp(a.type, "website") ? "Opening " : (!strcmp(a.type, "app") ? "Launching " : "Running ");
  speak(String(verb) + a.name);
  if (!wifiUp()) {
    setStatus("No Wi-Fi", C_BAD, 4000);
    speak("I cannot reach the PC.");
    return;
  }
  setStatus(String(verb) + a.name + "...", C_WARN, 15000);
  queueJob(J_EXEC, false, a.id, a.name);
}

void runSelected() {
  if (selected < actionCount) { runAction(actions[selected]); return; }
  switch (selected - actionCount) {
    case BI_STATUS:   openStatus(); break;
    case BI_FOCUS:    openTimer(); break;
    case BI_TIME: {
      struct tm t;
      if (getTime(t)) {
        char b[40];
        fmtTime(b, sizeof(b), "%I:%M %p, %a %d %b", &t);
        setStatus(b, C_OK, 4000);
      } else {
        setStatus(wifiUp() ? "Time not synced yet" : "Time unavailable offline", C_BAD, 4000);
      }
      speak(timeSpeech());
      break;
    }
    case BI_CAST:     castOpenMenu(); break;
    default:          openWifiMenu(""); break;
  }
}

void enterMenu(bool offline = false) {
  screen = SCREEN_MENU;
  lastInputMs = millis();   // the idle-clock countdown starts now
  nextListAt = 0;   // fetch the action list right away (in the background)
  if (offline) {
    greeted = true;
    setStatus("Offline - clock, timer and settings still work", C_WARN, 6000);
    speak("Offline mode.");
  }
}

void leaveToMenu() {
  screen = SCREEN_MENU;
  lastInputMs = millis();
  clearToast();
  flushEncoder();
}

// ================================================================ WI-FI CONNECT / SETUP / SCAN
bool sawNoSsid = false, sawFail = false;

void startConnect() {
  screen = SCREEN_CONNECTING;
  offlineMode = false;
  sawNoSsid = sawFail = false;
  connectedAt = 0;
  clearToast();
  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);          // no radio power-save: replies arrive in ~30 ms instead of ~300 ms (the UI waits on them)
  WiFi.setAutoReconnect(true);
  agentReset = true;
  WiFi.begin(cfgSsid.c_str(), cfgPass.c_str());
  connectStart = millis();
  Serial.printf("Connecting to '%s'\n", cfgSsid.c_str());
}

void openWifiSetup(const String& msg, bool autoOffline);

void tickConnecting() {
  wl_status_t st = WiFi.status();
  if (st == WL_NO_SSID_AVAIL) sawNoSsid = true;
  if (st == WL_CONNECT_FAILED) sawFail = true;
  if (connectedAt) {                       // show "Connected" briefly, then continue
    if (millis() - connectedAt > 900) { if (!apiToken[0] && !pairSkipped) enterPair(); else enterMenu(); }
    return;
  }
  if (st == WL_CONNECTED) {
    Serial.printf("Connected, IP %s\n", WiFi.localIP().toString().c_str());
    syncTime();
    playSound(SND_CONNECT);
    connectedAt = millis();
    return;
  }
  if (millis() - connectStart > CONNECT_TIMEOUT_MS) {
    speak("Wi-Fi connection failed.");
    openWifiSetup(sawFail ? "Wrong password?" : (sawNoSsid ? "Network not found" : "Could not connect"), true);
  }
}

enum { WS_SCAN, WS_SSID, WS_PASS, WS_SAVE, WS_ONCE, WS_OFFLINE, WS_DEFAULTS, WS_COUNT };
int wsSel = 0;
uint32_t wsAutoOfflineAt = 0;

String wsLabel(int i) {
  switch (i) {
    case WS_SCAN: return "Scan networks";
    case WS_SSID: return String("SSID: ") + cfgSsid;
    case WS_PASS: { String m; for (unsigned k = 0; k < cfgPass.length() && k < 12; k++) m += '*'; return String("Pass: ") + (cfgPass.length() ? m : "(none)"); }
    case WS_SAVE: return "Connect & save";
    case WS_ONCE: return "Connect (no save)";
    case WS_OFFLINE: return "Offline mode";
    default: return "Defaults";
  }
}

void openWifiSetup(const String& msg, bool autoOffline) {
  screen = SCREEN_WIFI_SETUP;
  WiFi.disconnect(true);      // stop the retry loop so scanning and typing aren't disturbed
  WiFi.mode(WIFI_STA);
  wsSel = autoOffline ? WS_SCAN : WS_SSID;
  clearToast();
  if (msg.length()) setStatus(msg, C_BAD, 6000);
  wsAutoOfflineAt = autoOffline ? millis() + AUTO_OFFLINE_MS : 0;
  flushEncoder();
}

void goOffline() {
  offlineMode = true;
  wsAutoOfflineAt = 0;
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  if (cfgSsid.length()) WiFi.begin(cfgSsid.c_str(), cfgPass.c_str());  // keep trying in the background
  actionCount = 0;
  fetchedOnce = false;
  lastError = "";
  selected = 0;
  sCard.snap(0);
  enterMenu(true);
}

void tickWifiSetup() {
  if (wsAutoOfflineAt && (int32_t)(millis() - wsAutoOfflineAt) >= 0) goOffline();
}

struct Net { char ssid[33]; int rssi; bool secure; };
Net nets[12];
int netCount = 0, scanSel = 0;
Screen scanReturn = SCREEN_WIFI_SETUP;

void doScan() {
  busy("Scanning Wi-Fi...");
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
  int n = WiFi.scanNetworks(false, false);
  netCount = 0;
  for (int i = 0; i < n && netCount < 12; i++) {
    String s = WiFi.SSID(i);
    if (!s.length()) continue;
    bool dup = false;
    for (int k = 0; k < netCount; k++) if (s == nets[k].ssid) { dup = true; break; }
    if (dup) continue;
    strlcpy(nets[netCount].ssid, s.c_str(), sizeof(nets[netCount].ssid));
    nets[netCount].rssi = WiFi.RSSI(i);
    nets[netCount].secure = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
    netCount++;
  }
  WiFi.scanDelete();
  for (int i = 1; i < netCount; i++) {      // strongest first
    Net x = nets[i];
    int j = i - 1;
    while (j >= 0 && nets[j].rssi < x.rssi) { nets[j + 1] = nets[j]; j--; }
    nets[j + 1] = x;
  }
  scanSel = 0;
  unbusy();
  flushEncoder();
  if (netCount == 0) setStatus("No networks found (2.4 GHz only)", C_WARN, 4000);
}

int scanItems() { return netCount + 2; }   // networks, then "Rescan", "Back"

void openScan(Screen back) {
  scanReturn = back;
  screen = SCREEN_SCAN;
  clearToast();
  doScan();
}

// ================================================================ STATUS SCREEN
void openStatus() {
  screen = SCREEN_STATUS;
  clearToast();
  pc.ok = false;
  nextStatusAt = 0;   // read it in the background
  for (auto& s : sRing) s.snap(0);
  flushEncoder();
}

void speakSummary() {   // short sentences, queued one by one: SAM copes badly with long text
  speak(timeSpeech());
  if (pc.ok) {
    speak(String("C P U at ") + numWords(constrain(pc.cpu, 0, 100)) + " percent.");
    speak(String("Memory at ") + numWords(constrain(pc.ram, 0, 100)) + " percent.");
    if (pc.battery >= 0) speak(String("Battery at ") + numWords(constrain(pc.battery, 0, 100)) + " percent.");
  } else {
    speak("The PC is not reachable.");
  }
}

// ================================================================ FOCUS TIMER
void openTimer() {
  screen = SCREEN_TIMER;
  tmState = TM_SET;
  clearToast();
  flushEncoder();
}

void tickTimer() {
  if (tmState != TM_RUN) return;
  uint32_t elapsed = millis() - tmStart;
  if (elapsed >= tmDurMs) {
    tmState = TM_DONE;
    playSound(SND_ALARM);
    speak("Time is up. Take a break.");
    return;
  }
  int remain = (tmDurMs - elapsed + 999) / 1000;
  if (!tmWarned && remain == 60 && tmDurMs > 120000) { tmWarned = true; speak("One minute left."); }
}

void timerPress() {
  if (tmState == TM_SET) {
    tmState = TM_RUN;
    tmDurMs = (uint32_t)TM_PRESETS[tmIdx] * 60000UL;
    tmStart = millis();
    tmWarned = false;
    speak(String("Focus started. ") + numWords(TM_PRESETS[tmIdx]) + (TM_PRESETS[tmIdx] == 1 ? " minute." : " minutes."));
  } else {
    tmState = TM_SET;
  }
}

void timerTurn(int steps) {
  if (tmState != TM_SET) return;
  tmIdx = constrain(tmIdx + (steps > 0 ? 1 : -1), 0, (int)TM_PRESET_COUNT - 1);
}

// ================================================================ SETTINGS MENU
enum { WM_SCAN, WM_SSID, WM_PASS, WM_HOST, WM_SOUND, WM_VOICE, WM_TONE, WM_SPEED, WM_DIAL, WM_THEME, WM_ANIM, WM_IDLE, WM_FACE,
       WM_ZONE, WM_SAVE, WM_ONCE, WM_PAIR, WM_RESET, WM_BACK, WM_COUNT };
int wmSel = 0;

String wmLabel(int i) {
  switch (i) {
    case WM_SCAN: return "Scan networks";
    case WM_SSID: return String("SSID: ") + cfgSsid;
    case WM_PASS: { String m; for (unsigned k = 0; k < cfgPass.length() && k < 12; k++) m += '*'; return String("Pass: ") + (cfgPass.length() ? m : "(none)"); }
    case WM_HOST: return String("PC address: ") + (cfgHost.length() ? cfgHost : "auto");
    case WM_SOUND: return String("Sound: ") + SND_NAMES[soundLevel];
    case WM_VOICE: return String("Voice: ") + (voiceOn ? "On" : "Off");
    case WM_TONE: return String("Voice tone: ") + VOICE_NAMES[vType];
    case WM_SPEED: return String("Voice speed: ") + SPEED_NAMES[vSpeed];
    case WM_DIAL: return dialEdit ? String("Dial: <  ") + dialLevel + " / 10  >" : String("Dial: ") + dialLevel + " / 10";
    case WM_THEME: return String("Theme: ") + T->name;
    case WM_ANIM: return String("Background: ") + (animBg ? "Animated" : "Still");
    case WM_IDLE: return String("Idle clock: ") + IDLE_NAMES[idleIdx];
    case WM_FACE: return String("Clock face: ") + (clockFace ? "Analog" : "Digital");
    case WM_ZONE: { String z = cfgTz; if (!z.length() || (z[0] != '-' && z[0] != '+')) z = "+" + z; return String("Time zone: UTC") + z; }
    case WM_SAVE: return "Connect & save";
    case WM_ONCE: return "Connect (no save)";
    case WM_PAIR: return apiToken[0] ? "Unpair from this PC" : "Pair with a PC";
    case WM_RESET: return "Reset to defaults";
    default: return "Back";
  }
}

// Split "Label: value" into the two parts of a list row.
void setRow(int i, const String& text, bool action) {
  int c = text.indexOf(": ");
  rows[i].label = c > 0 ? text.substring(0, c) : text;
  rows[i].value = c > 0 ? text.substring(c + 2) : "";
  rows[i].action = action;
  rows[i].bars = -1;
  rows[i].lock = false;
}

void fillRows() {
  if (screen == SCREEN_CAST_MENU) { castFillRows(); return; }
  if (screen == SCREEN_WIFI_MENU) {
    rowCount = WM_COUNT; rowSel = wmSel;
    for (int i = 0; i < WM_COUNT; i++) setRow(i, wmLabel(i), i >= WM_SAVE || i == WM_SCAN);
  } else if (screen == SCREEN_WIFI_SETUP) {
    rowCount = WS_COUNT; rowSel = wsSel;
    for (int i = 0; i < WS_COUNT; i++) setRow(i, wsLabel(i), i == WS_SCAN || i >= WS_SAVE);
  } else {
    rowCount = min(scanItems(), 24); rowSel = scanSel;
    for (int i = 0; i < rowCount; i++) {
      if (i < netCount) {
        rows[i].label = nets[i].ssid; rows[i].value = ""; rows[i].action = false;
        int r = nets[i].rssi;
        rows[i].bars = r > -55 ? 4 : (r > -65 ? 3 : (r > -75 ? 2 : 1));
        rows[i].lock = nets[i].secure;
      } else {
        setRow(i, i == netCount ? "Rescan" : "Back", true);
      }
    }
  }
}

void openWifiMenu(const String& msg) {
  screen = SCREEN_WIFI_MENU;
  dialEdit = false;
  wmSel = 0;
  clearToast();
  if (msg.length()) setStatus(msg, C_BAD, 8000);
  flushEncoder();
}

void showScreen(Screen s) {
  screen = s;
  clearToast();
  flushEncoder();
}

// ================================================================ KEYBOARD LOGIC
Screen kbReturn = SCREEN_WIFI_MENU;

void openKeyboard(int target, const String& title, const String& initial, int maxLen, Screen back) {
  screen = SCREEN_KEYBOARD;
  kbTarget = target;
  kbTitle = title;
  kbBuf = initial;
  kbMax = maxLen;
  kbReturn = back;
  kbPage = 0;
  kbSel = 0;
  int x, y, w, h;
  kbCellRect(0, x, y, w, h);
  kbHX = x; kbHY = y;
  clearToast();
  flushEncoder();
}

void closeKeyboard(bool accept) {
  if (accept) {
    if (kbTarget == 0) cfgSsid = kbBuf;
    else if (kbTarget == 1) cfgPass = kbBuf;
    else if (kbTarget == 2) {
      kbBuf.trim();
      xSemaphoreTake(nsMux, portMAX_DELAY);
      cfgHost = kbBuf;
      xSemaphoreGive(nsMux);
      agentReset = true;
    }
    else if (kbTarget == 4) { kbBuf.trim(); if (kbBuf.length()) musicSearch(kbBuf.c_str()); }   // YouTube search (music.ino)
    else { kbBuf.trim(); cfgTz = kbBuf.length() ? kbBuf : String(DEFAULT_TZ_HOURS); saveMisc(); syncTime(); }
    if (kbReturn == SCREEN_WIFI_SETUP && kbTarget == 1) wsSel = WS_SAVE;  // password typed: next step is Connect
  }
  showScreen(kbReturn);
}

void kbSwitchPage(int page, int ctrl) {
  kbPage = page;
  kbSel = kbCharCount() + ctrl;  // keep the cursor on the same control key
}

void kbPress() {
  int chars = kbCharCount();
  if (kbSel < chars) {
    int r = 0, i = kbSel;
    while (i >= (int)strlen(KB_PAGES[kbPage][r])) { i -= strlen(KB_PAGES[kbPage][r]); r++; }
    if ((int)kbBuf.length() < kbMax) { kbBuf += KB_PAGES[kbPage][r][i]; playSound(SND_KEY); }
    else playSound(SND_ERR);
    return;
  }
  switch (kbSel - chars) {
    case KC_SHIFT: playSound(SND_CLICK); kbSwitchPage(kbPage == 1 ? 0 : 1, KC_SHIFT); break;
    case KC_SYM:   playSound(SND_CLICK); kbSwitchPage(kbPage == 2 ? 0 : 2, KC_SYM); break;
    case KC_SPACE:
      if ((int)kbBuf.length() < kbMax) { kbBuf += ' '; playSound(SND_KEY); }
      break;
    case KC_DEL:
      if (kbBuf.length()) kbBuf.remove(kbBuf.length() - 1);
      playSound(SND_DEL);
      break;
    case KC_OK:    playSound(SND_OK); closeKeyboard(true); break;
    default:       playSound(SND_CLICK); closeKeyboard(false); break;
  }
}

void kbTurn(int steps) {
  int total = kbTotal();
  kbSel = ((kbSel + steps) % total + total) % total;
}

// ================================================================ INPUT DISPATCH
void connectWithSaved(bool save) {
  if (!cfgSsid.length()) { setStatus("SSID cannot be empty", C_BAD); return; }
  if (save) saveCreds();
  startConnect();
}

void wifiSetupPress() {
  switch (wsSel) {
    case WS_SCAN: openScan(SCREEN_WIFI_SETUP); break;
    case WS_SSID: openKeyboard(0, "Wi-Fi name (SSID)", cfgSsid, MAX_SSID, SCREEN_WIFI_SETUP); break;
    case WS_PASS: openKeyboard(1, "Wi-Fi password", cfgPass, MAX_PASS, SCREEN_WIFI_SETUP); break;
    case WS_SAVE: connectWithSaved(true); break;
    case WS_ONCE: connectWithSaved(false); break;
    case WS_OFFLINE: goOffline(); break;
    default:
      resetCreds();
      initParticles();   // also rebuilds the background gradient for the (reset) theme
      setStatus("Defaults restored", C_OK);
      break;
  }
}

void wifiMenuPress() {
  switch (wmSel) {
    case WM_SCAN: openScan(SCREEN_WIFI_MENU); break;
    case WM_SSID: openKeyboard(0, "Wi-Fi name (SSID)", cfgSsid, MAX_SSID, SCREEN_WIFI_MENU); break;
    case WM_PASS: openKeyboard(1, "Wi-Fi password", cfgPass, MAX_PASS, SCREEN_WIFI_MENU); break;
    case WM_HOST: openKeyboard(2, "PC IP (empty = auto)", cfgHost, MAX_HOST, SCREEN_WIFI_MENU); break;
    case WM_SOUND:
      soundLevel = (soundLevel + 1) % 4;
      saveMisc();
      playSound(SND_OK);  // preview at the new volume (silent when Off)
      break;
    case WM_VOICE:
      voiceOn = !voiceOn;
      saveMisc();
      speak("Voice on.");
      break;
    case WM_TONE:
      vType = (vType + 1) % 6;
      saveMisc();
      speak("Hello. I am your desk assistant.");  // preview the new voice
      break;
    case WM_SPEED:
      vSpeed = (vSpeed + 1) % 3;
      saveMisc();
      speak("Hello. I am your desk assistant.");
      break;
    case WM_DIAL:
      dialEdit = !dialEdit;
      flushEncoder();
      if (dialEdit) {
        setStatus("Turn to set 1-10, press to save", C_WARN, 600000);
      } else {
        saveMisc();
        setStatus(String("Dial sensitivity ") + dialLevel + "/10 saved - try it", C_OK, 4000);
      }
      break;
    case WM_THEME:
      themeIdx = (themeIdx + 1) % THEME_COUNT;
      T = &THEMES[themeIdx];
      saveMisc();
      initParticles();
      setStatus(String("Theme: ") + T->name, C_OK);
      break;
    case WM_ANIM:
      animBg = !animBg;
      saveMisc();
      setStatus(animBg ? "Background animation on" : "Background is now still", C_OK);
      break;
    case WM_IDLE:
      idleIdx = (idleIdx + 1) % 6;
      saveMisc();
      setStatus(idleIdx ? String("Clock appears after ") + IDLE_NAMES[idleIdx] + " idle" : String("Idle clock is off"), C_OK);
      break;
    case WM_FACE:
      clockFace = (clockFace + 1) % 2;
      saveMisc();
      setStatus(clockFace ? "Analog clock face" : "Digital clock face", C_OK);
      break;
    case WM_ZONE: openKeyboard(3, "UTC offset (hours)", cfgTz, 6, SCREEN_WIFI_MENU); break;
    case WM_SAVE: connectWithSaved(true); break;
    case WM_ONCE: connectWithSaved(false); break;
    case WM_PAIR:
      if (apiToken[0]) {                       // forget this PC: it will not reconnect until paired again (with this or another PC)
        pairForget();
        agentReset = true;
        pcOnline = false;
        actionCount = 0;
        fetchedOnce = false;
        selected = 0;
        setStatus("Unpaired", C_OK, 3000);
      }
      pairSkipped = false;
      if (wifiUp()) enterPair(); else setStatus("Connect to Wi-Fi first", C_BAD);
      break;
    case WM_RESET:
      resetCreds();
      initParticles();
      setStatus("Defaults restored", C_OK);
      break;
    default:
      if (wifiUp() && !fetchedOnce) enterMenu(); else leaveToMenu();
      break;
  }
}

void scanPress() {
  if (scanSel < netCount) {
    cfgSsid = nets[scanSel].ssid;
    cfgPass = "";
    if (nets[scanSel].secure) {
      openKeyboard(1, String("Password: ") + cfgSsid, "", MAX_PASS, scanReturn);
    } else {
      wsSel = WS_SAVE;
      showScreen(scanReturn);
    }
  } else if (scanSel == netCount) {
    doScan();
  } else {
    showScreen(scanReturn);
  }
}

// Any input while the idle clock is showing just brings the function panel back; it is not also acted on.
bool wakeFromClock() {
  if (screen != SCREEN_CLOCK) return false;
  screen = SCREEN_MENU;
  entryFast = true;
  lastInputMs = millis();
  nextListAt = 0;          // the PC state may have changed while idle: refresh in the background
  flushEncoder();
  playSound(SND_TICK);
  return true;
}

void onTurn(int steps) {
  lastInputMs = millis();
  if (wakeFromClock()) return;
  Serial.printf("[input] turn %d (screen %d)\n", steps, (int)screen);   // lets a stray/noisy dial be spotted on the serial log
  if (screen == SCREEN_CAST_VIDEO || screen == SCREEN_CAST_MUSIC) {   // remote-control screens: dial = volume
    if (btnDown) { castTurnChord(steps); longFired = true; }          // button held + turn: next / previous track
    else castTurn(steps);
    return;
  }
  playSound(SND_TICK);
  switch (screen) {
    case SCREEN_CAST_MENU: castTurn(steps); break;
    case SCREEN_MENU: {
      int total = itemCount();
      selected = ((selected + steps) % total + total) % total;
      break;
    }
    case SCREEN_KEYBOARD: kbTurn(steps); break;
    case SCREEN_TIMER: timerTurn(steps); break;
    case SCREEN_WIFI_SETUP:
      wsAutoOfflineAt = 0;   // user is active: stay here
      wsSel = ((wsSel + steps) % WS_COUNT + WS_COUNT) % WS_COUNT;
      break;
    case SCREEN_SCAN:
      scanSel = ((scanSel + steps) % scanItems() + scanItems()) % scanItems();
      break;
    case SCREEN_WIFI_MENU:
      if (dialEdit) { dialLevel = constrain(dialLevel + (steps > 0 ? 1 : -1), 1, 10); break; }  // turning changes the level itself
      wmSel = ((wmSel + steps) % WM_COUNT + WM_COUNT) % WM_COUNT;
      break;
    default: break;
  }
}

void onShortPress() {
  lastInputMs = millis();
  if (wakeFromClock()) return;
  if (screen != SCREEN_KEYBOARD) playSound(SND_CLICK);  // keyboard plays its own key sounds
  switch (screen) {
    case SCREEN_CONNECTING: openWifiSetup("", false); break;
    case SCREEN_WIFI_SETUP: wsAutoOfflineAt = 0; wifiSetupPress(); break;
    case SCREEN_SCAN: scanPress(); break;
    case SCREEN_WIFI_MENU: wifiMenuPress(); break;
    case SCREEN_KEYBOARD: kbPress(); break;
    case SCREEN_MENU: runSelected(); break;
    case SCREEN_STATUS: speakSummary(); break;
    case SCREEN_TIMER: timerPress(); break;
    case SCREEN_CAST_MENU:
    case SCREEN_CAST_VIDEO:
    case SCREEN_CAST_MUSIC: castPress(); break;
    default: break;
  }
}

void onLongPress() {
  lastInputMs = millis();
  if (wakeFromClock()) return;
  switch (screen) {
    case SCREEN_CONNECTING: playSound(SND_CLICK); openWifiSetup("", false); break;
    case SCREEN_PAIR: playSound(SND_CLICK); pairSkipped = true; pairLeave(); break;
    case SCREEN_SCAN: playSound(SND_CLICK); showScreen(scanReturn); break;
    case SCREEN_KEYBOARD:
      if (kbBuf.length()) { kbBuf.remove(kbBuf.length() - 1); playSound(SND_DEL); }
      break;
    case SCREEN_MENU: playSound(SND_CLICK); refreshActions(); break;
    case SCREEN_STATUS:
    case SCREEN_TIMER: playSound(SND_CLICK); leaveToMenu(); break;
    case SCREEN_CAST_MENU:
    case SCREEN_CAST_VIDEO:
    case SCREEN_CAST_MUSIC: playSound(SND_CLICK); castLong(); break;
    default: break;
  }
}

void pollButton() {
  bool pressed = digitalRead(PIN_ENC_SW) == LOW;
  uint32_t now = millis();
  if (pressed && !btnDown && now - btnEdgeT > 30) {
    btnDown = true; longFired = false; btnT = now; btnEdgeT = now;
  } else if (!pressed && btnDown && now - btnEdgeT > 30) {
    btnDown = false; btnEdgeT = now;
    if (!longFired) onShortPress();
  }
  if (btnDown && !longFired && now - btnT >= LONG_PRESS_MS) {
    longFired = true;
    onLongPress();
  }
}



// ================================================================ SETUP / LOOP
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\nDesk Pod starting");

  pinMode(PIN_ENC_CLK, INPUT_PULLUP);
  pinMode(PIN_ENC_DT, INPUT_PULLUP);
  pinMode(PIN_ENC_SW, INPUT_PULLUP);

  loadCreds();
  initNet();
  initAudio();
  playSound(SND_BOOT);

  fsOk = LittleFS.begin(true);   // custom icons are stored here (formats the partition on first use)
  if (!fsOk) Serial.println("LittleFS mount failed - custom icons disabled");

  tft.begin(TFT_SPI_HZ);
  tft.setRotation(1);  // landscape 320x240; change to 3 if the screen is upside down
  tft.fillScreen(0);
  gv = new View(SCR_W, SCR_H, STRIP_H);
  if (!gv->ok()) { Serial.println("Out of memory for the display buffer"); delete gv; gv = nullptr; }
  for (auto& h : rowHash) h = 0;   // 0 never matches a real row hash, so the first frame sends everything
  initParticles();

  encState = ((digitalRead(PIN_ENC_CLK) << 1) | digitalRead(PIN_ENC_DT)) & 0x03;
  attachInterrupt(digitalPinToInterrupt(PIN_ENC_CLK), encoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(PIN_ENC_DT), encoderISR, CHANGE);

  screen = SCREEN_SPLASH;       // animated logo intro while the jingle plays
  splashT0 = millis();
  while (millis() - splashT0 < 2600) { renderFrame(); delay(2); }

  startConnect();
}

void loop() {
  pollButton();

  int steps = readEncoderSteps();
  // Bench-test hook: '+' / '-' on the USB serial port act like a dial click (used to measure UI speed).
  while (Serial.available()) {
    int c = Serial.read();
    if (c == '+') steps++;
    else if (c == '-') steps--;
    else if (c == 'h') { Serial.printf("[heap] free %u, largest block %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap()); }
    else if (c == 'v') { castOpenMenu(); castEnterVideo(); }     // bench hooks for the cast screens
    else if (c == 'm') { castOpenMenu(); castEnterMusic(); }
    else if (c == 'r') castBenchRadio();   // bench: radio list, then 'p' plays item 0
    else if (c == 'x') onLongPress();
    else if (c == 'p') onShortPress();
    else if (c == 'd') { simDown = !simDown; agentReset = true; Serial.printf("[test] simulated PC outage %s\n", simDown ? "ON" : "OFF"); }
  }
  if (steps) onTurn(steps);

  switch (screen) {
    case SCREEN_CONNECTING: tickConnecting(); break;
    case SCREEN_WIFI_SETUP: tickWifiSetup(); break;
    case SCREEN_TIMER: tickTimer(); break;
    case SCREEN_MENU: {
      // Left alone for a while: turn into the live clock (any dial turn or press brings the panel straight back).
      if (pairRequested && !pairSkipped && wifiUp()) { enterPair(); break; }
      if (idleIdx > 0 && millis() - lastInputMs > IDLE_MS[idleIdx] && !jobExecPending && !toastMsg.length()) screen = SCREEN_CLOCK;
      static uint32_t lastCheck = 0;
      static int lastUp = -1;
      if (millis() - lastCheck > 1000) {
        lastCheck = millis();
        int up = wifiUp();
        if (up != lastUp) {
          if (up && lastUp == 0) { syncTime(); offlineMode = false; nextListAt = 0; setStatus("Wi-Fi connected", C_OK); }
          if (!up) pcOnline = false;
          lastUp = up;
        }
      }
      break;
    }
    case SCREEN_KEYBOARD: kbRemoteTick(); break;      // text typed on the PC dashboard (typing.ino)
    case SCREEN_PAIR: pairTick(); break;
    case SCREEN_CAST_MENU: castMenuTick(); break;
    case SCREEN_CAST_VIDEO: castVideoTick(); break;
    case SCREEN_CAST_MUSIC: castMusicTick(); break;
    default: break;
  }

  unpairTick();
  applyNetResults();
  scheduleNet();
  renderFrame();
  delay(1);
}
