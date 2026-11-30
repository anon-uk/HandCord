#include "ui/friends_screen.h"
#include "core/i18n.h"
#include "discord/avatar_cache.h"
#include "discord/discord_client.h"
#include "ui/image_manager.h"
#include "ui/screen_manager.h"
#include "utils/message_utils.h"
#include "utils/redraw.h"
#include <3ds.h>
#include <algorithm>
#include <cstring>

namespace UI {

namespace {

const char *statusIconPath(Discord::UserStatus st) {
	switch (st) {
	case Discord::UserStatus::ONLINE: return "romfs:/discord-icons/status/online.png";
	case Discord::UserStatus::IDLE: return "romfs:/discord-icons/status/idle.png";
	case Discord::UserStatus::DND: return "romfs:/discord-icons/status/donotdisturb.png";
	default: return "romfs:/discord-icons/status/offline.png";
	}
}

std::string statusLabel(Discord::UserStatus st) {
	switch (st) {
	case Discord::UserStatus::ONLINE: return TR("status.online");
	case Discord::UserStatus::IDLE: return TR("status.idle");
	case Discord::UserStatus::DND: return TR("status.dnd");
	default: return "Offline";
	}
}

std::string displayNameFor(const Discord::User &u) {
	return u.global_name.empty() ? u.username : u.global_name;
}

} // namespace

FriendsScreen::FriendsScreen() : aliveToken(std::make_shared<bool>(true)) {}

FriendsScreen::~FriendsScreen() { *aliveToken = false; }

void FriendsScreen::onEnter() {
	allRelationships = Discord::DiscordClient::getInstance().getRelationships();
	rebuildFiltered();
	refreshList();
	ensureProfileLoaded();
}

void FriendsScreen::onExit() { actionMenuOpen = false; }

void FriendsScreen::refreshList() {
	isLoading = true;
	auto token = aliveToken;
	Discord::DiscordClient::getInstance().fetchRelationships(
	    [this, token](std::vector<Discord::Relationship> list, bool ok) {
		    if (!*token) {
			    return;
		    }
		    std::lock_guard<std::mutex> lock(dataMutex);
		    if (ok) {
			    allRelationships = std::move(list);
			    rebuildFiltered();
		    }
		    isLoading = false;
		    Utils::requestRedraw();
	    });
}

void FriendsScreen::rebuildFiltered() {
	filtered.clear();
	for (const auto &r : allRelationships) {
		bool keep = false;
		switch (activeTab) {
		case Tab::ONLINE:
			keep = (r.type == 1) && (r.user.status == Discord::UserStatus::ONLINE ||
			                         r.user.status == Discord::UserStatus::IDLE ||
			                         r.user.status == Discord::UserStatus::DND);
			break;
		case Tab::ALL: keep = (r.type == 1); break;
		case Tab::PENDING: keep = (r.type == 3 || r.type == 4); break;
		case Tab::BLOCKED: keep = (r.type == 2); break;
		}
		if (keep) {
			filtered.push_back(r);
		}
	}
	std::sort(filtered.begin(), filtered.end(), [](const Discord::Relationship &a, const Discord::Relationship &b) {
		auto rank = [](const Discord::Relationship &r) {
			if (r.type == 3) return 0;
			if (r.type == 4) return 1;
			if (r.user.status == Discord::UserStatus::ONLINE) return 2;
			if (r.user.status == Discord::UserStatus::IDLE) return 3;
			if (r.user.status == Discord::UserStatus::DND) return 4;
			return 5;
		};
		int ra = rank(a), rb = rank(b);
		if (ra != rb) {
			return ra < rb;
		}
		return displayNameFor(a.user) < displayNameFor(b.user);
	});
	if (filtered.empty()) {
		selectedIndex = 0;
		scrollOffset = 0;
	} else {
		selectedIndex = std::clamp(selectedIndex, 0, (int)filtered.size() - 1);
		if (selectedIndex < scrollOffset) {
			scrollOffset = selectedIndex;
		} else if (selectedIndex >= scrollOffset + VISIBLE_ROWS) {
			scrollOffset = selectedIndex - VISIBLE_ROWS + 1;
		}
	}
}

void FriendsScreen::ensureProfileLoaded() {
	if (selectedIndex < 0 || selectedIndex >= (int)filtered.size()) {
		return;
	}
	const std::string &uid = filtered[selectedIndex].user.id;
	if (uid.empty() || uid == lastProfileUserId) {
		return;
	}
	lastProfileUserId = uid;
	auto token = aliveToken;
	Discord::DiscordClient::getInstance().fetchFullUserProfile(
	    uid, "", [token](const Discord::UserProfile &, bool) {
		    if (*token) {
			    Utils::requestRedraw();
		    }
	    });
}

void FriendsScreen::openAddFriendKeyboard() {
	SwkbdState swkbd;
	char buf[128] = {0};
	swkbdInit(&swkbd, SWKBD_TYPE_NORMAL, 2, sizeof(buf) - 1);
	swkbdSetHintText(&swkbd, TR("friends.add_hint").c_str());
	swkbdSetButton(&swkbd, SWKBD_BUTTON_LEFT, TR("common.cancel").c_str(), false);
	swkbdSetButton(&swkbd, SWKBD_BUTTON_RIGHT, TR("common.send").c_str(), true);
	SwkbdButton btn = swkbdInputText(&swkbd, buf, sizeof(buf));
	Utils::requestRedraw();
	if (btn != SWKBD_BUTTON_RIGHT || buf[0] == '\0') {
		return;
	}
	auto token = aliveToken;
	Discord::DiscordClient::getInstance().sendFriendRequest(buf, [this, token](bool ok) {
		ScreenManager::getInstance().showToast(TR(ok ? "friends.request_sent" : "friends.request_failed"));
		if (ok && *token) {
			refreshList();
		}
	});
}

void FriendsScreen::openDmWith(const Discord::User &user) {
	auto token = aliveToken;
	Discord::DiscordClient::getInstance().openOrCreateDM(user.id, [token](const Discord::Channel &ch, bool ok) {
		if (!*token || !ok || ch.id.empty()) {
			ScreenManager::getInstance().showToast(TR("common.error"));
			return;
		}
		auto &client = Discord::DiscordClient::getInstance();
		client.setSelectedGuildId("DM");
		client.setSelectedChannelId(ch.id);
		ScreenManager::getInstance().setSelectedGuildId("DM");
		ScreenManager::getInstance().pushScreen(ScreenType::MESSAGES);
	});
}

bool FriendsScreen::isSelectedForGroupDm(const std::string &userId) const {
	return std::find(groupDmSelected.begin(), groupDmSelected.end(), userId) != groupDmSelected.end();
}

void FriendsScreen::toggleGroupDmUser(const std::string &userId) {
	auto it = std::find(groupDmSelected.begin(), groupDmSelected.end(), userId);
	if (it != groupDmSelected.end()) {
		groupDmSelected.erase(it);
	} else if (groupDmSelected.size() < 9) {
		groupDmSelected.push_back(userId);
	}
}

void FriendsScreen::createSelectedGroupDm() {
	if (groupDmSelected.empty()) {
		ScreenManager::getInstance().showToast(TR("group_dm.select_friends"));
		return;
	}
	auto ids = groupDmSelected;
	groupDmMode = false;
	groupDmSelected.clear();
	auto token = aliveToken;
	Discord::DiscordClient::getInstance().createGroupDM(ids, [token](const Discord::Channel &ch, bool ok) {
		if (!*token || !ok || ch.id.empty()) {
			ScreenManager::getInstance().showToast(TR("common.error"));
			return;
		}
		ScreenManager::getInstance().showToast(TR("group_dm.created"));
		auto &client = Discord::DiscordClient::getInstance();
		client.setSelectedGuildId("DM");
		client.setSelectedChannelId(ch.id);
		ScreenManager::getInstance().setSelectedGuildId("DM");
		ScreenManager::getInstance().pushScreen(ScreenType::MESSAGES);
	});
}

void FriendsScreen::openActionMenu() {
	if (selectedIndex < 0 || selectedIndex >= (int)filtered.size()) {
		return;
	}
	const auto &rel = filtered[selectedIndex];
	actionLabels.clear();
	actionIds.clear();

	if (rel.type == 1) {
		actionLabels.push_back(TR("friends.message"));
		actionIds.push_back("dm");
		actionLabels.push_back(TR("friends.remove"));
		actionIds.push_back("remove");
		actionLabels.push_back(TR("friends.block"));
		actionIds.push_back("block");
	} else if (rel.type == 3) {
		actionLabels.push_back(TR("friends.accept"));
		actionIds.push_back("accept");
		actionLabels.push_back(TR("friends.decline"));
		actionIds.push_back("remove");
		actionLabels.push_back(TR("friends.block"));
		actionIds.push_back("block");
	} else if (rel.type == 4) {
		actionLabels.push_back(TR("friends.cancel_request"));
		actionIds.push_back("remove");
		actionLabels.push_back(TR("friends.block"));
		actionIds.push_back("block");
	} else if (rel.type == 2) {
		actionLabels.push_back(TR("friends.unblock"));
		actionIds.push_back("unblock");
	}
	actionLabels.push_back(TR("common.cancel"));
	actionIds.push_back("cancel");
	actionMenuIndex = 0;
	actionMenuOpen = true;
}

void FriendsScreen::executeAction(const std::string &action, const Discord::Relationship &rel) {
	auto &client = Discord::DiscordClient::getInstance();
	auto token = aliveToken;
	if (action == "dm") {
		openDmWith(rel.user);
	} else if (action == "accept") {
		client.acceptFriendRequest(rel.id, [this, token](bool ok) {
			ScreenManager::getInstance().showToast(TR(ok ? "friends.accepted" : "common.error"));
			if (*token) {
				refreshList();
			}
		});
	} else if (action == "remove" || action == "unblock") {
		bool wasBlocked = (action == "unblock");
		client.removeRelationship(rel.id, [this, token, wasBlocked](bool ok) {
			ScreenManager::getInstance().showToast(TR(ok ? (wasBlocked ? "friends.unblocked" : "friends.removed")
			                                             : "common.error"));
			if (*token) {
				refreshList();
			}
		});
	} else if (action == "block") {
		client.blockUser(rel.id, [this, token](bool ok) {
			ScreenManager::getInstance().showToast(TR(ok ? "friends.blocked" : "common.error"));
			if (*token) {
				refreshList();
			}
		});
	}
}

void FriendsScreen::update() {
	u32 kDown = hidKeysDown();
	u32 kHeld = hidKeysHeld();

	std::lock_guard<std::mutex> lock(dataMutex);

	if (actionMenuOpen) {
		if (kDown & KEY_UP) {
			actionMenuIndex = (actionMenuIndex > 0) ? actionMenuIndex - 1 : (int)actionIds.size() - 1;
		} else if (kDown & KEY_DOWN) {
			actionMenuIndex = (actionMenuIndex + 1) % (int)actionIds.size();
		} else if (kDown & KEY_B) {
			actionMenuOpen = false;
		} else if (kDown & KEY_A) {
			std::string act = actionIds[actionMenuIndex];
			actionMenuOpen = false;
			if (act != "cancel" && selectedIndex >= 0 && selectedIndex < (int)filtered.size()) {
				executeAction(act, filtered[selectedIndex]);
			}
		}
		return;
	}

	if (kDown & KEY_B) {
		if (groupDmMode) {
			groupDmMode = false;
			groupDmSelected.clear();
			return;
		}
		ScreenManager::getInstance().returnToPreviousScreen();
		return;
	}

	if (!groupDmMode && (kDown & KEY_L)) {
		int t = ((int)activeTab + 3) % 4;
		activeTab = (Tab)t;
		selectedIndex = 0;
		scrollOffset = 0;
		rebuildFiltered();
		ensureProfileLoaded();
		return;
	}
	if (!groupDmMode && (kDown & KEY_R)) {
		int t = ((int)activeTab + 1) % 4;
		activeTab = (Tab)t;
		selectedIndex = 0;
		scrollOffset = 0;
		rebuildFiltered();
		ensureProfileLoaded();
		return;
	}

	if (kDown & KEY_Y) {
		if (groupDmMode) {
			createSelectedGroupDm();
		} else {
			openAddFriendKeyboard();
		}
		return;
	}

	if (kDown & KEY_TOUCH) {
		touchPosition touch;
		hidTouchRead(&touch);
		// Bottom-screen New Group DM button (x: 112..204, y: 4..30)
		if (touch.px >= 112 && touch.px <= 204 && touch.py >= 4 && touch.py <= 30) {
			groupDmMode = !groupDmMode;
			groupDmSelected.clear();
			if (groupDmMode) {
				activeTab = Tab::ALL;
				selectedIndex = 0;
				scrollOffset = 0;
				rebuildFiltered();
			}
			return;
		}
		// Bottom-screen Add Friend button (x: 210..312, y: 4..30)
		if (touch.px >= 210 && touch.px <= 312 && touch.py >= 4 && touch.py <= 30) {
			if (groupDmMode) {
				createSelectedGroupDm();
			} else {
				openAddFriendKeyboard();
			}
			return;
		}
		// Bottom-screen primary action button (x: 14..152, y: 198..226)
		if (touch.px >= 14 && touch.px <= 152 && touch.py >= 198 && touch.py <= 226 &&
		    selectedIndex >= 0 && selectedIndex < (int)filtered.size()) {
			const auto &rel = filtered[selectedIndex];
			if (groupDmMode) {
				toggleGroupDmUser(rel.user.id);
			} else if (rel.type == 1) {
				openDmWith(rel.user);
			} else if (rel.type == 3) {
				executeAction("accept", rel);
			} else if (rel.type == 2) {
				executeAction("unblock", rel);
			}
			return;
		}
		// Bottom-screen actions button (x: 162..306, y: 198..226)
		if (touch.px >= 162 && touch.px <= 306 && touch.py >= 198 && touch.py <= 226 && !filtered.empty()) {
			if (groupDmMode) {
				createSelectedGroupDm();
			} else {
				openActionMenu();
			}
			return;
		}
	}

	bool moveUp = (kDown & KEY_UP) != 0;
	bool moveDown = (kDown & KEY_DOWN) != 0;
	if (kHeld & (KEY_UP | KEY_DOWN)) {
		u32 dir = (kHeld & KEY_UP) ? KEY_UP : KEY_DOWN;
		if (dir == lastKey) {
			repeatTimer++;
			if (repeatTimer > 22 && (repeatTimer % 5 == 0)) {
				if (dir == KEY_UP) moveUp = true;
				else moveDown = true;
			}
		} else {
			lastKey = dir;
			repeatTimer = 0;
		}
	} else {
		lastKey = 0;
		repeatTimer = 0;
	}

	if (!filtered.empty()) {
		if (moveUp && selectedIndex > 0) {
			selectedIndex--;
			if (selectedIndex < scrollOffset) scrollOffset = selectedIndex;
			ensureProfileLoaded();
		} else if (moveDown && selectedIndex < (int)filtered.size() - 1) {
			selectedIndex++;
			if (selectedIndex >= scrollOffset + VISIBLE_ROWS) scrollOffset = selectedIndex - VISIBLE_ROWS + 1;
			ensureProfileLoaded();
		} else if (kDown & KEY_A) {
			const auto &rel = filtered[selectedIndex];
			if (groupDmMode) {
				toggleGroupDmUser(rel.user.id);
			} else if (rel.type == 1) {
				openDmWith(rel.user);
			} else if (rel.type == 3) {
				executeAction("accept", rel);
			} else if (rel.type == 2) {
				executeAction("unblock", rel);
			} else {
				openActionMenu();
			}
		} else if (kDown & KEY_X) {
			if (groupDmMode) {
				createSelectedGroupDm();
			} else {
				openActionMenu();
			}
		}
	}
}

void FriendsScreen::renderTop(C3D_RenderTarget *target) {
	C2D_SceneBegin(target);
	C2D_TargetClear(target, ScreenManager::colorBackground());

	std::lock_guard<std::mutex> lock(dataMutex);

	// Header + Tabs
	C2D_DrawRectSolid(0, 0, 0.5f, 400.0f, 36.0f, ScreenManager::colorBackgroundDark());
	C2D_DrawRectSolid(0, 35.0f, 0.51f, 400.0f, 1.0f, ScreenManager::colorHeaderBorder());

	static const char *TAB_KEYS[4] = {"friends.tab.online", "friends.tab.all", "friends.tab.pending",
	                                  "friends.tab.blocked"};
	float tabX = 36.0f;
	float tabW = 86.0f;
	for (int i = 0; i < 4; i++) {
		bool active = ((int)activeTab == i);
		if (active) {
			drawRoundedRect(tabX, 6.0f, 0.52f, tabW - 4.0f, 24.0f, 6.0f, ScreenManager::colorSelection());
		}
		std::string label = TR(TAB_KEYS[i]);
		if (i == 2) {
			int pend = 0;
			for (const auto &r : allRelationships) {
				if (r.type == 3 || r.type == 4) pend++;
			}
			if (pend > 0) {
				label += " (" + std::to_string(pend) + ")";
			}
		}
		float tw = measureText(label, 0.38f, 0.38f);
		drawText(tabX + (tabW - 4.0f - tw) / 2.0f, 11.0f, 0.55f, 0.38f, 0.38f,
		         active ? ScreenManager::colorWhite() : ScreenManager::colorTextMuted(), label);
		tabX += tabW;
	}
	drawText(10.0f, 11.0f, 0.55f, 0.36f, 0.36f, ScreenManager::colorTextMuted(), "\uE004");
	drawText(382.0f, 11.0f, 0.55f, 0.36f, 0.36f, ScreenManager::colorTextMuted(), "\uE005");

	if (isLoading && filtered.empty()) {
		drawCenteredText(110.0f, 0.5f, 0.5f, 0.5f, ScreenManager::colorTextMuted(), TR("common.loading"), 400.0f);
	} else if (filtered.empty()) {
		drawCenteredText(110.0f, 0.5f, 0.48f, 0.48f, ScreenManager::colorTextMuted(), TR("friends.empty"), 400.0f);
	} else {
		float y = 42.0f;
		int end = std::min((int)filtered.size(), scrollOffset + VISIBLE_ROWS);
		for (int i = scrollOffset; i < end; i++) {
			const auto &rel = filtered[i];
			bool sel = (i == selectedIndex);
			if (sel) {
				drawRoundedRect(8.0f, y, 0.45f, 380.0f, ROW_HEIGHT - 2.0f, 6.0f, ScreenManager::colorSelection());
			}

			// Avatar
			C3D_Tex *avTex = Discord::AvatarCache::getInstance().getAvatar(rel.user.id, rel.user.avatar,
			                                                               rel.user.discriminator);
			float avSize = 26.0f;
			float avX = 16.0f;
			float avY = y + (ROW_HEIGHT - 2.0f - avSize) / 2.0f;
			if (avTex) {
				Tex3DS_SubTexture sub = {(u16)avTex->width, (u16)avTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
				C2D_Image img = {avTex, &sub};
				C2D_DrawImageAt(img, avX, avY, 0.5f, nullptr, avSize / avTex->width, avSize / avTex->height);
			} else {
				Discord::AvatarCache::getInstance().prefetchAvatar(rel.user.id, rel.user.avatar,
				                                                   rel.user.discriminator);
				drawCircle(avX + avSize / 2.0f, avY + avSize / 2.0f, 0.5f, avSize / 2.0f,
				           ScreenManager::colorBackgroundLight());
			}

			// Status badge
			C3D_Tex *stTex = ImageManager::getInstance().getLocalImage(statusIconPath(rel.user.status));
			if (stTex) {
				Tex3DS_SubTexture sub = {(u16)stTex->width, (u16)stTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
				C2D_Image img = {stTex, &sub};
				C2D_DrawImageAt(img, avX + avSize - 8.0f, avY + avSize - 8.0f, 0.55f, nullptr, 10.0f / stTex->width,
				                10.0f / stTex->height);
			}

			u32 mainCol = sel ? ScreenManager::colorWhite() : ScreenManager::colorText();
			u32 subCol = sel ? C2D_Color32(230, 230, 240, 255) : ScreenManager::colorTextMuted();

			std::string name = displayNameFor(rel.user);
			if (groupDmMode) {
				bool checked = isSelectedForGroupDm(rel.user.id);
				name = std::string(checked ? "[X] " : "[ ] ") + name;
			}
			drawRichText(50.0f, y + 3.0f, 0.5f, 0.45f, 0.45f, mainCol,
			             getTruncatedRichText(name, 250.0f, 0.45f, 0.45f));

			std::string sub;
			if (rel.type == 3) {
				sub = TR("friends.incoming");
			} else if (rel.type == 4) {
				sub = TR("friends.outgoing");
			} else if (!rel.user.customStatus.empty()) {
				sub = rel.user.customStatus;
			} else {
				sub = "@" + rel.user.username;
			}
			drawRichText(50.0f, y + 18.0f, 0.5f, 0.34f, 0.34f, subCol,
			             getTruncatedRichText(sub, 320.0f, 0.34f, 0.34f));

			y += ROW_HEIGHT;
		}
		if ((int)filtered.size() > VISIBLE_ROWS) {
			drawScrollbar((float)((int)filtered.size() - VISIBLE_ROWS), (float)scrollOffset, 42.0f, 185.0f);
		}
	}

	// Action menu popup overlay
	if (actionMenuOpen && !actionLabels.empty()) {
		drawOverlay(0.85f);
		float pw = 190.0f;
		float ph = 18.0f + actionLabels.size() * 26.0f;
		float px = (400.0f - pw) / 2.0f;
		float py = (240.0f - ph) / 2.0f;
		drawPopupBackground(px, py, pw, ph, 0.88f);
		for (size_t i = 0; i < actionLabels.size(); i++) {
			float iy = py + 9.0f + i * 26.0f;
			bool sel = ((int)i == actionMenuIndex);
			drawPopupMenuItem(px + 6.0f, iy, pw - 12.0f, 24.0f, 0.90f, sel, ScreenManager::colorSelection());
			drawText(px + 14.0f, iy + 4.0f, 0.92f, 0.42f, 0.42f,
			         sel ? ScreenManager::colorWhite() : ScreenManager::colorText(), actionLabels[i]);
		}
	}
}

void FriendsScreen::renderBottom(C3D_RenderTarget *target) {
	C2D_SceneBegin(target);
	C2D_TargetClear(target, ScreenManager::colorBackgroundDark());

	std::lock_guard<std::mutex> lock(dataMutex);

	// Top bar with New Group DM + Add Friend buttons
	C2D_DrawRectSolid(0, 0, 0.5f, 320.0f, 34.0f, ScreenManager::colorBackground());
	drawText(34.0f, 9.0f, 0.55f, 0.44f, 0.44f, ScreenManager::colorText(), TR("friends.title"));

	drawRoundedRect(112.0f, 5.0f, 0.55f, 92.0f, 24.0f, 6.0f,
	                groupDmMode ? ScreenManager::colorError() : ScreenManager::colorAccent());
	std::string grpLabel = groupDmMode ? TR("common.cancel") : ("+ " + TR("group_dm.new_short"));
	float grpW = measureText(grpLabel, 0.36f, 0.36f);
	drawText(112.0f + (92.0f - grpW) / 2.0f, 10.0f, 0.58f, 0.36f, 0.36f, ScreenManager::colorWhite(), grpLabel);

	drawRoundedRect(210.0f, 5.0f, 0.55f, 102.0f, 24.0f, 6.0f, ScreenManager::colorSuccess());
	std::string addLabel = groupDmMode ? (TR("group_dm.create") + " (" + std::to_string(groupDmSelected.size()) + ")")
	                                   : ("+ " + TR("friends.add"));
	float addW = measureText(addLabel, 0.36f, 0.36f);
	drawText(210.0f + (102.0f - addW) / 2.0f, 10.0f, 0.58f, 0.36f, 0.36f, ScreenManager::colorWhite(), addLabel);
	C2D_DrawRectSolid(0, 33.0f, 0.51f, 320.0f, 1.0f, ScreenManager::colorHeaderBorder());

	if (selectedIndex >= 0 && selectedIndex < (int)filtered.size()) {
		const auto &rel = filtered[selectedIndex];
		Discord::UserProfile prof = Discord::DiscordClient::getInstance().getUserProfile(rel.user.id);

		// Profile banner strip
		u32 bannerCol = ScreenManager::colorAccent();
		if (prof.accentColor > 0) {
			bannerCol = C2D_Color32((prof.accentColor >> 16) & 0xFF, (prof.accentColor >> 8) & 0xFF,
			                        prof.accentColor & 0xFF, 255);
		}
		C2D_DrawRectSolid(12.0f, 42.0f, 0.45f, 296.0f, 24.0f, bannerCol);
		drawRoundedRect(12.0f, 62.0f, 0.44f, 296.0f, 128.0f, 6.0f, ScreenManager::colorBackground());

		C3D_Tex *avTex = Discord::AvatarCache::getInstance().getAvatar(rel.user.id, rel.user.avatar,
		                                                               rel.user.discriminator);
		float avSize = 36.0f;
		if (avTex) {
			Tex3DS_SubTexture sub = {(u16)avTex->width, (u16)avTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
			C2D_Image img = {avTex, &sub};
			C2D_DrawImageAt(img, 20.0f, 48.0f, 0.5f, nullptr, avSize / avTex->width, avSize / avTex->height);
		} else {
			Discord::AvatarCache::getInstance().prefetchAvatar(rel.user.id, rel.user.avatar, rel.user.discriminator);
		}

		drawRichText(64.0f, 66.0f, 0.5f, 0.48f, 0.48f, ScreenManager::colorText(),
		             getTruncatedRichText(displayNameFor(rel.user), 236.0f, 0.48f, 0.48f));
		std::string meta = "@" + rel.user.username + "  \u2022  " + statusLabel(rel.user.status);
		if (!prof.pronouns.empty()) {
			meta += "  (" + prof.pronouns + ")";
		}
		drawRichText(64.0f, 83.0f, 0.5f, 0.34f, 0.34f, ScreenManager::colorTextMuted(),
		             getTruncatedRichText(meta, 236.0f, 0.34f, 0.34f));

		float y = 100.0f;
		if (!rel.user.customStatus.empty()) {
			drawRichText(20.0f, y, 0.5f, 0.36f, 0.36f, ScreenManager::colorLink(),
			             getTruncatedRichText(rel.user.customStatus, 280.0f, 0.36f, 0.36f));
			y += 15.0f;
		}
		if (prof.mutualGuildCount > 0) {
			std::string mut = Core::I18n::format(TR("profile.mutual_servers"), std::to_string(prof.mutualGuildCount));
			drawText(20.0f, y, 0.5f, 0.34f, 0.34f, ScreenManager::colorTextMuted(), mut);
			y += 14.0f;
		}
		std::string bio = prof.bio.empty() ? TR("profile.no_bio") : prof.bio;
		auto bioLines = MessageUtils::wrapText(bio, 276.0f, 0.34f);
		for (size_t i = 0; i < bioLines.size() && y < 176.0f; i++) {
			drawRichText(20.0f, y, 0.5f, 0.34f, 0.34f, ScreenManager::colorText(), bioLines[i]);
			y += 13.0f;
		}

		// Action buttons
		std::string primaryLabel =
		    groupDmMode ? ("\uE000 " + TR("group_dm.toggle"))
		    : rel.type == 1 ? ("\uE000 " + TR("friends.message"))
		    : rel.type == 3 ? ("\uE000 " + TR("friends.accept"))
		    : rel.type == 2 ? ("\uE000 " + TR("friends.unblock"))
		                    : ("\uE000 " + TR("common.menu"));
		drawRoundedRect(14.0f, 198.0f, 0.5f, 138.0f, 26.0f, 6.0f, ScreenManager::colorAccent());
		float pw = measureText(primaryLabel, 0.40f, 0.40f);
		drawText(14.0f + (138.0f - pw) / 2.0f, 204.0f, 0.55f, 0.40f, 0.40f, ScreenManager::colorWhite(), primaryLabel);

		std::string menuLabel =
		    groupDmMode ? ("\uE003 " + TR("group_dm.create") + " (" + std::to_string(groupDmSelected.size()) + ")")
		                : ("\uE002 " + TR("common.menu"));
		drawRoundedRect(162.0f, 198.0f, 0.5f, 144.0f, 26.0f, 6.0f,
		                groupDmMode ? ScreenManager::colorSuccess() : ScreenManager::colorBackgroundLight());
		float mw = measureText(menuLabel, 0.40f, 0.40f);
		drawText(162.0f + (144.0f - mw) / 2.0f, 204.0f, 0.55f, 0.40f, 0.40f,
		         groupDmMode ? ScreenManager::colorWhite() : ScreenManager::colorText(), menuLabel);
	} else {
		drawCenteredText(110.0f, 0.5f, 0.42f, 0.42f, ScreenManager::colorTextMuted(),
		                 "\uE003: " + TR("friends.add") + "   \uE001: " + TR("common.back"), 320.0f);
	}
}

} // namespace UI
