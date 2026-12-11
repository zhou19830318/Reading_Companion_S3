#include "AiHubActivity.h"

#include <I18n.h>
#include <Logging.h>

#include <memory>

#include "activities/ai/AiImageActivity.h"
#if BOARD_HAS_MEETING
#include "activities/ai/MeetingActivity.h"
#endif
#include "activities/voice/VoiceActivity.h"
#include "components/UITheme.h"
#include "components/icons/ai_chat96.h"
#include "components/icons/ai_image96.h"
#if BOARD_HAS_MEETING
#include "components/icons/mascot_listen128.h"
#endif
#include "fontIds.h"

void AiHubActivity::onEnter() {
  Activity::onEnter();
  // The base class does not trigger the first paint; without this the screen
  // keeps showing whatever the previous activity left in the framebuffer until
  // the first key press (ActivityManager only re-renders on request).
  requestUpdate();
}

void AiHubActivity::loop() {
  buttonNavigator.onNext([this] {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, ROW_COUNT);
    requestUpdate();
  });

  buttonNavigator.onPrevious([this] {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, ROW_COUNT);
    requestUpdate();
  });

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    // Push, not replace: Back from either front-end lands back here, so
    // switching between chat and image costs one press.
    if (selectedIndex == 0) {
      LOG_INF("AIHUB", "opening chat");
      activityManager.pushActivity(std::make_unique<VoiceActivity>(renderer, mappedInput));
    } else if (selectedIndex == 1) {
      LOG_INF("AIHUB", "opening image generation");
      activityManager.pushActivity(std::make_unique<AiImageActivity>(renderer, mappedInput));
    }
#if BOARD_HAS_MEETING
    else {
      LOG_INF("AIHUB", "opening meeting notes");
      activityManager.pushActivity(std::make_unique<MeetingActivity>(renderer, mappedInput));
    }
#endif
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    // Return to the AI tile, not the preview card. finish() would pop into a
    // fresh HomeActivity with no initial tile and land on selector 0.
    onGoHome(HomeMenuItem::VOICE);
    return;
  }
}

void AiHubActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto metrics = UITheme::getInstance().getMetrics();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  GUI.drawHeader(renderer, Rect{screen.x, screen.y + metrics.topPadding, screen.width, metrics.headerHeight},
                 tr(STR_VOICE));

  const int contentTop = screen.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight = screen.height - contentTop - metrics.verticalSpacing;

  // The source art already carries its own dark rounded tile, so the two
  // 96 px bitmaps read as app icons rather than as photos inside a card.
  const ChoiceCard cards[ROW_COUNT] = {
      {tr(STR_AI_CHAT), tr(STR_AI_HUB_TAGLINE), AiChat96Icon, 96},
      {tr(STR_AI_IMAGE), tr(STR_AI_IMAGE_HINT), AiImage96Icon, 96},
#if BOARD_HAS_MEETING
      {tr(STR_MEETING), tr(STR_MEETING_HINT), MascotListenIcon, 128},
#endif
  };
  GUI.drawChoiceCards(renderer, Rect{screen.x, contentTop, screen.width, contentHeight}, ROW_COUNT, selectedIndex,
                      cards);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
