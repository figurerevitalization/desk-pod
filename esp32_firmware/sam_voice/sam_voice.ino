#include "ESP8266SAM.h"
#include "AudioOutputI2S.h"

AudioOutputI2S *out;
ESP8266SAM *sam;

void setup() {
  Serial.begin(115200);

  out = new AudioOutputI2S();
  out->SetPinout(27, 14, 13);
  out->SetGain(0.25);
  out->begin();

  sam = new ESP8266SAM();
  sam->Say(out, "Hello there. I am your desk assistant.");
}

void loop() {
}
