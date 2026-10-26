// ================================================================ MUSIC: the Desk Pod plays audio on its own speaker
//
// The PC agent serves plain MP3 streams (internet radio relay, music files, YouTube audio via yt-dlp + ffmpeg).
// This tab downloads one stream over Wi-Fi, decodes it with libmad (ESP8266Audio) and plays it through the MAX98357A.
// Nothing is played by the PC. Lists and the player screen are in cast.ino; the shared output is in desk_pod.ino
// (SafeOut), which also measures the equalizer levels.

static bool musAbort() { return !musRun || musWant >= 0; }

// An AudioFileSource that reads the agent's HTTP stream (with the bearer token, which the stock HTTP source cannot send).
class AgentStream : public AudioFileSource {
 public:
  ~AgentStream() override { close(); }

  bool begin(const String& pathAndQuery) {
    char host[40];
    uint16_t port;
    if (!castAgentAddr(host, sizeof(host), &port)) { strlcpy(castStreamErr, "PC not found", sizeof(castStreamErr)); return false; }
    http_.setConnectTimeout(4000);
    http_.setTimeout(25000);               // YouTube needs a few seconds before the first byte
    http_.setReuse(false);
    if (!http_.begin(String("http://") + host + ":" + port + pathAndQuery)) return false;
    http_.addHeader("Authorization", String("Bearer ") + API_TOKEN);
    int code = http_.GET();
    if (code != 200) { castNoteStreamError(http_, code); http_.end(); return false; }
    stream_ = http_.getStreamPtr();
    open_ = true;
    return true;
  }

  uint32_t read(void* data, uint32_t len) override {   // blocking: waits for `len` bytes, the end of the stream, or a stall
    uint8_t* p = (uint8_t*)data;
    uint32_t got = 0, lastData = millis();
    while (got < len && open_ && !musAbort()) {
      uint32_t n = readNonBlock(p + got, len - got);
      if (n) { got += n; lastData = millis(); }
      else if (!open_) break;
      else if (millis() - lastData > 8000) { open_ = false; break; }
      else vTaskDelay(2);
    }
    return got;
  }

  uint32_t readNonBlock(void* data, uint32_t len) override {
    if (!open_ || !stream_) return 0;
    int avail = stream_->available();
    if (avail <= 0) {
      if (!stream_->connected()) open_ = false;
      return 0;
    }
    return stream_->readBytes((uint8_t*)data, min((uint32_t)avail, len));
  }

  bool close() override {
    if (stream_) { http_.end(); stream_ = nullptr; }
    open_ = false;
    return true;
  }
  bool isOpen() override { return open_; }
  bool seek(int32_t, int) override { return false; }
  uint32_t getSize() override { return 0; }
  uint32_t getPos() override { return 0; }

 private:
  HTTPClient http_;
  WiFiClient* stream_ = nullptr;
  bool open_ = false;
};

static String urlEncode(const char* s) {
  String out;
  for (; *s; s++) {
    char c = *s;
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') out += c;
    else { char b[4]; snprintf(b, sizeof(b), "%%%02X", (unsigned char)c); out += b; }
  }
  return out;
}

static float musicGain() {
  float v = musVol / 100.0f;
  return powf(v, 0.8f);                           // 0-100% -> 0-1.0: louder at mid settings; a gentler curve than before           // never above 1.0 (the file's own level): more than that clips loud tracks into noise
}

enum { PR_ERROR, PR_ENDED, PR_SWITCH, PR_STOP };

static void musicSilence() {
  int16_t z[2] = {0, 0};
  for (int i = 0; i < 256; i++) aout->ConsumeSample(z);   // SafeOut sleeps while the DMA is full
}

