#include "ui/message_screen.h"
#include "core/config.h"
#include "core/i18n.h"
#include "discord/avatar_cache.h"
#include "discord/discord_client.h"
#include "discord/voice_client.h"
#include "log.h"
#include "network/http_client.h"
#include "ui/emoji_manager.h"
#include "ui/image_manager.h"
#include "ui/voice_controls.h"
#include "ui/voice_popup.h"
#include "ui/markdown_renderer.h"
#include "ui/screen_manager.h"
#include "utils/base64_utils.h"
#include "utils/message_utils.h"
#include "utils/gif_decoder.h"
#include "utils/media_links.h"
#include "utils/redraw.h"
#include "utils/utf8_utils.h"
#include <3ds.h>
#include <algorithm>
#include <citro2d.h>
#include <cmath>
#include <ctime>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

using EmbedLayout = UI::MessageScreen::EmbedLayout;

EmbedLayout getEmbedLayout(const Discord::Embed &embed, float maxWidth) {
	EmbedLayout l;
	l.hasImage = !embed.image_url.empty();
	l.hasThumbnail = !embed.thumbnail_url.empty();
	l.hasMedia = l.hasImage || l.hasThumbnail || !embed.gif_url.empty() ||
	             (embed.type == "gifv" && Utils::Media::trustedMediaHost(embed.video_url) &&
	              Config::getInstance().isGifAutoplayEnabled());
	l.isLargeThumbnail = (l.hasThumbnail && embed.thumbnail_width >= 160 &&
	                      (float)embed.thumbnail_width > (float)embed.thumbnail_height * 1.2f);
	l.isMedia = !embed.gif_url.empty() || (embed.type == "image" || embed.type == "gifv" || embed.type == "video" || embed.type == "article" ||
	             l.isLargeThumbnail);
	l.isSimpleMedia = l.isMedia && embed.title.empty() && embed.description.empty() && embed.fields.empty() &&
	                  embed.author_name.empty() && l.hasMedia;
	l.showThumbnailOnRight = !l.isSimpleMedia && l.hasThumbnail && !l.isMedia;
	l.pixelWidth = maxWidth - (l.showThumbnailOnRight ? 76.0f : 16.0f);
	return l;
}

std::string embedMediaUrl(const Discord::Embed &embed, const EmbedLayout &layout) {
	auto &images = UI::ImageManager::getInstance();
	const auto gif = images.getImageInfo(embed.gif_url);
	const bool tryVideo = embed.type == "gifv" && Config::getInstance().isGifAutoplayEnabled() &&
	                      Utils::Media::trustedMediaHost(embed.video_url);
	if (!embed.gif_url.empty() && !gif.failed && (!gif.tex || gif.animation || !tryVideo)) {
		return embed.gif_url;
	}
	if (tryVideo) {
		const auto video = embed.video_url + "#handcord-gifv";
		if (!images.getImageInfo(video).failed) {
			return video;
		}
	}
	if (gif.tex || (!layout.hasImage && !layout.hasThumbnail)) {
		return embed.gif_url;
	}
	if (layout.hasImage) {
		return embed.image_proxy_url.empty() ? embed.image_url : embed.image_proxy_url;
	}
	return embed.thumbnail_proxy_url.empty() ? embed.thumbnail_url : embed.thumbnail_proxy_url;
}

bool isImageAttachment(const Discord::Attachment &attach) {
	return attach.content_type.find("image/") != std::string::npos ||
	       attach.filename.find(".png") != std::string::npos || attach.filename.find(".jpg") != std::string::npos ||
	       attach.filename.find(".jpeg") != std::string::npos || Utils::Gif::hasGifPath(attach.filename);
}

void markDrawnIfVisible(const UI::ImageManager::ImageInfo &info, float y, float height) {
	if (y + height > 0.0f && y < 240.0f) {
		UI::ImageManager::getInstance().markDrawn(info.animation);
	}
}

constexpr float STICKER_SIZE = 100.0f;
constexpr int STICKER_FORMAT_APNG = 2;
constexpr int STICKER_FORMAT_LOTTIE = 3;
void prefetchSticker(const Discord::Sticker &sticker, Network::RequestPriority priority) {
	const bool animated = sticker.format_type == STICKER_FORMAT_APNG || sticker.format_type == STICKER_FORMAT_LOTTIE;
	const int dim = animated ? (int)STICKER_SIZE : 160;
	UI::ImageManager::getInstance().prefetch(sticker.cdnUrl(), dim, dim, priority);
}

} // namespace

namespace UI {

namespace {
constexpr float COMPOSER_X = 278.0f;
constexpr float COMPOSER_Y = 4.0f;
constexpr float COMPOSER_SIZE = 28.0f;
constexpr int MEDIA_ROWS = 6;
constexpr float MEDIA_ROW_Y = 37.0f;
constexpr float MEDIA_ROW_H = 29.0f;

constexpr float VOICE_BTN_X = 320.0f - VoiceControls::WIDTH - 10.0f;
constexpr float VOICE_BTN_Y = 240.0f - VoiceControls::BUTTON_SIZE - 10.0f;

float bottomButtonY() {
	return VoiceControls::visible() ? VOICE_BTN_Y - VoiceControls::BUTTON_SIZE - 8.0f : VOICE_BTN_Y;
}

bool pollEnded(const Discord::Poll &poll);

static std::unordered_map<std::string, std::string> channelDrafts;
static std::set<std::string> nsfwAcceptedChannels;
static std::unordered_map<std::string, uint64_t> channelLastSentAtMs;

constexpr float BLOCK_GAP = 4.0f;
constexpr float BLOCK_WIDTH = 400.0f - 42.0f - 10.0f;
constexpr float BUTTON_H = 20.0f;
constexpr float BUTTON_PAD = 8.0f;
constexpr float BUTTON_GAP = 4.0f;
constexpr float BUTTON_SCALE = 0.4f;
constexpr float BUTTON_EMOJI = 14.0f;
constexpr float BUTTON_LINK_ICON = 12.0f;
constexpr u32 COLOR_NEUTRAL = C2D_Color32(78, 80, 88, 255);
constexpr float SELECT_H = 22.0f;
constexpr float EPHEMERAL_NOTE_H = 12.0f;
constexpr float SELECT_MAX_W = 260.0f;
constexpr float CONTAINER_PAD = 6.0f;
constexpr float CONTAINER_BAR = 4.0f;
constexpr float THUMBNAIL_SIZE = 64.0f;
constexpr float ACCESSORY_GAP = 6.0f;
constexpr int PICKER_ROWS = 7;
constexpr float PICKER_ROW_H = 26.0f;
constexpr uint64_t INTERACTION_TIMEOUT_MS = 15000;

std::string attachmentUrl(const Discord::Attachment &attach) {
	if (attach.proxy_url.empty()) {
		return attach.url;
	}
	const bool gif = attach.content_type == "image/gif" || Utils::Gif::hasGifPath(attach.filename);
	if (!gif) {
		return attach.proxy_url;
	}
	auto animated = attach.proxy_url;
	if (animated.find("format=") == std::string::npos) {
		animated += animated.find('?') == std::string::npos ? "?format=gif" : "&format=gif";
	}
	return !attach.url.empty() && attach.url != animated &&
	               ImageManager::getInstance().getImageInfo(animated).failed
	           ? attach.url
	           : animated;
}

bool playableUrl(const std::string &url) {
	return Utils::Media::trustedMediaHost(url);
}

bool playableEmbed(const Discord::Embed &embed) {
	const auto kind = Utils::Media::classifyLink(embed.video_url);
	return kind == Utils::Media::LinkKind::VIDEO || kind == Utils::Media::LinkKind::AUDIO ||
	       ((embed.type == "video" || embed.type == "gifv" || embed.type == "audio") && playableUrl(embed.video_url));
}

void fitAttachment(const Discord::Attachment &attach, const ImageManager::ImageInfo &info, float maxWidth, float &drawW,
                   float &drawH) {
	const float mediaMaxWidth = std::min(maxWidth, 330.0f);
	const float maxHeight = 260.0f;

	int imgW = attach.width;
	int imgH = attach.height;
	if (info.tex && (imgW <= 0 || imgH <= 0)) {
		imgW = info.originalW;
		imgH = info.originalH;
	}

	if (imgW > 0 && imgH > 0) {
		float aspect = (float)imgW / imgH;
		drawW = std::min((float)imgW, mediaMaxWidth);
		if (imgW > 160) {
			drawW = mediaMaxWidth;
		}

		drawH = drawW / aspect;
		if (drawH > maxHeight) {
			drawH = maxHeight;
			drawW = drawH * aspect;
		}
	} else {
		drawW = std::min(mediaMaxWidth, 160.0f);
		drawH = drawW * 0.75f;
	}
}

bool playableAttachment(const Discord::Attachment &attachment) {
	if (!playableUrl(attachment.url) && !playableUrl(attachment.proxy_url)) {
		return false;
	}
	if (attachment.content_type.rfind("audio/", 0) == 0 || attachment.content_type.rfind("video/", 0) == 0) {
		return true;
	}
	const auto dot = attachment.filename.find_last_of('.');
	if (dot == std::string::npos) {
		return false;
	}
	const char *extension = attachment.filename.c_str() + dot;
	for (const auto *candidate : {".mp4", ".webm", ".mov", ".m4a", ".mp3", ".wav", ".ogg", ".opus", ".flac"}) {
		if (strcasecmp(extension, candidate) == 0) {
			return true;
		}
	}
	return false;
}

float attachmentHeight(const Discord::Attachment &attach, float maxWidth) {
	if (!isImageAttachment(attach)) {
		if (attach.durationSecs > 0.0 || !attach.waveform.empty()) {
			return 36.0f;
		}
		return !attach.spoiler && Config::getInstance().isMediaPlaybackEnabled() && playableAttachment(attach)
		           ? 26.0f : 12.0f;
	}
	float drawW = 0.0f;
	float drawH = 0.0f;
	fitAttachment(attach, ImageManager::getInstance().getImageInfo(attachmentUrl(attach)), maxWidth, drawW, drawH);
	return drawH + 4.0f;
}

void drawAttachmentImage(const Discord::Attachment &attach, const ImageManager::ImageInfo &info, float x, float y,
                         float w, float h, bool hidden) {
	if (hidden) {
		const std::string label = TR("message.spoiler");
		C2D_DrawRectSolid(x, y, 0.5f, w, h, COLOR_NEUTRAL);
		drawText(x + (w - measureText(label, 0.35f, 0.35f)) / 2.0f, y + (h / 2.0f) - 6.0f, 0.5f, 0.35f, 0.35f,
		         ScreenManager::colorWhite(), label);
	} else if (info.tex) {
		float uMax = (float)info.originalW / info.tex->width;
		float vMax = (float)info.originalH / info.tex->height;
		Tex3DS_SubTexture subtex = {(u16)info.originalW, (u16)info.originalH, 0.0f, 1.0f, uMax, 1.0f - vMax};

		const C2D_Image img = {info.tex, &subtex};
		C2D_DrawImageAt(img, x, y, 0.5f, nullptr, w / info.originalW, h / info.originalH);
		markDrawnIfVisible(info, y, h);
	} else if (info.failed) {
		u32 errorBg = (Config::getInstance().getThemeType() == 1) ? C2D_Color32(255, 235, 235, 255)
		                                                          : C2D_Color32(60, 40, 40, 255);
		C2D_DrawRectSolid(x, y, 0.5f, w, h, errorBg);
		drawText(x + 5, y + (h / 2) - 6, 0.5f, 0.3f, 0.3f, ScreenManager::colorError(), TR("message.image_failed"));
	} else {
		ImageManager::getInstance().prefetch(attachmentUrl(attach), attach.width, attach.height,
		                                     Network::RequestPriority::INTERACTIVE);

		C2D_DrawRectSolid(x, y, 0.5f, w, h, ScreenManager::colorBackgroundDark());
		drawText(x + 5, y + (h / 2) - 6, 0.5f, 0.3f, 0.3f, ScreenManager::colorTextMuted(), TR("common.loading"));
	}
}

void drawThumbnail(const Discord::Attachment &attach, float x, float y, bool hidden) {
	const auto info = ImageManager::getInstance().getImageInfo(attachmentUrl(attach));
	const int imgW = attach.width > 0 ? attach.width : info.originalW;
	const int imgH = attach.height > 0 ? attach.height : info.originalH;

	float w = THUMBNAIL_SIZE;
	float h = THUMBNAIL_SIZE;
	if (imgW > 0 && imgH > 0) {
		const float scale = THUMBNAIL_SIZE / std::max(imgW, imgH);
		w = imgW * scale;
		h = imgH * scale;
	}
	drawAttachmentImage(attach, info, x + THUMBNAIL_SIZE - w, y, w, h, hidden);
}

void drawReplyArrow(float x, float y) {
	std::string arrowPath = "romfs:/discord-icons/curve.png";
	auto arrowInfo = ImageManager::getInstance().getImageInfo(arrowPath);
	if (!arrowInfo.tex || arrowInfo.failed) {
		ImageManager::getInstance().getLocalImage(arrowPath, true);
		arrowInfo = ImageManager::getInstance().getImageInfo(arrowPath);
	}

	if (arrowInfo.tex) {
		float iconSize = 8.0f;
		float uMax = (float)arrowInfo.originalW / arrowInfo.tex->width;
		float vMax = (float)arrowInfo.originalH / arrowInfo.tex->height;
		Tex3DS_SubTexture subtex = {(u16)arrowInfo.originalW, (u16)arrowInfo.originalH, 0.0f, 1.0f, uMax, 1.0f - vMax};
		C2D_Image img = {arrowInfo.tex, &subtex};
		C2D_DrawImageAt(img, x + 1.0f, y + 2.0f, 0.5f, nullptr, iconSize / arrowInfo.originalW,
		                iconSize / arrowInfo.originalH);
	} else {
		drawText(x, y, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(), "↳ ");
	}
}

void collectControls(std::vector<Discord::MessageBlock> &blocks, std::vector<Discord::MessageControl *> &out) {
	for (auto &block : blocks) {
		for (auto &control : block.controls) {
			out.push_back(&control);
		}
		collectControls(block.children, out);
	}
}

bool blocksHaveSpoiler(const std::vector<Discord::MessageBlock> &blocks) {
	for (const auto &block : blocks) {
		if (block.spoiler || block.text.find("||") != std::string::npos || blocksHaveSpoiler(block.children)) {
			return true;
		}
	}
	return false;
}

size_t blocksFingerprint(const std::vector<Discord::MessageBlock> &blocks) {
	size_t fp = blocks.size();
	const auto mix = [&fp](size_t v) { fp = fp * 31 + v; };
	for (const auto &block : blocks) {
		mix(std::hash<std::string>{}(block.text));
		mix((size_t)block.kind + block.attachments.size() * 8);
		for (const auto &control : block.controls) {
			mix(std::hash<std::string>{}(control.label) + (size_t)control.type);
		}
		mix(blocksFingerprint(block.children));
	}
	return fp;
}

bool hasEmoji(const Discord::Emoji &emoji) { return !emoji.name.empty() || !emoji.id.empty(); }

u32 dimmed(u32 color) { return (color & 0x00FFFFFF) | 0x80000000; }

u32 messageHighlight(bool ephemeral, bool selected) {
	const bool light = Config::getInstance().getThemeType() == 1;
	if (ephemeral) {
		if (light) {
			return selected ? C2D_Color32(232, 240, 255, 255) : C2D_Color32(218, 227, 252, 255);
		}
		return selected ? C2D_Color32(55, 62, 98, 255) : C2D_Color32(40, 47, 83, 255);
	}
	if (light) {
		return selected ? C2D_Color32(255, 244, 194, 255) : C2D_Color32(250, 234, 184, 255);
	}
	return selected ? C2D_Color32(80, 69, 45, 255) : C2D_Color32(65, 54, 30, 255);
}

u32 buttonColor(const Discord::MessageControl &control) {
	if (control.style == Discord::ButtonStyle::PRIMARY) {
		return ScreenManager::colorAccent();
	}
	if (control.style == Discord::ButtonStyle::SUCCESS) {
		return ScreenManager::colorSuccess();
	}
	if (control.style == Discord::ButtonStyle::DANGER) {
		return ScreenManager::colorError();
	}
	return COLOR_NEUTRAL;
}

std::string buttonLabel(const Discord::MessageControl &control) {
	return control.style == Discord::ButtonStyle::PREMIUM ? TR("message.premium_button") : control.label;
}

float buttonWidth(const Discord::MessageControl &control, float maxWidth) {
	float width = BUTTON_PAD * 2.0f + measureRichText(buttonLabel(control), BUTTON_SCALE, BUTTON_SCALE);
	if (hasEmoji(control.emoji)) {
		width += BUTTON_EMOJI + (control.label.empty() ? 0.0f : 3.0f);
	}
	if (control.style == Discord::ButtonStyle::LINK) {
		width += BUTTON_LINK_ICON;
	}
	return std::min(width, maxWidth);
}
} // namespace

MessageScreen::MessageScreen(const std::string &channelId, const std::string &channelName)
    : channelId(channelId), channelName(channelName), channelType(0), rulesChannelId(""), selectedIndex(0),
      isLoading(true), isFetchingHistory(false), requestHistoryFetch(false), scrollInitialized(false),
      showNewMessageIndicator(false), newMessageCount(0), isForumView(false), hasMoreHistory(true), targetScrollY(0.0f),
      currentScrollY(0.0f), totalContentHeight(0.0f), isMenuOpen(false), menuIndex(0),
      bottomMode(BottomScreenMode::TOPIC) {
	emojiPicker = std::make_unique<EmojiPicker>();
	emojiPicker->setOnEmojiSelected([this](const Discord::Emoji &emoji) {
		if (composingEmoji) {
			auto &draft = channelDrafts[this->channelId];
			if (!draft.empty()) {
				draft += " ";
			}
			draft += emoji.id.empty() ? emoji.name : (emoji.animated ? "<a:" : "<:") + emoji.name + ":" + emoji.id + ">";
			bottomMode = BottomScreenMode::TOPIC;
			openDraftFromEmoji = true;
			return;
		}
		if (selectedIndex < 0 || selectedIndex >= (int)messages.size()) {
			return;
		}
		const auto &msg = messages[selectedIndex];
		for (const auto &r : msg.reactions) {
			if (r.me && (emoji.id.empty() ? r.emoji.matches(emoji) : r.emoji.id == emoji.id)) {
				Discord::DiscordClient::getInstance().removeReaction(this->channelId, msg.id, r.emoji);
				return;
			}
		}
		Discord::DiscordClient::getInstance().addReaction(this->channelId, msg.id, emoji);
	});
	emojiPicker->setOnStickerSelected([this](const Discord::Sticker &sticker) {
		if (!Discord::DiscordClient::getInstance().canSendMessage(this->channelId)) {
			ScreenManager::getInstance().showToast(TR("message.no_permission"));
			return;
		}
		bottomMode = BottomScreenMode::TOPIC;
		sendComposedMessage("", &sticker);
	});

	aliveToken = std::make_shared<bool>(true);
	Logger::log("MessageScreen initialized for channel: %s", channelName.c_str());
}

MessageScreen::~MessageScreen() {
	*aliveToken = false;
	stopVoiceRecording(false);
	cameraCapture.reset();
	imageViewer.reset();
	std::lock_guard<std::recursive_mutex> clientLock(Discord::DiscordClient::getInstance().getMutex());
	std::lock_guard<std::recursive_mutex> lock(messageMutex);
	Discord::DiscordClient::getInstance().setMessageCallback(nullptr);
	Discord::DiscordClient::getInstance().setMessageUpdateCallback(nullptr);
	Discord::DiscordClient::getInstance().setMessageDeleteCallback(nullptr);
	Discord::DiscordClient::getInstance().setMessageReactionAddCallback(nullptr);
	Discord::DiscordClient::getInstance().setMessageReactionRemoveCallback(nullptr);
	Discord::DiscordClient::getInstance().setPollVoteCallback(nullptr);
	Discord::DiscordClient::getInstance().setInteractionCallback(nullptr);
	Discord::DiscordClient::getInstance().setModalCallback(nullptr);
	Discord::DiscordClient::getInstance().setConnectionCallback(nullptr);

	embedHeightCache.clear();
	revealedSpoilers.clear();
	ImageManager::getInstance().clearRemote();
}

void MessageScreen::onEnter() {
	isLoading = true;
	newMessageCount = 0;

	Discord::DiscordClient &client = Discord::DiscordClient::getInstance();
	std::lock_guard<std::recursive_mutex> lock(client.getMutex());
	Discord::Channel channel = client.getChannel(channelId);
	this->channelType = channel.type;
	this->channelTopic = channel.topic;
	this->channelSlowmodeSeconds = channel.rateLimitPerUser;
	this->nsfwGateActive = channel.nsfw && nsfwAcceptedChannels.count(channelId) == 0;
	this->viewingOldHistory = false;
	this->guildId = client.getGuildIdFromChannel(channelId);
	const Discord::Guild *guildInfo = client.getGuildPtr(guildId);
	this->rulesChannelId = guildInfo ? guildInfo->rules_channel_id : "";

	if (!this->guildId.empty() && this->guildId != "DM") {
		const auto &guilds = client.getGuilds();
		for (const auto &g : guilds) {
			if (g.id == this->guildId) {
				this->rulesChannelId = g.rules_channel_id;
				break;
			}
		}
	}

	this->channelName = MessageUtils::getChannelDisplayName(channel);

	this->truncatedChannelName = getTruncatedRichText(this->channelName, 310.0f - 56.0f, 0.55f, 0.55f);

	client.setSelectedChannelId(channelId);

	if (!this->guildId.empty()) {
		client.sendLazyRequest(this->guildId, channelId);
	}

	if (channel.type == 1 && !channel.recipients.empty()) {
		const auto &r = channel.recipients[0];
		dmRecipientId = r.id;
		dmRecipientAvatar = r.avatar;
		dmRecipientDiscriminator = r.discriminator;
		Discord::AvatarCache::getInstance().prefetchAvatar(r.id, r.avatar, r.discriminator);
		client.fetchUserProfile(r.id);
	} else if (channel.type == 3 && !channel.icon.empty()) {
		groupIconHash = channel.icon;
		Discord::AvatarCache::getInstance().prefetchChannelIcon(channel.id, channel.icon);
	}
	canSendCached = client.canSendMessage(channelId);
	canSendRecheck = 0;
	cachedHintsKey = -1;

	client.setMessageCallback([this](const Discord::Message &msg) { onMessageCreate(msg); });
	client.setMessageUpdateCallback([this](const Discord::Message &msg) { onMessageUpdate(msg); });
	client.setMessageDeleteCallback([this](const std::string &msgId) { onMessageDelete(msgId); });

	client.setMessageReactionAddCallback([this](const std::string &channelId, const std::string &messageId,
	                                            const std::string &userId, const Discord::Emoji &emoji) {
		if (channelId == this->channelId) {
			onReaction(messageId, emoji, userId, true);
		}
	});

	client.setMessageReactionRemoveCallback([this](const std::string &channelId, const std::string &messageId,
	                                               const std::string &userId, const Discord::Emoji &emoji) {
		if (channelId == this->channelId) {
			onReaction(messageId, emoji, userId, false);
		}
	});

	client.setPollVoteCallback([this](const std::string &channelId, const std::string &messageId,
	                                  const std::string &userId, int answerId, bool added) {
		if (channelId != this->channelId) {
			return;
		}
		if (userId == Discord::DiscordClient::getInstance().getCurrentUser().id) {
			return;
		}
		std::lock_guard<std::recursive_mutex> lock(messageMutex);
		for (auto &msg : this->messages) {
			if (msg.id != messageId || !msg.hasPoll) {
				continue;
			}
			for (auto &answer : msg.poll.answers) {
				if (answer.id == answerId) {
					answer.count = std::max(0, answer.count + (added ? 1 : -1));
					break;
				}
			}
			break;
		}
	});

	client.setInteractionCallback(
	    [this](const std::string &nonce, Discord::InteractionResult result) { onInteractionResult(nonce, result); });
	client.setModalCallback([this](const Discord::Modal &m) { onModalCreate(m); });

	client.setConnectionCallback([this]() {
		Logger::log("[UI] Gateway reconnected, catching up messages...");
		catchUpMessages();
	});

	this->truncatedChannelName = getTruncatedRichText(this->channelName, 310.0f - 56.0f, 0.55f, 0.55f);
	this->messages = client.getEphemeralMessages(channelId);
	targetScrollY = 0.0f;
	currentScrollY = 0.0f;
	totalContentHeight = 0.0f;
	rebuildLayoutCache();
	isForumView = (channel.type == 15);
	// DMs carry no guild permissions, so the viewable flag never applies to them.
	bool isPrivate = (channel.type == 1 || channel.type == 3);
	isHiddenChannel = !isPrivate && !channel.viewable &&
	                  (guildId.empty() || !guildInfo || guildInfo->ownerId != client.getCurrentUser().id);

	if (isHiddenChannel) {
		isLoading = false;
	} else if (isForumView) {
		client.fetchForumThreads(channelId, [this, token = aliveToken](const std::vector<Discord::Channel> &threads) {
			if (!*token) {
				return;
			}
			std::vector<Discord::Message> threadMsgs;
			for (const auto &t : threads) {
				Discord::Message m;
				m.id = t.id;
				m.content = t.name;
				m.displayContent = t.name;
				m.author.username = TR("message.thread");
				m.type = t.type;
				m.timestamp = "";
				threadMsgs.push_back(m);
			}
			{
				std::lock_guard<std::recursive_mutex> lock(messageMutex);
				if (!*token) {
					return;
				}
				this->messages = threadMsgs;
				rebuildLayoutCache();
				if (!this->messages.empty()) {
					selectedIndex = 0;
				}
			}
			isLoading = false;
		});
	} else {
		pendingJumpMessageId = ScreenManager::getInstance().consumeJumpMessageId();
		std::string aroundId = pendingJumpMessageId;
		client.fetchMessagesAsync(
		    channelId, 50,
		    [this, token = aliveToken, aroundId](const std::vector<Discord::Message> &fetched) {
			    if (!*token) {
				    return;
			    }
			    {
				    std::lock_guard<std::recursive_mutex> lock(messageMutex);
				    if (!*token) {
					    return;
				    }
				    replaceHistory(fetched);
				    rebuildLayoutCache();
				    bool jumped = false;
				    if (!aroundId.empty()) {
					    for (size_t i = 0; i < this->messages.size(); i++) {
						    if (this->messages[i].id == aroundId) {
							    selectedIndex = (int)i;
							    ensureSelectionVisible();
							    currentScrollY = targetScrollY;
							    scrollInitialized = true;
							    jumped = true;
							    break;
						    }
					    }
				    }
				    if (!jumped) {
					    scrollToBottom();
				    }
				    pendingJumpMessageId.clear();
			    }
			    isLoading = false;
			    Discord::DiscordClient::getInstance().markChannelReadLatest(
			        this->channelId, fetched.empty() ? "" : fetched.front().id);
		    },
		    aroundId);
	}

	if (!this->guildId.empty()) {
		client.sendLazyRequest(this->guildId, channelId);
	}

	std::string pendingTool = ScreenManager::getInstance().consumePendingChatTool();
	if (pendingTool == "pins") {
		openPinnedMessages();
	} else if (pendingTool == "members") {
		openMemberList();
	} else if (pendingTool == "search") {
		mediaMode = MediaMode::SEARCH;
		mediaItems.clear();
		mediaMessages.clear();
		mediaStatus = "\uE003: " + TR("search.hint");
	}
}

bool MessageScreen::isAnimating() const {
	if (mediaPlayer) {
		return true;
	}
	if (imageViewer && imageViewer->isAnimating()) {
		return true;
	}
	if (cameraCapture && cameraCapture->isAnimating()) {
		return true;
	}
	if (voiceRecording || slowmodeRemainingSeconds() > 0) {
		return true;
	}
	if (bottomMode == BottomScreenMode::EMOJI_PICKER && emojiPicker && emojiPicker->isAnimating()) {
		return true;
	}
	if (VoiceControls::visible()) {
		return true;
	}
	return currentScrollY != targetScrollY;
}

bool MessageScreen::hidesMenu() const {
	return mediaPlayer || imageViewer || cameraCapture || nsfwGateActive ||
	       bottomMode == BottomScreenMode::EMOJI_PICKER || mediaMode != MediaMode::CLOSED;
}

void MessageScreen::flushMemberFetches() {
	if (queuedMemberFetches.empty()) {
		return;
	}

	if (guildId.empty() || guildId == "DM") {
		queuedMemberFetches.clear();
		return;
	}

	Discord::DiscordClient::getInstance().requestMembers(guildId, queuedMemberFetches);

	// The reply is a gateway event, not a per-request callback, so anything the
	// chunk leaves out is retried after this cooldown rather than never.
	uint64_t retryAt = osGetTime() + (30 * 1000);
	for (const auto &uid : queuedMemberFetches) {
		failedMemberFetches[uid] = retryAt;
		pendingMemberFetches.erase(uid);
	}
	queuedMemberFetches.clear();
}

void MessageScreen::update() {
	flushMemberFetches();

	Discord::DiscordClient &client = Discord::DiscordClient::getInstance();
	std::lock_guard<std::recursive_mutex> clientLock(client.getMutex());
	std::unique_lock<std::recursive_mutex> updateLock(messageMutex);

	uint32_t currentGen = ImageManager::getInstance().getGeneration();
	if (currentGen != lastImageGeneration) {
		lastImageGeneration = currentGen;
		rebuildLayoutCache();
	}

	int64_t today = (MessageUtils::getUtcNow() + (time_t)MessageUtils::get3DSLocalTimeOffset()) / 86400;
	if (cacheDayStamp >= 0 && today != cacheDayStamp) {
		rebuildLayoutCache();
	}

	if (interactionPending && osGetTime() - interactionSentAt > INTERACTION_TIMEOUT_MS) {
		onInteractionResult(interactionNonce, Discord::InteractionResult::FAILURE);
	}
	if (!interactionToast.empty()) {
		ScreenManager::getInstance().showToast(Core::I18n::getInstance().get(interactionToast));
		interactionToast.clear();
	}

	u32 kDown = hidKeysDown();
	u32 kHeld = hidKeysHeld();
	u32 kUp = hidKeysUp();

	finishUpload();
	if (imageViewer) {
		circlePosition cpad;
		hidCircleRead(&cpad);
		updateLock.unlock();
		if (!imageViewer->update(kDown, kHeld, cpad)) {
			imageViewer.reset();
		}
		return;
	}
	if (cameraCapture) {
		updateLock.unlock();
		if (!cameraCapture->update(kDown)) {
			cameraCapture.reset();
		}
		return;
	}
	if (nsfwGateActive) {
		if (kDown & KEY_A) {
			nsfwAcceptedChannels.insert(channelId);
			nsfwGateActive = false;
		} else if (kDown & KEY_B) {
			ScreenManager::getInstance().returnToPreviousScreen();
		}
		return;
	}
	if (mediaPlayer) {
		updateLock.unlock();
		if (!mediaPlayer->update(kDown)) {
			mediaPlayer.reset();
		}
		return;
	}
	if (mediaMode != MediaMode::CLOSED) {
		updateMedia(kDown, kHeld, updateLock);
		return;
	}

	if (VoicePopup::getInstance().isOpen()) {
		if (VoicePopup::getInstance().handleKeys(kDown)) {
			return;
		}
		if ((kDown | kHeld) & KEY_TOUCH) {
			touchPosition touch;
			hidTouchRead(&touch);
			VoicePopup::getInstance().handleTouch(touch, (kDown & KEY_TOUCH) != 0, (kHeld & KEY_TOUCH) != 0);
			return;
		}
	}

	if (((kDown | kHeld) & KEY_TOUCH) && bottomMode != BottomScreenMode::EMOJI_PICKER) {
		touchPosition touch;
		hidTouchRead(&touch);

		if (kDown & KEY_TOUCH) {
			isDraggingBottom = false;
			if (VoiceControls::handleTouch(touch, VOICE_BTN_X, VOICE_BTN_Y)) {
				return;
			}

			float btnW = 30.0f;
			float btnH = 30.0f;
			float btnX = 320.0f - btnW - 10.0f;
			float btnY = bottomButtonY();

			const float SCREEN_HEIGHT = 240.0f;
			float maxScroll = std::max(0.0f, totalContentHeight - SCREEN_HEIGHT);
			bool isScrollBtnVisible = (targetScrollY < maxScroll - 10.0f);

			bool handled = false;
			if (canOpenComposer() && touch.px >= COMPOSER_X && touch.px < COMPOSER_X + COMPOSER_SIZE &&
			    touch.py >= COMPOSER_Y && touch.py < COMPOSER_Y + COMPOSER_SIZE && client.canSendMessage(channelId)) {
				openComposer();
				return;
			}
			if (!isMenuOpen && !isLoading) {
				float reactBtnX = isScrollBtnVisible ? (btnX - btnW - 8.0f) : btnX;
				float callBtnX = reactBtnX - btnW - 8.0f;

				auto isTouched = [&](float x, float y, float w, float h) {
					return touch.px >= x && touch.px <= x + w && touch.py >= y && touch.py <= y + h;
				};

				if (isScrollBtnVisible && isTouched(btnX, btnY, btnW, btnH)) {
					scrollToBottom();
					handled = true;
				} else if (isTouched(reactBtnX, btnY, btnW, btnH)) {
					if (!selectedIsEphemeral()) {
						openEmojiPicker(false);
					}
					handled = true;
				} else if (isCallableChannel() && !isCallActive() && isTouched(callBtnX, btnY, btnW, btnH)) {
					startCall();
					handled = true;
				}
			}

			if (!handled) {
				std::vector<Discord::VoiceParticipant> participants = callParticipants();
				if (isCallActive() || !participants.empty()) {
					if (VoiceControls::handleParticipantTouch(touch, 57.0f, participants)) {
						handled = true;
					}
				}
			}

			if (!handled) {
				isDraggingBottom = true;
				lastTouch = touch;
			}
		} else if (isDraggingBottom) {
			float dy = touch.py - lastTouch.py;
			bottomScrollY -= dy;
			lastTouch = touch;
		}
	} else {
		isDraggingBottom = false;
	}

	if ((kDown & KEY_B) && !isMenuOpen && !picker.open && !modalOpen && linkPopupUrl.empty()) {
		if (bottomMode == BottomScreenMode::EMOJI_PICKER) {
			bottomMode = BottomScreenMode::TOPIC;
			return;
		}

		if (pollMode) {
			pollMode = false;
			return;
		}

		if (componentMode) {
			componentMode = false;
			return;
		}

		// Leaving before the messages arrive still counts as having opened the channel.
		if (!isForumView && (isLoading || wasAtBottom)) {
			Discord::DiscordClient::getInstance().markChannelReadLatest(channelId, getLatestRealMessageId());
		}

		Discord::DiscordClient::getInstance().setMessageCallback(nullptr);
		Discord::DiscordClient::getInstance().setMessageUpdateCallback(nullptr);
		Discord::DiscordClient::getInstance().setMessageDeleteCallback(nullptr);
		Discord::DiscordClient::getInstance().setMessageReactionAddCallback(nullptr);
		Discord::DiscordClient::getInstance().setMessageReactionRemoveCallback(nullptr);
		Discord::DiscordClient::getInstance().setPollVoteCallback(nullptr);
		Discord::DiscordClient::getInstance().setInteractionCallback(nullptr);
		Discord::DiscordClient::getInstance().setModalCallback(nullptr);
		Discord::DiscordClient::getInstance().setConnectionCallback(nullptr);

		{
			std::lock_guard<std::recursive_mutex> lock(client.getMutex());
			Discord::Channel channel = client.getChannel(channelId);
			if (!channel.parent_id.empty()) {
				Discord::Channel parent = client.getChannel(channel.parent_id);
				if (parent.type == 15) {
					client.setSelectedChannelId(channel.parent_id);
				}
			}
		}

		ScreenManager::getInstance().returnToPreviousScreen();
		return;
	}

	if (isLoading) {
		return;
	}

	if (pollMode && (selectedIndex < 0 || selectedIndex >= (int)this->messages.size() ||
	                 !this->messages[selectedIndex].hasPoll || pollEnded(this->messages[selectedIndex].poll))) {
		pollMode = false;
	}

	if (componentMode) {
		const auto controls = selectedControls();
		if (componentIndex >= (int)controls.size() || !canUseControl(*controls[componentIndex])) {
			componentMode = false;
			if (!modalOpen) {
				picker.open = false;
			}
		}
	}

	if (!linkPopupUrl.empty()) {
		if (kDown & (KEY_A | KEY_B)) {
			linkPopupUrl.clear();
		}
		return;
	}

	if (picker.open) {
		updateSelectPicker(kDown, kHeld);
		return;
	}

	if (modalOpen) {
		updateModal(kDown, kHeld, updateLock);
		return;
	}

	if (isMenuOpen) {
		if (kDown & KEY_DOWN) {
			if (menuIndex < (int)menuOptions.size() - 1) {
				menuIndex++;
			}
		}
		if (kDown & KEY_UP) {
			if (menuIndex > 0) {
				menuIndex--;
			}
		}

		if (kDown & KEY_B) {
			isMenuOpen = false;
		}

		if (kDown & KEY_A) {
			if (menuIndex < 0 || menuIndex >= (int)menuActions.size()) {
				isMenuOpen = false;
				return;
			}

			std::string action = menuActions[menuIndex];
			isMenuOpen = false;

			if (action == "ToggleSpoiler") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					const std::string &id = messages[selectedIndex].id;
					if (!revealedSpoilers.erase(id)) {
						revealedSpoilers.insert(id);
					}
				}
			} else if (action == "PlayMedia") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					openMessageMedia(messages[selectedIndex]);
				}
			} else if (action == "React") {
				openEmojiPicker(false);
			} else if (action == "ReactServer") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					openEmojiPicker(false, true);
				}
			} else if (action == "Reply") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					std::string targetMsgId = messages[selectedIndex].id;
					std::string targetAuthorName = messages[selectedIndex].author.global_name.empty()
					                                   ? messages[selectedIndex].author.username
					                                   : messages[selectedIndex].author.global_name;

					updateLock.unlock();
					auto res = runKeyboard(TR("common.reply_hint"), channelDrafts[channelId]);
					updateLock.lock();

					if (res.button == SWKBD_BUTTON_RIGHT && !res.text.empty()) {
						channelDrafts.erase(channelId);
						Discord::Message replyMsg = createOptimisticMessage(res.text, 19, targetAuthorName);
						{
							std::lock_guard<std::recursive_mutex> lock(messageMutex);
							this->messages.push_back(replyMsg);
							rebuildLayoutCache();
							scrollToBottom();
						}

						client.sendReply(
						    channelId, res.text, targetMsgId,
						    [this, token = aliveToken, replyMsgId = replyMsg.id](const Discord::Message &sentMsg,
						                                                         bool success, int errorCode) {
							    if (!*token) {
								    return;
							    }
							    this->handleMessageSendResult(replyMsgId, sentMsg, success, errorCode);
						    },
						    replyMsg.nonce);
					} else if (!res.text.empty()) {
						channelDrafts[channelId] = res.text;
					} else {
						channelDrafts.erase(channelId);
					}
				}
			} else if (action == "JumpReply") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					std::string refId = messages[selectedIndex].referencedMessageId;
					if (!refId.empty()) {
						jumpToMessage(channelId, refId);
					}
				}
			} else if (action == "Forward") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					openForwardPicker(channelId, messages[selectedIndex].id);
				}
			} else if (action == "Pin" || action == "Unpin") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					std::string mid = messages[selectedIndex].id;
					bool pinning = (action == "Pin");
					auto token = aliveToken;
					auto cb = [this, token, mid, pinning](bool ok) {
						ScreenManager::getInstance().showToast(
						    TR(ok ? (pinning ? "message.pinned" : "message.unpinned") : "message.pin_failed"));
						if (ok && *token) {
							std::lock_guard<std::recursive_mutex> lock(messageMutex);
							for (auto &m : messages) {
								if (m.id == mid) {
									m.pinned = pinning;
									break;
								}
							}
						}
					};
					if (pinning) {
						client.pinMessage(channelId, mid, cb);
					} else {
						client.unpinMessage(channelId, mid, cb);
					}
				}
			} else if (action == "StartThread") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					std::string mid = messages[selectedIndex].id;
					updateLock.unlock();
					auto titleRes = runKeyboard(TR("thread.title_hint"), "", false, 100);
					updateLock.lock();
					if (titleRes.button == SWKBD_BUTTON_RIGHT && !titleRes.text.empty()) {
						auto token = aliveToken;
						client.createThread(channelId, titleRes.text, mid, "",
						                    [token](const Discord::Channel &th, bool ok) {
							                    if (!*token) {
								                    return;
							                    }
							                    if (ok && !th.id.empty()) {
								                    ScreenManager::getInstance().showToast(TR("thread.created"));
								                    Discord::DiscordClient::getInstance().setSelectedChannelId(th.id);
								                    ScreenManager::getInstance().pushScreen(ScreenType::MESSAGES);
							                    } else {
								                    ScreenManager::getInstance().showToast(TR("thread.create_failed"));
							                    }
						                    });
					}
				}
			} else if (action == "ViewProfile") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					openUserProfile(messages[selectedIndex].author);
				}
			} else if (action == "ViewImage") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					openFirstImageInViewer(messages[selectedIndex]);
				}
			} else if (action == "SaveAttachment") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					saveFirstAttachmentToSd(messages[selectedIndex]);
				}
			} else if (action == "ViewReactions") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					openReactionsViewer(messages[selectedIndex]);
				}
			} else if (action == "QuoteMessage") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					std::string q = messages[selectedIndex].content;
					for (char &c : q) {
						if (c == '\n' || c == '\r') {
							c = ' ';
						}
					}
					if (q.size() > 180) {
						q = q.substr(0, 180) + "...";
					}
					channelDrafts[channelId] = "> " + q + "\n" + channelDrafts[channelId];
					updateLock.unlock();
					openKeyboard();
					updateLock.lock();
				}
			} else if (action == "CopyToDraft") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					std::string c = messages[selectedIndex].content;
					if (!c.empty()) {
						channelDrafts[channelId] += c;
					}
					updateLock.unlock();
					openKeyboard();
					updateLock.lock();
				}
			} else if (action == "JoinInvite") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					std::string code = extractInviteCodeFromContent(messages[selectedIndex].content);
					if (!code.empty()) {
						Discord::DiscordClient::getInstance().acceptInvite(
						    code, [](const Discord::InviteInfo &info, bool ok) {
							    if (ok) {
								    ScreenManager::getInstance().showToast(
								        info.guildName.empty() ? TR("server.joined")
								                               : (TR("server.joined") + " " + info.guildName));
							    } else {
								    ScreenManager::getInstance().showToast(TR("server.join_failed"));
							    }
						    });
					}
				}
			} else if (action == "Edit") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					std::string editId = messages[selectedIndex].id;
					std::string oldContent = messages[selectedIndex].content;

					updateLock.unlock();
					auto res = runKeyboard(TR("common.message_hint"), oldContent);
					updateLock.lock();

					if (res.button == SWKBD_BUTTON_RIGHT && !res.text.empty() && res.text != oldContent) {
						Discord::DiscordClient::getInstance().editMessage(channelId, editId, res.text);
						for (auto &msg : messages) {
							if (msg.id == editId) {
								msg.content = res.text;
								msg.displayContent = UI::MessageUtils::buildDisplayContent(msg);
								break;
							}
						}
					}
				}
			} else if (action == "Delete") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					std::string mid = this->messages[selectedIndex].id;
					if (Discord::DiscordClient::getInstance().deleteMessage(channelId, mid)) {
						removeSelectedMessage();
					}
				}
			} else if (action == "Dismiss") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					Discord::DiscordClient::getInstance().forgetEphemeralMessage(channelId,
					                                                             this->messages[selectedIndex].id);
					removeSelectedMessage();
				}
			} else if (action == "Retry") {
				if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
					const auto &msg = messages[selectedIndex];
					for (const auto &attach : msg.attachments) {
						std::string url = attach.proxy_url.empty() ? attach.url : attach.proxy_url;
						ImageManager::getInstance().clearFailed(url);
						ImageManager::getInstance().prefetch(url, attach.width, attach.height);
					}
					for (const auto &sticker : msg.stickers) {
						ImageManager::getInstance().clearFailed(sticker.cdnUrl());
						prefetchSticker(sticker, Network::RequestPriority::BACKGROUND);
					}
					for (const auto &embed : msg.embeds) {
						if (!embed.gif_url.empty()) {
							ImageManager::getInstance().clearFailed(embed.gif_url);
						}
						if (!embed.image_url.empty()) {
							ImageManager::getInstance().clearFailed(embed.image_url);
							if (!embed.image_proxy_url.empty()) {
								ImageManager::getInstance().clearFailed(embed.image_proxy_url);
							}
							std::string mainUrl =
							    embed.image_proxy_url.empty() ? embed.image_url : embed.image_proxy_url;
							ImageManager::getInstance().prefetch(mainUrl, embed.image_width, embed.image_height);
						}
						if (!embed.thumbnail_url.empty()) {
							ImageManager::getInstance().clearFailed(embed.thumbnail_url);
							if (!embed.thumbnail_proxy_url.empty()) {
								ImageManager::getInstance().clearFailed(embed.thumbnail_proxy_url);
							}
							std::string thumbUrl =
							    embed.thumbnail_proxy_url.empty() ? embed.thumbnail_url : embed.thumbnail_proxy_url;
							ImageManager::getInstance().prefetch(thumbUrl, embed.thumbnail_width,
							                                     embed.thumbnail_height);
						}
					}
				}
			}
		}
		return;
	}

	bool shouldMoveDown = false;
	bool shouldMoveUp = false;
	bool isManualScrolling = false;

	circlePosition circle;
	hidCircleRead(&circle);
	bool isAnalogMoving = abs(circle.dx) > 35 || abs(circle.dy) > 35;

	if (abs(circle.dy) > 35 && bottomMode != BottomScreenMode::EMOJI_PICKER) {
		float scrollDelta = circle.dy * 0.08f;
		targetScrollY -= scrollDelta;
		const float SCREEN_HEIGHT = 240.0f;
		float maxScroll = std::max(0.0f, totalContentHeight - SCREEN_HEIGHT);
		targetScrollY = std::clamp(targetScrollY, 0.0f, maxScroll);
		isManualScrolling = true;
	} else {
		isManualScrolling = false;
	}

	if (componentMode && componentCursorHeight > 0.0f) {
		const float topLimit = 28.0f;
		const float bottomLimit = 232.0f;
		const float cursorTop = componentCursorTop - targetScrollY;
		if (cursorTop < topLimit) {
			targetScrollY = componentCursorTop - topLimit;
		} else if (cursorTop + componentCursorHeight > bottomLimit) {
			targetScrollY = componentCursorTop + componentCursorHeight - bottomLimit;
		}
		targetScrollY = std::clamp(targetScrollY, 0.0f, std::max(0.0f, totalContentHeight - 240.0f));
	}

	float scrollSpeed = 0.5f;
	currentScrollY += (targetScrollY - currentScrollY) * scrollSpeed;
	if (std::fabs(targetScrollY - currentScrollY) < 0.5f) {
		currentScrollY = targetScrollY;
	}

	if (bottomMode == BottomScreenMode::EMOJI_PICKER) {
		updateGuildExpressions();
		if (kDown & KEY_X) {
			chooseExpressionGuild();
			return;
		}
		int oldCat = emojiPicker->getCurrentCategory();
		emojiPicker->update(kDown, kHeld, kUp, circle);
		if (openDraftFromEmoji) {
			openDraftFromEmoji = false;
			updateLock.unlock();
			openKeyboard();
			return;
		}
		if (oldCat != emojiPicker->getCurrentCategory()) {
			EmojiManager::getInstance().onCategoryChanged(getVisibleTwemojis());
		}
	} else {
		if (!isAnalogMoving) {
			if (kDown & KEY_DOWN) {
				shouldMoveDown = true;
				keyRepeatTimer = 0;
			} else if (kHeld & KEY_DOWN) {
				keyRepeatTimer++;
				if (keyRepeatTimer >= REPEAT_INITIAL_DELAY) {
					if ((keyRepeatTimer - REPEAT_INITIAL_DELAY) % REPEAT_INTERVAL == 0) {
						shouldMoveDown = true;
					}
				}
			}

			if (kDown & KEY_UP) {
				shouldMoveUp = true;
				keyRepeatTimer = 0;
			} else if (kHeld & KEY_UP) {
				keyRepeatTimer++;
				if (keyRepeatTimer >= REPEAT_INITIAL_DELAY) {
					if ((keyRepeatTimer - REPEAT_INITIAL_DELAY) % REPEAT_INTERVAL == 0) {
						shouldMoveUp = true;
					}
				}
			}

			if (!(kHeld & (KEY_UP | KEY_DOWN))) {
				keyRepeatTimer = 0;
			}
		} else {
			keyRepeatTimer = 0;
		}

		if (pollMode && (shouldMoveDown || shouldMoveUp)) {
			int answerCount = 0;
			if (selectedIndex >= 0 && selectedIndex < (int)this->messages.size()) {
				answerCount = (int)this->messages[selectedIndex].poll.answers.size();
			}
			if (answerCount > 0) {
				pollAnswerIndex += shouldMoveDown ? 1 : -1;
				pollAnswerIndex = std::clamp(pollAnswerIndex, 0, answerCount - 1);
			}
			shouldMoveDown = false;
			shouldMoveUp = false;
		}

		if (componentMode) {
			if (shouldMoveDown || (kDown & KEY_RIGHT)) {
				moveComponentCursor(1);
			} else if (shouldMoveUp || (kDown & KEY_LEFT)) {
				moveComponentCursor(-1);
			}
			shouldMoveDown = false;
			shouldMoveUp = false;
		}

		if (!isManualScrolling && (shouldMoveDown || shouldMoveUp)) {
			if (shouldMoveDown) {
				bool visible = false;
				if (selectedIndex >= 0 && selectedIndex < (int)messagePositions.size()) {
					float y = messagePositions[selectedIndex];
					float h = messageHeights[selectedIndex];
					visible = (y + h > currentScrollY && y < currentScrollY + 240.0f);
				}

				if (!visible && !messagePositions.empty()) {
					auto it = std::lower_bound(messagePositions.begin(), messagePositions.end(), currentScrollY);
					int snapIdx = std::distance(messagePositions.begin(), it);
					if (snapIdx > 0 && (messagePositions[snapIdx - 1] + messageHeights[snapIdx - 1] > currentScrollY)) {
						snapIdx--;
					}
					if (snapIdx >= (int)this->messages.size()) {
						snapIdx = (int)this->messages.size() - 1;
					}
					selectedIndex = snapIdx;
				} else if (selectedIndex < (int)this->messages.size() - 1) {
					selectedIndex++;
					ensureSelectionVisible();
				}
			} else if (shouldMoveUp) {
				bool visible = false;
				if (selectedIndex >= 0 && selectedIndex < (int)messagePositions.size()) {
					float y = messagePositions[selectedIndex];
					float h = messageHeights[selectedIndex];
					visible = (y + h > currentScrollY && y < currentScrollY + 240.0f);
				}

				if (!visible && !messagePositions.empty()) {
					auto it =
					    std::lower_bound(messagePositions.begin(), messagePositions.end(), currentScrollY + 240.0f);
					int snapIdx = std::distance(messagePositions.begin(), it);
					if (snapIdx > 0) {
						snapIdx--;
					}
					if (snapIdx >= (int)this->messages.size()) {
						snapIdx = (int)this->messages.size() - 1;
					}
					selectedIndex = snapIdx;
				} else if (selectedIndex > 0) {
					selectedIndex--;
					ensureSelectionVisible();
				}
			}
		}

		if (kDown & KEY_A) {
			if (selectedIndex >= 0 && selectedIndex < (int)this->messages.size()) {
				const auto &msg = this->messages[selectedIndex];
				if (isForumView) {
					Discord::DiscordClient::getInstance().setSelectedChannelId(msg.id);
					ScreenManager::getInstance().setScreen(ScreenType::MESSAGES);
					return;
				} else if (pollMode) {
					submitPollVote(pollAnswerIndex);
					return;
				} else if (componentMode) {
					activateControl();
					return;
				} else if (msg.hasPoll && !msg.poll.answers.empty() && !pollEnded(msg.poll)) {
					pollMode = true;
					pollAnswerIndex = 0;
					return;
				} else if (enterComponentMode() || openMessageMedia(msg) || openFirstImageInViewer(msg)) {
					return;
				} else {
					if (!selectedIsEphemeral()) {
						openEmojiPicker(false);
					}
					return;
				}
			}
		}

		if ((kDown & KEY_R) && !isForumView && !messages.empty()) {
			const float maxScroll = std::max(0.0f, totalContentHeight - 240.0f);
			if (viewingOldHistory) {
				jumpToPresent();
				return;
			} else if (currentScrollY < maxScroll - 80.0f) {
				selectedIndex = (int)messages.size() - 1;
				scrollToBottom();
				return;
			}
		}

		if (kDown & KEY_Y) {
			if ((kHeld & KEY_L) && canOpenComposer() && client.canSendMessage(channelId)) {
				openComposer();
				return;
			}
			updateLock.unlock();
			openKeyboard();
			updateLock.lock();
		}

		if ((kDown & KEY_X) && !(kHeld & KEY_SELECT) && !this->messages.empty()) {
			if (selectedIndex >= 0 && selectedIndex < (int)this->messages.size()) {
				showMessageOptions();
			}
		}
	}

	if (showNewMessageIndicator) {
		const float SCREEN_HEIGHT = 240.0f;
		float maxScroll = std::max(0.0f, totalContentHeight - SCREEN_HEIGHT);
		if (currentScrollY >= maxScroll - 5.0f) {
			showNewMessageIndicator = false;
			newMessageCount = 0;
		}
	}

	if (currentScrollY < 40.0f && !isFetchingHistory && hasMoreHistory && !this->messages.empty()) {
		isFetchingHistory = true;
		fetchOlderMessages();
	}

	if (!isLoading && !isForumView && !messages.empty()) {
		const float SCREEN_HEIGHT = 240.0f;
		float maxScroll = std::max(0.0f, totalContentHeight - SCREEN_HEIGHT);
		bool atBottom = (targetScrollY >= maxScroll - 5.0f);
		if (atBottom) {
			checkAndMarkChannelRead();
		}
		wasAtBottom = atBottom;
	}
}

