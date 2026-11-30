#include "ui/inbox_screen.h"
#include "core/i18n.h"
#include "discord/avatar_cache.h"
#include "discord/discord_client.h"
#include "ui/screen_manager.h"
#include "utils/message_utils.h"
#include "utils/redraw.h"
#include <3ds.h>
#include <algorithm>

namespace UI {

InboxScreen::InboxScreen() : aliveToken(std::make_shared<bool>(true)) {}

InboxScreen::~InboxScreen() { *aliveToken = false; }

void InboxScreen::onEnter() { refreshMentions(); }

void InboxScreen::refreshMentions() {
	isLoading = true;
	auto token = aliveToken;
	Discord::DiscordClient::getInstance().fetchRecentMentions([this, token](const std::vector<Discord::Message> &list) {
		if (!*token) {
			return;
		}
		std::lock_guard<std::mutex> lock(dataMutex);
		mentions = list;
		selectedIndex = 0;
		scrollOffset = 0;
		isLoading = false;
		Utils::requestRedraw();
	});
}

void InboxScreen::jumpToSelected() {
	if (selectedIndex < 0 || selectedIndex >= (int)mentions.size()) {
		return;
	}
	const auto &msg = mentions[selectedIndex];
	if (msg.channelId.empty()) {
		return;
	}
	auto &client = Discord::DiscordClient::getInstance();
	std::string gid = client.getGuildIdFromChannel(msg.channelId);
	if (gid.empty()) {
		gid = "DM";
	}
	client.setSelectedGuildId(gid);
	client.setSelectedChannelId(msg.channelId);
	auto &sm = ScreenManager::getInstance();
	sm.setSelectedGuildId(gid);
	sm.setJumpMessageId(msg.id);
	sm.pushScreen(ScreenType::MESSAGES);
}

void InboxScreen::update() {
	u32 kDown = hidKeysDown();
	u32 kHeld = hidKeysHeld();

	std::lock_guard<std::mutex> lock(dataMutex);

	if (kDown & KEY_B) {
		ScreenManager::getInstance().returnToPreviousScreen();
		return;
	}
	if (kDown & KEY_Y) {
		refreshMentions();
		return;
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

	if (!mentions.empty()) {
		if (moveUp && selectedIndex > 0) {
			selectedIndex--;
			if (selectedIndex < scrollOffset) scrollOffset = selectedIndex;
		} else if (moveDown && selectedIndex < (int)mentions.size() - 1) {
			selectedIndex++;
			if (selectedIndex >= scrollOffset + VISIBLE_ROWS) scrollOffset = selectedIndex - VISIBLE_ROWS + 1;
		} else if (kDown & KEY_A) {
			jumpToSelected();
		}
	}

	if (kDown & KEY_TOUCH) {
		touchPosition touch;
		hidTouchRead(&touch);
		if (touch.px >= 14 && touch.px <= 174 && touch.py >= 198 && touch.py <= 226 && !mentions.empty()) {
			jumpToSelected();
		} else if (touch.px >= 184 && touch.px <= 306 && touch.py >= 198 && touch.py <= 226) {
			refreshMentions();
		}
	}
}

void InboxScreen::renderTop(C3D_RenderTarget *target) {
	C2D_SceneBegin(target);
	C2D_TargetClear(target, ScreenManager::colorBackground());

	std::lock_guard<std::mutex> lock(dataMutex);

	C2D_DrawRectSolid(0, 0, 0.5f, 400.0f, 34.0f, ScreenManager::colorBackgroundDark());
	drawText(14.0f, 8.0f, 0.55f, 0.52f, 0.52f, ScreenManager::colorText(), TR("inbox.title"));
	C2D_DrawRectSolid(0, 33.0f, 0.51f, 400.0f, 1.0f, ScreenManager::colorHeaderBorder());

	if (isLoading && mentions.empty()) {
		drawCenteredText(110.0f, 0.5f, 0.5f, 0.5f, ScreenManager::colorTextMuted(), TR("common.loading"), 400.0f);
		return;
	}
	if (mentions.empty()) {
		drawCenteredText(110.0f, 0.5f, 0.48f, 0.48f, ScreenManager::colorTextMuted(), TR("inbox.empty"), 400.0f);
		return;
	}

	auto &client = Discord::DiscordClient::getInstance();
	float y = 39.0f;
	int end = std::min((int)mentions.size(), scrollOffset + VISIBLE_ROWS);
	for (int i = scrollOffset; i < end; i++) {
		const auto &msg = mentions[i];
		bool sel = (i == selectedIndex);
		drawRoundedRect(8.0f, y, 0.45f, 380.0f, ROW_HEIGHT - 4.0f, 6.0f,
		                sel ? ScreenManager::colorSelection() : ScreenManager::colorBackgroundDark());

		C3D_Tex *avTex = Discord::AvatarCache::getInstance().getAvatar(msg.author.id, msg.author.avatar,
		                                                               msg.author.discriminator);
		if (avTex) {
			Tex3DS_SubTexture sub = {(u16)avTex->width, (u16)avTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
			C2D_Image img = {avTex, &sub};
			C2D_DrawImageAt(img, 14.0f, y + 9.0f, 0.5f, nullptr, 26.0f / avTex->width, 26.0f / avTex->height);
		} else {
			Discord::AvatarCache::getInstance().prefetchAvatar(msg.author.id, msg.author.avatar,
			                                                   msg.author.discriminator);
		}

		u32 mainCol = sel ? ScreenManager::colorWhite() : ScreenManager::colorText();
		u32 subCol = sel ? C2D_Color32(230, 230, 240, 255) : ScreenManager::colorTextMuted();

		std::string author = msg.author.global_name.empty() ? msg.author.username : msg.author.global_name;
		Discord::Channel ch = client.getChannel(msg.channelId);
		std::string loc = ch.name.empty() ? "" : (" #" + ch.name);
		drawRichText(48.0f, y + 5.0f, 0.5f, 0.42f, 0.42f, mainCol,
		             getTruncatedRichText(author + loc, 330.0f, 0.42f, 0.42f));

		std::string preview = msg.content.empty() ? "[Attachment / Embed]" : msg.content;
		for (char &c : preview) {
			if (c == '\n' || c == '\r') c = ' ';
		}
		drawRichText(48.0f, y + 22.0f, 0.5f, 0.36f, 0.36f, subCol,
		             getTruncatedRichText(preview, 330.0f, 0.36f, 0.36f));

		y += ROW_HEIGHT;
	}

	if ((int)mentions.size() > VISIBLE_ROWS) {
		drawScrollbar((float)((int)mentions.size() - VISIBLE_ROWS), (float)scrollOffset, 39.0f, 192.0f);
	}
}

void InboxScreen::renderBottom(C3D_RenderTarget *target) {
	C2D_SceneBegin(target);
	C2D_TargetClear(target, ScreenManager::colorBackgroundDark());

	std::lock_guard<std::mutex> lock(dataMutex);

	C2D_DrawRectSolid(0, 0, 0.5f, 320.0f, 34.0f, ScreenManager::colorBackground());
	drawText(34.0f, 9.0f, 0.55f, 0.48f, 0.48f, ScreenManager::colorText(), TR("inbox.title"));
	C2D_DrawRectSolid(0, 33.0f, 0.51f, 320.0f, 1.0f, ScreenManager::colorHeaderBorder());

	if (selectedIndex >= 0 && selectedIndex < (int)mentions.size()) {
		const auto &msg = mentions[selectedIndex];
		auto &client = Discord::DiscordClient::getInstance();
		Discord::Channel ch = client.getChannel(msg.channelId);
		std::string gid = client.getGuildIdFromChannel(msg.channelId);
		std::string header = msg.author.global_name.empty() ? msg.author.username : msg.author.global_name;
		if (!gid.empty() && gid != "DM") {
			Discord::Guild g = client.getGuild(gid);
			if (!g.name.empty()) {
				header += " \u2022 " + g.name;
			}
		}
		drawRichText(14.0f, 42.0f, 0.5f, 0.44f, 0.44f, ScreenManager::colorText(),
		             getTruncatedRichText(header, 292.0f, 0.44f, 0.44f));
		std::string sub = (ch.name.empty() ? "DM" : ("#" + ch.name)) + "  " +
		                  MessageUtils::formatTimestamp(msg.timestamp);
		drawText(14.0f, 59.0f, 0.5f, 0.34f, 0.34f, ScreenManager::colorTextMuted(), sub);
		C2D_DrawRectSolid(14.0f, 75.0f, 0.5f, 292.0f, 1.0f, ScreenManager::colorSeparator());

		std::string body = msg.content.empty() ? "[Attachment / Embed]" : msg.content;
		auto lines = MessageUtils::wrapText(body, 290.0f, 0.38f);
		float y = 82.0f;
		for (size_t i = 0; i < lines.size() && y < 185.0f; i++) {
			drawRichText(14.0f, y, 0.5f, 0.38f, 0.38f, ScreenManager::colorText(), lines[i]);
			y += 14.0f;
		}
	}

	drawRoundedRect(14.0f, 198.0f, 0.5f, 160.0f, 26.0f, 6.0f, ScreenManager::colorAccent());
	std::string jumpLabel = "\uE000 " + TR("inbox.jump");
	float jw = measureText(jumpLabel, 0.40f, 0.40f);
	drawText(14.0f + (160.0f - jw) / 2.0f, 204.0f, 0.55f, 0.40f, 0.40f, ScreenManager::colorWhite(), jumpLabel);

	drawRoundedRect(184.0f, 198.0f, 0.5f, 122.0f, 26.0f, 6.0f, ScreenManager::colorBackgroundLight());
	std::string refLabel = "\uE003 " + TR("inbox.refresh");
	float rw = measureText(refLabel, 0.40f, 0.40f);
	drawText(184.0f + (122.0f - rw) / 2.0f, 204.0f, 0.55f, 0.40f, 0.40f, ScreenManager::colorText(), refLabel);
}

} // namespace UI
