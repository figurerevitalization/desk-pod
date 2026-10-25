// ================================================================ TYPING FROM THE PC
//
// While the on-screen keyboard is open and the PC is reachable, the Desk Pod asks the agent every 1.5 s whether text was
// typed on the PC dashboard ("Type for the Desk Pod"). That text replaces the keyboard buffer; with "Send & confirm" it
// is accepted as if OK had been pressed. Needs Wi-Fi, so the Wi-Fi password itself still has to be typed on the dial.

static char kbInText[72] = "";
static volatile bool kbInReady = false, kbInSubmit = false, kbPollBusy = false;

static void kbPollTask(void*) {
  char host[40];
  uint16_t port;
  if (castAgentAddr(host, sizeof(host), &port)) {
    HTTPClient http;
    http.setConnectTimeout(1500);
    http.setTimeout(2000);
    http.setReuse(false);
    if (http.begin(String("http://") + host + ":" + port + "/api/input")) {
      http.addHeader("Authorization", String("Bearer ") + API_TOKEN);
      if (http.GET() == 200) {
        JsonDocument d;
        if (!deserializeJson(d, http.getString()) && d["text"].is<const char*>()) {
          strlcpy(kbInText, d["text"] | "", sizeof(kbInText));
          kbInSubmit = d["submit"] | false;
          kbInReady = true;
        }
      }
      http.end();
    }
  }
  kbPollBusy = false;
  vTaskDelete(NULL);
}

void kbRemoteTick() {
  static uint32_t nextPoll = 0;
  if (kbInReady) {
    kbInReady = false;
    kbBuf = String(kbInText);
    if ((int)kbBuf.length() > kbMax) kbBuf.remove(kbMax);
    playSound(SND_OK);
    if (kbInSubmit) closeKeyboard(true);
    return;
  }
  if (kbPollBusy || !wifiUp() || millis() < nextPoll) return;
  nextPoll = millis() + 1500;
  kbPollBusy = true;
  xTaskCreatePinnedToCore(kbPollTask, "kbpoll", 6144, NULL, 1, NULL, 0);
}
