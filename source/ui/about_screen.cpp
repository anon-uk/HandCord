#include "ui/about_screen.h"
#include "core/config.h"
#include "core/i18n.h"
#include "core/updater.h"
#include "ui/image_manager.h"
#include "ui/screen_manager.h"
#include "utils/message_utils.h"
#include <3ds.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace UI {

AboutScreen::AboutScreen() : animTimer(0.0f), logoBounce(0.0f), scrollOffset(0.0f), maxScroll(0.0f) {}

void AboutScreen::onEnter() {
	animTimer = 0.0f;
	logoBounce = 0.0f;
	scrollOffset = 0.0f;
}

void AboutScreen::update() {
	animTimer += 0.02f;
	logoBounce = std::sin(animTimer) * 5.0f;

	u32 kDown = hidKeysDown();
	u32 kHeld = hidKeysHeld();

	auto &updater = Core::Updater::getInstance();
	auto snap = updater.getSnapshot();

	if (kDown & KEY_B) {
		if (snap.state == Core::Updater::State::DOWNLOADING) {
			updater.cancelUpdate();
			return;
		}
		if (snap.state == Core::Updater::State::INSTALLING) {
			return;
		}
		ScreenManager::getInstance().returnToPreviousScreen();
		return;
	}

	if (kDown & KEY_X) {
		if (!updater.isBusy() && snap.state != Core::Updater::State::SUCCESS) {
			updater.checkForUpdates(false);
		}
		return;
	}

	if (kDown & KEY_A) {
		if (snap.state == Core::Updater::State::UPDATE_AVAILABLE) {
			updater.startUpdate();
			return;
		} else if (snap.state == Core::Updater::State::SUCCESS) {
			updater.relaunchOrExit();
			return;
		} else if (snap.state == Core::Updater::State::IDLE || snap.state == Core::Updater::State::UP_TO_DATE ||
		           snap.state == Core::Updater::State::ERROR) {
			updater.checkForUpdates(false);
			return;
		}
	}

	float scrollSpeed = 2.0f;
	if (kHeld & KEY_DOWN) {
		scrollOffset += scrollSpeed;
	}
	if (kHeld & KEY_UP) {
		scrollOffset -= scrollSpeed;
	}

	touchPosition touch;
	hidTouchRead(&touch);
	static touchPosition lastTouch = {0, 0};
	static bool isTouching = false;

	if (kDown & KEY_TOUCH) {
		// Action button at bottom (x: 20..300, y: 186..212)
		if (touch.px >= 20 && touch.px <= 300 && touch.py >= 186 && touch.py <= 212) {
			if (snap.state == Core::Updater::State::UPDATE_AVAILABLE) {
				updater.startUpdate();
			} else if (snap.state == Core::Updater::State::SUCCESS) {
				updater.relaunchOrExit();
			} else if (snap.state == Core::Updater::State::DOWNLOADING) {
				updater.cancelUpdate();
			} else if (!updater.isBusy()) {
				updater.checkForUpdates(false);
			}
			return;
		}
		isTouching = true;
		lastTouch = touch;
	} else if (kHeld & KEY_TOUCH) {
		if (isTouching) {
			float dy = (float)lastTouch.py - touch.py;
			scrollOffset += dy;
			lastTouch = touch;
		}
	} else {
		isTouching = false;
	}

	circlePosition pos;
	hidCircleRead(&pos);
	if (std::abs(pos.dy) > 20) {
		scrollOffset -= (float)pos.dy / 10.0f;
	}

	if (scrollOffset < 0.0f) {
		scrollOffset = 0.0f;
	}
	if (scrollOffset > maxScroll) {
		scrollOffset = maxScroll;
	}
}

