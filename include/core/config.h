#ifndef CONFIG_H
#define CONFIG_H

#define DISCORD_GATEWAY_QUERY "/?v=10&encoding=json&compress=zlib-stream"
#define DISCORD_GATEWAY_URL "wss://gateway.discord.gg" DISCORD_GATEWAY_QUERY
#define DISCORD_REMOTE_AUTH_URL "wss://remote-auth-gateway.discord.gg/?v=2"
#define DISCORD_QR_BASE_URL "https://discord.com/ra/"

#define APP_NAME "HandCord"

#define STRINGIFY(x) #x
#define TOSTRING(x) STRINGIFY(x)

#define APP_VERSION                                                                                                    \
	TOSTRING(APP_VERSION_MAJOR)                                                                                        \
	"." TOSTRING(APP_VERSION_MINOR) "." TOSTRING(APP_VERSION_MICRO)
#define APP_USER_AGENT "HandCord/" APP_VERSION " (Nintendo 3DS)"

#define HTTP_TIMEOUT_SECONDS 30

#define TOP_SCREEN_WIDTH 400
#define TOP_SCREEN_HEIGHT 240
#define BOTTOM_SCREEN_WIDTH 320
#define BOTTOM_SCREEN_HEIGHT 240

#define CONFIG_DIR_PATH "sdmc:/3ds/HandCord"
#define LEGACY_CONFIG_DIR_PATH "sdmc:/3ds/TriCord"

#include "core/i18n.h"
#include <3ds.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct Theme {
	u32 bg;
	u32 bg_dark;
	u32 bg_light;
	u32 accent;
	u32 selection;
	u32 separator;
	u32 header_border;
	u32 overlay;
	u32 pure_white;

	u32 text;
	u32 text_muted;
	u32 link;

	u32 embed_bg;
	u32 embed_media_bg;
	u32 reaction_bg;
	u32 reaction_me_bg;
	u32 input_bg;

	u32 success;
	u32 error;

	std::string name;
	std::string author;
	std::string description;
};

class Config {
  public:
	struct Account {
		std::string name;
		std::string token;
	};

	static Config &getInstance() {
		static Config instance;
		return instance;
	}

	void load();
	void save();

	void loadSettings();
	void saveSettings();

	std::string getToken() const;
	void setToken(const std::string &newToken);

	const std::vector<Account> &getAccounts() const { return accounts; }
	void addAccount(const std::string &name, const std::string &token);
	void removeAccount(int index);
	void selectAccount(int index);
	int getCurrentAccountIndex() const { return currentAccountIndex; }
	void updateCurrentAccountName(const std::string &name);

	bool hasToken() const { return !accounts.empty(); }

	int getTimezoneOffset() const { return timezoneOffset; }
	void setTimezoneOffset(int offset);

	std::string getLanguage() const { return language; }
	void setLanguage(const std::string &lang) {
		language = lang;
		Core::I18n::getInstance().loadLanguage(lang);
		saveSettings();
	}

	const Theme &getTheme() const;
	void setCustomTheme(const Theme &theme) { customTheme = theme; }

	bool isCustomThemeEnabled() const { return customThemeEnabled; }
	void setCustomThemeEnabled(bool enabled);

	std::string getSelectedThemeName() const { return selectedThemeName; }
	void setSelectedThemeName(const std::string &name);

	int getThemeType() const { return themeType; }
	void setThemeType(int type);
	bool isTypingIndicatorEnabled() const { return typingIndicatorEnabled; }
	void setTypingIndicatorEnabled(bool enabled);
	bool isNotificationSoundEnabled() const { return notificationSound; }
	void setNotificationSoundEnabled(bool enabled);
	bool isNotificationLedEnabled() const { return notificationLed; }
	void setNotificationLedEnabled(bool enabled);
	int getNotificationLedColor() const { return notificationLedColor; }
	void setNotificationLedColor(int colorIndex);
	bool isLidStandbyEnabled() const { return lidStandbyEnabled; }
	void setLidStandbyEnabled(bool enabled);
	int getLidStandbyMinutes() const { return lidStandbyMinutes; }
	void setLidStandbyMinutes(int minutes);
	bool isFileLoggingEnabled() const { return fileLoggingEnabled; }
	void setFileLoggingEnabled(bool enabled);

	bool isWideTopEnabled() const { return wideTop; }
	void setWideTopEnabled(bool enabled);
	bool isGifAutoplayEnabled() const { return gifAutoplay; }
	void setGifAutoplayEnabled(bool enabled);
	bool isMediaPlaybackEnabled() const { return mediaPlayback; }
	void setMediaPlaybackEnabled(bool enabled);
	bool isAutoCheckUpdatesEnabled() const { return autoCheckUpdates; }
	void setAutoCheckUpdatesEnabled(bool enabled);

	bool isShowAvatarsEnabled() const { return showAvatars; }
	void setShowAvatarsEnabled(bool enabled);
	bool isShowServerIconsEnabled() const { return showServerIcons; }
	void setShowServerIconsEnabled(bool enabled);
	bool isShowHiddenChannelsEnabled() const { return showHiddenChannels; }
	void setShowHiddenChannelsEnabled(bool enabled);

	bool isDisclaimerAccepted() const { return disclaimerAccepted; }
	void setDisclaimerAccepted(bool accepted);

	int getMicVolume() const { return micVolume; }
	void setMicVolume(int volumePercent);

	int getUserVolume(const std::string &userId) const;
	void setUserVolume(const std::string &userId, int volumePercent);

	struct FavoriteGif {
		std::string title;
		std::string url;
		std::string previewUrl;
	};

	void loadFavoriteGifs();
	void saveFavoriteGifs();
	std::vector<FavoriteGif> getFavoriteGifs() const;
	bool isFavoriteGif(const std::string &url) const;
	bool toggleFavoriteGif(const std::string &title, const std::string &url, const std::string &previewUrl);

	void loadTheme();

	std::vector<std::string> getAvailableThemes();
	bool loadThemeFromFile(const std::string &name);
	void deleteTheme(const std::string &name);

  private:
	Config();
	std::vector<Account> accounts;
	int currentAccountIndex;
	int timezoneOffset;
	std::string language;
	int themeType;
	bool typingIndicatorEnabled;
	bool notificationSound;
	bool notificationLed = true;
	int notificationLedColor = 0; // 0=StreetPass Green, 1=Blurple, 2=Amber, 3=Pink, 4=Cyan
	bool lidStandbyEnabled = false;
	int lidStandbyMinutes = 30; // 15, 30, 60, 120, 240, 0=Unlimited
	bool fileLoggingEnabled;
	bool disclaimerAccepted;
	bool showAvatars;
	bool showServerIcons;
	bool showHiddenChannels;
	bool wideTop = false;
	bool gifAutoplay = true;
	bool mediaPlayback = true;
	bool autoCheckUpdates = true;

	int micVolume;
	std::unordered_map<std::string, int> userVolumes;
	std::vector<FavoriteGif> favoriteGifs;

	bool customThemeEnabled;
	std::string selectedThemeName;
	Theme customTheme;

	mutable std::recursive_mutex mutex;

	static Theme getDarkPreset();
	static Theme getLightPreset();
};

#endif // CONFIG_H
