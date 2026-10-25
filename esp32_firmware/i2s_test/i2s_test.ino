
#include <Arduino.h>
#include "driver/i2s.h"
#include <math.h>

#define I2S_BCLK 14
#define I2S_LRC  32
#define I2S_DIN  13

#define SAMPLE_RATE 44100
#define TONE_HZ 440
#define AMPLITUDE 5000

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("MAX98357A I2S audio test");

  i2s_config_t config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = 0,
    .dma_buf_count = 8,
    .dma_buf_len = 256,
    .use_apll = false,
    .tx_desc_auto_clear = true,
    .fixed_mclk = 0
  };

  i2s_pin_config_t pins = {
    .bck_io_num = I2S_BCLK,
    .ws_io_num = I2S_LRC,
    .data_out_num = I2S_DIN,
    .data_in_num = I2S_PIN_NO_CHANGE
  };

  esp_err_t result = i2s_driver_install(I2S_NUM_0, &config, 0, NULL);
  if (result != ESP_OK) {
    Serial.printf("I2S install failed: %d\n", result);
    return;
  }

  result = i2s_set_pin(I2S_NUM_0, &pins);
  if (result != ESP_OK) {
    Serial.printf("I2S pin setup failed: %d\n", result);
    return;
  }

  i2s_zero_dma_buffer(I2S_NUM_0);
  Serial.println("I2S ready. Listen for the 440 Hz tone.");
}

void loop() {
  static bool toneOn = false;
  toneOn = !toneOn;

  const int frames = 256;
  int16_t samples[frames * 2];
  static uint32_t phase = 0;

  for (int i = 0; i < frames; i++) {
    int16_t sample = 0;

    if (toneOn) {
      float angle = 2.0f * PI * TONE_HZ *
                    (float)phase / SAMPLE_RATE;
      sample = (int16_t)(AMPLITUDE * sinf(angle));
      phase = (phase + 1) % SAMPLE_RATE;
    }

    // Stereo frames; mono amplifier receives the configured channel.
    samples[i * 2] = sample;
    samples[i * 2 + 1] = sample;
  }

  size_t bytesWritten = 0;
  i2s_write(I2S_NUM_0, samples, sizeof(samples),
            &bytesWritten, portMAX_DELAY);

  delay(2);
}
