// ================================================================ CAST: second screen, PC remote, and the music menu
//
// Second screen: the PC agent sends the extended (virtual) display, the main screen or a YouTube window as small JPEG
// frames; this tab receives them on a background task and the main loop decodes them straight onto the TFT.
// Music: music.ino plays radio / PC music files / YouTube audio on the Desk Pod's own speaker. Its menus and its
// player live in this tab's screens (SCREEN_CAST_MENU pages, SCREEN_CAST_MUSIC with musLocal = true).
// With musLocal = false the music screen is instead a remote for whatever the PC itself is playing.

#define CAST_BUFS 3            // JPEG buffers: one being received, one waiting, one being decoded
#define CAST_JPEG_MAX 20000
#define CAST_ROWS 7

// ---- settings and now-playing data mirrored from the PC agent (see castOnInfo)
String castSource = "screen", castPreset = "balanced", castTitle = "";
int castDelayMs = 250, castVolume = -1;
bool castVideoAvail = true, castAudioAvail = true;

// ---- menu
enum { CP_MAIN, CP_MUSIC, CP_LIST };
int castPage = CP_MAIN;
int castSel = 0;
bool castSyncEdit = false;

// ---- on-device music (music.ino)
struct MusItem { char id[16]; char title[52]; };
MusItem mlItems[22];                       // the list being browsed / played
volatile int mlCount = 0, mlState = 0;     // state: 0 idle, 1 loading, 2 ready, 3 failed
char mlSrc[8] = "";                        // radio / file / youtube
char mlErr[56] = "";
char mlHeading[24] = "";
volatile bool musLocal = false;            // the music screen is showing on-device music
volatile bool musRun = false, musDone = true, musPaused = false;
volatile int musWant = -1;                 // list index the music task should play next
volatile int musIdx = -1, musState = 0;    // now playing; state: 0 stopped, 1 loading, 2 playing, 3 paused, 4 buffering
char musTitle[64] = "";

// ---- stream receivers
uint8_t* castBuf[CAST_BUFS] = {nullptr, nullptr, nullptr};
int castBufLen[CAST_BUFS] = {0, 0, 0};
int castLatest = -1, castConsuming = -1;            // guarded by castMux
portMUX_TYPE castMux = portMUX_INITIALIZER_UNLOCKED;
volatile bool castVideoRun = false, castVideoDone = true, castVizRun = false, castVizDone = true;
volatile uint32_t castRxFrames = 0, castLastFrameMs = 0, castVizLastMs = 0;
volatile bool castPlayFlag = false;
uint8_t castBandsRaw[8] = {0};
char castStreamErr[56] = "";
uint32_t castShown = 0, castDecodeUs = 0;

// ---- overlay (drawn straight on the TFT over the video)
String castOverlayText;
uint32_t castOverlayUntil = 0;
int castVolPending = 0;
uint32_t castVolSentAt = 0, castNextInfo = 0;

// ---- music view
float castEq[8] = {0}, castPeak[8] = {0};

bool castScreen() {
  return screen == SCREEN_CAST_MENU || screen == SCREEN_CAST_VIDEO || screen == SCREEN_CAST_MUSIC;
}

void castOverlay(const String& text, uint32_t ms) {
  castOverlayText = text;
  castOverlayUntil = millis() + ms;
}

// ---------------------------------------------------------------- talking to the agent
bool castAgentAddr(char* host, size_t n, uint16_t* port) {
  xSemaphoreTake(nsMux, portMAX_DELAY);
  strlcpy(host, agentHostSafe, n);
  *port = agentPortSafe;
  xSemaphoreGive(nsMux);
  return host[0] != 0;
}

void castNoteStreamError(HTTPClient& http, int code) {
  if (code > 0) {
    String body = http.getString();
    JsonDocument d;
    if (!deserializeJson(d, body) && d["error"].is<const char*>()) strlcpy(castStreamErr, d["error"] | "", sizeof(castStreamErr));
    else snprintf(castStreamErr, sizeof(castStreamErr), "HTTP %d", code);
  } else {
    strlcpy(castStreamErr, http.errorToString(code).c_str(), sizeof(castStreamErr));
  }
}