static bool editedFitsOnLastLine(const UI::MarkdownRenderer::Layout &layout, float maxWidth) {
	if (layout.lastLineType == Utils::Markdown::BlockType::CODE_BLOCK) {
		return false;
	}
	float editedWidth = UI::measureText(TR("message.edited"), 0.35f, 0.35f);
	return layout.lastLineEndX + 4.0f + editedWidth <= maxWidth;
}

float MessageScreen::calculateMessageHeight(const Discord::Message &msg, bool showHeader) {
	float topMargin = showHeader ? 4.0f : 0.0f;
	float totalH = 0.0f;
	float maxWidth = 400.0f;

	if (isForumView) {
		return 45.0f;
	}

	if (!msg.showsContent()) {
		totalH = 22.0f;
		if (msg.hasPollResult) {
			totalH += 26.0f;
		}
	} else {
		if (msg.showsReplyPreview() || msg.showsCommandLine()) {
			totalH += 12.0f;
		}

		if (msg.isForwarded) {
			totalH += 15.0f;
		}

		if (showHeader) {
			totalH += 14.0f;
		}

		std::string content = msg.displayContent;
		if (!content.empty()) {
			int emojiCount = 0;
			if (MessageUtils::isEmojiOnly(content, emojiCount) && emojiCount <= 10) {
				float lineHeight = (emojiCount <= 3) ? 34.0f : 26.0f;
				totalH += lineHeight;
			} else {
				auto layout = UI::MarkdownRenderer::get(content, 350.0f, 0.4f);
				totalH += layout->height;

				if (!msg.edited_timestamp.empty() && !editedFitsOnLastLine(*layout, 350.0f)) {
					totalH += 12.0f;
				}
			}
		}

		if (msg.hasPoll) {
			totalH += calculatePollHeight(msg.poll, 400.0f - 42.0f - 10.0f) + 6.0f;
		}

		if (!msg.embeds.empty()) {
			float embedMaxWidth = 400.0f - 42.0f - 10.0f;
			for (const auto &embed : msg.embeds) {
				totalH += calculateEmbedHeight(embed, embedMaxWidth) + 6.0f;
			}
		}

		if (!msg.isComponentsV2()) {
			for (const auto &attach : msg.attachments) {
				totalH += attachmentHeight(attach, maxWidth - 42.0f - 10.0f);
			}
		}

		if (!extractInviteCodeFromContent(msg.content).empty()) {
			totalH += 42.0f;
		}

		totalH += msg.stickers.size() * (STICKER_SIZE + 4.0f);

		if (!msg.blocks.empty()) {
			BlockPass pass{msg};
			totalH += layoutBlocks(msg.blocks, 0.0f, 0.0f, BLOCK_WIDTH, pass) + 4.0f;
		}

		if (msg.isEphemeral()) {
			totalH += EPHEMERAL_NOTE_H;
		}
	}

	if (!msg.reactions.empty()) {
		float textOffsetX = 42.0f;
		float reactionX = textOffsetX;
		float rowHeight = 21.0f;
		float gap = 4.0f;
		float wrapBound = 320.0f;
		float currentReactionsH = rowHeight;

		for (const auto &react : msg.reactions) {
			std::string countStr = std::to_string(react.count);
			float countW = UI::measureText(countStr, 0.4f, 0.4f);
			float emojiW = 18.0f;
			float boxPad = 6.0f;
			float boxW = emojiW + countW + boxPad + 4.0f;

			if (reactionX + boxW > textOffsetX + wrapBound) {
				reactionX = textOffsetX;
				currentReactionsH += rowHeight + gap;
			}
			reactionX += boxW + gap;
		}
		totalH += currentReactionsH + 7.0f;
	}

	if (showHeader && msg.showsContent()) {
		if (totalH < 28.0f) {
			totalH = 28.0f;
		}
	}

	return topMargin + totalH + 3.0f;
}

float MessageScreen::drawForumMessage(const Discord::Message &msg, float y, bool isSelected) {
	float drawY = y + 2.0f;
	float cardH = 40.0f;

	u32 bgColor = isSelected ? ScreenManager::colorBackgroundLight() : ScreenManager::colorBackgroundDark();
	if (isSelected) {
		C2D_DrawRectSolid(0.0f, drawY, 0.5f, 400.0f, cardH, bgColor);
		C2D_DrawRectSolid(0.0f, drawY, 0.5f, 4.0f, cardH, ScreenManager::colorAccent());
		C2D_DrawRectSolid(10.0f, drawY + cardH - 1.0f, 0.5f, 380.0f, 1.0f, C2D_Color32(60, 60, 70, 255));
	}

	std::string icon = "#";
	if (msg.type == 10) {
		icon = "!";
	} else if (msg.type == 12) {
		icon = "@";
	}

	drawText(15.0f, drawY + 10.0f, 0.5f, 0.6f, 0.6f, ScreenManager::colorTextMuted(), icon);

	std::string name = getTruncatedText(msg.content, 400.0f - 40.0f - 15.0f, 0.5f, 0.5f);
	drawText(40.0f, drawY + 8.0f, 0.5f, 0.5f, 0.5f, ScreenManager::colorText(), name);

	return 45.0f;
}

namespace {
bool drawEmojiGlyph(const Discord::Emoji &emoji, float x, float y, float box, float z);
}

float MessageScreen::drawSystemMessage(const Discord::Message &msg, float y, float topMargin, float height,
                                       bool isSelected) {
	float blockHeight = 14.0f;
	float drawY = y + topMargin + ((height - topMargin - blockHeight) / 2.0f);
	if (msg.hasPollResult || !msg.reactions.empty()) {
		drawY = y + topMargin + 4.0f;
	}

	u32 iconColor = ScreenManager::colorSuccess();
	std::string icon = "->";
	std::string text = "";
	std::string authorName = msg.author.global_name.empty() ? msg.author.username : msg.author.global_name;

	u32 nameColor = authorNameColor(msg);

	if (msg.type == 7 || msg.type == 1) {
		std::string targetName = "";
		if (msg.type == 1 && !msg.mentions.empty()) {
			targetName = msg.mentions[0].global_name.empty() ? msg.mentions[0].username : msg.mentions[0].global_name;
		}
		text = (msg.type == 7) ? TR("message.system.joined")
		                       : Core::I18n::format(TR("message.system.recipient_add"), targetName);
		iconColor = C2D_Color32(55, 151, 93, 255);
	} else if (msg.type == 2) {
		std::string targetName = "";
		if (!msg.mentions.empty()) {
			targetName = msg.mentions[0].global_name.empty() ? msg.mentions[0].username : msg.mentions[0].global_name;
		}
		text = Core::I18n::format(TR("message.system.recipient_remove"), targetName);
		iconColor = C2D_Color32(237, 66, 69, 255);
	} else if (msg.type >= 8 && msg.type <= 11) {
		text = TR("message.system.boosted");
		iconColor = C2D_Color32(253, 112, 243, 255);
	} else if (msg.type == 6) {
		iconColor = ScreenManager::colorTextMuted();
		text = TR("message.system.pinned");
	} else if (msg.type == 4) {
		iconColor = ScreenManager::colorTextMuted();
		text = Core::I18n::format(TR("message.system.name_changed"), msg.content);
	} else if (msg.type == 5) {
		iconColor = ScreenManager::colorTextMuted();
		text = TR("message.system.icon_changed");
	} else if (msg.type == 3) {
		iconColor = C2D_Color32(55, 151, 93, 255);
		text = TR("message.system.call");
	} else if (msg.type == 46) {
		iconColor = ScreenManager::colorTextMuted();
		text = Core::I18n::format(TR("message.system.poll_ended"), msg.pollResult.question);
	} else {
		return height;
	}

	if (true) {
		std::string iconPath;
		if (msg.type == 6) {
			iconPath = "romfs:/discord-icons/pin.png";
		} else if (msg.type == 4 || msg.type == 5) {
			iconPath = "romfs:/discord-icons/pencil.png";
		} else if (msg.type == 7 || msg.type == 1) {
			iconPath = "romfs:/discord-icons/arrow-right.png";
		} else if (msg.type == 2) {
			iconPath = "romfs:/discord-icons/arrow-left.png";
		} else if (msg.type >= 8 && msg.type <= 11) {
			iconPath = "romfs:/discord-icons/boostgem.png";
		} else if (msg.type == 3) {
			iconPath = "romfs:/discord-icons/phone.png";
		} else if (msg.type == 46) {
			iconPath = "romfs:/discord-icons/polls.png";
		} else {
			iconPath = "romfs:/discord-icons/chat.png";
		}

		if (authorName.empty()) {
			authorName = "Discord";
		}

		C3D_Tex *tex = ImageManager::getInstance().getLocalImage(iconPath, true);
		if (tex) {
			float iconSize = 14.0f;
			Tex3DS_SubTexture subtex = {(u16)tex->width, (u16)tex->height, 0.0f, 1.0f, 1.0f, 0.0f};
			C2D_Image img = {tex, &subtex};
			C2D_ImageTint tint;
			C2D_PlainImageTint(&tint, iconColor, 1.0f);

			float scaleX = iconSize / tex->width;
			float scaleY = iconSize / tex->height;

			C2D_DrawImageAt(img, 17.0f, drawY, 0.5f, &tint, scaleX, scaleY);
		} else {
			drawText(12.0f, drawY, 0.55f, 0.35f, 0.35f, iconColor, "->");
		}
	}

	const float textOffsetX = 42.0f;
	float currentX = textOffsetX;
	drawRichText(currentX, drawY, 0.5f, 0.42f, 0.42f, nameColor, authorName);
	currentX += UI::measureRichText(authorName, 0.42f, 0.42f);

	if (msg.type == 1 || msg.type == 2) {
		std::string templateStr =
		    TR(msg.type == 1 ? "message.system.recipient_add" : "message.system.recipient_remove");
		std::string targetName = "";
		if (!msg.mentions.empty()) {
			targetName = msg.mentions[0].global_name.empty() ? msg.mentions[0].username : msg.mentions[0].global_name;
		}

		size_t pos = templateStr.find("{0}");
		if (pos != std::string::npos) {
			std::string before = templateStr.substr(0, pos);
			std::string after = templateStr.substr(pos + 3);

			if (!before.empty()) {
				drawRichText(currentX, drawY, 0.5f, 0.42f, 0.42f, ScreenManager::colorTextMuted(), before);
				currentX += UI::measureRichText(before, 0.42f, 0.42f);
			}

			drawRichText(currentX, drawY, 0.5f, 0.42f, 0.42f, nameColor, targetName);
			currentX += UI::measureRichText(targetName, 0.42f, 0.42f);

			if (!after.empty()) {
				drawRichText(currentX, drawY, 0.5f, 0.42f, 0.42f, ScreenManager::colorTextMuted(), after);
			}
		} else {
			drawRichText(currentX, drawY, 0.5f, 0.42f, 0.42f, ScreenManager::colorTextMuted(), text);
		}
	} else {
		drawRichText(currentX, drawY, 0.5f, 0.42f, 0.42f, ScreenManager::colorTextMuted(), text);
	}

	if (msg.hasPollResult) {
		const Discord::PollResult &pr = msg.pollResult;
		float cardX = textOffsetX;
		float cardY = drawY + 16.0f;
		u32 cardColor = isSelected ? ScreenManager::colorBackgroundDark() : ScreenManager::colorBackgroundLight();
		drawRoundedRect(cardX, cardY, 0.44f, 300.0f, 28.0f, 5.0f, cardColor);

		float labelX = cardX + 8.0f;
		int pct = pr.totalVotes > 0 ? (pr.winnerVotes * 100 / pr.totalVotes) : 0;
		if (pr.hasWinner) {
			if ((!pr.winnerEmoji.id.empty() || !pr.winnerEmoji.name.empty()) &&
			    drawEmojiGlyph(pr.winnerEmoji, labelX, cardY + 4.0f, 16.0f, 0.46f)) {
				labelX += 20.0f;
			}
			drawText(labelX, cardY + 3.0f, 0.46f, 0.42f, 0.42f, ScreenManager::colorText(), pr.winnerText);
			std::string sub = TR("poll.winning_answer") + " ・ " + std::to_string(pct) + "%";
			drawText(cardX + 8.0f, cardY + 15.0f, 0.46f, 0.33f, 0.33f, ScreenManager::colorTextMuted(), sub);
		} else if (pr.totalVotes > 0) {
			drawText(labelX, cardY + 3.0f, 0.46f, 0.42f, 0.42f, ScreenManager::colorText(), TR("poll.tie"));
			drawText(cardX + 8.0f, cardY + 15.0f, 0.46f, 0.33f, 0.33f, ScreenManager::colorTextMuted(),
			         std::to_string(pct) + "%");
		} else {
			drawText(labelX, cardY + 8.0f, 0.46f, 0.4f, 0.4f, ScreenManager::colorTextMuted(), TR("poll.no_winner"));
		}
	}

	return height;
}

float MessageScreen::drawReplyPreview(const Discord::Message &msg, float x, float y) {
	if (!msg.showsReplyPreview()) {
		return y;
	}

	std::string author =
	    !msg.referencedAuthorNickname.empty() ? msg.referencedAuthorNickname : msg.referencedAuthorName;
	std::string colon = ": ";

	float prefixW = 12.0f;
	float authorW = UI::measureRichText(author, 0.35f, 0.35f);
	float colonW = UI::measureRichText(colon, 0.35f, 0.35f);

	float maxWidthRef = 310.0f - x - (prefixW + authorW + colonW);

	std::string cleanedContent = Utils::Markdown::stripFormatting(msg.referencedContent);
	std::replace(cleanedContent.begin(), cleanedContent.end(), '\n', ' ');
	std::replace(cleanedContent.begin(), cleanedContent.end(), '\r', ' ');

	auto lines = MessageUtils::wrapText(cleanedContent, maxWidthRef, 0.35f);
	std::string replyContent = "";
	if (!lines.empty()) {
		replyContent = lines[0];
		if (lines.size() > 1) {
			replyContent += "...";
		}
	}

	float curX = x;

	drawReplyArrow(curX, y);
	curX += prefixW;

	u32 authorColor = ScreenManager::colorTextMuted();
	if (msg.referencedAuthorColor != 0) {
		authorColor = C2D_Color32((msg.referencedAuthorColor >> 16) & 0xFF, (msg.referencedAuthorColor >> 8) & 0xFF,
		                          msg.referencedAuthorColor & 0xFF, 255);
	}

	drawRichText(curX, y, 0.5f, 0.35f, 0.35f, authorColor, author);
	curX += authorW;
	drawRichText(curX, y, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(), colon);
	curX += colonW;

	drawRichText(curX, y, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(), replyContent);
	return y + 12.0f;
}

float MessageScreen::drawCommandLine(const Discord::Message &msg, float x, float y) {
	if (!msg.showsCommandLine()) {
		return y;
	}

	const float prefixW = 12.0f;
	const std::string text = Core::I18n::format(TR("message.used_command"), msg.interactionUser, msg.interactionName);
	drawReplyArrow(x, y);
	drawRichText(x + prefixW, y, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(),
	             getTruncatedRichText(text, 310.0f - x - prefixW, 0.35f, 0.35f));
	return y + 12.0f;
}

float MessageScreen::drawForwardHeader(const Discord::Message &msg, float x, float y) {
	if (!msg.isForwarded) {
		return y;
	}

	std::string iconPath = "romfs:/discord-icons/arrow-angle-right-up.png";
	C3D_Tex *icon = UI::ImageManager::getInstance().getLocalImage(iconPath, true);
	if (icon) {
		float iconSize = 10.0f;
		Tex3DS_SubTexture subtex = {(u16)icon->width, (u16)icon->height, 0.0f, 1.0f, 1.0f, 0.0f};
		C2D_Image img = {icon, &subtex};

		C2D_ImageTint tint;
		C2D_PlainImageTint(&tint, ScreenManager::colorTextMuted(), 1.0f);

		C2D_DrawImageAt(img, x + 2.0f, y + 2.0f, 0.5f, &tint, iconSize / icon->width, iconSize / icon->height);

		drawText(x + iconSize + 6.0f, y, 0.5f, 0.38f, 0.38f, ScreenManager::colorTextMuted(), TR("message.forwarded"));
	} else {
		drawText(x + 2.0f, y, 0.5f, 0.38f, 0.38f, ScreenManager::colorTextMuted(), "-> " + TR("message.forwarded"));
	}

	return y + 15.0f;
}

u32 MessageScreen::authorNameColor(const Discord::Message &msg) {
	Discord::DiscordClient &client = Discord::DiscordClient::getInstance();

	int roleColor = 0;
	if (!msg.member.role_ids.empty()) {
		roleColor = client.getRoleColor(guildId, msg.member);
	}

	if (roleColor == 0) {
		roleColor = client.getRoleColor(guildId, msg.author.id);
		if (roleColor == 0 && !guildId.empty()) {
			Discord::Member cached = client.getMember(guildId, msg.author.id);
			if (cached.user_id.empty()) {
				uint64_t now = osGetTime();
				auto it = failedMemberFetches.find(msg.author.id);
				bool onCooldown = (it != failedMemberFetches.end() && now < it->second);

				if (!onCooldown && pendingMemberFetches.find(msg.author.id) == pendingMemberFetches.end()) {
					pendingMemberFetches.insert(msg.author.id);
					queuedMemberFetches.push_back(msg.author.id);
				}
			}
		}
	}

	if (roleColor == 0) {
		return ScreenManager::colorText();
	}
	return C2D_Color32((roleColor >> 16) & 0xFF, (roleColor >> 8) & 0xFF, roleColor & 0xFF, 255);
}

