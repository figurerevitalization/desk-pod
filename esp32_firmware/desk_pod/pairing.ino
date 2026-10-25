// ================================================================ PAIRING with the PC app
//
// Every Desk Pod runs the same firmware; there is no secret inside it. After the first Wi-Fi connection the device shows
// a 6-digit code and broadcasts it on the LAN. The owner types that code into the PC app's dashboard ("Pair a Desk Pod");
// the PC then sends its access token to the device, which keeps it in flash. A reinstalled PC app (new token) makes the
// PC answer 401, and the device falls back to this screen by itself.
//
// Honest limit: the token travels once, unencrypted, over the owner's own Wi-Fi during the few seconds of pairing.

static char pairCode[8] = "";
static char pairDevId[13] = "";
static uint32_t pairNextSend = 0, pairCodeAt = 0;
static WiFiUDP pairUdp;

static void pairNewCode() {
  snprintf(pairCode, sizeof(pairCode), "%06u", (unsigned)(esp_random() % 1000000));
  pairCodeAt = millis();
}

void enterPair() {
  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(pairDevId, sizeof(pairDevId), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  pairNewCode();
  pairUdp.stop();
  pairUdp.begin(DISCOVERY_PORT + 2);
  pairRequested = false;
  pairNextSend = 0;
  Serial.printf("[pair] device %s showing code %s\n", pairDevId, pairCode);
  screen = SCREEN_PAIR;
  clearToast();
  flushEncoder();
}

void pairLeave() {                       // skip (offline use) or finished
  pairUdp.stop();
  enterMenu();
}

// Forget the PC token (factory reset, or the PC rejected it) and ask for a new pairing.
void pairForget() {
  apiToken[0] = 0;
  prefs.begin("deskpod", false);
  prefs.remove("token");
  prefs.end();
  pairRequested = true;
}

void pairTick() {
  uint32_t now = millis();
  if (now - pairCodeAt > 300000) pairNewCode();                 // a code is good for 5 minutes
  if (wifiUp() && now >= pairNextSend) {
    pairNextSend = now + 2000;
    pairUdp.beginPacket(WiFi.broadcastIP(), DISCOVERY_PORT);
    pairUdp.print(String("DPP1:") + pairDevId + ":" + pairCode);
    pairUdp.endPacket();
  }
  int n = pairUdp.parsePacket();
  if (n <= 0) return;
  char buf[160];
  int len = pairUdp.read(buf, sizeof(buf) - 1);
  buf[len > 0 ? len : 0] = 0;
  String r(buf);                                                // DPP2:<device id>:<code>:<token>
  String head = String("DPP2:") + pairDevId + ":" + pairCode + ":";
  if (!r.startsWith(head)) return;
  String token = r.substring(head.length());
  token.trim();
  if (token.length() < 16 || token.length() >= (int)sizeof(apiToken)) return;
  strlcpy(apiToken, token.c_str(), sizeof(apiToken));
  prefs.begin("deskpod", false);
  prefs.putString("token", token);
  prefs.end();
  agentReset = true;                                            // find the PC again with the new token
  nextListAt = 0;
  Serial.println("[pair] paired");
  playSound(SND_OK);
  speak("Paired.");
  pairLeave();
  setStatus("Paired with your PC", C_OK, 4000);
}

void renderPair(View& g) {
  g.text(T->fb, "Pair with your PC", 160, 62, C_FG, 1);
  g.text(T->fs, "On your PC open the Desk Pod app", 160, 86, C_DIM, 1);
  g.text(T->fs, "and type this code:", 160, 102, C_DIM, 1);
  String c = String(pairCode).substring(0, 3) + " " + String(pairCode).substring(3);
  g.fillRoundRect(40, 118, 240, 62, 14, mix565(C_BG, C_ACCENT, 40));
  g.text(T->fclock, c, 160, 166, C_ACCENT, 1);
  int dots = (millis() / 400) % 4;
  g.text(T->fs, String(wifiUp() ? "Waiting for your PC" : "Waiting for Wi-Fi") + String("...").substring(0, dots), 160, 204, C_FG, 1);
  drawHint(g, "Hold the button to skip (offline use)");
}

// ---- the PC app was closed: it tells this Desk Pod to forget it (UDP "DPU1:<HMAC(token, "unpair")>" on DISCOVERY_PORT + 3).
// Only the PC that holds the token can compute the HMAC. The Desk Pod then shows the pairing code again.
static WiFiUDP unpairUdp;
static bool unpairUp = false;

void unpairTick() {
  if (!wifiUp()) { unpairUp = false; return; }
  if (!unpairUp) { unpairUp = unpairUdp.begin(DISCOVERY_PORT + 3); return; }
  if (unpairUdp.parsePacket() <= 0) return;
  char buf[96];
  int len = unpairUdp.read(buf, sizeof(buf) - 1);
  buf[len > 0 ? len : 0] = 0;
  if (!apiToken[0]) return;
  if (String(buf) != String("DPU1:") + hmacHex(API_TOKEN, "unpair")) return;
  Serial.println("[pair] unpaired by the PC app");
  pairForget();
  agentReset = true;
  pcOnline = false;
  actionCount = 0;
  fetchedOnce = false;
  selected = 0;
  setStatus("PC app closed: unpaired", C_WARN, 4000);
}
