#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H

#include <curl/curl.h>
#include <cstdio>
#include <functional>
#include <map>
#include <string>

#include <vector>

namespace Network {

struct HttpResponse {
	long statusCode = 0;
	std::string body;
	std::string date;
	std::string retryAfter;
	bool success = false;
	std::string error;
	size_t bodyLimit = 0;
	size_t received = 0;
	size_t contentLength = 0;
	bool limitExceeded = false;
	const std::function<size_t(const char *, size_t)> *bodyWriter = nullptr;
	const std::function<void(size_t, size_t)> *progressCallback = nullptr;
};

struct HttpRequest {
	std::string url;
	std::string method;
	std::string body;
	std::map<std::string, std::string> headers;
	long timeoutSeconds;
	std::string attachmentPath;
	size_t responseLimit = 0;
	std::function<size_t(const char *, size_t)> bodyWriter{};
	std::vector<std::string> attachmentPaths{};
	std::function<void(size_t, size_t)> progressCallback{};

	bool hasAttachments() const { return !attachmentPath.empty() || !attachmentPaths.empty(); }
};

const std::string &clientProperties();
void initHttpDefaults();
constexpr long MAX_ATTACHMENT_BYTES = 10 * 1024 * 1024;
CURLcode prepareAttachment(CURL *easy, const HttpRequest &request, curl_mime *&mime);
curl_slist *prepareTransfer(CURL *easy, const HttpRequest &request, HttpResponse &response);

class HttpClient {
  public:
	HttpResponse get(const std::string &url, const std::map<std::string, std::string> &extraHeaders = {});
	HttpResponse post(const std::string &url, const std::string &body,
	                  const std::map<std::string, std::string> &extraHeaders = {});
	HttpResponse patch(const std::string &url, const std::string &body,
	                   const std::map<std::string, std::string> &extraHeaders = {});
	HttpResponse put(const std::string &url, const std::string &body = "",
	                 const std::map<std::string, std::string> &extraHeaders = {});
	HttpResponse del(const std::string &url, const std::map<std::string, std::string> &extraHeaders = {});

	void setAuthToken(const std::string &token) { authToken = token; }
	void setTimeout(long seconds) { timeout = seconds; }

  private:
	HttpResponse perform(const std::string &url, const std::string &method, const std::string &body,
	                     const std::map<std::string, std::string> &extraHeaders);

	std::string authToken;
	long timeout = 0;
};

} // namespace Network

#endif // HTTP_CLIENT_H
