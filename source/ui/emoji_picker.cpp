#include "ui/emoji_picker.h"
#include "core/i18n.h"
#include "ui/emoji_manager.h"
#include "ui/image_manager.h"
#include "ui/screen_manager.h"
#include "utils/utf8_utils.h"
#include <algorithm>
#include <cmath>

namespace UI {
namespace {

constexpr float HEADER_H = 35.0f;
constexpr float FOOTER_H = 23.0f;
constexpr int REPEAT_DELAY = 25;
constexpr int REPEAT_INTERVAL = 8;

void drawGlyph(C3D_Tex *texture, int width, int height, float x, float y, float size) {
	const Tex3DS_SubTexture sub = {(u16)width, (u16)height, 0, 1, (float)width / texture->width,
	                             1 - (float)height / texture->height};
	const float scale = size / std::max(width, height);
	C2D_DrawImageAt({texture, &sub}, x + (size - width * scale) / 2, y + (size - height * scale) / 2,
	                0.42f, nullptr, scale, scale);
}

} // namespace

int EmojiPicker::standardCategories() const { return (int)EmojiManager::getInstance().getCategories().size(); }
int EmojiPicker::categoryCount() const { return standardCategories() + (guildTabs ? 2 : 0); }
bool EmojiPicker::emojiTab() const { return guildTabs && currentCategoryIndex == standardCategories(); }
bool EmojiPicker::stickerTab() const { return guildTabs && currentCategoryIndex == standardCategories() + 1; }
int EmojiPicker::columns() const { return stickerTab() ? 7 : 11; }
float EmojiPicker::cellSize() const { return stickerTab() ? 44 : 28; }
float EmojiPicker::visibleHeight() const {
	return 240.0f - HEADER_H - ((emojiTab() || stickerTab()) ? FOOTER_H : 0.0f);
}

int EmojiPicker::itemCount() const {
	if (emojiTab()) {
		return (int)guildEmoji.size();
	}
	if (stickerTab()) {
		return (int)guildStickers.size();
	}
	const auto &cats = EmojiManager::getInstance().getCategories();
	return currentCategoryIndex < (int)cats.size() ? (int)cats[currentCategoryIndex].emojiIndices.size() : 0;
}

void EmojiPicker::setCategory(int category) {
	currentCategoryIndex = category;
	emojiIndex = 0;
	emojiScrollY = targetEmojiScrollY = touchVelocityY = 0;
	pendingTapIndex = -1;
	isDragging = false;
}

void EmojiPicker::open(const std::string &guild, bool startOnServer, bool canSwitch) {
	guildName = guild;
	guildTabs = !guild.empty();
	showServerSwitch = canSwitch;
	loadingGuild = guildTabs;
	int category = startOnServer && guildTabs ? standardCategories() : currentCategoryIndex;
	if (category >= categoryCount()) {
		category = 0;
	}
	setCategory(category);
}

void EmojiPicker::setGuildItems(std::vector<Discord::Emoji> emoji, std::vector<Discord::Sticker> stickers,
                               bool emojiSuccess, bool stickerSuccess) {
	guildEmoji = std::move(emoji);
	guildStickers = std::move(stickers);
	emojiLoaded = emojiSuccess;
	stickersLoaded = stickerSuccess;
	loadingGuild = false;
	if (emojiTab() || stickerTab()) {
		setCategory(currentCategoryIndex);
	}
}

void EmojiPicker::select(int index) const {
	if (index < 0 || index >= itemCount()) {
		return;
	}
	if (stickerTab()) {
		if (onStickerSelected) {
			onStickerSelected(guildStickers[index]);
		}
	} else if (onEmojiSelected) {
		if (emojiTab()) {
			onEmojiSelected(guildEmoji[index]);
		} else {
			auto &manager = EmojiManager::getInstance();
			Discord::Emoji emoji;
			emoji.name = Utils::Utf8::hexToUtf8(
			    manager.getCodepoints()[manager.getCategories()[currentCategoryIndex].emojiIndices[index]]);
			onEmojiSelected(emoji);
		}
	}
}

void EmojiPicker::update(u32 down, u32 held, u32 up, circlePosition circle) {
	const int categories = categoryCount();
	if (categories == 0) {
		return;
	}
	if (down & (KEY_R | KEY_L)) {
		setCategory((currentCategoryIndex + categories + ((down & KEY_R) ? 1 : -1)) % categories);
	}

	touchPosition touch;
	hidTouchRead(&touch);
	if (down & KEY_TOUCH) {
		if (touch.py < HEADER_H) {
			setCategory(std::min(categories - 1, touch.px * categories / 320));
		} else if (touch.py < HEADER_H + visibleHeight()) {
			isDragging = true;
			touchStartX = touch.px;
			lastTouchY = touchStartY = touch.py;
			touchVelocityY = 0;
		}
	} else if ((held & KEY_TOUCH) && isDragging) {
		touchVelocityY = touch.py - lastTouchY;
		targetEmojiScrollY -= touchVelocityY;
		lastTouchY = touch.py;
	} else if ((up & KEY_TOUCH) && isDragging) {
		isDragging = false;
		if (std::abs(touchStartY - lastTouchY) < 20.0f) {
			touchVelocityY = 0;
			const float localX = touchStartX - (320.0f - columns() * cellSize()) / 2;
			const int col = (int)(localX / cellSize());
			const int row = (int)((touchStartY - HEADER_H + emojiScrollY) / cellSize());
			const int index = row * columns() + col;
			if (localX >= 0 && col < columns() && index < itemCount()) {
				if (index == pendingTapIndex) {
					pendingTapIndex = -1;
					select(index);
					return;
				}
				emojiIndex = pendingTapIndex = index;
			}
		}
	}

	if (!isDragging) {
		targetEmojiScrollY -= touchVelocityY;
		touchVelocityY *= 0.85f;
		if (std::abs(touchVelocityY) < 0.1f) {
			touchVelocityY = 0;
		}
	}
	if (std::abs(circle.dy) > 35) {
		targetEmojiScrollY -= circle.dy * 0.08f;
	}

	const u32 direction = held & (KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT);
	if (!direction || (down & direction)) {
		keyRepeatTimer = 0;
	}
	const bool repeat = direction && ++keyRepeatTimer >= REPEAT_DELAY &&
	                    (keyRepeatTimer - REPEAT_DELAY) % REPEAT_INTERVAL == 0;
	if (itemCount() > 0 && ((down & direction) || repeat)) {
		const float y = emojiIndex / columns() * cellSize();
		const int step = direction & KEY_UP ? -columns() : direction & KEY_DOWN ? columns() :
		                 direction & KEY_LEFT ? -1 : 1;
		if (y + cellSize() <= targetEmojiScrollY || y >= targetEmojiScrollY + visibleHeight()) {
			emojiIndex = (int)(targetEmojiScrollY / cellSize()) * columns() + emojiIndex % columns();
		} else {
			emojiIndex += step;
		}
		emojiIndex = std::clamp(emojiIndex, 0, itemCount() - 1);
		pendingTapIndex = -1;
		const float top = emojiIndex / columns() * cellSize();
		targetEmojiScrollY = std::clamp(targetEmojiScrollY, top + cellSize() - visibleHeight(), top);
	}
	if (down & KEY_A) {
		select(emojiIndex);
		return;
	}

	const float content = (itemCount() + columns() - 1) / columns() * cellSize();
	targetEmojiScrollY = std::clamp(targetEmojiScrollY, 0.0f, std::max(0.0f, content - visibleHeight()));
	emojiScrollY += (targetEmojiScrollY - emojiScrollY) * 0.25f;
	if (std::abs(targetEmojiScrollY - emojiScrollY) < 0.5f) {
		emojiScrollY = targetEmojiScrollY;
	}
}

void EmojiPicker::render(C3D_RenderTarget *, const Discord::Message *activeMsg) {
	auto &manager = EmojiManager::getInstance();
	auto &images = ImageManager::getInstance();
	const int count = categoryCount();
	if (count == 0) {
		return;
	}
	const char *icons[] = {"reaction", "nature", "food", "gamecontroller", "bicycle",
	                       "object", "heart", "flag", "boostgem", "folder"};
	const float tabWidth = 320.0f / count;

	drawRoundedRect(0, 0, 0.46f, 320, HEADER_H, 0, ScreenManager::colorBackgroundLight());
	for (int i = 0; i < count; i++) {
		const int icon = i < standardCategories() ? i % 8 : 8 + i - standardCategories();
		const std::string path = std::string("romfs:/discord-icons/") + icons[icon] + ".png";
		if (C3D_Tex *tex = images.getLocalImage(path)) {
			Tex3DS_SubTexture sub = {(u16)tex->width, (u16)tex->height, 0, 1, 1, 0};
			C2D_ImageTint tint;
			C2D_PlainImageTint(&tint, i == currentCategoryIndex ? ScreenManager::colorWhite() :
			                                                       ScreenManager::colorText(), 1.0f);
			C2D_DrawImageAt({tex, &sub}, i * tabWidth + (tabWidth - 16) / 2, 9, 0.47f, &tint,
			                16.0f / tex->width, 16.0f / tex->height);
		}
		if (i == currentCategoryIndex) {
			drawRoundedRect(i * tabWidth, HEADER_H - 2, 0.47f, tabWidth, 2, 0, ScreenManager::colorSelection());
		}
	}

	const bool serverEmoji = emojiTab();
	const bool stickers = stickerTab();
	const int cols = columns();
	const float cell = cellSize();
	const float height = visibleHeight();
	const float xOffset = (320.0f - cols * cell) / 2;
	const int start = (int)(emojiScrollY / cell) * cols;
	const int end = std::min(itemCount(), ((int)((emojiScrollY + height) / cell) + 1) * cols);
	for (int i = start; i < end; i++) {
		const float x = xOffset + (i % cols) * cell;
		const float y = HEADER_H + (i / cols) * cell - emojiScrollY;
		if (i == emojiIndex) {
			drawRoundedRect(x + 1, y + 1, 0.41f, cell - 2, cell - 2, 4, ScreenManager::colorSelection());
		}
		if (stickers) {
			const auto url = guildStickers[i].cdnUrl();
			const auto info = images.getImageInfo(url);
			if (info.tex) {
				drawGlyph(info.tex, info.originalW, info.originalH, x + 4, y + 4, cell - 8);
				images.markDrawn(info.animation);
			} else if (!info.failed) {
				images.prefetch(url, 100, 100, Network::RequestPriority::BACKGROUND);
			}
			continue;
		}

		EmojiManager::EmojiInfo info;
		bool reacted = false;
		if (serverEmoji) {
			const auto &emoji = guildEmoji[i];
			info = manager.getEmojiInfo(emoji.id, emoji.animated);
			if (!info.tex) {
				manager.prefetchEmoji(emoji.id, emoji.animated);
			}
			if (activeMsg) {
				reacted = std::any_of(activeMsg->reactions.begin(), activeMsg->reactions.end(),
				                      [&emoji](const auto &r) { return r.me && r.emoji.id == emoji.id; });
			}
		} else {
			const auto &hex = manager.getCodepoints()[manager.getCategories()[currentCategoryIndex].emojiIndices[i]];
			info = manager.getTwemojiInfo(hex);
			if (activeMsg) {
				for (const auto &r : activeMsg->reactions) {
					if (r.me && r.emoji.id.empty()) {
						if (r.emoji.hex.empty()) {
							r.emoji.hex = Utils::Utf8::utf8ToHex(r.emoji.name);
						}
						reacted |= r.emoji.hex == hex;
					}
				}
			}
		}
		if (reacted) {
			drawRoundedRect(x + 3, y + 3, 0.415f, cell - 6, cell - 6, 4, ScreenManager::colorAccent());
		}
		if (info.tex) {
			drawGlyph(info.tex, info.originalW, info.originalH, x + 3, y + 3, cell - 6);
			images.markDrawn(info.animation);
		} else {
			drawRoundedRect(x + 6, y + 6, 0.416f, cell - 12, cell - 12, 3, ScreenManager::colorBackgroundLight());
		}
	}

	const float content = (itemCount() + cols - 1) / cols * cell;
	if (content > height) {
		const float bar = std::max(10.0f, (height / content) * height);
		const float y = HEADER_H + (emojiScrollY / (content - height)) * (height - bar);
		drawRoundedRect(316, y, 0.49f, 3, bar, 1.5f, C2D_Color32(150, 150, 150, 120));
	}

	if (serverEmoji || stickers) {
		drawRoundedRect(0, 240 - FOOTER_H, 0.46f, 320, FOOTER_H, 0, ScreenManager::colorBackgroundLight());
		std::string label = guildName;
		if (itemCount() > 0) {
			label += "  " + (stickers ? guildStickers[emojiIndex].name : ":" + guildEmoji[emojiIndex].name + ":");
		} else {
			label += "  " + TR(loadingGuild ? "common.loading" :
			                    (stickers ? stickersLoaded : emojiLoaded) ? "media.empty" : "media.load_error");
		}
		std::string actions;
		if (stickers && itemCount() > 0) {
			actions = "\uE000: " + TR("common.send");
		}
		if (showServerSwitch) {
			actions += (actions.empty() ? "" : "   ") + std::string("\uE002: ") + TR("expression.server");
		}
		const float actionWidth = measureText(actions, 0.39f, 0.39f);
		drawRichText(8, 222, 0.48f, 0.39f, 0.39f, ScreenManager::colorText(),
		             getTruncatedRichText(label, 294 - actionWidth, 0.39f, 0.39f));
		drawText(312 - actionWidth, 222, 0.48f, 0.39f, 0.39f, ScreenManager::colorText(), actions);
	}
}

} // namespace UI