// Video: [4-byte big-endian length][baseline JPEG] repeated. Runs until castVideoRun goes false.
void castVideoTask(void*) {
  castVideoDone = false;
  while (castVideoRun) {
    char host[40];
    uint16_t port;
    if (!castAgentAddr(host, sizeof(host), &port)) { vTaskDelay(pdMS_TO_TICKS(300)); continue; }
    HTTPClient http;
    http.setConnectTimeout(3000);
    http.setTimeout(2500);
    http.setReuse(false);
    if (!http.begin(String("http://") + host + ":" + port + "/api/cast/video")) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    http.addHeader("Authorization", String("Bearer ") + API_TOKEN);
    int code = http.GET();
    if (code != 200) { castNoteStreamError(http, code); http.end(); vTaskDelay(pdMS_TO_TICKS(1500)); continue; }
    castStreamErr[0] = 0;
    WiFiClient* s = http.getStreamPtr();
    while (castVideoRun) {
      uint8_t hdr[4];
      if (s->readBytes(hdr, 4) != 4) break;
      uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | hdr[3];
      if (len == 0 || len > CAST_JPEG_MAX) break;                       // out of sync or too big: reconnect
      int w = 0;
      portENTER_CRITICAL(&castMux);
      while (w == castLatest || w == castConsuming) w++;                // a buffer nobody is using (3 buffers, 2 in use at most)
      portEXIT_CRITICAL(&castMux);
      uint32_t got = 0;
      while (got < len && castVideoRun) {
        int n = s->readBytes(castBuf[w] + got, len - got);
        if (n <= 0) break;
        got += n;
      }
      if (got != len) break;
      portENTER_CRITICAL(&castMux);
      castBufLen[w] = len;
      castLatest = w;                                                   // replaces an older frame that was never shown
      portEXIT_CRITICAL(&castMux);
      castRxFrames++;
      castLastFrameMs = millis();
    }
    http.end();
    vTaskDelay(pdMS_TO_TICKS(400));
  }
  castVideoDone = true;
  vTaskDelete(NULL);
}

// Equalizer: 10-byte frames 0xA5, 8 band levels, playing flag.
void castVizTask(void*) {
  castVizDone = false;
  while (castVizRun) {
    char host[40];
    uint16_t port;
    if (!castAgentAddr(host, sizeof(host), &port)) { vTaskDelay(pdMS_TO_TICKS(300)); continue; }
    HTTPClient http;
    http.setConnectTimeout(3000);
    http.setTimeout(2500);
    http.setReuse(false);
    if (!http.begin(String("http://") + host + ":" + port + "/api/cast/viz")) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    http.addHeader("Authorization", String("Bearer ") + API_TOKEN);
    int code = http.GET();
    if (code != 200) { castNoteStreamError(http, code); http.end(); vTaskDelay(pdMS_TO_TICKS(1500)); continue; }
    castStreamErr[0] = 0;
    WiFiClient* s = http.getStreamPtr();
    uint8_t f[10];
    while (castVizRun) {
      if (s->readBytes(f, 10) != 10 || f[0] != 0xA5) break;
      memcpy(castBandsRaw, f + 1, 8);
      castPlayFlag = f[9] != 0;
      castVizLastMs = millis();
    }
    http.end();
    vTaskDelay(pdMS_TO_TICKS(300));
  }
  castVizDone = true;
  vTaskDelete(NULL);
}

void castFreeBuffers() {
  for (int i = 0; i < CAST_BUFS; i++) { free(castBuf[i]); castBuf[i] = nullptr; }
  castLatest = castConsuming = -1;
}

void castStopStreams() {
  castVideoRun = false;
  castVizRun = false;
  uint32_t t0 = millis();
  while ((!castVideoDone || !castVizDone) && millis() - t0 < 8000) delay(10);
  if (castVideoDone && castVizDone) castFreeBuffers();
  else Serial.println("[cast] a stream task did not stop in time; keeping its buffers");
}

// ---------------------------------------------------------------- commands to the PC (queued on the network worker)
bool castSend(const char* tag, const char* path, const String& body) {
  if (!wifiUp()) { setStatus("No Wi-Fi", C_BAD); return false; }
  if (!queueJob(J_CMD, false, "", tag, path, body.c_str())) return false;
  return true;
}

void castMedia(const char* cmd) { castSend("media", "/api/cast/media", String("{\"cmd\":\"") + cmd + "\"}"); }