float MessageScreen::drawAuthorHeader(const Discord::Message &msg, float x, float y, bool showHeader,
                                      const MessageRenderCache *renderCache) {
	if (!showHeader) {
		return y;
	}

	Discord::DiscordClient &client = Discord::DiscordClient::getInstance();

	std::string displayName;
	if (!msg.member.nickname.empty()) {
		displayName = msg.member.nickname;
	} else {
		displayName = client.getMemberDisplayName(guildId, msg.author.id, msg.author);
	}

	u32 nameColor = authorNameColor(msg);

	float avatarX = 10.0f;
	float avatarSize = 28.0f;

	UI::ImageManager::ImageInfo animAvatar =
	    Discord::AvatarCache::getInstance().getAnimatedAvatar(msg.author.id, msg.author.avatar);
	C3D_Tex *avatarTex =
	    animAvatar.tex ? nullptr
	                   : Discord::AvatarCache::getInstance().getAvatar(msg.author.id, msg.author.avatar,
	                                                                   msg.author.discriminator);
	if (animAvatar.tex && animAvatar.originalW > 0 && animAvatar.originalH > 0) {
		Tex3DS_SubTexture subtex = {(u16)animAvatar.originalW, (u16)animAvatar.originalH, 0.0f, 1.0f,
		                            (float)animAvatar.originalW / animAvatar.tex->width,
		                            1.0f - (float)animAvatar.originalH / animAvatar.tex->height};
		C2D_Image img = {animAvatar.tex, &subtex};
		C2D_DrawImageAt(img, avatarX, y, 0.5f, nullptr, avatarSize / animAvatar.originalW,
		                avatarSize / animAvatar.originalH);
		markDrawnIfVisible(animAvatar, y, avatarSize);
	} else if (avatarTex) {
		Tex3DS_SubTexture subtex = {(u16)avatarTex->width, (u16)avatarTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
		C2D_Image img = {avatarTex, &subtex};
		C2D_DrawImageAt(img, avatarX, y, 0.5f, nullptr, avatarSize / avatarTex->width, avatarSize / avatarTex->height);
	} else {
		Discord::AvatarCache::getInstance().prefetchAvatar(msg.author.id, msg.author.avatar, msg.author.discriminator);

		C2D_DrawRectSolid(avatarX, y, 0.5f, avatarSize, avatarSize, C2D_Color32(80, 80, 100, 255));
		std::string initial = Utils::Utf8::getFirstChar(displayName.empty() ? "?" : displayName);
		drawText(avatarX + 10, y + 8, 0.6f, 0.45f, 0.45f, C2D_Color32(255, 255, 255, 255), initial);
	}

	drawRichText(x, y - 2.0f, 0.5f, 0.45f, 0.45f, nameColor, displayName);
	float nameWidth = UI::measureRichText(displayName, 0.45f, 0.45f);
	float timeX = x + nameWidth + 8.0f;
	std::string time = renderCache ? renderCache->headerTimestamp : MessageUtils::formatTimestamp(msg.timestamp);

	drawText(timeX, y, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(), time);
	return y + 14.0f;
}

float MessageScreen::drawMessageContent(const Discord::Message &msg, float x, float y,
                                        const MessageRenderCache *renderCache) {
	std::string content = msg.displayContent;
	if (content.empty()) {
		return y;
	}

	int emojiCount = 0;
	float newY = y;
	float lastLineEndX = -1.0f;
	float lastLineHeight = 12.0f;
	bool appendEdited = false;

	bool isEmojiOnly = renderCache ? renderCache->isEmojiOnly : MessageUtils::isEmojiOnly(content, emojiCount);
	if (renderCache) {
		emojiCount = renderCache->emojiCount;
	}

	if (isEmojiOnly && emojiCount <= 10) {
		float jumboScale = (emojiCount <= 3) ? 1.15f : 0.85f;
		float lineHeight = (emojiCount <= 3) ? 34.0f : 26.0f;
		drawRichText(x, newY, 0.5f, jumboScale, jumboScale, ScreenManager::colorText(), content);
		newY += lineHeight;
	} else if (!content.empty()) {
		UI::MarkdownRenderer::LayoutRef layoutRef = (renderCache && renderCache->contentLayout)
		                                                ? renderCache->contentLayout
		                                                : UI::MarkdownRenderer::get(content, 350.0f, 0.4f);
		const auto &layout = *layoutRef;
		bool reveal = revealedSpoilers.count(msg.id) > 0;
		UI::MarkdownRenderer::draw(layout, x, newY, 0.5f, ScreenManager::colorText(), (size_t)-1, reveal);
		newY += layout.height;
		lastLineEndX = layout.lastLineEndX;
		lastLineHeight = layout.lastLineHeight;
		appendEdited = editedFitsOnLastLine(layout, 350.0f);
	}

	if (!msg.edited_timestamp.empty()) {
		std::string editedText = TR("message.edited");
		float editedScale = 0.35f;
		float padding = 4.0f;

		if (appendEdited) {
			drawText(x + lastLineEndX + padding, newY - lastLineHeight + 2.0f, 0.5f, editedScale, editedScale,
			         ScreenManager::colorTextMuted(), editedText);
		} else {
			drawText(x, newY, 0.5f, editedScale, editedScale, ScreenManager::colorTextMuted(), editedText);
			newY += 12.0f;
		}
	}
	return newY;
}

float MessageScreen::drawAttachments(const Discord::Message &msg, float x, float y, float maxWidth) {
	if (msg.isComponentsV2()) {
		return y;
	}

	const bool revealed = revealedSpoilers.count(msg.id) > 0;
	float newY = y;
	for (const auto &attach : msg.attachments) {
		newY = drawAttachment(attach, x, newY, maxWidth, revealed);
	}
	return newY;
}

float MessageScreen::drawAttachment(const Discord::Attachment &attach, float x, float y, float maxWidth,
                                    bool revealed) {
	const bool hidden = attach.spoiler && !revealed;

	if (!isImageAttachment(attach)) {
		if (!hidden && (attach.durationSecs > 0.0 || !attach.waveform.empty())) {
			return drawVoiceMessageCard(attach, x, y, maxWidth);
		}
		const std::string name = hidden ? TR("message.spoiler") : attach.filename;
		const bool canPlay = !hidden && Config::getInstance().isMediaPlaybackEnabled() && playableAttachment(attach);
		if (canPlay && !attach.spoiler) {
			drawRoundedRect(x, y, 0.5f, std::min(maxWidth, 290.0f), 22, 5, ScreenManager::colorEmbedMedia());
			drawRichText(x + 6, y + 4, 0.51f, 0.4f, 0.4f, ScreenManager::colorText(),
			             getTruncatedRichText("\uE000: " + TR("playback.play") + "  " + name,
			                                  std::min(maxWidth, 290.0f) - 12, 0.4f, 0.4f));
			return y + 26.0f;
		}
		const auto label = canPlay ? Core::I18n::format(TR("playback.attachment"), name)
		                           : Core::I18n::format(TR("message.file"), name);
		drawText(x, y, 0.5f, 0.35f, 0.35f, canPlay ? ScreenManager::colorLink() : ScreenManager::colorTextMuted(),
		         getTruncatedRichText(label, maxWidth, 0.35f, 0.35f));
		return y + 12.0f;
	}

	const auto info = ImageManager::getInstance().getImageInfo(attachmentUrl(attach));
	float drawW = 0.0f;
	float drawH = 0.0f;
	fitAttachment(attach, info, maxWidth, drawW, drawH);

	if (y + drawH >= -30.0f && y <= 240.0f + 10.0f) {
		drawAttachmentImage(attach, info, x, y, drawW, drawH, hidden);
	}
	return y + drawH + 4.0f;
}

float MessageScreen::drawStickers(const Discord::Message &msg, float x, float y, float maxWidth) {
	if (msg.stickers.empty()) {
		return y;
	}

	float newY = y;
	for (const auto &sticker : msg.stickers) {
		const float stickerSize = STICKER_SIZE;
		UI::ImageManager::ImageInfo info = UI::ImageManager::getInstance().getImageInfo(sticker.cdnUrl());
		if (info.tex) {
			float uMax = (float)info.originalW / info.tex->width;
			float vMax = (float)info.originalH / info.tex->height;
			Tex3DS_SubTexture subtex = {(u16)info.originalW, (u16)info.originalH, 0.0f, 1.0f, uMax, 1.0f - vMax};
			const C2D_Image img = {info.tex, &subtex};
			C2D_DrawImageAt(img, x, newY, 0.5f, nullptr, stickerSize / info.originalW, stickerSize / info.originalH);
			markDrawnIfVisible(info, newY, stickerSize);
			newY += stickerSize + 4.0f;
		} else if (info.failed) {
			u32 stickerBg = (Config::getInstance().getThemeType() == 1) ? C2D_Color32(255, 235, 235, 255)
			                                                            : C2D_Color32(60, 40, 40, 255);
			C2D_DrawRectSolid(x, newY, 0.5f, stickerSize, stickerSize, stickerBg);
			drawText(x + 5, newY + (stickerSize / 2) - 6, 0.55f, 0.3f, 0.3f, ScreenManager::colorError(),
			         TR("message.sticker_failed"));
			newY += stickerSize + 4.0f;
		} else {
			prefetchSticker(sticker, Network::RequestPriority::INTERACTIVE);
			u32 stickerBg = ScreenManager::colorBackgroundDark();
			C2D_DrawRectSolid(x, newY, 0.5f, stickerSize, stickerSize, stickerBg);
			drawText(x + 5, newY + (stickerSize / 2) - 6, 0.55f, 0.3f, 0.3f, ScreenManager::colorTextMuted(),
			         TR("common.loading"));
			newY += stickerSize + 4.0f;
		}
	}
	return newY;
}

namespace {
constexpr float POLL_PAD = 8.0f;
constexpr float POLL_ROW_H = 24.0f;
constexpr float POLL_ROW_GAP = 4.0f;
constexpr float POLL_LINE_H = 14.0f;

bool drawEmojiGlyph(const Discord::Emoji &emoji, float x, float y, float box, float z) {
	UI::EmojiManager &mgr = UI::EmojiManager::getInstance();
	EmojiManager::EmojiInfo info;
	if (emoji.id.empty()) {
		if (emoji.hex.empty()) {
			const_cast<Discord::Emoji &>(emoji).hex = Utils::Utf8::utf8ToHex(emoji.name);
		}
		info = mgr.getTwemojiInfo(emoji.hex);
	} else {
		info = mgr.getEmojiInfo(emoji.id, emoji.animated);
	}

	if (info.tex) {
		float uMax = (float)info.originalW / info.tex->width;
		float vMax = (float)info.originalH / info.tex->height;
		Tex3DS_SubTexture subtex = {(u16)info.originalW, (u16)info.originalH, 0.0f, 1.0f, uMax, 1.0f - vMax};
		float scale = std::min(box / info.originalW, box / info.originalH);
		float dx = x + (box - info.originalW * scale) / 2.0f;
		float dy = y + (box - info.originalH * scale) / 2.0f;
		C2D_DrawImageAt({info.tex, &subtex}, dx, dy, z, nullptr, scale, scale);
		UI::ImageManager::getInstance().markDrawn(info.animation);
		return true;
	}

	if (!emoji.id.empty()) {
		mgr.prefetchEmoji(emoji.id, emoji.animated);
	}
	return false;
}

bool pollEnded(const Discord::Poll &poll) {
	return !poll.expiry.empty() &&
	       difftime(UI::MessageUtils::parseISO8601(poll.expiry), UI::MessageUtils::getUtcNow()) <= 0;
}

std::string pollTimeLeft(const Discord::Poll &poll) {
	if (poll.expiry.empty()) {
		return "";
	}
	double remaining = difftime(UI::MessageUtils::parseISO8601(poll.expiry), UI::MessageUtils::getUtcNow());
	if (remaining <= 0) {
		return TR("poll.closed");
	}
	if (remaining < 3600) {
		return Core::I18n::getInstance().format(TR("poll.minutes_left"), std::to_string((int)(remaining / 60) + 1));
	}
	if (remaining < 86400 * 2) {
		return Core::I18n::getInstance().format(TR("poll.hours_left"), std::to_string((int)(remaining / 3600)));
	}
	return Core::I18n::getInstance().format(TR("poll.days_left"), std::to_string((int)(remaining / 86400)));
}
} // namespace

float MessageScreen::calculatePollHeight(const Discord::Poll &poll, float maxWidth) {
	float innerWidth = maxWidth - POLL_PAD * 2.0f;
	float h = POLL_PAD;
	h += UI::MessageUtils::wrapText(poll.question, innerWidth, 0.45f).size() * POLL_LINE_H;
	h += POLL_LINE_H;
	h += poll.answers.size() * (POLL_ROW_H + POLL_ROW_GAP);
	h += POLL_LINE_H + 3.0f;
	return h;
}

float MessageScreen::drawPoll(const Discord::Message &msg, float x, float y, float maxWidth, bool isSelected,
                              const MessageRenderCache *renderCache) {
	const Discord::Poll &poll = msg.poll;
	bool cached = renderCache && renderCache->pollHeight > 0.0f;
	float height = cached ? renderCache->pollHeight : calculatePollHeight(poll, maxWidth);
	float innerWidth = maxWidth - POLL_PAD * 2.0f;

	u32 cardColor = isSelected ? ScreenManager::colorBackgroundDark() : ScreenManager::colorBackgroundLight();
	u32 rowColor = isSelected ? ScreenManager::colorBackgroundLight() : ScreenManager::colorBackgroundDark();

	drawRoundedRect(x, y, 0.44f, maxWidth, height, 6.0f, cardColor);

	float textY = y + POLL_PAD;
	std::vector<std::string> wrappedFallback;
	if (!cached) {
		wrappedFallback = UI::MessageUtils::wrapText(poll.question, innerWidth, 0.45f);
	}
	const std::vector<std::string> &questionLines = cached ? renderCache->pollQuestionLines : wrappedFallback;
	for (const auto &line : questionLines) {
		drawText(x + POLL_PAD, textY, 0.45f, 0.45f, 0.45f, ScreenManager::colorText(), line);
		textY += POLL_LINE_H;
	}

	drawText(x + POLL_PAD, textY, 0.45f, 0.35f, 0.35f, ScreenManager::colorTextMuted(),
	         TR(poll.allowMultiselect ? "poll.select_multiple" : "poll.select_one"));
	textY += POLL_LINE_H;

	int totalVotes = 0;
	for (const auto &answer : poll.answers) {
		totalVotes += answer.count;
	}

	bool voted = false;
	for (const auto &answer : poll.answers) {
		if (answer.meVoted) {
			voted = true;
			break;
		}
	}
	bool showResults = voted || poll.finalized;

	bool active = pollMode && isSelected;

	for (size_t i = 0; i < poll.answers.size(); i++) {
		const Discord::PollAnswer &answer = poll.answers[i];
		bool highlighted = active && (int)i == pollAnswerIndex;

		if (highlighted) {
			drawRoundedRect(x + POLL_PAD - 2.0f, textY - 2.0f, 0.45f, innerWidth + 4.0f, POLL_ROW_H + 4.0f, 5.0f,
			                ScreenManager::colorAccent());
		}

		drawRoundedRect(x + POLL_PAD, textY, 0.451f, innerWidth, POLL_ROW_H, 4.0f, rowColor);

		if (showResults && totalVotes > 0) {
			float ratio = (float)answer.count / totalVotes;
			if (ratio > 0.0f) {
				drawRoundedRect(x + POLL_PAD, textY, 0.46f, std::max(8.0f, innerWidth * ratio), POLL_ROW_H, 4.0f,
				                answer.meVoted ? ScreenManager::colorAccent() : ScreenManager::colorSelection());
			}
		}

		float labelX = x + POLL_PAD + 6.0f;
		if (!answer.emoji.name.empty() || !answer.emoji.id.empty()) {
			drawEmojiGlyph(answer.emoji, labelX, textY + 4.0f, 16.0f, 0.48f);
			labelX += 20.0f;
		}

		std::string countStr = showResults ? std::to_string(answer.count) : "";
		float countW = countStr.empty() ? 0.0f : UI::measureText(countStr, 0.4f, 0.4f);
		float labelMax = x + POLL_PAD + innerWidth - countW - 10.0f - labelX;
		auto lines = UI::MessageUtils::wrapText(answer.text, labelMax, 0.4f);
		drawText(labelX, textY + 6.0f, 0.48f, 0.4f, 0.4f, ScreenManager::colorText(),
		         lines.empty() ? answer.text : lines.front());

		if (!countStr.empty()) {
			drawText(x + POLL_PAD + innerWidth - countW - 6.0f, textY + 6.0f, 0.48f, 0.4f, 0.4f,
			         answer.meVoted ? ScreenManager::colorText() : ScreenManager::colorTextMuted(), countStr);
		}

		textY += POLL_ROW_H + POLL_ROW_GAP;
	}

	std::string footer = std::to_string(totalVotes) + TR("poll.votes");
	std::string timeLeft = pollTimeLeft(poll);
	if (!timeLeft.empty()) {
		footer += "  ・  " + timeLeft;
	}
	drawText(x + POLL_PAD, textY, 0.45f, 0.35f, 0.35f, ScreenManager::colorTextMuted(), footer);

	return y + height;
}

void MessageScreen::submitPollVote(int answerIndex) {
	if (selectedIndex < 0 || selectedIndex >= (int)messages.size()) {
		return;
	}

	Discord::Message &msg = messages[selectedIndex];
	if (!msg.hasPoll || answerIndex < 0 || answerIndex >= (int)msg.poll.answers.size()) {
		return;
	}
	if (pollEnded(msg.poll)) {
		return;
	}

	Discord::PollAnswer &target = msg.poll.answers[answerIndex];
	bool select = !target.meVoted;

	if (!msg.poll.allowMultiselect) {
		for (auto &answer : msg.poll.answers) {
			if (answer.meVoted && &answer != &target) {
				answer.meVoted = false;
				answer.count = std::max(0, answer.count - 1);
			}
		}
	}
	target.meVoted = select;
	target.count = std::max(0, target.count + (select ? 1 : -1));

	std::vector<int> answerIds;
	for (const auto &answer : msg.poll.answers) {
		if (answer.meVoted) {
			answerIds.push_back(answer.id);
		}
	}

	Discord::DiscordClient::getInstance().votePoll(channelId, msg.id, answerIds);
	rebuildLayoutCache();
}

void MessageScreen::drawControl(const Discord::MessageControl &control, float x, float y, float width,
                                const BlockPass &pass) {
	const bool hidden = control.hidden && !pass.revealed;
	const bool pending =
	    interactionPending && pass.control == interactionControl && pass.msg.id == interactionMessageId;
	const float height = control.isButton() ? BUTTON_H : SELECT_H;

	if (componentMode && pass.selected && pass.control == componentIndex) {
		drawRoundedRect(x - 2.0f, y - 2.0f, 0.45f, width + 4.0f, height + 4.0f, 6.0f, ScreenManager::colorText());
		componentCursorTop = y + currentScrollY;
		componentCursorHeight = height;
	}

	if (hidden || control.isButton()) {
		const u32 fill = hidden ? COLOR_NEUTRAL : buttonColor(control);
		drawRoundedRect(x, y, 0.46f, width, height, 4.0f, (control.disabled || pending) ? dimmed(fill) : fill);
	} else {
		const u32 fill = ScreenManager::colorBackgroundDark();
		drawRoundedRect(x, y, 0.455f, width, height, 4.0f, COLOR_NEUTRAL);
		drawRoundedRect(x + 1.0f, y + 1.0f, 0.46f, width - 2.0f, height - 2.0f, 3.0f,
		                (control.disabled || pending) ? dimmed(fill) : fill);
	}
	if (hidden) {
		return;
	}

	if (!control.isButton()) {
		const bool chosen = !control.chosenLabel.empty();
		std::string text = control.chosenLabel;
		if (!chosen) {
			text = control.label.empty() ? TR("message.select_placeholder") : control.label;
		}
		drawRichText(x + 6.0f, y + 6.0f, 0.48f, BUTTON_SCALE, BUTTON_SCALE,
		             chosen ? ScreenManager::colorText() : ScreenManager::colorTextMuted(),
		             getTruncatedRichText(text, width - 24.0f, BUTTON_SCALE, BUTTON_SCALE));
		drawText(x + width - 14.0f, y + 7.0f, 0.48f, 0.3f, 0.3f, ScreenManager::colorTextMuted(), "▼");
		return;
	}

	const u32 textColor =
	    (control.disabled || pending) ? dimmed(ScreenManager::colorWhite()) : ScreenManager::colorWhite();

	float labelX = x + BUTTON_PAD;
	float labelEnd = x + width - BUTTON_PAD;
	if (hasEmoji(control.emoji)) {
		drawEmojiGlyph(control.emoji, labelX, y + 3.0f, BUTTON_EMOJI, 0.48f);
		labelX += BUTTON_EMOJI + 3.0f;
	}
	if (control.style == Discord::ButtonStyle::LINK) {
		labelEnd -= BUTTON_LINK_ICON;
		C3D_Tex *icon =
		    UI::ImageManager::getInstance().getLocalImage("romfs:/discord-icons/arrow-angle-right-up.png", true);
		if (icon) {
			const float iconSize = 8.0f;
			Tex3DS_SubTexture subtex = {(u16)icon->width, (u16)icon->height, 0.0f, 1.0f, 1.0f, 0.0f};
			C2D_Image img = {icon, &subtex};
			C2D_ImageTint tint;
			C2D_PlainImageTint(&tint, textColor, 1.0f);
			C2D_DrawImageAt(img, labelEnd + 4.0f, y + 6.0f, 0.48f, &tint, iconSize / icon->width,
			                iconSize / icon->height);
		}
	}
	const std::string label = buttonLabel(control);
	if (!label.empty()) {
		// The button was sized to this label, so rounding alone must not cut it short.
		drawRichText(labelX, y + 5.0f, 0.48f, BUTTON_SCALE, BUTTON_SCALE, textColor,
		             getTruncatedRichText(label, labelEnd - labelX + 1.0f, BUTTON_SCALE, BUTTON_SCALE));
	}
}

float MessageScreen::layoutBlocks(const std::vector<Discord::MessageBlock> &blocks, float x, float y, float width,
                                  BlockPass &pass) {
	using Kind = Discord::MessageBlock::Kind;

	for (size_t b = 0; b < blocks.size(); b++) {
		const Discord::MessageBlock &block = blocks[b];
		if (b > 0 && block.kind != Kind::SEPARATOR && blocks[b - 1].kind != Kind::SEPARATOR) {
			y += BLOCK_GAP;
		}

		if (block.kind == Kind::TEXT) {
			const bool hasThumbnail = block.thumbnail >= 0;
			const bool hasButton = !block.controls.empty();
			float accessoryW = 0.0f;
			if (hasThumbnail) {
				accessoryW = THUMBNAIL_SIZE;
			} else if (hasButton) {
				accessoryW = buttonWidth(block.controls[0], width / 2.0f);
			}
			const float textW = (hasThumbnail || hasButton) ? width - accessoryW - ACCESSORY_GAP : width;

			UI::MarkdownRenderer::LayoutRef layout;
			if (pass.cache && pass.text < pass.cache->blockLayouts.size()) {
				layout = pass.cache->blockLayouts[pass.text];
			} else {
				layout = UI::MarkdownRenderer::get(block.text, textW, 0.4f);
				if (pass.layouts) {
					pass.layouts->push_back(layout);
				}
			}
			pass.text++;

			float height = layout->height;
			if (pass.draw) {
				UI::MarkdownRenderer::draw(*layout, x, y, 0.5f, ScreenManager::colorText(), (size_t)-1, pass.revealed);
			}
			if (hasThumbnail) {
				const Discord::Attachment &thumbnail = pass.msg.attachments[block.thumbnail];
				if (pass.draw) {
					drawThumbnail(thumbnail, x + width - accessoryW, y, thumbnail.spoiler && !pass.revealed);
				}
				height = std::max(height, THUMBNAIL_SIZE);
			} else if (hasButton) {
				if (pass.draw) {
					drawControl(block.controls[0], x + width - accessoryW, y, accessoryW, pass);
				}
				pass.control++;
				height = std::max(height, BUTTON_H);
			}
			y += height;
		} else if (block.kind == Kind::MEDIA) {
			for (int index : block.attachments) {
				const Discord::Attachment &attach = pass.msg.attachments[index];
				y = pass.draw ? drawAttachment(attach, x, y, width, pass.revealed)
				              : y + attachmentHeight(attach, width);
			}
		} else if (block.kind == Kind::SEPARATOR) {
			float gap = block.largeSpacing ? 16.0f : 8.0f;
			if (!block.divider) {
				gap *= 2.0f;
			}
			if (pass.draw && block.divider) {
				C2D_DrawRectSolid(x, y + (gap / 2.0f) - 0.5f, 0.46f, width, 1.0f, ScreenManager::colorSeparator());
			}
			y += gap;
		} else if (block.kind == Kind::CONTROLS) {
			float rowX = x;
			for (const auto &control : block.controls) {
				if (control.isButton()) {
					const float buttonW = buttonWidth(control, width);
					if (rowX > x && rowX + buttonW > x + width) {
						rowX = x;
						y += BUTTON_H + BUTTON_GAP;
					}
					if (pass.draw) {
						drawControl(control, rowX, y, buttonW, pass);
					}
					rowX += buttonW + BUTTON_GAP;
				} else {
					if (pass.draw) {
						drawControl(control, x, y, std::min(width, SELECT_MAX_W), pass);
					}
					y += SELECT_H;
				}
				pass.control++;
			}
			if (rowX > x) {
				y += BUTTON_H;
			}
		} else if (block.kind == Kind::CONTAINER) {
			const float barW = block.accentColor >= 0 ? CONTAINER_BAR : 0.0f;
			const float innerX = x + barW + CONTAINER_PAD;
			const float innerW = width - barW - CONTAINER_PAD * 2.0f;

			float innerH = 0.0f;
			if (pass.draw) {
				BlockPass measure = pass;
				measure.draw = false;
				innerH = layoutBlocks(block.children, 0.0f, 0.0f, innerW, measure);

				const float boxH = innerH + CONTAINER_PAD * 2.0f;
				C2D_DrawRectSolid(x, y, 0.4f, width, boxH, ScreenManager::colorEmbed());
				if (block.accentColor >= 0) {
					const int color = block.accentColor;
					C2D_DrawRectSolid(x, y, 0.45f, CONTAINER_BAR, boxH,
					                  C2D_Color32((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF, 255));
				}
				layoutBlocks(block.children, innerX, y + CONTAINER_PAD, innerW, pass);
			} else {
				innerH = layoutBlocks(block.children, 0.0f, 0.0f, innerW, pass);
			}
			y += innerH + CONTAINER_PAD * 2.0f;
		}
	}
	return y;
}

std::vector<Discord::MessageControl *> MessageScreen::selectedControls() {
	std::vector<Discord::MessageControl *> controls;
	if (selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
		collectControls(messages[selectedIndex].blocks, controls);
	}
	return controls;
}

bool MessageScreen::canUseControl(const Discord::MessageControl &control) const {
	return control.canActivate() && (!control.hidden || revealedSpoilers.count(messages[selectedIndex].id) > 0);
}

bool MessageScreen::enterComponentMode() {
	const auto controls = selectedControls();
	for (size_t i = 0; i < controls.size(); i++) {
		if (canUseControl(*controls[i])) {
			componentMode = true;
			componentIndex = (int)i;
			componentCursorHeight = 0.0f;
			return true;
		}
	}
	return false;
}

void MessageScreen::moveComponentCursor(int step) {
	const auto controls = selectedControls();
	for (int i = componentIndex + step; i >= 0 && i < (int)controls.size(); i += step) {
		if (canUseControl(*controls[i])) {
			componentIndex = i;
			componentCursorHeight = 0.0f;
			return;
		}
	}
}

void MessageScreen::activateControl() {
	const auto controls = selectedControls();
	if (interactionPending || componentIndex >= (int)controls.size()) {
		return;
	}

	Discord::MessageControl &control = *controls[componentIndex];
	if (!control.url.empty()) {
		linkPopupUrl = control.url;
	} else if (control.isButton()) {
		sendInteraction(control, {}, "");
	} else {
		openSelectPicker(control);
	}
}

void MessageScreen::sendInteraction(Discord::MessageControl &control, const std::vector<std::string> &values,
                                    const std::string &label) {
	interactionPending = true;
	interactionSentAt = osGetTime();
	interactionNonce = std::to_string(interactionSentAt);
	interactionMessageId = messages[selectedIndex].id;
	interactionCustomId = control.customId;
	interactionControl = componentIndex;

	if (!control.isButton()) {
		revertChosen = control.chosen;
		revertChosenLabel = control.chosenLabel;
		control.chosen = values;
		control.chosenLabel = label;
	}

	Discord::DiscordClient::getInstance().sendComponentInteraction(
	    messages[selectedIndex], control, values, interactionNonce,
	    [this, token = aliveToken, nonce = interactionNonce](bool success) {
		    if (!success && *token) {
			    onInteractionResult(nonce, Discord::InteractionResult::FAILURE);
		    }
	    });
}

void MessageScreen::onInteractionResult(const std::string &nonce, Discord::InteractionResult result) {
	std::lock_guard<std::recursive_mutex> lock(messageMutex);
	if (nonce.empty() || nonce != interactionNonce) {
		return;
	}

	if (result == Discord::InteractionResult::MODAL) {
		interactionToast = "message.interaction_modal";
	} else if (result == Discord::InteractionResult::FAILURE && interactionPending) {
		interactionToast = "message.interaction_failed";
		for (auto &msg : messages) {
			if (msg.id != interactionMessageId) {
				continue;
			}
			std::vector<Discord::MessageControl *> controls;
			collectControls(msg.blocks, controls);
			if (interactionControl < (int)controls.size() &&
			    controls[interactionControl]->customId == interactionCustomId &&
			    !controls[interactionControl]->isButton()) {
				controls[interactionControl]->chosen = revertChosen;
				controls[interactionControl]->chosenLabel = revertChosenLabel;
			}
			break;
		}
	}

	interactionPending = false;
	Utils::requestRedraw();
}

std::vector<Discord::SelectOption> MessageScreen::selectTargets(const Discord::MessageControl &control) {
	namespace Type = Discord::ComponentType;

	std::vector<Discord::SelectOption> options;
	const auto add = [&options](const std::string &label, const std::string &value) {
		if (!label.empty()) {
			Discord::SelectOption option;
			option.label = label;
			option.value = value;
			options.push_back(std::move(option));
		}
	};

	Discord::DiscordClient &client = Discord::DiscordClient::getInstance();
	const Discord::Guild *guild = client.getGuildPtr(guildId);
	const bool users = control.type == Type::USER_SELECT || control.type == Type::MENTIONABLE_SELECT;
	const bool roles = control.type == Type::ROLE_SELECT || control.type == Type::MENTIONABLE_SELECT;

	if (users && guild) {
		for (const auto &member : guild->members) {
			if (!member.nickname.empty()) {
				add(member.nickname, member.user_id);
			} else {
				add(member.globalName.empty() ? member.username : member.globalName, member.user_id);
			}
		}
	} else if (users) {
		const Discord::User self = client.getCurrentUser();
		add(self.global_name.empty() ? self.username : self.global_name, self.id);
		for (const auto &user : client.getChannel(channelId).recipients) {
			add(user.global_name.empty() ? user.username : user.global_name, user.id);
		}
	}

	if (roles && guild) {
		for (const auto &role : guild->roles) {
			if (role.id != guild->id) {
				add("@" + role.name, role.id);
			}
		}
	}

	if (control.type == Type::CHANNEL_SELECT && guild) {
		for (const auto &channel : guild->channels) {
			const auto &types = control.channelTypes;
			if (channel.viewable &&
			    (types.empty() || std::find(types.begin(), types.end(), channel.type) != types.end())) {
				add(MessageUtils::getChannelDisplayName(channel), channel.id);
			}
		}
	}

	std::sort(options.begin(), options.end(),
	          [](const Discord::SelectOption &a, const Discord::SelectOption &b) { return a.label < b.label; });
	return options;
}

void MessageScreen::openSelectPicker(const Discord::MessageControl &control) {
	const bool hasStaticOptions = control.type == Discord::ComponentType::STRING_SELECT ||
	                              control.type == Discord::ComponentType::RADIO_GROUP ||
	                              control.type == Discord::ComponentType::CHECKBOX_GROUP;
	picker.options = hasStaticOptions ? control.options : selectTargets(control);
	if (picker.options.empty()) {
		ScreenManager::getInstance().showToast(TR("message.select_empty"));
		return;
	}

	picker.chosen = control.chosen;
	picker.minValues = control.minValues;
	picker.maxValues = control.maxValues;
	// One required choice sends straight away; anything else needs a way to say it is finished.
	picker.multi =
	    control.maxValues > 1 || control.minValues == 0 || control.type == Discord::ComponentType::CHECKBOX_GROUP;
	picker.cursor = 0;
	picker.first = 0;
	picker.open = true;
}

void MessageScreen::updateSelectPicker(u32 kDown, u32 kHeld) {
	int step = 0;
	if (kDown & (KEY_DOWN | KEY_UP)) {
		step = (kDown & KEY_DOWN) ? 1 : -1;
		keyRepeatTimer = 0;
	} else if (kHeld & (KEY_DOWN | KEY_UP)) {
		keyRepeatTimer++;
		if (keyRepeatTimer >= REPEAT_INITIAL_DELAY && (keyRepeatTimer - REPEAT_INITIAL_DELAY) % REPEAT_INTERVAL == 0) {
			step = (kHeld & KEY_DOWN) ? 1 : -1;
		}
	} else {
		keyRepeatTimer = 0;
	}

	const int optionCount = (int)picker.options.size();
	const int rows = optionCount + (picker.multi ? 1 : 0);
	picker.cursor = std::clamp(picker.cursor + step, 0, rows - 1);
	if (picker.cursor < picker.first) {
		picker.first = picker.cursor;
	} else if (picker.cursor >= picker.first + PICKER_ROWS) {
		picker.first = picker.cursor - PICKER_ROWS + 1;
	}

	if (kDown & KEY_B) {
		picker.open = false;
		return;
	}
	if (!(kDown & KEY_A)) {
		return;
	}

	if (picker.cursor == optionCount) {
		submitSelectPicker();
		return;
	}

	const std::string &value = picker.options[picker.cursor].value;
	if (!picker.multi) {
		picker.chosen = {value};
		submitSelectPicker();
		return;
	}

	auto it = std::find(picker.chosen.begin(), picker.chosen.end(), value);
	if (it != picker.chosen.end()) {
		picker.chosen.erase(it);
	} else if (picker.maxValues == 1) {
		picker.chosen = {value};
	} else if ((int)picker.chosen.size() < picker.maxValues) {
		picker.chosen.push_back(value);
	}
}

void MessageScreen::submitSelectPicker() {
	std::vector<std::string> values;
	std::string label;
	for (const auto &option : picker.options) {
		if (std::find(picker.chosen.begin(), picker.chosen.end(), option.value) != picker.chosen.end()) {
			values.push_back(option.value);
			label += (label.empty() ? "" : ", ") + option.label;
		}
	}
	if ((int)values.size() < picker.minValues) {
		return;
	}

	picker.open = false;
	if (modalOpen) {
		if (modalCursor >= 0 && modalCursor < (int)modal.fields.size()) {
			modal.fields[modalCursor].control.chosen = values;
			modal.fields[modalCursor].control.chosenLabel = label;
		}
		return;
	}
	const auto controls = selectedControls();
	if (componentIndex < (int)controls.size()) {
		sendInteraction(*controls[componentIndex], values, label);
	}
}

void MessageScreen::onModalCreate(const Discord::Modal &incoming) {
	std::lock_guard<std::recursive_mutex> lock(messageMutex);
	if ((!incoming.nonce.empty() && incoming.nonce != interactionNonce) ||
	    (!incoming.channelId.empty() && incoming.channelId != channelId)) {
		return;
	}

	modal = incoming;
	for (auto &field : modal.fields) {
		if (!field.control.chosen.empty() && field.control.chosenLabel.empty()) {
			const auto options = field.control.options.empty() ? selectTargets(field.control) : field.control.options;
			for (const auto &opt : options) {
				if (std::find(field.control.chosen.begin(), field.control.chosen.end(), opt.value) !=
				    field.control.chosen.end()) {
					field.control.chosenLabel += (field.control.chosenLabel.empty() ? "" : ", ") + opt.label;
				}
			}
		}
	}

	modalCursor = 0;
	while (modalCursor < (int)modal.fields.size() && !canSelectModalRow(modalCursor)) {
		modalCursor++;
	}
	modalFirst = 0;
	modalOpen = true;
	picker.open = false;
	interactionPending = false;
	Utils::requestRedraw();
}

bool MessageScreen::canSelectModalRow(int row) const {
	if (row < 0 || row > (int)modal.fields.size()) {
		return false;
	}
	if (row == (int)modal.fields.size()) {
		return true;
	}
	const auto &field = modal.fields[row];
	return field.wrapperType != Discord::ComponentType::TEXT_DISPLAY &&
	       field.control.type != Discord::ComponentType::FILE_UPLOAD;
}

bool MessageScreen::canSubmitModal() const {
	for (const auto &field : modal.fields) {
		if (field.wrapperType == Discord::ComponentType::TEXT_DISPLAY ||
		    field.control.type == Discord::ComponentType::CHECKBOX) {
			continue;
		}
		if (field.control.type == Discord::ComponentType::FILE_UPLOAD) {
			if (field.required) {
				return false;
			}
			continue;
		}
		if (field.control.type == Discord::ComponentType::TEXT_INPUT) {
			size_t cursor = 0;
			int count = 0;
			while (cursor < field.value.size()) {
				Utils::Utf8::decodeNext(field.value, cursor);
				count++;
			}
			if (field.required && count == 0) {
				return false;
			}
			if (count > 0 && count < field.minLength) {
				return false;
			}
			if (field.required && count < field.minLength) {
				return false;
			}
			continue;
		}
		const int minReq = field.required ? std::max(1, field.control.minValues) : 0;
		if ((int)field.control.chosen.size() < minReq) {
			return false;
		}
	}
	return true;
}

void MessageScreen::updateModal(u32 kDown, u32 kHeld, std::unique_lock<std::recursive_mutex> &updateLock) {
	int step = 0;
	if (kDown & (KEY_DOWN | KEY_UP)) {
		step = (kDown & KEY_DOWN) ? 1 : -1;
		keyRepeatTimer = 0;
	} else if (kHeld & (KEY_DOWN | KEY_UP)) {
		keyRepeatTimer++;
		if (keyRepeatTimer >= REPEAT_INITIAL_DELAY && (keyRepeatTimer - REPEAT_INITIAL_DELAY) % REPEAT_INTERVAL == 0) {
			step = (kHeld & KEY_DOWN) ? 1 : -1;
		}
	} else {
		keyRepeatTimer = 0;
	}

	const int rows = (int)modal.fields.size() + 1;
	if (step != 0) {
		for (int next = modalCursor + step; next >= 0 && next < rows; next += step) {
			if (canSelectModalRow(next)) {
				modalCursor = next;
				break;
			}
		}
	}

	if (kDown & KEY_B) {
		modalOpen = false;
		return;
	}
	if (!(kDown & KEY_A)) {
		return;
	}

	if (modalCursor == (int)modal.fields.size()) {
		submitModal();
		return;
	}
	if (modalCursor < 0 || modalCursor >= (int)modal.fields.size()) {
		return;
	}

	Discord::ModalField &field = modal.fields[modalCursor];
	if (field.control.type == Discord::ComponentType::TEXT_INPUT) {
		const std::string hint = !field.placeholder.empty() ? field.placeholder : field.label;
		const bool multiline = field.control.style == 2;
		const int maxLen = std::clamp(field.maxLength, 1, 2000);
		const std::string initial = field.value;

		updateLock.unlock();
		auto res = runKeyboard(hint, initial, multiline, maxLen, TR("common.ok"));
		updateLock.lock();

		if (res.button == SWKBD_BUTTON_RIGHT) {
			field.value = res.text;
		}
	} else if (field.control.type == Discord::ComponentType::CHECKBOX) {
		field.checked = !field.checked;
	} else {
		openSelectPicker(field.control);
	}
}

void MessageScreen::submitModal() {
	if (!canSubmitModal() || interactionPending) {
		return;
	}

	modalOpen = false;
	interactionPending = true;
	interactionSentAt = osGetTime();
	interactionNonce = std::to_string(interactionSentAt);
	interactionMessageId.clear();
	interactionCustomId = modal.customId;
	interactionControl = -1;

	Discord::DiscordClient::getInstance().sendModalSubmit(
	    modal, interactionNonce, [this, token = aliveToken, nonce = interactionNonce](bool success) {
		    if (!success && *token) {
			    onInteractionResult(nonce, Discord::InteractionResult::FAILURE);
		    }
	    });
}

void MessageScreen::renderModal() {
	if (!modalOpen) {
		return;
	}

	drawOverlay(0.98f);

	const auto rowHeight = [this](int row) -> float {
		if (row == (int)modal.fields.size()) {
			return 24.0f;
		}
		const auto &field = modal.fields[row];
		if (field.wrapperType == Discord::ComponentType::TEXT_DISPLAY ||
		    field.control.type == Discord::ComponentType::CHECKBOX) {
			return 22.0f;
		}
		return 32.0f;
	};

	const int rows = (int)modal.fields.size() + 1;
	const float maxContentH = 192.0f;
	if (modalCursor < modalFirst) {
		modalFirst = modalCursor;
	}
	while (modalFirst < modalCursor) {
		float h = 0.0f;
		for (int r = modalFirst; r <= modalCursor; r++) {
			h += rowHeight(r);
		}
		if (h <= maxContentH) {
			break;
		}
		modalFirst++;
	}

	float contentH = 0.0f;
	int visibleEnd = modalFirst;
	while (visibleEnd < rows) {
		const float rh = rowHeight(visibleEnd);
		if (visibleEnd > modalFirst && contentH + rh > maxContentH) {
			break;
		}
		contentH += rh;
		visibleEnd++;
	}

	const float headerH = 22.0f;
	const float menuW = 350.0f;
	const float menuH = headerH + contentH + 10.0f;
	const float menuX = (400.0f - menuW) / 2.0f;
	const float menuY = (240.0f - menuH) / 2.0f;

	drawPopupBackground(menuX, menuY, menuW, menuH, 0.99f);

	drawRichText(menuX + 10.0f, menuY + 5.0f, 0.996f, 0.45f, 0.45f, ScreenManager::colorText(),
	             getTruncatedRichText(modal.title, menuW - 20.0f, 0.45f, 0.45f));
	C2D_DrawRectSolid(menuX + 8.0f, menuY + headerH, 0.995f, menuW - 16.0f, 1.0f, ScreenManager::colorSeparator());

	float itemY = menuY + headerH + 4.0f;
	for (int row = modalFirst; row < visibleEnd; row++) {
		const float rh = rowHeight(row);
		const bool isSelected = row == modalCursor;

		if (row == (int)modal.fields.size()) {
			const bool valid = canSubmitModal();
			const u32 bg = isSelected
			                   ? (valid ? ScreenManager::colorSelection() : dimmed(ScreenManager::colorSelection()))
			                   : (valid ? COLOR_NEUTRAL : dimmed(COLOR_NEUTRAL));
			const u32 fg = valid ? ScreenManager::colorWhite() : dimmed(ScreenManager::colorWhite());
			drawRoundedRect(menuX + 8.0f, itemY + 2.0f, 0.995f, menuW - 16.0f, 20.0f, 4.0f, bg);
			drawCenteredRichText(itemY + 5.0f, 0.996f, 0.45f, 0.45f, fg, TR("common.send"), 400.0f);
			itemY += rh;
			continue;
		}

		const Discord::ModalField &field = modal.fields[row];
		if (field.wrapperType == Discord::ComponentType::TEXT_DISPLAY) {
			std::string clean = Utils::Markdown::stripFormatting(field.label);
			std::replace(clean.begin(), clean.end(), '\n', ' ');
			std::replace(clean.begin(), clean.end(), '\r', ' ');
			drawRichText(menuX + 10.0f, itemY + 4.0f, 0.996f, 0.38f, 0.38f, ScreenManager::colorTextMuted(),
			             getTruncatedRichText(clean, menuW - 20.0f, 0.38f, 0.38f));
			itemY += rh;
			continue;
		}

		if (field.control.type == Discord::ComponentType::CHECKBOX) {
			drawPopupMenuItem(menuX + 8.0f, itemY, menuW - 16.0f, 20.0f, 0.995f, isSelected,
			                  ScreenManager::colorSelection());
			const float boxX = menuX + 14.0f;
			const float boxY = itemY + 4.0f;
			const u32 borderColor =
			    isSelected ? ScreenManager::colorWhite()
			               : (field.checked ? ScreenManager::colorAccent() : ScreenManager::colorTextMuted());
			const u32 fillColor = field.checked ? ScreenManager::colorAccent() : ScreenManager::colorBackgroundDark();
			C2D_DrawRectSolid(boxX, boxY, 0.996f, 12.0f, 12.0f, borderColor);
			C2D_DrawRectSolid(boxX + 1.0f, boxY + 1.0f, 0.997f, 10.0f, 10.0f, fillColor);
			if (field.checked) {
				const u32 checkColor = ScreenManager::colorWhite();
				C2D_DrawLine(boxX + 2.5f, boxY + 6.0f, checkColor, boxX + 5.0f, boxY + 8.5f, checkColor, 1.6f, 0.998f);
				C2D_DrawLine(boxX + 4.5f, boxY + 8.5f, checkColor, boxX + 9.5f, boxY + 3.5f, checkColor, 1.6f, 0.998f);
			}

			const float textX = boxX + 18.0f;
			const float availW = menuX + menuW - 12.0f - textX;
			std::string text = field.label;
			if (!field.description.empty()) {
				text += " - " + field.description;
			}
			const u32 textColor = isSelected ? ScreenManager::colorWhite() : ScreenManager::colorText();
			drawRichText(textX, itemY + 4.0f, 0.996f, 0.4f, 0.4f, textColor,
			             getTruncatedRichText(text, availW, 0.4f, 0.4f));
			itemY += rh;
			continue;
		}

		float labelX = menuX + 10.0f;
		const float maxLabelW = menuW - 20.0f - (field.required ? 10.0f : 0.0f);
		const std::string truncLabel = getTruncatedRichText(field.label, maxLabelW, 0.36f, 0.36f);
		drawRichText(labelX, itemY, 0.996f, 0.36f, 0.36f, ScreenManager::colorText(), truncLabel);
		labelX += measureRichText(truncLabel, 0.36f, 0.36f);
		if (field.required) {
			drawText(labelX + 2.0f, itemY, 0.996f, 0.36f, 0.36f, ScreenManager::colorError(), "*");
			labelX += 8.0f;
		}
		if (!field.description.empty()) {
			const float descX = labelX + 6.0f;
			const float descW = menuX + menuW - 10.0f - descX;
			if (descW > 20.0f) {
				drawRichText(descX, itemY + 1.0f, 0.996f, 0.32f, 0.32f, ScreenManager::colorTextMuted(),
				             getTruncatedRichText(field.description, descW, 0.32f, 0.32f));
			}
		}

		const float boxX = menuX + 8.0f;
		const float boxY = itemY + 12.0f;
		const float boxW = menuW - 16.0f;
		const float boxH = 18.0f;
		if (isSelected) {
			drawRoundedRect(boxX, boxY, 0.995f, boxW, boxH, 4.0f, ScreenManager::colorSelection());
		} else {
			drawRoundedRect(boxX, boxY, 0.994f, boxW, boxH, 4.0f, ScreenManager::colorSeparator());
			drawRoundedRect(boxX + 1.0f, boxY + 1.0f, 0.995f, boxW - 2.0f, boxH - 2.0f, 3.0f,
			                ScreenManager::colorBackgroundDark());
		}

		const bool isTextInput = field.control.type == Discord::ComponentType::TEXT_INPUT;
		const bool hasValue = isTextInput ? !field.value.empty() : !field.control.chosenLabel.empty();
		std::string displayValue;
		if (isTextInput) {
			displayValue = hasValue ? field.value : field.placeholder;
			std::replace(displayValue.begin(), displayValue.end(), '\n', ' ');
			std::replace(displayValue.begin(), displayValue.end(), '\r', ' ');
		} else {
			displayValue = hasValue
			                   ? field.control.chosenLabel
			                   : (!field.placeholder.empty() ? field.placeholder : TR("message.select_placeholder"));
		}

		const u32 valColor = isSelected ? (hasValue ? ScreenManager::colorWhite() : dimmed(ScreenManager::colorWhite()))
		                                : (hasValue ? ScreenManager::colorText() : ScreenManager::colorTextMuted());
		const float textLimit = boxW - (isTextInput ? 12.0f : 22.0f);
		drawRichText(boxX + 6.0f, boxY + 3.0f, 0.996f, 0.38f, 0.38f, valColor,
		             getTruncatedRichText(displayValue, textLimit, 0.38f, 0.38f));

		if (!isTextInput) {
			const float arrowX = boxX + boxW - 12.0f;
			const float arrowY = boxY + 7.0f;
			const u32 arrowColor = isSelected ? ScreenManager::colorWhite() : ScreenManager::colorTextMuted();
			C2D_DrawTriangle(arrowX, arrowY, arrowColor, arrowX + 6.0f, arrowY, arrowColor, arrowX + 3.0f,
			                 arrowY + 4.0f, arrowColor, 0.996f);
		}

		itemY += rh;
	}
}

void MessageScreen::renderSelectPicker() {
	if (!picker.open) {
		return;
	}

	drawOverlay(0.98f);

	const int optionCount = (int)picker.options.size();
	const int rows = optionCount + (picker.multi ? 1 : 0);
	const int visible = std::min(rows, PICKER_ROWS);
	const float menuW = 320.0f;
	const float menuH = visible * PICKER_ROW_H + (rows > visible ? 21.0f : 9.0f);
	const float menuX = (400.0f - menuW) / 2.0f;
	const float menuY = (240.0f - menuH) / 2.0f;

	drawPopupBackground(menuX, menuY, menuW, menuH, 0.99f);

	for (int i = 0; i < visible; i++) {
		const int row = picker.first + i;
		const float itemY = menuY + 6.0f + i * PICKER_ROW_H;
		const bool isSelected = row == picker.cursor;
		const u32 color = isSelected ? ScreenManager::colorWhite() : ScreenManager::colorText();

		drawPopupMenuItem(menuX + 5.0f, itemY, menuW - 10.0f, PICKER_ROW_H - 3.0f, 0.995f, isSelected,
		                  ScreenManager::colorSelection());

		if (row == optionCount) {
			drawCenteredRichText(itemY + 4.0f, 0.996f, 0.5f, 0.5f, color, TR("common.confirm"), 400.0f);
			continue;
		}

		const Discord::SelectOption &option = picker.options[row];
		float textX = menuX + 12.0f;
		if (picker.multi) {
			const bool chosen =
			    std::find(picker.chosen.begin(), picker.chosen.end(), option.value) != picker.chosen.end();
			const float boxY = itemY + 5.0f;
			const u32 borderColor = isSelected
			                            ? ScreenManager::colorWhite()
			                            : (chosen ? ScreenManager::colorAccent() : ScreenManager::colorTextMuted());
			const u32 fillColor = chosen ? ScreenManager::colorAccent() : ScreenManager::colorBackgroundDark();
			C2D_DrawRectSolid(textX, boxY, 0.996f, 12.0f, 12.0f, borderColor);
			C2D_DrawRectSolid(textX + 1.0f, boxY + 1.0f, 0.997f, 10.0f, 10.0f, fillColor);
			if (chosen) {
				const u32 checkColor = ScreenManager::colorWhite();
				C2D_DrawLine(textX + 2.5f, boxY + 6.0f, checkColor, textX + 5.0f, boxY + 8.5f, checkColor, 1.6f,
				             0.998f);
				C2D_DrawLine(textX + 4.5f, boxY + 8.5f, checkColor, textX + 9.5f, boxY + 3.5f, checkColor, 1.6f,
				             0.998f);
			}
			textX += 18.0f;
		}
		if (hasEmoji(option.emoji)) {
			drawEmojiGlyph(option.emoji, textX, itemY + 3.0f, 16.0f, 0.996f);
			textX += 20.0f;
		}

		const float textW = menuX + menuW - 12.0f - textX;
		const bool hasDescription = !option.description.empty();
		drawRichText(textX, itemY + (hasDescription ? 1.0f : 5.0f), 0.996f, 0.42f, 0.42f, color,
		             getTruncatedRichText(option.label, textW, 0.42f, 0.42f));
		if (hasDescription) {
			drawRichText(textX, itemY + 12.0f, 0.996f, 0.32f, 0.32f,
			             isSelected ? ScreenManager::colorWhite() : ScreenManager::colorTextMuted(),
			             getTruncatedRichText(option.description, textW, 0.32f, 0.32f));
		}
	}

	if (rows > visible) {
		const std::string position = std::to_string(picker.cursor + 1) + "/" + std::to_string(rows);
		drawText(menuX + menuW - 12.0f - measureText(position, 0.32f, 0.32f), menuY + menuH - 14.0f, 0.996f, 0.32f,
		         0.32f, ScreenManager::colorTextMuted(), position);
	}
}

void MessageScreen::renderLinkPopup() {
	if (linkPopupUrl.empty()) {
		return;
	}

	drawOverlay(0.98f);

	const float menuW = 340.0f;
	const float lineH = 13.0f;
	std::vector<std::string> lines = MessageUtils::wrapText(linkPopupUrl, menuW - 20.0f, 0.4f);
	if (lines.size() > 12) {
		lines.resize(12);
	}

	const float menuH = lines.size() * lineH + 20.0f;
	const float menuX = (400.0f - menuW) / 2.0f;
	const float menuY = (240.0f - menuH) / 2.0f;
	drawPopupBackground(menuX, menuY, menuW, menuH, 0.99f);

	float textY = menuY + 10.0f;
	for (const auto &line : lines) {
		drawText(menuX + 10.0f, textY, 0.996f, 0.4f, 0.4f, ScreenManager::colorText(), line);
		textY += lineH;
	}
}

float MessageScreen::drawReactions(const Discord::Message &msg, float x, float y, bool isSelected) {
	if (msg.reactions.empty()) {
		return y;
	}

	float reactionX = x;
	float rowHeight = 21.0f;
	float gap = 4.0f;
	float newY = y + 3.0f;

	for (const auto &react : msg.reactions) {
		std::string countStr = std::to_string(react.count);
		float countW = UI::measureText(countStr, 0.4f, 0.4f);
		float emojiW = 18.0f;
		float boxW = emojiW + countW + 10.0f;

		if (reactionX + boxW > x + 320.0f) {
			reactionX = x;
			newY += rowHeight + gap;
		}

		u32 boxBg = react.me ? ScreenManager::colorReactionMe() : ScreenManager::colorReaction();

		if (isSelected) {
			u8 r, g, b;
			r = (boxBg >> 0) & 0xFF;
			g = (boxBg >> 8) & 0xFF;
			b = (boxBg >> 16) & 0xFF;
			boxBg = C2D_Color32(std::min(r + 20, 255), std::min(g + 20, 255), std::min(b + 20, 255), 255);
		}

		if (react.me) {
			drawRoundedRect(reactionX, newY, 0.45f, boxW, rowHeight, 6.0f, ScreenManager::colorSelection());
			drawRoundedRect(reactionX + 1.0f, newY + 1.0f, 0.46f, boxW - 2.0f, rowHeight - 2.0f, 5.0f, boxBg);
		} else {
			drawRoundedRect(reactionX, newY, 0.45f, boxW, rowHeight, 6.0f, boxBg);
		}

		float emojiX = reactionX + 4.0f;
		float emojiY = newY + 2.0f;

		if (!drawEmojiGlyph(react.emoji, emojiX, emojiY, 16.0f, 0.47f)) {
			if (!react.emoji.id.empty()) {
				drawText(emojiX, emojiY + 2.0f, 0.47f, 0.4f, 0.4f, ScreenManager::colorTextMuted(), "?");
			} else {
				drawText(emojiX, emojiY + 2.0f, 0.47f, 0.5f, 0.5f, ScreenManager::colorText(), react.emoji.name);
			}
		}

		drawText(reactionX + 18.0f + 6.0f, newY + 5.0f, 0.47f, 0.4f, 0.4f,
		         react.me ? ScreenManager::colorText() : ScreenManager::colorTextMuted(), countStr);

		reactionX += boxW + gap;
	}

	return newY + rowHeight + 4.0f;
}

float MessageScreen::drawMessage(const Discord::Message &msg, float y, float maxWidth, bool isSelected, bool showHeader,
                                 bool prevGroupedHighlight, bool nextGroupedHighlight,
                                 const MessageRenderCache *renderCache) {
	float height = renderCache ? renderCache->height : calculateMessageHeight(msg, showHeader);
	float topMargin = showHeader ? 4.0f : 0.0f;
	const float textOffsetX = 42.0f;

	if (isForumView) {
		return drawForumMessage(msg, y, isSelected);
	}

	bool isMentioned = (renderCache && renderCache->mentionState >= 0)
	                       ? renderCache->mentionState == 1
	                       : Discord::DiscordClient::getInstance().isUserMentioned(msg);

	if (isMentioned || msg.isEphemeral()) {
		float highlightY = y + topMargin;
		float highlightH = height - topMargin;
		u32 highlightBg = messageHighlight(msg.isEphemeral(), isSelected);
		u32 highlightBorder = msg.isEphemeral() ? C2D_Color32(88, 101, 242, 255) : C2D_Color32(250, 166, 26, 255);

		drawRoundedRect(4.0f, highlightY, 0.1f, 392.0f, highlightH, 6.0f, highlightBg);
		C2D_DrawRectSolid(4.0f, highlightY, 0.1f, 6.0f, highlightH, highlightBg);

		if (prevGroupedHighlight) {
			C2D_DrawRectSolid(390.0f, highlightY, 0.1f, 6.0f, 6.0f, highlightBg);
		}
		if (nextGroupedHighlight) {
			C2D_DrawRectSolid(390.0f, highlightY + highlightH - 6.0f, 0.1f, 6.0f, 6.0f, highlightBg);
		}

		C2D_DrawRectSolid(4.0f, highlightY, 0.11f, 2.0f, highlightH, highlightBorder);
	} else if (isSelected) {
		float highlightY = y + topMargin;
		float highlightH = height - topMargin;
		drawRoundedRect(4.0f, highlightY, 0.1f, 392.0f, highlightH, 6.0f, ScreenManager::colorBackgroundLight());
	}

	for (const auto &react : msg.reactions) {
		if (!react.emoji.id.empty()) {
			EmojiManager::getInstance().prefetchEmoji(react.emoji.id, react.emoji.animated);
		}
	}

	if (!msg.showsContent()) {
		drawSystemMessage(msg, y, topMargin, height, isSelected);
		float reactionsY = y + topMargin + (msg.hasPollResult ? 50.0f : 18.0f);
		drawReactions(msg, textOffsetX, reactionsY, isSelected);
		return height;
	}

	float contentY = y + topMargin + 1.0f;
	contentY = drawReplyPreview(msg, textOffsetX, contentY);
	contentY = drawCommandLine(msg, textOffsetX, contentY);

	float avatarTopY = contentY;
	contentY = drawAuthorHeader(msg, textOffsetX, contentY, showHeader, renderCache);

	float forwardedBarStartY = contentY;
	contentY = drawForwardHeader(msg, textOffsetX, contentY);

	if (!showHeader && isSelected) {
		std::string time = MessageUtils::formatTimeOnly(msg.timestamp);
		drawText(10.0f, contentY + 2.0f, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(), time);
	}

	contentY = drawMessageContent(msg, textOffsetX, contentY, renderCache);

	if (msg.hasPoll) {
		contentY = drawPoll(msg, textOffsetX, contentY, 400.0f - textOffsetX - 10.0f, isSelected, renderCache);
		contentY += 6.0f;
	}

	if (!msg.embeds.empty()) {
		for (size_t ei = 0; ei < msg.embeds.size(); ei++) {
			const auto &embed = msg.embeds[ei];
			const EmbedRenderCache *eCache =
			    (renderCache && ei < renderCache->embeds.size()) ? &renderCache->embeds[ei] : nullptr;
			contentY += renderEmbed(embed, textOffsetX, contentY, 400.0f - textOffsetX - 10.0f, eCache);
			contentY += 6.0f;
		}
	}

	float attachmentMaxWidth = 400.0f - textOffsetX - 10.0f;
	contentY = drawAttachments(msg, textOffsetX, contentY, attachmentMaxWidth);
	std::string invCode = extractInviteCodeFromContent(msg.content);
	if (!invCode.empty()) {
		contentY = drawInviteCard(invCode, textOffsetX, contentY, attachmentMaxWidth);
	}
	contentY = drawStickers(msg, textOffsetX, contentY, attachmentMaxWidth);

	if (!msg.blocks.empty()) {
		BlockPass pass{msg, renderCache, nullptr, true, isSelected, revealedSpoilers.count(msg.id) > 0};
		contentY = layoutBlocks(msg.blocks, textOffsetX, contentY + 2.0f, BLOCK_WIDTH, pass) + 2.0f;
	}

	if (msg.isForwarded) {
		float barX = 38.0f;
		float barW = 2.0f;
		float barH = contentY - forwardedBarStartY;
		C2D_DrawRectSolid(barX, forwardedBarStartY, 0.45f, barW, barH, ScreenManager::colorTextMuted());
	}

	if (msg.isEphemeral()) {
		drawRichText(textOffsetX, contentY, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(),
		             TR("message.ephemeral"));
		contentY += EPHEMERAL_NOTE_H;
	}

	contentY = drawReactions(msg, textOffsetX, contentY, isSelected);

	if (showHeader) {
		if (contentY < avatarTopY + 28.0f) {
			contentY = avatarTopY + 28.0f;
		}
	}

	return height;
}

void MessageScreen::renderTop(C3D_RenderTarget *target) {
	C2D_TargetClear(target, ScreenManager::colorBackground());
	C2D_SceneBegin(target);

	if (imageViewer) {
		imageViewer->renderTop();
		return;
	}
	if (cameraCapture) {
		cameraCapture->renderTop();
		return;
	}
	if (nsfwGateActive) {
		drawPopupBackground(30.0f, 44.0f, 340.0f, 152.0f, 0.7f);
		drawCenteredText(62.0f, 0.75f, 0.56f, 0.56f, ScreenManager::colorError(), TR("nsfw.title"), 400.0f);
		drawCenteredText(94.0f, 0.75f, 0.42f, 0.42f, ScreenManager::colorText(), TR("nsfw.warning"), 400.0f);
		drawCenteredText(118.0f, 0.75f, 0.38f, 0.38f, ScreenManager::colorTextMuted(), TR("nsfw.confirm_hint"), 400.0f);
		drawCenteredText(162.0f, 0.75f, 0.44f, 0.44f, ScreenManager::colorAccent(),
		                 "\uE000: " + TR("nsfw.continue") + "    \uE001: " + TR("common.back"), 400.0f);
		return;
	}
	if (mediaPlayer) {
		mediaPlayer->renderTop();
		return;
	}

	const float SCREEN_HEIGHT = 240.0f;

	if (isLoading) {
		drawCenteredRichText(110.0f, 0.5f, 0.6f, 0.6f, ScreenManager::colorTextMuted(),
		                     Core::I18n::getInstance().get("common.loading"), 400.0f);
		return;
	}

	std::lock_guard<std::recursive_mutex> clientLock(Discord::DiscordClient::getInstance().getMutex());
	std::lock_guard<std::recursive_mutex> lock(messageMutex);

	if (isHiddenChannel) {
		drawCenteredRichText(110.0f, 0.5f, 0.6f, 0.6f, ScreenManager::colorTextMuted(),
		                     Core::I18n::getInstance().get("message.no_view_permission"), 400.0f);
		return;
	}

	if (this->messages.empty() && !isLoading) {
		drawCenteredRichText(110.0f, 0.5f, 0.6f, 0.6f, ScreenManager::colorTextMuted(),
		                     Core::I18n::getInstance().get("message.no_messages"), 400.0f);
		return;
	}

	if (isFetchingHistory) {
		drawCenteredRichText(5.0f, 0.55f, 0.4f, 0.4f, ScreenManager::colorTextMuted(),
		                     Core::I18n::getInstance().get("message.loading_history"), 400.0f);
	}

	float yOffset = std::max(0.0f, SCREEN_HEIGHT - totalContentHeight);

	float yStart = -currentScrollY + yOffset;
	const float MARGIN = 10.0f;
	const float TOP_MARGIN = 30.0f;

	auto highlightedAt = [&](size_t idx) {
		MessageRenderCache &rc = renderCaches[idx];
		if (rc.mentionState < 0) {
			rc.mentionState = Discord::DiscordClient::getInstance().isUserMentioned(messages[idx]) ? 1 : 0;
		}
		return rc.mentionState == 1 || messages[idx].isEphemeral();
	};
	auto isHighlighted = [](const Discord::Message &msg) {
		return msg.isEphemeral() || Discord::DiscordClient::getInstance().isUserMentioned(msg);
	};

	for (size_t i = 0; i < messages.size(); i++) {
		if (i >= messagePositions.size() || i >= messageHeights.size()) {
			break;
		}

		float msgY = yStart + messagePositions[i];
		float msgH = messageHeights[i];

		if (msgY + msgH < -TOP_MARGIN || msgY > SCREEN_HEIGHT + MARGIN) {
			continue;
		}

		bool showDateSeparator = false;
		std::string currDate = "";
		bool showHeader = true;
		const MessageRenderCache *renderCache = (i < renderCaches.size()) ? &renderCaches[i] : nullptr;

		if (renderCache) {
			showDateSeparator = renderCache->showDateSeparator;
			currDate = renderCache->dateString;
			showHeader = renderCache->showHeader;
		} else {
			showHeader = (i == 0) || !MessageUtils::canGroupWithPrevious(messages[i], messages[i - 1]);
			if (i == 0) {
				showDateSeparator = true;
				currDate = MessageUtils::getLocalDateString(this->messages[i].timestamp);
			} else if (this->messages[i].timestamp != TR("message.status.sending")) {
				currDate = MessageUtils::getLocalDateString(this->messages[i].timestamp);
				std::string prevDate = MessageUtils::getLocalDateString(this->messages[i - 1].timestamp);
				if (currDate != prevDate) {
					showDateSeparator = true;
				}
			}
			if (showDateSeparator) {
				showHeader = true;
			}
		}

		float dateY = msgY - 20.0f;

		float renderTopY = showDateSeparator ? dateY : msgY;
		float renderBottomY = msgY + msgH;

		const float MARGIN = 10.0f;

		const float TOP_MARGIN = showDateSeparator ? 30.0f : MARGIN;

		if (renderBottomY < -TOP_MARGIN || renderTopY > SCREEN_HEIGHT + MARGIN) {
			continue;
		}

		if (showDateSeparator) {
			if (dateY > -30.0f && dateY < SCREEN_HEIGHT) {
				float lineY = dateY + 7.0f;
				u32 lineColor = C2D_Color32(80, 80, 85, 255);
				C2D_DrawRectSolid(10.0f, lineY, 0.7f, 130.0f, 1.0f, lineColor);
				C2D_DrawRectSolid(260.0f, lineY, 0.7f, 130.0f, 1.0f, lineColor);

				float dateW = UI::measureText(currDate, 0.4f, 0.4f);
				float dateX = (400.0f - dateW) / 2.0f;
				drawText(dateX, dateY, 0.7f, 0.4f, 0.4f, ScreenManager::colorTextMuted(), currDate);
			}
		}

		bool isSelected = (i == (size_t)selectedIndex);

		bool prevGroupedHighlight = false;
		bool nextGroupedHighlight = false;
		if (renderCache) {
			highlightedAt(i);
			if (!showHeader && i > 0) {
				prevGroupedHighlight = highlightedAt(i - 1);
			}

			if (i + 1 < renderCaches.size()) {
				bool nextShowHeader = !renderCaches[i + 1].canGroupWithPrev;
				if (!nextShowHeader && !renderCaches[i + 1].dateString.empty() &&
				    currDate != renderCaches[i + 1].dateString) {
					nextShowHeader = true;
				}
				if (!nextShowHeader) {
					nextGroupedHighlight = highlightedAt(i + 1);
				}
			}
		} else {
			if (!showHeader && i > 0) {
				prevGroupedHighlight = isHighlighted(messages[i - 1]);
			}

			if (i + 1 < messages.size()) {
				bool nextShowHeader = !MessageUtils::canGroupWithPrevious(messages[i + 1], messages[i]);
				if (!nextShowHeader && messages[i + 1].timestamp != TR("message.status.sending")) {
					if (currDate != MessageUtils::getLocalDateString(messages[i + 1].timestamp)) {
						nextShowHeader = true;
					}
				}
				if (!nextShowHeader) {
					nextGroupedHighlight = isHighlighted(messages[i + 1]);
				}
			}
		}

		drawMessage(this->messages[i], msgY, 400.0f, isSelected, showHeader, prevGroupedHighlight, nextGroupedHighlight,
		            renderCache);
	}

	if (showNewMessageIndicator) {
		float indicatorY = 205.0f;
		float indicatorW = 130.0f;
		float indicatorH = 22.0f;
		float indicatorX = (400.0f - indicatorW) / 2.0f;

		drawRoundedRect(indicatorX, indicatorY, 0.65f, indicatorW, indicatorH, 11.0f, ScreenManager::colorSelection());
		std::string text = TR("message.new_indicator");
		if (newMessageCount > 0) {
			text = Core::I18n::format(TR("message.new_indicator_count"), std::to_string(newMessageCount));
		}
		drawCenteredRichText(indicatorY + 5.0f, 0.66f, 0.4f, 0.4f, ScreenManager::colorWhite(), text, 400.0f);
	} else if (!isForumView && !messages.empty() &&
	           (viewingOldHistory || currentScrollY < std::max(0.0f, totalContentHeight - 240.0f) - 180.0f)) {
		std::string jumpLabel = "\uE005 " + TR("message.jump_present");
		float pw = measureText(jumpLabel, 0.36f, 0.36f) + 18.0f;
		float px = 392.0f - pw;
		float py = 212.0f;
		drawRoundedRect(px, py, 0.65f, pw, 20.0f, 10.0f, ScreenManager::colorAccent());
		drawText(px + 9.0f, py + 4.0f, 0.66f, 0.36f, 0.36f, ScreenManager::colorWhite(), jumpLabel);
	}

	if (isMenuOpen) {
		renderMenu();
	}
	if (modalOpen && !picker.open) {
		renderModal();
	}
	renderSelectPicker();
	renderLinkPopup();
}

void MessageScreen::renderBottom(C3D_RenderTarget *target) {
	C2D_DrawRectSolid(0, 0, 0.0f, 320, 240, ScreenManager::colorBackgroundDark());

	if (imageViewer) {
		imageViewer->renderBottom();
		return;
	}
	if (cameraCapture) {
		cameraCapture->renderBottom();
		return;
	}
	if (nsfwGateActive) {
		drawCenteredText(104.0f, 0.5f, 0.44f, 0.44f, ScreenManager::colorTextMuted(),
		                 "\uE000: " + TR("nsfw.continue") + "   \uE001: " + TR("common.back"), 320.0f);
		return;
	}
	if (mediaPlayer) {
		mediaPlayer->renderBottom();
		return;
	}
	if (mediaMode != MediaMode::CLOSED) {
		renderMedia();
		return;
	}
	if (bottomMode == BottomScreenMode::EMOJI_PICKER) {
		std::lock_guard<std::recursive_mutex> lock(messageMutex);
		const Discord::Message *activeMsg = nullptr;
		if (!composingEmoji && selectedIndex >= 0 && selectedIndex < (int)messages.size()) {
			activeMsg = &messages[selectedIndex];
		}
		emojiPicker->render(target, activeMsg);
		return;
	}

	float headerX = 35.0f;

	std::string iconPath;
	if (!rulesChannelId.empty() && channelId == rulesChannelId) {
		iconPath = "romfs:/discord-icons/bookcheck.png";
	} else if (channelType == 5) {
		iconPath = "romfs:/discord-icons/announcement.png";
	} else if (channelType == 10 || channelType == 11 || channelType == 12 || channelType == 1 || channelType == 3 ||
	           channelType == 2 || channelType == 13) {
		iconPath = "romfs:/discord-icons/chat.png";
	} else {
		iconPath = "romfs:/discord-icons/text.png";
	}

	C3D_Tex *icon = nullptr;
	bool isAvatar = false;

	if (channelType == 1 || channelType == 3) {
		if (channelType == 3 && !groupIconHash.empty()) {
			icon = Discord::AvatarCache::getInstance().getChannelIcon(channelId, groupIconHash);
		} else if (channelType == 1 && !dmRecipientId.empty()) {
			icon = Discord::AvatarCache::getInstance().getAvatar(dmRecipientId, dmRecipientAvatar,
			                                                     dmRecipientDiscriminator);
		}
		if (icon) {
			isAvatar = true;
		}
	}

	if (!icon) {
		icon = UI::ImageManager::getInstance().getLocalImage(iconPath);
	}

	if (icon) {
		float iconSize = 16.0f;
		Tex3DS_SubTexture subtex = {(u16)icon->width, (u16)icon->height, 0.0f, 1.0f, 1.0f, 0.0f};
		C2D_Image img = {icon, &subtex};

		C2D_ImageTint *tintPtr = nullptr;
		C2D_ImageTint tint;
		if (!isAvatar) {
			C2D_PlainImageTint(&tint, ScreenManager::colorText(), 1.0f);
			tintPtr = &tint;
		}

		C2D_DrawImageAt(img, 35.0f, 10.0f, 0.51f, tintPtr, iconSize / icon->width, iconSize / icon->height);
		headerX = 35.0f + iconSize + 5.0f;
	} else {
		drawText(35.0f, 10.0f, 0.5f, 0.5f, 0.5f, ScreenManager::colorTextMuted(), "#");
		headerX = 50.0f;
	}

	const bool showComposer = canOpenComposer() && canSendCached;
	const std::string visibleName = showComposer
	    ? getTruncatedRichText(truncatedChannelName, COMPOSER_X - headerX - 6.0f, 0.55f, 0.55f)
	    : truncatedChannelName;
	drawRichText(headerX, 10.0f, 0.5f, 0.55f, 0.55f, ScreenManager::colorText(), visibleName);
	if (showComposer) {
		drawRoundedRect(COMPOSER_X, COMPOSER_Y, 0.6f, COMPOSER_SIZE, COMPOSER_SIZE, 7.0f,
		                ScreenManager::colorBackgroundLight());
		const float centerX = COMPOSER_X + COMPOSER_SIZE / 2.0f;
		const float centerY = COMPOSER_Y + COMPOSER_SIZE / 2.0f;
		C2D_DrawRectSolid(centerX - 6, centerY - 1, 0.61f, 12, 2, ScreenManager::colorText());
		C2D_DrawRectSolid(centerX - 1, centerY - 6, 0.61f, 2, 12, ScreenManager::colorText());
	}

	C2D_DrawRectSolid(10, 32, 0.5f, 320 - 20, 1, ScreenManager::colorSeparator());

	std::vector<Discord::VoiceParticipant> participants = callParticipants();
	if (isCallActive() || !participants.empty()) {
		renderCallParticipants(40.0f, participants);
	} else if (channelType == 1) {
		renderDmProfile(40.0f);
	} else {
		std::string displayTopic =
		    channelTopic.empty() ? Core::I18n::getInstance().get("common.no_topic") : channelTopic;

		float topicY = 40.0f;

		auto topicLayout = UI::MarkdownRenderer::get(displayTopic, 300.0f, 0.4f, 13.0f / 0.4f);
		float contentHeight = 15.0f + UI::MarkdownRenderer::heightOf(*topicLayout, -1);
		float viewHeight = BOTTOM_SCREEN_HEIGHT - 40.0f - 43.0f;
		float maxScroll = std::max(0.0f, contentHeight - viewHeight);
		bottomScrollY = std::clamp(bottomScrollY, 0.0f, maxScroll);
		UI::drawScrollbar(maxScroll, bottomScrollY, 40.0f, viewHeight);

		topicY -= bottomScrollY;

		drawText(10.0f, topicY, 0.4f, 0.45f, 0.45f, ScreenManager::colorSelection(),
		         Core::I18n::getInstance().get("message.topic"));
		topicY += 15.0f;

		UI::MarkdownRenderer::draw(*topicLayout, 10.0f, topicY, 0.4f, ScreenManager::colorText(), -1);
		topicY += UI::MarkdownRenderer::heightOf(*topicLayout, -1);
	}

	C2D_DrawRectSolid(0, 0, 0.45f, 320, 33, ScreenManager::colorBackgroundDark());
	C2D_DrawRectSolid(0, BOTTOM_SCREEN_HEIGHT - 43.0f, 0.45f, 320, 43.0f, ScreenManager::colorBackgroundDark());

	if (--canSendRecheck <= 0) {
		canSendCached = Discord::DiscordClient::getInstance().canSendMessage(channelId);
		canSendRecheck = 60;
	}
	bool canSend = canSendCached;

	int hintsKey = (isMenuOpen ? 1 : 0) | (pollMode ? 2 : 0) | (isForumView ? 4 : 0) | (canSend ? 8 : 0) |
	               (componentMode ? 16 : 0) | (modalOpen ? 32 : 0) | (picker.open ? 64 : 0);
	if (hintsKey != cachedHintsKey) {
		cachedHintsKey = hintsKey;
		std::string hints = "\uE079\uE07A: " + TR("common.navigate") + "  ";
		if (isMenuOpen || componentMode || modalOpen || picker.open) {
			hints += "\uE000: " + TR("common.select") + "  \uE001: " + TR("common.close");
		} else if (pollMode) {
			hints += "\uE000: " + TR("poll.vote") + "  \uE001: " + TR("common.close");
		} else if (isForumView) {
			hints += "\uE000: " + TR("common.open") + "  \uE001: " + TR("common.back");
		} else {
			if (canSend) {
				hints += "\uE003: " + TR("common.type") + "  ";
			}
			hints += "\uE002: " + TR("common.menu") + "  \uE001: " + TR("common.back");
		}
		cachedHints = hints;
	}

	drawText(10.0f, BOTTOM_SCREEN_HEIGHT - 25.0f, 0.5f, 0.4f, 0.4f, ScreenManager::colorTextMuted(), cachedHints);

	auto typingUsers = Discord::DiscordClient::getInstance().getTypingUsers(channelId);
	if (!typingUsers.empty()) {
		std::string typingText = "";
		if (typingUsers.size() == 1) {
			typingText = typingUsers[0].displayName + " " + TR("common.is_typing");
		} else if (typingUsers.size() <= 3) {
			for (size_t i = 0; i < typingUsers.size(); i++) {
				typingText += typingUsers[i].displayName;
				if (i < typingUsers.size() - 1) {
					typingText += ", ";
				}
			}
			typingText += " " + TR("common.are_typing");
		} else {
			typingText = TR("common.several_users_typing");
		}

		drawText(10.0f, BOTTOM_SCREEN_HEIGHT - 37.0f, 0.5f, 0.4f, 0.4f, ScreenManager::colorSelection(), typingText);
	}

	int slowRem = slowmodeRemainingSeconds();
	if (slowRem > 0) {
		std::string slowStr = Core::I18n::format(TR("slowmode.remaining"), std::to_string(slowRem));
		drawText(10.0f, BOTTOM_SCREEN_HEIGHT - 52.0f, 0.55f, 0.38f, 0.38f, ScreenManager::colorError(), slowStr);
	}

	const float SCREEN_HEIGHT = 240.0f;
	float maxScroll = std::max(0.0f, totalContentHeight - SCREEN_HEIGHT);

	if (targetScrollY < maxScroll - 10.0f) {
		float btnW = 30.0f;
		float btnH = 30.0f;
		float btnX = 320.0f - btnW - 10.0f;
		float btnY = bottomButtonY();

		drawRoundedRect(btnX, btnY, 0.54f, btnW, btnH, 8.0f, ScreenManager::colorBackgroundLight());

		float centerX = btnX + (btnW / 2.0f);
		float centerY = btnY + (btnH / 2.0f);

		C2D_DrawTriangle(centerX - 6, centerY - 3, ScreenManager::colorText(), centerX + 6, centerY - 3,
		                 ScreenManager::colorText(), centerX, centerY + 4, ScreenManager::colorText(), 0.55f);
		C2D_DrawRectSolid(centerX - 6, centerY + 5, 0.55f, 12, 1.5f, ScreenManager::colorText());
	}

	renderReactionIcon();
	VoiceControls::draw(VOICE_BTN_X, VOICE_BTN_Y);

	if (VoicePopup::getInstance().isOpen()) {
		VoicePopup::getInstance().render();
	}
}

void MessageScreen::fetchOlderMessages() {
	if (this->messages.empty()) {
		isFetchingHistory = false;
		return;
	}

	std::string beforeId = this->messages.front().id;
	Discord::DiscordClient &client = Discord::DiscordClient::getInstance();

	client.fetchMessagesBeforeAsync(
	    channelId, beforeId, 25, [this, token = aliveToken](const std::vector<Discord::Message> &olderMessages) {
		    if (!*token) {
			    return;
		    }
		    if (!olderMessages.empty()) {
			    std::vector<Discord::Message> reversed = olderMessages;
			    std::reverse(reversed.begin(), reversed.end());

			    float oldTotalHeight = totalContentHeight;
			    size_t addedCount = 0;

			    {
				    std::lock_guard<std::recursive_mutex> lock(messageMutex);
				    if (!*token) {
					    return;
				    }
				    this->messages.insert(this->messages.begin(), reversed.begin(), reversed.end());
				    selectedIndex += reversed.size();
				    addedCount = reversed.size();
				    rebuildLayoutCache();

				    float heightDiff = totalContentHeight - oldTotalHeight;
				    currentScrollY += heightDiff;
				    targetScrollY += heightDiff;
				    Logger::log("Loaded %d older messages async, adjusted scroll by %.2f", addedCount, heightDiff);
			    }
		    } else {

			    hasMoreHistory = false;
			    Logger::log("End of history reached for channel %s", channelId.c_str());
		    }

		    isFetchingHistory = false;
	    });
}

bool MessageScreen::canOpenComposer() const {
	return !isLoading && !isForumView && !isMenuOpen && !modalOpen && !picker.open && !pollMode && !componentMode &&
	       linkPopupUrl.empty() && bottomMode == BottomScreenMode::TOPIC;
}

void MessageScreen::openComposer() {
	mediaMode = MediaMode::MENU;
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus.clear();
	mediaItems.clear();
	bool canSend = Discord::DiscordClient::getInstance().canSendMessage(channelId);
	if (canSend) {
		mediaItems.push_back({TR("media.gifs"), "gifs", {}});
		mediaItems.push_back({TR("expression.picker"), "emoji", {}});
		mediaItems.push_back({TR("media.attach"), "files", {}});
		mediaItems.push_back({TR("camera.menu_item"), "camera", {}});
		mediaItems.push_back({TR("voice_msg.menu_item"), "voice_msg", {}});
		mediaItems.push_back({TR("slash.menu_item"), "slash", {}});
		mediaItems.push_back({TR("media.mention"), "mention", {}});
		if (!guildId.empty() && guildId != "DM") {
			mediaItems.push_back({TR("media.channel_link"), "channel_link", {}});
		}
		mediaItems.push_back({TR("media.create_poll"), "poll", {}});
	}
	mediaItems.push_back({TR("media.tools"), "tools", {}});
}

void MessageScreen::openChannelTools() {
	mediaMode = MediaMode::TOOLS;
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus.clear();
	mediaItems.clear();
	auto &client = Discord::DiscordClient::getInstance();
	mediaItems.push_back({TR("message.jump_present"), "jump_present", {}});
	mediaItems.push_back({TR("channel.menu.pins"), "pins", {}});
	mediaItems.push_back({TR("channel.menu.search"), "search", {}});
	if (channelType == 3) {
		mediaItems.push_back({TR("group_dm.members"), "group_members", {}});
		mediaItems.push_back({TR("group_dm.add_member"), "group_add", {}});
		mediaItems.push_back({TR("group_dm.rename"), "group_rename", {}});
	}
	if (!guildId.empty() && guildId != "DM") {
		mediaItems.push_back({TR("channel.menu.members"), "members", {}});
		if (channelType == 0 || channelType == 5) {
			mediaItems.push_back({TR("channel.menu.threads"), "threads", {}});
			mediaItems.push_back({TR("channel.menu.create_thread"), "create_thread", {}});
		}
		mediaItems.push_back({TR("channel.menu.invite"), "invite", {}});
		mediaItems.push_back({TR("server.menu.change_nick"), "change_nick", {}});
		if (client.hasChannelPermission(channelId, Discord::Permissions::MANAGE_CHANNELS)) {
			mediaItems.push_back({TR("channel.menu.edit_topic"), "edit_topic", {}});
		}
	}
}

void MessageScreen::jumpToMessage(const std::string &targetChannelId, const std::string &targetMessageId) {
	if (targetMessageId.empty()) {
		return;
	}
	if (targetChannelId != channelId && !targetChannelId.empty()) {
		auto &client = Discord::DiscordClient::getInstance();
		std::string gid = client.getGuildIdFromChannel(targetChannelId);
		if (gid.empty()) {
			gid = "DM";
		}
		client.setSelectedGuildId(gid);
		client.setSelectedChannelId(targetChannelId);
		auto &sm = ScreenManager::getInstance();
		sm.setSelectedGuildId(gid);
		sm.setJumpMessageId(targetMessageId);
		sm.pushScreen(ScreenType::MESSAGES);
		return;
	}
	for (size_t i = 0; i < messages.size(); i++) {
		if (messages[i].id == targetMessageId) {
			selectedIndex = (int)i;
			ensureSelectionVisible();
			return;
		}
	}
	isLoading = true;
	auto token = aliveToken;
	Discord::DiscordClient::getInstance().fetchMessagesAsync(
	    channelId, 50,
	    [this, token, targetMessageId](const std::vector<Discord::Message> &fetched) {
		    if (!*token) {
			    return;
		    }
		    std::lock_guard<std::recursive_mutex> lock(messageMutex);
		    if (!*token) {
			    return;
		    }
		    if (!fetched.empty()) {
			    viewingOldHistory = true;
			    replaceHistory(fetched);
			    rebuildLayoutCache();
			    for (size_t i = 0; i < messages.size(); i++) {
				    if (messages[i].id == targetMessageId) {
					    selectedIndex = (int)i;
					    ensureSelectionVisible();
					    currentScrollY = targetScrollY;
					    break;
				    }
			    }
		    }
		    isLoading = false;
	    },
	    targetMessageId);
}

void MessageScreen::openPinnedMessages() {
	mediaMode = MediaMode::PINS;
	mediaItems.clear();
	mediaMessages.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus = TR("common.loading");
	mediaResults = std::make_shared<MediaResults>();
	Discord::DiscordClient::getInstance().fetchPinnedMessages(
	    channelId, [result = mediaResults](const std::vector<Discord::Message> &pins) {
		    std::lock_guard<std::mutex> lock(result->mutex);
		    for (const auto &m : pins) {
			    std::string author = m.author.global_name.empty() ? m.author.username : m.author.global_name;
			    std::string text = m.content.empty() ? "[Media]" : m.content;
			    for (char &c : text) {
				    if (c == '\n' || c == '\r') c = ' ';
			    }
			    result->items.push_back({author + ": " + text, m.id, m.channelId, false});
			    result->messages.push_back(m);
		    }
		    result->success = true;
		    result->done = true;
	    });
}

void MessageScreen::openMessageSearch(std::unique_lock<std::recursive_mutex> &lock) {
	lock.unlock();
	auto query = runKeyboard(TR("search.hint"), "", false, 100, TR("common.search"));
	lock.lock();
	if (query.button != SWKBD_BUTTON_RIGHT || query.text.empty()) {
		return;
	}
	mediaMode = MediaMode::SEARCH;
	mediaItems.clear();
	mediaMessages.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus = TR("common.loading");
	mediaResults = std::make_shared<MediaResults>();
	Discord::DiscordClient::getInstance().searchMessages(
	    guildId, channelId, query.text, [result = mediaResults](const std::vector<Discord::Message> &hits) {
		    std::lock_guard<std::mutex> lock(result->mutex);
		    for (const auto &m : hits) {
			    std::string author = m.author.global_name.empty() ? m.author.username : m.author.global_name;
			    std::string text = m.content.empty() ? "[Media]" : m.content;
			    for (char &c : text) {
				    if (c == '\n' || c == '\r') c = ' ';
			    }
			    result->items.push_back({author + ": " + text, m.id, m.channelId, false});
			    result->messages.push_back(m);
		    }
		    result->success = true;
		    result->done = true;
	    });
}

void MessageScreen::openMemberList() {
	mediaMode = MediaMode::MEMBERS;
	mediaItems.clear();
	mediaMessages.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus.clear();

	auto &client = Discord::DiscordClient::getInstance();
	client.requestGuildMemberList(guildId, "", 100);
	auto members = client.getGuildMembers(guildId);
	std::sort(members.begin(), members.end(), [](const Discord::Member &a, const Discord::Member &b) {
		auto rank = [](Discord::UserStatus s) {
			if (s == Discord::UserStatus::ONLINE) return 0;
			if (s == Discord::UserStatus::IDLE) return 1;
			if (s == Discord::UserStatus::DND) return 2;
			return 3;
		};
		int ra = rank(a.status), rb = rank(b.status);
		if (ra != rb) return ra < rb;
		std::string na = !a.nickname.empty() ? a.nickname : (!a.globalName.empty() ? a.globalName : a.username);
		std::string nb = !b.nickname.empty() ? b.nickname : (!b.globalName.empty() ? b.globalName : b.username);
		return strcasecmp(na.c_str(), nb.c_str()) < 0;
	});
	for (const auto &m : members) {
		std::string name = !m.nickname.empty() ? m.nickname : (!m.globalName.empty() ? m.globalName : m.username);
		if (name.empty()) {
			name = m.user_id;
		}
		const char *dot = m.status == Discord::UserStatus::ONLINE ? "\u25CF "
		                  : m.status == Discord::UserStatus::IDLE ? "\u25D0 "
		                  : m.status == Discord::UserStatus::DND  ? "\u2298 "
		                                                          : "\u25CB ";
		mediaItems.push_back({std::string(dot) + name, m.user_id, m.username, false});
	}
	if (mediaItems.empty()) {
		mediaStatus = TR("common.loading");
	}
}

void MessageScreen::openForwardPicker(const std::string &srcChannelId, const std::string &srcMessageId) {
	forwardSourceChannelId = srcChannelId;
	forwardSourceMessageId = srcMessageId;
	mediaMode = MediaMode::FORWARD;
	mediaItems.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus.clear();

	auto &client = Discord::DiscordClient::getInstance();
	std::lock_guard<std::recursive_mutex> cLock(client.getMutex());
	for (const auto &dm : client.getPrivateChannels()) {
		std::string label = MessageUtils::getChannelDisplayName(dm);
		mediaItems.push_back({"@" + label, dm.id, {}, false});
	}
	if (!guildId.empty() && guildId != "DM") {
		if (const Discord::Guild *g = client.getGuildPtr(guildId)) {
			for (const auto &ch : g->channels) {
				if ((ch.type == 0 || ch.type == 5) && ch.viewable) {
					mediaItems.push_back({"#" + ch.name, ch.id, {}, false});
				}
			}
		}
	}
	if (mediaItems.empty()) {
		mediaStatus = TR("media.empty");
	}
}

void MessageScreen::openMentionPicker() {
	mediaMode = MediaMode::MENTIONS;
	mediaItems.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus.clear();

	auto &client = Discord::DiscordClient::getInstance();
	std::set<std::string> seen;
	if (!guildId.empty() && guildId != "DM") {
		client.requestGuildMemberList(guildId, "", 100);
		for (const auto &m : client.getGuildMembers(guildId)) {
			if (!seen.insert(m.user_id).second) continue;
			std::string name = !m.nickname.empty() ? m.nickname : (!m.globalName.empty() ? m.globalName : m.username);
			if (!name.empty()) {
				mediaItems.push_back({"@" + name, m.user_id, {}, false});
			}
		}
	}
	for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
		if (it->author.id.empty() || !seen.insert(it->author.id).second) continue;
		std::string name = it->author.global_name.empty() ? it->author.username : it->author.global_name;
		mediaItems.push_back({"@" + name, it->author.id, {}, false});
	}
	if (mediaItems.empty()) {
		mediaStatus = TR("media.empty");
	}
}

void MessageScreen::openChannelLinkPicker() {
	mediaMode = MediaMode::CHANNELS;
	mediaItems.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus.clear();

	auto &client = Discord::DiscordClient::getInstance();
	std::lock_guard<std::recursive_mutex> cLock(client.getMutex());
	if (const Discord::Guild *g = client.getGuildPtr(guildId)) {
		for (const auto &ch : g->channels) {
			if (ch.type != 4 && ch.viewable) {
				mediaItems.push_back({"#" + ch.name, ch.id, {}, false});
			}
		}
	}
	if (mediaItems.empty()) {
		mediaStatus = TR("media.empty");
	}
}

void MessageScreen::openPollCreator() {
	pollDraftQuestion.clear();
	pollDraftAnswers = {"", ""};
	pollDraftDurationIdx = 3;
	pollDraftMulti = false;
	mediaMode = MediaMode::POLL_CREATOR;
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus.clear();
	rebuildPollCreatorItems();
}

void MessageScreen::rebuildPollCreatorItems() {
	static const char *DUR_LABELS[] = {"1h", "4h", "8h", "24h", "72h", "1w"};
	mediaItems.clear();
	mediaItems.push_back({TR("poll.create.question") + ": " +
	                          (pollDraftQuestion.empty() ? "..." : pollDraftQuestion),
	                      "question", {}, false});
	for (size_t i = 0; i < pollDraftAnswers.size(); i++) {
		std::string lbl = Core::I18n::format(TR("poll.create.answer"), std::to_string(i + 1)) + ": " +
		                  (pollDraftAnswers[i].empty() ? "..." : pollDraftAnswers[i]);
		mediaItems.push_back({lbl, "ans:" + std::to_string(i), {}, false});
	}
	if (pollDraftAnswers.size() < 6) {
		mediaItems.push_back({TR("poll.create.add_answer"), "add_answer", {}, false});
	}
	mediaItems.push_back({TR("poll.create.duration") + ": " + DUR_LABELS[pollDraftDurationIdx], "duration", {}, false});
	mediaItems.push_back({TR("poll.create.multi") + ": " + TR(pollDraftMulti ? "common.yes" : "common.no"), "multi", {},
	                      false});
	mediaItems.push_back({TR("poll.create.send"), "submit", {}, false});
	mediaIndex = std::clamp(mediaIndex, 0, std::max(0, (int)mediaItems.size() - 1));
}

void MessageScreen::openUserProfile(const Discord::User &user) {
	profileTargetUser = user;
	profileTargetGuildId = (guildId != "DM") ? guildId : "";
	mediaMode = MediaMode::PROFILE;
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus.clear();
	mediaItems.clear();

	auto &client = Discord::DiscordClient::getInstance();
	std::string selfId = client.getCurrentUser().id;
	if (user.id != selfId) {
		mediaItems.push_back({TR("friends.message"), "dm", {}, false});
		int rel = client.getRelationshipType(user.id);
		if (rel == 1) {
			mediaItems.push_back({TR("friends.remove"), "remove_friend", {}, false});
		} else if (rel == 3) {
			mediaItems.push_back({TR("friends.accept"), "accept_friend", {}, false});
		} else if (rel == 0) {
			mediaItems.push_back({TR("friends.add"), "add_friend", {}, false});
		}
		if (rel == 2) {
			mediaItems.push_back({TR("friends.unblock"), "unblock", {}, false});
		} else {
			mediaItems.push_back({TR("friends.block"), "block", {}, false});
		}
		if (!profileTargetGuildId.empty()) {
			if (client.hasGuildPermission(profileTargetGuildId, Discord::Permissions::MANAGE_ROLES)) {
				mediaItems.push_back({TR("mod.manage_roles"), "manage_roles", {}, false});
			}
			if (client.hasGuildPermission(profileTargetGuildId, Discord::Permissions::MODERATE_MEMBERS)) {
				mediaItems.push_back({TR("mod.timeout_10m"), "timeout_10m", {}, false});
			}
			if (client.hasGuildPermission(profileTargetGuildId, Discord::Permissions::KICK_MEMBERS)) {
				mediaItems.push_back({TR("mod.kick"), "kick", {}, false});
			}
			if (client.hasGuildPermission(profileTargetGuildId, Discord::Permissions::BAN_MEMBERS)) {
				mediaItems.push_back({TR("mod.ban"), "ban", {}, false});
			}
		}
	}
	auto token = aliveToken;
	client.fetchFullUserProfile(user.id, profileTargetGuildId,
	                            [token](const Discord::UserProfile &, bool) {
		                            if (*token) {
			                            Utils::requestRedraw();
		                            }
	                            });
}

void MessageScreen::openEmojiPicker(bool composing, bool serverTab) {
	composingEmoji = composing;
	bottomMode = BottomScreenMode::EMOJI_PICKER;
	auto &client = Discord::DiscordClient::getInstance();
	if (expressionGuildId.empty()) {
		if (client.getGuildPtr(guildId)) {
			expressionGuildId = guildId;
		} else if (!client.getGuilds().empty()) {
			expressionGuildId = client.getGuilds().front().id;
		}
	}
	const auto *guild = client.getGuildPtr(expressionGuildId);
	emojiPicker->open(guild ? guild->name : "", serverTab, client.getGuilds().size() > 1);
	loadGuildExpressions();
}

void MessageScreen::chooseExpressionGuild() {
	const auto &guilds = Discord::DiscordClient::getInstance().getGuilds();
	if (guilds.size() < 2) {
		return;
	}
	mediaItems.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus.clear();
	for (const auto &guild : guilds) {
		mediaItems.push_back({guild.name, guild.id, {}});
	}
	std::sort(mediaItems.begin(), mediaItems.end(), [](const MediaItem &a, const MediaItem &b) {
		return strcasecmp(a.label.c_str(), b.label.c_str()) < 0;
	});
	mediaMode = MediaMode::EXPRESSION_GUILDS;
}

void MessageScreen::loadGuildExpressions() {
	if (expressionGuildId.empty()) {
		return;
	}
	auto &client = Discord::DiscordClient::getInstance();
	guildExpressions = std::make_shared<GuildExpressions>();
	client.fetchGuildEmojis(expressionGuildId, [result = guildExpressions](std::vector<Discord::Emoji> items, bool success) {
		std::lock_guard<std::mutex> lock(result->mutex);
		result->emoji = std::move(items);
		result->emojiLoaded = success;
		--result->pending;
	});
	client.fetchGuildStickers(expressionGuildId, [result = guildExpressions](std::vector<Discord::Sticker> items, bool success) {
		std::lock_guard<std::mutex> lock(result->mutex);
		result->stickers = std::move(items);
		result->stickersLoaded = success;
		--result->pending;
	});
}

void MessageScreen::updateGuildExpressions() {
	if (auto result = guildExpressions) {
		std::lock_guard<std::mutex> lock(result->mutex);
		if (result->pending == 0) {
			emojiPicker->setGuildItems(std::move(result->emoji), std::move(result->stickers),
			                           result->emojiLoaded, result->stickersLoaded);
			guildExpressions.reset();
		}
	}
}

void MessageScreen::openGifSearch(std::unique_lock<std::recursive_mutex> &lock) {
	lock.unlock();
	auto query = runKeyboard(TR("media.search"), "", false, 80, TR("media.search_button"));
	lock.lock();
	if (query.button != SWKBD_BUTTON_RIGHT || query.text.empty()) {
		return;
	}

	mediaMode = MediaMode::GIFS;
	mediaItems.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus = TR("common.loading");
	mediaResults = std::make_shared<MediaResults>();
	Discord::DiscordClient::getInstance().searchGifs(
	    query.text, [result = mediaResults](std::vector<Discord::GifResult> gifs, bool success) {
		    std::lock_guard<std::mutex> lock(result->mutex);
		    for (auto &gif : gifs) {
			    if (gif.title.empty()) {
				    gif.title = "GIF " + std::to_string(result->items.size() + 1);
			    }
			    result->items.push_back({std::move(gif.title), std::move(gif.url), std::move(gif.previewUrl), {}});
		    }
		    result->success = success;
		    result->done = true;
	    });
}

void MessageScreen::browseFiles(const std::string &directory) {
	mediaMode = MediaMode::FILES;
	mediaDirectory = directory;
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaItems.clear();
	mediaStatus.clear();

	const std::string root = "sdmc:/";
	if (directory != root) {
		const auto parent = directory.rfind('/', directory.size() - 2);
		mediaItems.push_back({"../", directory.substr(0, parent + 1), {}, true});
	}
	const size_t firstEntry = mediaItems.size();
	DIR *dir = opendir(directory.c_str());
	if (!dir) {
		mediaStatus = TR("media.directory_error");
		return;
	}
	while (const auto *entry = readdir(dir)) {
		std::string name = entry->d_name;
		if (name.empty() || name.front() == '.') {
			continue;
		}
		std::string path = directory + name;
		// The app's private directory may contain credentials.
		if (strcasecmp(path.c_str(), CONFIG_DIR_PATH) == 0) {
			continue;
		}
		struct stat info {};
		if (stat(path.c_str(), &info) != 0) {
			continue;
		}
		if (S_ISDIR(info.st_mode)) {
			mediaItems.push_back({name + "/", path + "/", {}, true});
		} else if (S_ISREG(info.st_mode)) {
			mediaItems.push_back({std::move(name), std::move(path), {}, {}});
		}
	}
	closedir(dir);

	std::sort(mediaItems.begin() + firstEntry, mediaItems.end(), [](const MediaItem &a, const MediaItem &b) {
		if (a.directory != b.directory) {
			return a.directory;
		}
		return strcasecmp(a.label.c_str(), b.label.c_str()) < 0;
	});
	if (mediaItems.size() == firstEntry) {
		mediaStatus = TR("media.empty_folder");
	}
}

void MessageScreen::updateMedia(u32 kDown, u32 kHeld, std::unique_lock<std::recursive_mutex> &lock) {
	if (mediaMode == MediaMode::VOICE_RECORD) {
		updateVoiceRecorder();
		if (kDown & KEY_B) {
			stopVoiceRecording(false);
			openComposer();
			return;
		}
		if (kDown & KEY_A) {
			if (voiceRecording) {
				stopVoiceRecording(true);
			} else {
				voiceRecordedReady = false;
				voiceRecordOgg.clear();
				voiceRecordPeaks.clear();
				voiceRecordDuration = 0.0;
				voiceRecorder = std::make_unique<Discord::VoiceCapture>();
				if (voiceRecorder->start()) {
					voiceOggWriter = std::make_unique<Utils::OggOpus::Writer>(16000, 1);
					voiceRecording = true;
					voiceRecordStartMs = osGetTime();
					mediaStatus = TR("voice_msg.recording");
				} else {
					voiceRecorder.reset();
					mediaStatus = TR("voice_msg.mic_error");
					ScreenManager::getInstance().showToast(TR("voice_msg.mic_error"));
				}
			}
			Utils::requestRedraw();
			return;
		}
		if (kDown & KEY_Y) {
			if (voiceRecording) {
				stopVoiceRecording(true);
			}
			if (voiceRecordedReady && !voiceRecordOgg.empty()) {
				sendRecordedVoiceMessage();
			}
			return;
		}
		return;
	}

	if (kDown & KEY_B) {
		mediaResults.reset();
		if (mediaMode == MediaMode::MENU || mediaMode == MediaMode::PLAYBACK ||
		    mediaMode == MediaMode::EXPRESSION_GUILDS || mediaMode == MediaMode::FORWARD ||
		    mediaMode == MediaMode::PROFILE || mediaMode == MediaMode::REACTIONS) {
			mediaMode = MediaMode::CLOSED;
			mediaItems.clear();
		} else if (mediaMode == MediaMode::MEMBER_ROLES) {
			openUserProfile(profileTargetUser);
		} else if (mediaMode == MediaMode::PINS || mediaMode == MediaMode::SEARCH || mediaMode == MediaMode::MEMBERS ||
		           mediaMode == MediaMode::GROUP_MEMBERS || mediaMode == MediaMode::GROUP_ADD_MEMBER) {
			openChannelTools();
		} else if (mediaMode == MediaMode::FILES && mediaDirectory != "sdmc:/") {
			const auto parent = mediaItems.front().value;
			browseFiles(parent);
		} else {
			queuedUploadPaths.clear();
			openComposer();
		}
		return;
	}

	if (auto result = mediaResults) {
		std::lock_guard<std::mutex> resultLock(result->mutex);
		if (result->done) {
			mediaItems = std::move(result->items);
			mediaMessages = std::move(result->messages);
			if (mediaMode == MediaMode::GIFS && !gifFavoritesTab) {
				cachedRemoteGifs = mediaItems;
			}
			if (!result->success) {
				mediaStatus = TR("media.load_error");
			} else if (mediaItems.empty()) {
				mediaStatus = mediaMode == MediaMode::PINS             ? TR("pins.empty")
				              : mediaMode == MediaMode::SEARCH         ? TR("search.empty")
				              : mediaMode == MediaMode::SLASH_COMMANDS ? TR("slash.empty")
				              : mediaMode == MediaMode::REACTIONS      ? TR("reactions.empty")
				                                                       : TR("media.empty");
			} else {
				mediaStatus.clear();
			}
			mediaResults.reset();
		}
	}

	// Refresh member list automatically as GUILD_MEMBERS_CHUNK arrives
	if (mediaMode == MediaMode::MEMBERS && Discord::DiscordClient::getInstance().consumeGuildDataDirty()) {
		int prevIdx = mediaIndex;
		int prevFirst = mediaFirst;
		openMemberList();
		mediaIndex = std::clamp(prevIdx, 0, std::max(0, (int)mediaItems.size() - 1));
		mediaFirst = std::clamp(prevFirst, 0, std::max(0, (int)mediaItems.size() - 1));
	}

	if (mediaMode == MediaMode::GIFS) {
		if (kDown & (KEY_L | KEY_R)) {
			gifFavoritesTab = !gifFavoritesTab;
			mediaIndex = mediaFirst = 0;
			if (gifFavoritesTab) {
				loadFavoriteGifItems();
			} else {
				mediaItems = cachedRemoteGifs;
				mediaStatus = mediaItems.empty() ? TR("media.empty") : "";
			}
			return;
		}
		if ((kDown & KEY_X) && !mediaItems.empty() && mediaIndex >= 0 && mediaIndex < (int)mediaItems.size()) {
			const auto &g = mediaItems[mediaIndex];
			bool added = Config::getInstance().toggleFavoriteGif(g.label, g.value, g.previewUrl);
			ScreenManager::getInstance().showToast(TR(added ? "gifs.favorited" : "gifs.unfavorited"));
			if (gifFavoritesTab) {
				loadFavoriteGifItems();
				mediaIndex = std::clamp(mediaIndex, 0, std::max(0, (int)mediaItems.size() - 1));
			}
			return;
		}
		if (kDown & KEY_Y) {
			gifFavoritesTab = false;
			openGifSearch(lock);
			return;
		}
	}
	if (mediaMode == MediaMode::FILES) {
		if ((kDown & KEY_X) && !mediaItems.empty() && mediaIndex >= 0 && mediaIndex < (int)mediaItems.size()) {
			const auto &f = mediaItems[mediaIndex];
			if (!f.directory) {
				auto it = std::find(queuedUploadPaths.begin(), queuedUploadPaths.end(), f.value);
				if (it != queuedUploadPaths.end()) {
					queuedUploadPaths.erase(it);
				} else if (queuedUploadPaths.size() < 4) {
					queuedUploadPaths.push_back(f.value);
				} else {
					ScreenManager::getInstance().showToast(TR("files.queue_max"));
				}
				mediaStatus = queuedUploadPaths.empty()
				                  ? ""
				                  : Core::I18n::format(TR("files.queued_count"),
				                                       std::to_string(queuedUploadPaths.size()));
			}
			return;
		}
		if ((kDown & KEY_Y) && !queuedUploadPaths.empty()) {
			auto paths = queuedUploadPaths;
			queuedUploadPaths.clear();
			uploadFiles(paths, lock);
			return;
		}
	}
	if (mediaMode == MediaMode::REACTIONS && !reactionTargetList.empty()) {
		if (kDown & KEY_L) {
			int next = (reactionTabIndex + (int)reactionTargetList.size() - 1) % (int)reactionTargetList.size();
			loadReactionUsersTab(next);
			return;
		}
		if (kDown & KEY_R) {
			int next = (reactionTabIndex + 1) % (int)reactionTargetList.size();
			loadReactionUsersTab(next);
			return;
		}
	}
	if (mediaMode == MediaMode::GROUP_MEMBERS && (kDown & KEY_X) && !mediaItems.empty()) {
		std::string uid = mediaItems[mediaIndex].value;
		auto &client = Discord::DiscordClient::getInstance();
		if (!uid.empty() && uid != client.getCurrentUser().id) {
			auto token = aliveToken;
			client.removeGroupDMRecipient(channelId, uid, [this, token](bool ok) {
				ScreenManager::getInstance().showToast(TR(ok ? "group_dm.member_removed" : "common.error"));
				if (ok && *token) {
					openGroupMembers();
				}
			});
		}
		return;
	}
	if (mediaMode == MediaMode::SEARCH && (kDown & KEY_Y)) {
		openMessageSearch(lock);
		return;
	}
	if (mediaMode == MediaMode::PINS && (kDown & KEY_X) && !mediaItems.empty()) {
		auto &client = Discord::DiscordClient::getInstance();
		if (channelType == 1 || channelType == 3 || client.canManageMessages(channelId)) {
			std::string mid = mediaItems[mediaIndex].value;
			auto token = aliveToken;
			client.unpinMessage(channelId, mid, [this, token](bool ok) {
				ScreenManager::getInstance().showToast(TR(ok ? "message.unpinned" : "message.pin_failed"));
				if (ok && *token) {
					openPinnedMessages();
				}
			});
		}
		return;
	}
	if (mediaItems.empty()) {
		return;
	}

	const u32 direction = kHeld & (KEY_UP | KEY_DOWN);
	if (!direction || (kDown & direction)) {
		keyRepeatTimer = 0;
	}
	const bool repeat = direction && ++keyRepeatTimer >= REPEAT_INITIAL_DELAY &&
	                    (keyRepeatTimer - REPEAT_INITIAL_DELAY) % REPEAT_INTERVAL == 0;
	bool activate = (kDown & KEY_A) != 0;
	if ((kDown & direction) || repeat) {
		mediaTapIndex = -1;
		const int step = (direction & KEY_UP) ? -1 : 1;
		mediaIndex = std::clamp(mediaIndex + step, 0, (int)mediaItems.size() - 1);
	} else if (kDown & KEY_TOUCH) {
		touchPosition touch;
		hidTouchRead(&touch);
		if (mediaMode == MediaMode::PROFILE) {
			float startY = 148.0f;
			if (touch.px >= 12 && touch.px <= 308 && touch.py >= startY && touch.py < startY + 3 * 23.0f) {
				int tapped = mediaFirst + (int)((touch.py - startY) / 23.0f);
				if (tapped >= 0 && tapped < (int)mediaItems.size()) {
					mediaIndex = tapped;
					activate = true;
				}
			}
		} else {
			const float rowEnd = mediaMode == MediaMode::GIFS ? 175.0f : 310.0f;
			if (touch.px >= 10 && touch.px < rowEnd && touch.py >= MEDIA_ROW_Y &&
			    touch.py < MEDIA_ROW_Y + MEDIA_ROWS * MEDIA_ROW_H) {
				const int tapped = mediaFirst + (int)((touch.py - MEDIA_ROW_Y) / MEDIA_ROW_H);
				if (tapped < (int)mediaItems.size()) {
					mediaIndex = tapped;
					activate = mediaMode == MediaMode::MENU || mediaMode == MediaMode::TOOLS ||
					           mediaMode == MediaMode::POLL_CREATOR || mediaTapIndex == tapped;
					mediaTapIndex = activate ? -1 : tapped;
				}
			}
		}
	}
	const int visRows = (mediaMode == MediaMode::PROFILE) ? 3 : MEDIA_ROWS;
	mediaFirst = std::clamp(mediaFirst, std::max(0, mediaIndex - visRows + 1), mediaIndex);
	if (activate) {
		const auto item = mediaItems[mediaIndex];
		selectMediaItem(item, lock);
	}
}

void MessageScreen::selectMediaItem(const MediaItem &item, std::unique_lock<std::recursive_mutex> &lock) {
	auto &client = Discord::DiscordClient::getInstance();
	switch (mediaMode) {
	case MediaMode::MENU:
		if (item.value == "gifs") {
			openGifPicker();
		} else if (item.value == "emoji") {
			mediaMode = MediaMode::CLOSED;
			openEmojiPicker(true, true);
		} else if (item.value == "files") {
			queuedUploadPaths.clear();
			browseFiles("sdmc:/");
		} else if (item.value == "camera") {
			openCameraCapture();
		} else if (item.value == "voice_msg") {
			openVoiceRecorder();
		} else if (item.value == "slash") {
			openSlashCommands();
		} else if (item.value == "mention") {
			openMentionPicker();
		} else if (item.value == "channel_link") {
			openChannelLinkPicker();
		} else if (item.value == "poll") {
			openPollCreator();
		} else if (item.value == "tools") {
			openChannelTools();
		}
		break;
	case MediaMode::TOOLS:
		if (item.value == "jump_present") {
			mediaMode = MediaMode::CLOSED;
			jumpToPresent();
		} else if (item.value == "pins") {
			openPinnedMessages();
		} else if (item.value == "search") {
			openMessageSearch(lock);
		} else if (item.value == "group_members") {
			openGroupMembers();
		} else if (item.value == "group_add") {
			openGroupAddMember();
		} else if (item.value == "group_rename") {
			lock.unlock();
			auto res = runKeyboard(TR("group_dm.rename_hint"), channelName, false, 100);
			lock.lock();
			if (res.button == SWKBD_BUTTON_RIGHT) {
				mediaMode = MediaMode::CLOSED;
				auto token = aliveToken;
				std::string newName = res.text;
				client.renameGroupDM(channelId, newName, [this, token, newName](bool ok) {
					ScreenManager::getInstance().showToast(TR(ok ? "group_dm.renamed" : "common.error"));
					if (ok && *token && !newName.empty()) {
						channelName = newName;
						truncatedChannelName = getTruncatedRichText(channelName, 310.0f - 56.0f, 0.55f, 0.55f);
					}
				});
			}
		} else if (item.value == "members") {
			openMemberList();
		} else if (item.value == "threads") {
			mediaMode = MediaMode::CLOSED;
			ScreenManager::getInstance().setForumChannelId(channelId);
			ScreenManager::getInstance().pushScreen(ScreenType::FORUM_CHANNEL);
		} else if (item.value == "create_thread") {
			lock.unlock();
			auto titleRes = runKeyboard(TR("thread.title_hint"), "", false, 100);
			lock.lock();
			if (titleRes.button == SWKBD_BUTTON_RIGHT && !titleRes.text.empty()) {
				mediaMode = MediaMode::CLOSED;
				auto token = aliveToken;
				client.createThread(channelId, titleRes.text, "", "", [token](const Discord::Channel &th, bool ok) {
					if (!*token) return;
					if (ok && !th.id.empty()) {
						ScreenManager::getInstance().showToast(TR("thread.created"));
						Discord::DiscordClient::getInstance().setSelectedChannelId(th.id);
						ScreenManager::getInstance().pushScreen(ScreenType::MESSAGES);
					} else {
						ScreenManager::getInstance().showToast(TR("thread.create_failed"));
					}
				});
			}
		} else if (item.value == "invite") {
			mediaMode = MediaMode::CLOSED;
			client.createInvite(channelId, 86400, [](const std::string &code, bool ok) {
				if (ok && !code.empty()) {
					ScreenManager::getInstance().showToast(Core::I18n::format(TR("invite.created"), code));
				} else {
					ScreenManager::getInstance().showToast(TR("invite.failed"));
				}
			});
		} else if (item.value == "change_nick") {
			lock.unlock();
			auto res = runKeyboard(TR("server.nick_hint"), "", false, 32);
			lock.lock();
			if (res.button == SWKBD_BUTTON_RIGHT) {
				mediaMode = MediaMode::CLOSED;
				client.updateMyServerNickname(guildId, res.text, [](bool ok) {
					ScreenManager::getInstance().showToast(TR(ok ? "server.nick_updated" : "server.nick_failed"));
				});
			}
		} else if (item.value == "edit_topic") {
			lock.unlock();
			auto res = runKeyboard(TR("channel.topic_hint"), channelTopic, true, 500);
			lock.lock();
			if (res.button == SWKBD_BUTTON_RIGHT) {
				mediaMode = MediaMode::CLOSED;
				auto token = aliveToken;
				std::string newTopic = res.text;
				client.editChannelTopic(channelId, newTopic, [this, token, newTopic](bool ok) {
					ScreenManager::getInstance().showToast(TR(ok ? "channel.topic_updated" : "common.error"));
					if (ok && *token) {
						channelTopic = newTopic;
					}
				});
			}
		}
		break;
	case MediaMode::PINS:
	case MediaMode::SEARCH: {
		std::string targetCh = item.previewUrl.empty() ? channelId : item.previewUrl;
		std::string targetMsg = item.value;
		mediaMode = MediaMode::CLOSED;
		jumpToMessage(targetCh, targetMsg);
		break;
	}
	case MediaMode::MEMBERS: {
		Discord::User u;
		u.id = item.value;
		u.username = item.previewUrl;
		for (const auto &m : client.getGuildMembers(guildId)) {
			if (m.user_id == item.value) {
				u.username = m.username;
				u.global_name = m.globalName;
				u.avatar = m.avatar;
				u.status = m.status;
				u.customStatus = m.customStatus;
				break;
			}
		}
		openUserProfile(u);
		break;
	}
	case MediaMode::FORWARD:
		mediaMode = MediaMode::CLOSED;
		client.forwardMessage(item.value, forwardSourceChannelId, forwardSourceMessageId, [](bool ok) {
			ScreenManager::getInstance().showToast(TR(ok ? "message.forwarded_ok" : "message.forward_failed"));
		});
		break;
	case MediaMode::MENTIONS: {
		std::string tag = "<@" + item.value + "> ";
		channelDrafts[channelId] += tag;
		mediaMode = MediaMode::CLOSED;
		lock.unlock();
		openKeyboard();
		lock.lock();
		break;
	}
	case MediaMode::CHANNELS: {
		std::string tag = "<#" + item.value + "> ";
		channelDrafts[channelId] += tag;
		mediaMode = MediaMode::CLOSED;
		lock.unlock();
		openKeyboard();
		lock.lock();
		break;
	}
	case MediaMode::POLL_CREATOR: {
		static const int DUR_HOURS[] = {1, 4, 8, 24, 72, 168};
		if (item.value == "question") {
			lock.unlock();
			auto res = runKeyboard(TR("poll.create.question_hint"), pollDraftQuestion, false, 200);
			lock.lock();
			if (res.button == SWKBD_BUTTON_RIGHT) {
				pollDraftQuestion = res.text;
				rebuildPollCreatorItems();
			}
		} else if (item.value.rfind("ans:", 0) == 0) {
			size_t idx = (size_t)atoi(item.value.c_str() + 4);
			if (idx < pollDraftAnswers.size()) {
				lock.unlock();
				auto res = runKeyboard(TR("poll.create.answer_hint"), pollDraftAnswers[idx], false, 55);
				lock.lock();
				if (res.button == SWKBD_BUTTON_RIGHT) {
					pollDraftAnswers[idx] = res.text;
					rebuildPollCreatorItems();
				}
			}
		} else if (item.value == "add_answer") {
			if (pollDraftAnswers.size() < 6) {
				pollDraftAnswers.push_back("");
				rebuildPollCreatorItems();
			}
		} else if (item.value == "duration") {
			pollDraftDurationIdx = (pollDraftDurationIdx + 1) % 6;
			rebuildPollCreatorItems();
		} else if (item.value == "multi") {
			pollDraftMulti = !pollDraftMulti;
			rebuildPollCreatorItems();
		} else if (item.value == "submit") {
			std::vector<std::string> validAnswers;
			for (const auto &a : pollDraftAnswers) {
				if (!a.empty()) validAnswers.push_back(a);
			}
			if (pollDraftQuestion.empty() || validAnswers.size() < 2) {
				ScreenManager::getInstance().showToast(TR("poll.create.need_fields"));
			} else {
				mediaMode = MediaMode::CLOSED;
				client.createPoll(channelId, pollDraftQuestion, validAnswers, DUR_HOURS[pollDraftDurationIdx],
				                  pollDraftMulti, [](const Discord::Message &, bool ok, int) {
					                  if (!ok) {
						                  ScreenManager::getInstance().showToast(TR("poll.create.failed"));
					                  }
				                  });
			}
		}
		break;
	}
	case MediaMode::PROFILE: {
		auto token = aliveToken;
		if (item.value == "dm") {
			mediaMode = MediaMode::CLOSED;
			client.openOrCreateDM(profileTargetUser.id, [token](const Discord::Channel &ch, bool ok) {
				if (!*token || !ok || ch.id.empty()) {
					ScreenManager::getInstance().showToast(TR("common.error"));
					return;
				}
				auto &dc = Discord::DiscordClient::getInstance();
				dc.setSelectedGuildId("DM");
				dc.setSelectedChannelId(ch.id);
				ScreenManager::getInstance().setSelectedGuildId("DM");
				ScreenManager::getInstance().pushScreen(ScreenType::MESSAGES);
			});
		} else if (item.value == "add_friend") {
			client.sendFriendRequest(profileTargetUser.username, [](bool ok) {
				ScreenManager::getInstance().showToast(TR(ok ? "friends.request_sent" : "friends.request_failed"));
			});
			mediaMode = MediaMode::CLOSED;
		} else if (item.value == "accept_friend") {
			client.acceptFriendRequest(profileTargetUser.id, [](bool ok) {
				ScreenManager::getInstance().showToast(TR(ok ? "friends.accepted" : "common.error"));
			});
			mediaMode = MediaMode::CLOSED;
		} else if (item.value == "remove_friend" || item.value == "unblock") {
			bool wasBlock = (item.value == "unblock");
			client.removeRelationship(profileTargetUser.id, [wasBlock](bool ok) {
				ScreenManager::getInstance().showToast(
				    TR(ok ? (wasBlock ? "friends.unblocked" : "friends.removed") : "common.error"));
			});
			mediaMode = MediaMode::CLOSED;
		} else if (item.value == "block") {
			client.blockUser(profileTargetUser.id, [](bool ok) {
				ScreenManager::getInstance().showToast(TR(ok ? "friends.blocked" : "common.error"));
			});
			mediaMode = MediaMode::CLOSED;
		} else if (item.value == "manage_roles") {
			openMemberRoles(profileTargetUser);
		} else if (item.value == "timeout_10m") {
			client.timeoutMember(profileTargetGuildId, profileTargetUser.id, 10, [](bool ok) {
				ScreenManager::getInstance().showToast(TR(ok ? "mod.timeout_ok" : "mod.action_failed"));
			});
			mediaMode = MediaMode::CLOSED;
		} else if (item.value == "kick") {
			client.kickMember(profileTargetGuildId, profileTargetUser.id, [](bool ok) {
				ScreenManager::getInstance().showToast(TR(ok ? "mod.kick_ok" : "mod.action_failed"));
			});
			mediaMode = MediaMode::CLOSED;
		} else if (item.value == "ban") {
			client.banMember(profileTargetGuildId, profileTargetUser.id, [](bool ok) {
				ScreenManager::getInstance().showToast(TR(ok ? "mod.ban_ok" : "mod.action_failed"));
			});
			mediaMode = MediaMode::CLOSED;
		}
		break;
	}
	case MediaMode::GIFS:
		if (client.canSendMessage(channelId)) {
			mediaMode = MediaMode::CLOSED;
			// Share the GIF itself when search provides a downloadable rendition.
			sendComposedMessage(item.previewUrl.empty() ? item.value : item.previewUrl);
		} else {
			ScreenManager::getInstance().showToast(TR("message.no_permission"));
		}
		break;
	case MediaMode::FILES:
		if (item.directory) {
			browseFiles(item.value);
		} else if (!queuedUploadPaths.empty()) {
			auto paths = queuedUploadPaths;
			if (std::find(paths.begin(), paths.end(), item.value) == paths.end() && paths.size() < 4) {
				paths.push_back(item.value);
			}
			queuedUploadPaths.clear();
			uploadFiles(paths, lock);
		} else {
			uploadFile(item.value, item.label, lock);
		}
		break;
	case MediaMode::SLASH_COMMANDS: {
		for (const auto &cmd : slashCommands) {
			if (cmd.id == item.value) {
				executeSlashCommand(cmd, lock);
				break;
			}
		}
		break;
	}
	case MediaMode::REACTIONS:
	case MediaMode::GROUP_MEMBERS: {
		Discord::User u;
		u.id = item.value;
		u.username = item.previewUrl.empty() ? item.label : item.previewUrl;
		openUserProfile(u);
		break;
	}
	case MediaMode::GROUP_ADD_MEMBER: {
		std::string uid = item.value;
		mediaMode = MediaMode::CLOSED;
		client.addGroupDMRecipient(channelId, uid, [](bool ok) {
			ScreenManager::getInstance().showToast(TR(ok ? "group_dm.member_added" : "common.error"));
		});
		break;
	}
	case MediaMode::MEMBER_ROLES: {
		std::string rid = item.value;
		bool currentlyHas = (item.previewUrl == "1");
		auto token = aliveToken;
		client.toggleMemberRole(profileTargetGuildId, profileTargetUser.id, rid, !currentlyHas,
		                        [this, token, currentlyHas](bool ok) {
			                        ScreenManager::getInstance().showToast(
			                            TR(ok ? (currentlyHas ? "mod.role_removed" : "mod.role_added")
			                                  : "mod.action_failed"));
			                        if (ok && *token) {
				                        openMemberRoles(profileTargetUser);
			                        }
		                        });
		break;
	}
	case MediaMode::VOICE_RECORD:
		break;
	case MediaMode::EXPRESSION_GUILDS:
		mediaMode = MediaMode::CLOSED;
		if (item.value != expressionGuildId) {
			expressionGuildId = item.value;
			emojiPicker->setGuildItems({}, {}, false, false);
			openEmojiPicker(composingEmoji, true);
		}
		break;
	case MediaMode::PLAYBACK:
		mediaMode = MediaMode::CLOSED;
		mediaPlayer = std::make_unique<MediaPlayer>(item.value, item.label, item.previewUrl);
		break;
	case MediaMode::CLOSED:
		break;
	}
}

void MessageScreen::uploadFile(const std::string &path, const std::string &name,
                              std::unique_lock<std::recursive_mutex> &lock) {
	auto &client = Discord::DiscordClient::getInstance();
	auto &screens = ScreenManager::getInstance();
	if (uploadResult) {
		screens.showToast(TR("media.uploading"));
		return;
	}
	struct stat info {};
	if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
		screens.showToast(TR("media.file_error"));
		return;
	}
	if (info.st_size > Network::MAX_ATTACHMENT_BYTES) {
		screens.showToast(TR("media.file_size"));
		return;
	}
	if (!client.canSendMessage(channelId)) {
		screens.showToast(TR("message.no_permission"));
		return;
	}

	lock.unlock();
	auto caption = runKeyboard(Core::I18n::format(TR("media.caption"), name), "", true, 500);
	lock.lock();
	if (caption.button != SWKBD_BUTTON_RIGHT) {
		return;
	}

	mediaMode = MediaMode::CLOSED;
	uploadResult = std::make_shared<UploadResult>();
	screens.showToast(TR("media.uploading"));
	client.sendAttachment(channelId, path, caption.text,
	                      [result = uploadResult](const Discord::Message &msg, bool success, int code) {
		                      std::lock_guard<std::mutex> resultLock(result->mutex);
		                      result->message = msg;
		                      result->success = success;
		                      result->code = code;
		                      result->done = true;
	                      });
}

