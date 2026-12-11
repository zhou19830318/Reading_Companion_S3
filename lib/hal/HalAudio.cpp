#include "HalAudio.h"

#include <Logging.h>

#include "BoardFeatures.h"

#if BOARD_HAS_SPEAKER
#include <driver/i2s_common.h>
#include <driver/i2s_std.h>

#include "HalGPIO.h"
#endif

HalAudio HalAudio::instance;

#if BOARD_HAS_SPEAKER

namespace {
// 256 samples = 16 ms at 16 kHz. Kept small so beep() does not need a large
// stack/heap buffer; the I2S DMA ring absorbs the chunk boundaries.
int16_t toneBuf[256];

constexpr uint32_t BEEP_DRAIN_MS = 30;
}  // namespace

bool HalAudio::begin() {
  if (ready) {
    return true;
  }

  pinMode(AUDIO_EN, OUTPUT);
  digitalWrite(AUDIO_EN, LOW);
  enabled = false;
  LOG_INF("AUD", "amp ground off, creating I2S TX channel");

  i2s_chan_handle_t tx = nullptr;
  i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
  // 8 x 1024 samples = 512 ms of slack at 16 kHz, 186 ms at 44.1 kHz. TTS
  // arrives in 256 ms WebSocket frames and the Wi-Fi stack can pause for a
  // beacon interval; streamed MP3 runs at 44.1 kHz, where the old 8 x 512 ring
  // was only 93 ms and underran on every read stall. The ring lives in internal
  // DRAM (DMA descriptors cannot be in PSRAM), so this costs +8 KB once, at
  // begin().
  chanCfg.dma_desc_num = 8;
  chanCfg.dma_frame_num = 1024;
  chanCfg.auto_clear = true;

  esp_err_t err = i2s_new_channel(&chanCfg, &tx, nullptr);
  if (err != ESP_OK) {
    LOG_ERR("AUD", "i2s_new_channel failed: %d", static_cast<int>(err));
    return false;
  }

  LOG_INF("AUD", "I2S TX channel created, configuring std mode");
  i2s_std_config_t stdCfg = {};
  stdCfg.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sampleRate());
  stdCfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
  stdCfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  stdCfg.gpio_cfg.bclk = static_cast<gpio_num_t>(AUDIO_BCLK);
  stdCfg.gpio_cfg.ws = static_cast<gpio_num_t>(AUDIO_LRCLK);
  stdCfg.gpio_cfg.dout = static_cast<gpio_num_t>(AUDIO_DIN);
  stdCfg.gpio_cfg.din = I2S_GPIO_UNUSED;
  stdCfg.gpio_cfg.invert_flags.mclk_inv = false;
  stdCfg.gpio_cfg.invert_flags.bclk_inv = false;
  stdCfg.gpio_cfg.invert_flags.ws_inv = false;

  err = i2s_channel_init_std_mode(tx, &stdCfg);
  if (err != ESP_OK) {
    LOG_ERR("AUD", "init_std_tx failed: %d", static_cast<int>(err));
    i2s_del_channel(tx);
    return false;
  }

  LOG_INF("AUD", "std mode configured, enabling channel");
  err = i2s_channel_enable(tx);
  if (err != ESP_OK) {
    LOG_ERR("AUD", "i2s_channel_enable failed: %d", static_cast<int>(err));
    i2s_del_channel(tx);
    return false;
  }

  txHandle = tx;
  ready = true;
  LOG_INF("AUD", "MAX98357A I2S TX up at %lu Hz", static_cast<unsigned long>(sampleRate()));
  return true;
}

bool HalAudio::setSampleRate(uint32_t hz) {
  if (hz == 0) {
    return false;
  }
  if (!begin()) {
    return false;
  }
  if (hz == sampleRate()) {
    return true;
  }

  // Mute first: re-clocking a powered amp turns the rate change into a click.
  // The caller usually has the amp on already (MediaPlayer enables it before the
  // first frame reveals the stream's rate), so the state is restored at the end:
  // leaving Q2 low here silenced a whole playback session in the field.
  const bool wasEnabled = enabled;
  setEnabled(false);
  auto* tx = static_cast<i2s_chan_handle_t>(txHandle);
  esp_err_t err = i2s_channel_disable(tx);
  if (err != ESP_OK) {
    LOG_ERR("AUD", "i2s_channel_disable failed: %d", static_cast<int>(err));
    i2s_channel_enable(tx);
    if (wasEnabled) {
      setEnabled(true);
    }
    return false;
  }

  i2s_std_clk_config_t clkCfg = I2S_STD_CLK_DEFAULT_CONFIG(hz);
  err = i2s_channel_reconfig_std_clock(tx, &clkCfg);
  if (err != ESP_OK) {
    LOG_ERR("AUD", "reconfig std clock to %lu Hz failed: %d", static_cast<unsigned long>(hz), static_cast<int>(err));
    // Leave the channel usable at the previous rate rather than dead.
    i2s_channel_enable(tx);
    if (wasEnabled) {
      setEnabled(true);
    }
    return false;
  }

  err = i2s_channel_enable(tx);
  if (err != ESP_OK) {
    LOG_ERR("AUD", "i2s_channel_enable after reclock failed: %d", static_cast<int>(err));
    return false;
  }

  currentRate.store(hz, std::memory_order_relaxed);
  if (wasEnabled) {
    setEnabled(true);
    delay(2);  // MAX98357A ground-switch / bias settle
  }
  LOG_INF("AUD", "sample rate %lu Hz amp=%d", static_cast<unsigned long>(hz), wasEnabled ? 1 : 0);
  return true;
}

