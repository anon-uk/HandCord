#pragma once

#include <string>
#include <vector>

namespace Utils::Media {

enum class LinkKind { NONE, GIF, VIDEO, AUDIO };
struct Link {
	std::string url;
	LinkKind kind;
	bool suppressPreview = false;
};

LinkKind classifyLink(const std::string &url);
bool trustedMediaHost(const std::string &url);
std::vector<Link> findLinks(const std::string &text);

} // namespace Utils::Media