// Called by the worker's results (UI thread).
void castOnInfo(NetState& r) {
  if (!r.infoOk) return;
  castTitle = "";
  bool lastWasUnknown = false;
  for (const char* p = r.infoTitle; *p; p++) {       // the TFT fonts are ASCII only
    bool ok = (unsigned char)*p >= 0x20 && (unsigned char)*p < 0x7F;
    if (ok) { castTitle += *p; lastWasUnknown = false; }
    else if (!lastWasUnknown) { castTitle += '?'; lastWasUnknown = true; }
  }
  if (r.infoVolume >= 0) castVolume = r.infoVolume;
  castSource = r.infoSource;
  castPreset = r.infoPreset;
  castDelayMs = r.infoDelay;
  castVideoAvail = r.infoVideo;
  castAudioAvail = r.infoAudio;
}

void castOnCmd(NetState& r) {
  if (r.cmdCode != 200) {
    setStatus(r.cmdMsg[0] ? String(r.cmdMsg) : String("PC not reachable"), C_BAD, 4000);
    castOverlay(r.cmdMsg[0] ? String(r.cmdMsg) : String("PC not reachable"), 2500);
    return;
  }
  if (r.cmdVolume >= 0) { castVolume = r.cmdVolume; castOverlay(String("Volume ") + castVolume + "%", 1500); }
  if (r.cmdDelay >= 0) castDelayMs = r.cmdDelay;
  if (r.cmdSource[0]) castSource = r.cmdSource;
  if (r.cmdPreset[0]) castPreset = r.cmdPreset;
  if (!strcmp(r.cmdTag, "bluetooth")) setStatus("Bluetooth settings opened on the PC", C_OK, 5000);
}

// Shared housekeeping for the three cast screens.
void castCommonTick() {
  uint32_t now = millis();
  if (musLocal) return;                                   // on-device music needs nothing from the PC's media session
  if (castScreen() && now >= castNextInfo && queueJob(J_INFO)) castNextInfo = now + 4000;
  if (castVolPending != 0 && !jobCmdPending && now - castVolSentAt > 140) {   // coalesce quick dial turns into one request
    int d = constrain(castVolPending, -20, 20);
    if (castSend("volume", "/api/cast/volume", String("{\"delta\":") + d + "}")) {
      castVolPending -= d;                 // only forgotten once the request is really queued
      castVolSentAt = now;
    }
  }
}

// ---------------------------------------------------------------- menu
void castOpenMenu() {
  screen = SCREEN_CAST_MENU;
  castSel = 0;
  castPage = CP_MAIN;
  castSyncEdit = false;
  castNextInfo = 0;
  clearToast();
  flushEncoder();
}

int castRowsNow() {
  if (castPage == CP_MAIN) return 8;
  if (castPage == CP_MUSIC) return 4;
  int n = (mlState == 2 ? (int)mlCount : 1) + 1;                         // items (or one status row) + Back
  if (mlState != 1 && !strcmp(mlSrc, "youtube")) n++;                    // "Search again"
  return min(n, 24);
}

const char* castMenuTitle() { return castPage == CP_MAIN ? "CAST & MEDIA" : (castPage == CP_MUSIC ? "MUSIC" : mlHeading); }

void castFillRows() {
  rowCount = castRowsNow();
  rowSel = min(castSel, rowCount - 1);
  if (castPage == CP_MAIN) {
    setRow(0, "Play music here", true);
    setRow(1, "Second screen", true);
    setRow(2, "PC sound equalizer", true);
    setRow(3, String("Screen: ") + (castSource == "secondary" ? "Second display" : (castSource == "screen" ? "Main display" : "YouTube window")), false);
    String q = castPreset;
    if (q.length()) q.setCharAt(0, toupper(q[0]));
    setRow(4, String("Quality: ") + (castPreset == "custom" ? String("Custom") : q), false);
    setRow(5, castSyncEdit ? String("A/V sync: <  ") + castDelayMs + " ms  >" : String("A/V sync: ") + castDelayMs + " ms", false);
    setRow(6, "Pair a speaker on the PC", true);
    setRow(7, "Back", true);
  } else if (castPage == CP_MUSIC) {
    setRow(0, "Internet radio", true);
    setRow(1, "Music on this PC", true);
    setRow(2, "YouTube search", true);
    setRow(3, "Back", true);
  } else {
    int i = 0;
    if (mlState == 2) {
      for (; i < mlCount && i < 22; i++) setRow(i, String(mlItems[i].title), true);
    } else {
      setRow(i++, mlState == 1 ? String("Loading...") : (mlErr[0] ? String(mlErr) : String("Nothing found")), false);
    }
    if (mlState != 1 && !strcmp(mlSrc, "youtube")) setRow(i++, "Search again", true);
    setRow(i, "Back", true);
  }
}

