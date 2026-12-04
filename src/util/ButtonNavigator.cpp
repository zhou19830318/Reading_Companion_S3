#include "ButtonNavigator.h"

const MappedInputManager* ButtonNavigator::mappedInput = nullptr;

namespace {
// Menu rows repeat quickly. The panel refresh takes ~0.7 s anyway and the
// input loop keeps running on the other task, so a 120 ms cadence turns a hold
// into a multi-row jump per visible frame instead of one row per refresh.
constexpr uint16_t MENU_REPEAT_START_MS = 450;
constexpr uint16_t MENU_REPEAT_INTERVAL_MS = 120;
}  // namespace

void ButtonNavigator::onNext(const Callback& callback) {
  onNextPress(callback);
  onContinuousWith(getNextButtons(), MENU_REPEAT_START_MS, MENU_REPEAT_INTERVAL_MS, callback);
}

void ButtonNavigator::onPrevious(const Callback& callback) {
  onPreviousPress(callback);
  onContinuousWith(getPreviousButtons(), MENU_REPEAT_START_MS, MENU_REPEAT_INTERVAL_MS, callback);
}

void ButtonNavigator::onPressAndContinuous(const Buttons& buttons, const Callback& callback) {
  onPress(buttons, callback);
  onContinuous(buttons, callback);
}

void ButtonNavigator::onNextPress(const Callback& callback) { onPress(getNextButtons(), callback); }

void ButtonNavigator::onPreviousPress(const Callback& callback) { onPress(getPreviousButtons(), callback); }

void ButtonNavigator::onNextRelease(const Callback& callback) { onRelease(getNextButtons(), callback); }

void ButtonNavigator::onPreviousRelease(const Callback& callback) { onRelease(getPreviousButtons(), callback); }

void ButtonNavigator::onNextContinuous(const Callback& callback) { onContinuous(getNextButtons(), callback); }

void ButtonNavigator::onPreviousContinuous(const Callback& callback) { onContinuous(getPreviousButtons(), callback); }

void ButtonNavigator::onPress(const Buttons& buttons, const Callback& callback) {
  const bool wasPressed = std::any_of(buttons.begin(), buttons.end(), [](const MappedInputManager::Button button) {
    return mappedInput != nullptr && mappedInput->wasPressed(button);
  });

  if (wasPressed) {
    callback();
  }
}

void ButtonNavigator::onRelease(const Buttons& buttons, const Callback& callback) {
  const bool wasReleased = std::any_of(buttons.begin(), buttons.end(), [](const MappedInputManager::Button button) {
    return mappedInput != nullptr && mappedInput->wasReleased(button);
  });

  if (wasReleased) {
    if (lastContinuousNavTime == 0) {
      callback();
    }

    lastContinuousNavTime = 0;
  }
}

void ButtonNavigator::onContinuous(const Buttons& buttons, const Callback& callback) {
  onContinuousWith(buttons, continuousStartMs, continuousIntervalMs, callback);
}

void ButtonNavigator::onContinuousWith(const Buttons& buttons, const uint16_t startMs, const uint16_t intervalMs,
                                       const Callback& callback) {
  if (mappedInput == nullptr) return;

  const bool isPressed = std::any_of(buttons.begin(), buttons.end(), [](const MappedInputManager::Button button) {
    return mappedInput->isPressed(button);
  });
  if (!isPressed) return;
  if (mappedInput->getHeldTime() <= startMs) return;

  const uint32_t now = millis();
  if (lastContinuousNavTime != 0 && now - lastContinuousNavTime <= intervalMs) return;

  callback();
  lastContinuousNavTime = now;
}

int ButtonNavigator::nextIndex(const int currentIndex, const int totalItems) {
  if (totalItems <= 0) return 0;

  // Every list wraps: Up on the first item lands on the last, Down on the last
  // item lands on the first. The user asked for this consistently across menus
  // and sub-menus, so callers should not need a per-screen wrap flag.
  return (std::max(currentIndex, 0) + 1) % totalItems;
}

int ButtonNavigator::previousIndex(const int currentIndex, const int totalItems) {
  if (totalItems <= 0) return 0;

  return (std::max(currentIndex, 0) + totalItems - 1) % totalItems;
}

int ButtonNavigator::nextPageIndex(const int currentIndex, const int totalItems, const int itemsPerPage) {
  if (totalItems <= 0 || itemsPerPage <= 0) return 0;

  // When items fit on one page, use index navigation instead
  if (totalItems <= itemsPerPage) {
    return nextIndex(currentIndex, totalItems);
  }

  const int lastPageIndex = (totalItems - 1) / itemsPerPage;
  const int currentPageIndex = currentIndex / itemsPerPage;

  if (currentPageIndex < lastPageIndex) {
    return (currentPageIndex + 1) * itemsPerPage;
  }

  // Past the last page: wrap to the first item, matching row navigation.
  return 0;
}

int ButtonNavigator::previousPageIndex(const int currentIndex, const int totalItems, const int itemsPerPage) {
  if (totalItems <= 0 || itemsPerPage <= 0) return 0;

  // When items fit on one page, use index navigation instead
  if (totalItems <= itemsPerPage) {
    return previousIndex(currentIndex, totalItems);
  }

  const int lastPageIndex = (totalItems - 1) / itemsPerPage;
  const int currentPageIndex = currentIndex / itemsPerPage;

  if (currentPageIndex > 0) {
    return (currentPageIndex - 1) * itemsPerPage;
  }

  // Before the first page: wrap to the start of the last page.
  return lastPageIndex * itemsPerPage;
}