void MessageScreen::finishUpload() {
	if (auto result = uploadResult) {
		std::lock_guard<std::mutex> lock(result->mutex);
		if (!result->done) {
			return;
		}
		if (result->success && !result->message.id.empty()) {
			onMessageCreate(result->message);
		}
		const auto status = result->success ? "media.uploaded"
		                   : result->code == 413 ? "media.file_size"
		                   : result->code == 403 ? "media.upload_permission"
		                                         : "media.upload_error";
		ScreenManager::getInstance().showToast(TR(status));
		uploadResult.reset();
	}
}

void MessageScreen::renderMedia() {
	if (mediaMode == MediaMode::PROFILE) {
		auto &client = Discord::DiscordClient::getInstance();
		Discord::UserProfile prof = client.getUserProfile(profileTargetUser.id);
		u32 bannerCol = ScreenManager::colorAccent();
		if (prof.accentColor > 0) {
			bannerCol = C2D_Color32((prof.accentColor >> 16) & 0xFF, (prof.accentColor >> 8) & 0xFF,
			                        prof.accentColor & 0xFF, 255);
		}
		C2D_DrawRectSolid(0, 0, 0.5f, 320, 32, bannerCol);
		drawText(12, 8, 0.55f, 0.48f, 0.48f, ScreenManager::colorWhite(), TR("profile.title"));

		C3D_Tex *avTex = Discord::AvatarCache::getInstance().getAvatar(
		    profileTargetUser.id, profileTargetUser.avatar, profileTargetUser.discriminator);
		if (avTex) {
			Tex3DS_SubTexture sub = {(u16)avTex->width, (u16)avTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
			C2D_Image img = {avTex, &sub};
			C2D_DrawImageAt(img, 12.0f, 38.0f, 0.52f, nullptr, 36.0f / avTex->width, 36.0f / avTex->height);
		} else {
			Discord::AvatarCache::getInstance().prefetchAvatar(
			    profileTargetUser.id, profileTargetUser.avatar, profileTargetUser.discriminator);
		}

		std::string disp = !prof.guildNickname.empty()
		                       ? prof.guildNickname
		                       : (profileTargetUser.global_name.empty() ? profileTargetUser.username
		                                                                : profileTargetUser.global_name);
		drawRichText(56.0f, 38.0f, 0.55f, 0.46f, 0.46f, ScreenManager::colorText(),
		             getTruncatedRichText(disp, 252.0f, 0.46f, 0.46f));
		std::string handle = "@" + profileTargetUser.username;
		if (!prof.pronouns.empty()) {
			handle += " \u2022 " + prof.pronouns;
		}
		if (prof.mutualGuildCount > 0) {
			handle += " \u2022 " + std::to_string(prof.mutualGuildCount) + " mutual";
		}
		drawRichText(56.0f, 55.0f, 0.55f, 0.34f, 0.34f, ScreenManager::colorTextMuted(),
		             getTruncatedRichText(handle, 252.0f, 0.34f, 0.34f));

		float y = 78.0f;
		std::string cs = client.getUserCustomStatus(profileTargetUser.id);
		if (!cs.empty()) {
			drawRichText(12.0f, y, 0.55f, 0.34f, 0.34f, ScreenManager::colorLink(),
			             getTruncatedRichText(cs, 296.0f, 0.34f, 0.34f));
			y += 14.0f;
		}
		std::string bio = prof.bio.empty() ? TR("profile.no_bio") : prof.bio;
		auto bioLines = MessageUtils::wrapText(bio, 294.0f, 0.33f);
		for (size_t i = 0; i < bioLines.size() && i < 3 && y < 126.0f; i++) {
			drawRichText(12.0f, y, 0.55f, 0.33f, 0.33f, ScreenManager::colorText(), bioLines[i]);
			y += 12.0f;
		}

		// Role chips if in a guild
		if (!profileTargetGuildId.empty() && !prof.roleIds.empty()) {
			std::lock_guard<std::recursive_mutex> cLock(client.getMutex());
			if (const Discord::Guild *g = client.getGuildPtr(profileTargetGuildId)) {
				float rx = 12.0f;
				float ry = std::min(y + 2.0f, 128.0f);
				for (const auto &rid : prof.roleIds) {
					for (const auto &r : g->roles) {
						if (r.id != rid) continue;
						float rw = measureText(r.name, 0.30f, 0.30f) + 10.0f;
						if (rx + rw > 308.0f) break;
						u32 rc = r.color ? C2D_Color32((r.color >> 16) & 0xFF, (r.color >> 8) & 0xFF, r.color & 0xFF, 200)
						                 : ScreenManager::colorBackgroundLight();
						drawRoundedRect(rx, ry, 0.52f, rw, 14.0f, 4.0f, rc);
						drawText(rx + 5.0f, ry + 2.0f, 0.55f, 0.30f, 0.30f, ScreenManager::colorWhite(), r.name);
						rx += rw + 4.0f;
						break;
					}
				}
			}
		}

		float ay = 148.0f;
		int pEnd = std::min((int)mediaItems.size(), mediaFirst + 3);
		for (int i = mediaFirst; i < pEnd; i++) {
			drawPopupMenuItem(12.0f, ay, 296.0f, 20.0f, 0.52f, i == mediaIndex, ScreenManager::colorSelection());
			drawText(20.0f, ay + 3.0f, 0.55f, 0.38f, 0.38f, ScreenManager::colorText(), mediaItems[i].label);
			ay += 23.0f;
		}
		drawText(12, 220, 0.55f, 0.40f, 0.40f, ScreenManager::colorTextMuted(),
		         "\uE000: " + TR("common.select") + "    \uE001: " + TR("common.back"));
		return;
	}

	if (mediaMode == MediaMode::VOICE_RECORD) {
		drawRoundedRect(0, 0, 0.5f, 320, 32, 0, ScreenManager::colorBackgroundLight());
		drawText(12, 8, 0.55f, 0.5f, 0.5f, ScreenManager::colorText(), TR("voice_msg.title"));

		double secs = voiceRecording ? ((double)(osGetTime() - voiceRecordStartMs) / 1000.0) : voiceRecordDuration;
		if (secs > 30.0) secs = 30.0;
		char tbuf[32];
		snprintf(tbuf, sizeof(tbuf), "%02d:%02d / 00:30", (int)secs / 60, (int)secs % 60);

		u32 dotCol = voiceRecording ? ScreenManager::colorError()
		                            : (voiceRecordedReady ? ScreenManager::colorSuccess() : ScreenManager::colorTextMuted());
		drawCircle(160.0f, 76.0f, 0.55f, 18.0f, dotCol);
		drawCenteredText(104.0f, 0.55f, 0.62f, 0.62f, ScreenManager::colorText(), tbuf, 320.0f);

		// Audio peak level bar
		drawRoundedRect(30.0f, 136.0f, 0.52f, 260.0f, 14.0f, 6.0f, ScreenManager::colorBackground());
		int peak = (voiceRecording && voiceRecorder) ? voiceRecorder->lastPeak() : 0;
		float ratio = std::clamp((float)peak / 18000.0f, 0.0f, 1.0f);
		if (ratio > 0.02f) {
			drawRoundedRect(30.0f, 136.0f, 0.54f, 260.0f * ratio, 14.0f, 6.0f, ScreenManager::colorSuccess());
		}

		if (!mediaStatus.empty()) {
			drawCenteredText(160.0f, 0.55f, 0.42f, 0.42f, ScreenManager::colorTextMuted(), mediaStatus, 320.0f);
		}

		std::string controls = "\uE000: " + TR(voiceRecording ? "voice_msg.stop" : "voice_msg.record");
		if (voiceRecording || voiceRecordedReady) {
			controls += "   \uE003: " + TR("common.send");
		}
		controls += "   \uE001: " + TR("common.back");
		drawText(12, 218, 0.55f, 0.40f, 0.40f, ScreenManager::colorTextMuted(), controls);
		return;
	}

	std::string title;
	switch (mediaMode) {
	case MediaMode::MENU: title = TR("media.title"); break;
	case MediaMode::GIFS:
		title = TR("media.gifs") + " (" + TR(gifFavoritesTab ? "gifs.favorites" : "gifs.trending") + ")";
		break;
	case MediaMode::FILES: title = mediaDirectory; break;
	case MediaMode::PLAYBACK: title = TR("playback.play"); break;
	case MediaMode::EXPRESSION_GUILDS: title = TR("expression.server"); break;
	case MediaMode::TOOLS: title = TR("media.tools"); break;
	case MediaMode::PINS: title = TR("pins.title"); break;
	case MediaMode::SEARCH: title = TR("search.title"); break;
	case MediaMode::MEMBERS: title = TR("members.title"); break;
	case MediaMode::FORWARD: title = TR("message.forward_title"); break;
	case MediaMode::MENTIONS: title = TR("media.mention"); break;
	case MediaMode::CHANNELS: title = TR("media.channel_link"); break;
	case MediaMode::POLL_CREATOR: title = TR("poll.create.title"); break;
	case MediaMode::SLASH_COMMANDS: title = TR("slash.title"); break;
	case MediaMode::REACTIONS:
		if (reactionTabIndex >= 0 && reactionTabIndex < (int)reactionTargetList.size()) {
			const auto &r = reactionTargetList[reactionTabIndex];
			title = TR("reactions.title") + " " + r.emoji.name + " (" + std::to_string(r.count) + ") [" +
			        std::to_string(reactionTabIndex + 1) + "/" + std::to_string(reactionTargetList.size()) + "]";
		} else {
			title = TR("reactions.title");
		}
		break;
	case MediaMode::GROUP_MEMBERS: title = TR("group_dm.members"); break;
	case MediaMode::GROUP_ADD_MEMBER: title = TR("group_dm.add_member"); break;
	case MediaMode::MEMBER_ROLES: title = TR("mod.manage_roles"); break;
	case MediaMode::VOICE_RECORD:
	case MediaMode::PROFILE:
	case MediaMode::CLOSED: return;
	}
	drawRoundedRect(0, 0, 0.5f, 320, 32, 0, ScreenManager::colorBackgroundLight());
	drawRichText(12, 8, 0.55f, 0.5f, 0.5f, ScreenManager::colorText(),
	             getTruncatedRichText(title, 296, 0.5f, 0.5f));

	const bool gifs = mediaMode == MediaMode::GIFS && !mediaItems.empty();
	const float rowWidth = gifs ? 165.0f : 300.0f;
	const int end = std::min(mediaFirst + MEDIA_ROWS, (int)mediaItems.size());
	for (int i = mediaFirst; i < end; ++i) {
		const auto &item = mediaItems[i];
		const float y = MEDIA_ROW_Y + (i - mediaFirst) * MEDIA_ROW_H;
		drawPopupMenuItem(10, y, rowWidth, 25, 0.52f, i == mediaIndex, ScreenManager::colorSelection());
		const float x = 17.0f;
		std::string rowLabel = item.label;
		if (mediaMode == MediaMode::GIFS && Config::getInstance().isFavoriteGif(item.value)) {
			rowLabel = "* " + rowLabel;
		} else if (mediaMode == MediaMode::FILES && !item.directory) {
			auto qIt = std::find(queuedUploadPaths.begin(), queuedUploadPaths.end(), item.value);
			if (qIt != queuedUploadPaths.end()) {
				int qNum = (int)std::distance(queuedUploadPaths.begin(), qIt) + 1;
				rowLabel = "[" + std::to_string(qNum) + "] " + rowLabel;
			}
		}
		drawRichText(x, y + 5, 0.55f, 0.43f, 0.43f, ScreenManager::colorText(),
		             getTruncatedRichText(rowLabel, rowWidth - x + 4, 0.43f, 0.43f));
	}

	if (gifs && !mediaItems[mediaIndex].previewUrl.empty()) {
		const auto &url = mediaItems[mediaIndex].previewUrl;
		auto &images = ImageManager::getInstance();
		auto image = images.getImageInfo(url);
		if (image.tex && image.originalW > 0 && image.originalH > 0) {
			const float scale = std::min(126.0f / image.originalW, 150.0f / image.originalH);
			Tex3DS_SubTexture sub = {(u16)image.originalW, (u16)image.originalH, 0.0f, 1.0f,
			                         (float)image.originalW / image.tex->width,
			                         1.0f - (float)image.originalH / image.tex->height};
			C2D_DrawImageAt({image.tex, &sub}, 184, 46, 0.55f, nullptr, scale, scale);
			images.markDrawn(image.animation);
		} else if (!image.failed) {
			images.prefetch(url, 0, 0, Network::RequestPriority::INTERACTIVE);
		}
	}
	if (!mediaStatus.empty()) {
		const float y = mediaItems.empty() ? 60.0f : 193.0f;
		drawText(12, y, 0.55f, 0.42f, 0.42f, ScreenManager::colorTextMuted(), mediaStatus);
	}
	std::string controls;
	if (mediaMode == MediaMode::GIFS) {
		controls = "\uE000:" + TR("common.send") + " \uE002:" + TR("gifs.fav_short") + " \uE003:" +
		           TR("media.search_button") + " \uE004/\uE005:" + TR("gifs.tab_short");
	} else if (mediaMode == MediaMode::FILES) {
		controls = "\uE000:" + TR("common.select") + " \uE002:" + TR("files.queue_short");
		if (!queuedUploadPaths.empty()) {
			controls += " \uE003:" + TR("common.send") + "(" + std::to_string(queuedUploadPaths.size()) + ")";
		}
		controls += " \uE001:" + TR("common.back");
	} else if (mediaMode == MediaMode::REACTIONS) {
		controls = "\uE004/\uE005:" + TR("reactions.switch") + "  \uE000:" + TR("message.menu.profile") +
		           "  \uE001:" + TR("common.close");
	} else if (mediaMode == MediaMode::GROUP_MEMBERS) {
		controls = "\uE000:" + TR("message.menu.profile") + "  \uE002:" + TR("group_dm.remove") +
		           "  \uE001:" + TR("common.back");
	} else {
		controls = "\uE000: " +
		           TR((mediaMode == MediaMode::PINS || mediaMode == MediaMode::SEARCH) ? "inbox.jump"
		                                                                               : "common.select") +
		           "   \uE001: " + TR("common.back");
		if (mediaMode == MediaMode::SEARCH) {
			controls += "   \uE003: " + TR("media.search_button");
		} else if (mediaMode == MediaMode::PINS) {
			controls += "   \uE002: " + TR("message.menu.unpin");
		}
	}
	drawText(12, 218, 0.55f, 0.38f, 0.38f, ScreenManager::colorTextMuted(), controls);
}

void MessageScreen::sendComposedMessage(const std::string &content, const Discord::Sticker *sticker) {
	int slowRem = slowmodeRemainingSeconds();
	if (slowRem > 0) {
		ScreenManager::getInstance().showToast(
		    Core::I18n::format(TR("slowmode.wait"), std::to_string(slowRem)));
		return;
	}
	if (channelSlowmodeSeconds > 0) {
		channelLastSentAtMs[channelId] = osGetTime();
	}
	auto &client = Discord::DiscordClient::getInstance();
	auto optimistic = createOptimisticMessage(content);
	if (sticker) {
		optimistic.stickers.push_back(*sticker);
	}
	{
		std::lock_guard<std::recursive_mutex> lock(messageMutex);
		messages.push_back(optimistic);
		rebuildLayoutCache();
		scrollToBottom();
	}
	auto onSent = [this, token = aliveToken, pendingId = optimistic.id](const Discord::Message &sentMsg,
	                                                                 bool success, int code) {
		if (*token) {
			handleMessageSendResult(pendingId, sentMsg, success, code);
		}
	};
	if (sticker) {
		client.sendSticker(channelId, sticker->id, onSent, optimistic.nonce);
	} else {
		client.sendMessage(channelId, content, onSent, optimistic.nonce);
	}
}

void MessageScreen::openKeyboard() {
	auto &client = Discord::DiscordClient::getInstance();
	if (!client.canSendMessage(channelId)) {
		ScreenManager::getInstance().showToast(TR("message.no_permission"));
		return;
	}
	int slowRem = slowmodeRemainingSeconds();
	if (slowRem > 0) {
		ScreenManager::getInstance().showToast(
		    Core::I18n::format(TR("slowmode.wait"), std::to_string(slowRem)));
		return;
	}

	client.triggerTypingIndicator(channelId);

	auto res = runKeyboard(TR("common.message_hint"), channelDrafts[channelId]);

	if (res.button == SWKBD_BUTTON_RIGHT && !res.text.empty()) {
		channelDrafts.erase(channelId);
		sendComposedMessage(res.text);
	} else if (!res.text.empty()) {
		channelDrafts[channelId] = res.text;
	} else {
		channelDrafts.erase(channelId);
	}
}

MessageScreen::KeyboardResult MessageScreen::runKeyboard(const std::string &hint, const std::string &initialText,
                                                         bool multiline, int maxLength,
                                                         const std::string &confirmLabel) {
	SwkbdState swkbd;
	char mybuf[2000];
	mybuf[0] = '\0';
	swkbdInit(&swkbd, SWKBD_TYPE_NORMAL, 2, maxLength);
	u32 features =
	    SWKBD_PREDICTIVE_INPUT | SWKBD_DARKEN_TOP_SCREEN | SWKBD_ALLOW_HOME | SWKBD_ALLOW_RESET | SWKBD_ALLOW_POWER;
	if (multiline) {
		features |= SWKBD_MULTILINE;
	}
	swkbdSetFeatures(&swkbd, features);

	if (!initialText.empty()) {
		swkbdSetInitialText(&swkbd, initialText.c_str());
	}
	swkbdSetHintText(&swkbd, hint.c_str());
	swkbdSetButton(&swkbd, SWKBD_BUTTON_LEFT, TR("common.cancel").c_str(), true);
	const std::string rightLabel = confirmLabel.empty() ? TR("common.send") : confirmLabel;
	swkbdSetButton(&swkbd, SWKBD_BUTTON_RIGHT, rightLabel.c_str(), true);

	SwkbdButton button = swkbdInputText(&swkbd, mybuf, sizeof(mybuf));
	std::string content = mybuf;

	if (!content.empty()) {
		size_t first = content.find_first_not_of(" \n\r\t");
		if (first != std::string::npos) {
			content = content.substr(first, content.find_last_not_of(" \n\r\t") - first + 1);
		} else {
			content = "";
		}
	}

	return {(int)button, content};
}

std::vector<MessageScreen::MediaItem> MessageScreen::playableMedia(const Discord::Message &msg) const {
	std::vector<MediaItem> items;
	if (!Config::getInstance().isMediaPlaybackEnabled()) {
		return items;
	}
	const bool revealed = revealedSpoilers.count(msg.id);
	for (const auto &attachment : msg.attachments) {
		if ((!attachment.spoiler || revealed) && playableAttachment(attachment)) {
			const std::string original = playableUrl(attachment.url) ? attachment.url : attachment.proxy_url;
			const std::string fallback = playableUrl(attachment.proxy_url) ? attachment.proxy_url : "";
			items.push_back({attachment.filename, original, fallback});
		}
	}
	for (const auto &embed : msg.embeds) {
		if (playableEmbed(embed) && std::none_of(items.begin(), items.end(), [&](const auto &item) {
			    return item.value == embed.video_url || item.previewUrl == embed.video_url;
		    })) {
			items.push_back({embed.title.empty() ? TR("playback.open") : embed.title, embed.video_url, {}, {}});
		}
	}
	return items;
}

bool MessageScreen::openMessageMedia(const Discord::Message &msg) {
	auto items = playableMedia(msg);
	if (items.empty()) {
		return false;
	}
	if (items.size() == 1) {
		const auto &item = items.front();
		mediaPlayer = std::make_unique<MediaPlayer>(item.value, item.label, item.previewUrl);
	} else {
		mediaItems = std::move(items);
		mediaMode = MediaMode::PLAYBACK;
		mediaIndex = mediaFirst = keyRepeatTimer = 0;
		mediaTapIndex = -1;
		mediaStatus.clear();
	}
	return true;
}

void MessageScreen::showMessageOptions() {
	if (isForumView) {
		return;
	}

	if (this->messages.empty() || selectedIndex < 0 || selectedIndex >= (int)this->messages.size()) {
		return;
	}

	const Discord::Message &msg = this->messages[selectedIndex];
	if (!msg.showsContent() && msg.type != 7) {
		return;
	}

	Discord::DiscordClient &client = Discord::DiscordClient::getInstance();
	bool isMine = (msg.author.id == client.getCurrentUser().id);

	menuOptions.clear();
	menuActions.clear();

	auto addOption = [&](const std::string &actionId, const std::string &i18nKey) {
		menuActions.push_back(actionId);
		menuOptions.push_back(Core::I18n::getInstance().get(i18nKey));
	};

	bool canSend = client.canSendMessage(channelId);
	const bool hasPlayableMedia = !playableMedia(msg).empty();
	if (hasPlayableMedia) {
		addOption("PlayMedia", "playback.play");
	}

	bool hasViewableImage = false;
	for (const auto &a : msg.attachments) {
		if (isImageAttachment(a)) {
			hasViewableImage = true;
			break;
		}
	}
	if (!hasViewableImage) {
		for (const auto &e : msg.embeds) {
			if (!e.image_url.empty() || !e.thumbnail_url.empty() || !e.gif_url.empty()) {
				hasViewableImage = true;
				break;
			}
		}
	}
	if (hasViewableImage) {
		addOption("ViewImage", "message.menu.view_image");
	}
	if (!msg.attachments.empty() || hasViewableImage) {
		addOption("SaveAttachment", "message.menu.save_sd");
	}
	if (!extractInviteCodeFromContent(msg.content).empty()) {
		addOption("JoinInvite", "message.menu.join_invite");
	}

	std::string formattedContent = msg.displayContent;
	bool hasSpoiler =
	    !formattedContent.empty() && UI::MarkdownRenderer::get(formattedContent, 350.0f, 0.4f)->hasSpoiler;
	hasSpoiler = hasSpoiler || blocksHaveSpoiler(msg.blocks);
	for (const auto &attach : msg.attachments) {
		hasSpoiler = hasSpoiler || attach.spoiler;
	}
	if (hasSpoiler) {
		addOption("ToggleSpoiler",
		          revealedSpoilers.count(msg.id) ? "message.menu.hide_spoiler" : "message.menu.reveal_spoiler");
	}

	if (msg.isEphemeral()) {
		addOption("Dismiss", "message.menu.dismiss");
	} else {
		// A takes over the message once it has controls, playable media, or viewable images, so reacting needs a menu entry.
		const auto controls = selectedControls();
		if (hasPlayableMedia || hasViewableImage ||
		    std::any_of(controls.begin(), controls.end(),
		                [this](const Discord::MessageControl *control) { return canUseControl(*control); })) {
			addOption("React", "message.menu.react");
		}

		if (!guildId.empty() && guildId != "DM") {
			addOption("ReactServer", "media.react");
		}

		if (!msg.reactions.empty()) {
			addOption("ViewReactions", "message.menu.who_reacted");
		}

		if (canSend) {
			addOption("Reply", "message.menu.reply");
			if (!msg.content.empty()) {
				addOption("QuoteMessage", "message.menu.quote");
				addOption("CopyToDraft", "message.menu.copy_draft");
			}
		}

		if (!msg.referencedMessageId.empty()) {
			addOption("JumpReply", "message.menu.jump_reply");
		}

		addOption("Forward", "message.menu.forward");

		if (channelType == 1 || channelType == 3 || client.canManageMessages(channelId)) {
			addOption(msg.pinned ? "Unpin" : "Pin", msg.pinned ? "message.menu.unpin" : "message.menu.pin");
		}

		if (!guildId.empty() && guildId != "DM" && (channelType == 0 || channelType == 5)) {
			addOption("StartThread", "message.menu.start_thread");
		}

		if (!msg.author.id.empty()) {
			addOption("ViewProfile", "message.menu.profile");
		}

		if (isMine && canSend) {
			addOption("Edit", "message.menu.edit");
		}

		if (isMine || client.canManageMessages(channelId)) {
			addOption("Delete", "message.menu.delete");
		}
	}

	bool hasFailed = false;
	for (const auto &attach : msg.attachments) {
		std::string url = attach.proxy_url.empty() ? attach.url : attach.proxy_url;
		if (ImageManager::getInstance().getImageInfo(url).failed ||
		    ImageManager::getInstance().getImageInfo(attach.url).failed) {
			hasFailed = true;
			break;
		}
	}
	if (!hasFailed) {
		for (const auto &sticker : msg.stickers) {
			if (ImageManager::getInstance().getImageInfo(sticker.cdnUrl()).failed) {
				hasFailed = true;
				break;
			}
		}
	}
	if (!hasFailed) {
		for (const auto &embed : msg.embeds) {
			if (!embed.image_url.empty() && (ImageManager::getInstance().getImageInfo(embed.image_url).failed ||
			                                 ImageManager::getInstance().getImageInfo(embed.image_proxy_url).failed)) {
				hasFailed = true;
				break;
			}
			if (!embed.thumbnail_url.empty() &&
			    (ImageManager::getInstance().getImageInfo(embed.thumbnail_url).failed ||
			     ImageManager::getInstance().getImageInfo(embed.thumbnail_proxy_url).failed)) {
				hasFailed = true;
				break;
			}
		}
	}

	if (hasFailed) {
		addOption("Retry", "message.menu.retry");
	}

	addOption("Cancel", "message.menu.cancel");

	isMenuOpen = true;
	menuIndex = 0;
}

std::string MessageScreen::getLatestRealMessageId() const {
	for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
		if (it->id.substr(0, 8) != "pending_" && !it->isEphemeral()) {
			return it->id;
		}
	}
	return "";
}