void AboutScreen::renderTop(C3D_RenderTarget *target) {
	C2D_SceneBegin(target);
	C2D_TargetClear(target, ScreenManager::colorBackground());

	float centerX = 200.0f;
	float centerY = 104.0f;

	drawCircle(350, 40, 0.1f, 60.0f, C2D_Color32(88, 101, 242, 40));
	drawCircle(50, 200, 0.1f, 80.0f, C2D_Color32(235, 69, 158, 30));

	C3D_Tex *logo = ImageManager::getInstance().getLocalImage("romfs:/handcord-icon.png", true);
	if (logo) {
		ImageManager::ImageInfo info = ImageManager::getInstance().getImageInfo("romfs:/handcord-icon.png");
		float uMax = (float)info.originalW / logo->width;
		float vMax = (float)info.originalH / logo->height;
		Tex3DS_SubTexture sub = {(u16)info.originalW, (u16)info.originalH, 0.0f, 1.0f, uMax, 1.0f - vMax};
		C2D_Image img = {logo, &sub};

		float drawSize = 70.0f;
		float scale = drawSize / info.originalW;
		C2D_DrawImageAt(img, centerX - drawSize / 2.0f, centerY - 62.0f + logoBounce, 0.5f, nullptr, scale, scale);
	}

	drawCenteredRichText(centerY + 22.0f, 0.5f, 0.78f, 0.78f, ScreenManager::colorText(), "HandCord", 400.0f);

	float lineW = 100.0f;
	C2D_DrawRectSolid(centerX - lineW / 2, centerY + 18.0f, 0.5f, lineW, 2.0f, ScreenManager::colorAccent());

	auto snap = Core::Updater::getInstance().getSnapshot();
	std::string verStr = "Version " + std::string(APP_VERSION) + (snap.isHomebrew ? " (3DSX)" : " (CIA)");
	drawCenteredText(centerY + 46.0f, 0.5f, 0.46f, 0.46f, ScreenManager::colorTextMuted(), verStr, 400.0f);

	// Update status & progress display
	float statusY = centerY + 70.0f;
	switch (snap.state) {
	case Core::Updater::State::IDLE:
		drawCenteredText(statusY, 0.5f, 0.38f, 0.38f, ScreenManager::colorTextMuted(), TR("updater.tap_to_check"),
		                 400.0f);
		break;
	case Core::Updater::State::CHECKING:
		drawCenteredText(statusY, 0.5f, 0.42f, 0.42f, ScreenManager::colorLink(), TR("updater.checking"), 400.0f);
		break;
	case Core::Updater::State::UP_TO_DATE:
		drawCenteredText(statusY, 0.5f, 0.42f, 0.42f, ScreenManager::colorSuccess(), TR("updater.up_to_date"), 400.0f);
		break;
	case Core::Updater::State::UPDATE_AVAILABLE:
		drawRoundedRect(60.0f, statusY - 4.0f, 0.48f, 280.0f, 24.0f, 8.0f, ScreenManager::colorSuccess());
		drawCenteredText(statusY, 0.52f, 0.42f, 0.42f, ScreenManager::colorWhite(),
		                 Core::I18n::format(TR("updater.available"), snap.latestTag), 400.0f);
		break;
	case Core::Updater::State::DOWNLOADING: {
		float barX = 50.0f;
		float barW = 300.0f;
		float barH = 14.0f;
		drawRoundedRect(barX, statusY, 0.48f, barW, barH, 6.0f, ScreenManager::colorBackgroundLight());
		float pct = 0.0f;
		if (snap.bytesTotal > 0) {
			pct = std::clamp((float)snap.bytesDownloaded / (float)snap.bytesTotal, 0.0f, 1.0f);
			drawRoundedRect(barX, statusY, 0.50f, barW * pct, barH, 6.0f, ScreenManager::colorAccent());
		} else {
			float pulse = 0.25f + 0.5f * std::fabs(std::sin(animTimer * 3.0f));
			drawRoundedRect(barX, statusY, 0.50f, barW * pulse, barH, 6.0f, ScreenManager::colorAccent());
		}
		char progBuf[96];
		double dlMb = (double)snap.bytesDownloaded / (1024.0 * 1024.0);
		if (snap.bytesTotal > 0) {
			double totMb = (double)snap.bytesTotal / (1024.0 * 1024.0);
			snprintf(progBuf, sizeof(progBuf), "%s %.1f / %.1f MB (%d%%)", TR("updater.downloading").c_str(), dlMb,
			         totMb, (int)(pct * 100.0f));
		} else {
			snprintf(progBuf, sizeof(progBuf), "%s %.1f MB", TR("updater.downloading").c_str(), dlMb);
		}
		drawCenteredText(statusY + 19.0f, 0.52f, 0.38f, 0.38f, ScreenManager::colorText(), progBuf, 400.0f);
		break;
	}
	case Core::Updater::State::INSTALLING:
		drawCenteredText(statusY, 0.5f, 0.44f, 0.44f, ScreenManager::colorLink(), TR("updater.installing"), 400.0f);
		break;
	case Core::Updater::State::SUCCESS:
		drawRoundedRect(40.0f, statusY - 4.0f, 0.48f, 320.0f, 24.0f, 8.0f, ScreenManager::colorSuccess());
		drawCenteredText(statusY, 0.52f, 0.40f, 0.40f, ScreenManager::colorWhite(),
		                 TR(snap.isHomebrew ? "updater.success_3dsx" : "updater.success_cia"), 400.0f);
		break;
	case Core::Updater::State::ERROR:
		drawCenteredText(statusY, 0.5f, 0.40f, 0.40f, ScreenManager::colorError(),
		                 snap.errorMessage.empty() ? TR("common.error") : snap.errorMessage, 400.0f);
		break;
	}
}