void HalAudio::end() {
  setEnabled(false);
  if (txHandle != nullptr) {
    auto* tx = static_cast<i2s_chan_handle_t>(txHandle);
    i2s_channel_disable(tx);
    i2s_del_channel(tx);
    txHandle = nullptr;
  }
  ready = false;
  // The next begin() configures the channel from scratch; start it at the
  // default rate so a music stream cannot leak its clock into UI tones/TTS.
  currentRate.store(DEFAULT_SAMPLE_RATE, std::memory_order_relaxed);
}

void HalAudio::setEnabled(bool on) {
  pinMode(AUDIO_EN, OUTPUT);
  digitalWrite(AUDIO_EN, on ? HIGH : LOW);
  enabled = on;
}

bool HalAudio::beep(uint16_t frequencyHz, uint16_t durationMs) {
  if (!begin() || frequencyHz == 0) {
    return false;
  }

  LOG_INF("AUD", "beep %u Hz %u ms, amp on", frequencyHz, durationMs);
  setEnabled(true);
  delay(2);  // MAX98357A turn-on / ground switch settle

  const bool ok = tone(frequencyHz, durationMs);
  if (ok) {
    delay(durationMs + BEEP_DRAIN_MS);
  }
  setEnabled(false);
  LOG_INF("AUD", "beep done");
  return ok;
}

bool HalAudio::tone(uint16_t frequencyHz, uint16_t durationMs, int16_t amplitude) {
  if (!begin() || frequencyHz == 0) {
    return false;
  }

  // Samples and phase both follow the live rate: after a 44.1 kHz music
  // session the same tone() call must not come out 2.75x too low.
  const uint32_t rate = sampleRate();
  const uint32_t totalSamples = rate * durationMs / 1000;
  if (totalSamples == 0) {
    return false;
  }

  const uint32_t halfPeriod = rate / (2u * frequencyHz);
  const uint32_t period = halfPeriod < 1 ? 2 : halfPeriod * 2;
  uint32_t phase = 0;
  const int16_t AMPLITUDE = amplitude;

  constexpr uint32_t TONE_BUF_SAMPLES = sizeof(toneBuf) / sizeof(toneBuf[0]);
  uint32_t written = 0;
  while (written < totalSamples) {
    const uint32_t remaining = totalSamples - written;
    const uint32_t chunk = remaining < TONE_BUF_SAMPLES ? remaining : TONE_BUF_SAMPLES;
    for (uint32_t i = 0; i < chunk; i++) {
      toneBuf[i] = (phase < halfPeriod) ? AMPLITUDE : -AMPLITUDE;
      if (++phase >= period) {
        phase = 0;
      }
    }
    size_t bytesWritten = 0;
    const esp_err_t err = i2s_channel_write(static_cast<i2s_chan_handle_t>(txHandle), toneBuf, chunk * sizeof(int16_t),
                                            &bytesWritten, 1000);
    if (err != ESP_OK) {
      LOG_ERR("AUD", "i2s_channel_write failed: %d", static_cast<int>(err));
      return false;
    }
    written += chunk;
  }
  return true;
}

bool HalAudio::writePcm(const int16_t* samples, size_t count) {
  if (!begin() || samples == nullptr || count == 0) {
    return false;
  }

  lastPcmMs = millis();
  size_t bytesWritten = 0;
  const esp_err_t err = i2s_channel_write(static_cast<i2s_chan_handle_t>(txHandle), samples, count * sizeof(int16_t),
                                          &bytesWritten, 1000);
  if (err != ESP_OK) {
    LOG_ERR("AUD", "i2s_channel_write failed: %d", static_cast<int>(err));
    return false;
  }
  return true;
}

bool HalAudio::isStreamActive(unsigned long withinMs) const {
  return ready && lastPcmMs != 0 && millis() - lastPcmMs < withinMs;
}

#else  // !BOARD_HAS_SPEAKER (C61: no I2S amp, keep the API silent)

bool HalAudio::begin() { return false; }
void HalAudio::end() {}
void HalAudio::setEnabled(bool) {}
bool HalAudio::isStreamActive(unsigned long) const { return false; }
bool HalAudio::beep(uint16_t, uint16_t) { return false; }
bool HalAudio::tone(uint16_t, uint16_t, int16_t) { return false; }
bool HalAudio::writePcm(const int16_t*, size_t) { return false; }
bool HalAudio::setSampleRate(uint32_t) { return false; }

#endif  // BOARD_HAS_SPEAKER
