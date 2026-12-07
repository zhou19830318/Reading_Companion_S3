#pragma once

#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

// 阅读管理 entry point: one list that opens the reading-stats page and the
// reading-plan list. Both are pushed on top of this activity, so their Back
// button returns here instead of jumping all the way to Home.
class ReadingManagementActivity final : public Activity {
 public:
  ReadingManagementActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("ReadingManagement", renderer, mappedInput) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Item : uint8_t { Stats, Plans };

  static constexpr int ITEM_COUNT = 2;

  ButtonNavigator buttonNavigator;
  int selectedIndex = 0;

  static Item itemAt(int index) { return index == 0 ? Item::Stats : Item::Plans; }
  void handleSelection();
};