void AboutScreen::renderBottom(C3D_RenderTarget *target) {
	C2D_SceneBegin(target);
	C2D_TargetClear(target, ScreenManager::colorBackgroundDark());

	auto snap = Core::Updater::getInstance().getSnapshot();

	float x = 20.0f;
	float y = 40.0f - scrollOffset;

	auto drawSectionTitle = [&](const std::string &title, bool first = false) {
		if (!first) {
			y += 12.0f;
		}
		float scale = 0.42f;
		drawText(x, y, 0.5f, scale, scale, ScreenManager::colorText(), title);
		float w = measureText(title, scale, scale);
		y += 13.0f;
		C2D_DrawRectSolid(x, y - 2.0f, 0.5f, w, 1.0f, ScreenManager::colorSeparator());
		y += 5.0f;
	};

	auto drawEntry = [&](const std::string &name, const std::string &desc) {
		drawText(x + 8.0f, y, 0.5f, 0.38f, 0.38f, ScreenManager::colorText(), name);
		float w = measureText(name, 0.38f, 0.38f);
		drawText(x + 12.0f + w, y + 1.0f, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(), " - " + desc);
		y += 14.0f;
	};

	bool firstSection = true;
	if (snap.state == Core::Updater::State::UPDATE_AVAILABLE && !snap.releaseNotes.empty()) {
		drawSectionTitle(Core::I18n::format(TR("updater.whats_new"), snap.latestTag), true);
		firstSection = false;
		std::string preview = snap.releaseNotes;
		if (preview.size() > 700) {
			preview = preview.substr(0, 700) + "...";
		}
		auto noteLines = MessageUtils::wrapText(preview, 276.0f, 0.34f);
		for (size_t i = 0; i < noteLines.size() && i < 16; ++i) {
			drawText(x + 4.0f, y, 0.5f, 0.34f, 0.34f, ScreenManager::colorText(), noteLines[i]);
			y += 12.0f;
		}
	}

	drawSectionTitle("Credits", firstSection);
	drawEntry("anon-uk", "HandCord Developer");
	drawEntry("2b-zipper", "Original TriCord Creator");
	drawEntry("Str4ky", "French Translation");
	drawEntry("AverageJohtonian", "Spanish Translation");
	drawEntry("RossoDev", "Italian Translation");
	drawEntry("MorrisTheGamer", "German Translation");
	drawEntry("ReisuErx", "Polish Translation");
	drawEntry("wiretoscreen", "Brazilian Portuguese Translation");
	drawEntry("murloc-tinyfin", "Simplified Chinese Translation");
	drawEntry("Discord Userdoccers", "API Research");

	y += 2.0f;
	drawText(x + 8.0f, y, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(), "And all other contributors!");
	y += 12.0f;

	drawSectionTitle("Built With");
	auto drawLib = [&](const std::string &name) {
		drawText(x + 8.0f, y, 0.5f, 0.36f, 0.36f, ScreenManager::colorText(), "\u2022 " + name);
		y += 13.0f;
	};
	drawLib("libctru, citro3d, citro2d");
	drawLib("libcurl, mbedtls, zlib, FFmpeg");
	drawLib("libopus, mlspp, libdave");
	drawLib("WebRTC AECM, ThorVG");
	drawLib("RapidJSON, stb_image, qrcodegen");
	drawLib("Twemoji Assets");

	y += 2.0f;
	drawText(x + 8.0f, y, 0.5f, 0.35f, 0.35f, ScreenManager::colorTextMuted(), "License texts: romfs:/licenses");
	y += 12.0f;

	drawSectionTitle("Source Code");
	drawText(x + 8.0f, y, 0.5f, 0.36f, 0.36f, ScreenManager::colorTextMuted(), "Licensed under GPL v3.0");
	y += 13.0f;
	drawRichText(x + 8.0f, y, 0.5f, 0.36f, 0.36f, ScreenManager::colorLink(), "https://github.com/anon-uk/HandCord");

	y += 25.0f;
	C2D_DrawRectSolid(x, y, 0.5f, 280.0f, 1.0f, ScreenManager::colorSeparator());
	y += 8.0f;

	auto drawLegalText = [&](const std::string &text, float scale = 0.32f) {
		auto lines = MessageUtils::wrapText(text, 280.0f, scale);
		for (const auto &line : lines) {
			drawText(x, y, 0.5f, scale, scale, ScreenManager::colorTextMuted(), line);
			y += (scale * 35.0f);
		}
	};

	drawLegalText("Disclaimer:", 0.36f);
	y += 2.0f;
	drawLegalText("This project is developed for educational purposes only. This "
	              "is an unofficial Discord client and is not affiliated with or "
	              "endorsed by Discord Inc.");
	y += 5.0f;
	drawLegalText("This software is provided \"as is\", and you use it at your "
	              "own risk. The use of this application is entirely the user's "
	              "own responsibility. The developers assume no responsibility "
	              "for any damages, data loss, or violations of Discord's ToS.");
	y += 62.0f;

	maxScroll = std::max(0.0f, (y + scrollOffset) - (BOTTOM_SCREEN_HEIGHT - 60.0f));

	C2D_DrawRectSolid(0.0f, 0.0f, 0.8f, 320.0f, 35.0f, ScreenManager::colorBackgroundDark());
	drawText(35.0f, 10.0f, 0.85f, 0.5f, 0.5f, ScreenManager::colorText(), TR("menu.about"));
	C2D_DrawRectSolid(10.0f, 32.0f, 0.85f, 300.0f, 1.0f, ScreenManager::colorSeparator());

	// Pinned bottom update button + legend
	C2D_DrawRectSolid(0.0f, 182.0f, 0.82f, 320.0f, 58.0f, ScreenManager::colorBackgroundDark());
	C2D_DrawRectSolid(10.0f, 182.0f, 0.84f, 300.0f, 1.0f, ScreenManager::colorSeparator());

	u32 btnCol = ScreenManager::colorAccent();
	std::string btnLabel = "\uE000 / \uE002  " + TR("updater.check_button");
	if (snap.state == Core::Updater::State::UPDATE_AVAILABLE) {
		btnCol = ScreenManager::colorSuccess();
		btnLabel = "\uE000  " + Core::I18n::format(TR("updater.install_button"), snap.latestTag);
	} else if (snap.state == Core::Updater::State::DOWNLOADING) {
		btnCol = ScreenManager::colorError();
		btnLabel = "\uE001  " + TR("common.cancel");
	} else if (snap.state == Core::Updater::State::CHECKING || snap.state == Core::Updater::State::INSTALLING) {
		btnCol = ScreenManager::colorBackgroundLight();
		btnLabel = TR(snap.state == Core::Updater::State::CHECKING ? "updater.checking" : "updater.installing");
	} else if (snap.state == Core::Updater::State::SUCCESS) {
		btnCol = ScreenManager::colorSuccess();
		btnLabel = "\uE000  " + TR(snap.isHomebrew ? "updater.exit_relaunch" : "updater.relaunch");
	}
	drawRoundedRect(20.0f, 187.0f, 0.86f, 280.0f, 25.0f, 7.0f, btnCol);
	drawCenteredText(193.0f, 0.88f, 0.42f, 0.42f, ScreenManager::colorWhite(), btnLabel, 320.0f);

	drawCenteredText(218.0f, 0.9f, 0.38f, 0.38f, ScreenManager::colorTextMuted(),
	                 "\uE001: " + Core::I18n::getInstance().get("common.back") + "   \uE002: " +
	                     TR("updater.check_button"),
	                 320.0f);
	if (maxScroll > 0) {
		float areaH = (180.0f - 35.0f) - 10.0f;
		float barX = 320.0f - 8.0f;
		float barY = 35.0f + 5.0f;
		C2D_DrawRectSolid(barX, barY, 0.85f, 4.0f, areaH, C2D_Color32(255, 255, 255, 20));
		float thumbH = std::max(20.0f, areaH * (areaH / (areaH + maxScroll)));
		float thumbY = barY + (scrollOffset / maxScroll) * (areaH - thumbH);
		drawRoundedRect(barX, thumbY, 0.9f, 4.0f, thumbH, 2.0f, ScreenManager::colorSelection());
	}
}

} // namespace UI
