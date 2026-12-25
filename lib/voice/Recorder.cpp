#include "Recorder.h"

#include <Arduino.h>
#include <HalMicrophone.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cmath>

#if defined(ONEPAGE_S3)
// Defined in src/wakeword/WakeWordDetector.cpp; weak so non-wake builds link.
extern "C" void wakeWordSuspendForCapture() __attribute__((weak));
#endif

namespace Voice {

Recorder::~Recorder() { close(); }

bool Recorder::begin(uint32_t sampleRate, uint32_t maxSeconds, uint32_t silenceMs) {
  close();
  maxMs_ = maxSeconds * 1000UL;
  silenceMs_ = (vadRms_ > 0) ? silenceMs : 0;
  capacity_ = static_cast<size_t>(sampleRate) * maxSeconds;

  buffer_ = makeUniqueNoThrow<int16_t[]>(capacity_);
  if (!buffer_) {
    LOG_ERR("REC", "OOM: %u bytes capture buffer", static_cast<unsigned>(capacity_ * sizeof(int16_t)));
    capacity_ = 0;
    error_ = Error::Alloc;
    return false;
  }

  // Local wake-word detection runs its own I2S consumer on S3: pause it and
  // wait for the mic to be released before this capture takes over.
#if defined(ONEPAGE_S3)
  if (wakeWordSuspendForCapture != nullptr) wakeWordSuspendForCapture();
#endif
  if (MIC.isActive()) MIC.end();
  if (!MIC.begin()) {
    buffer_.reset();
    capacity_ = 0;
    error_ = Error::Unavailable;
    return false;
  }

  samples_ = 0;
  resetCounters();
  startMs_ = millis();
  active_ = true;
  error_ = Error::None;
  LOG_INF("REC", "recording %u s (%u samples @ %u Hz, vad %s)", static_cast<unsigned>(maxSeconds),
          static_cast<unsigned>(capacity_), static_cast<unsigned>(sampleRate), silenceMs_ > 0 ? "on" : "off");
  return true;
}

bool Recorder::beginExternal(uint32_t sampleRate, uint32_t maxSeconds) {
  close();
  maxMs_ = maxSeconds * 1000UL;
  silenceMs_ = 0;
  capacity_ = static_cast<size_t>(sampleRate) * maxSeconds;

  buffer_ = makeUniqueNoThrow<int16_t[]>(capacity_);
  if (!buffer_) {
    LOG_ERR("REC", "OOM: %u bytes capture buffer", static_cast<unsigned>(capacity_ * sizeof(int16_t)));
    capacity_ = 0;
    error_ = Error::Alloc;
    return false;
  }

  resetCounters();
  external_ = true;
  startMs_ = millis();
  active_ = true;
  error_ = Error::None;
  LOG_INF("REC", "external capture %u s (%u samples @ %u Hz)", static_cast<unsigned>(maxSeconds),
          static_cast<unsigned>(capacity_), static_cast<unsigned>(sampleRate));
  return true;
}

size_t Recorder::append(const int16_t* src, size_t n) {
  if (!active_ || !external_ || src == nullptr) return 0;
  n = std::min(n, capacity_ - samples_);
  memcpy(buffer_.get() + samples_, src, n * sizeof(int16_t));
  for (size_t i = 0; i < n; i++) {
    const int32_t s = buffer_[samples_ + i];
    const int32_t a = s < 0 ? -s : s;
    if (a > peak_) {
      peak_ = a;
    }
    sumSquares_ += static_cast<int64_t>(s) * s;
    dcSum_ += s;
  }
  samples_ += n;
  updateLevels();
  return n;
}

void Recorder::endExternal() {
  if (!active_ || !external_) return;
  // Latched, not finalised: the next poll() reports Complete so the activity's
  // existing capture-end path runs unchanged.
  externalDone_ = true;
  LOG_INF("REC", "external source finished: %u samples", static_cast<unsigned>(samples_));
}

Recorder::Event Recorder::poll() {
  if (!active_) return Event::NotStarted;

  // External source: no driver to read and no VAD to judge — the injector owns
  // the end (endExternal()); only the duration cap and a full buffer end it here.
  if (external_) {
    if (externalDone_ || millis() - startMs_ >= maxMs_ || samples_ >= capacity_) {
      end();
      return Event::Complete;
    }
    return Event::Recording;
  }

  // The capture is bounded by wall-clock time, not by the sample count: a
  // microphone delivering fewer samples than expected must still finish.
  if (millis() - startMs_ >= maxMs_) {
    end();
    return Event::Complete;
  }

  const size_t want = std::min(CHUNK_SAMPLES, capacity_ - samples_);
  size_t got = 0;
  if (!MIC.read(buffer_.get() + samples_, want, got)) {
    end();
    return Event::ReadFailed;
  }

  // Per-chunk accumulator for the VAD decision (the running sumSquares_ feeds
  // the display-level rms only).
  int64_t chunkSquares = 0;
  for (size_t i = 0; i < got; i++) {
    const int32_t s = buffer_[samples_ + i];
    const int32_t a = s < 0 ? -s : s;
    if (a > peak_) {
      peak_ = a;
    }
    const int64_t sq = static_cast<int64_t>(s) * s;
    sumSquares_ += sq;
    chunkSquares += sq;
    dcSum_ += s;
  }
  int16_t chunkPeak = 0;
  for (size_t i = 0; i < got; i++) {
    const int32_t a = buffer_[samples_ + i] < 0 ? -static_cast<int32_t>(buffer_[samples_ + i])
                                                : static_cast<int32_t>(buffer_[samples_ + i]);
    if (a > chunkPeak) chunkPeak = static_cast<int16_t>(a > 32767 ? 32767 : a);
  }
  static uint32_t dbgChunkSeq = 0;
  const uint32_t chunkSeq = ++dbgChunkSeq;
  if ((chunkSeq % 10u) == 1u) {
    LOG_INF("REC", "chunk#%lu t=%lu want=%u got=%u peak=%d", static_cast<unsigned long>(chunkSeq),
            static_cast<unsigned long>(millis() - startMs_), static_cast<unsigned>(want), static_cast<unsigned>(got),
            static_cast<int>(chunkPeak));
  }
  samples_ += got;
  updateLevels();

  // VAD stop: silence after speech ends the capture early. Timed in *audio*
  // time, not wall-clock: each chunk covers an exact slice of audio
  // (CHUNK_SAMPLES at the sample rate), so a 1.5 s stop is exact and a stalled
  // read cannot inflate the counters. Judged on this chunk's own rms — the
  // running average that updateLevels() computes is dragged far above the
  // threshold by a loud passage for seconds after speech stops, so using it
  // here would never fire.
  if (silenceMs_ > 0 && got > 0) {
    const uint32_t chunkMs = static_cast<uint32_t>((got * 1000ULL) / 16000);
    const int32_t chunkRms = static_cast<int32_t>(sqrtf(static_cast<float>(chunkSquares) / static_cast<float>(got)));
    // The first three complete chunks are used as an ambient baseline.  The
    // threshold is never allowed below the configured floor, but in a noisy
    // room it follows the floor instead of treating every noise burst as
    // speech.  A small margin keeps weak far-field speech above the floor.
    if (noiseFloorChunks_ < 3 && chunkRms < vadRms_) {
      noiseFloorSum_ += chunkRms;
      ++noiseFloorChunks_;
      noiseFloorRms_ = static_cast<int32_t>(noiseFloorSum_ / noiseFloorChunks_);
      vadThresholdUsed_ = std::max(vadRms_, noiseFloorRms_ * 2 + 40);
    }
    const int32_t threshold = std::max(vadRms_, noiseFloorRms_ * 2 + 40);
    vadThresholdUsed_ = threshold;
    if ((chunkSeq % 5u) == 1u) {
      LOG_INF("REC", "chunk#%lu t=%lu ms=%u rms=%ld thr=%ld floor=%ld %s", static_cast<unsigned long>(chunkSeq),
              static_cast<unsigned long>(millis() - startMs_), static_cast<unsigned>(chunkMs),
              static_cast<long>(chunkRms), static_cast<long>(threshold), static_cast<long>(noiseFloorRms_),
              chunkRms >= threshold ? "VOICED" : "quiet");
    }
    if (!haveChunkRms_ || chunkRms < minChunkRms_) {
      minChunkRms_ = chunkRms;
    }
    if (!haveChunkRms_ || chunkRms > maxChunkRms_) {
      maxChunkRms_ = chunkRms;
    }
    haveChunkRms_ = true;
    if (chunkRms >= threshold) {
      voicedMs_ += chunkMs;
      silenceRunMs_ = 0;
    } else {
      silenceRunMs_ += chunkMs;
    }
    if (voicedMs_ >= VOICED_MIN_MS && silenceRunMs_ >= silenceMs_) {
      endedBySilence_ = true;
      end();
      return Event::Complete;
    }
  }

  // Nothing at all from the RX path by now means the capture cannot succeed.
  if (samples_ == 0 && millis() - startMs_ >= SILENT_TIMEOUT_MS) {
    end();
    return Event::NoAudio;
  }
  if (samples_ >= capacity_) {
    end();
    return Event::Complete;
  }
  return Event::Recording;
}

void Recorder::end() {
  if (active_) {
    if (!external_) MIC.end();
    active_ = false;
    if (haveChunkRms_) {
      LOG_INF("REC", "capture levels: chunkRms %ld..%ld (thr %ld, floor %ld, voiced %lu ms, silence %lu ms)",
              static_cast<long>(minChunkRms_), static_cast<long>(maxChunkRms_), static_cast<long>(vadThresholdUsed_),
              static_cast<long>(noiseFloorRms_), static_cast<unsigned long>(voicedMs_),
              static_cast<unsigned long>(silenceRunMs_));
    }
  }
  // Recomputed here as well as per chunk so a capture ended early still reports
  // its levels, and so end() is meaningful on an untouched Recorder.
  updateLevels();
  dcOffset_ = samples_ > 0 ? static_cast<int32_t>(dcSum_ / static_cast<int64_t>(samples_)) : 0;
}

void Recorder::close() {
  end();
  buffer_.reset();
  capacity_ = 0;
  resetCounters();
  error_ = Error::None;
}

void Recorder::resetCounters() {
  samples_ = 0;
  peak_ = 0;
  sumSquares_ = 0;
  dcSum_ = 0;
  rms_ = 0;
  dcOffset_ = 0;
  silenceRunMs_ = 0;
  voicedMs_ = 0;
  minChunkRms_ = 0;
  maxChunkRms_ = 0;
  vadThresholdUsed_ = vadRms_;
  noiseFloorRms_ = 0;
  noiseFloorSum_ = 0;
  noiseFloorChunks_ = 0;
  haveChunkRms_ = false;
  endedBySilence_ = false;
  external_ = false;
  externalDone_ = false;
}

uint32_t Recorder::elapsedMs() const { return active_ ? static_cast<uint32_t>(millis() - startMs_) : 0; }

void Recorder::updateLevels() {
  rms_ = samples_ > 0 ? static_cast<int32_t>(sqrtf(static_cast<float>(sumSquares_) / static_cast<float>(samples_))) : 0;
}

}  // namespace Voice