void MessageScreen::replaceHistory(const std::vector<Discord::Message> &newestFirst) {
	std::vector<Discord::Message> ephemeral;
	std::copy_if(messages.begin(), messages.end(), std::back_inserter(ephemeral),
	             [](const Discord::Message &msg) { return msg.isEphemeral(); });

	messages.assign(newestFirst.rbegin(), newestFirst.rend());
	for (auto &msg : ephemeral) {
		auto next = std::find_if(messages.begin(), messages.end(), [&msg](const Discord::Message &other) {
			return MessageUtils::isNewerSnowflake(other.id, msg.id);
		});
		messages.insert(next, std::move(msg));
	}
}

void MessageScreen::removeSelectedMessage() {
	messages.erase(messages.begin() + selectedIndex);
	if (selectedIndex >= (int)messages.size()) {
		selectedIndex = std::max(0, (int)messages.size() - 1);
	}
	rebuildLayoutCache();
}

bool MessageScreen::selectedIsEphemeral() const {
	return selectedIndex >= 0 && selectedIndex < (int)messages.size() && messages[selectedIndex].isEphemeral();
}

void MessageScreen::checkAndMarkChannelRead() {
	std::string latestRealId = getLatestRealMessageId();
	if (latestRealId.empty() || latestRealId == lastMarkedMessageId) {
		return;
	}
	lastMarkedMessageId = latestRealId;
	Discord::DiscordClient::getInstance().markChannelReadLatest(channelId, latestRealId);
}

