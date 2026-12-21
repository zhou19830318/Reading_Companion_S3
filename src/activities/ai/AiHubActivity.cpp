#include "AiHubActivity.h"

#include <I18n.h>
#include <Logging.h>

#include <memory>

#include "activities/ai/AiImageActivity.h"
#include "activities/ai/MeetingActivity.h"
#include "activities/voice/VoiceActivity.h"
#include "components/UITheme.h"
#include "components/icons/ai_chat96.h"
#include "components/icons/ai_image96.h"
#include "components/icons/mascot_listen128.h"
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
    } else {
      LOG_INF("AIHUB", "opening meeting notes");
      activityManager.pushActivity(std::make_unique<MeetingActivity>(renderer, mappedInput));
    }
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
      {tr(STR_MEETING), tr(STR_MEETING_HINT), MascotListenIcon, 128},
  };
  GUI.drawChoiceCards(renderer, Rect{screen.x, contentTop, screen.width, contentHeight}, ROW_COUNT, selectedIndex,
                      cards);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}

// ── digital-twin ui hooks ──────────────────────────────────────────────────

namespace {

const char* aiHubRowId(int row) {
  switch (row) {
    case 0:
      return "ai_chat";
    case 1:
      return "ai_image";
    case 2:
      return "meeting";
    default:
      return "";
  }
}

}  // namespace

bool AiHubActivity::twinUiInfo(DeviceTwin::UiInfo& info) {
  DeviceTwin::copyAscii(info.menu, sizeof(info.menu), "ai_hub");
  DeviceTwin::copyUtf8(info.title, sizeof(info.title), tr(STR_VOICE));
  info.selectedIndex = selectedIndex;
  info.itemCount = ROW_COUNT;
  info.canBack = true;
  return true;
}

DeviceTwin::UiActionStatus AiHubActivity::twinUiList(int32_t page, int32_t count, DeviceTwin::UiListPage& out) {
  if (page < 1 || count < 1 || static_cast<size_t>(count) > DeviceTwin::Limit::kUiPageMaxItems) {
    return DeviceTwin::UiActionStatus::InvalidParams;
  }
  const int32_t total = ROW_COUNT;
  const int64_t offset = static_cast<int64_t>(page - 1) * count;
  if (offset >= total && !(page == 1 && total == 0)) return DeviceTwin::UiActionStatus::OutOfRange;
  const StrId labels[ROW_COUNT] = {StrId::STR_AI_CHAT, StrId::STR_AI_IMAGE, StrId::STR_MEETING};
  const StrId hints[ROW_COUNT] = {StrId::STR_AI_HUB_TAGLINE, StrId::STR_AI_IMAGE_HINT, StrId::STR_MEETING_HINT};
  out = DeviceTwin::UiListPage{};
  DeviceTwin::copyAscii(out.menu, sizeof(out.menu), "ai_hub");
  DeviceTwin::copyUtf8(out.title, sizeof(out.title), tr(STR_VOICE));
  out.selectedIndex = selectedIndex;
  out.canBack = true;
  out.page = page;
  out.count = count;
  out.total = total;
  uint8_t written = 0;
  for (int32_t i = static_cast<int32_t>(offset); i < total && written < count &&
                                                 written < DeviceTwin::Limit::kUiPageMaxItems;
       ++i) {
    auto& item = out.items[written++];
    DeviceTwin::copyAscii(item.id, sizeof(item.id), aiHubRowId(i));
    DeviceTwin::copyUtf8(item.label, sizeof(item.label), I18N.get(labels[i]));
    DeviceTwin::copyAscii(item.kind, sizeof(item.kind), "screen");
    DeviceTwin::copyUtf8(item.value, sizeof(item.value), I18N.get(hints[i]));
  }
  out.itemCount = written;
  return DeviceTwin::UiActionStatus::Ok;
}

DeviceTwin::UiActionStatus AiHubActivity::twinUiSelect(const char* item, bool hasItem, int32_t index,
                                                        bool hasIndex) {
  if (hasItem == hasIndex) return DeviceTwin::UiActionStatus::InvalidParams;
  int row = -1;
  if (hasItem) {
    if (item == nullptr || item[0] == '\0') return DeviceTwin::UiActionStatus::InvalidParams;
    for (int i = 0; i < ROW_COUNT; ++i) {
      if (std::strcmp(aiHubRowId(i), item) == 0 || (i == 0 && std::strcmp(item, "voice") == 0) ||
          (i == 2 && std::strcmp(item, "meeting_notes") == 0)) {
        row = i;
        break;
      }
    }
    if (row < 0) return DeviceTwin::UiActionStatus::InvalidParams;
  } else {
    if (index < 0 || index >= ROW_COUNT) return DeviceTwin::UiActionStatus::OutOfRange;
    row = index;
  }
  selectedIndex = row;
  requestUpdate();
  if (row == 0) {
    activityManager.pushActivity(std::make_unique<VoiceActivity>(renderer, mappedInput));
  } else if (row == 1) {
    activityManager.pushActivity(std::make_unique<AiImageActivity>(renderer, mappedInput));
  } else {
    activityManager.pushActivity(std::make_unique<MeetingActivity>(renderer, mappedInput));
  }
  return DeviceTwin::UiActionStatus::Ok;
}

DeviceTwin::UiActionStatus AiHubActivity::twinUiBack() {
  onGoHome(HomeMenuItem::VOICE);
  return DeviceTwin::UiActionStatus::Ok;
}