bool castTftOut(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bitmap) {
  if (y >= SCR_H) return false;
  tft.startWrite();
  tft.setAddrWindow(x, y, w, h);
  tft.writePixels(bitmap, (uint32_t)w * h);
  tft.endWrite();
  return true;
}

void castEnterVideo() {
  if (!wifiUp()) { setStatus("No Wi-Fi", C_BAD); return; }
  if (!castVideoAvail) { setStatus("The PC needs Pillow: py -m pip install pillow", C_BAD, 6000); return; }
  for (int i = 0; i < CAST_BUFS; i++) {
    castBuf[i] = (uint8_t*)malloc(CAST_JPEG_MAX);
    if (!castBuf[i]) { castFreeBuffers(); setStatus("Not enough memory for video", C_BAD); return; }
  }
  castLatest = castConsuming = -1;
  castRxFrames = castShown = 0;
  castLastFrameMs = millis();
  castStreamErr[0] = 0;
  TJpgDec.setJpgScale(1);
  TJpgDec.setSwapBytes(false);
  TJpgDec.setCallback(castTftOut);
  tft.fillScreen(0);                       // the letter-box bars stay black
  castVideoRun = true;
  xTaskCreatePinnedToCore(castVideoTask, "castvid", 10240, NULL, 1, NULL, 0);
  screen = SCREEN_CAST_VIDEO;
  castNextInfo = 0;
  castOverlay("Hold the button and turn: next / previous", 4000);
}

void castEnterMusic() {
  if (!wifiUp()) { setStatus("No Wi-Fi", C_BAD); return; }
  musLocal = false;
  for (int i = 0; i < 8; i++) castEq[i] = castPeak[i] = 0;
  castStreamErr[0] = 0;
  castVizRun = true;
  xTaskCreatePinnedToCore(castVizTask, "castviz", 6144, NULL, 1, NULL, 0);
  screen = SCREEN_CAST_MUSIC;
  castNextInfo = 0;
  flushEncoder();
  setStatus("Tip: hold the button and turn for next / previous track", C_WARN, 5000);
}

void castLeaveStream() {
  if (musLocal) {                                 // on-device music: stop it, back to the list it came from
    musicStop();
    musLocal = false;
    saveMisc();
    for (auto& h : rowHash) h = 0;
    screen = SCREEN_CAST_MENU;
    castStreamErr[0] = 0;
    clearToast();
    lastInputMs = millis();
    flushEncoder();
    return;
  }
  castStopStreams();
  for (auto& h : rowHash) h = 0;           // the TFT no longer shows what the UI renderer thinks: repaint everything
  castVolPending = 0;
  screen = SCREEN_CAST_MENU;
  castSyncEdit = false;
  castNextInfo = 0;
  clearToast();
  lastInputMs = millis();
  flushEncoder();
}

// Open the player for list item `idx` and start streaming it.
void castPlayItem(int idx) {
  if (!wifiUp()) { setStatus("No Wi-Fi", C_BAD); return; }
  if (!musicStart(idx)) return;
  musLocal = true;
  castStreamErr[0] = 0;
  for (int i = 0; i < 8; i++) castEq[i] = castPeak[i] = 0;
  castSel = idx;
  screen = SCREEN_CAST_MUSIC;
  flushEncoder();
  setStatus("Hold the button and turn: next / previous", C_WARN, 4000);
}

int castSrcRow() { return !strcmp(mlSrc, "radio") ? 0 : (!strcmp(mlSrc, "file") ? 1 : 2); }