Discord::Message MessageScreen::createOptimisticMessage(const std::string &content, int type,
                                                        const std::string &referencedAuthor) {
	Discord::Message msg;
	msg.id = "pending_" + std::to_string(osGetTime());
	msg.nonce = msg.id;
	msg.content = content;
	msg.displayContent = UI::MessageUtils::buildDisplayContent(msg);
	msg.channelId = channelId;
	msg.author = Discord::DiscordClient::getInstance().getCurrentUser();
	msg.timestamp = TR("message.status.sending");
	msg.type = type;
	msg.referencedAuthorName = referencedAuthor;
	return msg;
}

void MessageScreen::handleMessageSendResult(const std::string &pendingId, const Discord::Message &sentMsg, bool success,
                                            int errorCode) {
	std::lock_guard<std::recursive_mutex> lock(messageMutex);
	if (!*aliveToken) {
		return;
	}
	for (auto &msg : this->messages) {
		if (msg.id == pendingId || (!pendingId.empty() && msg.nonce == pendingId)) {
			if (success) {
				if (msg.id.substr(0, 8) == "pending_") {
					msg = sentMsg;
					Logger::log("Updated pending message with confirmed ID: %s", sentMsg.id.c_str());
				} else {
					Logger::log("Pending message already confirmed via Gateway: %s", msg.id.c_str());
				}
			} else {
				msg.timestamp = TR("message.status.failed");
				Logger::log("Message send failed with code: %d", errorCode);
			}
			break;
		}
	}
	rebuildLayoutCache();
	scrollToBottom();
}

