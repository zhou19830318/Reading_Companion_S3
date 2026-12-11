#pragma once

#include <BoardFeatures.h>

#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

// The AI hub: one chooser between the AI front-ends (chat, image generation,
// and — on boards with a speaker — meeting notes). Home's 助手 entry lands
// here; each row pushes its activity so Back returns to the hub. A chooser
// instead of three home rows keeps the home menu's one-entry-per-feature shape
// (HomeActivity::menuItems).
class AiHubActivity final : public Activity {
 public:
  explicit AiHubActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("AiHub", renderer, mappedInput) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
#if BOARD_HAS_MEETING
  static constexpr int ROW_COUNT = 3;
#else  // !BOARD_HAS_MEETING (C61: chat + image generation only)
  static constexpr int ROW_COUNT = 2;
#endif
  int selectedIndex = 0;
  ButtonNavigator buttonNavigator;
};