void castMenuPress() {
  if (castPage == CP_MUSIC) {
    switch (castSel) {
      case 0: castPage = CP_LIST; castSel = 0; strlcpy(mlHeading, "RADIO", sizeof(mlHeading)); musicLoadList("radio", ""); break;
      case 1: castPage = CP_LIST; castSel = 0; strlcpy(mlHeading, "MUSIC ON THIS PC", sizeof(mlHeading)); musicLoadList("file", ""); break;
      case 2:
        castPage = CP_LIST; castSel = 0;
        strlcpy(mlHeading, "YOUTUBE", sizeof(mlHeading));
        strlcpy(mlSrc, "youtube", sizeof(mlSrc));
        mlState = 0; mlCount = 0; mlErr[0] = 0;
        openKeyboard(4, "Search YouTube", "", 40, SCREEN_CAST_MENU);
        break;
      default: castPage = CP_MAIN; castSel = 0; break;
    }
    return;
  }
  if (castPage == CP_LIST) {
    int idx = castSel;
    bool again = mlState != 1 && !strcmp(mlSrc, "youtube");
    int firstExtra = mlState == 2 ? (int)mlCount : 1;      // items (or one status row) come first
    if (mlState == 2 && idx < mlCount) { castPlayItem(idx); return; }
    if (idx < firstExtra) return;                           // the "Loading..." / error row
    if (again && idx == firstExtra) { openKeyboard(4, "Search YouTube", "", 40, SCREEN_CAST_MENU); return; }
    castPage = CP_MUSIC;
    castSel = castSrcRow();
    return;
  }
  switch (castSel) {
    case 0: castPage = CP_MUSIC; castSel = 0; break;
    case 1: castEnterVideo(); break;
    case 2: castEnterMusic(); break;
    case 3: {
      const char* next = castSource == "secondary" ? "screen" : (castSource == "screen" ? "youtube" : "secondary");
      castSend("source", "/api/cast/source", String("{\"mode\":\"") + next + "\"}");
      break;
    }
    case 4: {
      const char* next = castPreset == "smooth" ? "balanced" : (castPreset == "balanced" ? "sharp" : "smooth");
      castSend("preset", "/api/cast/preset", String("{\"name\":\"") + next + "\"}");
      break;
    }
    case 5:
      if (castSyncEdit) {
        castSyncEdit = false;
        castSend("sync", "/api/cast/sync", String("{\"video_delay_ms\":") + castDelayMs + "}");
        setStatus(String("A/V sync ") + castDelayMs + " ms saved", C_OK);
      } else {
        castSyncEdit = true;
        setStatus("Turn to match the picture to the speaker's delay", C_WARN, 5000);
      }
      break;
    case 6: castSend("bluetooth", "/api/cast/bluetooth", "{}"); break;
    default: screen = SCREEN_MENU; lastInputMs = millis(); clearToast(); flushEncoder(); break;
  }
}

// ---------------------------------------------------------------- input
void castTurn(int steps) {
  if (screen == SCREEN_CAST_MENU) {
    if (castSyncEdit) { castDelayMs = constrain(castDelayMs + (steps > 0 ? 25 : -25), 0, 1000); return; }
    int n = castRowsNow();
    castSel = ((castSel + steps) % n + n) % n;
    return;
  }
  if (musLocal) {                          // on-device music: the dial is the music volume
    musVol = constrain(musVol + steps * 4, 0, 100);
    return;
  }
  castVolPending += steps * 2;             // 2% of PC volume per dial click
  int shown = castVolume >= 0 ? constrain(castVolume + castVolPending, 0, 100) : -1;
  castOverlay(shown >= 0 ? String("Volume ") + shown + "%" : String("Volume..."), 1500);
}

void castTurnChord(int steps) {            // button held while turning: next / previous track
  if (musLocal) {
    int n = mlCount;
    if (mlState == 2 && n > 1) {
      musWant = ((musIdx + (steps > 0 ? 1 : -1)) % n + n) % n;
      setStatus(steps > 0 ? "Next" : "Previous", C_OK, 900);
    }
    return;
  }
  if (steps > 0) { castMedia("next"); castOverlay("Next", 1200); }
  else { castMedia("prev"); castOverlay("Previous", 1200); }
}

void castPress() {
  if (screen == SCREEN_CAST_MENU) { castMenuPress(); return; }
  if (musLocal) { musPaused = !musPaused; return; }
  castMedia("playpause");
  castOverlay("Play / Pause", 1200);
}

