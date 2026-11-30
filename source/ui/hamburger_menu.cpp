#include "ui/hamburger_menu.h"
#include "core/config.h"
#include "core/i18n.h"
#include "core/log.h"
#include "core/updater.h"
#include "discord/avatar_cache.h"
#include "discord/discord_client.h"
#include "ui/image_manager.h"
#include "ui/screen_manager.h"
#include "utils/redraw.h"
#include "utils/utf8_utils.h"
#include <3ds.h>
#include <algorithm>
#include <cctype>
#include <citro2d.h>
#include <dirent.h>
#include <sys/stat.h>
#include <vector>

namespace UI {

const float HamburgerMenu::MENU_WIDTH = 200.0f;
const float HamburgerMenu::ANIMATION_SPEED = 0.2f;

HamburgerMenu::HamburgerMenu()
    : state(State::CLOSED), slideProgress(0.0f), selectedIndex(0), accountSelectionIndex(0), accountScrollOffset(0) {
	refreshStrings();
}

void HamburgerMenu::refreshStrings() {
	items.clear();
	items.push_back({TR("menu.quick_switcher"), MenuItemType::QUICK_SWITCH});
	items.push_back({TR("menu.servers"), MenuItemType::SERVER_LIST});
	items.push_back({TR("menu.friends"), MenuItemType::FRIENDS});
	items.push_back({TR("menu.inbox"), MenuItemType::INBOX});
	items.push_back({TR("menu.join_server"), MenuItemType::JOIN_SERVER});
	items.push_back({TR("menu.settings"), MenuItemType::SETTINGS});
	items.push_back({TR("menu.about"), MenuItemType::ABOUT});
}

void HamburgerMenu::toggle() {
	if (state == State::CLOSED || state == State::CLOSING) {
		open();
	} else {
		close();
	}
}

void HamburgerMenu::open() {
	if (state != State::OPEN) {
		state = State::OPENING;
		Logger::log("Opening Hamburger Menu");
	}
}

void HamburgerMenu::openQuickSwitcher() {
	quickQuery.clear();
	quickIndex = 0;
	quickScroll = 0;
	slideProgress = 0.0f;
	state = State::QUICK_SWITCHER;
	promptQuickQuery();
	rebuildQuickResults();
	Utils::requestRedraw();
}

void HamburgerMenu::close() {
	if (state != State::CLOSED) {
		if (state == State::QUICK_SWITCHER || state == State::EDIT_PROFILE || state == State::AVATAR_PICKER) {
			state = State::CLOSED;
			slideProgress = 0.0f;
			return;
		}
		state = State::CLOSING;
		if (state != State::ACCOUNT_SELECTION) {
			accountSelectionIndex = 0;
			accountScrollOffset = 0;
		}
		Logger::log("Closing Hamburger Menu");
	}
}

void HamburgerMenu::reset() {
	state = State::CLOSED;
	slideProgress = 0.0f;
	selectedIndex = 0;
	accountCardSelected = false;
	accountSelectionIndex = 0;
	accountScrollOffset = 0;
}

void HamburgerMenu::promptQuickQuery() {
	SwkbdState swkbd;
	char buf[96] = {0};
	swkbdInit(&swkbd, SWKBD_TYPE_NORMAL, 2, sizeof(buf) - 1);
	swkbdSetHintText(&swkbd, TR("quick_switcher.hint").c_str());
	if (!quickQuery.empty()) {
		swkbdSetInitialText(&swkbd, quickQuery.c_str());
	}
	swkbdSetButton(&swkbd, SWKBD_BUTTON_LEFT, TR("common.cancel").c_str(), false);
	swkbdSetButton(&swkbd, SWKBD_BUTTON_RIGHT, TR("common.search").c_str(), true);
	if (swkbdInputText(&swkbd, buf, sizeof(buf)) == SWKBD_BUTTON_RIGHT) {
		quickQuery = buf;
		quickIndex = 0;
		quickScroll = 0;
	}
	Utils::requestRedraw();
}

void HamburgerMenu::rebuildQuickResults() {
	quickResults.clear();
	std::string qLower = quickQuery;
	std::transform(qLower.begin(), qLower.end(), qLower.begin(),
	               [](unsigned char c) { return (char)std::tolower(c); });

	auto matches = [&](const std::string &a, const std::string &b) {
		if (qLower.empty()) {
			return true;
		}
		std::string combo = a + " " + b;
		std::transform(combo.begin(), combo.end(), combo.begin(),
		               [](unsigned char c) { return (char)std::tolower(c); });
		return combo.find(qLower) != std::string::npos;
	};

	auto &client = Discord::DiscordClient::getInstance();
	std::lock_guard<std::recursive_mutex> lock(client.getMutex());

	for (const auto &dm : client.getPrivateChannels()) {
		std::string name = dm.name;
		if (name.empty() && !dm.recipients.empty()) {
			name = dm.recipients[0].global_name.empty() ? dm.recipients[0].username : dm.recipients[0].global_name;
		}
		if (name.empty()) {
			continue;
		}
		std::string sub = (dm.type == 3) ? TR("group_dm.label") : TR("server.direct_messages");
		if (matches(name, sub)) {
			quickResults.push_back({"@ " + name, sub, "DM", dm.id, dm.type});
		}
		if (quickResults.size() >= 80) {
			return;
		}
	}

	for (const auto &g : client.getGuilds()) {
		if (matches(g.name, "")) {
			quickResults.push_back({g.name, TR("quick_switcher.server"), g.id, "", -1});
		}
		for (const auto &ch : g.channels) {
			if (!ch.viewable) {
				continue;
			}
			if (ch.type != 0 && ch.type != 5 && ch.type != 15 && ch.type != 16) {
				continue;
			}
			if (matches(ch.name, g.name)) {
				quickResults.push_back({"#" + ch.name, g.name, g.id, ch.id, ch.type});
			}
			if (quickResults.size() >= 80) {
				return;
			}
		}
	}
}

void HamburgerMenu::loadAvatarDirectory(const std::string &dir) {
	avatarBrowserDir = dir;
	avatarFiles.clear();
	avatarFileIndex = 0;
	avatarFileScroll = 0;

	DIR *d = opendir(dir.c_str());
	if (!d) {
		return;
	}
	struct dirent *ent;
	std::vector<AvatarFileEntry> dirs;
	std::vector<AvatarFileEntry> imgs;
	while ((ent = readdir(d)) != nullptr) {
		std::string name = ent->d_name;
		if (name == "." || name == "..") {
			continue;
		}
		std::string full = dir;
		if (!full.empty() && full.back() != '/') {
			full += '/';
		}
		full += name;

		struct stat st = {0};
		if (stat(full.c_str(), &st) != 0) {
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			dirs.push_back({name + "/", full, true});
		} else {
			std::string lower = name;
			std::transform(lower.begin(), lower.end(), lower.begin(),
			               [](unsigned char c) { return (char)std::tolower(c); });
			auto endsWith = [&](const char *ext) {
				size_t el = strlen(ext);
				return lower.size() > el && lower.compare(lower.size() - el, el, ext) == 0;
			};
			if (endsWith(".png") || endsWith(".jpg") || endsWith(".jpeg") || endsWith(".gif") || endsWith(".webp")) {
				imgs.push_back({name, full, false});
			}
		}
	}
	closedir(d);

	std::sort(dirs.begin(), dirs.end(), [](const auto &a, const auto &b) { return a.name < b.name; });
	std::sort(imgs.begin(), imgs.end(), [](const auto &a, const auto &b) { return a.name < b.name; });
	for (auto &e : dirs) {
		avatarFiles.push_back(std::move(e));
	}
	for (auto &e : imgs) {
		avatarFiles.push_back(std::move(e));
	}
}

void HamburgerMenu::update() {
	if (state == State::OPENING) {
		slideProgress += ANIMATION_SPEED;
		if (slideProgress >= 1.0f) {
			slideProgress = 1.0f;
			state = State::OPEN;
		}
	} else if (state == State::CLOSING) {
		slideProgress -= ANIMATION_SPEED;
		if (slideProgress <= 0.0f) {
			slideProgress = 0.0f;
			state = State::CLOSED;
		}
	}

	if (state == State::OPEN) {
		u32 kDown = hidKeysDown();

		if (kDown & KEY_DOWN) {
			if (!accountCardSelected) {
				if (selectedIndex < (int)items.size() - 1) {
					selectedIndex++;
				} else {
					accountCardSelected = true;
				}
			}
		} else if (kDown & KEY_UP) {
			if (accountCardSelected) {
				accountCardSelected = false;
			} else if (selectedIndex > 0) {
				selectedIndex--;
			}
		} else if (kDown & KEY_A) {
			if (accountCardSelected) {
				state = State::ACCOUNT_SELECTION;
				accountSelectionIndex = Config::getInstance().getCurrentAccountIndex();
				if (accountSelectionIndex < 0) {
					accountSelectionIndex = 0;
				}

				if (accountSelectionIndex >= 4) {
					accountScrollOffset = accountSelectionIndex - 3;
				} else {
					accountScrollOffset = 0;
				}
				return;
			} else {
				const auto &item = items[selectedIndex];
				Logger::log("Menu selected: %s", item.label.c_str());

				ScreenManager &sm = ScreenManager::getInstance();
				switch (item.type) {
				case MenuItemType::QUICK_SWITCH:
					openQuickSwitcher();
					return;
				case MenuItemType::SERVER_LIST:
					sm.setSelectedGuildId("");
					sm.setScreen(ScreenType::GUILD_LIST);
					close();
					return;
				case MenuItemType::FRIENDS:
					sm.pushScreen(ScreenType::FRIENDS);
					close();
					return;
				case MenuItemType::INBOX:
					sm.pushScreen(ScreenType::INBOX);
					close();
					return;
				case MenuItemType::JOIN_SERVER: {
					close();
					SwkbdState swkbd;
					char buf[160] = {0};
					swkbdInit(&swkbd, SWKBD_TYPE_NORMAL, 2, sizeof(buf) - 1);
					swkbdSetHintText(&swkbd, TR("server.join_hint").c_str());
					swkbdSetButton(&swkbd, SWKBD_BUTTON_LEFT, TR("common.cancel").c_str(), false);
					swkbdSetButton(&swkbd, SWKBD_BUTTON_RIGHT, TR("common.ok").c_str(), true);
					if (swkbdInputText(&swkbd, buf, sizeof(buf)) == SWKBD_BUTTON_RIGHT && buf[0] != '\0') {
						Discord::DiscordClient::getInstance().acceptInvite(
						    buf, [](const Discord::InviteInfo &info, bool ok) {
							    if (ok) {
								    std::string msg = info.guildName.empty()
								                          ? TR("server.joined")
								                          : (TR("server.joined") + " " + info.guildName);
								    ScreenManager::getInstance().showToast(msg);
							    } else {
								    ScreenManager::getInstance().showToast(TR("server.join_failed"));
							    }
						    });
					}
					return;
				}
				case MenuItemType::SETTINGS:
					sm.pushScreen(ScreenType::SETTINGS);
					close();
					return;
				case MenuItemType::ABOUT:
					sm.pushScreen(ScreenType::ABOUT);
					close();
					return;
				default:
					close();
					return;
				}
			}
		} else if (kDown & KEY_X) {
			if (accountCardSelected) {
				profileMenuIndex = 0;
				state = State::EDIT_PROFILE;
				return;
			}
		} else if (kDown & KEY_Y) {
			if (accountCardSelected) {
				state = State::STATUS_SELECTION;
				Discord::User self = Discord::DiscordClient::getInstance().getCurrentUser();
				switch (self.status) {
				case Discord::UserStatus::ONLINE:
					statusSelectionIndex = 0;
					break;
				case Discord::UserStatus::IDLE:
					statusSelectionIndex = 1;
					break;
				case Discord::UserStatus::DND:
					statusSelectionIndex = 2;
					break;
				case Discord::UserStatus::INVISIBLE:
					statusSelectionIndex = 3;
					break;
				default:
					statusSelectionIndex = 0;
					break;
				}
				return;
			}
		} else if (kDown & KEY_B) {
			close();
		} else if (kDown & KEY_RIGHT) {
			close();
		}
	} else if (state == State::ACCOUNT_SELECTION) {
		u32 kDown = hidKeysDown();
		const auto &accounts = Config::getInstance().getAccounts();
		int totalItems = (int)accounts.size() + 1;

		if (kDown & KEY_DOWN) {
			if (accountSelectionIndex < totalItems - 1) {
				accountSelectionIndex++;
				if (accountSelectionIndex - accountScrollOffset >= 4) {
					accountScrollOffset = accountSelectionIndex - 3;
				}
			}
		} else if (kDown & KEY_UP) {
			if (accountSelectionIndex > 0) {
				accountSelectionIndex--;
				if (accountSelectionIndex < accountScrollOffset) {
					accountScrollOffset = accountSelectionIndex;
				}
			}
		} else if (kDown & KEY_B) {
			state = State::OPEN;
		} else if (kDown & KEY_A) {
			if (accountSelectionIndex < (int)accounts.size()) {
				int currentIndex = Config::getInstance().getCurrentAccountIndex();
				if (accountSelectionIndex != currentIndex) {
					Logger::log("Switching to account index %d", accountSelectionIndex);
					Config::getInstance().selectAccount(accountSelectionIndex);

					Discord::DiscordClient::getInstance().disconnect();

					UI::ImageManager::getInstance().clear();
					Discord::AvatarCache::getInstance().clear();

					ScreenManager::getInstance().setSelectedGuildId("");
					ScreenManager::getInstance().setLastServerIndex(0);
					ScreenManager::getInstance().setLastServerScroll(0);

					ScreenManager::getInstance().setScreen(ScreenType::LOGIN);
				}
				close();
			} else {
				Logger::log("Adding new account requested");

				ScreenManager::getInstance().setScreen(ScreenType::ADD_ACCOUNT);
				close();
			}
		} else if (kDown & KEY_X) {
			if (accountSelectionIndex < (int)accounts.size()) {
				state = State::DELETE_CONFIRMATION;
			}
		}
	} else if (state == State::DELETE_CONFIRMATION) {
		u32 kDown = hidKeysDown();
		if (kDown & KEY_A) {
			const auto &accounts = Config::getInstance().getAccounts();
			if (accountSelectionIndex < (int)accounts.size()) {
				Logger::log("[HamburgerMenu] Deleting account %d", accountSelectionIndex);
				const std::string token = accounts[accountSelectionIndex].token;
				const bool wasCurrent = accountSelectionIndex == Config::getInstance().getCurrentAccountIndex();
				Config::getInstance().removeAccount(accountSelectionIndex);

				const auto &newAccounts = Config::getInstance().getAccounts();
				const bool leaving = wasCurrent || newAccounts.empty();

				auto &client = Discord::DiscordClient::getInstance();
				// Disconnect first: the revoked token would close the gateway with 4004, and the login screen
				// answers that by removing the current account, which is now another one.
				if (leaving) {
					client.disconnect();
				}
				client.revokeToken(token);

				if (leaving) {
					UI::ImageManager::getInstance().clear();
					Discord::AvatarCache::getInstance().clear();
					ScreenManager::getInstance().setSelectedGuildId("");
					ScreenManager::getInstance().setLastServerIndex(0);
					ScreenManager::getInstance().setLastServerScroll(0);
					ScreenManager::getInstance().setScreen(ScreenType::LOGIN);
					close();
					return;
				}

				if (accountSelectionIndex >= (int)newAccounts.size() + 1) {
					accountSelectionIndex = (int)newAccounts.size();
				}
			}
			state = State::ACCOUNT_SELECTION;
		} else if (kDown & KEY_B) {
			state = State::ACCOUNT_SELECTION;
		}
	} else if (state == State::STATUS_SELECTION) {
		u32 kDown = hidKeysDown();
		if (kDown & KEY_DOWN) {
			if (statusSelectionIndex < 5) {
				statusSelectionIndex++;
			}
		} else if (kDown & KEY_UP) {
			if (statusSelectionIndex > 0) {
				statusSelectionIndex--;
			}
		} else if (kDown & KEY_B) {
			state = State::OPEN;
		} else if (kDown & KEY_A) {
			if (statusSelectionIndex == 5) {
				profileMenuIndex = 0;
				state = State::EDIT_PROFILE;
				return;
			}
			if (statusSelectionIndex == 4) {
				SwkbdState swkbd;
				char buf[129] = {0};
				swkbdInit(&swkbd, SWKBD_TYPE_NORMAL, 2, sizeof(buf) - 1);
				swkbdSetHintText(&swkbd, TR("status.custom_hint").c_str());
				std::string cur = Discord::DiscordClient::getInstance().getCurrentUser().customStatus;
				if (!cur.empty()) {
					swkbdSetInitialText(&swkbd, cur.c_str());
				}
				swkbdSetButton(&swkbd, SWKBD_BUTTON_LEFT, TR("common.cancel").c_str(), false);
				swkbdSetButton(&swkbd, SWKBD_BUTTON_RIGHT, TR("common.save").c_str(), true);
				if (swkbdInputText(&swkbd, buf, sizeof(buf)) == SWKBD_BUTTON_RIGHT) {
					std::string text(buf);
					Discord::DiscordClient::getInstance().updateCustomStatus(text, [text](bool ok) {
						if (ok) {
							ScreenManager::getInstance().showToast(
							    TR(text.empty() ? "status.custom_cleared" : "status.custom_updated"));
						}
					});
				}
				state = State::OPEN;
				return;
			}
			Discord::UserStatus newStatus = Discord::UserStatus::ONLINE;
			switch (statusSelectionIndex) {
			case 0:
				newStatus = Discord::UserStatus::ONLINE;
				break;
			case 1:
				newStatus = Discord::UserStatus::IDLE;
				break;
			case 2:
				newStatus = Discord::UserStatus::DND;
				break;
			case 3:
				newStatus = Discord::UserStatus::INVISIBLE;
				break;
			}
			Discord::DiscordClient::getInstance().updatePresence(newStatus);
			state = State::OPEN;
		}
	} else if (state == State::QUICK_SWITCHER) {
		u32 kDown = hidKeysDown();
		const int maxVis = 6;
		if (kDown & KEY_B) {
			state = State::CLOSED;
			slideProgress = 0.0f;
			return;
		} else if (kDown & KEY_Y) {
			promptQuickQuery();
			rebuildQuickResults();
		} else if ((kDown & KEY_DOWN) && !quickResults.empty()) {
			if (quickIndex < (int)quickResults.size() - 1) {
				quickIndex++;
				if (quickIndex >= quickScroll + maxVis) {
					quickScroll = quickIndex - maxVis + 1;
				}
			}
		} else if ((kDown & KEY_UP) && !quickResults.empty()) {
			if (quickIndex > 0) {
				quickIndex--;
				if (quickIndex < quickScroll) {
					quickScroll = quickIndex;
				}
			}
		} else if ((kDown & KEY_A) && quickIndex >= 0 && quickIndex < (int)quickResults.size()) {
			QuickEntry entry = quickResults[quickIndex];
			state = State::CLOSED;
			slideProgress = 0.0f;

			auto &client = Discord::DiscordClient::getInstance();
			auto &sm = ScreenManager::getInstance();
			client.setSelectedGuildId(entry.guildId);
			sm.setSelectedGuildId(entry.guildId);
			if (entry.channelType == -1 || entry.channelId.empty()) {
				sm.setScreen(ScreenType::GUILD_LIST);
			} else if (entry.channelType == 15 || entry.channelType == 16) {
				sm.setForumChannelId(entry.channelId);
				sm.setScreen(ScreenType::FORUM_CHANNEL);
			} else {
				client.setSelectedChannelId(entry.channelId);
				sm.setScreen(ScreenType::MESSAGES);
			}
			return;
		}
	} else if (state == State::EDIT_PROFILE) {
		u32 kDown = hidKeysDown();
		if (kDown & KEY_B) {
			state = (slideProgress > 0.5f) ? State::OPEN : State::CLOSED;
			return;
		} else if (kDown & KEY_UP) {
			if (profileMenuIndex > 0) {
				profileMenuIndex--;
			}
		} else if (kDown & KEY_DOWN) {
			if (profileMenuIndex < 3) {
				profileMenuIndex++;
			}
		} else if (kDown & KEY_A) {
			auto &client = Discord::DiscordClient::getInstance();
			Discord::User me = client.getCurrentUser();
			Discord::UserProfile prof = client.getUserProfile(me.id);
			if (profileMenuIndex == 3) {
				loadAvatarDirectory("sdmc:/");
				state = State::AVATAR_PICKER;
				return;
			}
			SwkbdState swkbd;
			char buf[200] = {0};
			swkbdInit(&swkbd, SWKBD_TYPE_NORMAL, 2, sizeof(buf) - 1);
			if (profileMenuIndex == 0) {
				swkbdSetHintText(&swkbd, TR("profile.edit_display_name").c_str());
				if (!me.global_name.empty()) {
					swkbdSetInitialText(&swkbd, me.global_name.c_str());
				}
			} else if (profileMenuIndex == 1) {
				swkbdSetHintText(&swkbd, TR("profile.edit_bio").c_str());
				if (!prof.bio.empty()) {
					swkbdSetInitialText(&swkbd, prof.bio.c_str());
				}
			} else {
				swkbdSetHintText(&swkbd, TR("profile.edit_pronouns").c_str());
				if (!prof.pronouns.empty()) {
					swkbdSetInitialText(&swkbd, prof.pronouns.c_str());
				}
			}
			swkbdSetButton(&swkbd, SWKBD_BUTTON_LEFT, TR("common.cancel").c_str(), false);
			swkbdSetButton(&swkbd, SWKBD_BUTTON_RIGHT, TR("common.save").c_str(), true);
			if (swkbdInputText(&swkbd, buf, sizeof(buf)) == SWKBD_BUTTON_RIGHT) {
				std::string val(buf);
				std::string dn = (profileMenuIndex == 0) ? val : "__UNCHANGED__";
				std::string bio = (profileMenuIndex == 1) ? val : "__UNCHANGED__";
				std::string pr = (profileMenuIndex == 2) ? val : "__UNCHANGED__";
				client.updateMyProfile(dn, bio, pr, [](bool ok) {
					ScreenManager::getInstance().showToast(TR(ok ? "profile.updated" : "profile.update_failed"));
				});
			}
			Utils::requestRedraw();
		}
	} else if (state == State::AVATAR_PICKER) {
		u32 kDown = hidKeysDown();
		const int maxVis = 6;
		if (kDown & KEY_B) {
			if (avatarBrowserDir != "sdmc:/" && avatarBrowserDir.size() > 6) {
				std::string parent = avatarBrowserDir;
				if (!parent.empty() && parent.back() == '/') {
					parent.pop_back();
				}
				size_t slash = parent.find_last_of('/');
				if (slash != std::string::npos && slash >= 5) {
					parent = parent.substr(0, slash + 1);
				} else {
					parent = "sdmc:/";
				}
				loadAvatarDirectory(parent);
			} else {
				state = State::EDIT_PROFILE;
			}
			return;
		} else if ((kDown & KEY_UP) && !avatarFiles.empty()) {
			if (avatarFileIndex > 0) {
				avatarFileIndex--;
				if (avatarFileIndex < avatarFileScroll) {
					avatarFileScroll = avatarFileIndex;
				}
			}
		} else if ((kDown & KEY_DOWN) && !avatarFiles.empty()) {
			if (avatarFileIndex < (int)avatarFiles.size() - 1) {
				avatarFileIndex++;
				if (avatarFileIndex >= avatarFileScroll + maxVis) {
					avatarFileScroll = avatarFileIndex - maxVis + 1;
				}
			}
		} else if ((kDown & KEY_A) && avatarFileIndex >= 0 && avatarFileIndex < (int)avatarFiles.size()) {
			const auto entry = avatarFiles[avatarFileIndex];
			if (entry.isDir) {
				loadAvatarDirectory(entry.fullPath);
			} else {
				ScreenManager::getInstance().showToast(TR("profile.uploading_avatar"));
				Discord::DiscordClient::getInstance().updateMyAvatar(entry.fullPath, [](bool ok) {
					ScreenManager::getInstance().showToast(TR(ok ? "profile.avatar_updated" : "profile.update_failed"));
				});
				state = State::EDIT_PROFILE;
			}
		}
	}
}

void HamburgerMenu::render() {
	if (state == State::CLOSED) {
		return;
	}

	float x = (slideProgress * MENU_WIDTH) - MENU_WIDTH;
	float alpha = slideProgress;

	drawOverlay(0.96f);

	if (state != State::QUICK_SWITCHER && state != State::EDIT_PROFILE && state != State::AVATAR_PICKER) {
		u32 menuBg = ScreenManager::colorBackgroundDark();
		u8 r = (menuBg >> 0) & 0xFF;
		u8 g = (menuBg >> 8) & 0xFF;
		u8 b = (menuBg >> 16) & 0xFF;
		u32 glassBg = C2D_Color32(r, g, b, 240);

		C2D_DrawRectSolid(x, 0, 0.97f, MENU_WIDTH, 240, glassBg);
		C2D_DrawRectSolid(x + MENU_WIDTH - 1, 0, 0.975f, 1, 240, C2D_Color32(255, 255, 255, 30));
	}

	if (state == State::OPEN || state == State::OPENING || state == State::CLOSING) {
		float y = 6.0f;
		for (size_t i = 0; i < items.size(); i++) {
			drawMenuItem(i, y, alpha);
			y += 25.0f;
		}

		drawAccountCard(x, 240.0f - 52.0f, alpha);
	} else if (state == State::ACCOUNT_SELECTION) {
		float popupW = 280.0f;
		float popupH = 200.0f;
		float popupX = (400.0f - popupW) / 2.0f;
		float popupY = (240.0f - popupH) / 2.0f;

		drawPopupBackground(popupX, popupY, popupW, popupH, 0.98f);

		float padding = 10.0f;
		drawText(popupX + padding, popupY + padding, 0.99f, 0.6f, 0.6f, ScreenManager::colorText(),
		         Core::I18n::getInstance().get("menu.select_account"));

		const auto &accounts = Config::getInstance().getAccounts();
		int maxVisible = 4;
		float itemStartDim = popupY + 40.0f;

		for (int i = 0; i < (int)accounts.size() + 1; i++) {
			if (i < accountScrollOffset || i >= accountScrollOffset + maxVisible) {
				continue;
			}

			float itemY = itemStartDim + (i - accountScrollOffset) * 34.0f;
			u32 color = ScreenManager::colorTextMuted();

			bool isSelected = i == accountSelectionIndex;
			u32 selCol = (i < (int)accounts.size()) ? ScreenManager::colorSelection() : ScreenManager::colorSuccess();
			drawPopupMenuItem(popupX + 5, itemY, popupW - 10, 30.0f, 0.985f, isSelected, selCol);

			if (isSelected) {
				if (i < (int)accounts.size()) {
					color = ScreenManager::colorWhite();
				} else {
					color = ScreenManager::colorBackgroundDark();
				}
			}

			if (i < (int)accounts.size()) {
				std::string label = accounts[i].name;
				if (i == Config::getInstance().getCurrentAccountIndex()) {
					label += TR("menu.active");
				}
				drawText(popupX + 10, itemY + 5, 0.99f, 0.5f, 0.5f, color, label);
			} else {

				drawText(popupX + 10, itemY + 5, 0.99f, 0.5f, 0.5f, color,
				         "+ " + Core::I18n::getInstance().get("menu.add_account"));
			}
		}

		if (accountScrollOffset > 0) {
			drawText(popupX + popupW - 25, popupY + 38, 0.99f, 0.4f, 0.4f, ScreenManager::colorTextMuted(), "\u25B2");
		}
		if ((int)accounts.size() + 1 > accountScrollOffset + maxVisible) {
			drawText(popupX + popupW - 25, popupY + popupH - 42, 0.99f, 0.4f, 0.4f, ScreenManager::colorTextMuted(),
			         "\u25BC");
		}

		drawText(popupX + 10, popupY + popupH - 20, 0.99f, 0.4f, 0.4f, ScreenManager::colorTextMuted(),
		         "\uE000: " + TR("common.select") + "  \uE002: " + TR("common.delete") +
		             "  \uE001: " + TR("common.back"));
	} else if (state == State::DELETE_CONFIRMATION) {
		const auto &accounts = Config::getInstance().getAccounts();
		std::string accName =
		    (accountSelectionIndex < (int)accounts.size()) ? accounts[accountSelectionIndex].name : "Account";

		float cw = 280.0f;
		float ch = 110.0f;
		float cx = (400.0f - cw) / 2.0f;
		float cy = (240.0f - ch) / 2.0f;

		drawOverlay(0.99f);
		drawPopupBackground(cx, cy, cw, ch, 0.995f, 12.0f);

		std::string confirmMsg = Core::I18n::format(TR("menu.delete_confirm"), accName);
		drawCenteredText(cy + 12.0f, 0.997f, 0.5f, 0.5f, ScreenManager::colorText(), confirmMsg, 400.0f);

		drawCenteredText(cy + 42.0f, 0.997f, 0.45f, 0.45f, ScreenManager::colorTextMuted(), TR("menu.delete_warning"),
		                 400.0f);

		std::string help = "\uE000: " + TR("common.delete") + "  \uE001: " + TR("common.cancel");
		drawCenteredText(cy + ch - 22.0f, 0.997f, 0.4f, 0.4f, ScreenManager::colorError(), help, 400.0f);
	} else if (state == State::STATUS_SELECTION) {
		float popupW = 215.0f;
		float popupH = 194.0f;
		float popupX = (400.0f - popupW) / 2.0f;
		float popupY = (240.0f - popupH) / 2.0f;

		drawPopupBackground(popupX, popupY, popupW, popupH, 0.98f);

		float padding = 8.0f;
		drawText(popupX + padding, popupY + padding, 0.99f, 0.55f, 0.55f, ScreenManager::colorText(),
		         TR("menu.status_change"));

		float itemStartDim = popupY + 32.0f;
		for (int i = 0; i < 6; i++) {
			float itemY = itemStartDim + i * 25.0f;
			u32 color = ScreenManager::colorTextMuted();

			bool isSelected = i == statusSelectionIndex;
			drawPopupMenuItem(popupX + 5, itemY, popupW - 10, 23.0f, 0.985f, isSelected,
			                  ScreenManager::colorSelection());

			if (isSelected) {
				color = ScreenManager::colorWhite();
			}

			std::string label = "";
			std::string iconPath = "romfs:/discord-icons/status/offline.png";
			switch (i) {
			case 0:
				label = TR("status.online");
				iconPath = "romfs:/discord-icons/status/online.png";
				break;
			case 1:
				label = TR("status.idle");
				iconPath = "romfs:/discord-icons/status/idle.png";
				break;
			case 2:
				label = TR("status.dnd");
				iconPath = "romfs:/discord-icons/status/donotdisturb.png";
				break;
			case 3:
				label = TR("status.invisible");
				iconPath = "romfs:/discord-icons/status/offline.png";
				break;
			case 4:
				label = TR("status.custom");
				iconPath = "romfs:/discord-icons/pencil.png";
				break;
			case 5:
				label = TR("profile.edit");
				iconPath = "romfs:/discord-icons/pencil.png";
				break;
			}

			C3D_Tex *statTex = ImageManager::getInstance().getLocalImage(iconPath);
			if (statTex) {
				float sSize = 12.0f;
				Tex3DS_SubTexture subtex = {(u16)statTex->width, (u16)statTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
				C2D_Image img = {statTex, &subtex};
				C2D_DrawImageAt(img, popupX + 12, itemY + 11 - (sSize / 2), 0.99f, nullptr, sSize / statTex->width,
				                sSize / statTex->height);
			}
			drawText(popupX + 30, itemY + 3, 0.99f, 0.44f, 0.44f, color, label);
		}
	} else if (state == State::QUICK_SWITCHER) {
		float pw = 340.0f;
		float ph = 216.0f;
		float px = (400.0f - pw) / 2.0f;
		float py = (240.0f - ph) / 2.0f;
		drawPopupBackground(px, py, pw, ph, 0.98f);

		std::string title = TR("menu.quick_switcher");
		if (!quickQuery.empty()) {
			title += ": \"" + quickQuery + "\"";
		}
		drawText(px + 10.0f, py + 8.0f, 0.99f, 0.48f, 0.48f, ScreenManager::colorText(),
		         getTruncatedText(title, pw - 20.0f, 0.48f, 0.48f));

		if (quickResults.empty()) {
			drawCenteredText(py + 96.0f, 0.99f, 0.45f, 0.45f, ScreenManager::colorTextMuted(),
			                 TR("quick_switcher.empty"), 400.0f);
		} else {
			const int maxVis = 6;
			float startY = py + 32.0f;
			int end = std::min((int)quickResults.size(), quickScroll + maxVis);
			for (int i = quickScroll; i < end; ++i) {
				float iy = startY + (i - quickScroll) * 26.0f;
				bool sel = (i == quickIndex);
				drawPopupMenuItem(px + 6.0f, iy, pw - 12.0f, 24.0f, 0.985f, sel, ScreenManager::colorSelection());
				u32 mainCol = sel ? ScreenManager::colorWhite() : ScreenManager::colorText();
				u32 subCol = sel ? C2D_Color32(230, 230, 240, 255) : ScreenManager::colorTextMuted();
				drawRichText(px + 12.0f, iy + 3.0f, 0.99f, 0.42f, 0.42f, mainCol,
				             getTruncatedRichText(quickResults[i].label, 195.0f, 0.42f, 0.42f));
				std::string sub = getTruncatedText(quickResults[i].sublabel, 115.0f, 0.34f, 0.34f);
				float sw = measureText(sub, 0.34f, 0.34f);
				drawText(px + pw - 14.0f - sw, iy + 5.0f, 0.99f, 0.34f, 0.34f, subCol, sub);
			}
		}

		drawText(px + 10.0f, py + ph - 20.0f, 0.99f, 0.38f, 0.38f, ScreenManager::colorTextMuted(),
		         "\uE000: " + TR("common.select") + "   \uE003: " + TR("common.search") +
		             "   \uE001: " + TR("common.close"));
	} else if (state == State::EDIT_PROFILE) {
		float pw = 250.0f;
		float ph = 160.0f;
		float px = (400.0f - pw) / 2.0f;
		float py = (240.0f - ph) / 2.0f;
		drawPopupBackground(px, py, pw, ph, 0.98f);

		drawText(px + 10.0f, py + 8.0f, 0.99f, 0.52f, 0.52f, ScreenManager::colorText(), TR("profile.edit"));
		const char *labels[4] = {"profile.edit_display_name", "profile.edit_bio", "profile.edit_pronouns",
		                         "profile.upload_avatar"};
		for (int i = 0; i < 4; ++i) {
			float iy = py + 34.0f + i * 26.0f;
			bool sel = (i == profileMenuIndex);
			drawPopupMenuItem(px + 6.0f, iy, pw - 12.0f, 24.0f, 0.985f, sel, ScreenManager::colorSelection());
			drawText(px + 14.0f, iy + 4.0f, 0.99f, 0.44f, 0.44f,
			         sel ? ScreenManager::colorWhite() : ScreenManager::colorText(), TR(labels[i]));
		}
		drawText(px + 10.0f, py + ph - 20.0f, 0.99f, 0.38f, 0.38f, ScreenManager::colorTextMuted(),
		         "\uE000: " + TR("common.select") + "   \uE001: " + TR("common.back"));
	} else if (state == State::AVATAR_PICKER) {
		float pw = 330.0f;
		float ph = 212.0f;
		float px = (400.0f - pw) / 2.0f;
		float py = (240.0f - ph) / 2.0f;
		drawPopupBackground(px, py, pw, ph, 0.98f);

		drawText(px + 10.0f, py + 8.0f, 0.99f, 0.44f, 0.44f, ScreenManager::colorText(),
		         getTruncatedText(avatarBrowserDir, pw - 20.0f, 0.44f, 0.44f));

		if (avatarFiles.empty()) {
			drawCenteredText(py + 96.0f, 0.99f, 0.44f, 0.44f, ScreenManager::colorTextMuted(), TR("files.empty"),
			                 400.0f);
		} else {
			const int maxVis = 6;
			int end = std::min((int)avatarFiles.size(), avatarFileScroll + maxVis);
			for (int i = avatarFileScroll; i < end; ++i) {
				float iy = py + 32.0f + (i - avatarFileScroll) * 26.0f;
				bool sel = (i == avatarFileIndex);
				drawPopupMenuItem(px + 6.0f, iy, pw - 12.0f, 24.0f, 0.985f, sel, ScreenManager::colorSelection());
				u32 col = sel ? ScreenManager::colorWhite()
				              : (avatarFiles[i].isDir ? ScreenManager::colorLink() : ScreenManager::colorText());
				drawText(px + 12.0f, iy + 4.0f, 0.99f, 0.42f, 0.42f, col,
				         getTruncatedText(avatarFiles[i].name, pw - 24.0f, 0.42f, 0.42f));
			}
		}
		drawText(px + 10.0f, py + ph - 20.0f, 0.99f, 0.38f, 0.38f, ScreenManager::colorTextMuted(),
		         "\uE000: " + TR("common.select") + "   \uE001: " + TR("common.back"));
	}
}

void HamburgerMenu::drawMenuItem(int index, float y, float alpha) {
	float x = (slideProgress * MENU_WIDTH) - MENU_WIDTH;

	u32 textColor = ScreenManager::colorText();
	if (index == selectedIndex && !accountCardSelected) {
		u32 highlight = ScreenManager::colorSelection();
		drawRoundedRect(x + 8, y, 0.975f, MENU_WIDTH - 16, 23, 6.0f, highlight);
		textColor = ScreenManager::colorWhite();
	} else {
		u32 base = ScreenManager::colorText();
		u8 r = base & 0xFF;
		u8 g = (base >> 8) & 0xFF;
		u8 b = (base >> 16) & 0xFF;
		textColor = C2D_Color32(r, g, b, (int)(255 * alpha));
	}

	drawText(x + 18.0f, y + 3.0f, 0.98f, 0.46f, 0.46f, textColor, items[index].label);

	if (items[index].type == MenuItemType::FRIENDS) {
		int pending = Discord::DiscordClient::getInstance().getPendingIncomingFriendCount();
		if (pending > 0) {
			std::string badge = std::to_string(pending);
			float bw = std::max(18.0f, measureText(badge, 0.36f, 0.36f) + 8.0f);
			drawRoundedRect(x + MENU_WIDTH - 16.0f - bw, y + 3.0f, 0.985f, bw, 17.0f, 8.0f,
			                ScreenManager::colorError());
			float tw = measureText(badge, 0.36f, 0.36f);
			drawText(x + MENU_WIDTH - 16.0f - bw + (bw - tw) / 2.0f, y + 5.0f, 0.99f, 0.36f, 0.36f,
			         ScreenManager::colorWhite(), badge);
		}
	} else if (items[index].type == MenuItemType::ABOUT && Core::Updater::getInstance().hasUpdateAvailable()) {
		std::string badge = TR("updater.badge");
		float bw = std::max(36.0f, measureText(badge, 0.32f, 0.32f) + 10.0f);
		drawRoundedRect(x + MENU_WIDTH - 16.0f - bw, y + 3.0f, 0.985f, bw, 17.0f, 8.0f, ScreenManager::colorSuccess());
		float tw = measureText(badge, 0.32f, 0.32f);
		drawText(x + MENU_WIDTH - 16.0f - bw + (bw - tw) / 2.0f, y + 5.0f, 0.99f, 0.32f, 0.32f,
		         ScreenManager::colorWhite(), badge);
	}
}

void HamburgerMenu::drawAccountCard(float x, float y, float alpha) {
	Discord::User self = Discord::DiscordClient::getInstance().getCurrentUser();
	float cardH = 55.0f;

	if (accountCardSelected) {
		drawRoundedRect(x + 8, y, 0.975f, MENU_WIDTH - 16, cardH - 5, 8.0f, ScreenManager::colorSelection());
	} else {
		C2D_DrawRectSolid(x + 10, y, 0.975f, MENU_WIDTH - 20, 1.0f, ScreenManager::colorBackgroundLight());
	}

	float avatarX = x + 10.0f;
	float avatarY = y + 10.0f;
	float avatarSize = 30.0f;

	C3D_Tex *avatarTex = Discord::AvatarCache::getInstance().getAvatar(self.id, self.avatar, self.discriminator);
	if (avatarTex) {
		Tex3DS_SubTexture subtex = {(u16)avatarTex->width, (u16)avatarTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
		C2D_Image img = {avatarTex, &subtex};
		C2D_DrawImageAt(img, avatarX, avatarY, 0.98f, nullptr, avatarSize / avatarTex->width,
		                avatarSize / avatarTex->height);
	} else {
		Discord::AvatarCache::getInstance().prefetchAvatar(self.id, self.avatar, self.discriminator);
		C2D_DrawRectSolid(avatarX, avatarY, 0.98f, avatarSize, avatarSize, ScreenManager::colorBackgroundLight());
		std::string initial = Utils::Utf8::getFirstChar(self.username.empty() ? "?" : self.username);
		drawText(avatarX + 10, avatarY + 6, 0.99f, 0.45f, 0.45f, ScreenManager::colorWhite(), initial);
	}

	u32 textColor = accountCardSelected ? ScreenManager::colorWhite() : ScreenManager::colorText();
	drawText(avatarX + avatarSize + 10.0f, y + 10.0f, 0.98f, 0.45f, 0.45f, textColor,
	         getTruncatedText(self.username, MENU_WIDTH - 75.0f, 0.45f, 0.45f));

	u32 statusTextColor = accountCardSelected ? ScreenManager::colorWhite() : ScreenManager::colorTextMuted();

	std::string statusStr = "";
	std::string iconPath = "romfs:/discord-icons/status/offline.png";
	switch (self.status) {
	case Discord::UserStatus::ONLINE:
		statusStr = TR("status.online");
		iconPath = "romfs:/discord-icons/status/online.png";
		break;
	case Discord::UserStatus::IDLE:
		statusStr = TR("status.idle");
		iconPath = "romfs:/discord-icons/status/idle.png";
		break;
	case Discord::UserStatus::DND:
		statusStr = TR("status.dnd");
		iconPath = "romfs:/discord-icons/status/donotdisturb.png";
		break;
	case Discord::UserStatus::INVISIBLE:
		statusStr = TR("status.invisible");
		iconPath = "romfs:/discord-icons/status/offline.png";
		break;
	case Discord::UserStatus::OFFLINE:
		statusStr = "Offline";
		iconPath = "romfs:/discord-icons/status/offline.png";
		break;
	default:
		statusStr = "Unknown";
		iconPath = "romfs:/discord-icons/status/offline.png";
		break;
	}
	if (!self.customStatus.empty()) {
		statusStr = self.customStatus;
	}

	C3D_Tex *statTex = ImageManager::getInstance().getLocalImage(iconPath);
	if (statTex) {
		float sSize = 10.0f;
		Tex3DS_SubTexture subtex = {(u16)statTex->width, (u16)statTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
		C2D_Image img = {statTex, &subtex};

		C2D_DrawCircleSolid(avatarX + avatarSize - 2, avatarY + avatarSize - 2, 0.985f, 6,
		                    ScreenManager::colorBackgroundDark());

		C2D_DrawImageAt(img, avatarX + avatarSize - 2 - (sSize / 2), avatarY + avatarSize - 2 - (sSize / 2), 0.99f,
		                nullptr, sSize / statTex->width, sSize / statTex->height);
	}

	drawRichText(avatarX + avatarSize + 10.0f, y + 28.0f, 0.98f, 0.35f, 0.35f, statusTextColor,
	             getTruncatedRichText(statusStr, MENU_WIDTH - 75.0f, 0.35f, 0.35f));

	if (accountCardSelected) {
		drawText(x + MENU_WIDTH - 25, y + 19, 0.98f, 0.4f, 0.4f, ScreenManager::colorWhite(), "\uE003");
	}
}

} // namespace UI
