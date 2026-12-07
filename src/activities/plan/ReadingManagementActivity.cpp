#include "ReadingManagementActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include <memory>
#include <string>

#include "MappedInputManager.h"
#include "ReadingPlanListActivity.h"
#include "activities/stats/ReadingStatsActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

void ReadingManagementActivity::onEnter() {
  Activity::onEnter();
  selectedIndex = 0;
  requestUpdate();
}

void ReadingManagementActivity::loop() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    // finish() would pop to HomeActivity after ActivityManager has already
    // destroyed this activity, losing the "which tile" inheritance; ask for
    // the 阅读管理 tile explicitly so Back returns focus where the user left it.
    onGoHome(HomeMenuItem::MANAGEMENT);
    return;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    handleSelection();
    return;
  }

  buttonNavigator.onNext([this] {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, ITEM_COUNT);
    requestUpdate();
  });
  buttonNavigator.onPrevious([this] {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, ITEM_COUNT);
    requestUpdate();
  });
}

void ReadingManagementActivity::handleSelection() {
  if (itemAt(selectedIndex) == Item::Stats) {
    startActivityForResult(std::make_unique<ReadingStatsActivity>(renderer, mappedInput),
                           [this](const ActivityResult&) { requestUpdate(); });
  } else {
    startActivityForResult(std::make_unique<ReadingPlanListActivity>(renderer, mappedInput),
                           [this](const ActivityResult&) { requestUpdate(); });
  }
}

void ReadingManagementActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_READING_MANAGEMENT));

  GUI.drawList(
      renderer, Rect{0, contentTop, pageWidth, pageHeight - contentTop - metrics.buttonHintsHeight}, ITEM_COUNT,
      selectedIndex,
      [](int index) -> std::string {
        return index == 0 ? std::string(tr(STR_READING_STATS)) : std::string(tr(STR_READING_PLANS));
      },
      nullptr, [](int index) { return index == 0 ? UIIcon::Recent : UIIcon::Bookmark; }, nullptr, false, nullptr);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_OPEN), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