void castLong() {
  if (screen == SCREEN_CAST_MENU) {
    if (castSyncEdit) { castSyncEdit = false; return; }
    if (castPage == CP_LIST) { castPage = CP_MUSIC; castSel = castSrcRow(); return; }
    if (castPage == CP_MUSIC) { castPage = CP_MAIN; castSel = 0; return; }
    screen = SCREEN_MENU;
    lastInputMs = millis();
    clearToast();
    flushEncoder();
    return;
  }
  castLeaveStream();
}

// ---------------------------------------------------------------- video screen (main thread draws straight on the TFT)
void castDrawPill(const String& text, int y, uint16_t border) {
  tft.setFont(T->fm);
  int16_t x1, y1;
  uint16_t w, h;
  tft.getTextBounds(text.c_str(), 0, 0, &x1, &y1, &w, &h);
  int pw = min(300, (int)w + 28), x = (SCR_W - pw) / 2;
  tft.fillRoundRect(x, y, pw, 28, 14, 0x0000);
  tft.drawRoundRect(x, y, pw, 28, 14, border);
  tft.setTextColor(0xFFFF);
  tft.setCursor(x + 14, y + 19);
  tft.print(text);
}

void castDrawOverlays() {
  uint32_t now = millis();
  if (castStreamErr[0]) castDrawPill(castStreamErr, 104, 0xF800);
  else if (now - castLastFrameMs > 2500) castDrawPill("Waiting for the PC picture...", 104, 0xFD20);
  if (now < castOverlayUntil) castDrawPill(castOverlayText, 8, C_ACCENT);
}

void castVideoTick() {
  castCommonTick();
  int c = -1, len = 0;
  portENTER_CRITICAL(&castMux);
  if (castLatest >= 0) { c = castLatest; castLatest = -1; castConsuming = c; len = castBufLen[c]; }
  portEXIT_CRITICAL(&castMux);
  static uint32_t statT = 0, shownAtStat = 0, rxAtStat = 0;
  if (c >= 0) {
    uint32_t t0 = micros();
    TJpgDec.drawJpg(0, 0, castBuf[c], len);
    castDecodeUs += micros() - t0;
    portENTER_CRITICAL(&castMux);
    castConsuming = -1;
    portEXIT_CRITICAL(&castMux);
    castShown++;
    castDrawOverlays();
  } else {
    static uint32_t lastPill = 0;
    if (millis() - lastPill > 400 && (castStreamErr[0] || millis() - castLastFrameMs > 2500 || millis() < castOverlayUntil)) {
      lastPill = millis();
      castDrawOverlays();
    }
  }
  if (millis() - statT >= 2000) {
    uint32_t shown = castShown - shownAtStat, rx = castRxFrames - rxAtStat;
    Serial.printf("[cast] video: received %.1f fps, shown %.1f fps, decode %lu us/frame, heap %u\n", rx / 2.0f, shown / 2.0f,
                  (unsigned long)(shown ? castDecodeUs / shown : 0), (unsigned)ESP.getFreeHeap());
    statT = millis(); shownAtStat = castShown; rxAtStat = castRxFrames; castDecodeUs = 0;
  }
}

// ---------------------------------------------------------------- music screen (rendered by the View engine)
void castBenchRadio() {                    // serial bench hook 'r': open the radio list; 'p' then plays item 0
  castOpenMenu();
  castPage = CP_LIST;
  strlcpy(mlHeading, "RADIO", sizeof(mlHeading));
  musicLoadList("radio", "");
}

