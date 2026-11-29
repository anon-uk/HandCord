#ifndef EMOJI_PICKER_H
#define EMOJI_PICKER_H

#include "discord/types.h"
#include <citro2d.h>
#include <functional>
#include <string>
#include <vector>

namespace UI {

class EmojiPicker {
  public:
	void update(u32 kDown, u32 kHeld, u32 kUp, circlePosition circle);
	void render(C3D_RenderTarget *target, const Discord::Message *activeMsg);

	int getCurrentCategory() const { return currentCategoryIndex; }
	void open(const std::string &guild, bool startOnServer, bool canSwitch);
	void setGuildItems(std::vector<Discord::Emoji> emoji, std::vector<Discord::Sticker> stickers,
	                   bool emojiLoaded, bool stickersLoaded);
	bool isAnimating() const { return touchVelocityY != 0.0f || emojiScrollY != targetEmojiScrollY; }
	void setOnEmojiSelected(std::function<void(const Discord::Emoji &)> callback) { onEmojiSelected = callback; }
	void setOnStickerSelected(std::function<void(const Discord::Sticker &)> callback) { onStickerSelected = callback; }

  private:
	void setCategory(int category);
	void select(int index) const;
	int standardCategories() const;
	int categoryCount() const;
	int itemCount() const;
	bool stickerTab() const;
	bool emojiTab() const;
	int columns() const;
	float cellSize() const;
	float visibleHeight() const;

	std::string guildName;
	bool guildTabs = false;
	bool showServerSwitch = false;
	bool loadingGuild = false;
	bool emojiLoaded = false;
	bool stickersLoaded = false;
	std::vector<Discord::Emoji> guildEmoji;
	std::vector<Discord::Sticker> guildStickers;

	int currentCategoryIndex = 0;
	int emojiIndex = 0;
	float emojiScrollY = 0.0f;
	float targetEmojiScrollY = 0.0f;
	int keyRepeatTimer = 0;
	bool isDragging = false;
	float lastTouchY = 0.0f;
	float touchVelocityY = 0.0f;
	float touchStartX = 0.0f;
	float touchStartY = 0.0f;
	int pendingTapIndex = -1;

	std::function<void(const Discord::Emoji &)> onEmojiSelected;
	std::function<void(const Discord::Sticker &)> onStickerSelected;
};

} // namespace UI

#endif // EMOJI_PICKER_H
