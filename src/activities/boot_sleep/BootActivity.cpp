#include "BootActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include <string>

#include "fontIds.h"
#include "images/BootAnimationFrames.h"
#include "util/BootChime.h"

namespace {
constexpr int kImageY = 170;
constexpr int kImageWidth = 440;
constexpr unsigned long kFinalFrameHoldMs = 1600;
const uint8_t* kFrames[] = {
    BootFrame00, BootFrame01, BootFrame02, BootFrame03, BootFrame04, BootFrame05, BootFrame06,
    BootFrame07, BootFrame08, BootFrame09, BootFrame10, BootFrame11, BootFrame12, BootFrame13,
    BootFrame14, BootFrame15, BootFrame16, BootFrame17, BootFrame18, BootFrame19,
};
constexpr size_t kFrameCount = sizeof(kFrames) / sizeof(kFrames[0]);
}  // namespace

void BootActivity::onEnter() {
  Activity::onEnter();

  frameIndex = 0;
  animationComplete = false;
  requestUpdateAndWait();
  // After the first frame is on the panel: the sound's task must not compete
  // with the initial full refresh.
  BootChime::startIfEnabled();
  nextFrameMs = millis();
}

void BootActivity::onExit() {
  Activity::onExit();
  BootChime::stop();
}

void BootActivity::loop() {
  if (animationComplete || static_cast<long>(millis() - nextFrameMs) < 0) {
    return;
  }

  if (frameIndex + 1 >= kFrameCount) {
    animationComplete = true;
    return;
  }

  frameIndex++;
  requestUpdateAndWait();
  nextFrameMs = millis() + (frameIndex + 1 == kFrameCount ? kFinalFrameHoldMs : 0);
}

void BootActivity::render(RenderLock&&) {
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();
  renderer.drawImage(kFrames[frameIndex], (pageWidth - kImageWidth) / 2, kImageY, kBootFrameWidth, kBootFrameHeight);

  std::string booting = tr(STR_BOOTING);
  const size_t dotCount = (frameIndex * 4 + kFrameCount - 1) / kFrameCount;
  booting.append(dotCount, '.');
  renderer.drawCenteredText(SMALL_FONT_ID, pageHeight / 2 + 125, booting.c_str());
  renderer.drawCenteredText(SMALL_FONT_ID, pageHeight - 30, CROSSPOINT_VERSION);

  renderer.displayBuffer(frameIndex == 0 ? HalDisplay::FULL_REFRESH : HalDisplay::FAST_REFRESH);
}
