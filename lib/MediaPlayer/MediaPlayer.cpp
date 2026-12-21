#include "MediaPlayer.h"

#if defined(ONEPAGE_S3)

#include <HalAudio.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <Logging.h>
#include <NetBootstrap.h>
#include <WiFi.h>
#include <WifiIdleManager.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <minimp3.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

MediaPlayer MediaPlayer::instance;

// Release the wake-word model before the MP3 task asks for its internal stack:
// while the detector is loaded the largest free internal block is ~3 KB, too
// little for any task stack. Defined in src/wakeword/WakeWordDetector.cpp.
extern "C" void wakeWordAudioBegin() __attribute__((weak));
extern "C" void wakeWordAudioEnd() __attribute__((weak));

namespace {

// 16 KB of input bytes: a 44.1 kHz 128 kbps stream produces ~16 KB/s, so one
// refill covers a second of playback even if the SD read stalls behind another
// HalStorage user.
constexpr size_t kInputBytes = 16 * 1024;
constexpr int kChunkSamples = MINIMP3_MAX_SAMPLES_PER_FRAME;
// minimp3's 16 KB scratch area used to sit on this task's stack, which forced a
// 20 KB stack. Internal DRAM is now fragmented by Wi-Fi/lwIP and the wake-word
// model, so no contiguous 20 KB block exists and the track failed to start.
// The scratch is passed in from the PSRAM context instead; the remaining
// frame + HalFile + I2S path needs ~3.7 KB, so 6 KB leaves headroom.
constexpr uint32_t kTaskStackBytes = 6144;
constexpr UBaseType_t kTaskPriority = 2;
constexpr unsigned long kStopWaitMs = 1000;
constexpr TickType_t kPausePollTicks = pdMS_TO_TICKS(40);

// Everything the decoder needs, allocated once per session. ~27 KB, PSRAM
// first: mp3dec_t is 6.5 KB, the input buffer 16 KB and one frame of PCM 4.6 KB.
struct Mp3Context {
  mp3dec_t decoder;
  uint8_t input[kInputBytes];
  int16_t pcm[kChunkSamples];
  void* scratch;  // mp3dec_scratch_size() bytes stored right after this struct
};

Mp3Context* allocContext() {
  const size_t total = sizeof(Mp3Context) + mp3dec_scratch_size();
  void* raw = heap_caps_malloc(total, MALLOC_CAP_SPIRAM);
  if (raw == nullptr) {
    // Fallback: still nothrow, still freed with heap_caps_free().
    raw = std::malloc(total);
  }
  if (raw == nullptr) return nullptr;
  auto* ctx = static_cast<Mp3Context*>(raw);
  ctx->scratch = static_cast<uint8_t*>(raw) + sizeof(Mp3Context);
  return ctx;
}

// Heap watermark for the on-device V5 check: one line at session start and one
// after teardown, so the serial log alone proves the buffers and TLS pool came
// back. LOG_INF is compiled out in release builds.
void logHeap(const char* when) {
  LOG_INF("MP3", "%s: iFree %u iLargest %u psram %u", when,
          static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
          static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
}

// ID3v2 tags sit at the start of the file and would be fed to the decoder as
// garbage (which it would then have to resync past). The size field is
// syncsafe: 28 bits, 7 per byte.
void seekPastId3v2(HalFile& file) {
  uint8_t header[10];
  if (file.read(header, sizeof(header)) != static_cast<int>(sizeof(header))) {
    return;
  }
  if (header[0] != 'I' || header[1] != 'D' || header[2] != '3') {
    file.seek(0);
    return;
  }
  const uint32_t size = (static_cast<uint32_t>(header[6] & 0x7F) << 21) |
                        (static_cast<uint32_t>(header[7] & 0x7F) << 14) |
                        (static_cast<uint32_t>(header[8] & 0x7F) << 7) | static_cast<uint32_t>(header[9] & 0x7F);
  const uint32_t total = 10 + size + ((header[5] & 0x10) != 0 ? 10 : 0);
  if (!file.seek(total)) {
    LOG_ERR("MP3", "ID3v2 size %lu past EOF", static_cast<unsigned long>(total));
  }
}

// Open an HTTP(S) MP3 stream. `url` is rewritten in place while following
// redirects (Radio Browser's url_resolved is normally final, but public streams
// do move). Returns nullptr on any failure, so the caller can surface an error
// instead of decoding an error page.
constexpr int kStreamTimeoutMs = 10000;
constexpr int kMaxRedirects = 5;

esp_http_client_handle_t openStream(char* url, size_t urlSize) {
  // Never touch lwIP with the radio down. If Wi-Fi was never brought up this
  // boot, tcpip_init() has not run and its core lock is NULL; the DNS lookup
  // inside esp_http_client_open() then lands in sys_mutex_lock and asserts
  // (xQueueSemaphoreTake(NULL), observed as an instant reboot when a favourite
  // station was played offline). The favourites list is read from SD and is
  // reachable without a link, so this is a normal state, not a corner case.
  if (!WiFi.isConnected()) {
    LOG_ERR("MP3", "stream needs Wi-Fi");
    return nullptr;
  }

  // PSRAM-first mbedTLS allocator, same as every other TLS client on this board:
  // the handshake needs two ~16.5 KB buffers, and Wi-Fi leaves the internal heap
  // with only one large block (measured ~49 KB) once TLS is up.
  NetBootstrap::ensureTlsAllocator();

  for (int hop = 0; hop <= kMaxRedirects; ++hop) {
    esp_http_client_config_t config = {};
    config.url = url;
    config.timeout_ms = kStreamTimeoutMs;
    config.buffer_size = 2048;
    config.buffer_size_tx = 512;
    // Verified TLS: this build has CONFIG_ESP_TLS_INSECURE off, so an unverified
    // handshake cannot be set up at all. Plain http:// picks the transport from
    // the scheme and ignores the bundle.
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.keep_alive_enable = false;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
      LOG_ERR("MP3", "stream client init failed");
      return nullptr;
    }
    esp_http_client_set_header(client, "User-Agent", "CrossPoint-ESP32-" CROSSPOINT_VERSION);
    // Without this, ICY metadata (title strings) is interleaved into the MP3 byte
    // stream and the decoder resyncs on garbage.
    esp_http_client_set_header(client, "Icy-MetaData", "0");

    const esp_err_t openErr = esp_http_client_open(client, 0);
    if (openErr != ESP_OK) {
      LOG_ERR("MP3", "stream open failed (%s): %s", esp_err_to_name(openErr), url);
      esp_http_client_cleanup(client);
      return nullptr;
    }
    esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);

    if (status >= 300 && status < 400) {
      char* location = nullptr;
      if (esp_http_client_get_header(client, "Location", &location) != ESP_OK || location == nullptr ||
          location[0] == '\0') {
        LOG_ERR("MP3", "redirect without Location (HTTP %d)", status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return nullptr;
      }
      if (strlen(location) >= urlSize) {
        LOG_ERR("MP3", "redirect target too long");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return nullptr;
      }
      snprintf(url, urlSize, "%s", location);
      LOG_INF("MP3", "stream redirect %d -> %s", status, url);
      esp_http_client_close(client);
      esp_http_client_cleanup(client);
      continue;
    }
    if (status != 200) {
      LOG_ERR("MP3", "stream HTTP %d", status);
      esp_http_client_close(client);
      esp_http_client_cleanup(client);
      return nullptr;
    }
    LOG_INF("MP3", "stream open: %s", url);
    return client;
  }
  LOG_ERR("MP3", "too many redirects");
  return nullptr;
}

// minimp3 returns interleaved stereo; the MAX98357A path is mono 16-bit. The
// average goes into the left half of the same buffer, so no second PCM block.
void downmixAndScale(int16_t* pcm, int frames, int channels, int volume) {
  if (channels == 2) {
    for (int i = 0; i < frames; i++) {
      pcm[i] = static_cast<int16_t>((static_cast<int32_t>(pcm[2 * i]) + pcm[2 * i + 1]) / 2);
    }
  }
  if (volume != 100) {
    for (int i = 0; i < frames; i++) {
      pcm[i] = static_cast<int16_t>(static_cast<int32_t>(pcm[i]) * volume / 100);
    }
  }
}

}  // namespace