void castMusicTick() {
  castCommonTick();
  if (musLocal) {
    static uint32_t statT = 0;
    if (millis() - statT >= 2000) {
      statT = millis();
      Serial.printf("[music] state %d idx %d vol %d heap %u min %u bands %u %u %u %u %u %u %u %u err '%s'\n", (int)musState, (int)musIdx, musVol,
                    (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(), musBands[0], musBands[1], musBands[2], musBands[3],
                    musBands[4], musBands[5], musBands[6], musBands[7], castStreamErr);
    }
  }
  static uint32_t last = 0;
  uint32_t now = millis();
  float dt = min(0.2f, (now - last) / 1000.0f);
  last = now;
  bool fresh = musLocal ? musState == 2 : now - castVizLastMs < 600;
  if (musLocal) {
    castTitle = musState == 1 ? String("Loading...") : (musState == 4 ? String("Buffering...") : String(musTitle));
    castPlayFlag = musState == 2;
    castVolume = musVol;
    castVolPending = 0;
  }
  for (int i = 0; i < 8; i++) {
    float target = fresh ? (musLocal ? musBands[i] : castBandsRaw[i]) : 0;
    float k = target > castEq[i] ? 1 - expf(-dt * 28) : 1 - expf(-dt * 7);
    castEq[i] += (target - castEq[i]) * k;
    if (castEq[i] > castPeak[i]) castPeak[i] = castEq[i];
    else castPeak[i] = max(0.0f, castPeak[i] - dt * 80);
  }
}

void castRenderMusic(View& g) {
  // title, up to two lines
  String t = castTitle.length() ? castTitle : (castPlayFlag ? String("Playing on your PC") : String("Nothing playing"));
  String l1 = t, l2 = "";
  if (g.tw(T->fb, l1.c_str()) > 296) {
    int cut = l1.length();
    while (cut > 1 && g.tw(T->fb, l1.substring(0, cut).c_str()) > 296) cut--;
    int sp = l1.lastIndexOf(' ', cut);
    if (sp > 8) cut = sp;
    l2 = l1.substring(cut);
    l2.trim();
    l1 = l1.substring(0, cut);
    l2 = fitText(g, T->fb, l2, 296);
  }
  g.text(T->fb, l1, 160, 56, C_FG, 1);
  if (l2.length()) g.text(T->fb, l2, 160, 78, C_FG, 1);
  // equalizer: 8 bars of small blocks, hottest at the top
  const int N = 11, bw = 28, gap = 8, x0 = 20, base = 198, bh = 7, step = 9;
  for (int i = 0; i < 8; i++) {
    int x = x0 + i * (bw + gap);
    if (!g.visible(base - N * step, base)) break;
    int lit = (int)(castEq[i] * N / 255.0f + 0.5f);
    int peak = constrain((int)(castPeak[i] * N / 255.0f + 0.5f) - 1, 0, N - 1);
    for (int b = 0; b < N; b++) {
      int y = base - (b + 1) * step + (step - bh);
      uint16_t col;
      if (b < lit) col = mix565(C_ACCENT, C_WARN, (uint8_t)(b * 230 / (N - 1)));
      else col = mix565(C_BG, C_FG, 22);
      if (b == peak && peak >= lit) col = C_FG;
      g.fillRoundRect(x, y, bw, bh, 2, col);
    }
  }
  // state chip + volume
  bool playing = castPlayFlag;
  uint16_t cc = playing ? C_OK : C_DIM;
  g.fillRoundRect(20, 210, 96, 20, 10, mix565(C_BG, cc, 60));
  g.fillCircle(34, 220, 4, cc);
  const char* chip = playing ? "PLAYING" : "PAUSED";
  if (musLocal) chip = musState == 2 ? "PLAYING" : (musState == 1 ? "LOADING" : (musState == 3 ? "PAUSED" : (musState == 4 ? "BUFFERING" : "STOPPED")));
  g.text(T->fs, chip, 44, 224, C_FG);
  if (castVolume >= 0) {
    int shown = constrain(castVolume + castVolPending, 0, 100);
    g.fillRoundRect(150, 216, 140, 8, 4, mix565(C_BG, C_FG, 34));
    g.fillRoundRect(150, 216, max(8, shown * 140 / 100), 8, 4, C_ACCENT);
    g.text(T->fs, String(shown) + "%", 148, 224, C_DIM, 2);
  }
  if (castStreamErr[0]) {
    g.fillRoundRect(20, 92, 280, 28, 14, C_KEY);
    g.text(T->fs, fitText(g, T->fs, castStreamErr, 260), 160, 111, C_BAD, 1);
  }
  g.text(T->fs, musLocal ? "Press: pause  Turn: volume  Hold+turn: skip  Hold: stop" : "Press: play/pause   Turn: volume   Hold: exit", 160, 238, mix565(C_BG, C_DIM, 200), 1);
}

void castMenuTick() { castCommonTick(); }

String castMenuHint() {
  if (castPage != CP_MAIN) return String("Turn: select   Press: choose   Hold: back");
  return castSyncEdit ? String("Turn: adjust (25 ms steps)   Press: save") : String("Turn: select   Press: choose   Hold: back");
}
