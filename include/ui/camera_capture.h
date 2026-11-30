#pragma once

#include <3ds.h>
#include <citro2d.h>
#include <functional>
#include <string>
#include <vector>

namespace UI {

class CameraCapture {
  public:
	explicit CameraCapture(std::function<void(const std::string &savedPath)> onCaptured);
	~CameraCapture();

	// Returns false when closed (either cancelled or captured).
	bool update(u32 kDown);
	void renderTop() const;
	void renderBottom() const;
	bool isAnimating() const { return active; }

  private:
	bool startCamera(u32 select);
	void stopCamera();
	void updatePreviewTexture();

	std::function<void(const std::string &)> onCaptured;
	bool initialized = false;
	bool active = false;
	bool outerCamera = true;
	std::string errorMessage;

	u32 transferUnit = 0;
	Handle receiveEvent = 0;
	bool receiving = false;

	std::vector<uint16_t> captureBuf;
	std::vector<uint16_t> displayBuf;
	std::vector<uint8_t> rgbaBuf;
	C3D_Tex *previewTex = nullptr;

	static constexpr int CAM_W = 320;
	static constexpr int CAM_H = 240;
};

} // namespace UI
