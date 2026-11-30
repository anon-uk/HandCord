#include "utils/media_links.h"
#include "utils/markdown.h"
#include <algorithm>
#include <cctype>
#include <string_view>

namespace Utils::Media {
namespace {

std::string_view host(const std::string &url) {
	std::string_view tail(url);
	if (tail.substr(0, 8) != "https://" || tail.find_first_of("\\ \t\r\n") != tail.npos) {
		return {};
	}
	tail.remove_prefix(8);
	const auto name = tail.substr(0, tail.find_first_of("/?#"));
	if (name.find('.') == name.npos || !std::all_of(name.begin(), name.end(), [](unsigned char ch) {
		    return std::isalnum(ch) || ch == '.' || ch == '-';
	    })) {
		return {};
	}
	return name;
}

} // namespace

bool trustedMediaHost(const std::string &url) {
	const auto domain = host(url);
	return domain == "cdn.discordapp.com" || domain == "media.discordapp.net" ||
	       domain == "images-ext-1.discordapp.net" || domain == "images-ext-2.discordapp.net" ||
	       domain == "media.tenor.com" || domain == "media1.tenor.com" || domain == "media2.tenor.com" ||
	       domain == "c.tenor.com" || domain == "tenor.com" ||
	       domain == "klipy.com" || domain == "static.klipy.com" || domain == "static2.klipy.com" ||
	       domain == "cdn.klipy.com" || domain == "media.klipy.com" ||
	       domain == "giphy.com" || domain == "media.giphy.com" || domain == "i.giphy.com" ||
	       domain == "i.imgur.com" || domain == "i.redd.it" || domain == "preview.redd.it" ||
	       (domain.size() == 16 && domain.substr(0, 5) == "media" &&
	        std::isdigit(static_cast<unsigned char>(domain[5])) && domain.substr(6) == ".giphy.com");
}

LinkKind classifyLink(const std::string &url) {
	const auto domain = host(url);
	if (domain.empty() || url.size() <= 8 + domain.size() || url[8 + domain.size()] != '/') {
		return LinkKind::NONE;
	}
	std::string_view path(url.data() + 8 + domain.size(), url.size() - 8 - domain.size());
	path = path.substr(0, path.find_first_of("?#"));
	if ((domain == "klipy.com" && path.substr(0, 6) == "/gifs/") ||
	    (domain == "tenor.com" && path.substr(0, 6) == "/view/") ||
	    (domain == "giphy.com" && path.substr(0, 6) == "/gifs/")) {
		return LinkKind::GIF;
	}
	const auto dot = path.find_last_of('.');
	if (dot == path.npos || dot < path.find_last_of('/')) {
		return LinkKind::NONE;
	}
	std::string ext(path.substr(dot));
	std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
	if (ext == ".gif" || ext == ".gifv") {
		return LinkKind::GIF;
	}
	if (ext == ".mp4" || ext == ".mov" || ext == ".m4v" || ext == ".webm") {
		return LinkKind::VIDEO;
	}
	if (ext == ".mp3" || ext == ".ogg" || ext == ".opus" || ext == ".wav" || ext == ".m4a" || ext == ".flac") {
		return LinkKind::AUDIO;
	}
	return LinkKind::NONE;
}

std::vector<Link> findLinks(const std::string &text) {
	std::vector<Link> links;
	auto add = [&](std::string url, bool suppressed) {
		const LinkKind kind = classifyLink(url);
		if (kind != LinkKind::NONE && std::none_of(links.begin(), links.end(), [&](const Link &link) {
			    return link.url == url;
		    })) {
			links.push_back({std::move(url), kind, suppressed});
		}
	};
	for (const auto &block : Markdown::parse(text)) {
		if (block.type == Markdown::BlockType::CODE_BLOCK) {
			continue;
		}
		for (const auto &span : block.spans) {
			if (span.style & (Markdown::STYLE_SPOILER | Markdown::STYLE_CODE)) {
				continue;
			}
			if (!span.url.empty()) {
				add(span.url, false);
				continue;
			}
			const auto &value = span.text;
			size_t end = 0;
			for (size_t start = value.find("https://"); start != value.npos; start = value.find("https://", end)) {
				const bool wrapped = start > 0 && value[start - 1] == '<';
				end = std::min(value.find_first_of(" \t\r\n<>|`\"])", start), value.size());
				auto url = value.substr(start, end - start);
				while (!url.empty() && std::string_view(".,;!?").find(url.back()) != std::string_view::npos) {
					url.pop_back();
				}
				add(std::move(url), wrapped);
			}
		}
	}
	return links;
}

} // namespace Utils::Media