bool MediaPlayer::isPlaying() const {
  const State s = state();
  return s == State::Playing || s == State::Paused || s == State::Stopping;
}

void MediaPlayer::fail(const char* code) {
  snprintf(error, sizeof(error), "%s", code);
  currentState.store(State::Failed, std::memory_order_relaxed);
  LOG_ERR("MP3", "session failed: %s", code);
}

bool MediaPlayer::start(const char* path, uint8_t volumePercent) {
  return startSession(path, /*isStream=*/false, volumePercent);
}

bool MediaPlayer::startStream(const char* url, uint8_t volumePercent) {
  return startSession(url, /*isStream=*/true, volumePercent);
}

bool MediaPlayer::startSession(const char* target, bool isStream, uint8_t volumePercent) {
  if (target == nullptr || target[0] == '\0') {
    return false;
  }
  if (state() != State::Idle) {
    stop();
    if (state() != State::Idle) {
      // A task blocked in I2S/SD I/O has not unwound yet. Starting a second
      // decoder now would fight it for the I2S channel and the SD lock.
      LOG_ERR("MP3", "previous session still stopping");
      return false;
    }
  }

  snprintf(sessionPath, sizeof(sessionPath), "%s", target);
  streamSession = isStream;
  error[0] = '\0';
  stopRequested.store(false, std::memory_order_relaxed);
  pauseRequested.store(false, std::memory_order_relaxed);
  rateHz.store(0, std::memory_order_relaxed);
  volume.store(std::min<uint8_t>(volumePercent, 100), std::memory_order_relaxed);

  if (doneSemaphore == nullptr) {
    doneSemaphore = xSemaphoreCreateBinary();
    if (doneSemaphore == nullptr) {
      LOG_ERR("MP3", "OOM: done semaphore");
      return false;
    }
  }
  // Drop a give left over from the previous session so stop() waits for THIS one.
  xSemaphoreTake(static_cast<SemaphoreHandle_t>(doneSemaphore), 0);

  currentState.store(State::Playing, std::memory_order_relaxed);
  if (wakeWordAudioBegin != nullptr) wakeWordAudioBegin();
  TaskHandle_t handle = nullptr;
  if (xTaskCreate(taskTrampoline, "mp3", kTaskStackBytes, this, kTaskPriority, &handle) != pdPASS) {
    if (wakeWordAudioEnd != nullptr) wakeWordAudioEnd();
    currentState.store(State::Idle, std::memory_order_relaxed);
    LOG_ERR("MP3", "task create failed (largest=%u)",
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    return false;
  }
  taskHandle = handle;
  LOG_INF("MP3", "start%s %s", isStream ? " stream" : "", sessionPath);
  return true;
}

void MediaPlayer::stop() {
  if (state() == State::Idle) {
    return;
  }
  currentState.store(State::Stopping, std::memory_order_relaxed);
  stopRequested.store(true, std::memory_order_relaxed);

  auto sem = static_cast<SemaphoreHandle_t>(doneSemaphore);
  auto handle = static_cast<TaskHandle_t>(taskHandle);
  if (handle == nullptr || sem == nullptr) {
    // The task already finished between the state read and here.
    currentState.store(State::Idle, std::memory_order_relaxed);
    return;
  }
  xSemaphoreTake(sem, pdMS_TO_TICKS(kStopWaitMs));
  // taskMain gives the semaphore just before publishing Idle (so Idle always
  // means "safe to start the next session"). Wait for that final store here;
  // otherwise a start() right after stop() could be overwritten by the old
  // task's Idle store.
  for (int i = 0; i < 20 && state() != State::Idle; ++i) {
    vTaskDelay(1);
  }
  if (taskHandle != nullptr) {
    // Still unwinding (blocked in an I2S write or a slow SD read). Everything it
    // touches is owned by this singleton, so returning is safe; start() refuses
    // to run a second session until it exits.
    LOG_DBG("MP3", "stop timed out, session still unwinding");
  }
}

void MediaPlayer::togglePause() {
  const State s = state();
  if (s != State::Playing && s != State::Paused) {
    return;
  }
  const bool pause = s == State::Playing;
  pauseRequested.store(pause, std::memory_order_relaxed);
  // Optimistic: the task follows within one poll tick. A repaint happens on the
  // key press either way, so the screen is never a tick behind.
  currentState.store(pause ? State::Paused : State::Playing, std::memory_order_relaxed);
}

void MediaPlayer::setVolume(uint8_t percent) {
  volume.store(std::min<uint8_t>(percent, 100), std::memory_order_relaxed);
}

void MediaPlayer::taskTrampoline(void* arg) { static_cast<MediaPlayer*>(arg)->taskMain(); }

void MediaPlayer::taskMain() {
  logHeap("session begin");
  Mp3Context* ctx = allocContext();
  // Full speed for the whole session: i2s_channel_enable() never returns with
  // the CPU parked at LOW_POWER_FREQ (see UiSound.cpp). Held until the task
  // exits, including while paused.
  HalPowerManager::Lock powerLock;

  if (ctx == nullptr) {
    fail("mem");
  } else if (!AUDIO.begin()) {
    fail("audio");
  } else {
    mp3dec_init(&ctx->decoder);
    HalFile file;
    esp_http_client_handle_t http = nullptr;
    bool opened = false;
    if (streamSession) {
      http = openStream(sessionPath, sizeof(sessionPath));
      opened = http != nullptr;
      if (!opened) {
        fail("stream");
      } else {
        // A live stream must outlive the idle radio timer for as long as it plays.
        WIFI_IDLE.arm();
        WIFI_IDLE.hold();
      }
    } else if (Storage.openFileForRead("MP3", sessionPath, file)) {
      seekPastId3v2(file);
      opened = true;
    } else {
      fail("open");
    }

    if (opened) {
      AUDIO.setEnabled(true);
      delay(2);  // MAX98357A ground-switch / bias settle

      // One read path for both sources: SD through the mutex-wrapped HalFile, a
      // stream through esp_http_client_read with its 10 s socket timeout.
      auto readBytes = [&](uint8_t* dst, size_t want) -> int {
        if (http != nullptr) {
          return esp_http_client_read(http, reinterpret_cast<char*>(dst), static_cast<int>(want));
        }
        return file.read(dst, want);
      };

      uint32_t hz = 0;
      size_t buffered = 0;
      bool eof = false;
      bool stopped = false;

      while (!stopRequested.load(std::memory_order_relaxed)) {
        if (pauseRequested.load(std::memory_order_relaxed)) {
          if (state() != State::Paused) {
            currentState.store(State::Paused, std::memory_order_relaxed);
          }
          vTaskDelay(kPausePollTicks);
          continue;
        }
        if (state() == State::Paused) {
          currentState.store(State::Playing, std::memory_order_relaxed);
        }

        if (!eof && buffered < kInputBytes) {
          const int n = readBytes(ctx->input + buffered, kInputBytes - buffered);
          if (n > 0) {
            buffered += static_cast<size_t>(n);
          } else {
            // A stream that stops without the server declaring the body complete
            // is a dropped link, not a finished track: report it.
            if (http != nullptr && !esp_http_client_is_complete_data_received(http)) {
              fail("net");
            }
            eof = true;
          }
        }

        mp3dec_frame_info_t info = {};
        const int frames = mp3dec_decode_frame_scratch(&ctx->decoder, ctx->input, static_cast<int>(buffered), ctx->pcm,
                                                       &info, ctx->scratch);
        if (info.frame_bytes <= 0 && frames <= 0) {
          if (eof) {
            break;  // truncated tail: nothing complete left
          }
          if (buffered == kInputBytes) {
            // The whole buffer holds no frame start: step one byte and retry
            // rather than spinning on the same corrupt window.
            memmove(ctx->input, ctx->input + 1, --buffered);
          }
          continue;
        }

        if (info.frame_bytes > 0) {
          buffered -= static_cast<size_t>(info.frame_bytes);
          if (buffered > 0) {
            memmove(ctx->input, ctx->input + info.frame_bytes, buffered);
          }
        }

        if (frames > 0) {
          if (static_cast<uint32_t>(info.hz) != hz) {
            if (!AUDIO.setSampleRate(static_cast<uint32_t>(info.hz))) {
              fail("clock");
              stopped = true;
              break;
            }
            hz = static_cast<uint32_t>(info.hz);
            rateHz.store(hz, std::memory_order_relaxed);
            LOG_INF("MP3", "%lu Hz %d ch %d kbps", static_cast<unsigned long>(hz), info.channels, info.bitrate_kbps);
          }
          downmixAndScale(ctx->pcm, frames, info.channels, volume.load(std::memory_order_relaxed));
          if (!AUDIO.writePcm(ctx->pcm, static_cast<size_t>(frames))) {
            fail("i2s");
            stopped = true;
            break;
          }
        }

        if (eof && buffered == 0) {
          break;
        }
      }
      (void)stopped;

      // Let the DMA ring empty before cutting the amp ground: switching Q2 under
      // a live stream is an audible pop.
      AUDIO.drain(80);
      AUDIO.setEnabled(false);
      AUDIO.setSampleRate(HalAudio::DEFAULT_SAMPLE_RATE);

      if (http != nullptr) {
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
        // Let the idle manager power the radio down again; nothing else holds it.
        WIFI_IDLE.release();
      }
    }
  }

  if (ctx != nullptr) {
    heap_caps_free(ctx);
  }
  logHeap("session end");
  LOG_INF("MP3", "session end, stack high-water %u B",
          static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
  rateHz.store(0, std::memory_order_relaxed);
  if (wakeWordAudioEnd != nullptr) wakeWordAudioEnd();
  // Publish Idle only after the handle is clear and the done semaphore is given:
  // the UI treats Idle as "safe to start the next track" (auto-advance), and a
  // new session must not race this task's final writes.
  taskHandle = nullptr;
  auto sem = static_cast<SemaphoreHandle_t>(doneSemaphore);
  if (sem != nullptr) {
    xSemaphoreGive(sem);
  }
  currentState.store(State::Idle, std::memory_order_relaxed);
  vTaskDelete(nullptr);
}

#else  // !ONEPAGE_S3

MediaPlayer MediaPlayer::instance;

bool MediaPlayer::isPlaying() const { return false; }
bool MediaPlayer::start(const char*, uint8_t) { return false; }
bool MediaPlayer::startStream(const char*, uint8_t) { return false; }
bool MediaPlayer::startSession(const char*, bool, uint8_t) { return false; }
void MediaPlayer::stop() {}
void MediaPlayer::togglePause() {}
void MediaPlayer::setVolume(uint8_t) {}
void MediaPlayer::taskTrampoline(void*) {}
void MediaPlayer::taskMain() {}
void MediaPlayer::fail(const char*) {}

#endif  // ONEPAGE_S3
