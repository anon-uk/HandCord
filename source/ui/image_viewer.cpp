#include "ui/image_viewer.h"
#include "core/i18n.h"
#include "discord/discord_client.h"
#include "ui/image_manager.h"
#include "ui/screen_manager.h"
#include "utils/redraw.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace UI {

ImageViewer::ImageViewer(std::string displayUrl, std::string saveUrl, std::string filename)
    : displayUrl(std::move(displayUrl)), saveUrl(std::move(saveUrl)), filename(std::move(filename)) {
	if (this->saveUrl.empty()) {
		this->saveUrl = this->displayUrl;
	}
	if (this->filename.empty()) {
		size_t slash = this->saveUrl.find_last_of('/');
		this->filename = (slash != std::string::npos) ? this->saveUrl.substr(slash + 1) : "image.png";
		size_t q = this->filename.find_first_of("?#");
		if (q != std::string::npos) {
			this->filename.erase(q);
		}
	}
	ImageManager::getInstance().prefetch(this->displayUrl, 0, 0, Network::RequestPriority::INTERACTIVE);
}

bool ImageViewer::update(u32 kDown, u32 kHeld, const circlePosition &cpad) {
	if (kDown & KEY_B) {
		return false;
	}

	bool changed = false;

	if (kHeld & KEY_R) {
		zoom = std::min(4.0f, zoom + 0.045f);
		changed = true;
	}
	if (kHeld & KEY_L) {
		zoom = std::max(1.0f, zoom - 0.045f);
		if (zoom <= 1.01f) {
			zoom = 1.0f;
			panX = 0.0f;
			panY = 0.0f;
		}
		changed = true;
	}
	if (kDown & KEY_X) {
		zoom = 1.0f;
		panX = 0.0f;
		panY = 0.0f;
		changed = true;
	}

	// Pan with Circle Pad or D-Pad when zoomed in
	float moveX = 0.0f;
	float moveY = 0.0f;
	if (std::abs(cpad.dx) > 18) {
		moveX = (float)cpad.dx / 25.0f;
	}
	if (std::abs(cpad.dy) > 18) {
		moveY = -(float)cpad.dy / 25.0f;
	}
	if (kHeld & KEY_DLEFT) {
		moveX -= 5.0f;
	}
	if (kHeld & KEY_DRIGHT) {
		moveX += 5.0f;
	}
	if (kHeld & KEY_DUP) {
		moveY -= 5.0f;
	}
	if (kHeld & KEY_DDOWN) {
		moveY += 5.0f;
	}

	if ((moveX != 0.0f || moveY != 0.0f) && zoom > 1.0f) {
		panX -= moveX;
		panY -= moveY;
		float maxPanX = 200.0f * (zoom - 1.0f);
		float maxPanY = 120.0f * (zoom - 1.0f);
		panX = std::clamp(panX, -maxPanX, maxPanX);
		panY = std::clamp(panY, -maxPanY, maxPanY);
		changed = true;
	}

	if ((kDown & KEY_Y) && !saving && !saveUrl.empty()) {
		saving = true;
		saveStatus = TR("viewer.saving");
		Discord::DiscordClient::getInstance().downloadUrlToSd(
		    saveUrl, filename, [this](const std::string &savedPath, bool ok) {
			    saving = false;
			    if (ok) {
				    saveStatus = TR("viewer.saved") + " " + savedPath;
				    ScreenManager::getInstance().showToast(TR("viewer.saved_toast"));
			    } else {
				    saveStatus = TR("viewer.save_failed");
				    ScreenManager::getInstance().showToast(TR("viewer.save_failed"));
			    }
			    Utils::requestRedraw();
		    });
		changed = true;
	}

	if (changed) {
		Utils::requestRedraw();
	}
	return true;
}

bool ImageViewer::isAnimating() const {
	auto info = ImageManager::getInstance().getImageInfo(displayUrl);
	return info.animation != nullptr;
}

