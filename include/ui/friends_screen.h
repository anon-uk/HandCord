#ifndef FRIENDS_SCREEN_H
#define FRIENDS_SCREEN_H

#include "discord/types.h"
#include "ui/screen_manager.h"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace UI {

class FriendsScreen : public Screen {
  public:
	FriendsScreen();
	~FriendsScreen() override;

	void onEnter() override;
	void onExit() override;
	void update() override;
	void renderTop(C3D_RenderTarget *target) override;
	void renderBottom(C3D_RenderTarget *target) override;

  private:
	enum class Tab { ONLINE = 0, ALL = 1, PENDING = 2, BLOCKED = 3 };

	Tab activeTab = Tab::ONLINE;
	std::vector<Discord::Relationship> allRelationships;
	std::vector<Discord::Relationship> filtered;
	int selectedIndex = 0;
	int scrollOffset = 0;
	bool isLoading = false;

	bool actionMenuOpen = false;
	int actionMenuIndex = 0;
	std::vector<std::string> actionLabels;
	std::vector<std::string> actionIds;

	bool groupDmMode = false;
	std::vector<std::string> groupDmSelected;

	std::string lastProfileUserId;
	std::shared_ptr<bool> aliveToken;
	std::mutex dataMutex;

	int repeatTimer = 0;
	u32 lastKey = 0;

	void refreshList();
	void rebuildFiltered();
	void openAddFriendKeyboard();
	void openActionMenu();
	void executeAction(const std::string &action, const Discord::Relationship &rel);
	void openDmWith(const Discord::User &user);
	void createSelectedGroupDm();
	bool isSelectedForGroupDm(const std::string &userId) const;
	void toggleGroupDmUser(const std::string &userId);
	void ensureProfileLoaded();

	static constexpr int VISIBLE_ROWS = 5;
	static constexpr float ROW_HEIGHT = 36.0f;
};

} // namespace UI

#endif // FRIENDS_SCREEN_H
