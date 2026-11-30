#pragma once

#include <3ds.h>
#include <citro2d.h>
#include <string>

namespace UI {

class ImageViewer {
  public:
	ImageViewer(std::string displayUrl, std::string saveUrl, std::string filename);
	~ImageViewer() = default;

	// Returns false when the user closes the viewer.
	bool update(u32 kDown, u32 kHeld, const circlePosition &cpad);
	void renderTop() const;
	void renderBottom() const;
	bool isAnimating() const;

  private:
	std::string displayUrl;
	std::string saveUrl;
	std::string filename;

	float zoom = 1.0f;
	float panX = 0.0f;
	float panY = 0.0f;

	bool saving = false;
	std::string saveStatus;
};

} // namespace UI