// Plays one list item until it ends, fails, or the UI asks for something else.
static int musicPlayOne(int idx) {
  char src[8], id[16], title[52];
  strlcpy(src, mlSrc, sizeof(src));
  strlcpy(id, mlItems[idx].id, sizeof(id));
  strlcpy(title, mlItems[idx].title, sizeof(title));
  strlcpy(musTitle, title, sizeof(musTitle));
  musIdx = idx;
  musState = 1;
  castStreamErr[0] = 0;

  String q = String("/api/music/stream?src=") + src + "&id=" + urlEncode(id);
  if (!strcmp(src, "youtube")) q += String("&title=") + urlEncode(title);

  AgentStream* in = new AgentStream();
  if (!in->begin(q)) { delete in; return musAbort() ? (musRun ? PR_SWITCH : PR_STOP) : PR_ERROR; }
  // Bigger buffer when memory allows (the decoder needs about 50 KB beyond it): more cushion against weak Wi-Fi.
  uint32_t room = ESP.getMaxAllocHeap();
  uint32_t bufSize = room > 56000 + 16384 ? min((uint32_t)40960, ((room - 56000) / 4096) * 4096) : 16384;
  AudioFileSourceBuffer* buf = new AudioFileSourceBuffer(in, bufSize);
  AudioGeneratorMP3* mp3 = new AudioGeneratorMP3();
  int result = PR_ERROR;
  if (!mp3->begin(buf, aout)) {
    strlcpy(castStreamErr, "Not enough memory to play", sizeof(castStreamErr));
  } else {
    bool started = false, buffering = false;
    uint32_t bufSince = 0;
    float lastGain = -1;
    const uint32_t LOW_BYTES = 1800, RESUME_BYTES = bufSize * 6 / 10;
    for (;;) {
      if (!musRun) { result = PR_STOP; break; }
      if (musWant >= 0) { result = PR_SWITCH; break; }
      float g = musicGain();
      if (g != lastGain) { aout->SetGain(g); lastGain = g; }
      if (musPaused) { musState = 3; musicSilence(); continue; }
      // Network too slow: the buffer is nearly empty. Decoding half a frame would play as a burst of noise, so go
      // quiet instead, keep downloading, and carry on from a clean point once 60% of the buffer is full again.
      if (!buffering && started && in->isOpen() && buf->getFillLevel() < LOW_BYTES) {
        buffering = true; bufSince = millis();
        Serial.printf("[music] buffering (fill %u)\n", (unsigned)buf->getFillLevel());
      }
      if (buffering) {
        musState = 4;
        buf->loop();                                   // pulls whatever has arrived
        musicSilence();                                // also paces this loop
        if (!in->isOpen() || buf->getFillLevel() >= RESUME_BYTES) { buffering = false; musState = 2; }
        else if (millis() - bufSince > 25000) {
          strlcpy(castStreamErr, "Wi-Fi too weak for streaming", sizeof(castStreamErr));
          result = !strcmp(src, "radio") ? PR_ENDED : PR_ERROR;      // a live station reconnects by itself
          break;
        }
        continue;
      }
      if (!mp3->isRunning() || !mp3->loop()) { result = PR_ENDED; break; }
      if (!started) { started = true; }
      musState = 2;
    }
    if (result == PR_ENDED && !started) strlcpy(castStreamErr, castStreamErr[0] ? castStreamErr : "Stream ended", sizeof(castStreamErr));
    mp3->stop();
  }
  delete mp3;
  delete buf;
  delete in;
  return result;
}

static void musicTask(void*) {
  musicActive = true;                              // from here on the effects task lets go of the speaker
  uint32_t t0 = millis();
  while (!sfxYielded && millis() - t0 < 3500) vTaskDelay(pdMS_TO_TICKS(20));
  if (!sfxYielded) {
    strlcpy(castStreamErr, "Speaker busy, try again", sizeof(castStreamErr));
  } else {
    aout->SetBuffers(8, 512);                      // ~90 ms of cushion against Wi-Fi hiccups (the blips use 4 buffers)
    aout->SetOutputModeMono(true);                 // one small speaker: mix the stereo channels together
    ((SafeOut*)aout)->analyze(true);
    int cur = -1, retries = 0;
    uint32_t retryWindow = millis();
    while (musRun) {
      if (musWant >= 0) { cur = musWant; musWant = -1; retries = 0; }
      if (cur < 0) { musState = 0; vTaskDelay(pdMS_TO_TICKS(30)); continue; }
      int r = musicPlayOne(cur);
      if (r == PR_STOP) break;
      if (r == PR_SWITCH) continue;
      if (r == PR_ERROR) { cur = -1; musState = 0; musRun = false; break; }
      // The stream ended by itself.
      if (!strcmp(mlSrc, "radio")) {                // a live station: reconnect, but not in a tight loop
        if (millis() - retryWindow > 60000) { retryWindow = millis(); retries = 0; }
        if (++retries > 4) { strlcpy(castStreamErr, "Station keeps dropping", sizeof(castStreamErr)); break; }
        vTaskDelay(pdMS_TO_TICKS(500));
      } else if (cur + 1 < mlCount) {
        cur++;                                      // next track in the list
      } else {
        break;
      }
    }
    ((SafeOut*)aout)->analyze(false);
    aout->SetOutputModeMono(false);
    aout->stop();
    aout->SetBuffers(4, 512);
  }
  musState = 0;
  musRun = false;
  musicActive = false;
  musDone = true;
  vTaskDelete(NULL);
}

