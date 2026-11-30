#ifndef INBOX_SCREEN_H
#define INBOX_SCREEN_H

#include "discord/types.h"
#include "ui/screen_manager.h"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace UI {

class InboxScreen : public Screen {
  public:
	InboxScreen();
	~InboxScreen() override;

	void onEnter() override;
	void update() override;
	void renderTop(C3D_RenderTarget *target) override;
	void renderBottom(C3D_RenderTarget *target) override;

  private:
	std::vector<Discord::Message> mentions;
	int selectedIndex = 0;
	int scrollOffset = 0;
	bool isLoading = false;

	std::shared_ptr<bool> aliveToken;
	std::mutex dataMutex;

	int repeatTimer = 0;
	u32 lastKey = 0;

	void refreshMentions();
	void jumpToSelected();

	static constexpr int VISIBLE_ROWS = 4;
	static constexpr float ROW_HEIGHT = 48.0f;
};

} // namespace UI

#endif // INBOX_SCREEN_H
