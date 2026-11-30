#include "ui/camera_capture.h"
#include "core/config.h"
#include "core/i18n.h"
#include "ui/screen_manager.h"
#include "utils/image_utils.h"
#include "utils/png_writer.h"
#include "utils/redraw.h"
#include <cstring>
#include <malloc.h>
#include <sys/stat.h>

namespace UI {

CameraCapture::CameraCapture(std::function<void(const std::string &savedPath)> onCaptured)
    : onCaptured(std::move(onCaptured)) {
	captureBuf.resize(CAM_W * CAM_H, 0);
	displayBuf.resize(CAM_W * CAM_H, 0);
	rgbaBuf.resize(CAM_W * CAM_H * 4, 255);

	Result rc = camInit();
	if (R_FAILED(rc)) {
		errorMessage = TR("camera.init_failed");
		return;
	}
	initialized = true;
	if (!startCamera(SELECT_OUT1)) {
		errorMessage = TR("camera.start_failed");
	}
}

CameraCapture::~CameraCapture() {
	stopCamera();
	if (initialized) {
		camExit();
		initialized = false;
	}
	if (previewTex) {
		C3D_TexDelete(previewTex);
		free(previewTex);
		previewTex = nullptr;
	}
}

bool CameraCapture::startCamera(u32 select) {
	stopCamera();
	if (!initialized) {
		return false;
	}

	Result rc = CAMU_SetSize(select, SIZE_QVGA, CONTEXT_A);
	if (R_FAILED(rc)) {
		return false;
	}
	CAMU_SetOutputFormat(select, OUTPUT_RGB_565, CONTEXT_A);
	CAMU_SetFrameRate(select, FRAME_RATE_15);
	CAMU_SetNoiseFilter(select, true);
	CAMU_SetAutoExposure(select, true);
	CAMU_SetAutoWhiteBalance(select, true);
	CAMU_SetTrimming(PORT_CAM1, false);

	rc = CAMU_GetMaxBytes(&transferUnit, CAM_W, CAM_H);
	if (R_FAILED(rc) || transferUnit == 0) {
		return false;
	}
	rc = CAMU_SetTransferBytes(PORT_CAM1, transferUnit, CAM_W, CAM_H);
	if (R_FAILED(rc)) {
		return false;
	}
	rc = CAMU_Activate(select);
	if (R_FAILED(rc)) {
		return false;
	}
	CAMU_ClearBuffer(PORT_CAM1);
	rc = CAMU_StartCapture(PORT_CAM1);
	if (R_FAILED(rc)) {
		CAMU_Activate(SELECT_NONE);
		return false;
	}

	rc = CAMU_SetReceiving(&receiveEvent, captureBuf.data(), PORT_CAM1, CAM_W * CAM_H * 2, (s16)transferUnit);
	if (R_FAILED(rc)) {
		CAMU_StopCapture(PORT_CAM1);
		CAMU_Activate(SELECT_NONE);
		return false;
	}

	receiving = true;
	active = true;
	errorMessage.clear();
	return true;
}

void CameraCapture::stopCamera() {
	if (receiving && receiveEvent) {
		svcWaitSynchronization(receiveEvent, 100 * 1000 * 1000LL);
		svcCloseHandle(receiveEvent);
		receiveEvent = 0;
		receiving = false;
	}
	if (active) {
		CAMU_StopCapture(PORT_CAM1);
		CAMU_Activate(SELECT_NONE);
		active = false;
	}
}

void CameraCapture::updatePreviewTexture() {
	for (int i = 0; i < CAM_W * CAM_H; ++i) {
		uint16_t p = displayBuf[i];
		uint8_t r = (uint8_t)(((p >> 11) & 0x1F) * 255 / 31);
		uint8_t g = (uint8_t)(((p >> 5) & 0x3F) * 255 / 63);
		uint8_t b = (uint8_t)((p & 0x1F) * 255 / 31);
		rgbaBuf[i * 4 + 0] = r;
		rgbaBuf[i * 4 + 1] = g;
		rgbaBuf[i * 4 + 2] = b;
		rgbaBuf[i * 4 + 3] = 255;
	}

	Utils::Image::TiledData tiled = Utils::Image::tileRgba(rgbaBuf.data(), CAM_W, CAM_H, CAM_W * 4);
	if (!tiled.pixels) {
		return;
	}
	if (previewTex && previewTex->width == (u16)tiled.p2w && previewTex->height == (u16)tiled.p2h) {
		memcpy(previewTex->data, tiled.pixels, tiled.vramSize);
		GSPGPU_FlushDataCache(previewTex->data, tiled.vramSize);
	} else {
		if (previewTex) {
			C3D_TexDelete(previewTex);
			free(previewTex);
		}
		previewTex = Utils::Image::createTexture(tiled);
	}
	free(tiled.pixels);
}

bool CameraCapture::update(u32 kDown) {
	if (kDown & KEY_B) {
		return false;
	}

	if (active && receiving && receiveEvent) {
		if (svcWaitSynchronization(receiveEvent, 0) == 0) {
			svcCloseHandle(receiveEvent);
			receiveEvent = 0;
			receiving = false;

			memcpy(displayBuf.data(), captureBuf.data(), CAM_W * CAM_H * sizeof(uint16_t));
			updatePreviewTexture();

			if (R_SUCCEEDED(CAMU_SetReceiving(&receiveEvent, captureBuf.data(), PORT_CAM1, CAM_W * CAM_H * 2,
			                                  (s16)transferUnit))) {
				receiving = true;
			}
			Utils::requestRedraw();
		}
	}

	if ((kDown & (KEY_L | KEY_R)) && initialized) {
		outerCamera = !outerCamera;
		if (!startCamera(outerCamera ? SELECT_OUT1 : SELECT_IN1)) {
			errorMessage = TR("camera.start_failed");
		}
		Utils::requestRedraw();
	}

	if ((kDown & KEY_A) && active) {
		struct stat st = {0};
		if (stat("sdmc:/3ds", &st) == -1) {
			mkdir("sdmc:/3ds", 0700);
		}
		if (stat(CONFIG_DIR_PATH, &st) == -1) {
			mkdir(CONFIG_DIR_PATH, 0700);
		}
		std::string photoPath = std::string(CONFIG_DIR_PATH) + "/camera_photo.png";
		if (Utils::Png::writeRgb565ToPng(photoPath, displayBuf.data(), CAM_W, CAM_H)) {
			auto cb = std::move(onCaptured);
			stopCamera();
			if (cb) {
				cb(photoPath);
			}
			return false;
		} else {
			errorMessage = TR("camera.save_failed");
			Utils::requestRedraw();
		}
	}

	return true;
}

void CameraCapture::renderTop() const {
	C2D_DrawRectSolid(0, 0, 0.1f, 400, 240, C2D_Color32(10, 10, 12, 255));
	if (previewTex) {
		Tex3DS_SubTexture sub = {(u16)CAM_W, (u16)CAM_H, 0.0f, 1.0f, (float)CAM_W / previewTex->width,
		                         1.0f - (float)CAM_H / previewTex->height};
		C2D_DrawImageAt({previewTex, &sub}, 40.0f, 0.0f, 0.5f, nullptr, 1.0f, 1.0f);
	} else if (!errorMessage.empty()) {
		drawCenteredText(108, 0.5f, 0.5f, 0.5f, ScreenManager::colorError(), errorMessage, 400.0f);
	} else {
		drawCenteredText(108, 0.5f, 0.5f, 0.5f, ScreenManager::colorText(), TR("common.loading"), 400.0f);
	}
}

void CameraCapture::renderBottom() const {
	C2D_DrawRectSolid(0, 0, 0.1f, 320, 240, ScreenManager::colorBackgroundDark());

	drawRoundedRect(10, 12, 0.2f, 300, 34, 6.0f, ScreenManager::colorBackground());
	std::string camLabel = TR("camera.title") + " (" + TR(outerCamera ? "camera.outer" : "camera.inner") + ")";
	drawCenteredText(21, 0.5f, 0.48f, 0.48f, ScreenManager::colorText(), camLabel, 320.0f);

	if (!errorMessage.empty()) {
		drawCenteredText(100, 0.5f, 0.45f, 0.45f, ScreenManager::colorError(), errorMessage, 320.0f);
	} else {
		drawCenteredText(95, 0.5f, 0.45f, 0.45f, ScreenManager::colorTextMuted(), TR("camera.hint"), 320.0f);
	}

	drawText(16, 184, 0.5f, 0.44f, 0.44f, ScreenManager::colorText(),
	         "\uE000: " + TR("camera.take_photo") + "   \uE004/\uE005: " + TR("camera.switch"));
	drawText(16, 210, 0.5f, 0.44f, 0.44f, ScreenManager::colorTextMuted(), "\uE001: " + TR("common.cancel"));
}

} // namespace UI
