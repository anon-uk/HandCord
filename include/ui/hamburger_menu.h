#ifndef HAMBURGER_MENU_H
#define HAMBURGER_MENU_H

#include <citro2d.h>
#include <string>
#include <vector>

namespace UI {

enum class MenuItemType { QUICK_SWITCH, SERVER_LIST, FRIENDS, INBOX, JOIN_SERVER, SETTINGS, HOME, ACCOUNT_SWITCH, ABOUT };

struct MenuItem {
	std::string label;
	MenuItemType type;
};

class HamburgerMenu {
  public:
	HamburgerMenu();
	~HamburgerMenu() = default;

	void update();
	void render();

	void toggle();
	void open();
	void openQuickSwitcher();
	void close();
	void reset();
	bool isOpen() const { return state == State::OPEN || state == State::OPENING; }
	bool isClosed() const { return state == State::CLOSED; }
	bool isAnimating() const { return state == State::OPENING || state == State::CLOSING; }
	void refreshStrings();

  private:
	enum class State {
		CLOSED,
		OPENING,
		OPEN,
		CLOSING,
		ACCOUNT_SELECTION,
		STATUS_SELECTION,
		DELETE_CONFIRMATION,
		QUICK_SWITCHER,
		EDIT_PROFILE,
		AVATAR_PICKER
	};

	struct QuickEntry {
		std::string label;
		std::string sublabel;
		std::string guildId;
		std::string channelId;
		int channelType = 0; // -1 = guild only
	};

	struct AvatarFileEntry {
		std::string name;
		std::string fullPath;
		bool isDir = false;
	};

	State state;
	float slideProgress;
	int selectedIndex;

	int accountSelectionIndex;
	int accountScrollOffset;
	int statusSelectionIndex = 0;

	std::string quickQuery;
	std::vector<QuickEntry> quickResults;
	int quickIndex = 0;
	int quickScroll = 0;

	int profileMenuIndex = 0;
	std::string avatarBrowserDir = "sdmc:/";
	std::vector<AvatarFileEntry> avatarFiles;
	int avatarFileIndex = 0;
	int avatarFileScroll = 0;

	std::vector<MenuItem> items;

	static const float MENU_WIDTH;
	static const float ANIMATION_SPEED;

	void drawMenuItem(int index, float y, float alpha);
	void drawAccountCard(float x, float y, float alpha);
	void rebuildQuickResults();
	void promptQuickQuery();
	void loadAvatarDirectory(const std::string &dir);
	bool accountCardSelected = false;
};

} // namespace UI

#endif // HAMBURGER_MENU_H
