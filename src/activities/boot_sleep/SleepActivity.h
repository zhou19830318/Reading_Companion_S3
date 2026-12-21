#pragma once
#include "activities/Activity.h"

class Bitmap;

class SleepActivity final : public Activity {
 public:
  explicit SleepActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool fromTimeout = false)
      : Activity("Sleep", renderer, mappedInput), fromTimeout(fromTimeout) {}
  void onEnter() override;
  // The device is about to sleep; do not open a voice capture here.
  bool allowVoiceWake() const override { return false; }

 private:
  void renderDefaultSleepScreen() const;
  // AI-08.5: one gentle line at the bottom of the default sleep screen. Reads
  // the plan store and (only when a pages goal needs it) the 14-day aggregate;
  // silent when the reminder is off, skipped for today, or no plan is active.
  void drawPlanReminderLine() const;
  void renderCustomSleepScreen() const;
  void renderCoverSleepScreen() const;
  void renderBitmapSleepScreen(const Bitmap& bitmap) const;
  void renderLastScreenSleepScreen() const;
  void renderBlankSleepScreen() const;

  bool fromTimeout = false;
};