void MessageScreen::onMessageCreate(const Discord::Message &msg) {
	if (msg.channelId != channelId) {
		return;
	}
	std::lock_guard<std::recursive_mutex> lock(messageMutex);
	bool found = false;
	for (auto &m : this->messages) {
		if (m.id == msg.id) {
			m = msg;
			found = true;
			break;
		}
		if (m.id.substr(0, 8) == "pending_" && !msg.nonce.empty() && m.nonce == msg.nonce) {
			m = msg;
			found = true;
			break;
		}
	}
	if (!found) {
		this->messages.push_back(msg);
		bool following = followsNewMessages();
		rebuildLayoutCache();
		syncScrollAfterRebuild(following, true);
		if (!following) {
			showNewMessageIndicator = true;
			newMessageCount++;
		}
	} else {
		rebuildLayoutCache();
	}
}

void MessageScreen::onMessageUpdate(const Discord::Message &msg) {
	if (msg.channelId != channelId) {
		return;
	}
	std::lock_guard<std::recursive_mutex> lock(messageMutex);
	for (auto &m : this->messages) {
		if (m.id == msg.id) {
			bool atBottom = isAtBottom();
			m = msg;
			rebuildLayoutCache();
			syncScrollAfterRebuild(atBottom);
			break;
		}
	}
}

void MessageScreen::onMessageDelete(const std::string &msgId) {
	std::lock_guard<std::recursive_mutex> lock(messageMutex);
	for (auto it = this->messages.begin(); it != this->messages.end(); ++it) {
		if (it->id == msgId) {
			this->messages.erase(it);
			rebuildLayoutCache();
			break;
		}
	}
}

void MessageScreen::onReaction(const std::string &messageId, const Discord::Emoji &emoji, const std::string &userId,
                               bool added) {
	std::lock_guard<std::recursive_mutex> lock(messageMutex);
	auto msg =
	    std::find_if(messages.begin(), messages.end(), [&](const Discord::Message &m) { return m.id == messageId; });
	if (msg == messages.end()) {
		return;
	}

	bool isMe = userId == Discord::DiscordClient::getInstance().getCurrentUser().id;
	auto &reactions = msg->reactions;
	auto it = std::find_if(reactions.begin(), reactions.end(),
	                       [&](const Discord::Reaction &r) { return r.emoji.matches(emoji); });
	// Our own reactions arrive twice, once when requested and once from the gateway.
	if (added) {
		if (it != reactions.end() && isMe && it->me) {
			return;
		}
		if (it == reactions.end()) {
			it = reactions.insert(reactions.end(), Discord::Reaction{emoji, 0, false});
		}
		it->count++;
		it->me = it->me || isMe;
	} else {
		if (it == reactions.end() || (isMe && !it->me)) {
			return;
		}
		it->count--;
		it->me = it->me && !isMe;
		if (it->count <= 0) {
			reactions.erase(it);
		}
	}

	bool atBottom = isAtBottom();
	rebuildLayoutCache();
	syncScrollAfterRebuild(atBottom);
}

bool MessageScreen::isAtBottom() const {
	float maxScroll = std::max(0.0f, totalContentHeight - 240.0f);
	return targetScrollY >= maxScroll - 5.0f;
}

bool MessageScreen::followsNewMessages() const { return isAtBottom() && !componentMode; }

void MessageScreen::syncScrollAfterRebuild(bool wasAtBottom, bool updateSelection) {
	if (!wasAtBottom || componentMode) {
		return;
	}
	if (bottomMode != BottomScreenMode::EMOJI_PICKER) {
		if (updateSelection && !messages.empty()) {
			selectedIndex = (int)messages.size() - 1;
		}
		scrollToBottom();
	} else {
		float maxScroll = std::max(0.0f, totalContentHeight - 240.0f);
		targetScrollY = maxScroll;
		currentScrollY = maxScroll;
	}
}

void MessageScreen::scrollToBottom() {
	if (this->messages.empty()) {
		return;
	}

	selectedIndex = this->messages.size() - 1;

	const float SCREEN_HEIGHT = 240.0f;
	float maxScroll = std::max(0.0f, totalContentHeight - SCREEN_HEIGHT);
	targetScrollY = maxScroll;
	currentScrollY = maxScroll;

	showNewMessageIndicator = false;
	newMessageCount = 0;
}

size_t MessageScreen::messageFingerprint(const Discord::Message &msg) {
	size_t fp = std::hash<std::string>{}(msg.displayContent);
	auto mix = [&fp](size_t v) { fp = fp * 31 + v; };

	mix(std::hash<std::string>{}(msg.timestamp));
	mix(msg.edited_timestamp.size());
	mix(msg.type);
	mix(msg.flags);

	mix(msg.reactions.size());
	for (const auto &react : msg.reactions) {
		mix((size_t)react.count * 2 + (react.me ? 1 : 0));
	}

	mix(msg.embeds.size());
	for (const auto &embed : msg.embeds) {
		mix(embed.title.size() * 7 + embed.description.size() * 13 + embed.fields.size() * 17);
		mix(embed.image_url.size() + embed.thumbnail_url.size() + (size_t)embed.image_width +
		    (size_t)embed.thumbnail_width);
	}

	mix(msg.attachments.size());
	for (const auto &attach : msg.attachments) {
		mix(attach.filename.size() + (size_t)attach.width * 3 + (size_t)attach.height * 5);
	}

	mix(msg.stickers.size());
	mix(msg.interactionName.size());
	mix(blocksFingerprint(msg.blocks));

	if (msg.hasPoll) {
		mix(msg.poll.answers.size());
		for (const auto &answer : msg.poll.answers) {
			mix((size_t)answer.count * 2 + (answer.meVoted ? 1 : 0));
		}
	}

	return fp;
}

void MessageScreen::buildMessageCache(const Discord::Message &msg, MessageRenderCache &cache) {
	cache.dateKey = MessageUtils::getLocalDateString(msg.timestamp);
	cache.headerTimestamp = MessageUtils::formatTimestamp(msg.timestamp);

	if (msg.hasPoll) {
		float pollMaxWidth = 400.0f - 42.0f - 10.0f;
		cache.pollHeight = calculatePollHeight(msg.poll, pollMaxWidth);
		cache.pollQuestionLines = MessageUtils::wrapText(msg.poll.question, pollMaxWidth - POLL_PAD * 2.0f, 0.45f);
	}

	cache.isEmojiOnly = MessageUtils::isEmojiOnly(msg.displayContent, cache.emojiCount);
	if (!cache.isEmojiOnly || cache.emojiCount > 10) {
		cache.contentLayout = UI::MarkdownRenderer::get(msg.displayContent, 350.0f, 0.4f);
	}

	if (!msg.blocks.empty()) {
		BlockPass pass{msg};
		pass.layouts = &cache.blockLayouts;
		layoutBlocks(msg.blocks, 0.0f, 0.0f, BLOCK_WIDTH, pass);
	}

	for (const auto &attach : msg.attachments) {
		if (isImageAttachment(attach)) {
			cache.dependsOnImages = true;
			break;
		}
	}

	for (const auto &embed : msg.embeds) {
		EmbedRenderCache eCache;
		float maxW = 400.0f - 42.0f - 10.0f;
		eCache.layout = getEmbedLayout(embed, maxW);
		eCache.height = calculateEmbedHeight(embed, maxW);

		if (eCache.layout.hasMedia) {
			cache.dependsOnImages = true;
		}

		if (!embed.provider_name.empty()) {
			eCache.providerLayout = UI::MarkdownRenderer::get(embed.provider_name, eCache.layout.pixelWidth, 0.32f,
			                                                  11.0f / 0.32f, 0, false);
		}
		if (!embed.author_name.empty()) {
			eCache.authorLayout =
			    UI::MarkdownRenderer::get(embed.author_name, eCache.layout.pixelWidth, 0.38f, 11.0f / 0.38f, 0, false);
		}
		using UI::MarkdownRenderer::EMBED_STYLES;
		if (!embed.title.empty()) {
			eCache.titleLayout = UI::MarkdownRenderer::get(embed.title, eCache.layout.pixelWidth, 0.42f, 14.0f / 0.42f,
			                                               EMBED_STYLES, false);
		}
		if (!embed.description.empty()) {
			eCache.descriptionLayout = UI::MarkdownRenderer::get(embed.description, eCache.layout.pixelWidth, 0.36f,
			                                                     11.0f / 0.36f, EMBED_STYLES, false);
		}
		for (const auto &field : embed.fields) {
			auto nLayout = UI::MarkdownRenderer::get(field.name, eCache.layout.pixelWidth, 0.35f, 11.0f / 0.35f,
			                                         EMBED_STYLES, false);
			auto vLayout = UI::MarkdownRenderer::get(field.value, eCache.layout.pixelWidth, 0.34f, 11.0f / 0.34f,
			                                         EMBED_STYLES, false);
			eCache.fieldLayouts.push_back({nLayout, vLayout});
		}
		if (!embed.footer_text.empty()) {
			eCache.footerLayout =
			    UI::MarkdownRenderer::get(embed.footer_text, eCache.layout.pixelWidth, 0.30f, 10.0f / 0.30f, 0, false);
		}
		cache.embeds.push_back(eCache);
	}
}

void MessageScreen::rebuildLayoutCache() {
	std::vector<MessageRenderCache> oldCaches;
	oldCaches.swap(renderCaches);

	messagePositions.clear();
	messageHeights.clear();
	embedHeightCache.clear();

	if (messages.empty()) {
		totalContentHeight = 0.0f;
		return;
	}

	std::unordered_map<std::string, size_t> oldIndex;
	oldIndex.reserve(oldCaches.size());
	for (size_t i = 0; i < oldCaches.size(); i++) {
		oldIndex.emplace(oldCaches[i].msgId, i);
	}

	uint32_t generation = ImageManager::getInstance().getGeneration();
	static const std::string noPrev;

	float y = 10.0f;
	std::string lastDate = "";

	for (size_t i = 0; i < this->messages.size(); i++) {
		const Discord::Message &msg = this->messages[i];
		const std::string &prevId = (i > 0) ? this->messages[i - 1].id : noPrev;
		size_t fingerprint = messageFingerprint(msg);

		MessageRenderCache cache;
		bool reused = false;

		auto oldIt = oldIndex.find(msg.id);
		if (oldIt != oldIndex.end()) {
			MessageRenderCache &old = oldCaches[oldIt->second];
			if (old.fingerprint == fingerprint && old.prevId == prevId &&
			    (!old.dependsOnImages || old.imageGeneration == generation)) {
				cache = std::move(old);
				reused = true;
			}
		}

		if (!reused) {
			buildMessageCache(msg, cache);
			cache.msgId = msg.id;
			cache.prevId = prevId;
			cache.fingerprint = fingerprint;
			cache.imageGeneration = generation;
			cache.canGroupWithPrev = (i > 0) && MessageUtils::canGroupWithPrevious(msg, this->messages[i - 1]);
		}

		bool showHeader = !cache.canGroupWithPrev;

		if (msg.id.substr(0, 8) != "pending_") {
			if (msg.timestamp != TR("message.status.sending") && msg.timestamp != TR("message.status.failed")) {
				if (cache.dateKey != lastDate) {
					y += 28.0f;
					lastDate = cache.dateKey;
					showHeader = true;
				}
			}
		}

		cache.showDateSeparator = false;
		cache.dateString.clear();
		if (i == 0) {
			cache.showDateSeparator = true;
			cache.dateString = cache.dateKey;
		} else if (msg.timestamp != TR("message.status.sending")) {
			cache.dateString = cache.dateKey;
			if (cache.dateString != renderCaches[i - 1].dateKey) {
				cache.showDateSeparator = true;
			}
		}

		float h = cache.height;
		if (!reused || cache.showHeader != showHeader || h <= 0.0f) {
			h = calculateMessageHeight(msg, showHeader);
		}
		cache.showHeader = showHeader;

		messagePositions.push_back(y);
		messageHeights.push_back(h);
		cache.position = y;
		cache.height = h;
		renderCaches.push_back(std::move(cache));

		y += h;
	}

	cacheDayStamp = (MessageUtils::getUtcNow() + (time_t)MessageUtils::get3DSLocalTimeOffset()) / 86400;

	totalContentHeight = y + 2.0f;

	const float SCREEN_HEIGHT = 240.0f;
	float maxScroll = std::max(0.0f, totalContentHeight - SCREEN_HEIGHT);

	if (targetScrollY > maxScroll) {
		targetScrollY = maxScroll;
	}
	if (currentScrollY > maxScroll) {
		currentScrollY = maxScroll;
	}
}

void MessageScreen::ensureSelectionVisible() {
	if (selectedIndex < 0 || selectedIndex >= (int)this->messages.size()) {
		return;
	}

	if (messagePositions.empty()) {
		return;
	}

	const float SCREEN_HEIGHT = 240.0f;
	const float TOP_MARGIN = 20.0f;
	const float BOTTOM_MARGIN = 20.0f;

	float msgY = messagePositions[selectedIndex];
	float msgH = messageHeights[selectedIndex];

	float visibleTop = targetScrollY;
	float visibleBottom = targetScrollY + SCREEN_HEIGHT;

	if (msgY < visibleTop + TOP_MARGIN) {
		targetScrollY = msgY - TOP_MARGIN;
	} else if (msgY + msgH > visibleBottom - BOTTOM_MARGIN) {
		targetScrollY = (msgY + msgH) - SCREEN_HEIGHT + BOTTOM_MARGIN;
	}

	float maxScroll = std::max(0.0f, totalContentHeight - SCREEN_HEIGHT);
	targetScrollY = std::clamp(targetScrollY, 0.0f, maxScroll);
}

void MessageScreen::renderMenu() {
	if (!isMenuOpen || menuOptions.empty()) {
		return;
	}

	drawOverlay(0.98f);

	const int maxVisible = 8;
	const int total = (int)menuOptions.size();
	const int visible = std::min(total, maxVisible);
	int startIdx = 0;
	if (total > maxVisible) {
		startIdx = std::clamp(menuIndex - maxVisible / 2, 0, total - maxVisible);
	}

	const float rowStep = 24.0f;
	float menuW = 212.0f;
	float menuH = visible * rowStep + 12.0f;
	float menuX = (400.0f - menuW) / 2.0f;
	float menuY = (240.0f - menuH) / 2.0f;

	drawPopupBackground(menuX, menuY, menuW, menuH, 0.99f);

	for (int v = 0; v < visible; v++) {
		int i = startIdx + v;
		float itemY = menuY + 6.0f + v * rowStep;
		u32 color = ScreenManager::colorText();

		bool isSelected = (i == menuIndex);
		drawPopupMenuItem(menuX + 6.0f, itemY, menuW - 12.0f, 21.0f, 0.995f, isSelected,
		                  ScreenManager::colorSelection());

		if (isSelected) {
			color = ScreenManager::colorWhite();
		}

		drawCenteredRichText(itemY + 3.0f, 0.996f, 0.46f, 0.46f, color, menuOptions[i], 400.0f);
	}

	if (startIdx > 0) {
		drawText(menuX + menuW - 18.0f, menuY + 4.0f, 0.997f, 0.34f, 0.34f, ScreenManager::colorTextMuted(), "\u25B2");
	}
	if (startIdx + visible < total) {
		drawText(menuX + menuW - 18.0f, menuY + menuH - 14.0f, 0.997f, 0.34f, 0.34f, ScreenManager::colorTextMuted(),
		         "\u25BC");
	}
}

float MessageScreen::calculateEmbedHeight(const Discord::Embed &embed, float maxWidth) {
	std::string keyStr = embed.title + "|" + embed.description + "|" + embed.author_name + "|" + embed.image_url + "|" +
	                     embed.thumbnail_url + "|" + embed.gif_url + "|" + embed.video_url + "|" + embed.footer_text + "|" +
	                     std::to_string((int)maxWidth);
	for (const auto &f : embed.fields) {
		keyStr += "|" + f.name + "|" + f.value;
	}
	size_t hashKey = std::hash<std::string>{}(keyStr);
	auto it = embedHeightCache.find(hashKey);
	if (it != embedHeightCache.end()) {
		return it->second;
	}

	EmbedLayout layout = getEmbedLayout(embed, maxWidth);

	ImageManager::ImageInfo mediaInfo;
	if (layout.hasMedia) {
		mediaInfo = ImageManager::getInstance().getImageInfo(embedMediaUrl(embed, layout));
	}

	float h = layout.isSimpleMedia ? 0.0f : 10.0f;

	if (!embed.provider_name.empty()) {
		h += 11.0f;
	}
	if (!embed.author_name.empty()) {
		h += UI::MarkdownRenderer::get(embed.author_name, layout.pixelWidth, 0.38f, 11.0f / 0.38f, 0, false)->height;
	}
	using UI::MarkdownRenderer::EMBED_STYLES;
	if (!embed.title.empty()) {
		h += UI::MarkdownRenderer::get(embed.title, layout.pixelWidth, 0.42f, 14.0f / 0.42f, EMBED_STYLES, false)
		         ->height;
	}
	if (!embed.description.empty()) {
		h += UI::MarkdownRenderer::get(embed.description, layout.pixelWidth, 0.36f, 11.0f / 0.36f, EMBED_STYLES, false)
		         ->height;
	}
	h += 4.0f;

	for (const auto &field : embed.fields) {
		h +=
		    UI::MarkdownRenderer::get(field.name, layout.pixelWidth, 0.35f, 11.0f / 0.35f, EMBED_STYLES, false)->height;
		h += UI::MarkdownRenderer::get(field.value, layout.pixelWidth, 0.34f, 11.0f / 0.34f, EMBED_STYLES, false)
		         ->height;
		h += 2.0f;
	}

	if (!embed.footer_text.empty()) {
		h += UI::MarkdownRenderer::get(embed.footer_text, layout.pixelWidth, 0.30f, 10.0f / 0.30f, 0, false)->height;
	}

	if (layout.showThumbnailOnRight) {
		h = std::max(h, 72.0f);
	}

	if (layout.hasImage || (layout.isMedia && layout.hasMedia)) {
		int imgW = layout.hasImage ? embed.image_width : embed.thumbnail_width;
		int imgH = layout.hasImage ? embed.image_height : embed.thumbnail_height;
		if (mediaInfo.tex) {
			imgW = mediaInfo.originalW;
			imgH = mediaInfo.originalH;
		}

		float availableMaxWidth = maxWidth - (layout.isSimpleMedia ? 0.0f : 16.0f);
		availableMaxWidth = std::min(availableMaxWidth, 330.0f);
		float drawW = availableMaxWidth;

		float imgHeight = 100.0f;
		if (imgW > 0 && imgH > 0) {
			if (imgW < 160) {
				drawW = (float)imgW;
			}

			float aspect = (float)imgW / imgH;
			imgHeight = drawW / aspect;
			if (imgHeight > 220.0f) {
				imgHeight = 220.0f;
				drawW = imgHeight * aspect;
			}
		} else {
			imgHeight = drawW * 0.75f;
		}
		h += imgHeight + 4.0f;
	}

	if (Config::getInstance().isMediaPlaybackEnabled() && playableEmbed(embed)) {
		h += 26.0f;
	}
	embedHeightCache[hashKey] = h;
	return h;
}