void ImageViewer::renderTop() const {
	C2D_DrawRectSolid(0, 0, 0.1f, 400, 240, C2D_Color32(12, 12, 14, 255));

	auto &im = ImageManager::getInstance();
	auto info = im.getImageInfo(displayUrl);
	if (info.tex && info.originalW > 0 && info.originalH > 0) {
		float baseScale = std::min(400.0f / info.originalW, 240.0f / info.originalH);
		float scale = baseScale * zoom;
		float drawW = info.originalW * scale;
		float drawH = info.originalH * scale;
		float x = (400.0f - drawW) / 2.0f + panX;
		float y = (240.0f - drawH) / 2.0f + panY;

		Tex3DS_SubTexture sub = {(u16)info.originalW, (u16)info.originalH, 0.0f, 1.0f,
		                         (float)info.originalW / info.tex->width,
		                         1.0f - (float)info.originalH / info.tex->height};
		C2D_DrawImageAt({info.tex, &sub}, x, y, 0.5f, nullptr, scale, scale);
		if (info.animation) {
			im.markDrawn(info.animation);
		}
	} else if (info.failed) {
		drawCenteredText(110, 0.5f, 0.5f, 0.5f, ScreenManager::colorError(), TR("message.image_failed"), 400.0f);
	} else {
		im.prefetch(displayUrl, 0, 0, Network::RequestPriority::INTERACTIVE);
		drawCenteredText(110, 0.5f, 0.5f, 0.5f, ScreenManager::colorText(), TR("common.loading"), 400.0f);
	}
}

void ImageViewer::renderBottom() const {
	C2D_DrawRectSolid(0, 0, 0.1f, 320, 240, ScreenManager::colorBackgroundDark());

	drawRoundedRect(10, 10, 0.2f, 300, 32, 6.0f, ScreenManager::colorBackground());
	drawRichText(18, 18, 0.5f, 0.45f, 0.45f, ScreenManager::colorText(),
	             getTruncatedRichText(filename, 284.0f, 0.45f, 0.45f));

	char zoomBuf[64];
	snprintf(zoomBuf, sizeof(zoomBuf), "%s: %d%%", TR("viewer.zoom").c_str(), (int)std::round(zoom * 100.0f));
	drawText(16, 56, 0.5f, 0.45f, 0.45f, ScreenManager::colorText(), zoomBuf);

	auto info = ImageManager::getInstance().getImageInfo(displayUrl);
	if (info.originalW > 0 && info.originalH > 0) {
		char dimBuf[64];
		snprintf(dimBuf, sizeof(dimBuf), "%dx%d%s", info.originalW, info.originalH, info.animation ? " (GIF)" : "");
		drawText(16, 78, 0.5f, 0.4f, 0.4f, ScreenManager::colorTextMuted(), dimBuf);
	}

	if (!saveStatus.empty()) {
		drawRoundedRect(10, 106, 0.2f, 300, 40, 6.0f, ScreenManager::colorBackground());
		drawText(18, 118, 0.5f, 0.38f, 0.38f, saving ? ScreenManager::colorTextMuted() : ScreenManager::colorSuccess(),
		         getTruncatedText(saveStatus, 284.0f, 0.38f, 0.38f));
	}

	drawText(14, 174, 0.5f, 0.4f, 0.4f, ScreenManager::colorTextMuted(),
	         "\uE004/\uE005: " + TR("viewer.zoom_controls") + "   \uE077: " + TR("viewer.pan"));
	drawText(14, 194, 0.5f, 0.4f, 0.4f, ScreenManager::colorTextMuted(),
	         "\uE002: " + TR("viewer.reset") + "   \uE003: " + TR("viewer.save_sd"));
	drawText(14, 216, 0.5f, 0.42f, 0.42f, ScreenManager::colorText(), "\uE001: " + TR("common.close"));
}

} // namespace UI