// ---- called from the UI
bool musicStart(int idx) {
  if (idx < 0 || idx >= mlCount) return false;
  if (!musDone) {
    if (!musRun) { setStatus("Still stopping, try again", C_WARN); return false; }
    musWant = idx;                                  // the running task switches over
    musPaused = false;
    return true;
  }
  if (ESP.getMaxAllocHeap() < 70000) freeIconCache();     // the cached custom icons can hold up to 48 KB
  if (ESP.getMaxAllocHeap() < 50000) {
    setStatus(String("Not enough memory for music (") + ESP.getMaxAllocHeap() / 1024 + " KB free)", C_BAD, 5000);
    Serial.printf("[music] refused: free %u, largest block %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    return false;
  }
  musRun = true;
  musDone = false;
  musPaused = false;
  musState = 1;
  musWant = idx;
  musIdx = idx;
  strlcpy(musTitle, mlItems[idx].title, sizeof(musTitle));
  sfxYielded = false;
  xTaskCreatePinnedToCore(musicTask, "music", 12288, NULL, 2, NULL, 0);
  return true;
}

void musicStop() {                                  // asynchronous: the task frees everything and hands the speaker back
  musRun = false;
  musPaused = false;
  musWant = -1;
}

// ---- lists (radio stations / music files / YouTube results), fetched on a short-lived task
static char mlQuery[96] = "";
static volatile bool mlBusy = false;

static void musicListTask(void*) {
  char host[40];
  uint16_t port;
  mlErr[0] = 0;
  JsonDocument doc;
  bool ok = false;
  if (!castAgentAddr(host, sizeof(host), &port)) {
    strlcpy(mlErr, "PC not found", sizeof(mlErr));
  } else {
    String url = String("http://") + host + ":" + port + "/api/music/list?src=" + mlSrc + "&limit=22";
    if (mlQuery[0]) url += String("&q=") + urlEncode(mlQuery);
    HTTPClient http;
    http.setConnectTimeout(3000);
    http.setTimeout(20000);                         // a YouTube search takes a few seconds
    http.setReuse(false);
    if (http.begin(url)) {
      http.addHeader("Authorization", String("Bearer ") + API_TOKEN);
      int code = http.GET();
      String body = code > 0 ? http.getString() : String();
      if (code == 200 && !deserializeJson(doc, body)) ok = true;
      else if (code > 0 && !deserializeJson(doc, body) && doc["error"].is<const char*>()) strlcpy(mlErr, doc["error"] | "", sizeof(mlErr));
      else if (code > 0) snprintf(mlErr, sizeof(mlErr), "PC answered HTTP %d (restart the agent?)", code);
      else strlcpy(mlErr, "PC not reachable", sizeof(mlErr));
      http.end();
    }
  }
  int n = 0;
  if (ok) {
    for (JsonObject it : doc["items"].as<JsonArray>()) {
      if (n >= 22) break;
      strlcpy(mlItems[n].id, it["id"] | "", sizeof(mlItems[n].id));
      strlcpy(mlItems[n].title, it["title"] | "", sizeof(mlItems[n].title));
      if (mlItems[n].id[0]) n++;
    }
  }
  mlCount = n;
  mlState = (ok && n > 0) ? 2 : 3;
  if (ok && n == 0 && !mlErr[0]) strlcpy(mlErr, !strcmp(mlSrc, "file") ? "No MP3 files in the PC's Music folder" : "Nothing found", sizeof(mlErr));
  mlBusy = false;
  vTaskDelete(NULL);
}

void musicLoadList(const char* src, const char* query) {
  if (mlBusy) return;
  if (!wifiUp()) { mlState = 3; mlCount = 0; strlcpy(mlErr, "No Wi-Fi", sizeof(mlErr)); return; }
  strlcpy(mlSrc, src, sizeof(mlSrc));
  strlcpy(mlQuery, query, sizeof(mlQuery));
  mlState = 1;
  mlCount = 0;
  mlErr[0] = 0;
  mlBusy = true;
  xTaskCreatePinnedToCore(musicListTask, "mlist", 8192, NULL, 1, NULL, 0);
}

void musicSearch(const char* query) {
  castPage = CP_LIST;
  castSel = 0;
  musicLoadList("youtube", query);
}