float MessageScreen::renderEmbed(const Discord::Embed &embed, float x, float y, float maxWidth,
                                 const EmbedRenderCache *embedCache) {
	EmbedLayout layout = embedCache ? embedCache->layout : getEmbedLayout(embed, maxWidth);

	u32 embedColor = embed.color != 0
	                     ? C2D_Color32((embed.color >> 16) & 0xFF, (embed.color >> 8) & 0xFF, embed.color & 0xFF, 255)
	                     : C2D_Color32(32, 102, 148, 255);
	float embedH = embedCache ? embedCache->height : calculateEmbedHeight(embed, maxWidth);

	if (!layout.isSimpleMedia) {
		C2D_DrawRectSolid(x, y, 0.4f, maxWidth, embedH, ScreenManager::colorEmbed());
		C2D_DrawRectSolid(x, y, 0.45f, 4.0f, embedH, embedColor);
	}

	float currentY = y + (layout.isSimpleMedia ? 0.0f : 5.0f);
	float textX = x + (layout.isSimpleMedia ? 0.0f : 8.0f);

	if (!embed.provider_name.empty()) {
		drawText(textX, currentY, 0.5f, 0.32f, 0.32f, ScreenManager::colorTextMuted(), embed.provider_name);
		currentY += 11.0f;
	}
	if (!embed.author_name.empty()) {
		auto l = (embedCache && embedCache->authorLayout)
		             ? embedCache->authorLayout
		             : UI::MarkdownRenderer::get(embed.author_name, layout.pixelWidth, 0.38f, 11.0f / 0.38f, 0, false);
		UI::MarkdownRenderer::draw(*l, textX, currentY, 0.5f, ScreenManager::colorText(), (size_t)-1, false, true);
		currentY += l->height;
	}
	using UI::MarkdownRenderer::EMBED_STYLES;
	if (!embed.title.empty()) {
		auto l =
		    (embedCache && embedCache->titleLayout)
		        ? embedCache->titleLayout
		        : UI::MarkdownRenderer::get(embed.title, layout.pixelWidth, 0.42f, 14.0f / 0.42f, EMBED_STYLES, false);
		UI::MarkdownRenderer::draw(*l, textX, currentY, 0.5f, ScreenManager::colorText(), (size_t)-1, false, true);
		currentY += l->height;
	}
	if (!embed.description.empty()) {
		auto l = (embedCache && embedCache->descriptionLayout)
		             ? embedCache->descriptionLayout
		             : UI::MarkdownRenderer::get(embed.description, layout.pixelWidth, 0.36f, 11.0f / 0.36f,
		                                         EMBED_STYLES, false);
		UI::MarkdownRenderer::draw(*l, textX, currentY, 0.5f, ScreenManager::colorText(), (size_t)-1, false, true);
		currentY += l->height;
	}
	for (size_t fi = 0; fi < embed.fields.size(); fi++) {
		const auto &field = embed.fields[fi];
		auto n =
		    (embedCache && fi < embedCache->fieldLayouts.size() && embedCache->fieldLayouts[fi].first)
		        ? embedCache->fieldLayouts[fi].first
		        : UI::MarkdownRenderer::get(field.name, layout.pixelWidth, 0.35f, 11.0f / 0.35f, EMBED_STYLES, false);
		UI::MarkdownRenderer::draw(*n, textX, currentY, 0.5f, ScreenManager::colorText(), (size_t)-1, false, true);
		currentY += n->height;

		auto v =
		    (embedCache && fi < embedCache->fieldLayouts.size() && embedCache->fieldLayouts[fi].second)
		        ? embedCache->fieldLayouts[fi].second
		        : UI::MarkdownRenderer::get(field.value, layout.pixelWidth, 0.34f, 11.0f / 0.34f, EMBED_STYLES, false);
		UI::MarkdownRenderer::draw(*v, textX, currentY, 0.5f, ScreenManager::colorTextMuted(), (size_t)-1, false, true);
		currentY += v->height;
		currentY += 2.0f;
	}
	if (!embed.footer_text.empty()) {
		auto l = (embedCache && embedCache->footerLayout)
		             ? embedCache->footerLayout
		             : UI::MarkdownRenderer::get(embed.footer_text, layout.pixelWidth, 0.30f, 10.0f / 0.30f, 0, false);
		UI::MarkdownRenderer::draw(*l, textX, currentY, 0.5f, ScreenManager::colorTextMuted(), (size_t)-1, false, true);
		currentY += l->height;
	}

	if (layout.showThumbnailOnRight) {
		float minH = 72.0f;
		if (currentY - y < minH) {
			currentY = y + minH;
		}
	} else if (!layout.isSimpleMedia) {
		currentY += 5.0f;
	}

	if (layout.showThumbnailOnRight) {
		std::string thumbUrl = !embed.thumbnail_proxy_url.empty() ? embed.thumbnail_proxy_url : embed.thumbnail_url;
		float thumbMaxSize = 64.0f;
		float thumbX = x + maxWidth - thumbMaxSize - 4.0f;
		float thumbY = y + 5.0f;
		auto thumbInfo = ImageManager::getInstance().getImageInfo(thumbUrl);
		if (thumbInfo.tex) {
			float scaleX = thumbMaxSize / thumbInfo.originalW;
			float scaleY = thumbMaxSize / thumbInfo.originalH;
			float scale = std::min(scaleX, scaleY);
			float uMax = (float)thumbInfo.originalW / thumbInfo.tex->width;
			float vMax = (float)thumbInfo.originalH / thumbInfo.tex->height;
			Tex3DS_SubTexture subtex = {
			    (u16)thumbInfo.originalW, (u16)thumbInfo.originalH, 0.0f, 1.0f, uMax, 1.0f - vMax};
			C2D_Image img = {thumbInfo.tex, &subtex};
			C2D_DrawImageAt(img, thumbX, thumbY, 0.49f, nullptr, scale, scale);
			markDrawnIfVisible(thumbInfo, thumbY, thumbInfo.originalH * scale);
		} else if (thumbInfo.failed) {
			C2D_DrawRectSolid(thumbX, thumbY, 0.49f, thumbMaxSize, thumbMaxSize, C2D_Color32(60, 40, 40, 255));
		} else {
			ImageManager::getInstance().prefetch(thumbUrl, embed.thumbnail_width, embed.thumbnail_height,
			                                     Network::RequestPriority::INTERACTIVE);
			C2D_DrawRectSolid(thumbX, thumbY, 0.49f, thumbMaxSize, thumbMaxSize, ScreenManager::colorEmbedMedia());
			drawText(thumbX + 4.0f, thumbY + (thumbMaxSize / 2) - 5.0f, 0.5f, 0.28f, 0.28f,
			         ScreenManager::colorTextMuted(), TR("common.loading"));
		}
	}

	if (layout.hasImage || (layout.isMedia && layout.hasMedia)) {
		std::string mediaUrl = embedMediaUrl(embed, layout);
		int imgW = layout.hasImage ? embed.image_width : embed.thumbnail_width;
		int imgH = layout.hasImage ? embed.image_height : embed.thumbnail_height;
		auto info = ImageManager::getInstance().getImageInfo(mediaUrl);
		if (info.tex) {
			imgW = info.originalW;
			imgH = info.originalH;
		}

		float availableMaxWidth = maxWidth - (layout.isSimpleMedia ? 0.0f : 16.0f);
		availableMaxWidth = std::min(availableMaxWidth, 330.0f);
		float drawW = availableMaxWidth;

		float drawH = 100.0f;
		if (imgW > 0 && imgH > 0) {
			if (imgW < 160) {
				drawW = (float)imgW;
			}

			float aspect = (float)imgW / imgH;
			drawH = drawW / aspect;
			if (drawH > 220.0f) {
				drawH = 220.0f;
				drawW = drawH * aspect;
			}
		} else {
			drawH = drawW * 0.75f;
		}

		if (info.tex) {
			float uMax = (float)info.originalW / info.tex->width;
			float vMax = (float)info.originalH / info.tex->height;
			Tex3DS_SubTexture subtex = {(u16)info.originalW, (u16)info.originalH, 0.0f, 1.0f, uMax, 1.0f - vMax};
			C2D_Image img = {info.tex, &subtex};
			C2D_DrawImageAt(img, textX, currentY, 0.49f, nullptr, drawW / info.originalW, drawH / info.originalH);
			markDrawnIfVisible(info, currentY, drawH);
		} else if (info.failed) {
			u32 errorBg = C2D_Color32(60, 40, 40, 255);
			C2D_DrawRectSolid(textX, currentY, 0.49f, drawW, drawH, errorBg);
			drawText(textX + 5, currentY + (drawH / 2) - 6, 0.5f, 0.35f, 0.35f, ScreenManager::colorError(),
			         TR("message.image_failed"));
		} else {
			ImageManager::getInstance().prefetch(mediaUrl, imgW, imgH, Network::RequestPriority::INTERACTIVE);
			C2D_DrawRectSolid(textX, currentY, 0.49f, drawW, drawH,
			                  layout.isSimpleMedia ? ScreenManager::colorBackgroundDark()
			                                       : ScreenManager::colorEmbedMedia());
			drawText(textX + 5, currentY + (drawH / 2) - 6, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(),
			         TR("common.loading"));
		}
		currentY += drawH + 4.0f;
	}

	if (layout.showThumbnailOnRight) {
		float minH = 72.0f;
		if (currentY - y < minH) {
			currentY = y + minH;
		}
	} else if (!layout.isSimpleMedia) {
		currentY += 5.0f;
	}

	if (Config::getInstance().isMediaPlaybackEnabled() && playableEmbed(embed)) {
		drawRoundedRect(x, currentY, 0.5f, 144, 21, 5, ScreenManager::colorEmbedMedia());
		drawText(x + 6, currentY + 4, 0.51f, 0.4f, 0.4f, ScreenManager::colorText(),
		         "\uE000: " + TR("playback.play"));
		currentY += 26.0f;
	}
	return currentY - y;
}
void MessageScreen::renderReactionIcon() {
	if (bottomMode == BottomScreenMode::EMOJI_PICKER) {
		return;
	}

	float btnW = 30.0f;
	float btnH = 30.0f;
	float btnX = 320.0f - btnW - 10.0f;
	float btnY = bottomButtonY();

	const float SCREEN_HEIGHT = 240.0f;
	float maxScroll = std::max(0.0f, totalContentHeight - SCREEN_HEIGHT);
	bool isScrollBtnVisible = (targetScrollY < maxScroll - 10.0f);

	float reactBtnX = isScrollBtnVisible ? (btnX - btnW - 8.0f) : btnX;

	drawRoundedRect(reactBtnX, btnY, 0.54f, btnW, btnH, 8.0f, ScreenManager::colorBackgroundLight());

	C3D_Tex *tex = UI::ImageManager::getInstance().getLocalImage("romfs:/discord-icons/reaction.png");
	if (tex) {
		float iconSize = 20.0f;
		Tex3DS_SubTexture subtex = {(u16)tex->width, (u16)tex->height, 0.0f, 1.0f, 1.0f, 0.0f};
		C2D_Image img = {tex, &subtex};
		C2D_ImageTint tint;
		C2D_PlainImageTint(&tint, ScreenManager::colorText(), 1.0f);
		C2D_DrawImageAt(img, reactBtnX + (btnW - iconSize) / 2.0f, btnY + (btnH - iconSize) / 2.0f, 0.55f, &tint,
		                iconSize / tex->width, iconSize / tex->height);
	}

	if (!isCallableChannel() || isCallActive()) {
		return;
	}

	float callBtnX = reactBtnX - btnW - 8.0f;

	drawRoundedRect(callBtnX, btnY, 0.54f, btnW, btnH, 8.0f, ScreenManager::colorBackgroundLight());

	C3D_Tex *callTex = UI::ImageManager::getInstance().getLocalImage("romfs:/discord-icons/phone-call.png");
	if (callTex) {
		float iconSize = 20.0f;
		Tex3DS_SubTexture subtex = {(u16)callTex->width, (u16)callTex->height, 0.0f, 1.0f, 1.0f, 0.0f};
		C2D_Image img = {callTex, &subtex};
		C2D_ImageTint tint;
		C2D_PlainImageTint(&tint, ScreenManager::colorText(), 1.0f);
		C2D_DrawImageAt(img, callBtnX + (btnW - iconSize) / 2.0f, btnY + (btnH - iconSize) / 2.0f, 0.55f, &tint,
		                iconSize / callTex->width, iconSize / callTex->height);
	}
}

std::vector<Discord::VoiceParticipant> MessageScreen::callParticipants() const {
	return VoiceControls::getActiveParticipants(channelId);
}

void MessageScreen::renderDmProfile(float y) {
	Discord::DiscordClient &client = Discord::DiscordClient::getInstance();
	Discord::Channel channel = client.getChannel(channelId);
	if (channel.recipients.empty()) {
		return;
	}
	const Discord::User &user = channel.recipients[0];
	Discord::UserProfile profile = client.getUserProfile(user.id);

	float infoY = y;
	std::string handle = "@" + user.username;
	drawText(10.0f, infoY, 0.5f, 0.45f, 0.45f, ScreenManager::colorText(), handle);
	if (user.bot) {
		float handleW = UI::measureText(handle, 0.45f, 0.45f);
		drawText(10.0f + handleW + 6.0f, infoY + 1.0f, 0.5f, 0.35f, 0.35f, ScreenManager::colorSelection(),
		         TR("profile.bot"));
	}
	infoY += 16.0f;

	if (!profile.pronouns.empty()) {
		drawText(10.0f, infoY, 0.5f, 0.38f, 0.38f, ScreenManager::colorTextMuted(), profile.pronouns);
		infoY += 15.0f;
	}

	infoY += 4.0f;

	if (!profile.bio.empty()) {
		auto bioLayout = UI::MarkdownRenderer::get(profile.bio, 300.0f, 0.4f, 13.0f / 0.4f);
		float contentHeight = UI::MarkdownRenderer::heightOf(*bioLayout, -1) + 8.0f;

		float bioStartY = infoY;
		float viewHeight = BOTTOM_SCREEN_HEIGHT - bioStartY - 43.0f;
		float maxScroll = std::max(0.0f, contentHeight - viewHeight);
		bottomScrollY = std::clamp(bottomScrollY, 0.0f, maxScroll);
		UI::drawScrollbar(maxScroll, bottomScrollY, bioStartY, viewHeight);

		infoY -= bottomScrollY;
		UI::MarkdownRenderer::draw(*bioLayout, 10.0f, infoY, 0.4f, ScreenManager::colorText(), -1);
		infoY += UI::MarkdownRenderer::heightOf(*bioLayout, -1) + 8.0f;
	}

	time_t created = MessageUtils::snowflakeToTimestamp(user.id);
	if (created > 0) {
		std::string since = MessageUtils::getLocalDateString(MessageUtils::getISOTimestamp(created));
		drawText(10.0f, infoY, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(),
		         Core::I18n::format(TR("profile.member_since"), since));
	}
}

void MessageScreen::renderCallParticipants(float y, const std::vector<Discord::VoiceParticipant> &participants) {
	VoiceControls::drawParticipantList(y, participants);
}

bool MessageScreen::isCallableChannel() const {
	if (channelType == 1 || channelType == 3) {
		Discord::Channel ch = Discord::DiscordClient::getInstance().getChannel(channelId);
		return ch.recipients.empty() || !ch.recipients[0].bot;
	}
	if (channelType == 2 || channelType == 13) {
		return true;
	}
	return false;
}

bool MessageScreen::isCallActive() const {
	Discord::VoiceClient &voice = Discord::VoiceClient::getInstance();
	return voice.getState() != Discord::VoiceState::DISCONNECTED;
}

void MessageScreen::startCall() {
	bool ongoing = !callParticipants().empty();
	std::string guild = Discord::DiscordClient::getInstance().getGuildIdFromChannel(channelId);
	if (guild.empty()) {
		guild = "DM";
	}
	Discord::VoiceClient::getInstance().connect(guild, channelId, !ongoing);
}

std::unordered_set<std::string> MessageScreen::getVisibleTwemojis() {
	std::unordered_set<std::string> visible;
	std::lock_guard<std::recursive_mutex> lock(messageMutex);

	const float SCREEN_HEIGHT = 240.0f;
	float yOffset = std::max(0.0f, SCREEN_HEIGHT - totalContentHeight);
	float yStart = -currentScrollY + yOffset;
	const float MARGIN = 10.0f;
	const float TOP_MARGIN = 30.0f;

	for (size_t i = 0; i < messages.size(); i++) {
		if (i >= messagePositions.size() || i >= messageHeights.size()) {
			break;
		}

		float msgY = yStart + messagePositions[i];
		float msgH = messageHeights[i];

		if (msgY + msgH < -TOP_MARGIN || msgY > SCREEN_HEIGHT + MARGIN) {
			continue;
		}

		const auto &msg = messages[i];

		for (size_t cursor = 0; cursor < msg.content.length();) {
			size_t nextC = cursor;
			uint32_t cp = Utils::Utf8::decodeNext(msg.content, nextC);
			if (Utils::Utf8::isEmoji(cp)) {
				visible.insert(Utils::Utf8::utf8ToHex(Utils::Utf8::getEmojiSequence(msg.content, cursor)));
			} else {
				cursor = nextC;
			}
		}

		for (const auto &r : msg.reactions) {
			if (r.emoji.id.empty()) {
				visible.insert(Utils::Utf8::utf8ToHex(r.emoji.name));
			}
		}
	}
	return visible;
}

void MessageScreen::catchUpMessages() {
	if (channelId.empty()) {
		return;
	}

	Discord::DiscordClient::getInstance().fetchMessagesAsync(
	    channelId, 50, [this, token = aliveToken](const std::vector<Discord::Message> &fetched) {
		    if (!*token || fetched.empty()) {
			    return;
		    }

		    std::lock_guard<std::recursive_mutex> lock(messageMutex);
		    if (!*token) {
			    return;
		    }

		    std::string latestRealId = getLatestRealMessageId();

		    if (latestRealId.empty()) {

			    replaceHistory(fetched);
			    rebuildLayoutCache();
			    return;
		    }

		    int foundIndex = -1;
		    for (size_t i = 0; i < fetched.size(); i++) {
			    if (fetched[i].id == latestRealId) {
				    foundIndex = i;
				    break;
			    }
		    }

		    bool addedAny = false;
		    if (foundIndex != -1) {

			    for (int i = foundIndex - 1; i >= 0; i--) {
				    messages.push_back(fetched[i]);
				    addedAny = true;
			    }
		    } else {
			    for (int i = (int)fetched.size() - 1; i >= 0; i--) {
				    if (fetched[i].id > latestRealId) {
					    this->messages.push_back(fetched[i]);
					    addedAny = true;
				    }
			    }
		    }

		    if (addedAny) {
			    Logger::log("[UI] Merged %d new messages from catch-up", addedAny);
			    bool following = followsNewMessages();
			    rebuildLayoutCache();
			    syncScrollAfterRebuild(following, true);
			    if (!following) {
				    showNewMessageIndicator = true;
				    newMessageCount += addedAny;
			    }
		    }
	    });
}

int MessageScreen::slowmodeRemainingSeconds() const {
	if (channelSlowmodeSeconds <= 0) {
		return 0;
	}
	auto it = channelLastSentAtMs.find(channelId);
	if (it == channelLastSentAtMs.end()) {
		return 0;
	}
	uint64_t now = osGetTime();
	uint64_t elapsedMs = (now >= it->second) ? (now - it->second) : 0;
	uint64_t limitMs = (uint64_t)channelSlowmodeSeconds * 1000ULL;
	if (elapsedMs >= limitMs) {
		return 0;
	}
	return (int)((limitMs - elapsedMs + 999ULL) / 1000ULL);
}

std::string MessageScreen::extractInviteCodeFromContent(const std::string &content) {
	if (content.empty()) {
		return "";
	}
	static const char *prefixes[] = {"discord.gg/", "discord.com/invite/", "discordapp.com/invite/"};
	for (const char *prefix : prefixes) {
		size_t pos = content.find(prefix);
		if (pos == std::string::npos) {
			continue;
		}
		size_t start = pos + strlen(prefix);
		size_t end = start;
		while (end < content.size()) {
			unsigned char ch = (unsigned char)content[end];
			if (std::isalnum(ch) || ch == '-' || ch == '_') {
				end++;
			} else {
				break;
			}
		}
		if (end > start) {
			return content.substr(start, end - start);
		}
	}
	return "";
}

float MessageScreen::drawInviteCard(const std::string &code, float x, float y, float maxWidth) {
	auto &client = Discord::DiscordClient::getInstance();
	Discord::InviteInfo info = client.getCachedInviteInfo(code);
	if (!info.loaded && !info.failed) {
		client.fetchInviteInfo(code);
	}
	float cardW = std::min(maxWidth, 300.0f);
	float cardH = 38.0f;
	drawRoundedRect(x, y, 0.48f, cardW, cardH, 6.0f, ScreenManager::colorEmbed());
	C2D_DrawRectSolid(x, y + 4.0f, 0.49f, 3.0f, cardH - 8.0f, ScreenManager::colorSuccess());

	std::string title = info.loaded ? info.guildName : ("discord.gg/" + code);
	drawRichText(x + 9.0f, y + 4.0f, 0.51f, 0.42f, 0.42f, ScreenManager::colorText(),
	             getTruncatedRichText(title, cardW - 18.0f, 0.42f, 0.42f));

	std::string meta;
	if (info.loaded) {
		meta = std::to_string(info.presenceCount) + " " + TR("status.online") + "  \u2022  " +
		       std::to_string(info.memberCount) + " " + TR("server.members") + "  [\uE002: " + TR("server.join") + "]";
	} else if (info.failed) {
		meta = TR("invite.invalid");
	} else {
		meta = TR("common.loading");
	}
	drawText(x + 9.0f, y + 21.0f, 0.51f, 0.32f, 0.32f, ScreenManager::colorTextMuted(),
	         getTruncatedText(meta, cardW - 18.0f, 0.32f, 0.32f));
	return y + 42.0f;
}

float MessageScreen::drawVoiceMessageCard(const Discord::Attachment &att, float x, float y, float maxWidth) {
	float cardW = std::min(maxWidth, 260.0f);
	float cardH = 32.0f;
	drawRoundedRect(x, y, 0.48f, cardW, cardH, 10.0f, ScreenManager::colorEmbedMedia());

	// Play circle button
	drawCircle(x + 16.0f, y + 16.0f, 0.50f, 10.0f, ScreenManager::colorAccent());
	C2D_DrawTriangle(x + 13.0f, y + 11.0f, ScreenManager::colorWhite(), x + 13.0f, y + 21.0f,
	                 ScreenManager::colorWhite(), x + 21.0f, y + 16.0f, ScreenManager::colorWhite(), 0.52f);

	// Decode base64 waveform bars
	std::vector<unsigned char> samples;
	if (!att.waveform.empty()) {
		samples = Utils::Base64::decode(att.waveform);
	}
	const int bars = 28;
	float waveX = x + 32.0f;
	float waveW = cardW - 84.0f;
	float step = waveW / (float)bars;
	for (int i = 0; i < bars; ++i) {
		float amp = 0.25f;
		if (!samples.empty()) {
			size_t idx = (size_t)((double)i * samples.size() / bars);
			if (idx >= samples.size()) idx = samples.size() - 1;
			amp = std::max(0.15f, (float)samples[idx] / 255.0f);
		} else {
			amp = 0.25f + 0.45f * std::fabs(std::sin((float)i * 0.65f));
		}
		float bh = std::max(3.0f, amp * 20.0f);
		float bx = waveX + i * step;
		float by = y + (cardH - bh) / 2.0f;
		C2D_DrawRectSolid(bx, by, 0.51f, std::max(2.0f, step - 1.5f), bh, ScreenManager::colorLink());
	}

	int totalSec = (int)std::round(att.durationSecs);
	char durBuf[16];
	snprintf(durBuf, sizeof(durBuf), "%d:%02d", totalSec / 60, totalSec % 60);
	drawText(x + cardW - 44.0f, y + 9.0f, 0.52f, 0.40f, 0.40f, ScreenManager::colorText(), durBuf);
	return y + 36.0f;
}

void MessageScreen::openGifPicker() {
	mediaMode = MediaMode::GIFS;
	gifFavoritesTab = false;
	mediaItems.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus = TR("common.loading");
	mediaResults = std::make_shared<MediaResults>();
	Discord::DiscordClient::getInstance().fetchTrendingGifs(
	    [result = mediaResults](std::vector<Discord::GifResult> gifs, bool success) {
		    std::lock_guard<std::mutex> lock(result->mutex);
		    for (auto &gif : gifs) {
			    std::string title = gif.title.empty() ? "GIF" : gif.title;
			    result->items.push_back({std::move(title), std::move(gif.url), std::move(gif.previewUrl), false});
		    }
		    result->success = success;
		    result->done = true;
	    });
}

void MessageScreen::loadFavoriteGifItems() {
	mediaItems.clear();
	auto favs = Config::getInstance().getFavoriteGifs();
	for (const auto &g : favs) {
		mediaItems.push_back({g.title.empty() ? "GIF" : g.title, g.url, g.previewUrl, false});
	}
	mediaStatus = mediaItems.empty() ? TR("gifs.favorites_empty") : "";
}

void MessageScreen::uploadFiles(const std::vector<std::string> &paths, std::unique_lock<std::recursive_mutex> &lock) {
	if (paths.empty()) {
		return;
	}
	if (paths.size() == 1) {
		size_t slash = paths[0].find_last_of('/');
		std::string name = (slash != std::string::npos) ? paths[0].substr(slash + 1) : paths[0];
		uploadFile(paths[0], name, lock);
		return;
	}
	auto &client = Discord::DiscordClient::getInstance();
	auto &screens = ScreenManager::getInstance();
	if (uploadResult) {
		screens.showToast(TR("media.uploading"));
		return;
	}
	if (!client.canSendMessage(channelId)) {
		screens.showToast(TR("message.no_permission"));
		return;
	}
	long long totalBytes = 0;
	for (const auto &p : paths) {
		struct stat info {};
		if (stat(p.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
			screens.showToast(TR("media.file_error"));
			return;
		}
		totalBytes += info.st_size;
	}
	if (totalBytes > Network::MAX_ATTACHMENT_BYTES) {
		screens.showToast(TR("media.file_size"));
		return;
	}

	std::string label = std::to_string(paths.size()) + " files";
	lock.unlock();
	auto caption = runKeyboard(Core::I18n::format(TR("media.caption"), label), "", true, 500);
	lock.lock();
	if (caption.button != SWKBD_BUTTON_RIGHT) {
		return;
	}

	mediaMode = MediaMode::CLOSED;
	uploadResult = std::make_shared<UploadResult>();
	screens.showToast(TR("media.uploading"));
	client.sendAttachments(channelId, paths, caption.text,
	                       [result = uploadResult](const Discord::Message &msg, bool success, int code) {
		                       std::lock_guard<std::mutex> resultLock(result->mutex);
		                       result->message = msg;
		                       result->success = success;
		                       result->code = code;
		                       result->done = true;
	                       });
}

void MessageScreen::openSlashCommands() {
	mediaMode = MediaMode::SLASH_COMMANDS;
	mediaItems.clear();
	slashCommands.clear();
	mediaIndex = mediaFirst = keyRepeatTimer = 0;
	mediaTapIndex = -1;
	mediaStatus = TR("common.loading");
	mediaResults = std::make_shared<MediaResults>();
	auto token = aliveToken;
	Discord::DiscordClient::getInstance().fetchApplicationCommands(
	    guildId, [this, token, result = mediaResults](std::vector<Discord::ApplicationCommand> cmds, bool ok) {
		    std::lock_guard<std::mutex> lock(result->mutex);
		    if (*token) {
			    slashCommands = cmds;
		    }
		    for (const auto &c : cmds) {
			    std::string lbl = "/" + c.name;
			    if (!c.description.empty()) {
				    lbl += " - " + c.description;
			    }
			    result->items.push_back({std::move(lbl), c.id, c.applicationId, false});
		    }
		    result->success = ok;
		    result->done = true;
	    });
}

void MessageScreen::executeSlashCommand(const Discord::ApplicationCommand &cmd,
                                        std::unique_lock<std::recursive_mutex> &lock) {
	std::vector<std::pair<std::string, std::string>> values;
	for (const auto &opt : cmd.options) {
		std::string hint = "/" + cmd.name + " " + opt.name;
		if (!opt.description.empty()) {
			hint += ": " + opt.description;
		}
		if (!opt.choices.empty()) {
			hint += " (";
			for (size_t i = 0; i < opt.choices.size() && i < 4; ++i) {
				if (i > 0) hint += "/";
				hint += opt.choices[i].first;
			}
			hint += ")";
		} else if (!opt.required) {
			hint += " (optional)";
		}

		std::string initial = !opt.choices.empty() ? opt.choices[0].second : "";
		lock.unlock();
		auto res = runKeyboard(hint, initial, false, 200);
		lock.lock();
		if (res.button != SWKBD_BUTTON_RIGHT) {
			if (opt.required) {
				return;
			}
			continue;
		}
		if (res.text.empty()) {
			if (opt.required) {
				ScreenManager::getInstance().showToast(TR("slash.required_missing"));
				return;
			}
			continue;
		}
		// Match choice name -> choice value if user typed the label
		std::string finalVal = res.text;
		for (const auto &ch : opt.choices) {
			if (strcasecmp(ch.first.c_str(), res.text.c_str()) == 0) {
				finalVal = ch.second;
				break;
			}
		}
		values.push_back({opt.name, finalVal});
	}

	mediaMode = MediaMode::CLOSED;
	std::string nonce = std::to_string(osGetTime());
	ScreenManager::getInstance().showToast("/" + cmd.name + "...");
	Discord::DiscordClient::getInstance().sendSlashCommand(
	    channelId, guildId, cmd, values, nonce, [](bool ok) {
		    if (!ok) {
			    ScreenManager::getInstance().showToast(TR("slash.failed"));
		    }
	    });
}

void MessageScreen::openVoiceRecorder() {
	stopVoiceRecording(false);
	mediaMode = MediaMode::VOICE_RECORD;
	mediaItems.clear();
	mediaIndex = mediaFirst = 0;
	voiceRecordedReady = false;
	voiceRecordDuration = 0.0;
	voiceRecordOgg.clear();
	voiceRecordPeaks.clear();
	voiceRecordWaveform.clear();
	mediaStatus = TR("voice_msg.ready");
}

void MessageScreen::stopVoiceRecording(bool keepAudio) {
	if (voiceRecording) {
		voiceRecording = false;
		if (voiceRecorder) {
			voiceRecorder->stop();
			voiceRecorder.reset();
		}
		if (keepAudio && voiceOggWriter) {
			voiceRecordDuration = (double)(osGetTime() - voiceRecordStartMs) / 1000.0;
			if (voiceRecordDuration > 30.0) {
				voiceRecordDuration = 30.0;
			}
			voiceRecordOgg = voiceOggWriter->finish();
			voiceRecordWaveform = Utils::OggOpus::Writer::buildWaveformBase64(voiceRecordPeaks);
			voiceRecordedReady = !voiceRecordOgg.empty();
			mediaStatus = voiceRecordedReady ? TR("voice_msg.recorded") : TR("voice_msg.empty");
		}
		voiceOggWriter.reset();
	} else if (!keepAudio) {
		voiceRecorder.reset();
		voiceOggWriter.reset();
		voiceRecordedReady = false;
		voiceRecordOgg.clear();
		voiceRecordPeaks.clear();
	}
}

void MessageScreen::updateVoiceRecorder() {
	if (!voiceRecording || !voiceRecorder || !voiceOggWriter) {
		return;
	}
	int16_t pcm[Discord::VoiceCapture::FRAME_SAMPLES];
	uint8_t opusBuf[256];
	int framesThisTick = 0;
	while (framesThisTick < 6 && voiceRecorder->readFrame(pcm)) {
		framesThisTick++;
		int peak = 0;
		for (int i = 0; i < Discord::VoiceCapture::FRAME_SAMPLES; ++i) {
			int a = std::abs((int)pcm[i]);
			if (a > peak) peak = a;
		}
		voiceRecordPeaks.push_back((uint8_t)std::clamp(peak / 128, 0, 255));
		int encoded = voiceRecorder->encode(pcm, opusBuf, sizeof(opusBuf));
		if (encoded > 0) {
			voiceOggWriter->addPacket(opusBuf, (size_t)encoded, 960);
		}
	}
	uint64_t elapsed = osGetTime() - voiceRecordStartMs;
	if (elapsed >= 30000) {
		stopVoiceRecording(true);
	}
}

void MessageScreen::sendRecordedVoiceMessage() {
	if (voiceRecordOgg.empty()) {
		return;
	}
	auto &client = Discord::DiscordClient::getInstance();
	if (!client.canSendMessage(channelId)) {
		ScreenManager::getInstance().showToast(TR("message.no_permission"));
		return;
	}
	auto ogg = std::move(voiceRecordOgg);
	double dur = voiceRecordDuration;
	std::string wave = voiceRecordWaveform;
	voiceRecordedReady = false;
	mediaMode = MediaMode::CLOSED;
	ScreenManager::getInstance().showToast(TR("voice_msg.sending"));

	auto token = aliveToken;
	client.sendVoiceMessage(channelId, ogg, dur, wave,
	                        [this, token](const Discord::Message &msg, bool ok, int) {
		                        if (!*token) return;
		                        if (ok && !msg.id.empty()) {
			                        onMessageCreate(msg);
		                        }
		                        ScreenManager::getInstance().showToast(
		                            TR(ok ? "voice_msg.sent" : "voice_msg.failed"));
	                        });
}

void MessageScreen::openReactionsViewer(const Discord::Message &msg) {
	if (msg.reactions.empty()) {
		return;
	}
	reactionTargetMsgId = msg.id;
	reactionTargetList = msg.reactions;
	mediaMode = MediaMode::REACTIONS;
	loadReactionUsersTab(0);
}

void MessageScreen::loadReactionUsersTab(int tabIdx) {
	if (reactionTargetList.empty()) {
		return;
	}
	reactionTabIndex = std::clamp(tabIdx, 0, (int)reactionTargetList.size() - 1);
	mediaItems.clear();
	mediaIndex = mediaFirst = 0;
	mediaStatus = TR("common.loading");
	mediaResults = std::make_shared<MediaResults>();
	const auto &emoji = reactionTargetList[reactionTabIndex].emoji;
	Discord::DiscordClient::getInstance().fetchReactionUsers(
	    channelId, reactionTargetMsgId, emoji, [result = mediaResults](std::vector<Discord::User> users, bool ok) {
		    std::lock_guard<std::mutex> lock(result->mutex);
		    for (const auto &u : users) {
			    std::string disp = u.global_name.empty() ? u.username : (u.global_name + " (@" + u.username + ")");
			    result->items.push_back({std::move(disp), u.id, u.username, false});
		    }
		    result->success = ok;
		    result->done = true;
	    });
}

void MessageScreen::openGroupMembers() {
	mediaMode = MediaMode::GROUP_MEMBERS;
	mediaItems.clear();
	mediaIndex = mediaFirst = 0;
	mediaStatus.clear();
	auto &client = Discord::DiscordClient::getInstance();
	Discord::Channel ch = client.getChannel(channelId);
	for (const auto &u : ch.recipients) {
		std::string disp = u.global_name.empty() ? u.username : (u.global_name + " (@" + u.username + ")");
		mediaItems.push_back({disp, u.id, u.username, false});
	}
	if (mediaItems.empty()) {
		mediaStatus = TR("media.empty");
	}
}

void MessageScreen::openGroupAddMember() {
	mediaMode = MediaMode::GROUP_ADD_MEMBER;
	mediaItems.clear();
	mediaIndex = mediaFirst = 0;
	mediaStatus.clear();
	auto &client = Discord::DiscordClient::getInstance();
	Discord::Channel ch = client.getChannel(channelId);
	std::set<std::string> existing;
	for (const auto &r : ch.recipients) {
		existing.insert(r.id);
	}
	for (const auto &rel : client.getRelationships()) {
		if (rel.type != 1 || existing.count(rel.user.id) > 0) {
			continue;
		}
		std::string disp = rel.user.global_name.empty() ? rel.user.username : rel.user.global_name;
		mediaItems.push_back({disp, rel.user.id, rel.user.username, false});
	}
	if (mediaItems.empty()) {
		mediaStatus = TR("friends.empty");
	}
}

void MessageScreen::openMemberRoles(const Discord::User &user) {
	mediaMode = MediaMode::MEMBER_ROLES;
	mediaItems.clear();
	mediaIndex = mediaFirst = 0;
	mediaStatus.clear();

	auto &client = Discord::DiscordClient::getInstance();
	std::lock_guard<std::recursive_mutex> lock(client.getMutex());
	const Discord::Guild *g = client.getGuildPtr(profileTargetGuildId);
	if (!g) {
		mediaStatus = TR("media.empty");
		return;
	}
	Discord::Member mem = client.getMember(profileTargetGuildId, user.id);
	Discord::UserProfile prof = client.getUserProfile(user.id);
	std::set<std::string> userRoles(mem.role_ids.begin(), mem.role_ids.end());
	for (const auto &rid : prof.roleIds) {
		userRoles.insert(rid);
	}

	std::vector<Discord::Role> sortedRoles = g->roles;
	std::sort(sortedRoles.begin(), sortedRoles.end(),
	          [](const Discord::Role &a, const Discord::Role &b) { return a.position > b.position; });
	for (const auto &r : sortedRoles) {
		if (r.id == g->id || r.name == "@everyone") {
			continue;
		}
		bool has = userRoles.count(r.id) > 0;
		mediaItems.push_back({std::string(has ? "[X] " : "[ ] ") + r.name, r.id, has ? "1" : "0", false});
	}
	if (mediaItems.empty()) {
		mediaStatus = TR("media.empty");
	}
}

void MessageScreen::jumpToPresent() {
	viewingOldHistory = false;
	isLoading = true;
	hasMoreHistory = true;
	auto token = aliveToken;
	Discord::DiscordClient::getInstance().fetchMessagesAsync(
	    channelId, 50, [this, token](const std::vector<Discord::Message> &fetched) {
		    if (!*token) return;
		    std::lock_guard<std::recursive_mutex> lock(messageMutex);
		    if (!*token) return;
		    replaceHistory(fetched);
		    rebuildLayoutCache();
		    selectedIndex = std::max(0, (int)messages.size() - 1);
		    scrollToBottom();
		    currentScrollY = targetScrollY;
		    showNewMessageIndicator = false;
		    newMessageCount = 0;
		    isLoading = false;
	    });
}

void MessageScreen::openCameraCapture() {
	mediaMode = MediaMode::CLOSED;
	auto token = aliveToken;
	cameraCapture = std::make_unique<CameraCapture>([this, token](const std::string &photoPath) {
		if (!*token || photoPath.empty()) {
			return;
		}
		auto caption = runKeyboard(TR("camera.caption_hint"), "", true, 500);
		if (caption.button != SWKBD_BUTTON_RIGHT) {
			return;
		}
		uploadResult = std::make_shared<UploadResult>();
		ScreenManager::getInstance().showToast(TR("media.uploading"));
		Discord::DiscordClient::getInstance().sendAttachment(
		    channelId, photoPath, caption.text,
		    [result = uploadResult](const Discord::Message &msg, bool success, int code) {
			    std::lock_guard<std::mutex> resultLock(result->mutex);
			    result->message = msg;
			    result->success = success;
			    result->code = code;
			    result->done = true;
		    });
	});
}

bool MessageScreen::openFirstImageInViewer(const Discord::Message &msg) {
	for (const auto &a : msg.attachments) {
		if (isImageAttachment(a)) {
			std::string disp = attachmentUrl(a);
			std::string save = a.url.empty() ? disp : a.url;
			imageViewer = std::make_unique<ImageViewer>(disp, save, a.filename);
			return true;
		}
	}
	for (const auto &e : msg.embeds) {
		std::string disp;
		std::string save;
		if (!e.gif_url.empty()) {
			disp = e.gif_url;
			save = e.gif_url;
		} else if (!e.image_url.empty()) {
			disp = e.image_proxy_url.empty() ? e.image_url : e.image_proxy_url;
			save = e.image_url;
		} else if (!e.thumbnail_url.empty()) {
			disp = e.thumbnail_proxy_url.empty() ? e.thumbnail_url : e.thumbnail_proxy_url;
			save = e.thumbnail_url;
		}
		if (!disp.empty()) {
			imageViewer = std::make_unique<ImageViewer>(disp, save, "");
			return true;
		}
	}
	return false;
}

bool MessageScreen::saveFirstAttachmentToSd(const Discord::Message &msg) {
	std::string url;
	std::string filename;
	if (!msg.attachments.empty()) {
		url = msg.attachments[0].url.empty() ? msg.attachments[0].proxy_url : msg.attachments[0].url;
		filename = msg.attachments[0].filename;
	} else {
		for (const auto &e : msg.embeds) {
			if (!e.image_url.empty()) {
				url = e.image_url;
				break;
			}
			if (!e.gif_url.empty()) {
				url = e.gif_url;
				break;
			}
			if (!e.thumbnail_url.empty()) {
				url = e.thumbnail_url;
				break;
			}
		}
	}
	if (url.empty()) {
		return false;
	}
	ScreenManager::getInstance().showToast(TR("viewer.saving"));
	Discord::DiscordClient::getInstance().downloadUrlToSd(
	    url, filename, [](const std::string &, bool ok) {
		    ScreenManager::getInstance().showToast(TR(ok ? "viewer.saved_toast" : "viewer.save_failed"));
	    });
	return true;
}

} // namespace UI
