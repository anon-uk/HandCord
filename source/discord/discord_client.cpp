#include "discord/discord_client.h"
#include "core/config.h"
#include "core/sleep_manager.h"
#include "discord/avatar_cache.h"
#include "core/i18n.h"
#include "log.h"
#include "network/http_client.h"
#include "network/network_manager.h"
#include "utils/base64_utils.h"
#include "utils/file_utils.h"
#include "utils/gif_decoder.h"
#include "utils/image_utils.h"
#include "utils/json_utils.h"
#include "utils/message_utils.h"
#include "utils/media_links.h"
#include "utils/redraw.h"
#include "utils/string_utils.h"
#include "utils/system_utils.h"
#include "utils/sound_player.h"
#include <3ds.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <memory>
#include <optional>
#include <rapidjson/document.h>
#include <rapidjson/error/en.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/types.h>
#include <unordered_map>

namespace Discord {

namespace {
// Closing with anything but 1000 or 1001 keeps the session alive for a resume.
constexpr int RESUMABLE_CLOSE_CODE = 4000;
constexpr int RECONNECT_LATER_SECONDS = 60;
// Heap kept free for everything the app does after login.
constexpr size_t GUILD_DATA_RESERVE = 4 * 1024 * 1024;
constexpr int INTERACTION_MESSAGE_COMPONENT = 3;
constexpr int INTERACTION_MODAL_SUBMIT = 5;
constexpr size_t MAX_EPHEMERAL_PER_CHANNEL = 20;

bool hasRoomForGuildData() { return Utils::System::heapFreeBytes() >= GUILD_DATA_RESERVE; }

bool isStreamedEvent(const std::string &event) { return event == "READY" || event == "GUILD_CREATE"; }

// False when the text ends before "t", which for a prefix means it comes later.
bool peekEventName(const char *json, size_t size, std::string &event) {
	Network::JsonInputStream stream(json, size);
	JsonPull p(stream);
	if (!p.next() || p.token() != JsonPull::Token::START_OBJECT) {
		return false;
	}

	std::string key;
	while (p.nextKey(key)) {
		if (key == "t") {
			if (!p.readValue()) {
				return false;
			}
			event = p.token() == JsonPull::Token::STRING ? p.text() : "";
			return true;
		}
		if (!p.skipValue()) {
			return false;
		}
	}
	event.clear();
	return p.ok();
}

std::string statusToString(UserStatus status) {
	switch (status) {
	case UserStatus::ONLINE:
		return "online";
	case UserStatus::IDLE:
		return "idle";
	case UserStatus::DND:
		return "dnd";
	case UserStatus::INVISIBLE:
		return "invisible";
	default:
		return "online";
	}
}

UserStatus stringToStatus(const std::string &s) {
	if (s == "online") {
		return UserStatus::ONLINE;
	}
	if (s == "idle") {
		return UserStatus::IDLE;
	}
	if (s == "dnd") {
		return UserStatus::DND;
	}
	if (s == "invisible") {
		return UserStatus::INVISIBLE;
	}
	if (s == "offline") {
		return UserStatus::OFFLINE;
	}
	return UserStatus::UNKNOWN;
}

std::string urlEncode(const std::string &value) {
	std::ostringstream escaped;
	escaped.fill('0');
	escaped << std::hex;

	for (auto i = value.begin(), n = value.end(); i != n; ++i) {
		std::string::value_type c = (*i);

		if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
			escaped << c;
			continue;
		}

		escaped << std::uppercase << '%' << std::setw(2) << int((unsigned char)c);
	}

	return escaped.str();
}

// The first field error of an Invalid Form Body, else the top-level message.
std::string apiErrorMessage(const rapidjson::Document &doc, const std::string &action, long statusCode) {
	if (!doc.HasParseError() && doc.IsObject()) {
		auto errors = doc.FindMember("errors");
		if (errors != doc.MemberEnd() && errors->value.IsObject()) {
			for (auto it = errors->value.MemberBegin(); it != errors->value.MemberEnd(); ++it) {
				const rapidjson::Value &field = it->value;
				if (field.IsObject() && field.HasMember("_errors") && field["_errors"].IsArray() &&
				    !field["_errors"].Empty() && field["_errors"][0].IsObject()) {
					std::string message = Utils::Json::getString(field["_errors"][0], "message");
					if (!message.empty()) {
						return message;
					}
				}
			}
		}
		std::string message = Utils::Json::getString(doc, "message");
		if (!message.empty()) {
			return message;
		}
	}
	return action + " failed: " + std::to_string(statusCode);
}

std::string encodeJson(const rapidjson::Document &doc) {
	rapidjson::StringBuffer buffer;
	rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
	doc.Accept(writer);
	return buffer.GetString();
}

// Cloudflare's 429s have no JSON body, and one without Retry-After must not be retried.
std::optional<double> retryAfterSeconds(const Network::HttpResponse &resp) {
	rapidjson::Document doc;
	doc.Parse(resp.body.c_str());
	if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("retry_after") && doc["retry_after"].IsNumber()) {
		return doc["retry_after"].GetDouble();
	}
	if (!resp.retryAfter.empty()) {
		return strtod(resp.retryAfter.c_str(), nullptr);
	}
	return std::nullopt;
}
} // namespace

DiscordClient &DiscordClient::getInstance() {
	static DiscordClient instance;
	return instance;
}

void DiscordClient::init() {}

DiscordClient::DiscordClient()
    : state(ConnectionState::DISCONNECTED), heartbeatInterval(0), lastHeartbeat(0), waitingForHeartbeatAck(false),
      hasReceivedHello(false), sessionId(""), lastSequence(0), isConnecting(false), stopWorker(false) {

	workerThread.start([this] { workerLoop(); }, 1);
}

DiscordClient::~DiscordClient() { shutdown(); }

void DiscordClient::shutdown() {
	Logger::log("DiscordClient::shutdown starting...");
	{
		std::lock_guard<std::mutex> lock(queueMutex);
		stopWorker = true;
	}
	queueCv.notify_all();
	if (workerThread.joinable()) {
		workerThread.join();
	}
	disconnect();
	Logger::log("DiscordClient::shutdown complete");
}

bool DiscordClient::connect(const std::string &token) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (state != ConnectionState::DISCONNECTED && state != ConnectionState::DISCONNECTED_ERROR) {
		Logger::log("Connect called but state is %d", (int)state.load());
		return false;
	}

	if (isConnecting) {
		Logger::log("Connect called but already in progress");
		return false;
	}

	this->token = token;
	authFailed.store(false);
	isConnecting = true;
	setState(ConnectionState::CONNECTING, "Starting network thread...");

	if (networkThread.joinable()) {
		networkThread.join();
	}

	{
		std::lock_guard<std::mutex> lock(sendQueueMutex);
		sendQueue.clear();
	}

	networkThread.start([this, token] { runNetworkThread(token); }, 1);
	return true;
}

void DiscordClient::logout() {
	disconnect();
	invalidateSession();
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	guilds.clear();
	folders.clear();
	ephemeralMessages.clear();
	currentUser = User();
	self = User();
	token.clear();
	selectedGuildId.clear();
	selectedChannelId.clear();
	setState(ConnectionState::DISCONNECTED, "Logged out");
}

void DiscordClient::disconnect() {
	if (state.exchange(ConnectionState::DISCONNECTED) == ConnectionState::DISCONNECTED) {
		return;
	}

	Logger::log("DiscordClient::disconnect called");
	setStatus("Disconnected");

	// Joined without clientMutex, which the network thread takes to close the socket.
	if (networkThread.joinable()) {
		networkThread.join();
	}
	// Closing with 1000 ended the session, and the next connect may use another account.
	invalidateSession();

	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	isConnecting = false;

	{
		std::lock_guard<std::mutex> qLock(queueMutex);
		while (!messageQueue.empty()) {
			messageQueue.pop_front();
		}
	}

	{
		std::lock_guard<std::mutex> lock(sendQueueMutex);
		sendQueue.clear();
	}
}

void DiscordClient::queueSend(const std::string &message) {
	std::lock_guard<std::mutex> lock(sendQueueMutex);
	sendQueue.push_back(message);
}

void DiscordClient::runNetworkThread(const std::string &token) {
	Logger::log("[Network] Thread started");

	while (state != ConnectionState::DISCONNECTED) {
		connectionGeneration++;
		pendingFrames.clear();
		// Anything queued for the old connection would arrive before Identify.
		{
			std::lock_guard<std::mutex> lock(sendQueueMutex);
			sendQueue.clear();
		}
		// A new connection heartbeats only once its own Hello has been handled.
		heartbeatInterval = 0;
		waitingForHeartbeatAck = false;
		reconnectRequested = false;

		ws.setOnMessage([this](std::string &msg) { enqueueGatewayMessage(msg, false); });
		ws.setOnBinaryMessage([this](std::string &frame) { handleGatewayFrame(frame); });

		ws.setOnError([this](const std::string &err) {
			setStatus("Error: " + err);
			Logger::log("[Gateway] Error: %s", err.c_str());
		});

		ws.setOnClose([this](int code, const std::string &reason) {
			Logger::log("[Gateway] Closed: %d %s", code, reason.c_str());
			setStatus("Disconnected: " + std::to_string(code));
			if (code == 4004) {
				authFailed.store(true);
				setState(ConnectionState::DISCONNECTED, "Authentication failed");
			}
			// Discord will not resume a session closed with these.
			if (code == 4003 || code == 4007 || code == 4009) {
				invalidateSession();
			}
			// Rate limited, or too many sessions open: reconnecting at once would only repeat it.
			if (code == 4008 || code == 4015) {
				reconnectLater = true;
			}
		});

		std::string gatewayUrl = DISCORD_GATEWAY_URL;
		bool resuming = false;
		{
			std::lock_guard<std::recursive_mutex> lock(clientMutex);
			if (!sessionId.empty() && lastSequence > 0 && !resumeGatewayUrl.empty()) {
				gatewayUrl = resumeGatewayUrl + DISCORD_GATEWAY_QUERY;
				resuming = true;
			}
		}

		setStatus(Core::I18n::getInstance().get("login.status.connecting"));
		if (!ws.connect(gatewayUrl)) {
			setStatus(Core::I18n::getInstance().get("login.status.connect_failed"));
			if (resuming) {
				Logger::log("[Gateway] Resume host unreachable, starting a new session");
				invalidateSession();
			} else {
				svcSleepThread(5ULL * 1000 * 1000 * 1000);
			}
			continue;
		}

		setStatus(Core::I18n::getInstance().get("login.status.waiting_hello"));
		{
			std::lock_guard<std::recursive_mutex> lock(clientMutex);
			isConnecting = false;
		}

		while (ws.isConnected() && state != ConnectionState::DISCONNECTED) {
			if (reconnectRequested.exchange(false)) {
				Logger::log("[Gateway] Reconnecting at the server's request");
				ws.disconnect(RESUMABLE_CLOSE_CODE);
				break;
			}

			const bool received = ws.poll();

			std::string msgToSend;
			bool hasMsg = false;
			{
				std::lock_guard<std::mutex> lock(sendQueueMutex);
				if (!sendQueue.empty()) {
					msgToSend = sendQueue.front();
					sendQueue.pop_front();
					hasMsg = true;
				}
			}

			if (hasMsg) {
				ws.send(msgToSend);
			}

			if (heartbeatInterval > 0) {
				uint64_t now = osGetTime();
				if (now - lastHeartbeat.load() >= (uint64_t)heartbeatInterval.load()) {
					if (waitingForHeartbeatAck) {
						Logger::log("[Gateway] Heartbeat ACK missing, reconnecting...");
						ws.disconnect(RESUMABLE_CLOSE_CODE);
						break;
					}
					sendHeartbeat();
					lastHeartbeat = now;
					waitingForHeartbeatAck = true;
				}
			}

			svcSleepThread(received || hasMsg ? Network::WebSocketClient::BUSY_POLL_NS
			                                  : Network::WebSocketClient::IDLE_POLL_NS);
		}

		if (state == ConnectionState::DISCONNECTED) {
			ws.disconnect();
			break;
		}

		bool hasSession;
		{
			std::lock_guard<std::recursive_mutex> lock(clientMutex);
			hasSession = !sessionId.empty();
		}

		if (hasSession) {
			Logger::log("[Gateway] Connection lost, attempting immediate reconnection...");
		} else {
			Logger::log("[Gateway] Login or critical error, retrying...");
		}

		setStatus(Core::I18n::getInstance().get("login.status.lost_connection"));
		ws.disconnect(RESUMABLE_CLOSE_CODE);
		if (reconnectLater.exchange(false)) {
			setStatus(Core::I18n::format(Core::I18n::getInstance().get("login.status.reconnect_later"),
			                             std::to_string(RECONNECT_LATER_SECONDS)));
			const uint64_t until = osGetTime() + RECONNECT_LATER_SECONDS * 1000ULL;
			while (state != ConnectionState::DISCONNECTED && osGetTime() < until) {
				svcSleepThread(100ULL * 1000 * 1000);
			}
		} else if (!hasSession) {
			svcSleepThread(1ULL * 1000 * 1000 * 1000);
		}
	}

	Logger::log("[Network] Thread stopped");
}

void DiscordClient::workerLoop() {
	Logger::log("[Worker] Message processing thread started");
	while (true) {
		GatewayMessage message;
		{
			std::unique_lock<std::mutex> lock(queueMutex);
			queueCv.wait(lock, [this] { return !messageQueue.empty() || stopWorker; });

			if (stopWorker && messageQueue.empty()) {
				break;
			}

			message = std::move(messageQueue.front());
			messageQueue.pop_front();
		}

		if (!message.data.empty()) {
			processGatewayMessage(message);
			Utils::requestRedraw();
		}
	}
	Logger::log("[Worker] Message processing thread stopped");
}

void DiscordClient::update() {
	time_t now = time(NULL);
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	for (auto it = typingUsers.begin(); it != typingUsers.end();) {
		auto &users = it->second;
		for (auto userIt = users.begin(); userIt != users.end();) {
			if (now - userIt->timestamp > 10) {
				userIt = users.erase(userIt);
				Utils::requestRedraw();
			} else {
				++userIt;
			}
		}
		if (users.empty()) {
			it = typingUsers.erase(it);
		} else {
			it++;
		}
	}
	sendNextReactionLocked();
}

void DiscordClient::triggerTypingIndicator(const std::string &channelId) {
	if (!Config::getInstance().isTypingIndicatorEnabled()) {
		return;
	}
	if (channelId.empty()) {
		return;
	}
	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/typing";
	Network::NetworkManager::getInstance().enqueue(url, "POST", "", Network::RequestPriority::INTERACTIVE,
	                                               [](const Network::HttpResponse &) {}, {{"Authorization", token}});
}

void DiscordClient::ringCall(const std::string &channelId) {
	if (channelId.empty()) {
		return;
	}
	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/call/ring";
	Network::NetworkManager::getInstance().enqueue(
	    url, "POST", "{}", Network::RequestPriority::INTERACTIVE,
	    [](const Network::HttpResponse &resp) { Logger::log("[Call] ring -> %d", resp.statusCode); },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::stopRinging(const std::string &channelId) {
	if (channelId.empty()) {
		return;
	}
	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		if (incomingCallChannelId == channelId) {
			incomingCallChannelId.clear();
		}
	}
	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/call/stop-ringing";
	Network::NetworkManager::getInstance().enqueue(
	    url, "POST", "{}", Network::RequestPriority::INTERACTIVE,
	    [](const Network::HttpResponse &resp) { Logger::log("[Call] stop-ringing -> %d", resp.statusCode); },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

std::string DiscordClient::getIncomingCallChannel() {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	return incomingCallChannelId;
}

std::optional<int> DiscordClient::getCallRingingCount(const std::string &channelId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	auto it = callRinging.find(channelId);
	if (it == callRinging.end()) {
		return std::nullopt;
	}
	return it->second;
}

std::vector<TypingUser> DiscordClient::getTypingUsers(const std::string &channelId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (typingUsers.find(channelId) != typingUsers.end()) {
		return typingUsers[channelId];
	}
	return {};
}

void DiscordClient::addReaction(const std::string &channelId, const std::string &messageId, const Emoji &emoji) {
	queueReaction({channelId, messageId, emoji, true});
}

void DiscordClient::removeReaction(const std::string &channelId, const std::string &messageId, const Emoji &emoji) {
	queueReaction({channelId, messageId, emoji, false});
}

void DiscordClient::queueReaction(ReactionRequest request) {
	if (request.channelId.empty() || request.messageId.empty() ||
	    (request.emoji.id.empty() && request.emoji.name.empty())) {
		return;
	}

	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	notifyOwnReactionLocked(request, request.add);

	auto unsent = std::find_if(reactionQueue.begin() + (reactionInFlight ? 1 : 0), reactionQueue.end(),
	                           [&](const ReactionRequest &queued) {
		                           return queued.messageId == request.messageId && queued.emoji.matches(request.emoji);
	                           });
	if (unsent != reactionQueue.end()) {
		// Neither has reached Discord, so they cancel out.
		if (unsent->add != request.add) {
			reactionQueue.erase(unsent);
		}
		return;
	}
	reactionQueue.push_back(std::move(request));
	sendNextReactionLocked();
}

void DiscordClient::sendNextReactionLocked() {
	if (reactionInFlight || reactionQueue.empty() || osGetTime() < reactionRetryAt) {
		return;
	}
	reactionInFlight = true;

	const ReactionRequest &request = reactionQueue.front();
	const Emoji &emoji = request.emoji;
	// Only the delete route has the reaction type in its path; 0 is a normal reaction.
	std::string url = "https://discord.com/api/v10/channels/" + request.channelId + "/messages/" + request.messageId +
	                  "/reactions/" + urlEncode(emoji.id.empty() ? emoji.name : emoji.name + ":" + emoji.id) +
	                  (request.add ? "/@me" : "/0/@me");
	Network::NetworkManager::getInstance().enqueue(
	    url, request.add ? "PUT" : "DELETE", "", Network::RequestPriority::REALTIME,
	    [this](Network::HttpResponse &resp) { onReactionResponse(resp); }, {{"Authorization", token}});
}

void DiscordClient::onReactionResponse(Network::HttpResponse &resp) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	reactionInFlight = false;
	if (reactionQueue.empty()) {
		return;
	}

	std::optional<double> retryAfter = resp.statusCode == 429 ? retryAfterSeconds(resp) : std::nullopt;
	if (retryAfter) {
		// update() resends it once this passes.
		reactionRetryAt = osGetTime() + (uint64_t)(*retryAfter * 1000.0);
		return;
	}

	ReactionRequest request = std::move(reactionQueue.front());
	reactionQueue.pop_front();
	if (!resp.success) {
		Logger::log("[Discord] Failed to %s reaction: %ld %s", request.add ? "add" : "remove", resp.statusCode,
		            resp.body.c_str());
		notifyOwnReactionLocked(request, !request.add);
	}
	sendNextReactionLocked();
}

void DiscordClient::notifyOwnReactionLocked(const ReactionRequest &request, bool added) {
	const ReactionCallback &callback = added ? messageReactionAddCallback : messageReactionRemoveCallback;
	if (callback) {
		callback(request.channelId, request.messageId, currentUser.id, request.emoji);
	}
}

bool DiscordClient::hasQueuedReactionLocked(const std::string &messageId, const Emoji &emoji) {
	return std::any_of(reactionQueue.begin(), reactionQueue.end(), [&](const ReactionRequest &queued) {
		return queued.messageId == messageId && queued.emoji.matches(emoji);
	});
}

void DiscordClient::votePoll(const std::string &channelId, const std::string &messageId,
                             const std::vector<int> &answerIds) {
	if (channelId.empty() || messageId.empty()) {
		return;
	}

	std::string body = "{\"answer_ids\":[";
	for (size_t i = 0; i < answerIds.size(); i++) {
		if (i > 0) {
			body += ",";
		}
		body += std::to_string(answerIds[i]);
	}
	body += "]}";

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/polls/" + messageId + "/answers/@me";
	Network::NetworkManager::getInstance().enqueue(
	    url, "PUT", body, Network::RequestPriority::REALTIME,
	    [](const Network::HttpResponse &resp) {
		    if (!resp.success) {
			    Logger::log("[Discord] Failed to vote on poll: %ld %s", resp.statusCode, resp.body.c_str());
		    }
	    },
	    {{"Authorization", getInstance().token}, {"Content-Type", "application/json"}});
}

std::string DiscordClient::buildComponentInteraction(const Message &msg, const MessageControl &control,
                                                     const std::vector<std::string> &values, const std::string &nonce) {
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("type");
	writer.Int(INTERACTION_MESSAGE_COMPONENT);
	writer.Key("nonce");
	writer.String(nonce.c_str());
	const std::string guildId = getGuildIdFromChannel(msg.channelId);
	if (!guildId.empty() && guildId != "DM") {
		writer.Key("guild_id");
		writer.String(guildId.c_str());
	}
	writer.Key("channel_id");
	writer.String(msg.channelId.c_str());
	writer.Key("message_id");
	writer.String(msg.id.c_str());
	writer.Key("message_flags");
	writer.Int(msg.flags);
	// Only responses and OAuth2 messages carry application_id; a bot's own messages come from its user.
	writer.Key("application_id");
	writer.String((msg.applicationId.empty() ? msg.author.id : msg.applicationId).c_str());
	writer.Key("session_id");
	writer.String(getSessionId().c_str());
	writer.Key("data");
	writer.StartObject();
	writer.Key("component_type");
	writer.Int(control.type);
	writer.Key("custom_id");
	writer.String(control.customId.c_str());
	if (!control.isButton()) {
		writer.Key("values");
		writer.StartArray();
		for (const auto &value : values) {
			writer.String(value.c_str());
		}
		writer.EndArray();
	}
	writer.EndObject();
	writer.EndObject();
	return s.GetString();
}

void DiscordClient::sendComponentInteraction(const Message &msg, const MessageControl &control,
                                             const std::vector<std::string> &values, const std::string &nonce,
                                             SuccessCallback cb) {
	if (token.empty()) {
		cb(false);
		return;
	}

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/interactions", "POST", buildComponentInteraction(msg, control, values, nonce),
	    Network::RequestPriority::REALTIME,
	    [cb](const Network::HttpResponse &resp) {
		    if (!resp.success) {
			    Logger::log("[Discord] Failed to create interaction: %ld %s", resp.statusCode, resp.body.c_str());
		    }
		    cb(resp.success);
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

std::string DiscordClient::buildModalSubmit(const Modal &modal, const std::string &nonce) {
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("type");
	writer.Int(INTERACTION_MODAL_SUBMIT);
	writer.Key("nonce");
	writer.String(nonce.c_str());
	const std::string guildId = getGuildIdFromChannel(modal.channelId);
	if (!guildId.empty() && guildId != "DM") {
		writer.Key("guild_id");
		writer.String(guildId.c_str());
	}
	writer.Key("channel_id");
	writer.String(modal.channelId.c_str());
	writer.Key("application_id");
	writer.String(modal.applicationId.c_str());
	writer.Key("session_id");
	writer.String(getSessionId().c_str());
	writer.Key("data");
	writer.StartObject();
	writer.Key("id");
	writer.String(modal.id.c_str());
	writer.Key("custom_id");
	writer.String(modal.customId.c_str());
	writer.Key("components");
	writer.StartArray();
	for (const auto &field : modal.fields) {
		if (field.wrapperType != ComponentType::ACTION_ROW && field.wrapperType != ComponentType::LABEL) {
			continue;
		}
		writer.StartObject();
		writer.Key("type");
		writer.Int(field.wrapperType);
		if (field.wrapperType == ComponentType::ACTION_ROW) {
			writer.Key("components");
			writer.StartArray();
		} else {
			writer.Key("component");
		}

		writer.StartObject();
		writer.Key("type");
		writer.Int(field.control.type);
		writer.Key("custom_id");
		writer.String(field.control.customId.c_str());
		if (field.control.type == ComponentType::TEXT_INPUT) {
			writer.Key("value");
			writer.String(field.value.c_str());
		} else if (field.control.type == ComponentType::CHECKBOX) {
			writer.Key("value");
			writer.Bool(field.checked);
		} else if (field.control.type == ComponentType::RADIO_GROUP) {
			writer.Key("value");
			if (field.control.chosen.empty()) {
				writer.Null();
			} else {
				writer.String(field.control.chosen[0].c_str());
			}
		} else {
			writer.Key("values");
			writer.StartArray();
			for (const auto &val : field.control.chosen) {
				writer.String(val.c_str());
			}
			writer.EndArray();
		}
		writer.EndObject();

		if (field.wrapperType == ComponentType::ACTION_ROW) {
			writer.EndArray();
		}
		writer.EndObject();
	}
	writer.EndArray();
	writer.EndObject();
	writer.EndObject();
	return s.GetString();
}

void DiscordClient::sendModalSubmit(const Modal &modal, const std::string &nonce, SuccessCallback cb) {
	if (token.empty()) {
		cb(false);
		return;
	}

	Network::NetworkManager::getInstance().enqueue("https://discord.com/api/v10/interactions", "POST",
	                                               buildModalSubmit(modal, nonce), Network::RequestPriority::REALTIME,
	                                               [cb](const Network::HttpResponse &resp) {
		                                               if (!resp.success) {
			                                               Logger::log("[Discord] Failed to submit modal: %ld %s",
			                                                           resp.statusCode, resp.body.c_str());
		                                               }
		                                               cb(resp.success);
	                                               },
	                                               {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::setState(ConnectionState newState, const std::string &message) {
	state = newState;
	setStatus(message);
	Logger::log("[Gateway] State: %d, Msg: %s", (int)newState, message.c_str());
}

void DiscordClient::setStatus(const std::string &message) {
	{
		std::lock_guard<std::mutex> lock(statusMutex);
		statusMessage = message;
	}
	Utils::requestRedraw();
}

void DiscordClient::enqueueGatewayMessage(std::string &data, bool compressed) {
	if (data.empty()) {
		return;
	}

	GatewayMessage message;
	message.data = std::move(data);
	message.compressed = compressed;
	message.generation = connectionGeneration;
	{
		std::lock_guard<std::mutex> lock(queueMutex);
		messageQueue.push_back(std::move(message));
	}
	queueCv.notify_one();
}

void DiscordClient::handleGatewayFrame(std::string &frame) {
	if (pendingFrames.empty()) {
		pendingFrames.swap(frame);
	} else {
		pendingFrames.append(frame);
	}

	static const char SYNC_FLUSH[4] = {'\x00', '\x00', '\xFF', '\xFF'};
	if (pendingFrames.size() < sizeof(SYNC_FLUSH) ||
	    memcmp(pendingFrames.data() + pendingFrames.size() - sizeof(SYNC_FLUSH), SYNC_FLUSH, sizeof(SYNC_FLUSH)) != 0) {
		return;
	}

	enqueueGatewayMessage(pendingFrames, true);
	pendingFrames.clear();
}

void DiscordClient::processGatewayMessage(GatewayMessage &message) {
	std::string json;
	std::string event;

	if (message.compressed) {
		if (message.generation != inflaterGeneration) {
			if (!inflater.reset()) {
				Logger::log("[Gateway] inflateInit failed");
			}
			inflaterGeneration = message.generation;
		}
		inflater.setInput(message.data);

		Network::JsonInputStream stream(inflater);
		// Discord sends "t" ahead of "d", so it sits in the first inflated chunk.
		if (peekEventName(stream.pending(), stream.pendingSize(), event)) {
			if (isStreamedEvent(event)) {
				processStreamedMessage(stream, event);
				// The inflate context has to consume every message, parsed or not.
				stream.drain();
				return;
			}
			json = stream.readAll();
			processMessage(json);
			return;
		}
		json = stream.readAll();
	} else {
		json = std::move(message.data);
	}

	if (json.empty()) {
		return;
	}
	if (peekEventName(json.data(), json.size(), event) && isStreamedEvent(event)) {
		Network::JsonInputStream stream(json.data(), json.size());
		processStreamedMessage(stream, event);
		return;
	}
	processMessage(json);
}

void DiscordClient::processStreamedMessage(Network::JsonInputStream &stream, const std::string &event) {
	using Token = JsonPull::Token;
	JsonPull p(stream);
	std::unique_ptr<ReadyData> ready;
	std::unique_ptr<Guild> guild;
	rapidjson::Document voiceStates;
	voiceStates.SetArray();
	bool unavailable = false;
	bool hasSequence = false;
	uint64_t sequence = 0;

	bool parsed = p.next() && p.token() == Token::START_OBJECT;
	std::string key;
	while (parsed && p.nextKey(key)) {
		if (key == "s") {
			parsed = p.readValue();
			hasSequence = p.token() == Token::NUMBER;
			sequence = p.asUint64();
		} else if (key != "d") {
			parsed = p.skipValue();
		} else if (event == "READY") {
			ready = std::make_unique<ReadyData>();
			parsed = parseReady(p, *ready, voiceStates);
		} else if (event == "GUILD_CREATE") {
			guild = std::make_unique<Guild>();
			std::string userId = getCurrentUser().id;
			parsed = p.next() && p.token() == Token::START_OBJECT &&
			         parseGuildFields(p, *guild, userId, &voiceStates, hasRoomForGuildData(), &unavailable);
		} else {
			parsed = p.skipValue();
		}
	}

	if (!parsed || !p.ok()) {
		Logger::log("[Gateway] Failed to parse %s (error %d at %u)", event.c_str(), p.errorCode(),
		            (unsigned)p.errorOffset());
		return;
	}

	if (hasSequence) {
		lastSequence = sequence;
	}
	if (ready) {
		applyReady(*ready, voiceStates);
	} else if (guild) {
		// An outage sends the guild as unavailable, which must not wipe what is cached.
		if (!unavailable) {
			applyGuildCreate(*guild, voiceStates);
		}
	} else if (!voiceStates.Empty()) {
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		applyVoiceStatesLocked(voiceStates);
	}
}

void DiscordClient::processMessage(std::string &message) {
	rapidjson::Document doc;

	doc.ParseInsitu<rapidjson::kParseDefaultFlags | rapidjson::kParseInsituFlag>(&message[0]);

	if (doc.HasParseError()) {
		Logger::log("JSON parse error: %s offset %u", rapidjson::GetParseError_En(doc.GetParseError()),
		            (unsigned)doc.GetErrorOffset());
		return;
	}

	if (!doc.IsObject()) {
		return;
	}

	int op = Utils::Json::getInt(doc, "op", -1);
	// "s" is null outside dispatches.
	auto seq = doc.FindMember("s");
	if (seq != doc.MemberEnd() && seq->value.IsUint64()) {
		lastSequence = seq->value.GetUint64();
	}

	std::string t = Utils::Json::getString(doc, "t");

	switch (op) {
	case 1: // Heartbeat request
		sendHeartbeat();
		break;

	case 7: // Reconnect
		handleReconnect();
		break;

	case 9: // Invalid Session
		handleInvalidSession(doc);
		break;

	case 10: // Hello
		handleHello(doc);
		break;

	case 11: // Heartbeat ACK
		waitingForHeartbeatAck = false;
		break;

	case 0: // Dispatch
		handleDispatch(doc);
		break;

	default:
		break;
	}
}

void DiscordClient::handleHello(const rapidjson::Document &doc) {
	if (doc.HasMember("d") && doc["d"].IsObject()) {
		const rapidjson::Value &d = doc["d"];
		int interval = (int)Utils::Json::getUint64(d, "heartbeat_interval");
		if (interval > 0) {
			Logger::log("[Gateway] Hello received. Heartbeat interval: %d ms", interval);

			lastHeartbeat = osGetTime();
			waitingForHeartbeatAck = false;
			heartbeatInterval = interval;
			sendHeartbeat();
			setStatus(Core::I18n::getInstance().get("login.status.authenticating"));

			bool resume;
			{
				std::lock_guard<std::recursive_mutex> lock(clientMutex);
				resume = !sessionId.empty() && lastSequence > 0;
			}
			if (resume) {
				sendResume();
			} else {
				sendIdentify();
			}
		}
	}
}

void DiscordClient::handleDispatch(const rapidjson::Document &doc) {
	std::string t = Utils::Json::getString(doc, "t");

	if (t != "READY" && t != "GUILD_CREATE" && t != "PRESENCE_UPDATE") {
		Logger::log("[Gateway] Dispatch: %s", t.c_str());
	}

	if (t == "RESUMED") {
		handleResumed();
		return;
	}

	if (!doc.HasMember("d") || !doc["d"].IsObject()) {
		return;
	}
	const rapidjson::Value &d = doc["d"];

	// An unloaded guild has no channel list to search for this mapping later.
	std::string eventChannel = Utils::Json::getString(d, "channel_id");
	std::string eventGuild = Utils::Json::getString(d, "guild_id");
	if (!eventChannel.empty() && !eventGuild.empty()) {
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		channelToGuildCache[eventChannel] = eventGuild;
	}

	if (t == "VOICE_STATE_UPDATE") {
		applyVoiceState(d, Utils::Json::getString(d, "guild_id"));
		guildDataDirty = true;
		if (Utils::Json::getString(d, "user_id") == currentUser.id) {
			std::string voiceSession = Utils::Json::getString(d, "session_id");
			bool serverMute = Utils::Json::getBool(d, "mute");
			bool serverDeaf = Utils::Json::getBool(d, "deaf");
			Logger::log("[Voice] VOICE_STATE_UPDATE session=%s mute=%d deaf=%d", voiceSession.c_str(), serverMute,
			            serverDeaf);
			if (voiceStateCallback) {
				voiceStateCallback(voiceSession, serverMute, serverDeaf);
			}
		}
		return;
	}

	if (t == "VOICE_SERVER_UPDATE") {
		std::string token = Utils::Json::getString(d, "token");
		std::string endpoint = Utils::Json::getString(d, "endpoint");
		std::string serverId = Utils::Json::getString(d, "guild_id");
		if (serverId.empty()) {
			serverId = Utils::Json::getString(d, "channel_id");
		}
		Logger::log("[Voice] VOICE_SERVER_UPDATE endpoint=%s server=%s", endpoint.c_str(), serverId.c_str());
		if (voiceServerCallback) {
			voiceServerCallback(token, endpoint, serverId);
		}
		return;
	}

	if (t == "GUILD_MEMBERS_CHUNK") {
		handleGuildMembersChunk(d);
		return;
	}

	if (t == "CALL_CREATE" || t == "CALL_UPDATE") {
		std::string channelId = Utils::Json::getString(d, "channel_id");
		std::string self = getCurrentUser().id;
		bool ringingUs = false;
		int ringingCount = 0;
		if (d.HasMember("ringing") && d["ringing"].IsArray()) {
			for (const auto &r : d["ringing"].GetArray()) {
				if (!r.IsString()) {
					continue;
				}
				ringingCount++;
				if (self == r.GetString()) {
					ringingUs = true;
				}
			}
		}

		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		callRinging[channelId] = ringingCount;
		if (ringingUs) {
			if (incomingCallChannelId != channelId) {
				Logger::log("[Call] Incoming call in %s", channelId.c_str());
			}
			incomingCallChannelId = channelId;
		} else if (incomingCallChannelId == channelId) {
			incomingCallChannelId.clear();
		}

		if (d.HasMember("voice_states") && d["voice_states"].IsArray()) {
			for (const auto &vs : d["voice_states"].GetArray()) {
				if (vs.IsObject()) {
					applyVoiceState(vs, "");
				}
			}
		}
		return;
	}

	if (t == "CALL_DELETE") {
		std::string channelId = Utils::Json::getString(d, "channel_id");
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		callRinging[channelId] = 0;
		if (incomingCallChannelId == channelId) {
			Logger::log("[Call] Call in %s ended", channelId.c_str());
			incomingCallChannelId.clear();
		}
		return;
	}

	if (t == "CHANNEL_CREATE" || t == "CHANNEL_UPDATE") {
		handleChannelCreateUpdate(d);
	} else if (t == "CHANNEL_DELETE") {
		handleChannelDelete(d);
	} else if (t == "TYPING_START") {
		handleTypingStart(d);
	} else if (t == "MESSAGE_CREATE") {
		handleMessageCreate(d);
	} else if (t == "MESSAGE_UPDATE") {
		handleMessageUpdate(d);
	} else if (t == "MESSAGE_DELETE") {
		handleMessageDelete(d);
	} else if (t == "MESSAGE_REACTION_ADD") {
		handleReactionAdd(d);
	} else if (t == "MESSAGE_REACTION_REMOVE") {
		handleReactionRemove(d);
	} else if (t == "MESSAGE_POLL_VOTE_ADD") {
		handlePollVote(d, true);
	} else if (t == "MESSAGE_POLL_VOTE_REMOVE") {
		handlePollVote(d, false);
	} else if (t == "INTERACTION_SUCCESS") {
		handleInteractionResult(d, InteractionResult::SUCCESS);
	} else if (t == "INTERACTION_FAILURE") {
		handleInteractionResult(d, InteractionResult::FAILURE);
	} else if (t == "INTERACTION_MODAL_CREATE") {
		handleModalCreate(d);
	} else if (t == "INTERACTION_IFRAME_MODAL_CREATE") {
		handleInteractionResult(d, InteractionResult::MODAL);
	} else if (t == "PRESENCE_UPDATE") {
		handlePresenceUpdate(d);
	} else if (t == "USER_SETTINGS_UPDATE") {
		handleUserSettingsUpdate(d);
	} else if (t == "MESSAGE_ACK") {
		handleMessageAck(d);
	} else if (t == "USER_GUILD_SETTINGS_UPDATE") {
		handleUserGuildSettingsUpdate(d);
	} else if (t == "SESSIONS_REPLACE") {
		handleSessionsReplace(d);
	} else if (t == "THREAD_CREATE" || t == "THREAD_UPDATE") {
		handleChannelCreateUpdate(d);
	} else if (t == "THREAD_DELETE") {
		handleChannelDelete(d);
	} else if (t == "RELATIONSHIP_ADD") {
		handleRelationshipAdd(d);
	} else if (t == "RELATIONSHIP_REMOVE") {
		handleRelationshipRemove(d);
	} else if (t == "GUILD_DELETE") {
		handleGuildDelete(d);
	} else if (t == "THREAD_LIST_SYNC") {
		if (d.HasMember("threads") && d["threads"].IsArray()) {
			std::string syncGuildId = Utils::Json::getString(d, "guild_id");
			const rapidjson::Value &threads = d["threads"];
			for (rapidjson::SizeType i = 0; i < threads.Size(); i++) {
				handleChannelCreateUpdate(threads[i], syncGuildId);
			}
		}
	}
}

namespace {

// NONE means the stream failed or the container ended where a value was expected.
JsonPull::Token openValue(JsonPull &p) {
	if (!p.next() || p.token() == JsonPull::Token::END_OBJECT || p.token() == JsonPull::Token::END_ARRAY) {
		return JsonPull::Token::NONE;
	}
	return p.token();
}

// Walks the members of an object whose opening brace was just consumed.
template <typename Fn> bool forEachMember(JsonPull &p, Fn fn) {
	std::string key;
	while (p.nextKey(key)) {
		if (!fn(key)) {
			return false;
		}
	}
	return p.ok();
}

template <typename Fn> bool captureObjects(JsonPull &p, rapidjson::Document &item, Fn fn) {
	while (p.captureValue(item)) {
		if (item.IsObject()) {
			fn(item);
		}
	}
	return p.ok();
}

// Calls fn with each object of the array value that comes next; any other value is skipped.
template <typename Fn> bool forEachElement(JsonPull &p, rapidjson::Document &item, Fn fn) {
	switch (openValue(p)) {
	case JsonPull::Token::START_ARRAY:
		return captureObjects(p, item, fn);
	case JsonPull::Token::START_OBJECT:
		return p.skipRest();
	case JsonPull::Token::NONE:
		return false;
	default:
		return true;
	}
}

// Versioned READY fields come either as an array or as {"entries": [...]}.
template <typename Fn> bool forEachEntry(JsonPull &p, rapidjson::Document &item, Fn fn) {
	switch (openValue(p)) {
	case JsonPull::Token::START_ARRAY:
		return captureObjects(p, item, fn);
	case JsonPull::Token::START_OBJECT:
		return forEachMember(
		    p, [&](const std::string &key) { return key == "entries" ? forEachElement(p, item, fn) : p.skipValue(); });
	case JsonPull::Token::NONE:
		return false;
	default:
		return true;
	}
}

// body() starts after the object's '{' and must consume through its '}'.
template <typename Body> bool forEachObject(JsonPull &p, Body body) {
	switch (openValue(p)) {
	case JsonPull::Token::START_ARRAY:
		break;
	case JsonPull::Token::START_OBJECT:
		return p.skipRest();
	case JsonPull::Token::NONE:
		return false;
	default:
		return true;
	}

	while (p.next()) {
		if (p.token() == JsonPull::Token::END_ARRAY) {
			return true;
		}
		bool good = true;
		if (p.token() == JsonPull::Token::START_OBJECT) {
			good = body();
		} else if (p.token() == JsonPull::Token::START_ARRAY) {
			good = p.skipRest();
		}
		if (!good) {
			return false;
		}
	}
	return false;
}

Role parseRoleObject(const rapidjson::Value &roleObj) {
	Role role;
	role.id = Utils::Json::getString(roleObj, "id");
	role.name = Utils::Json::getString(roleObj, "name");
	role.color = Utils::Json::getInt(roleObj, "color");
	role.position = Utils::Json::getInt(roleObj, "position");
	role.permissions = Utils::Json::getUint64(roleObj, "permissions");
	return role;
}

GuildFolder parseGuildFolder(const rapidjson::Value &folderObj) {
	GuildFolder folder;
	folder.id = Utils::Json::getString(folderObj, "id");
	folder.name = Utils::Json::getString(folderObj, "name");
	folder.color = Utils::Json::getInt(folderObj, "color");

	if (folderObj.HasMember("guild_ids") && folderObj["guild_ids"].IsArray()) {
		for (const auto &id : folderObj["guild_ids"].GetArray()) {
			if (id.IsString()) {
				folder.guildIds.push_back(id.GetString());
			}
		}
	}
	return folder;
}

void releaseGuildDetails(Guild &guild) {
	std::vector<Channel>().swap(guild.channels);
	std::vector<Role>().swap(guild.roles);
	std::vector<std::string>().swap(guild.myRoles);
	guild.channelsLoaded = false;
	guild.loadedOnDemand = false;
}

} // namespace

struct DiscordClient::ReadyData {
	std::string sessionId;
	User user;
	std::vector<std::pair<std::string, std::string>> sessionStatuses;
	std::vector<Guild> guilds;
	std::vector<Channel> privateChannels;
	std::vector<GuildFolder> folders;
	std::vector<Relationship> relationships;
	std::map<std::string, UserStatus> presences;
	std::map<std::string, std::string> customStatuses;
	std::map<std::string, GuildNotificationSettings> notificationSettings;
	std::map<std::string, ReadState> readStates;
	std::string resumeGatewayUrl;
};

Guild *DiscordClient::findGuildLocked(const std::string &guildId) {
	for (auto &guild : guilds) {
		if (guild.id == guildId) {
			return &guild;
		}
	}
	return nullptr;
}

bool DiscordClient::parseReady(JsonPull &p, ReadyData &ready, rapidjson::Document &voiceStates) {
	if (!p.next() || p.token() != JsonPull::Token::START_OBJECT) {
		return false;
	}

	Utils::Json::ScratchDocument scratch;
	rapidjson::Document &item = scratch.get();
	bool keepPrivateChannels = true;
	bool keepReadStates = true;

	return forEachMember(p, [&](const std::string &key) {
		if (key == "session_id") {
			return p.readString(ready.sessionId);
		}
		if (key == "resume_gateway_url") {
			return p.readString(ready.resumeGatewayUrl);
		}
		if (key == "user") {
			if (!p.captureValue(item)) {
				return false;
			}
			if (item.IsObject()) {
				ready.user = parseUserObject(item);
			}
			return true;
		}
		if (key == "sessions") {
			return forEachElement(p, item, [&](const rapidjson::Value &s) {
				ready.sessionStatuses.emplace_back(Utils::Json::getString(s, "session_id"),
				                                   Utils::Json::getString(s, "status"));
			});
		}
		if (key == "guilds") {
			return parseReadyGuilds(p, ready, voiceStates);
		}
		if (key == "private_channels") {
			setStatus(Core::I18n::getInstance().get("login.status.loading_direct_messages"));
			bool good = parseChannelArray(p, item, ready.privateChannels, keepPrivateChannels);
			if (!keepPrivateChannels) {
				Logger::log("[Gateway] Low memory: keeping %zu private channels", ready.privateChannels.size());
			}
			return good;
		}
		if (key == "relationships") {
			return forEachElement(p, item, [&](const rapidjson::Value &r) {
				Relationship rel = parseRelationshipObject(r);
				if (!rel.id.empty()) {
					ready.relationships.push_back(std::move(rel));
				}
			});
		}
		if (key == "presences") {
			return forEachElement(p, item, [&](const rapidjson::Value &pr) {
				if (!pr.IsObject() || !pr.HasMember("user") || !pr["user"].IsObject()) {
					return;
				}
				std::string uid = Utils::Json::getString(pr["user"], "id");
				if (uid.empty()) {
					return;
				}
				ready.presences[uid] = stringToStatus(Utils::Json::getString(pr, "status"));
				if (pr.HasMember("activities") && pr["activities"].IsArray()) {
					for (const auto &act : pr["activities"].GetArray()) {
						if (act.IsObject() && Utils::Json::getInt(act, "type") == 4) {
							std::string st = Utils::Json::getString(act, "state");
							if (!st.empty()) {
								ready.customStatuses[uid] = st;
							}
							break;
						}
					}
				}
			});
		}
		if (key == "user_settings") {
			setStatus(Core::I18n::getInstance().get("login.status.processing_settings"));
			JsonPull::Token opened = openValue(p);
			if (opened != JsonPull::Token::START_OBJECT) {
				return opened == JsonPull::Token::START_ARRAY ? p.skipRest() : opened != JsonPull::Token::NONE;
			}
			return forEachMember(p, [&](const std::string &settingKey) {
				if (settingKey == "guild_folders") {
					return forEachElement(p, item,
					                      [&](const rapidjson::Value &f) { ready.folders.push_back(parseGuildFolder(f)); });
				}
				if (settingKey == "custom_status") {
					if (!p.captureValue(item)) {
						return false;
					}
					if (item.IsObject()) {
						ready.user.customStatus = Utils::Json::getString(item, "text");
					}
					return true;
				}
				return p.skipValue();
			});
		}
		if (key == "user_guild_settings") {
			return forEachEntry(p, item, [&](const rapidjson::Value &entry) {
				parseUserGuildSettings(entry, ready.notificationSettings);
			});
		}
		if (key == "read_state") {
			return forEachEntry(p, item, [&](const rapidjson::Value &entry) {
				if (!keepReadStates) {
					return;
				}
				if (ready.readStates.size() % 256 == 255 && !hasRoomForGuildData()) {
					keepReadStates = false;
					Logger::log("[Gateway] Low memory: keeping %zu read states", ready.readStates.size());
					return;
				}
				ReadState rs;
				rs.channelId = Utils::Json::getString(entry, "id");
				rs.lastReadMessageId = Utils::Json::getString(entry, "last_message_id");
				rs.mentionCount = Utils::Json::getInt(entry, "mention_count");
				if (!rs.channelId.empty()) {
					ready.readStates[rs.channelId] = std::move(rs);
				}
			});
		}
		return p.skipValue();
	});
}

bool DiscordClient::parseReadyGuilds(JsonPull &p, ReadyData &ready, rapidjson::Document &voiceStates) {
	const std::string loadingText = Core::I18n::getInstance().get("login.status.loading_guilds");
	bool keepDetails = true;
	return forEachObject(p, [&]() {
		const int loading = (int)ready.guilds.size() + 1;
		const int total = expectedGuildCount.load();
		std::string progress = std::to_string(loading);
		if (total > 0) {
			progress += "/" + std::to_string(std::max(total, loading));
		}
		setStatus(loadingText + " (" + progress + ")...");
		const bool wasKeeping = keepDetails;
		keepDetails = keepDetails && hasRoomForGuildData();

		Guild guild;
		if (!parseGuildFields(p, guild, ready.user.id, &voiceStates, keepDetails)) {
			return false;
		}
		keepDetails = keepDetails && guild.channelsLoaded;
		if (wasKeeping && !keepDetails) {
			Logger::log("[Gateway] Low memory after %zu guilds; the rest load on demand", ready.guilds.size());
		}
		ready.guilds.push_back(std::move(guild));
		return true;
	});
}

void DiscordClient::applyVoiceStatesLocked(rapidjson::Document &voiceStates) {
	for (const auto &state : voiceStates.GetArray()) {
		applyVoiceState(state, Utils::Json::getString(state, "guild_id"));
	}
	if (!voiceStates.Empty()) {
		guildDataDirty.store(true);
	}
}

void DiscordClient::invalidateSession() {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	sessionId.clear();
	resumeGatewayUrl.clear();
	lastSequence = 0;
}

// Expects the opening brace consumed; without keepDetails the guild is left to load on demand.
bool DiscordClient::parseGuildFields(JsonPull &p, Guild &guild, const std::string &userId,
                                     rapidjson::Document *voiceStates, bool keepDetails, bool *unavailable) {
	Utils::Json::ScratchDocument scratch;
	rapidjson::Document &item = scratch.get();
	rapidjson::SizeType firstVoiceState = voiceStates ? voiceStates->Size() : 0;
	int memberCount = 0;

	bool good = forEachMember(p, [&](const std::string &key) {
		if (key == "id") {
			return p.readString(guild.id);
		}
		if (key == "name") {
			return p.readString(guild.name);
		}
		if (key == "icon") {
			return p.readString(guild.icon);
		}
		if (key == "owner_id") {
			return p.readString(guild.ownerId);
		}
		if (key == "rules_channel_id") {
			return p.readString(guild.rules_channel_id);
		}
		if (key == "description") {
			return p.readString(guild.description);
		}
		if (key == "approximate_member_count") {
			bool read = p.readValue();
			guild.approximateMemberCount = (int)p.asInt64();
			return read;
		}
		if (key == "approximate_presence_count") {
			bool read = p.readValue();
			guild.approximatePresenceCount = (int)p.asInt64();
			return read;
		}
		if (key == "member_count") {
			bool read = p.readValue();
			memberCount = (int)p.asInt64();
			return read;
		}
		if (key == "unavailable") {
			bool read = p.readValue();
			if (unavailable) {
				*unavailable = p.asBool();
			}
			return read;
		}
		if (key == "properties") {
			// CLIENT_STATE_V2 moves the plain guild fields into this object.
			JsonPull::Token opened = openValue(p);
			if (opened != JsonPull::Token::START_OBJECT) {
				return opened == JsonPull::Token::START_ARRAY ? p.skipRest() : opened != JsonPull::Token::NONE;
			}
			return parseGuildFields(p, guild, userId, nullptr, keepDetails);
		}
		if (key == "roles" && keepDetails) {
			guild.roles.clear();
			return forEachElement(p, item,
			                      [&](const rapidjson::Value &r) { guild.roles.push_back(parseRoleObject(r)); });
		}
		if (key == "members" && keepDetails) {
			return forEachElement(p, item, [&](const rapidjson::Value &m) {
				std::string memberId;
				auto user = m.FindMember("user");
				if (user != m.MemberEnd() && user->value.IsObject()) {
					memberId = Utils::Json::getString(user->value, "id");
				} else {
					memberId = Utils::Json::getString(m, "user_id");
				}
				if (memberId.empty()) {
					return;
				}
				// READY may list guilds before the user, so keep candidates until it is known.
				if (userId.empty()) {
					guild.members.push_back(parseMemberObject(m, memberId));
				} else if (memberId == userId) {
					guild.myRoles = parseMemberObject(m, memberId).role_ids;
				}
			});
		}
		if (key == "channels" && keepDetails) {
			guild.channels.clear();
			return parseChannelArray(p, item, guild.channels, keepDetails);
		}
		if (key == "voice_states" && voiceStates) {
			return forEachElement(p, item, [&](const rapidjson::Value &state) {
				rapidjson::Value copy(state, voiceStates->GetAllocator());
				voiceStates->PushBack(copy, voiceStates->GetAllocator());
			});
		}
		return p.skipValue();
	});
	if (!good) {
		return false;
	}

	if (guild.approximateMemberCount == 0) {
		guild.approximateMemberCount = memberCount;
	}

	if (voiceStates) {
		rapidjson::Document::AllocatorType &alloc = voiceStates->GetAllocator();
		for (rapidjson::SizeType i = firstVoiceState; i < voiceStates->Size(); i++) {
			rapidjson::Value &state = (*voiceStates)[i];
			if (!state.HasMember("guild_id")) {
				rapidjson::Value guildId(guild.id.c_str(), alloc);
				state.AddMember("guild_id", guildId, alloc);
			}
		}
	}

	if (keepDetails) {
		guild.channels.shrink_to_fit();
		guild.roles.shrink_to_fit();
	} else {
		std::vector<Member>().swap(guild.members);
		releaseGuildDetails(guild);
	}
	return true;
}

// Stops appending once the heap runs low, and clears fits.
bool DiscordClient::parseChannelArray(JsonPull &p, rapidjson::Document &item, std::vector<Channel> &out, bool &fits) {
	return forEachElement(p, item, [&](const rapidjson::Value &c) {
		if (!fits) {
			return;
		}
		if (out.size() % 64 == 63 && !hasRoomForGuildData()) {
			fits = false;
			return;
		}
		Channel channel;
		parseChannelObject(c, channel);
		out.push_back(std::move(channel));
	});
}

void DiscordClient::finishParsedGuild(Guild &guild, const std::string &userId) {
	if (guild.myRoles.empty()) {
		for (auto &member : guild.members) {
			if (member.user_id == userId) {
				guild.myRoles = std::move(member.role_ids);
				break;
			}
		}
	}
	std::vector<Member>().swap(guild.members);
}

void DiscordClient::computeViewable(Guild &guild, const std::string &userId) {
	uint64_t base = calcBasePermissions(guild, userId, guild.myRoles);
	if (base & Permissions::ADMINISTRATOR) {
		for (auto &channel : guild.channels) {
			channel.viewable = true;
		}
		return;
	}

	std::unordered_map<std::string_view, const Channel *> byId;
	byId.reserve(guild.channels.size());
	for (const auto &channel : guild.channels) {
		byId.emplace(channel.id, &channel);
	}

	for (auto &channel : guild.channels) {
		const Channel *parent = nullptr;
		if (!channel.parent_id.empty()) {
			auto found = byId.find(channel.parent_id);
			if (found != byId.end()) {
				parent = found->second;
			}
		}
		uint64_t perms = applyChannelOverwrites(base, guild, parent, channel, userId, guild.myRoles);
		channel.viewable = (perms & Permissions::VIEW_CHANNEL) != 0;
	}
}

void DiscordClient::applyReady(ReadyData &ready, rapidjson::Document &voiceStates) {
	if (!ready.sessionId.empty()) {
		Logger::log("[Gateway] READY: Session ID = %s", ready.sessionId.c_str());
	}
	for (const auto &session : ready.sessionStatuses) {
		if (session.first == ready.sessionId) {
			ready.user.status = stringToStatus(session.second);
			break;
		}
	}

	if (connectionCallback) {
		connectionCallback();
	}

	Logger::log("[Gateway] Parsed %zu guilds, %zu private channels, %zu notification settings, %zu read states",
	            ready.guilds.size(), ready.privateChannels.size(), ready.notificationSettings.size(),
	            ready.readStates.size());

	setStatus(Core::I18n::getInstance().get("login.status.processing_settings"));
	for (auto &guild : ready.guilds) {
		finishParsedGuild(guild, ready.user.id);
		if (guild.channelsLoaded) {
			computeViewable(guild, ready.user.id);
		}
	}

	std::unordered_map<std::string_view, size_t> folderRank;
	for (const auto &folder : ready.folders) {
		for (const auto &id : folder.guildIds) {
			folderRank.emplace(id, folderRank.size());
		}
	}
	if (!folderRank.empty()) {
		setStatus("Sorting guilds...");
		// Guilds outside every folder keep their READY order after the rest.
		auto rank = [&](const Guild &guild) {
			auto found = folderRank.find(guild.id);
			return found != folderRank.end() ? found->second : SIZE_MAX;
		};
		std::stable_sort(ready.guilds.begin(), ready.guilds.end(),
		                 [&](const Guild &a, const Guild &b) { return rank(a) < rank(b); });
	}

	setStatus("Finalizing login...");
	Logger::log("[Gateway] Locking clientMutex to finalize READY...");
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	channelToGuildCache.clear();
	sessionId = ready.sessionId;
	resumeGatewayUrl = ready.resumeGatewayUrl;
	while (!resumeGatewayUrl.empty() && resumeGatewayUrl.back() == '/') {
		resumeGatewayUrl.pop_back();
	}
	currentUser = ready.user;
	guilds = std::move(ready.guilds);
	privateChannels = std::move(ready.privateChannels);
	folders = std::move(ready.folders);
	relationships = std::move(ready.relationships);
	userStatuses = std::move(ready.presences);
	userCustomStatuses = std::move(ready.customStatuses);
	for (auto &rel : relationships) {
		auto st = userStatuses.find(rel.id);
		if (st != userStatuses.end()) {
			rel.user.status = st->second;
		}
		auto cs = userCustomStatuses.find(rel.id);
		if (cs != userCustomStatuses.end()) {
			rel.user.customStatus = cs->second;
		}
	}
	readStates = std::move(ready.readStates);
	notificationSettings = std::move(ready.notificationSettings);
	guildLoadFailed.clear();

	voiceParticipants.clear();
	voiceChannelByUser.clear();
	applyVoiceStatesLocked(voiceStates);

	Config::getInstance().updateCurrentAccountName(currentUser.username);

	setState(ConnectionState::READY, "Ready! Logged in as " + currentUser.username);
}

void DiscordClient::applyGuildCreate(Guild &guild, rapidjson::Document &voiceStates) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	finishParsedGuild(guild, currentUser.id);
	const std::string guildId = guild.id;

	Guild *existing = findGuildLocked(guildId);
	if (existing) {
		applyGuildDetailsLocked(*existing, guild);
		// A payload that did not fit must leave the cached channels in place.
		if (existing->channelsLoaded && guild.channelsLoaded) {
			if (!guild.myRoles.empty()) {
				existing->myRoles = std::move(guild.myRoles);
			}
			existing->channels = std::move(guild.channels);
			computeViewable(*existing, currentUser.id);
		}
		Logger::log("Updated existing guild %s (merged)", existing->name.c_str());
	} else {
		if (guild.channelsLoaded) {
			computeViewable(guild, currentUser.id);
		}
		guilds.push_back(std::move(guild));
		Logger::log("Added new guild %s", guilds.back().name.c_str());
	}

	applyVoiceStatesLocked(voiceStates);
	guildDataDirty.store(true);
}

void DiscordClient::applyGuildDetailsLocked(Guild &guild, Guild &details) {
	guild.name = details.name;
	guild.icon = details.icon;
	guild.ownerId = details.ownerId;
	guild.rules_channel_id = details.rules_channel_id;
	guild.description = details.description;
	guild.approximateMemberCount = details.approximateMemberCount;
	guild.approximatePresenceCount = details.approximatePresenceCount;
	if (!details.roles.empty()) {
		guild.roles = std::move(details.roles);
	}
}

struct DiscordClient::GuildLoad {
	std::string guildId;
	int pending = 3;
	bool failed = false;
	std::vector<std::string> myRoles;
	Guild details;
	std::vector<Channel> channels;
};

DiscordClient::GuildChannelsState DiscordClient::getGuildChannelsState(const std::string &guildId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	const Guild *guild = findGuildLocked(guildId);
	if (!guild || guild->channelsLoaded) {
		return GuildChannelsState::LOADED;
	}
	if (guildLoadInFlight == guildId) {
		return GuildChannelsState::LOADING;
	}
	if (guildLoadFailed == guildId) {
		return GuildChannelsState::FAILED;
	}
	return GuildChannelsState::UNLOADED;
}

bool DiscordClient::loadGuildChannels(const std::string &guildId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	Guild *target = findGuildLocked(guildId);
	if (!target || target->channelsLoaded || !guildLoadInFlight.empty() || token.empty()) {
		return false;
	}

	if (!hasRoomForGuildData()) {
		for (auto &guild : guilds) {
			if (guild.loadedOnDemand) {
				releaseGuildDetails(guild);
			}
		}
	}
	guildLoadInFlight = guildId;
	if (guildLoadFailed == guildId) {
		guildLoadFailed.clear();
	}
	Logger::log("[Guild] Loading channels for %s on demand", guildId.c_str());

	auto load = std::make_shared<GuildLoad>();
	load->guildId = guildId;
	const std::map<std::string, std::string> headers = {{"Authorization", token}};
	const std::string api = "https://discord.com/api/v10/";
	Network::NetworkManager &net = Network::NetworkManager::getInstance();

	auto finish = [this, load](bool ok) {
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		load->failed |= !ok;
		if (--load->pending == 0) {
			completeGuildLoadLocked(*load);
		}
	};

	net.enqueue(
	    api + "users/@me/guilds/" + guildId + "/member", "GET", "", Network::RequestPriority::INTERACTIVE,
	    [load, finish](Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode == 200;
		    if (ok) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    ok = !doc.HasParseError() && doc.IsObject();
			    if (ok) {
				    load->myRoles = parseMemberObject(doc, "").role_ids;
			    }
		    }
		    finish(ok);
	    },
	    headers);

	net.enqueue(
	    api + "guilds/" + guildId + "?with_counts=true", "GET", "", Network::RequestPriority::INTERACTIVE,
	    [this, load, finish](Network::HttpResponse &resp) { finish(parseGuildBody(resp, load->details)); }, headers);

	net.enqueue(
	    api + "guilds/" + guildId + "/channels", "GET", "", Network::RequestPriority::INTERACTIVE,
	    [this, load, finish](Network::HttpResponse &resp) {
		    bool fits = hasRoomForGuildData();
		    bool ok = resp.success && resp.statusCode == 200 && fits;
		    if (ok) {
			    Network::JsonInputStream stream(resp.body.data(), resp.body.size());
			    JsonPull p(stream);
			    Utils::Json::ScratchDocument scratch;
			    ok = parseChannelArray(p, scratch.get(), load->channels, fits) && fits;
			    load->channels.shrink_to_fit();
		    }
		    finish(ok);
	    },
	    headers);
	return true;
}

void DiscordClient::completeGuildLoadLocked(GuildLoad &load) {
	guildLoadInFlight.clear();
	Guild *guild = findGuildLocked(load.guildId);
	if (!guild || guild->channelsLoaded) {
		return;
	}
	if (load.failed) {
		guildLoadFailed = load.guildId;
		Logger::log("[Guild] Could not load channels for %s", load.guildId.c_str());
		guildDataDirty.store(true);
		return;
	}

	applyGuildDetailsLocked(*guild, load.details);
	guild->myRoles = std::move(load.myRoles);
	guild->channels = std::move(load.channels);
	guild->channelsLoaded = true;
	guild->loadedOnDemand = true;
	computeViewable(*guild, currentUser.id);
	Logger::log("[Guild] Loaded %zu channels for %s on demand", guild->channels.size(), load.guildId.c_str());
	guildDataDirty.store(true);
}

void DiscordClient::handleChannelCreateUpdate(const rapidjson::Value &d, const std::string &guildIdOverride) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);

	Channel channel;
	parseChannelObject(d, channel);

	if (channel.type == 1 || channel.type == 3) {
		bool found = false;
		for (auto &pc : privateChannels) {
			if (pc.id == channel.id) {
				pc = channel;
				found = true;
				break;
			}
		}
		if (!found) {
			privateChannels.insert(privateChannels.begin(), channel);
		}
		privateChannelsDirty.store(true);
		Logger::log("Updated DM channel %s (%s)", channel.name.c_str(), channel.id.c_str());
	} else if (d.HasMember("guild_id") || !guildIdOverride.empty()) {
		// Threads in a Thread List Sync carry the guild only on the envelope.
		std::string guildId = guildIdOverride.empty() ? Utils::Json::getString(d, "guild_id") : guildIdOverride;

		for (auto &guild : guilds) {
			if (guild.id == guildId) {
				// A lone channel would pass for the whole list.
				if (!guild.channelsLoaded) {
					break;
				}
				bool found = false;
				for (auto &c : guild.channels) {
					if (c.id == channel.id) {
						c = channel;
						found = true;
						break;
					}
				}
				if (!found) {
					guild.channels.push_back(channel);
				}

				uint64_t finalPerms = computeChannelPermissions(guild, channel, currentUser.id, guild.myRoles);
				for (auto &c : guild.channels) {
					if (c.id == channel.id) {
						c.viewable = (finalPerms & Permissions::VIEW_CHANNEL) != 0;
						break;
					}
				}

				Logger::log("Updated guild channel %s (%s) in guild %s", channel.name.c_str(), channel.id.c_str(),
				            guild.name.c_str());
				break;
			}
		}
	}
}

void DiscordClient::handleChannelDelete(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	std::string id = Utils::Json::getString(d, "id");

	for (auto it = privateChannels.begin(); it != privateChannels.end(); ++it) {
		if (it->id == id) {
			privateChannels.erase(it);
			Logger::log("Deleted DM channel %s", id.c_str());
			break;
		}
	}
}

void DiscordClient::handleTypingStart(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);

	std::string channelId = Utils::Json::getString(d, "channel_id");
	std::string userId = Utils::Json::getString(d, "user_id");

	Logger::log("TYPING_START: channel=%s user=%s (me=%s)", channelId.c_str(), userId.c_str(), currentUser.id.c_str());

	if (userId == currentUser.id) {
		return;
	}

	std::string displayName = userId;
	if (d.HasMember("member") && d["member"].IsObject()) {
		const rapidjson::Value &member = d["member"];
		std::string nick = Utils::Json::getString(member, "nick");
		if (!nick.empty()) {
			displayName = nick;
		} else if (member.HasMember("user") && member["user"].IsObject()) {
			const rapidjson::Value &user = member["user"];
			std::string globalName = Utils::Json::getString(user, "global_name");
			if (!globalName.empty()) {
				displayName = globalName;
			} else {
				displayName = Utils::Json::getString(user, "username");
			}
		}
	}

	TypingUser user;
	user.userId = userId;
	user.channelId = channelId;
	user.timestamp = time(NULL);
	user.displayName = displayName;

	auto &users = typingUsers[channelId];
	bool found = false;
	for (auto &u : users) {
		if (u.userId == userId) {
			u.timestamp = user.timestamp;
			found = true;
			Logger::log("Updated typing timestamp for user %s", userId.c_str());
			break;
		}
	}
	if (!found) {
		users.push_back(user);
		Logger::log("Added typing user %s to channel %s", userId.c_str(), channelId.c_str());
	}
}

void DiscordClient::handleMessageCreate(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	Message msg = parseSingleMessage(d);

	if (messageCallback) {
		messageCallback(msg);
	}

	if (typingUsers.find(msg.channelId) != typingUsers.end()) {
		auto &users = typingUsers[msg.channelId];
		for (auto it = users.begin(); it != users.end();) {
			if (it->userId == msg.author.id) {
				it = users.erase(it);
			} else {
				++it;
			}
		}
	}

	// Nobody else can see it, so the channel gains nothing to be unread about.
	if (msg.isEphemeral()) {
		auto &held = ephemeralMessages[msg.channelId];
		held.push_back(msg);
		if (held.size() > MAX_EPHEMERAL_PER_CHANNEL) {
			held.erase(held.begin());
		}
		return;
	}

	if (!msg.channelId.empty() && !msg.id.empty()) {
		std::string gId = getGuildIdFromChannel(msg.channelId);
		bool updatedChannel = false;
		if (!gId.empty() && gId != "DM") {
			for (auto &guild : guilds) {
				if (guild.id != gId) {
					continue;
				}
				for (auto &ch : guild.channels) {
					if (ch.id == msg.channelId) {
						ch.last_message_id = msg.id;
						updatedChannel = true;
						break;
					}
				}
				break;
			}
		}
		if (!updatedChannel) {
			for (auto it = privateChannels.begin(); it != privateChannels.end(); ++it) {
				if (it->id == msg.channelId) {
					it->last_message_id = msg.id;
					Channel ch = *it;
					privateChannels.erase(it);
					privateChannels.insert(privateChannels.begin(), ch);
					privateChannelsDirty.store(true);
					break;
				}
			}
		}
	}

	if (msg.channelId.empty() || msg.id.empty()) {
		return;
	}

	if (msg.author.id == currentUser.id) {
		auto &rs = readStates[msg.channelId];
		rs.channelId = msg.channelId;
		rs.lastReadMessageId = msg.id;
		rs.mentionCount = 0;
		readStateDirtyChannelId = msg.channelId;
		readStateDirty.store(true);
		return;
	}

	std::string guildId = getGuildIdFromChannel(msg.channelId);
	bool isPrivate = guildId.empty() || guildId == "DM";

	bool mentioned = isUserMentioned(msg);

	const GuildNotificationSettings *gs = nullptr;
	if (!isPrivate) {
		auto gsIt = notificationSettings.find(guildId);
		if (gsIt != notificationSettings.end()) {
			gs = &gsIt->second;
		}
	}

	bool playSound = false;
	if (isPrivate) {
		playSound = true;
	} else {
		bool isMuted = gs ? gs->muted : false;
		int notifyLevel = gs ? gs->messageNotifications : 0;

		if (gs) {
			auto chIt = gs->channelOverrides.find(msg.channelId);
			if (chIt != gs->channelOverrides.end()) {
				if (chIt->second.muted) {
					isMuted = true;
				}
				if (chIt->second.messageNotifications != 3) {
					notifyLevel = chIt->second.messageNotifications;
				}
			}
		}

		if (!isMuted) {
			if (notifyLevel == 0) {
				playSound = true;
			} else if (notifyLevel == 1 && mentioned) {
				playSound = true;
			}
		}
	}

	if (playSound && Config::getInstance().isNotificationSoundEnabled()) {
		Utils::SoundPlayer::getInstance().play(Utils::Sound::NOTIFICATION);
	}
	if (playSound && Config::getInstance().isNotificationLedEnabled()) {
		Core::SleepManager::getInstance().triggerNotificationLed();
	}

	// Any message in an unmuted private channel counts towards the badge.
	if (mentioned || isPrivate) {
		auto &rs = readStates[msg.channelId];
		rs.channelId = msg.channelId;
		rs.mentionCount++;
	}
	readStateDirty.store(true);
}

void DiscordClient::handleMessageUpdate(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	Message msg = parseSingleMessage(d);

	auto held = ephemeralMessages.find(msg.channelId);
	if (held != ephemeralMessages.end()) {
		for (auto &m : held->second) {
			if (m.id == msg.id) {
				m = msg;
				break;
			}
		}
	}

	if (messageUpdateCallback) {
		messageUpdateCallback(msg);
	}
}

std::vector<Message> DiscordClient::getEphemeralMessages(const std::string &channelId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	auto held = ephemeralMessages.find(channelId);
	return held == ephemeralMessages.end() ? std::vector<Message>() : held->second;
}

void DiscordClient::forgetEphemeralMessage(const std::string &channelId, const std::string &messageId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	auto held = ephemeralMessages.find(channelId);
	if (held == ephemeralMessages.end()) {
		return;
	}
	auto &list = held->second;
	list.erase(std::remove_if(list.begin(), list.end(), [&](const Message &m) { return m.id == messageId; }),
	           list.end());
	if (list.empty()) {
		ephemeralMessages.erase(held);
	}
}

void DiscordClient::handleInteractionResult(const rapidjson::Value &d, InteractionResult result) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (interactionCallback) {
		interactionCallback(Utils::Json::getString(d, "nonce"), result);
	}
}

void DiscordClient::handleModalCreate(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	Modal modal;
	modal.id = Utils::Json::getString(d, "id");
	modal.channelId = Utils::Json::getString(d, "channel_id");
	modal.customId = Utils::Json::getString(d, "custom_id");
	modal.title = Utils::Json::getString(d, "title");
	modal.nonce = Utils::Json::getString(d, "nonce");
	modal.applicationId = Utils::Json::getString(d, "application_id");
	if (modal.applicationId.empty() && d.HasMember("application") && d["application"].IsObject()) {
		modal.applicationId = Utils::Json::getString(d["application"], "id");
	}

	if (d.HasMember("components") && d["components"].IsArray()) {
		for (const auto &comp : d["components"].GetArray()) {
			const int type = Utils::Json::getInt(comp, "type");
			if (type == ComponentType::TEXT_DISPLAY) {
				ModalField field;
				field.wrapperType = ComponentType::TEXT_DISPLAY;
				field.label = Utils::Json::getString(comp, "content");
				modal.fields.push_back(std::move(field));
			} else if (type == ComponentType::ACTION_ROW && comp.HasMember("components") &&
			           comp["components"].IsArray()) {
				for (const auto &inner : comp["components"].GetArray()) {
					ModalField field = parseModalInput(inner);
					field.wrapperType = ComponentType::ACTION_ROW;
					modal.fields.push_back(std::move(field));
				}
			} else if (type == ComponentType::LABEL && comp.HasMember("component") && comp["component"].IsObject()) {
				ModalField field = parseModalInput(comp["component"]);
				field.wrapperType = ComponentType::LABEL;
				field.label = Utils::Json::getString(comp, "label");
				field.description = Utils::Json::getString(comp, "description");
				modal.fields.push_back(std::move(field));
			}
		}
	}

	if (modalCallback) {
		modalCallback(modal);
	}
}

void DiscordClient::handleMessageDelete(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	std::string id = Utils::Json::getString(d, "id");

	forgetEphemeralMessage(Utils::Json::getString(d, "channel_id"), id);

	if (messageDeleteCallback) {
		messageDeleteCallback(id);
	}
}

void DiscordClient::handleReactionAdd(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	std::string channelId = Utils::Json::getString(d, "channel_id");
	std::string messageId = Utils::Json::getString(d, "message_id");
	std::string userId = Utils::Json::getString(d, "user_id");

	Emoji emoji;
	if (d.HasMember("emoji") && d["emoji"].IsObject()) {
		emoji = parseEmojiObject(d["emoji"]);
	}

	// Already shown when requested; a stale echo would undo a later toggle.
	if (userId == currentUser.id && hasQueuedReactionLocked(messageId, emoji)) {
		return;
	}
	if (messageReactionAddCallback) {
		messageReactionAddCallback(channelId, messageId, userId, emoji);
	}
}

void DiscordClient::handleReactionRemove(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	std::string channelId = Utils::Json::getString(d, "channel_id");
	std::string messageId = Utils::Json::getString(d, "message_id");
	std::string userId = Utils::Json::getString(d, "user_id");

	Emoji emoji;
	if (d.HasMember("emoji") && d["emoji"].IsObject()) {
		emoji = parseEmojiObject(d["emoji"]);
	}

	if (userId == currentUser.id && hasQueuedReactionLocked(messageId, emoji)) {
		return;
	}
	if (messageReactionRemoveCallback) {
		messageReactionRemoveCallback(channelId, messageId, userId, emoji);
	}
}

void DiscordClient::handlePollVote(const rapidjson::Value &d, bool added) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (!pollVoteCallback) {
		return;
	}
	pollVoteCallback(Utils::Json::getString(d, "channel_id"), Utils::Json::getString(d, "message_id"),
	                 Utils::Json::getString(d, "user_id"), Utils::Json::getInt(d, "answer_id"), added);
}

void DiscordClient::handlePresenceUpdate(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (!d.HasMember("user") || !d["user"].IsObject()) {
		return;
	}
	std::string userId = Utils::Json::getString(d["user"], "id");
	if (userId.empty()) {
		return;
	}
	std::string statusStr = Utils::Json::getString(d, "status");
	UserStatus st = stringToStatus(statusStr);
	userStatuses[userId] = st;

	std::string customText;
	bool hasActivities = d.HasMember("activities") && d["activities"].IsArray();
	if (hasActivities) {
		for (const auto &act : d["activities"].GetArray()) {
			if (act.IsObject() && Utils::Json::getInt(act, "type") == 4) {
				customText = Utils::Json::getString(act, "state");
				break;
			}
		}
		userCustomStatuses[userId] = customText;
	}

	if (userId == currentUser.id) {
		currentUser.status = st;
		if (hasActivities) {
			currentUser.customStatus = customText;
		}
		Logger::log("[Gateway] Own presence updated via PRESENCE_UPDATE to %s", statusStr.c_str());
	}

	for (auto &rel : relationships) {
		if (rel.id == userId) {
			rel.user.status = st;
			if (hasActivities) {
				rel.user.customStatus = customText;
			}
			break;
		}
	}
	for (auto &g : guilds) {
		for (auto &m : g.members) {
			if (m.user_id == userId) {
				m.status = st;
				if (hasActivities) {
					m.customStatus = customText;
				}
				break;
			}
		}
	}
}

void DiscordClient::handleRelationshipAdd(const rapidjson::Value &d) {
	Relationship rel = parseRelationshipObject(d);
	if (rel.id.empty()) {
		return;
	}
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	auto st = userStatuses.find(rel.id);
	if (st != userStatuses.end()) {
		rel.user.status = st->second;
	}
	auto cs = userCustomStatuses.find(rel.id);
	if (cs != userCustomStatuses.end()) {
		rel.user.customStatus = cs->second;
	}
	for (auto &existing : relationships) {
		if (existing.id == rel.id) {
			existing = std::move(rel);
			return;
		}
	}
	relationships.push_back(std::move(rel));
}

void DiscordClient::handleRelationshipRemove(const rapidjson::Value &d) {
	std::string id = Utils::Json::getString(d, "id");
	if (id.empty()) {
		return;
	}
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	relationships.erase(
	    std::remove_if(relationships.begin(), relationships.end(), [&](const Relationship &r) { return r.id == id; }),
	    relationships.end());
}

void DiscordClient::handleGuildDelete(const rapidjson::Value &d) {
	std::string guildId = Utils::Json::getString(d, "id");
	if (guildId.empty() || Utils::Json::getBool(d, "unavailable")) {
		return;
	}
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	guilds.erase(std::remove_if(guilds.begin(), guilds.end(), [&](const Guild &g) { return g.id == guildId; }),
	             guilds.end());
	guildDataDirty.store(true);
}

static std::string parseMuteEndTime(const rapidjson::Value &obj) {
	if (!obj.HasMember("mute_config") || !obj["mute_config"].IsObject()) {
		return "";
	}
	const rapidjson::Value &mc = obj["mute_config"];
	if (!mc.HasMember("end_time") || !mc["end_time"].IsString()) {
		return "";
	}
	return mc["end_time"].GetString();
}

static void parseChannelOverride(const rapidjson::Value &ov, ChannelNotificationOverride &co) {
	co.channelId = Utils::Json::getString(ov, "channel_id");
	co.muted = Utils::Json::getBool(ov, "muted");
	co.muteEndTime = parseMuteEndTime(ov);
	co.messageNotifications = Utils::Json::getInt(ov, "message_notifications", 3);
	co.flags = Utils::Json::getInt(ov, "flags", 0);
}

static void parseChannelOverrides(const rapidjson::Value &obj,
                                  std::map<std::string, ChannelNotificationOverride> &out) {
	if (!obj.HasMember("channel_overrides") || !obj["channel_overrides"].IsArray()) {
		return;
	}
	const rapidjson::Value &overrides = obj["channel_overrides"];
	for (rapidjson::SizeType j = 0; j < overrides.Size(); j++) {
		ChannelNotificationOverride co;
		parseChannelOverride(overrides[j], co);
		if (!co.channelId.empty()) {
			out[co.channelId] = co;
		}
	}
}

void DiscordClient::parseUserGuildSettings(const rapidjson::Value &entry,
                                           std::map<std::string, GuildNotificationSettings> &out) {
	GuildNotificationSettings gs;
	gs.guildId = Utils::Json::getString(entry, "guild_id");
	gs.muted = Utils::Json::getBool(entry, "muted");
	gs.muteEndTime = parseMuteEndTime(entry);
	gs.messageNotifications = Utils::Json::getInt(entry, "message_notifications", 3);
	gs.flags = Utils::Json::getInt(entry, "flags", 0);
	gs.suppressEveryone = Utils::Json::getBool(entry, "suppress_everyone");
	gs.suppressRoles = Utils::Json::getBool(entry, "suppress_roles");

	parseChannelOverrides(entry, gs.channelOverrides);
	if (!gs.guildId.empty()) {
		out[gs.guildId] = std::move(gs);
	}
}

void DiscordClient::handleUserGuildSettingsUpdate(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	GuildNotificationSettings gs;
	gs.guildId = Utils::Json::getString(d, "guild_id");
	gs.muted = Utils::Json::getBool(d, "muted");
	gs.muteEndTime = parseMuteEndTime(d);
	gs.messageNotifications = Utils::Json::getInt(d, "message_notifications", 3);
	gs.flags = Utils::Json::getInt(d, "flags", 0);
	gs.suppressEveryone = Utils::Json::getBool(d, "suppress_everyone");
	gs.suppressRoles = Utils::Json::getBool(d, "suppress_roles");

	parseChannelOverrides(d, gs.channelOverrides);
	if (!gs.guildId.empty()) {
		auto it = notificationSettings.find(gs.guildId);
		if (gs.muted && gs.muteEndTime.empty() && it != notificationSettings.end() && it->second.muted &&
		    !it->second.muteEndTime.empty()) {
			gs.muteEndTime = it->second.muteEndTime;
		}
		if (it != notificationSettings.end()) {
			for (auto &[chId, co] : gs.channelOverrides) {
				if (co.muted && co.muteEndTime.empty()) {
					auto coIt = it->second.channelOverrides.find(chId);
					if (coIt != it->second.channelOverrides.end() && coIt->second.muted &&
					    !coIt->second.muteEndTime.empty()) {
						co.muteEndTime = coIt->second.muteEndTime;
					}
				}
			}
		}
		Logger::log("[Gateway] Updated notification settings for guild %s", gs.guildId.c_str());
		notificationSettings[gs.guildId] = std::move(gs);
	}
}

void DiscordClient::handleUserSettingsUpdate(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (d.HasMember("status") && d["status"].IsString()) {
		std::string statusStr = d["status"].GetString();
		currentUser.status = stringToStatus(statusStr);
		Logger::log("[Gateway] Own status updated via USER_SETTINGS_UPDATE to %s", statusStr.c_str());
	}
	if (d.HasMember("custom_status")) {
		if (d["custom_status"].IsObject()) {
			currentUser.customStatus = Utils::Json::getString(d["custom_status"], "text");
		} else if (d["custom_status"].IsNull()) {
			currentUser.customStatus.clear();
		}
	}
}

void DiscordClient::handleSessionsReplace(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (d.IsArray()) {
		for (rapidjson::SizeType i = 0; i < d.Size(); i++) {
			const rapidjson::Value &s = d[i];
			if (Utils::Json::getString(s, "session_id") == sessionId) {
				std::string statusStr = Utils::Json::getString(s, "status");
				currentUser.status = stringToStatus(statusStr);
				Logger::log("[Gateway] Own status updated via SESSIONS_REPLACE to %s", statusStr.c_str());
				break;
			}
		}
	}
}

void DiscordClient::handleResumed() {
	Logger::log("[Gateway] Session Resumed");
	if (connectionCallback) {
		connectionCallback();
	}
}

void DiscordClient::handleMessageAck(const rapidjson::Value &d) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	std::string channelId = Utils::Json::getString(d, "channel_id");
	std::string messageId = Utils::Json::getString(d, "message_id");
	if (channelId.empty()) {
		return;
	}
	auto &rs = readStates[channelId];
	rs.channelId = channelId;
	if (!messageId.empty()) {
		// A manual ack may move the cursor backwards ("mark as unread").
		bool manual = Utils::Json::getBool(d, "manual");
		if (manual || UI::MessageUtils::isNewerSnowflake(messageId, rs.lastReadMessageId)) {
			rs.lastReadMessageId = messageId;
		}
	}
	int mentionCount = Utils::Json::getInt(d, "mention_count", -1);
	if (mentionCount >= 0) {
		rs.mentionCount = mentionCount;
	} else {
		rs.mentionCount = 0;
	}
	readStateDirtyChannelId = channelId;
	readStateDirty.store(true);
}

void DiscordClient::markChannelRead(const std::string &channelId, const std::string &messageId) {
	if (channelId.empty() || messageId.empty() || token.empty()) {
		return;
	}
	std::string storedToken;
	int lastViewed = 0;
	int flags = 0;
	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		auto &rs = readStates[channelId];
		rs.channelId = channelId;

		if (!UI::MessageUtils::isNewerSnowflake(messageId, rs.lastReadMessageId)) {
			return;
		}
		rs.lastReadMessageId = messageId;
		rs.mentionCount = 0;
		storedToken = rs.ackToken;
		readStateDirtyChannelId = channelId;
		readStateDirty.store(true);

		// last_viewed: days since 2015-01-01 (Discord epoch)
		lastViewed = static_cast<int>((time(nullptr) - 1420070400LL) / 86400);

		// Read state flags: 1=GUILD_CHANNEL, 2=THREAD (types 10/11/12)
		auto gIt = channelToGuildCache.find(channelId);
		if (gIt != channelToGuildCache.end() && !gIt->second.empty()) {
			flags |= 1;
			for (const auto &guild : guilds) {
				if (guild.id != gIt->second) {
					continue;
				}
				for (const auto &ch : guild.channels) {
					if (ch.id != channelId) {
						continue;
					}
					if (ch.type == 10 || ch.type == 11 || ch.type == 12) {
						flags |= 2;
					}
					break;
				}
				break;
			}
		}
	}

	std::string tokenJson = storedToken.empty() ? "null" : "\"" + storedToken + "\"";
	std::string body = "{\"token\":" + tokenJson + ",\"last_viewed\":" + std::to_string(lastViewed) +
	                   ",\"flags\":" + std::to_string(flags) + "}";
	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages/" + messageId + "/ack";
	Network::NetworkManager::getInstance().enqueue(
	    url, "POST", body, Network::RequestPriority::BACKGROUND,
	    [this, channelId](const Network::HttpResponse &resp) {
		    if (resp.success && resp.statusCode == 200 && !resp.body.empty()) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("token") && doc["token"].IsString()) {
				    std::string newToken = doc["token"].GetString();
				    if (!newToken.empty()) {
					    std::lock_guard<std::recursive_mutex> lock(clientMutex);
					    readStates[channelId].ackToken = newToken;
				    }
			    }
		    } else if (!resp.success || resp.statusCode != 200) {
			    Logger::log("[ACK] Channel %s mark failed: %d %s", channelId.c_str(), resp.statusCode,
			                resp.error.c_str());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::markChannelReadLatest(const std::string &channelId, const std::string &seenMessageId) {
	std::string lastMsgId = seenMessageId;
	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		const Channel *channel = getChannelPtr(channelId);
		if (channel && UI::MessageUtils::isNewerSnowflake(channel->last_message_id, lastMsgId)) {
			lastMsgId = channel->last_message_id;
		}
	}
	if (!lastMsgId.empty()) {
		markChannelRead(channelId, lastMsgId);
	}
}

void DiscordClient::markGuildRead(const std::string &guildId) {
	if (token.empty() || guildId.empty()) {
		return;
	}

	rapidjson::Document doc;
	doc.SetObject();
	auto &alloc = doc.GetAllocator();
	rapidjson::Value rsArray(rapidjson::kArrayType);

	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		for (const auto &guild : guilds) {
			if (guild.id != guildId) {
				continue;
			}
			for (const auto &ch : guild.channels) {
				if (ch.type == 2 || ch.type == 4 || ch.type == 13) {
					continue;
				}
				if (ch.last_message_id.empty()) {
					continue;
				}

				auto rsIt = readStates.find(ch.id);
				bool isUnread = (rsIt == readStates.end()) ||
				                UI::MessageUtils::isNewerSnowflake(ch.last_message_id, rsIt->second.lastReadMessageId);
				if (!isUnread) {
					continue;
				}

				rapidjson::Value item(rapidjson::kObjectType);
				item.AddMember("channel_id", rapidjson::Value(ch.id.c_str(), alloc), alloc);
				item.AddMember("message_id", rapidjson::Value(ch.last_message_id.c_str(), alloc), alloc);
				item.AddMember("read_state_type", 0, alloc);
				rsArray.PushBack(item, alloc);

				auto &rs = readStates[ch.id];
				rs.channelId = ch.id;
				rs.lastReadMessageId = ch.last_message_id;
				rs.mentionCount = 0;
			}
			break;
		}
		readStateDirty.store(true);
	}

	if (rsArray.Empty()) {
		return;
	}

	doc.AddMember("read_states", rsArray, alloc);
	rapidjson::StringBuffer buf;
	rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
	doc.Accept(writer);

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/read-states/ack-bulk", "POST", buf.GetString(),
	    Network::RequestPriority::INTERACTIVE,
	    [guildId](const Network::HttpResponse &resp) {
		    if (resp.success) {
			    Logger::log("[API] Guild %s marked as read", guildId.c_str());
		    } else {
			    Logger::log("[API] Failed to mark guild as read: %d %s", resp.statusCode, resp.error.c_str());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

User DiscordClient::parseUserObject(const rapidjson::Value &uObj) {
	User u;
	u.id = Utils::Json::getString(uObj, "id");
	u.username = Utils::Json::getString(uObj, "username");
	u.global_name = Utils::Json::getString(uObj, "global_name");
	u.avatar = Utils::Json::getString(uObj, "avatar");
	u.discriminator = Utils::Json::getString(uObj, "discriminator");
	u.bot = Utils::Json::getBool(uObj, "bot");
	return u;
}

Member DiscordClient::parseMemberObject(const rapidjson::Value &mObj, const std::string &userId) {
	Member member;
	member.user_id = userId;
	member.nickname = Utils::Json::getString(mObj, "nick");
	if (mObj.HasMember("user") && mObj["user"].IsObject()) {
		const rapidjson::Value &user = mObj["user"];
		member.username = Utils::Json::getString(user, "username");
		member.globalName = Utils::Json::getString(user, "global_name");
		member.avatar = Utils::Json::getString(user, "avatar");
	}
	if (mObj.HasMember("roles") && mObj["roles"].IsArray()) {
		const rapidjson::Value &roles = mObj["roles"];
		for (rapidjson::SizeType i = 0; i < roles.Size(); i++) {
			if (roles[i].IsString()) {
				member.role_ids.push_back(roles[i].GetString());
			}
		}
	}
	return member;
}

namespace {

constexpr int ATTACHMENT_FLAG_SPOILER = 1 << 3;
constexpr int SEPARATOR_SPACING_LARGE = 2;
constexpr int CHAT_INPUT_COMMAND_MESSAGE = 20;

bool hasArray(const rapidjson::Value &value, const char *key) { return value.HasMember(key) && value[key].IsArray(); }

bool hasObject(const rapidjson::Value &value, const char *key) { return value.HasMember(key) && value[key].IsObject(); }

bool isSpoiler(const rapidjson::Value &value) {
	return value.HasMember("spoiler") && value["spoiler"].IsBool() && value["spoiler"].GetBool();
}

std::string withQuery(const std::string &url, const char *query) {
	return url + (url.find('?') == std::string::npos ? "?" : "&") + query;
}

// Tenor keeps every rendition of a GIF under one id, and the last five
// characters of the id select the rendition. AAAAM is the 220px GIF.
std::string tenorGifUrl(const std::string &url) {
	constexpr size_t CODE_LENGTH = 5;
	const size_t host = url.find(".tenor.com/");
	if (host == std::string::npos) {
		return "";
	}
	size_t idStart = host + strlen(".tenor.com/");
	if (url.compare(idStart, 2, "m/") == 0) {
		idStart += 2;
	}
	const size_t idEnd = url.find('/', idStart);
	const size_t query = url.find_first_of("?#", idStart);
	const size_t pathEnd = (query == std::string::npos) ? url.size() : query;
	const size_t extension = url.rfind('.', pathEnd);
	if (idEnd == std::string::npos || idEnd - idStart <= CODE_LENGTH || extension == std::string::npos ||
	    extension < idEnd) {
		return "";
	}
	return url.substr(0, idEnd - CODE_LENGTH) + "AAAAM" + url.substr(idEnd, extension - idEnd) + ".gif";
}

// Convert Giphy mp4/webp/still URLs to Giphy's lightweight 200px animated GIF rendition.
std::string giphyGifUrl(const std::string &url) {
	const size_t host = url.find("giphy.com/");
	if (host == std::string::npos) {
		return "";
	}
	const size_t mediaPos = url.find("/media/", host);
	if (mediaPos != std::string::npos) {
		const size_t pathEnd = std::min({url.find('?', mediaPos), url.find('#', mediaPos), url.size()});
		const size_t lastSlash = url.rfind('/', pathEnd);
		if (lastSlash != std::string::npos && lastSlash > mediaPos + 6) {
			return url.substr(0, lastSlash + 1) + "200.gif";
		}
	}
	const size_t gifsPos = url.find("/gifs/", host);
	if (gifsPos != std::string::npos) {
		const size_t start = gifsPos + 6;
		size_t end = std::min({url.find('?', start), url.find('#', start), url.size()});
		while (end > start && url[end - 1] == '/') {
			end--;
		}
		if (end > start) {
			std::string slug = url.substr(start, end - start);
			size_t dash = slug.rfind('-');
			std::string id = (dash != std::string::npos && dash + 1 < slug.size()) ? slug.substr(dash + 1) : slug;
			if (!id.empty() && id.find('/') == std::string::npos) {
				return "https://media.giphy.com/media/" + id + "/200.gif";
			}
		}
	}
	return "";
}

// A gifv embed only points at video. The proxy transcodes on request, but its
// URLs are signed, so Tenor's own GIF rendition cannot go through it.
std::string gifvUrl(const Embed &embed, const rapidjson::Value &video) {
	const auto source = Utils::Json::getString(video, "url");
	for (const auto &candidate : {embed.thumbnail_url, source, embed.image_url, embed.url}) {
		std::string tenorUrl = tenorGifUrl(candidate);
		if (!tenorUrl.empty()) {
			return tenorUrl;
		}
		std::string giphyUrl = giphyGifUrl(candidate);
		if (!giphyUrl.empty()) {
			return giphyUrl;
		}
	}
	for (const auto &candidate : {source, embed.image_url, embed.image_proxy_url, embed.thumbnail_url}) {
		if (candidate.rfind("https://", 0) == 0 && Utils::Gif::hasGifPath(candidate)) {
			return candidate;
		}
	}
	const std::string proxyUrl = Utils::Json::getString(video, "proxy_url");
	if (proxyUrl.empty()) {
		return "";
	}
	return withQuery(proxyUrl, "format=gif");
}

} // namespace

Relationship DiscordClient::parseRelationshipObject(const rapidjson::Value &rObj) {
	Relationship rel;
	rel.id = Utils::Json::getString(rObj, "id");
	rel.type = Utils::Json::getInt(rObj, "type");
	if (rObj.HasMember("user") && rObj["user"].IsObject()) {
		rel.user = parseUserObject(rObj["user"]);
		if (rel.id.empty()) {
			rel.id = rel.user.id;
		}
	}
	return rel;
}

Embed DiscordClient::parseEmbedObject(const rapidjson::Value &eObj) {
	Embed embed;
	embed.title = Utils::Json::getString(eObj, "title");
	embed.description = Utils::Json::getString(eObj, "description");
	embed.url = Utils::Json::getString(eObj, "url");
	embed.type = Utils::Json::getString(eObj, "type");
	embed.color = Utils::Json::getInt(eObj, "color");
	embed.timestamp = Utils::Json::getString(eObj, "timestamp");
	if (eObj.HasMember("author") && eObj["author"].IsObject()) {
		embed.author_name = Utils::Json::getString(eObj["author"], "name");
		embed.author_icon_url = Utils::Json::getString(eObj["author"], "icon_url");
	}
	if (eObj.HasMember("footer") && eObj["footer"].IsObject()) {
		embed.footer_text = Utils::Json::getString(eObj["footer"], "text");
		embed.footer_icon_url = Utils::Json::getString(eObj["footer"], "icon_url");
	}
	if (eObj.HasMember("provider") && eObj["provider"].IsObject()) {
		embed.provider_name = Utils::Json::getString(eObj["provider"], "name");
	}
	if (eObj.HasMember("image") && eObj["image"].IsObject()) {
		const rapidjson::Value &img = eObj["image"];
		embed.image_url = Utils::Json::getString(img, "url");
		embed.image_proxy_url = Utils::Json::getString(img, "proxy_url");
		embed.image_width = Utils::Json::getInt(img, "width");
		embed.image_height = Utils::Json::getInt(img, "height");
	}
	if (eObj.HasMember("thumbnail") && eObj["thumbnail"].IsObject()) {
		const rapidjson::Value &thumb = eObj["thumbnail"];
		embed.thumbnail_url = Utils::Json::getString(thumb, "url");
		embed.thumbnail_proxy_url = Utils::Json::getString(thumb, "proxy_url");
		embed.thumbnail_width = Utils::Json::getInt(thumb, "width");
		embed.thumbnail_height = Utils::Json::getInt(thumb, "height");
	}
	if (eObj.HasMember("video") && eObj["video"].IsObject()) {
		const auto &video = eObj["video"];
		embed.video_url = Utils::Json::getString(video, "proxy_url");
		if (embed.video_url.empty()) {
			embed.video_url = Utils::Json::getString(video, "url");
		}
		if (embed.type == "gifv") {
			embed.gif_url = gifvUrl(embed, video);
		}
	}
	if (embed.url.rfind("https://klipy.com/gifs/", 0) == 0 ||
	    (embed.gif_url.empty() && embed.url.rfind("https://tenor.com/view/", 0) == 0)) {
		embed.gif_url = embed.url;
	}
	if (embed.gif_url.empty()) {
		std::string giphy = giphyGifUrl(embed.url);
		if (!giphy.empty()) {
			embed.gif_url = giphy;
		}
	}
	if (embed.gif_url.empty()) {
		for (const auto &candidate :
		     {embed.image_url, embed.image_proxy_url, embed.thumbnail_url, embed.thumbnail_proxy_url}) {
			if (!candidate.empty() && Utils::Gif::hasGifPath(candidate)) {
				embed.gif_url = candidate;
				break;
			}
		}
	}
	if (embed.video_url.empty() && embed.url.size() > 5 &&
	    embed.url.compare(embed.url.size() - 5, 5, ".gifv") == 0) {
		embed.video_url = embed.url.substr(0, embed.url.size() - 5) + ".mp4";
		embed.type = "gifv";
	}
	if (eObj.HasMember("fields") && eObj["fields"].IsArray()) {
		const rapidjson::Value &fields = eObj["fields"];
		for (rapidjson::SizeType f = 0; f < fields.Size() && f < 10; f++) {
			const rapidjson::Value &fObj = fields[f];
			EmbedField field;
			field.name = Utils::Json::getString(fObj, "name");
			field.value = Utils::Json::getString(fObj, "value");
			field.isInline = fObj.HasMember("inline") && fObj["inline"].IsBool() ? fObj["inline"].GetBool() : false;
			embed.fields.push_back(field);
		}
	}
	// A gifv shows as the GIF alone, so any text it carries would only bring the frame back.
	if (embed.isBareGif()) {
		embed.title.clear();
		embed.description.clear();
		embed.author_name.clear();
		embed.footer_text.clear();
		embed.provider_name.clear();
		embed.fields.clear();
	}
	return embed;
}

Attachment DiscordClient::parseAttachmentObject(const rapidjson::Value &aObj) {
	Attachment attachment;
	attachment.id = Utils::Json::getString(aObj, "id");
	attachment.filename = Utils::Json::getString(aObj, "filename");
	attachment.url = Utils::Json::getString(aObj, "url");
	attachment.proxy_url = Utils::Json::getString(aObj, "proxy_url");
	attachment.size = Utils::Json::getInt(aObj, "size");
	attachment.width = Utils::Json::getInt(aObj, "width");
	attachment.height = Utils::Json::getInt(aObj, "height");
	if (aObj.HasMember("duration_secs") && aObj["duration_secs"].IsNumber()) {
		attachment.durationSecs = aObj["duration_secs"].GetDouble();
	}
	attachment.waveform = Utils::Json::getString(aObj, "waveform");
	attachment.content_type = Utils::Json::getString(aObj, "content_type");
	// The prefix is how clients mark a spoiler on upload; the docs only describe the flag.
	attachment.spoiler =
	    (Utils::Json::getInt(aObj, "flags") & ATTACHMENT_FLAG_SPOILER) || attachment.filename.rfind("SPOILER_", 0) == 0;
	return attachment;
}

Emoji DiscordClient::parseEmojiObject(const rapidjson::Value &eObj) {
	Emoji emoji;
	emoji.id = Utils::Json::getString(eObj, "id");
	emoji.name = Utils::Json::getString(eObj, "name");
	emoji.animated = eObj.HasMember("animated") && eObj["animated"].IsBool() && eObj["animated"].GetBool();
	return emoji;
}

MessageControl DiscordClient::parseControl(const rapidjson::Value &component, bool hidden) {
	MessageControl control;
	control.type = Utils::Json::getInt(component, "type");
	control.customId = Utils::Json::getString(component, "custom_id");
	control.disabled = Utils::Json::getBool(component, "disabled");
	control.hidden = hidden;

	if (control.isButton()) {
		control.style = Utils::Json::getInt(component, "style");
		control.label = Utils::Json::getString(component, "label");
		control.url = Utils::Json::getString(component, "url");
		if (hasObject(component, "emoji")) {
			control.emoji = parseEmojiObject(component["emoji"]);
		}
		return control;
	}

	control.label = Utils::Json::getString(component, "placeholder");
	control.minValues = Utils::Json::getInt(component, "min_values", 1);
	control.maxValues = Utils::Json::getInt(component, "max_values", 1);

	if (hasArray(component, "options")) {
		for (const auto &item : component["options"].GetArray()) {
			SelectOption option;
			option.label = Utils::Json::getString(item, "label");
			option.value = Utils::Json::getString(item, "value");
			option.description = Utils::Json::getString(item, "description");
			if (hasObject(item, "emoji")) {
				option.emoji = parseEmojiObject(item["emoji"]);
			}
			if (Utils::Json::getBool(item, "default")) {
				control.chosen.push_back(option.value);
				control.chosenLabel += (control.chosenLabel.empty() ? "" : ", ") + option.label;
			}
			control.options.push_back(option);
		}
	}
	if (hasArray(component, "default_values")) {
		for (const auto &item : component["default_values"].GetArray()) {
			control.chosen.push_back(Utils::Json::getString(item, "id"));
		}
	}
	if (hasArray(component, "channel_types")) {
		for (const auto &item : component["channel_types"].GetArray()) {
			if (item.IsInt()) {
				control.channelTypes.push_back(item.GetInt());
			}
		}
	}
	return control;
}

ModalField DiscordClient::parseModalInput(const rapidjson::Value &component) {
	ModalField field;
	const int type = Utils::Json::getInt(component, "type");
	field.required = Utils::Json::getBool(component, "required", true);

	if (type == ComponentType::TEXT_INPUT) {
		field.control.type = ComponentType::TEXT_INPUT;
		field.control.style = Utils::Json::getInt(component, "style", 1);
		field.control.customId = Utils::Json::getString(component, "custom_id");
		field.label = Utils::Json::getString(component, "label");
		field.placeholder = Utils::Json::getString(component, "placeholder");
		field.value = Utils::Json::getString(component, "value");
		field.minLength = Utils::Json::getInt(component, "min_length", 0);
		field.maxLength = Utils::Json::getInt(component, "max_length", 4000);
		return field;
	}

	if (type == ComponentType::CHECKBOX) {
		field.control.type = ComponentType::CHECKBOX;
		field.control.customId = Utils::Json::getString(component, "custom_id");
		field.checked = Utils::Json::getBool(component, "default", false);
		field.required = false;
		return field;
	}

	field.control = parseControl(component, false);
	field.placeholder = field.control.label;
	if (type == ComponentType::RADIO_GROUP) {
		field.control.minValues = field.required ? 1 : 0;
		field.control.maxValues = 1;
	} else if (type == ComponentType::CHECKBOX_GROUP) {
		const int defaultMax = field.control.options.empty() ? 1 : (int)field.control.options.size();
		field.control.minValues = Utils::Json::getInt(component, "min_values", field.required ? 1 : 0);
		if (!field.required && !component.HasMember("min_values")) {
			field.control.minValues = 0;
		}
		field.control.maxValues = Utils::Json::getInt(component, "max_values", defaultMax);
	} else {
		const int minVals = Utils::Json::getInt(component, "min_values", field.required ? 1 : 0);
		field.control.minValues = field.required ? std::max(1, minVals) : 0;
	}
	return field;
}

void DiscordClient::parseComponents(const rapidjson::Value &components, Message &msg, std::vector<MessageBlock> &blocks,
                                    bool spoiler) {
	const auto addMedia = [&msg](const rapidjson::Value &media, bool hidden, bool image) {
		Attachment attachment = parseAttachmentObject(media);
		const std::string path = attachment.url.substr(0, attachment.url.find('?'));
		attachment.filename = path.substr(path.rfind('/') + 1);
		attachment.spoiler = attachment.spoiler || hidden;
		if (image && attachment.content_type.empty()) {
			attachment.content_type = "image/";
		}
		msg.attachments.push_back(attachment);
		return (int)msg.attachments.size() - 1;
	};
	const auto addText = [&msg](MessageBlock &block, const rapidjson::Value &display, bool hidden) {
		const std::string raw = Utils::Json::getString(display, "content");
		const std::string text = hidden ? "||" + raw + "||" : raw;
		block.text += (block.text.empty() ? "" : "\n") + UI::MessageUtils::formatMentions(text, msg);
		msg.content += (msg.content.empty() ? "" : "\n") + text;
	};

	for (rapidjson::SizeType c = 0; c < components.Size(); c++) {
		const rapidjson::Value &component = components[c];
		const int type = Utils::Json::getInt(component, "type");
		const bool hidden = spoiler || isSpoiler(component);

		MessageBlock block;
		block.spoiler = hidden;

		if (type == ComponentType::TEXT_DISPLAY) {
			addText(block, component, hidden);
		} else if (type == ComponentType::SECTION && hasArray(component, "components")) {
			for (const auto &display : component["components"].GetArray()) {
				addText(block, display, hidden);
			}
			if (hasObject(component, "accessory")) {
				const rapidjson::Value &accessory = component["accessory"];
				const int accessoryType = Utils::Json::getInt(accessory, "type");
				if (accessoryType == ComponentType::THUMBNAIL && hasObject(accessory, "media")) {
					block.thumbnail = addMedia(accessory["media"], hidden || isSpoiler(accessory), true);
				} else if (accessoryType == ComponentType::BUTTON) {
					block.controls.push_back(parseControl(accessory, hidden));
				}
			}
		} else if (type == ComponentType::ACTION_ROW && hasArray(component, "components")) {
			block.kind = MessageBlock::Kind::CONTROLS;
			for (const auto &control : component["components"].GetArray()) {
				block.controls.push_back(parseControl(control, hidden));
			}
		} else if (type == ComponentType::MEDIA_GALLERY && hasArray(component, "items")) {
			block.kind = MessageBlock::Kind::MEDIA;
			for (const auto &item : component["items"].GetArray()) {
				if (hasObject(item, "media")) {
					block.attachments.push_back(addMedia(item["media"], hidden || isSpoiler(item), true));
				}
			}
		} else if (type == ComponentType::FILE_DISPLAY && hasObject(component, "file")) {
			block.kind = MessageBlock::Kind::MEDIA;
			block.attachments.push_back(addMedia(component["file"], hidden, false));
			msg.attachments.back().filename = Utils::Json::getString(component, "name");
		} else if (type == ComponentType::SEPARATOR) {
			block.kind = MessageBlock::Kind::SEPARATOR;
			block.divider = Utils::Json::getBool(component, "divider", true);
			block.largeSpacing = Utils::Json::getInt(component, "spacing") == SEPARATOR_SPACING_LARGE;
		} else if (type == ComponentType::CONTAINER && hasArray(component, "components")) {
			block.kind = MessageBlock::Kind::CONTAINER;
			if (component.HasMember("accent_color") && component["accent_color"].IsInt()) {
				block.accentColor = component["accent_color"].GetInt();
			}
			parseComponents(component["components"], msg, block.children, hidden);
		} else {
			continue;
		}
		blocks.push_back(std::move(block));
	}
}

Message DiscordClient::parseSingleMessage(const rapidjson::Value &d) {
	Message msg;
	msg.id = Utils::Json::getString(d, "id");
	msg.content = Utils::Json::getString(d, "content");
	msg.timestamp = Utils::Json::getString(d, "timestamp");
	msg.edited_timestamp = Utils::Json::getString(d, "edited_timestamp");
	msg.channelId = Utils::Json::getString(d, "channel_id");
	msg.nonce = Utils::Json::getString(d, "nonce");
	msg.pinned = Utils::Json::getBool(d, "pinned");

	if (d.HasMember("author") && d["author"].IsObject()) {
		msg.author = parseUserObject(d["author"]);
	}

	if (d.HasMember("member") && d["member"].IsObject()) {
		msg.member = parseMemberObject(d["member"], msg.author.id);
	}

	if (d.HasMember("embeds") && d["embeds"].IsArray()) {
		const rapidjson::Value &embeds = d["embeds"];
		for (rapidjson::SizeType e = 0; e < embeds.Size(); e++) {
			msg.embeds.push_back(parseEmbedObject(embeds[e]));
		}
	}


	for (const auto &embed : msg.embeds) {
		if (embed.type != "poll_result") {
			continue;
		}
		msg.hasPollResult = true;
		for (const auto &field : embed.fields) {
			if (field.name == "poll_question_text") {
				msg.pollResult.question = field.value;
			} else if (field.name == "total_votes") {
				msg.pollResult.totalVotes = atoi(field.value.c_str());
			} else if (field.name == "victor_answer_text") {
				msg.pollResult.winnerText = field.value;
				msg.pollResult.hasWinner = true;
			} else if (field.name == "victor_answer_votes") {
				msg.pollResult.winnerVotes = atoi(field.value.c_str());
			} else if (field.name == "victor_answer_emoji_id") {
				msg.pollResult.winnerEmoji.id = field.value;
			} else if (field.name == "victor_answer_emoji_name") {
				msg.pollResult.winnerEmoji.name = field.value;
			}
		}
		msg.embeds.clear();
		break;
	}

	if (d.HasMember("attachments") && d["attachments"].IsArray()) {
		const rapidjson::Value &attachments = d["attachments"];
		for (rapidjson::SizeType a = 0; a < attachments.Size(); a++) {
			msg.attachments.push_back(parseAttachmentObject(attachments[a]));
		}
	}

	if (d.HasMember("sticker_items") && d["sticker_items"].IsArray()) {
		const rapidjson::Value &stickers = d["sticker_items"];
		for (rapidjson::SizeType s = 0; s < stickers.Size(); s++) {
			const rapidjson::Value &sObj = stickers[s];
			Sticker sticker;
			sticker.id = Utils::Json::getString(sObj, "id");
			sticker.name = Utils::Json::getString(sObj, "name");
			sticker.format_type = Utils::Json::getInt(sObj, "format_type", 1);
			msg.stickers.push_back(sticker);
		}
	} else if (d.HasMember("stickers") && d["stickers"].IsArray()) {
		const rapidjson::Value &stickers = d["stickers"];
		for (rapidjson::SizeType s = 0; s < stickers.Size(); s++) {
			const rapidjson::Value &sObj = stickers[s];
			Sticker sticker;
			sticker.id = Utils::Json::getString(sObj, "id");
			sticker.name = Utils::Json::getString(sObj, "name");
			sticker.format_type = Utils::Json::getInt(sObj, "format_type", 1);
			msg.stickers.push_back(sticker);
		}
	}

	if (d.HasMember("reactions") && d["reactions"].IsArray()) {
		const rapidjson::Value &reactions = d["reactions"];
		for (rapidjson::SizeType r = 0; r < reactions.Size(); r++) {
			const rapidjson::Value &rObj = reactions[r];
			Reaction reaction;
			reaction.count = Utils::Json::getInt(rObj, "count");
			reaction.me = rObj.HasMember("me") && rObj["me"].IsBool() ? rObj["me"].GetBool() : false;

			if (rObj.HasMember("emoji") && rObj["emoji"].IsObject()) {
				reaction.emoji = parseEmojiObject(rObj["emoji"]);
			}
			msg.reactions.push_back(reaction);
		}
	}

	if (d.HasMember("poll") && d["poll"].IsObject()) {
		const rapidjson::Value &pObj = d["poll"];
		msg.hasPoll = true;
		msg.poll.expiry = Utils::Json::getString(pObj, "expiry");
		msg.poll.allowMultiselect = Utils::Json::getBool(pObj, "allow_multiselect");
		if (pObj.HasMember("question") && pObj["question"].IsObject()) {
			msg.poll.question = Utils::Json::getString(pObj["question"], "text");
		}

		if (pObj.HasMember("answers") && pObj["answers"].IsArray()) {
			const rapidjson::Value &answers = pObj["answers"];
			for (rapidjson::SizeType i = 0; i < answers.Size(); i++) {
				const rapidjson::Value &aObj = answers[i];
				PollAnswer answer;
				answer.id = Utils::Json::getInt(aObj, "answer_id", (int)i + 1);
				if (aObj.HasMember("poll_media") && aObj["poll_media"].IsObject()) {
					const rapidjson::Value &mObj = aObj["poll_media"];
					answer.text = Utils::Json::getString(mObj, "text");
					if (mObj.HasMember("emoji") && mObj["emoji"].IsObject()) {
						answer.emoji = parseEmojiObject(mObj["emoji"]);
					}
				}
				msg.poll.answers.push_back(answer);
			}
		}

		if (pObj.HasMember("results") && pObj["results"].IsObject()) {
			const rapidjson::Value &rObj = pObj["results"];
			msg.poll.finalized = Utils::Json::getBool(rObj, "is_finalized");
			if (rObj.HasMember("answer_counts") && rObj["answer_counts"].IsArray()) {
				const rapidjson::Value &counts = rObj["answer_counts"];
				for (rapidjson::SizeType i = 0; i < counts.Size(); i++) {
					int id = Utils::Json::getInt(counts[i], "id");
					for (auto &answer : msg.poll.answers) {
						if (answer.id != id) {
							continue;
						}
						answer.count = Utils::Json::getInt(counts[i], "count");
						answer.meVoted = Utils::Json::getBool(counts[i], "me_voted");
						break;
					}
				}
			}
		}
	}

	if (d.HasMember("mentions") && d["mentions"].IsArray()) {
		const rapidjson::Value &mentions = d["mentions"];
		for (rapidjson::SizeType i = 0; i < mentions.Size(); i++) {
			msg.mentions.push_back(parseUserObject(mentions[i]));
		}
	}

	if (d.HasMember("mention_everyone") && d["mention_everyone"].IsBool()) {
		msg.mentionEveryone = d["mention_everyone"].GetBool();
	}

	if (d.HasMember("mention_roles") && d["mention_roles"].IsArray()) {
		const rapidjson::Value &roles = d["mention_roles"];
		for (rapidjson::SizeType i = 0; i < roles.Size(); i++) {
			if (roles[i].IsString()) {
				msg.mentionRoles.push_back(roles[i].GetString());
			}
		}
	}

	msg.type = Utils::Json::getInt(d, "type");

	msg.flags = Utils::Json::getInt(d, "flags");
	msg.applicationId = Utils::Json::getString(d, "application_id");

	if (hasArray(d, "components")) {
		if (msg.isComponentsV2()) {
			msg.attachments.clear();
		}
		parseComponents(d["components"], msg, msg.blocks, false);
	}

	const char *interactionKey = hasObject(d, "interaction_metadata") ? "interaction_metadata" : "interaction";
	if (hasObject(d, interactionKey)) {
		const rapidjson::Value &interaction = d[interactionKey];
		const std::string name = Utils::Json::getString(interaction, "name");
		if (!name.empty()) {
			msg.interactionName = msg.type == CHAT_INPUT_COMMAND_MESSAGE ? "/" + name : name;
		}
		if (hasObject(interaction, "user")) {
			const User user = parseUserObject(interaction["user"]);
			msg.interactionUser = user.global_name.empty() ? user.username : user.global_name;
		}
	}

	if (d.HasMember("message_snapshots") && d["message_snapshots"].IsArray()) {
		const rapidjson::Value &snapshots = d["message_snapshots"];
		if (snapshots.Size() > 0 && snapshots[0].HasMember("message") && snapshots[0]["message"].IsObject()) {
			msg.isForwarded = true;
			const rapidjson::Value &innerMsg = snapshots[0]["message"];
			if (msg.content.empty()) {
				msg.content = Utils::Json::getString(innerMsg, "content");
			}
			if (innerMsg.HasMember("author") && innerMsg["author"].IsObject()) {
				const rapidjson::Value &innerAuthor = innerMsg["author"];
				std::string gname = Utils::Json::getString(innerAuthor, "global_name");
				msg.originalAuthorName = gname.empty() ? Utils::Json::getString(innerAuthor, "username") : gname;
				msg.originalAuthorAvatar = Utils::Json::getString(innerAuthor, "avatar");
			}

			if (innerMsg.HasMember("embeds") && innerMsg["embeds"].IsArray()) {
				const rapidjson::Value &innerEmbeds = innerMsg["embeds"];
				for (rapidjson::SizeType e = 0; e < innerEmbeds.Size(); e++) {
					msg.embeds.push_back(parseEmbedObject(innerEmbeds[e]));
				}
			}

			if (innerMsg.HasMember("attachments") && innerMsg["attachments"].IsArray()) {
				const rapidjson::Value &innerAtts = innerMsg["attachments"];
				for (rapidjson::SizeType a = 0; a < innerAtts.Size(); a++) {
					msg.attachments.push_back(parseAttachmentObject(innerAtts[a]));
				}
			}
		}
	}

	if (d.HasMember("referenced_message") && d["referenced_message"].IsObject()) {
		const rapidjson::Value &refMsg = d["referenced_message"];
		msg.referencedMessageId = Utils::Json::getString(refMsg, "id");
		msg.referencedContent = Utils::Json::getString(refMsg, "content");
		if (refMsg.HasMember("author") && refMsg["author"].IsObject()) {
			const rapidjson::Value &refAuthor = refMsg["author"];
			std::string gname = Utils::Json::getString(refAuthor, "global_name");
			msg.referencedAuthorName = gname.empty() ? Utils::Json::getString(refAuthor, "username") : gname;

			bool hasRefMember = (refMsg.HasMember("member") && refMsg["member"].IsObject());
			Member refMember;
			bool foundMember = false;

			if (hasRefMember) {
				const rapidjson::Value &refMem = refMsg["member"];
				std::string nick = Utils::Json::getString(refMem, "nick");
				if (!nick.empty()) {
					msg.referencedAuthorNickname = nick;
				}

				if (refMem.HasMember("roles") && refMem["roles"].IsArray()) {
					const rapidjson::Value &roles = refMem["roles"];
					Member temp;
					temp.user_id = Utils::Json::getString(refAuthor, "id");
					for (rapidjson::SizeType i = 0; i < roles.Size(); i++) {
						if (roles[i].IsString()) {
							temp.role_ids.push_back(roles[i].GetString());
						}
					}
					std::string guildId = getGuildIdFromChannel(msg.channelId);
					if (!guildId.empty()) {
						msg.referencedAuthorColor = getRoleColor(guildId, temp);
					}
				}
				foundMember = true;
			}

			if (!foundMember) {
				std::string guildId = getGuildIdFromChannel(msg.channelId);
				std::string authorId = Utils::Json::getString(refAuthor, "id");
				if (!guildId.empty() && !authorId.empty()) {
					Member m = getMember(guildId, authorId);
					if (!m.user_id.empty()) {
						if (!m.nickname.empty()) {
							msg.referencedAuthorNickname = m.nickname;
						}
						msg.referencedAuthorColor = m.role_ids.empty() ? 0 : getRoleColor(guildId, m);
					}
				}
			}
		}
	}

	using Utils::Media::LinkKind;
	// Direct media links can arrive as text only, including when surrounded by a caption.
	constexpr int SUPPRESS_EMBEDS = 1 << 2;
	if (msg.content.find("https://") != std::string::npos) {
		for (const auto &link : Utils::Media::findLinks(msg.content)) {
			const bool gif = link.kind == LinkKind::GIF;
			if (gif && ((msg.flags & SUPPRESS_EMBEDS) || link.suppressPreview ||
			            !Utils::Media::trustedMediaHost(link.url))) {
				continue;
			}
			auto existing = std::find_if(msg.embeds.begin(), msg.embeds.end(), [&](const Embed &item) {
				return item.url == link.url || item.video_url == link.url || item.image_url == link.url ||
				       item.gif_url == link.url;
			});
			if (existing == msg.embeds.end()) {
				Embed embed;
				embed.url = link.url;
				embed.type = gif ? "gifv" : link.kind == LinkKind::AUDIO ? "audio" : "video";
				msg.embeds.push_back(std::move(embed));
				existing = std::prev(msg.embeds.end());
			}
			if (gif) {
				existing->gif_url = link.url;
			} else if (existing->video_url.empty()) {
				existing->video_url = link.url;
			}
		}
	}

	msg.displayContent = UI::MessageUtils::buildDisplayContent(msg);

	for (auto &embed : msg.embeds) {
		if (!embed.description.empty()) {
			embed.description = UI::MessageUtils::formatMentions(embed.description, msg);
		}
		for (auto &field : embed.fields) {
			if (!field.value.empty()) {
				field.value = UI::MessageUtils::formatMentions(field.value, msg);
			}
		}
	}

	return msg;
}

void DiscordClient::sendHeartbeat() {
	char buffer[128];
	uint64_t sequence = lastSequence.load();
	if (sequence != 0) {
		snprintf(buffer, sizeof(buffer), "{\"op\": 1, \"d\": %llu}", (unsigned long long)sequence);
	} else {
		snprintf(buffer, sizeof(buffer), "{\"op\": 1, \"d\": null}");
	}
	queueSend(buffer);
	Logger::log("[Gateway] Sent Heartbeat");
}

// The streamed READY only knows its guild count at the end, too late to show.
void DiscordClient::requestGuildCount() {
	expectedGuildCount.store(-1);
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/guilds", "GET", "", Network::RequestPriority::INTERACTIVE,
	    [this](const Network::HttpResponse &resp) {
		    if (!resp.success || resp.statusCode != 200) {
			    return;
		    }
		    Network::JsonInputStream stream(resp.body.data(), resp.body.size());
		    JsonPull p(stream);
		    if (!p.next() || p.token() != JsonPull::Token::START_ARRAY) {
			    return;
		    }
		    int count = 0;
		    while (p.skipValue()) {
			    count++;
		    }
		    if (p.ok()) {
			    expectedGuildCount.store(count);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::sendIdentify() {
	requestGuildCount();

	std::string json = "{"
	                   "\"op\": 2,"
	                   "\"d\": {"
	                   "\"token\": \"" +
	                   token +
	                   "\","
	                   "\"properties\": " +
	                   Network::clientProperties() +
	                   ","
	                   "\"compress\": false,"
	                   // LAZY_USER_NOTES | VERSIONED_READ_STATES | VERSIONED_USER_GUILD_SETTINGS
	                   "\"capabilities\": 13,"
	                   "\"large_threshold\": 50"
	                   "}"
	                   "}";
	queueSend(json);
	Logger::log("[Gateway] Sent Identify");
}

void DiscordClient::sendResume() {
	std::string resumeSessionId;
	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		resumeSessionId = sessionId;
	}
	uint64_t sequence = lastSequence.load();
	std::string json = "{"
	                   "\"op\": 6,"
	                   "\"d\": {"
	                   "\"token\": \"" +
	                   token +
	                   "\","
	                   "\"session_id\": \"" +
	                   resumeSessionId +
	                   "\","
	                   "\"seq\": " +
	                   std::to_string(sequence) +
	                   "}"
	                   "}";
	queueSend(json);
	Logger::log("[Gateway] Sent Resume (seq: %llu)", (unsigned long long)sequence);
}

void DiscordClient::handleInvalidSession(const rapidjson::Document &doc) {
	bool resumable = Utils::Json::getBool(doc, "d");
	Logger::log("[Gateway] Invalid Session. Resumable: %d", resumable);
	if (resumable) {
		sendResume();
	} else {
		invalidateSession();
		sendIdentify();
	}
}

void DiscordClient::handleReconnect() {
	Logger::log("[Gateway] Reconnect requested (Op 7)");
	// The socket belongs to the network thread.
	reconnectRequested = true;
}

void DiscordClient::fetchMessagesAsync(const std::string &channelId, int limit, MessagesCallback cb,
                                       const std::string &aroundId) {
	if (channelId.empty() || token.empty()) {
		if (cb) {
			cb({});
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages?limit=" + std::to_string(limit);
	if (!aroundId.empty()) {
		url += "&around=" + aroundId;
	}

	Network::NetworkManager::getInstance().enqueue(
	    url, "GET", "", Network::RequestPriority::INTERACTIVE,
	    [this, cb, channelId](const Network::HttpResponse &resp) {
		    std::vector<Message> messages;
		    if (resp.success && resp.statusCode == 200) {
			    messages = parseMessages(resp.body);
			    if (messages.empty()) {

				    Logger::log("Fetched 0 messages for channel %s. Body len: %zu", channelId.c_str(),
				                resp.body.size());
			    }
		    } else {
			    Logger::log("Failed to fetch messages for %s: Status %d", channelId.c_str(), resp.statusCode);
			    Logger::log("Response body: %s", resp.body.c_str());
		    }
		    if (cb) {
			    cb(messages);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::fetchMessagesBeforeAsync(const std::string &channelId, const std::string &beforeId, int limit,
                                             MessagesCallback cb) {
	if (channelId.empty() || token.empty() || beforeId.empty()) {
		if (cb) {
			cb({});
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages?limit=" + std::to_string(limit) +
	                  "&before=" + beforeId;

	Network::NetworkManager::getInstance().enqueue(
	    url, "GET", "", Network::RequestPriority::BACKGROUND,
	    [this, cb, channelId](const Network::HttpResponse &resp) {
		    std::vector<Message> messages;
		    if (resp.success && resp.statusCode == 200) {
			    messages = parseMessages(resp.body);
		    } else {
			    Logger::log("Failed to fetch older messages for %s: Status %d", channelId.c_str(), resp.statusCode);
		    }
		    if (cb) {
			    cb(messages);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::fetchMessage(const std::string &channelId, const std::string &messageId, SingleMessageCallback cb) {
	if (channelId.empty() || messageId.empty() || token.empty()) {
		if (cb) {
			cb(std::nullopt);
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages/" + messageId;

	Network::NetworkManager::getInstance().enqueue(url, "GET", "", Network::RequestPriority::INTERACTIVE,
	                                               [this, cb](const Network::HttpResponse &resp) {
		                                               if (resp.success && resp.statusCode == 200) {
			                                               rapidjson::Document doc;
			                                               doc.Parse(resp.body.c_str());
			                                               if (!doc.HasParseError() && doc.IsObject()) {
				                                               if (cb) {
					                                               cb(parseSingleMessage(doc));
				                                               }
				                                               return;
			                                               }
		                                               }
		                                               if (cb) {
			                                               cb(std::nullopt);
		                                               }
	                                               },
	                                               {{"Authorization", token}});
}

std::vector<Message> DiscordClient::parseMessages(const std::string &json) {
	std::vector<Message> messages;
	rapidjson::Document doc;

	if (json.empty()) {
		return messages;
	}
	std::string buffer = json;
	doc.ParseInsitu<rapidjson::kParseDefaultFlags | rapidjson::kParseInsituFlag>(&buffer[0]);

	if (!doc.HasParseError() && doc.IsArray()) {
		for (rapidjson::SizeType i = 0; i < doc.Size(); i++) {
			messages.push_back(parseSingleMessage(doc[i]));
		}
	}

	return messages;
}

Channel DiscordClient::getChannel(const std::string &channelId) {
	for (const auto &c : privateChannels) {
		if (c.id == channelId) {
			return c;
		}
	}
	for (const auto &g : guilds) {
		for (const auto &c : g.channels) {
			if (c.id == channelId) {
				return c;
			}
		}
	}
	return Channel();
}

const Channel *DiscordClient::getChannelPtr(const std::string &channelId) {
	for (const auto &c : privateChannels) {
		if (c.id == channelId) {
			return &c;
		}
	}
	for (const auto &g : guilds) {
		for (const auto &c : g.channels) {
			if (c.id == channelId) {
				return &c;
			}
		}
	}
	return nullptr;
}

Guild DiscordClient::getGuild(const std::string &guildId) {
	for (const auto &guild : guilds) {
		if (guild.id == guildId) {
			return guild;
		}
	}
	return Guild();
}

const Guild *DiscordClient::getGuildPtr(const std::string &guildId) { return findGuildLocked(guildId); }

Member DiscordClient::getMember(const std::string &guildId, const std::string &userId) {
	for (const auto &guild : guilds) {
		if (guild.id == guildId) {
			for (const auto &member : guild.members) {
				if (member.user_id == userId) {
					return member;
				}
			}
			break;
		}
	}
	return Member();
}

int DiscordClient::getRoleColor(const std::string &guildId, const Member &member) {
	if (member.role_ids.empty()) {
		return 0;
	}

	for (const auto &guild : guilds) {
		if (guild.id == guildId) {
			int highestPos = -1;
			int color = 0;

			for (const auto &roleId : member.role_ids) {
				for (const auto &role : guild.roles) {
					if (role.id == roleId && role.color != 0) {
						if (role.position > highestPos) {
							highestPos = role.position;
							color = role.color;
						}
					}
				}
			}
			return color;
		}
	}
	return 0;
}

int DiscordClient::getRoleColor(const std::string &guildId, const std::string &userId) {
	Member member = getMember(guildId, userId);
	if (!member.user_id.empty()) {
		return getRoleColor(guildId, member);
	}
	return 0;
}

std::string DiscordClient::getMemberDisplayName(const std::string &guildId, const std::string &userId,
                                                const User &user) {
	Member member = getMember(guildId, userId);

	if (!member.nickname.empty()) {
		return member.nickname;
	}
	if (!user.global_name.empty()) {
		return user.global_name;
	}
	return user.username;
}

std::string DiscordClient::getGuildIdFromChannel(const std::string &channelId) {
	if (channelId.empty()) {
		return "";
	}

	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		auto it = channelToGuildCache.find(channelId);
		if (it != channelToGuildCache.end()) {
			return it->second;
		}

		for (const auto &pc : privateChannels) {
			if (pc.id == channelId) {
				channelToGuildCache[channelId] = "DM";
				return "DM";
			}
		}

		for (const auto &guild : guilds) {
			for (const auto &channel : guild.channels) {
				if (channel.id == channelId) {
					channelToGuildCache[channelId] = guild.id;
					return guild.id;
				}
			}
		}
	}
	return "";
}

bool DiscordClient::parseGuildBody(const Network::HttpResponse &resp, Guild &guild) {
	if (!resp.success || resp.statusCode != 200) {
		return false;
	}
	Network::JsonInputStream stream(resp.body.data(), resp.body.size());
	JsonPull p(stream);
	return p.next() && p.token() == JsonPull::Token::START_OBJECT && parseGuildFields(p, guild, "", nullptr, true);
}

void DiscordClient::fetchGuildDetails(const std::string &guildId, std::function<void(bool)> cb) {
	// An unloaded guild gets its summary together with its channels.
	if (token.empty() || guildId.empty() || getGuildChannelsState(guildId) != GuildChannelsState::LOADED) {
		if (cb) {
			cb(false);
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/guilds/" + guildId + "?with_counts=true";

	Network::NetworkManager::getInstance().enqueue(url, "GET", "", Network::RequestPriority::INTERACTIVE,
	                                               [this, guildId, cb](Network::HttpResponse &resp) {
		                                               Guild details;
		                                               bool parsed = parseGuildBody(resp, details);
		                                               if (parsed) {
			                                               std::lock_guard<std::recursive_mutex> lock(clientMutex);
			                                               Guild *guild = findGuildLocked(guildId);
			                                               if (guild) {
				                                               applyGuildDetailsLocked(*guild, details);
			                                               }
		                                               }
		                                               if (cb) {
			                                               cb(parsed);
		                                               }
	                                               },
	                                               {{"Authorization", token}});
}

UserProfile DiscordClient::getUserProfile(const std::string &userId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	auto it = profileCache.find(userId);
	if (it != profileCache.end()) {
		return it->second;
	}
	return UserProfile();
}

void DiscordClient::fetchUserProfile(const std::string &userId) {
	if (token.empty() || userId.empty()) {
		return;
	}
	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		if (profileCache.count(userId)) {
			return;
		}
		profileCache[userId].userId = userId;
	}

	std::string url = "https://discord.com/api/v10/users/" + userId + "/profile?with_mutual_guilds=false";
	Network::NetworkManager::getInstance().enqueue(url, "GET", "", Network::RequestPriority::BACKGROUND,
	                                               [this, userId](const Network::HttpResponse &resp) {
		                                               if (!resp.success) {
			                                               return;
		                                               }
		                                               rapidjson::Document doc;
		                                               doc.Parse(resp.body.c_str());
		                                               if (doc.HasParseError() || !doc.IsObject()) {
			                                               return;
		                                               }

		                                               UserProfile profile;
		                                               profile.userId = userId;
		                                               profile.loaded = true;
		                                               if (doc.HasMember("user") && doc["user"].IsObject()) {
			                                               profile.bio = Utils::Json::getString(doc["user"], "bio");
		                                               }
		                                               if (doc.HasMember("user_profile") &&
		                                                   doc["user_profile"].IsObject()) {
			                                               const rapidjson::Value &up = doc["user_profile"];
			                                               profile.pronouns = Utils::Json::getString(up, "pronouns");
			                                               if (profile.bio.empty()) {
				                                               profile.bio = Utils::Json::getString(up, "bio");
			                                               }
		                                               }

		                                               std::lock_guard<std::recursive_mutex> lock(clientMutex);
		                                               profileCache[userId] = profile;
	                                               },
	                                               {{"Authorization", token}});
}

Message DiscordClient::parseSingleMessage(const std::string &json) {
	rapidjson::Document doc;
	std::string buffer = json;
	doc.ParseInsitu<rapidjson::kParseDefaultFlags | rapidjson::kParseInsituFlag>(&buffer[0]);

	if (doc.HasParseError() || !doc.IsObject()) {
		return Message();
	}

	return parseSingleMessage(doc);
}

uint64_t DiscordClient::calcBasePermissions(const Guild &guild, const std::string &userId,
                                            const std::vector<std::string> &memberRoleIds) {

	if (!userId.empty() && userId == guild.ownerId) {
		return ~0ULL;
	}

	uint64_t permissions = 0;

	for (const auto &role : guild.roles) {
		if (role.id == guild.id) {
			permissions |= role.permissions;
			break;
		}
	}

	for (const auto &roleId : memberRoleIds) {
		for (const auto &role : guild.roles) {
			if (role.id == roleId) {
				permissions |= role.permissions;
				break;
			}
		}
	}

	if (permissions & Permissions::ADMINISTRATOR) {
		return ~0ULL;
	}

	return permissions;
}

uint64_t DiscordClient::applyChannelOverwrites(uint64_t base, const Guild &guild, const Channel *parent,
                                               const Channel &channel, const std::string &userId,
                                               const std::vector<std::string> &memberRoleIds) {
	if (base & Permissions::ADMINISTRATOR) {
		return ~0ULL;
	}

	uint64_t perms = base;
	if (parent) {
		perms = computeOverwrites(perms, guild.id, userId, memberRoleIds, parent->permission_overwrites);
	}
	return computeOverwrites(perms, guild.id, userId, memberRoleIds, channel.permission_overwrites);
}

uint64_t DiscordClient::computeChannelPermissions(const Guild &guild, const Channel &channel, const std::string &userId,
                                                  const std::vector<std::string> &memberRoleIds) {
	const Channel *parent = nullptr;
	if (!channel.parent_id.empty()) {
		for (const auto &candidate : guild.channels) {
			if (candidate.id == channel.parent_id) {
				parent = &candidate;
				break;
			}
		}
	}
	return applyChannelOverwrites(calcBasePermissions(guild, userId, memberRoleIds), guild, parent, channel, userId,
	                              memberRoleIds);
}

uint64_t DiscordClient::computeOverwrites(uint64_t basePermissions, const std::string &guildId,
                                          const std::string &memberId, const std::vector<std::string> &memberRoleIds,
                                          const rapidjson::Value &channelObj) {

	std::vector<Overwrite> overwrites;

	if (channelObj.HasMember("permission_overwrites") && channelObj["permission_overwrites"].IsArray()) {
		const rapidjson::Value &ows = channelObj["permission_overwrites"];
		for (rapidjson::SizeType i = 0; i < ows.Size(); i++) {
			const rapidjson::Value &ow = ows[i];
			Overwrite o;
			o.id = Utils::Json::getString(ow, "id");
			o.type = Utils::Json::getInt(ow, "type");
			o.allow = Utils::Json::getUint64(ow, "allow");
			o.deny = Utils::Json::getUint64(ow, "deny");

			overwrites.push_back(o);
		}
	}

	return computeOverwrites(basePermissions, guildId, memberId, memberRoleIds, overwrites);
}

uint64_t DiscordClient::computeOverwrites(uint64_t basePermissions, const std::string &guildId,
                                          const std::string &memberId, const std::vector<std::string> &memberRoleIds,
                                          const std::vector<Overwrite> &overwrites) {

	if (basePermissions & Permissions::ADMINISTRATOR) {
		return ~0ULL;
	}

	uint64_t permissions = basePermissions;
	uint64_t everyoneAllow = 0, everyoneDeny = 0;
	uint64_t roleAllow = 0, roleDeny = 0;
	uint64_t memberAllow = 0, memberDeny = 0;
	bool hasMemberOverwrite = false;

	for (const auto &ow : overwrites) {
		if (ow.type == 0) {
			if (ow.id == guildId) {
				everyoneAllow = ow.allow;
				everyoneDeny = ow.deny;
			} else {
				for (const auto &rId : memberRoleIds) {
					if (rId == ow.id) {
						roleAllow |= ow.allow;
						roleDeny |= ow.deny;
						break;
					}
				}
			}
		} else if (ow.type == 1) {
			if (ow.id == memberId) {
				memberAllow = ow.allow;
				memberDeny = ow.deny;
				hasMemberOverwrite = true;
			}
		}
	}

	permissions &= ~everyoneDeny;
	permissions |= everyoneAllow;
	permissions &= ~roleDeny;
	permissions |= roleAllow;
	if (hasMemberOverwrite) {
		permissions &= ~memberDeny;
		permissions |= memberAllow;
	}

	return permissions;
}

void DiscordClient::sendMessage(const std::string &channelId, const std::string &content, SendMessageCallback cb,
                                const std::string &nonce) {
	postMessage(channelId, content, nonce, "", cb);
}

void DiscordClient::sendReply(const std::string &channelId, const std::string &content, const std::string &replyId,
                              SendMessageCallback cb, const std::string &nonce) {
	postMessage(channelId, content, nonce, replyId, cb);
}

void DiscordClient::sendAttachment(const std::string &channelId, const std::string &path,
                                   const std::string &caption, SendMessageCallback cb) {
	postMessage(channelId, caption, "", "", std::move(cb), path);
}

void DiscordClient::sendAttachments(const std::string &channelId, const std::vector<std::string> &paths,
                                    const std::string &caption, SendMessageCallback cb) {
	if (paths.empty()) {
		if (cb) {
			cb(Message(), false, 0);
		}
		return;
	}
	if (paths.size() == 1) {
		sendAttachment(channelId, paths[0], caption, std::move(cb));
		return;
	}
	if (token.empty() || channelId.empty()) {
		if (cb) {
			cb(Message(), false, 0);
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages";
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("content");
	writer.String(caption.c_str());
	writer.Key("nonce");
	writer.String(std::to_string(osGetTime()).c_str());
	writer.Key("tts");
	writer.Bool(false);
	writer.Key("flags");
	writer.Int(0);
	writer.EndObject();

	Network::HttpRequest request;
	request.url = std::move(url);
	request.method = "POST";
	request.body = s.GetString();
	request.headers = {{"Authorization", token},
	                   {"X-Context-Properties", "eyJsb2NhdGlvbiI6ImNoYXRfaW5wdXQifQ=="}};
	request.timeoutSeconds = 240;
	request.attachmentPaths = paths;
	if (request.attachmentPaths.size() > 4) {
		request.attachmentPaths.resize(4);
	}

	bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(request), Network::RequestPriority::BACKGROUND,
	    [this, cb](const Network::HttpResponse &resp) {
		    if (!resp.success || resp.statusCode >= 400) {
			    Logger::log("Failed to post multi-attachments: %d (%s)", (int)resp.statusCode, resp.error.c_str());
			    if (cb) {
				    cb(Message(), false, (int)resp.statusCode);
			    }
			    return;
		    }
		    if (cb) {
			    cb(parseSingleMessage(resp.body), true, (int)resp.statusCode);
		    }
	    });
	if (!queued && cb) {
		cb(Message(), false, 0);
	}
}

void DiscordClient::sendVoiceMessage(const std::string &channelId, const std::vector<uint8_t> &oggData,
                                     double durationSecs, const std::string &waveformBase64, SendMessageCallback cb) {
	if (token.empty() || channelId.empty() || oggData.empty()) {
		if (cb) {
			cb(Message(), false, 0);
		}
		return;
	}

	// Step 1: Request pre-signed upload URL from Discord
	rapidjson::StringBuffer reqBuf;
	rapidjson::Writer<rapidjson::StringBuffer> reqWriter(reqBuf);
	reqWriter.StartObject();
	reqWriter.Key("files");
	reqWriter.StartArray();
	reqWriter.StartObject();
	reqWriter.Key("filename");
	reqWriter.String("voice-message.ogg");
	reqWriter.Key("file_size");
	reqWriter.Uint64(oggData.size());
	reqWriter.Key("id");
	reqWriter.String("0");
	reqWriter.EndObject();
	reqWriter.EndArray();
	reqWriter.EndObject();

	std::string authToken = token;
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId + "/attachments", "POST", reqBuf.GetString(),
	    Network::RequestPriority::INTERACTIVE,
	    [this, channelId, oggData, durationSecs, waveformBase64, authToken, cb](const Network::HttpResponse &resp) {
		    if (!resp.success || resp.statusCode < 200 || resp.statusCode >= 300) {
			    if (cb) {
				    cb(Message(), false, (int)resp.statusCode);
			    }
			    return;
		    }
		    rapidjson::Document doc;
		    doc.Parse(resp.body.c_str());
		    std::string uploadUrl;
		    std::string uploadedFilename;
		    if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("attachments") &&
		        doc["attachments"].IsArray() && !doc["attachments"].Empty() && doc["attachments"][0].IsObject()) {
			    uploadUrl = Utils::Json::getString(doc["attachments"][0], "upload_url");
			    uploadedFilename = Utils::Json::getString(doc["attachments"][0], "upload_filename");
		    }
		    if (uploadUrl.empty() || uploadedFilename.empty()) {
			    if (cb) {
				    cb(Message(), false, 0);
			    }
			    return;
		    }

		    // Step 2: PUT Ogg/Opus binary to the pre-signed upload URL
		    Network::HttpRequest putReq;
		    putReq.url = uploadUrl;
		    putReq.method = "PUT";
		    putReq.body.assign(reinterpret_cast<const char *>(oggData.data()), oggData.size());
		    putReq.headers = {{"Content-Type", "audio/ogg"}};
		    putReq.timeoutSeconds = 120;

		    Network::NetworkManager::getInstance().enqueue(
		        std::move(putReq), Network::RequestPriority::BACKGROUND,
		        [this, channelId, uploadedFilename, durationSecs, waveformBase64, authToken,
		         cb](const Network::HttpResponse &putResp) {
			        if (!putResp.success || putResp.statusCode < 200 || putResp.statusCode >= 300) {
				        if (cb) {
					        cb(Message(), false, (int)putResp.statusCode);
				        }
				        return;
			        }

			        // Step 3: Post message with IS_VOICE_MESSAGE flag (1 << 13 = 8192)
			        rapidjson::StringBuffer msgBuf;
			        rapidjson::Writer<rapidjson::StringBuffer> w(msgBuf);
			        w.StartObject();
			        w.Key("flags");
			        w.Int(1 << 13);
			        w.Key("nonce");
			        w.String(std::to_string(osGetTime()).c_str());
			        w.Key("attachments");
			        w.StartArray();
			        w.StartObject();
			        w.Key("id");
			        w.String("0");
			        w.Key("filename");
			        w.String("voice-message.ogg");
			        w.Key("uploaded_filename");
			        w.String(uploadedFilename.c_str());
			        w.Key("duration_secs");
			        w.Double(durationSecs > 0.1 ? durationSecs : 0.1);
			        w.Key("waveform");
			        w.String(waveformBase64.c_str());
			        w.EndObject();
			        w.EndArray();
			        w.EndObject();

			        Network::NetworkManager::getInstance().enqueue(
			            "https://discord.com/api/v10/channels/" + channelId + "/messages", "POST", msgBuf.GetString(),
			            Network::RequestPriority::INTERACTIVE,
			            [this, cb](const Network::HttpResponse &msgResp) {
				            bool ok = msgResp.success && msgResp.statusCode >= 200 && msgResp.statusCode < 300;
				            if (cb) {
					            cb(ok ? parseSingleMessage(msgResp.body) : Message(), ok, (int)msgResp.statusCode);
				            }
			            },
			            {{"Authorization", authToken}, {"Content-Type", "application/json"}});
		        });
	    },
	    {{"Authorization", authToken}, {"Content-Type", "application/json"}});
}

static std::vector<GifResult> parseGifResultsArray(const rapidjson::Document &doc) {
	std::vector<GifResult> results;
	if (!doc.IsArray()) {
		return results;
	}
	for (const auto &item : doc.GetArray()) {
		if (!item.IsObject()) {
			continue;
		}
		auto url = Utils::Json::getString(item, "url");
		auto preview = Utils::Json::getString(item, "src");
		if (preview.empty()) {
			preview = Utils::Json::getString(item, "gif_src");
		}
		if (url.compare(0, 8, "https://") != 0 || url.find_first_of(" \r\n\t") != std::string::npos) {
			continue;
		}
		if (preview.rfind("https://static.klipy.com/", 0) != 0 &&
		    preview.rfind("https://static2.klipy.com/", 0) != 0 &&
		    preview.rfind("https://media.tenor.com/", 0) != 0 &&
		    preview.rfind("https://media1.tenor.com/", 0) != 0 &&
		    preview.rfind("https://media.giphy.com/", 0) != 0) {
			preview.clear();
		}
		results.push_back({Utils::Json::getString(item, "title"), std::move(url), std::move(preview)});
		if (results.size() == 20) {
			break;
		}
	}
	return results;
}

void DiscordClient::searchGifs(const std::string &query, std::function<void(std::vector<GifResult>, bool)> cb) {
	std::string locale = Config::getInstance().getLanguage();
	std::replace(locale.begin(), locale.end(), '_', '-');
	Network::HttpRequest request{
	    "https://discord.com/api/v10/gifs/search?media_format=tinygif&limit=20&locale=" + urlEncode(locale) +
	        "&q=" + urlEncode(query),
	    "GET", "", {}, HTTP_TIMEOUT_SECONDS, {}};
	bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(request), Network::RequestPriority::INTERACTIVE, [cb](const Network::HttpResponse &resp) {
		    rapidjson::Document doc;
		    if (resp.success) {
			    doc.Parse(resp.body.c_str());
		    }
		    auto results = parseGifResultsArray(doc);
		    cb(std::move(results), doc.IsArray());
	    });
	if (!queued) {
		cb({}, false);
	}
}

void DiscordClient::fetchTrendingGifs(std::function<void(std::vector<GifResult>, bool)> cb) {
	std::string locale = Config::getInstance().getLanguage();
	std::replace(locale.begin(), locale.end(), '_', '-');
	Network::HttpRequest request{
	    "https://discord.com/api/v10/gifs/trending-gifs?media_format=tinygif&limit=20&locale=" + urlEncode(locale),
	    "GET", "", {}, HTTP_TIMEOUT_SECONDS, {}};
	bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(request), Network::RequestPriority::INTERACTIVE, [cb](const Network::HttpResponse &resp) {
		    rapidjson::Document doc;
		    if (resp.success) {
			    doc.Parse(resp.body.c_str());
		    }
		    auto results = parseGifResultsArray(doc);
		    cb(std::move(results), doc.IsArray());
	    });
	if (!queued) {
		cb({}, false);
	}
}

void DiscordClient::fetchGuildEmojis(const std::string &guildId, std::function<void(std::vector<Emoji>, bool)> cb) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	const Guild *guild = getGuildPtr(guildId);
	if (!guild || token.empty()) {
		cb({}, false);
		return;
	}
	Network::HttpRequest request{"https://discord.com/api/v10/guilds/" + guildId + "/emojis",
	                             "GET", "", {{"Authorization", token}}, HTTP_TIMEOUT_SECONDS, {}};
	bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(request), Network::RequestPriority::INTERACTIVE,
	    [cb, roles = guild->myRoles](const Network::HttpResponse &resp) {
		    rapidjson::Document doc;
		    if (resp.success) {
			    doc.Parse(resp.body.c_str());
		    }
		    std::vector<Emoji> results;
		    if (doc.IsArray()) {
			    for (const auto &item : doc.GetArray()) {
				    if (!item.IsObject() || !Utils::Json::getBool(item, "available", true)) {
					    continue;
				    }
				    auto restriction = item.FindMember("roles");
				    if (restriction != item.MemberEnd() && restriction->value.IsArray() &&
				        !restriction->value.Empty()) {
					    const auto allowedRoles = restriction->value.GetArray();
					    if (std::none_of(allowedRoles.begin(), allowedRoles.end(), [&roles](const auto &role) {
						        return role.IsString() &&
						               std::find(roles.begin(), roles.end(), role.GetString()) != roles.end();
					        })) {
						    continue;
					    }
				    }
				    auto emoji = parseEmojiObject(item);
				    if (!emoji.name.empty() && !emoji.id.empty()) {
					    results.push_back(std::move(emoji));
				    }
			    }
			    std::sort(results.begin(), results.end(),
			              [](const Emoji &a, const Emoji &b) { return a.name < b.name; });
		    }
		    cb(std::move(results), doc.IsArray());
	    });
	if (!queued) {
		cb({}, false);
	}
}

void DiscordClient::fetchGuildStickers(const std::string &guildId,
                                       std::function<void(std::vector<Sticker>, bool)> cb) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (!getGuildPtr(guildId) || token.empty()) {
		cb({}, false);
		return;
	}
	Network::HttpRequest request{"https://discord.com/api/v10/guilds/" + guildId + "/stickers",
	                             "GET", "", {{"Authorization", token}}, HTTP_TIMEOUT_SECONDS, {}};
	const bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(request), Network::RequestPriority::INTERACTIVE, [cb](const Network::HttpResponse &resp) {
		    rapidjson::Document doc;
		    if (resp.success) {
			    doc.Parse(resp.body.c_str());
		    }
		    std::vector<Sticker> stickers;
		    if (doc.IsArray()) {
			    for (const auto &item : doc.GetArray()) {
				    if (!item.IsObject() || !Utils::Json::getBool(item, "available", true)) {
					    continue;
				    }
				    Sticker sticker{Utils::Json::getString(item, "id"), Utils::Json::getString(item, "name"),
				                    Utils::Json::getInt(item, "format_type", 1)};
				    if (!sticker.id.empty() && !sticker.name.empty()) {
					    stickers.push_back(std::move(sticker));
				    }
			    }
			    std::sort(stickers.begin(), stickers.end(),
			              [](const Sticker &a, const Sticker &b) { return a.name < b.name; });
		    }
		    cb(std::move(stickers), doc.IsArray());
	    });
	if (!queued) {
		cb({}, false);
	}
}

void DiscordClient::sendSticker(const std::string &channelId, const std::string &stickerId,
                                SendMessageCallback cb, const std::string &nonce) {
	postMessage(channelId, "", nonce, "", std::move(cb), "", stickerId);
}

void DiscordClient::postMessage(const std::string &channelId, const std::string &content, const std::string &nonce,
                                const std::string &replyId, SendMessageCallback cb, const std::string &attachmentPath,
                                const std::string &stickerId) {
	if (token.empty() || channelId.empty() || (content.empty() && attachmentPath.empty() && stickerId.empty())) {
		if (cb) {
			cb(Message(), false, 0);
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages";

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("content");
	writer.String(content.c_str());

	writer.Key("nonce");
	if (!nonce.empty()) {
		writer.String(nonce.c_str());
	} else {
		writer.String(std::to_string(osGetTime()).c_str());
	}

	if (!stickerId.empty()) {
		writer.Key("sticker_ids");
		writer.StartArray();
		writer.String(stickerId.c_str());
		writer.EndArray();
	}
	if (!replyId.empty()) {
		writer.Key("message_reference");
		writer.StartObject();
		writer.Key("message_id");
		writer.String(replyId.c_str());
		writer.EndObject();
	}

	writer.Key("tts");
	writer.Bool(false);
	writer.Key("flags");
	writer.Int(0);
	writer.EndObject();

	Network::HttpRequest request{std::move(url), "POST", s.GetString(),
	                             {{"Authorization", token},
	                              {"X-Context-Properties", "eyJsb2NhdGlvbiI6ImNoYXRfaW5wdXQifQ=="}},
	                             attachmentPath.empty() ? HTTP_TIMEOUT_SECONDS : 180, attachmentPath};
	bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(request), attachmentPath.empty() ? Network::RequestPriority::REALTIME
	                                               : Network::RequestPriority::BACKGROUND,
	    [this, cb](const Network::HttpResponse &resp) {
		    if (!resp.success || resp.statusCode >= 400) {
			    Logger::log("Failed to post message: %d (%s)", (int)resp.statusCode, resp.error.c_str());
			    if (cb) {
				    cb(Message(), false, (int)resp.statusCode);
			    }
			    return;
		    }
		    if (cb) {
			    cb(parseSingleMessage(resp.body), true, (int)resp.statusCode);
		    }
	    });
	if (!queued && cb) {
		cb(Message(), false, 0);
	}
}

void DiscordClient::sendMessageAsync(const std::string &channelId, const std::string &content, SuccessCallback cb) {
	if (token.empty() || channelId.empty() || content.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages";

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("content");
	writer.String(content.c_str());
	writer.Key("flags");
	writer.Int(0);
	writer.Key("nonce");
	writer.String(std::to_string(osGetTime()).c_str());
	writer.Key("tts");
	writer.Bool(false);
	writer.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    url, "POST", s.GetString(), Network::RequestPriority::REALTIME,
	    [cb](const Network::HttpResponse &resp) {
		    if (cb) {
			    cb(resp.success);
		    }
	    },
	    {{"Authorization", token}, {"X-Context-Properties", "eyJsb2NhdGlvbiI6ImNoYXRfaW5wdXQifQ=="}});
}

bool DiscordClient::editMessage(const std::string &channelId, const std::string &messageId,
                                const std::string &content) {
	if (token.empty() || channelId.empty() || messageId.empty() || content.empty()) {
		return false;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages/" + messageId;

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("content");
	writer.String(content.c_str());
	writer.EndObject();

	Network::HttpClient http;
	http.setAuthToken(token);

	Network::HttpResponse resp = http.patch(url, s.GetString());
	return resp.success;
}

void DiscordClient::editMessageAsync(const std::string &channelId, const std::string &messageId,
                                     const std::string &content, SuccessCallback cb) {
	if (token.empty() || channelId.empty() || messageId.empty() || content.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages/" + messageId;

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("content");
	writer.String(content.c_str());
	writer.EndObject();

	Network::NetworkManager::getInstance().enqueue(url, "PATCH", s.GetString(), Network::RequestPriority::INTERACTIVE,
	                                               [cb](const Network::HttpResponse &resp) {
		                                               if (cb) {
			                                               cb(resp.success);
		                                               }
	                                               },
	                                               {{"Authorization", token}});
}

struct ThreadFetchContext {
	std::vector<Channel> threads;
	struct OPInfo {
		std::string content;
		std::string authorId;
		std::string authorName;
		int authorColor = 0;
	};
	std::map<std::string, OPInfo> opInfos;
	int remaining = 2;
	std::mutex mutex;
};

void DiscordClient::fetchForumThreads(const std::string &channelId, ThreadsCallback cb) {
	if (token.empty() || channelId.empty()) {
		if (cb) {
			cb({});
		}
		return;
	}

	auto ctx = std::make_shared<ThreadFetchContext>();

	auto performFetch = [this, channelId, cb, ctx](bool archived) {
		std::string url = "https://discord.com/api/v10/channels/" + channelId +
		                  "/threads/search?archived=" + (archived ? "true" : "false") +
		                  "&sort_by=last_message_time&sort_order=desc&limit=25&"
		                  "offset=0";

		Network::NetworkManager::getInstance().enqueue(
		    url, "GET", "", Network::RequestPriority::INTERACTIVE,
		    [this, channelId, cb, ctx](const Network::HttpResponse &resp) {
			    {
				    std::lock_guard<std::mutex> lock(ctx->mutex);
				    ctx->remaining--;

				    if (resp.success) {
					    rapidjson::Document doc;
					    doc.Parse(resp.body.c_str());

					    if (!doc.HasParseError() && doc.IsObject()) {
						    std::string guildId = getGuildIdFromChannel(channelId);

						    if (doc.HasMember("threads") && doc["threads"].IsArray()) {
							    const rapidjson::Value &threadArray = doc["threads"];
							    for (rapidjson::SizeType i = 0; i < threadArray.Size(); i++) {
								    const rapidjson::Value &tObj = threadArray[i];
								    Channel t;
								    parseChannelObject(tObj, t);
								    if (!tObj.HasMember("type")) {
									    t.type = 11;
								    }
								    t.message_count = Utils::Json::getInt(tObj, "message_count");
								    t.owner_id = Utils::Json::getString(tObj, "owner_id");
								    t.viewable = true;
								    t.is_archived = false;
								    if (tObj.HasMember("thread_metadata") && tObj["thread_metadata"].IsObject()) {
									    t.is_archived = Utils::Json::getBool(tObj["thread_metadata"], "archived");
								    }

								    ctx->threads.push_back(t);
							    }
						    }

						    if (doc.HasMember("first_messages") && doc["first_messages"].IsArray()) {
							    const rapidjson::Value &msgs = doc["first_messages"];
							    for (rapidjson::SizeType i = 0; i < msgs.Size(); i++) {
								    const rapidjson::Value &mObj = msgs[i];
								    Message msg = parseSingleMessage(mObj);

								    ThreadFetchContext::OPInfo info;
								    info.content = msg.content;
								    info.authorId = msg.author.id;

								    if (info.content.empty()) {
									    if (mObj.HasMember("attachments") && mObj["attachments"].IsArray() &&
									        mObj["attachments"].Size() > 0) {
										    info.content = "[Image]";
									    } else if (mObj.HasMember("embeds") && mObj["embeds"].IsArray() &&
									               mObj["embeds"].Size() > 0) {
										    info.content = "[Embed]";
									    }
								    }

								    if (!msg.author.id.empty()) {
									    if (!msg.member.nickname.empty()) {
										    info.authorName = msg.member.nickname;
									    } else {
										    info.authorName = getMemberDisplayName(guildId, msg.author.id, msg.author);
									    }

									    info.authorColor = getRoleColor(guildId, msg.member);
									    if (info.authorColor == 0) {
										    info.authorColor = getRoleColor(guildId, msg.author.id);
									    }
								    }

								    if (!msg.channelId.empty()) {
									    ctx->opInfos[msg.channelId] = info;
								    }
							    }
						    }
					    }
				    }
			    }

			    if (ctx->remaining == 0) {

				    for (auto &t : ctx->threads) {
					    if (ctx->opInfos.count(t.id)) {
						    const auto &info = ctx->opInfos[t.id];
						    t.op_content = info.content;
						    t.owner_id = info.authorId;
						    t.owner_name = info.authorName;
						    t.owner_color = info.authorColor;
					    }
				    }

				    std::string guildId = getGuildIdFromChannel(channelId);
				    if (!guildId.empty()) {
					    std::lock_guard<std::recursive_mutex> lock(clientMutex);
					    Guild *guild = findGuildLocked(guildId);
					    if (guild && guild->channelsLoaded) {
						    for (const auto &t : ctx->threads) {
							    bool exists = false;
							    for (const auto &existing : guild->channels) {
								    if (existing.id == t.id) {
									    exists = true;
									    break;
								    }
							    }
							    if (!exists) {
								    guild->channels.push_back(t);
							    }
						    }
					    }
				    }

				    if (cb) {
					    cb(ctx->threads);
				    }
			    }
		    },
		    {{"Authorization", token}});
	};

	performFetch(false);
	performFetch(true);
}

void DiscordClient::hasArchivedThreads(const std::string &channelId, std::function<void(bool)> cb) {
	if (token.empty() || channelId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId +
	                  "/threads/search?archived=true&sort_by=last_message_time&sort_order=desc&limit=1&offset=0";

	Network::NetworkManager::getInstance().enqueue(url, "GET", "", Network::RequestPriority::INTERACTIVE,
	                                               [cb](const Network::HttpResponse &resp) {
		                                               bool found = false;
		                                               if (resp.success) {
			                                               rapidjson::Document doc;
			                                               doc.Parse(resp.body.c_str());
			                                               found = !doc.HasParseError() && doc.IsObject() &&
			                                                       doc.HasMember("threads") &&
			                                                       doc["threads"].IsArray() && !doc["threads"].Empty();
		                                               }
		                                               if (cb) {
			                                               cb(found);
		                                               }
	                                               },
	                                               {{"Authorization", token}});
}

bool DiscordClient::deleteMessage(const std::string &channelId, const std::string &messageId) {
	if (token.empty() || channelId.empty() || messageId.empty()) {
		return false;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages/" + messageId;

	Network::HttpClient http;
	http.setAuthToken(token);

	Network::HttpResponse resp = http.del(url);
	return resp.success;
}

void DiscordClient::deleteMessageAsync(const std::string &channelId, const std::string &messageId, SuccessCallback cb) {
	if (token.empty() || channelId.empty() || messageId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}

	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages/" + messageId;

	Network::NetworkManager::getInstance().enqueue(url, "DELETE", "", Network::RequestPriority::REALTIME,
	                                               [cb](const Network::HttpResponse &resp) {
		                                               if (cb) {
			                                               cb(resp.success);
		                                               }
	                                               },
	                                               {{"Authorization", token}});
}

void DiscordClient::exchangeTicketForToken(const std::string &ticket, TokenCallback cb) {
	Logger::log("[DiscordClient] Exchanging ticket for token");

	rapidjson::Document doc;
	doc.SetObject();
	doc.AddMember("ticket", rapidjson::Value(ticket.c_str(), doc.GetAllocator()), doc.GetAllocator());

	postUnauthenticated("/users/@me/remote-auth/login", encodeJson(doc), [cb](Network::HttpResponse &resp) {
		if (!resp.success) {
			Logger::log("[DiscordClient] Token exchange failed: %d", resp.statusCode);
			Logger::log("[DiscordClient] Response body: %s", resp.body.c_str());
			if (cb) {
				cb("");
			}
			return;
		}

		rapidjson::Document doc;
		doc.Parse(resp.body.c_str());

		if (doc.HasParseError() || !doc.IsObject()) {
			Logger::log("[DiscordClient] Failed to parse token response");
			if (cb) {
				cb("");
			}
			return;
		}

		std::string token = Utils::Json::getString(doc, "encrypted_token");
		Logger::log("[DiscordClient] Token received (len %zu)", token.size());

		if (cb) {
			cb(token);
		}
	});
}

// Until login completes, requests carry a fingerprint from Get Experiment Assignments.
void DiscordClient::postUnauthenticated(const std::string &path, const std::string &body,
                                        std::function<void(Network::HttpResponse &)> cb) {
	auto post = [path, body, cb](const std::string &fingerprint) {
		std::map<std::string, std::string> headers = {{"Content-Type", "application/json"}};
		if (!fingerprint.empty()) {
			headers["X-Fingerprint"] = fingerprint;
		}
		Network::NetworkManager::getInstance().enqueue("https://discord.com/api/v10" + path, "POST", body,
		                                               Network::RequestPriority::INTERACTIVE, cb, headers);
	};

	std::string known;
	{
		std::lock_guard<std::mutex> lock(fingerprintMutex);
		known = fingerprint;
	}
	if (!known.empty()) {
		post(known);
		return;
	}

	auto onExperiments = [this, post](Network::HttpResponse &resp) {
		std::string received;
		if (resp.statusCode == 200) {
			rapidjson::Document doc;
			doc.Parse(resp.body.c_str());
			if (!doc.HasParseError() && doc.IsObject()) {
				received = Utils::Json::getString(doc, "fingerprint");
			}
		}
		{
			std::lock_guard<std::mutex> lock(fingerprintMutex);
			if (fingerprint.empty()) {
				fingerprint = received;
			}
			received = fingerprint;
		}
		post(received);
	};
	// Only three valid fingerprints are issued per IP every two minutes, so one serves the whole run.
	Network::NetworkManager::getInstance().enqueue("https://discord.com/api/v10/experiments", "GET", "",
	                                               Network::RequestPriority::INTERACTIVE, onExperiments);
}

void DiscordClient::requestMembers(const std::string &guildId, const std::vector<std::string> &userIds) {
	if (guildId.empty() || userIds.empty() || guildId == "DM") {
		return;
	}

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("op");
	writer.Int(8);
	writer.Key("d");
	writer.StartObject();
	writer.Key("guild_id");
	writer.String(guildId.c_str());
	writer.Key("user_ids");
	writer.StartArray();
	// The gateway caps a request at 100 IDs.
	for (size_t i = 0; i < userIds.size() && i < 100; i++) {
		writer.String(userIds[i].c_str());
	}
	writer.EndArray();
	writer.EndObject();
	writer.EndObject();

	queueSend(s.GetString());
	Logger::log("[Gateway] Requested %zu members for guild %s", userIds.size(), guildId.c_str());
}

void DiscordClient::applyVoiceMemberName(const std::string &userId, const Member &member) {
	voiceNameLookups.erase(userId);

	std::string name =
	    !member.nickname.empty() ? member.nickname : (!member.globalName.empty() ? member.globalName : member.username);
	if (name.empty()) {
		return;
	}

	auto it = voiceChannelByUser.find(userId);
	if (it == voiceChannelByUser.end()) {
		return;
	}
	for (auto &p : voiceParticipants[it->second]) {
		if (p.userId == userId) {
			p.name = name;
			p.avatar = member.avatar;
			AvatarCache::getInstance().prefetchAvatar(userId, p.avatar, "0");
			break;
		}
	}
}

void DiscordClient::handleGuildMembersChunk(const rapidjson::Value &d) {
	std::string guildId = Utils::Json::getString(d, "guild_id");
	if (guildId.empty() || !d.HasMember("members") || !d["members"].IsArray()) {
		return;
	}

	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	for (auto &g : guilds) {
		if (g.id != guildId) {
			continue;
		}

		for (const auto &mObj : d["members"].GetArray()) {
			if (!mObj.IsObject() || !mObj.HasMember("user") || !mObj["user"].IsObject()) {
				continue;
			}
			std::string uid = Utils::Json::getString(mObj["user"], "id");
			if (uid.empty()) {
				continue;
			}

			Member member = parseMemberObject(mObj, uid);
			auto stIt = userStatuses.find(uid);
			if (stIt != userStatuses.end()) {
				member.status = stIt->second;
			}
			auto csIt = userCustomStatuses.find(uid);
			if (csIt != userCustomStatuses.end()) {
				member.customStatus = csIt->second;
			}
			bool found = false;
			for (auto &m : g.members) {
				if (m.user_id == uid) {
					m = member;
					found = true;
					break;
				}
			}
			if (!found) {
				g.members.push_back(member);
			}

			applyVoiceMemberName(uid, member);
		}
		if (d.HasMember("presences") && d["presences"].IsArray()) {
			for (const auto &pr : d["presences"].GetArray()) {
				if (!pr.IsObject() || !pr.HasMember("user") || !pr["user"].IsObject()) {
					continue;
				}
				std::string uid = Utils::Json::getString(pr["user"], "id");
				if (uid.empty()) {
					continue;
				}
				UserStatus st = stringToStatus(Utils::Json::getString(pr, "status"));
				userStatuses[uid] = st;
				std::string customText;
				if (pr.HasMember("activities") && pr["activities"].IsArray()) {
					for (const auto &act : pr["activities"].GetArray()) {
						if (act.IsObject() && Utils::Json::getInt(act, "type") == 4) {
							customText = Utils::Json::getString(act, "state");
							break;
						}
					}
					userCustomStatuses[uid] = customText;
				}
				for (auto &m : g.members) {
					if (m.user_id == uid) {
						m.status = st;
						m.customStatus = customText;
						break;
					}
				}
			}
		}
		break;
	}

	guildDataDirty.store(true);
}

void DiscordClient::performLogin(const std::string &login, const std::string &password, bool undelete,
                                 LoginCallback cb) {
	rapidjson::Document d;
	d.SetObject();
	rapidjson::Document::AllocatorType &allocator = d.GetAllocator();

	d.AddMember("login", rapidjson::Value(login.c_str(), allocator), allocator);
	d.AddMember("password", rapidjson::Value(password.c_str(), allocator), allocator);
	d.AddMember("undelete", undelete, allocator);
	d.AddMember("login_source", rapidjson::Value(), allocator);
	d.AddMember("gift_code_sku_id", rapidjson::Value(), allocator);

	postUnauthenticated("/auth/login", encodeJson(d), [cb](Network::HttpResponse &resp) {
		LoginResult result;
		rapidjson::Document doc;
		doc.Parse(resp.body.c_str());
		const bool parsed = !doc.HasParseError() && doc.IsObject();

		if (resp.statusCode == 200 && parsed) {
			if (Utils::Json::getBool(doc, "mfa")) {
				result.mfaRequired = true;
				result.ticket = Utils::Json::getString(doc, "ticket");
				result.loginInstanceId = Utils::Json::getString(doc, "login_instance_id");
				result.totp = Utils::Json::getBool(doc, "totp");
				result.sms = Utils::Json::getBool(doc, "sms");
			} else {
				result.token = Utils::Json::getString(doc, "token");
				result.success = !result.token.empty();
				if (!result.success) {
					result.error = "Unknown response format";
				}
			}
		} else if (resp.statusCode == 200) {
			result.error = "Response parse error";
		} else if (parsed && doc.HasMember("captcha_key")) {
			result.error = "CAPTCHA required. Please use QR code login.";
		} else if (parsed && doc.HasMember("suspended_user_token")) {
			result.error = Core::I18n::getInstance().get("login.error.suspended");
		} else {
			result.errorCode = parsed ? Utils::Json::getInt(doc, "code") : 0;
			result.error = apiErrorMessage(doc, "Login", resp.statusCode);
		}

		if (cb) {
			cb(result);
		}
	});
}

void DiscordClient::submitMFA(const std::string &method, const std::string &ticket, const std::string &loginInstanceId,
                              const std::string &code, LoginCallback cb) {
	rapidjson::Document d;
	d.SetObject();
	rapidjson::Document::AllocatorType &allocator = d.GetAllocator();

	d.AddMember("code", rapidjson::Value(code.c_str(), allocator), allocator);
	d.AddMember("ticket", rapidjson::Value(ticket.c_str(), allocator), allocator);
	if (!loginInstanceId.empty()) {
		d.AddMember("login_instance_id", rapidjson::Value(loginInstanceId.c_str(), allocator), allocator);
	}
	d.AddMember("login_source", rapidjson::Value(), allocator);
	d.AddMember("gift_code_sku_id", rapidjson::Value(), allocator);

	postUnauthenticated("/auth/mfa/" + method, encodeJson(d), [cb](Network::HttpResponse &resp) {
		LoginResult result;
		rapidjson::Document doc;
		doc.Parse(resp.body.c_str());
		const bool parsed = !doc.HasParseError() && doc.IsObject();

		if (resp.statusCode == 200 && parsed) {
			result.token = Utils::Json::getString(doc, "token");
			result.success = !result.token.empty();
			if (!result.success) {
				result.error = "No token in MFA response";
			}
		} else if (parsed && doc.HasMember("suspended_user_token")) {
			result.error = Core::I18n::getInstance().get("login.error.suspended");
		} else {
			result.error = apiErrorMessage(doc, "MFA", resp.statusCode);
		}

		if (cb) {
			cb(result);
		}
	});
}

void DiscordClient::sendMfaSms(const std::string &ticket, MfaSmsCallback cb) {
	rapidjson::Document d;
	d.SetObject();
	d.AddMember("ticket", rapidjson::Value(ticket.c_str(), d.GetAllocator()), d.GetAllocator());

	postUnauthenticated("/auth/mfa/sms/send", encodeJson(d), [cb](Network::HttpResponse &resp) {
		rapidjson::Document doc;
		doc.Parse(resp.body.c_str());
		if (resp.statusCode == 200 && !doc.HasParseError() && doc.IsObject()) {
			cb(true, Utils::Json::getString(doc, "phone"));
		} else {
			cb(false, apiErrorMessage(doc, "SMS", resp.statusCode));
		}
	});
}

void DiscordClient::authorizeLoginByPhone(const std::string &phone, const std::string &code, ErrorCallback cb) {
	rapidjson::Document d;
	d.SetObject();
	rapidjson::Document::AllocatorType &allocator = d.GetAllocator();
	d.AddMember("phone", rapidjson::Value(phone.c_str(), allocator), allocator);
	d.AddMember("code", rapidjson::Value(code.c_str(), allocator), allocator);

	postUnauthenticated("/phone-verifications/verify", encodeJson(d), [this, cb](Network::HttpResponse &resp) {
		rapidjson::Document doc;
		doc.Parse(resp.body.c_str());
		std::string token;
		if (resp.statusCode == 200 && !doc.HasParseError() && doc.IsObject()) {
			token = Utils::Json::getString(doc, "token");
		}
		if (token.empty()) {
			cb(apiErrorMessage(doc, "Phone verification", resp.statusCode));
			return;
		}

		rapidjson::Document authorize;
		authorize.SetObject();
		authorize.AddMember("token", rapidjson::Value(token.c_str(), authorize.GetAllocator()),
		                    authorize.GetAllocator());
		postUnauthenticated("/auth/authorize-ip", encodeJson(authorize), [cb](Network::HttpResponse &resp) {
			if (resp.statusCode == 204) {
				cb("");
				return;
			}
			rapidjson::Document doc;
			doc.Parse(resp.body.c_str());
			cb(apiErrorMessage(doc, "IP authorization", resp.statusCode));
		});
	});
}

void DiscordClient::revokeToken(const std::string &token) {
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/auth/logout", "POST", "{}", Network::RequestPriority::INTERACTIVE,
	    [](const Network::HttpResponse &resp) { Logger::log("[DiscordClient] Logout: %d", resp.statusCode); },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::sendLazyRequest(const std::string &guildId, const std::string &channelId) {
	if (guildId.empty() || channelId.empty() || guildId == "DM") {
		return;
	}

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("op");
	writer.Int(14);
	writer.Key("d");
	writer.StartObject();

	writer.Key("guild_id");
	writer.String(guildId.c_str());

	writer.Key("typing");
	writer.Bool(true);
	writer.Key("threads");
	writer.Bool(true);
	writer.Key("activities");
	writer.Bool(true);

	writer.Key("members");
	writer.StartArray();
	writer.EndArray();

	writer.Key("channels");
	writer.StartObject();
	writer.Key(channelId.c_str());
	writer.StartArray();
	writer.StartArray();
	writer.Int(0);
	writer.Int(99);
	writer.EndArray();
	writer.EndArray();
	writer.EndObject();

	writer.EndObject();
	writer.EndObject();

	std::string json = s.GetString();
	queueSend(json);
	Logger::log("[Gateway] Sent Lazy Request (Op 14) for Guild %s Channel %s", guildId.c_str(), channelId.c_str());
}

void DiscordClient::clearVoiceParticipant(const std::string &userId) {
	auto prev = voiceChannelByUser.find(userId);
	if (prev == voiceChannelByUser.end()) {
		return;
	}

	auto &list = voiceParticipants[prev->second];
	for (auto it = list.begin(); it != list.end(); ++it) {
		if (it->userId == userId) {
			list.erase(it);
			break;
		}
	}
	if (list.empty()) {
		voiceParticipants.erase(prev->second);
	}
	voiceChannelByUser.erase(prev);
}

void DiscordClient::applyVoiceState(const rapidjson::Value &state, const std::string &guildId) {
	std::string uid = Utils::Json::getString(state, "user_id");
	if (uid.empty()) {
		return;
	}

	clearVoiceParticipant(uid);

	if (!state.HasMember("channel_id") || !state["channel_id"].IsString()) {
		return;
	}
	std::string channelId = state["channel_id"].GetString();

	VoiceParticipant p;
	p.userId = uid;
	p.guildId = guildId;
	p.selfMute = Utils::Json::getBool(state, "self_mute");
	p.selfDeaf = Utils::Json::getBool(state, "self_deaf");
	p.mute = Utils::Json::getBool(state, "mute");
	p.deaf = Utils::Json::getBool(state, "deaf");

	// The gateway guild object omits `member`, so a state seen at GUILD_CREATE
	// only carries the user ID and has to be resolved against the member list.
	if (state.HasMember("member") && state["member"].IsObject()) {
		const rapidjson::Value &member = state["member"];
		p.name = Utils::Json::getString(member, "nick");
		if (member.HasMember("user") && member["user"].IsObject()) {
			const rapidjson::Value &user = member["user"];
			p.avatar = Utils::Json::getString(user, "avatar");
			if (p.name.empty()) {
				p.name = Utils::Json::getString(user, "global_name");
			}
			if (p.name.empty()) {
				p.name = Utils::Json::getString(user, "username");
			}
		}
	} else if (!guildId.empty()) {
		for (const auto &g : guilds) {
			if (g.id != guildId) {
				continue;
			}
			for (const auto &m : g.members) {
				if (m.user_id != uid) {
					continue;
				}
				p.name = !m.nickname.empty() ? m.nickname : (!m.globalName.empty() ? m.globalName : m.username);
				p.avatar = m.avatar;
				break;
			}
			break;
		}
	}

	if (p.name.empty()) {
		if (uid == currentUser.id) {
			p.name = currentUser.global_name.empty() ? currentUser.username : currentUser.global_name;
			p.avatar = currentUser.avatar;
		} else {
			for (const auto &pc : privateChannels) {
				if (pc.id != channelId) {
					continue;
				}
				for (const auto &r : pc.recipients) {
					if (r.id == uid) {
						p.name = r.global_name.empty() ? r.username : r.global_name;
						p.avatar = r.avatar;
						break;
					}
				}
				break;
			}
		}
	}

	// resolveVoiceNames() replaces this once the user looks at that guild.
	if (p.name.empty()) {
		p.name = uid;
	}

	voiceParticipants[channelId].push_back(std::move(p));
	voiceChannelByUser[uid] = channelId;
}

void DiscordClient::resolveVoiceNames(const std::string &guildId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (guildId.empty()) {
		return;
	}

	std::vector<std::string> unresolved;
	for (const auto &entry : voiceParticipants) {
		for (const auto &p : entry.second) {
			if (p.guildId != guildId) {
				continue;
			}
			if (p.name != p.userId) {
				AvatarCache::getInstance().prefetchAvatar(p.userId, p.avatar, "0");
			} else if (voiceNameLookups.insert(p.userId).second) {
				unresolved.push_back(p.userId);
			}
		}
	}

	requestMembers(guildId, unresolved);
}

std::vector<VoiceParticipant> DiscordClient::getVoiceParticipants(const std::string &channelId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	auto it = voiceParticipants.find(channelId);
	if (it == voiceParticipants.end()) {
		return {};
	}
	return it->second;
}

size_t DiscordClient::getVoiceParticipantCount(const std::string &channelId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	auto it = voiceParticipants.find(channelId);
	if (it == voiceParticipants.end()) {
		return 0;
	}
	return it->second.size();
}

void DiscordClient::updateVoiceState(const std::string &guildId, const std::string &channelId, bool selfMute,
                                     bool selfDeaf) {
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("op");
	writer.Int(4);
	writer.Key("d");
	writer.StartObject();

	writer.Key("guild_id");
	if (guildId.empty() || guildId == "DM") {
		writer.Null();
	} else {
		writer.String(guildId.c_str());
	}

	writer.Key("channel_id");
	if (channelId.empty()) {
		writer.Null();
	} else {
		writer.String(channelId.c_str());
	}

	writer.Key("self_mute");
	writer.Bool(selfMute);
	writer.Key("self_deaf");
	writer.Bool(selfDeaf);
	writer.Key("self_video");
	writer.Bool(false);

	writer.EndObject();
	writer.EndObject();

	queueSend(s.GetString());
	Logger::log("[Voice] Sent Update Voice State (Op 4) guild=%s channel=%s", guildId.c_str(), channelId.c_str());
}

void DiscordClient::updatePresence(UserStatus status) {
	std::string statusStr = statusToString(status);
	std::string customText;
	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		currentUser.status = status;
		customText = currentUser.customStatus;
	}

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("op");
	writer.Int(3);
	writer.Key("d");
	writer.StartObject();
	writer.Key("since");
	if (status == UserStatus::IDLE) {
		writer.Uint64((uint64_t)time(NULL) * 1000);
	} else {
		writer.Int(0);
	}
	writer.Key("activities");
	writer.StartArray();
	if (!customText.empty()) {
		writer.StartObject();
		writer.Key("name");
		writer.String("Custom Status");
		writer.Key("type");
		writer.Int(4);
		writer.Key("state");
		writer.String(customText.c_str());
		writer.EndObject();
	}
	writer.EndArray();
	writer.Key("status");
	writer.String(statusStr.c_str());
	writer.Key("afk");
	writer.Bool(false);
	writer.EndObject();
	writer.EndObject();

	queueSend(s.GetString());

	if (!token.empty()) {
		std::string url = "https://discord.com/api/v10/users/@me/settings";
		std::string body = "{\"status\":\"" + statusStr + "\"}";

		Network::NetworkManager::getInstance().enqueue(
		    url, "PATCH", body, Network::RequestPriority::INTERACTIVE,
		    [statusStr](const Network::HttpResponse &resp) {
			    if (resp.success) {
				    Logger::log("[API] Successfully updated global status to %s", statusStr.c_str());
			    } else {
				    Logger::log("[API] Failed to update global status: %d %s", resp.statusCode, resp.error.c_str());
			    }
		    },
		    {{"Authorization", token}, {"Content-Type", "application/json"}});
	}
}

void DiscordClient::updateCustomStatus(const std::string &customText, SuccessCallback cb) {
	UserStatus currentStatus = UserStatus::ONLINE;
	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		currentUser.customStatus = customText;
		if (currentUser.status != UserStatus::UNKNOWN && currentUser.status != UserStatus::OFFLINE) {
			currentStatus = currentUser.status;
		}
	}

	updatePresence(currentStatus);

	if (token.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("custom_status");
	if (customText.empty()) {
		writer.Null();
	} else {
		writer.StartObject();
		writer.Key("text");
		writer.String(customText.c_str());
		writer.EndObject();
	}
	writer.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/settings", "PATCH", s.GetString(), Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

UserStatus DiscordClient::getUserStatus(const std::string &userId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (userId == currentUser.id) {
		return currentUser.status;
	}
	auto it = userStatuses.find(userId);
	return it != userStatuses.end() ? it->second : UserStatus::OFFLINE;
}

std::string DiscordClient::getUserCustomStatus(const std::string &userId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (userId == currentUser.id) {
		return currentUser.customStatus;
	}
	auto it = userCustomStatuses.find(userId);
	return it != userCustomStatuses.end() ? it->second : "";
}

bool DiscordClient::isUserMentioned(const Message &msg) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);

	for (const auto &user : msg.mentions) {
		if (user.id == currentUser.id) {
			return true;
		}
	}

	std::string guildId = getGuildIdFromChannel(msg.channelId);
	if (guildId.empty() || guildId == "DM") {
		return false;
	}

	const GuildNotificationSettings *gs = nullptr;
	auto gsIt = notificationSettings.find(guildId);
	if (gsIt != notificationSettings.end()) {
		gs = &gsIt->second;
	}

	if (!(gs && gs->suppressEveryone) && msg.mentionEveryone) {
		return true;
	}

	if (!(gs && gs->suppressRoles) && !msg.mentionRoles.empty()) {
		for (const auto &guild : guilds) {
			if (guild.id == guildId) {
				for (const auto &roleId : msg.mentionRoles) {
					for (const auto &myRole : guild.myRoles) {
						if (myRole == roleId) {
							return true;
						}
					}
				}
				break;
			}
		}
	}

	return false;
}

bool DiscordClient::canSendMessage(const std::string &channelId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);

	std::string guildId = getGuildIdFromChannel(channelId);
	if (guildId == "DM") {
		return true;
	}
	if (guildId.empty()) {

		return false;
	}

	for (const auto &guild : guilds) {
		if (guild.id == guildId) {

			for (const auto &channel : guild.channels) {
				if (channel.id == channelId) {
					uint64_t perms = computeChannelPermissions(guild, channel, currentUser.id, guild.myRoles);

					bool canSend =
					    (perms & Permissions::SEND_MESSAGES) != 0 || (perms & Permissions::ADMINISTRATOR) != 0;

					return canSend;
				}
			}

			return false;
		}
	}

	return false;
}

bool DiscordClient::canManageMessages(const std::string &channelId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);

	std::string guildId = getGuildIdFromChannel(channelId);
	if (guildId == "DM") {
		return false;
	}
	if (guildId.empty()) {
		return false;
	}

	for (const auto &guild : guilds) {
		if (guild.id == guildId) {
			for (const auto &channel : guild.channels) {
				if (channel.id == channelId) {
					uint64_t perms = computeChannelPermissions(guild, channel, currentUser.id, guild.myRoles);
					return (perms & Permissions::MANAGE_MESSAGES) != 0 || (perms & Permissions::ADMINISTRATOR) != 0;
				}
			}
			return false;
		}
	}

	return false;
}

void DiscordClient::parseChannelObject(const rapidjson::Value &cObj, Channel &channel) {
	channel.id = Utils::Json::getString(cObj, "id");
	channel.name = Utils::Json::getString(cObj, "name");
	channel.type = Utils::Json::getInt(cObj, "type");
	channel.last_message_id = Utils::Json::getString(cObj, "last_message_id");
	channel.parent_id = Utils::Json::getString(cObj, "parent_id");
	channel.position = Utils::Json::getInt(cObj, "position");
	channel.topic = Utils::Json::getString(cObj, "topic");
	channel.flags = Utils::Json::getInt(cObj, "flags");
	channel.rateLimitPerUser = Utils::Json::getInt(cObj, "rate_limit_per_user", 0);
	channel.nsfw = Utils::Json::getBool(cObj, "nsfw", false);

	if (cObj.HasMember("permission_overwrites") && cObj["permission_overwrites"].IsArray()) {
		parseOverwrites(cObj["permission_overwrites"], channel.permission_overwrites);
	}

	if (cObj.HasMember("recipients") && cObj["recipients"].IsArray()) {
		const rapidjson::Value &recipients = cObj["recipients"];
		std::string generatedName;
		for (rapidjson::SizeType r = 0; r < recipients.Size(); r++) {
			User u = parseUserObject(recipients[r]);
			if (!generatedName.empty()) {
				generatedName += ", ";
			}
			generatedName += u.global_name.empty() ? u.username : u.global_name;
			channel.recipients.push_back(std::move(u));
		}

		if (channel.name.empty()) {
			channel.name = generatedName;
		}
	}

	if (cObj.HasMember("name") && cObj["name"].IsString()) {
		channel.name = Utils::Json::getString(cObj, "name");
	}

	channel.icon = Utils::Json::getString(cObj, "icon");
}

void DiscordClient::parseOverwrites(const rapidjson::Value &ows, std::vector<Overwrite> &overwrites) {
	overwrites.clear();
	for (rapidjson::SizeType o = 0; o < ows.Size(); o++) {
		const rapidjson::Value &ow = ows[o];
		Overwrite overwrite;
		overwrite.id = Utils::Json::getString(ow, "id");
		overwrite.type = Utils::Json::getInt(ow, "type");
		overwrite.allow = Utils::Json::getUint64(ow, "allow");
		overwrite.deny = Utils::Json::getUint64(ow, "deny");
		overwrites.push_back(std::move(overwrite));
	}
}

static std::string computeMuteEndTime(bool muted, int timeWindowMinutes) {
	if (!muted || timeWindowMinutes <= 0) {
		return "";
	}
	time_t endUnix = time(nullptr) + (time_t)timeWindowMinutes * 60;
	struct tm gmt;
	if (!gmtime_r(&endUnix, &gmt)) {
		return "";
	}
	char buf[64];
	snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.000000+00:00", gmt.tm_year + 1900, gmt.tm_mon + 1,
	         gmt.tm_mday, gmt.tm_hour, gmt.tm_min, gmt.tm_sec);
	return buf;
}

// mute_config.selected_time_window is in seconds, or -1 for an indefinite mute.
static std::string muteConfigJson(bool muted, int timeWindowMinutes, const std::string &endTime) {
	if (!muted) {
		return "{\"muted\":false,\"mute_config\":null}";
	}
	if (timeWindowMinutes <= 0 || endTime.empty()) {
		return "{\"muted\":true,\"mute_config\":{\"selected_time_window\":-1,\"end_time\":null}}";
	}
	return "{\"muted\":true,\"mute_config\":{\"selected_time_window\":" + std::to_string(timeWindowMinutes * 60) +
	       ",\"end_time\":\"" + endTime + "\"}}";
}

void DiscordClient::setGuildMuted(const std::string &guildId, bool muted, int timeWindowMinutes) {
	if (token.empty() || guildId.empty()) {
		return;
	}

	std::string endTime = computeMuteEndTime(muted, timeWindowMinutes);

	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		auto &gs = notificationSettings[guildId];
		gs.guildId = guildId;
		gs.muted = muted;
		gs.muteEndTime = endTime;
	}

	std::string url = "https://discord.com/api/v10/users/@me/guilds/" + guildId + "/settings";
	std::string body = muteConfigJson(muted, timeWindowMinutes, endTime);

	Network::NetworkManager::getInstance().enqueue(
	    url, "PATCH", body, Network::RequestPriority::INTERACTIVE,
	    [guildId, muted](const Network::HttpResponse &resp) {
		    if (resp.success) {
			    Logger::log("[API] Guild %s mute set to %s", guildId.c_str(), muted ? "true" : "false");
		    } else {
			    Logger::log("[API] Failed to set guild mute: %d %s", resp.statusCode, resp.error.c_str());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::setChannelMuted(const std::string &channelId, bool muted, int timeWindowMinutes) {
	if (token.empty() || channelId.empty()) {
		return;
	}
	std::string guildId = getGuildIdFromChannel(channelId);
	if (guildId.empty()) {
		return;
	}

	std::string endTime = computeMuteEndTime(muted, timeWindowMinutes);

	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		auto &co = notificationSettings[guildId].channelOverrides[channelId];
		co.channelId = channelId;
		co.muted = muted;
		co.muteEndTime = endTime;
	}

	// Modify takes channel_overrides as a map, unlike the array returned when reading.
	std::string body =
	    "{\"channel_overrides\":{\"" + channelId + "\":" + muteConfigJson(muted, timeWindowMinutes, endTime) + "}}";

	std::string url = "https://discord.com/api/v10/users/@me/guilds/" + guildId + "/settings";
	Network::NetworkManager::getInstance().enqueue(
	    url, "PATCH", body, Network::RequestPriority::INTERACTIVE,
	    [channelId, muted](const Network::HttpResponse &resp) {
		    if (resp.success) {
			    Logger::log("[API] Channel %s mute set to %s", channelId.c_str(), muted ? "true" : "false");
		    } else {
			    Logger::log("[API] Failed to set channel mute: %d %s", resp.statusCode, resp.error.c_str());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::setGuildNotificationLevel(const std::string &guildId, int messageNotifications) {
	if (token.empty() || guildId.empty() || messageNotifications < 0 || messageNotifications > 2) {
		return;
	}

	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		auto &gs = notificationSettings[guildId];
		gs.guildId = guildId;
		gs.messageNotifications = messageNotifications;
		// The flag bits would otherwise keep overriding message_notifications.
		gs.flags &= ~((1 << 11) | (1 << 12));
	}

	std::string url = "https://discord.com/api/v10/users/@me/guilds/" + guildId + "/settings";
	std::string body = "{\"message_notifications\":" + std::to_string(messageNotifications) + "}";

	Network::NetworkManager::getInstance().enqueue(
	    url, "PATCH", body, Network::RequestPriority::INTERACTIVE,
	    [guildId, messageNotifications](const Network::HttpResponse &resp) {
		    if (resp.success) {
			    Logger::log("[API] Guild %s notification level set to %d", guildId.c_str(), messageNotifications);
		    } else {
			    Logger::log("[API] Failed to set guild notification level: %d %s", resp.statusCode, resp.error.c_str());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::setChannelNotificationLevel(const std::string &channelId, int messageNotifications) {
	if (token.empty() || channelId.empty() || messageNotifications < 0 || messageNotifications > 3) {
		return;
	}
	std::string guildId = getGuildIdFromChannel(channelId);
	if (guildId.empty() || guildId == "DM") {
		return;
	}

	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		auto &co = notificationSettings[guildId].channelOverrides[channelId];
		co.channelId = channelId;
		co.messageNotifications = messageNotifications;
		co.flags &= ~((1 << 9) | (1 << 10));
	}

	std::string url = "https://discord.com/api/v10/users/@me/guilds/" + guildId + "/settings";
	std::string body = "{\"channel_overrides\":{\"" + channelId +
	                   "\":{\"message_notifications\":" + std::to_string(messageNotifications) + "}}}";

	Network::NetworkManager::getInstance().enqueue(
	    url, "PATCH", body, Network::RequestPriority::INTERACTIVE,
	    [channelId, messageNotifications](const Network::HttpResponse &resp) {
		    if (resp.success) {
			    Logger::log("[API] Channel %s notification level set to %d", channelId.c_str(), messageNotifications);
		    } else {
			    Logger::log("[API] Failed to set channel notification level: %d %s", resp.statusCode,
			                resp.error.c_str());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

static std::string percentEncodeQuery(const std::string &in) {
	static const char HEX[] = "0123456789ABCDEF";
	std::string out;
	out.reserve(in.size() * 3);
	for (unsigned char c : in) {
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
		    c == '.' || c == '~') {
			out.push_back((char)c);
		} else {
			out.push_back('%');
			out.push_back(HEX[c >> 4]);
			out.push_back(HEX[c & 0x0F]);
		}
	}
	return out;
}

static std::string extractInviteCode(const std::string &raw) {
	std::string s = Utils::String::trim(raw);
	size_t q = s.find_first_of("?#");
	if (q != std::string::npos) {
		s = s.substr(0, q);
	}
	while (!s.empty() && s.back() == '/') {
		s.pop_back();
	}
	size_t slash = s.rfind('/');
	if (slash != std::string::npos) {
		s = s.substr(slash + 1);
	}
	return s;
}

void DiscordClient::fetchFullUserProfile(const std::string &userId, const std::string &guildId,
                                         std::function<void(const UserProfile &, bool)> cb) {
	if (token.empty() || userId.empty()) {
		if (cb) {
			cb(UserProfile(), false);
		}
		return;
	}
	std::string url = "https://discord.com/api/v10/users/" + userId + "/profile?with_mutual_guilds=true";
	if (!guildId.empty() && guildId != "DM") {
		url += "&guild_id=" + guildId;
	}
	Network::NetworkManager::getInstance().enqueue(
	    url, "GET", "", Network::RequestPriority::INTERACTIVE,
	    [this, userId, cb](const Network::HttpResponse &resp) {
		    UserProfile profile;
		    profile.userId = userId;
		    if (!resp.success || resp.statusCode != 200) {
			    if (cb) {
				    cb(profile, false);
			    }
			    return;
		    }
		    rapidjson::Document doc;
		    doc.Parse(resp.body.c_str());
		    if (doc.HasParseError() || !doc.IsObject()) {
			    if (cb) {
				    cb(profile, false);
			    }
			    return;
		    }
		    profile.loaded = true;
		    if (doc.HasMember("user") && doc["user"].IsObject()) {
			    const auto &u = doc["user"];
			    profile.bio = Utils::Json::getString(u, "bio");
			    profile.banner = Utils::Json::getString(u, "banner");
			    profile.accentColor = Utils::Json::getInt(u, "accent_color", 0);
		    }
		    if (doc.HasMember("user_profile") && doc["user_profile"].IsObject()) {
			    const auto &up = doc["user_profile"];
			    profile.pronouns = Utils::Json::getString(up, "pronouns");
			    if (profile.bio.empty()) {
				    profile.bio = Utils::Json::getString(up, "bio");
			    }
			    if (profile.accentColor == 0) {
				    profile.accentColor = Utils::Json::getInt(up, "accent_color", 0);
			    }
		    }
		    if (doc.HasMember("guild_member") && doc["guild_member"].IsObject()) {
			    const auto &gm = doc["guild_member"];
			    profile.guildNickname = Utils::Json::getString(gm, "nick");
			    profile.joinedAt = Utils::Json::getString(gm, "joined_at");
			    if (gm.HasMember("roles") && gm["roles"].IsArray()) {
				    for (const auto &r : gm["roles"].GetArray()) {
					    if (r.IsString()) {
						    profile.roleIds.push_back(r.GetString());
					    }
				    }
			    }
		    }
		    if (doc.HasMember("mutual_guilds") && doc["mutual_guilds"].IsArray()) {
			    profile.mutualGuildCount = (int)doc["mutual_guilds"].Size();
		    }
		    {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    profileCache[userId] = profile;
		    }
		    if (cb) {
			    cb(profile, true);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::requestGuildMemberList(const std::string &guildId, const std::string &query, int limit) {
	if (guildId.empty() || guildId == "DM" || !isReady()) {
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("op");
	writer.Int(8);
	writer.Key("d");
	writer.StartObject();
	writer.Key("guild_id");
	writer.String(guildId.c_str());
	writer.Key("query");
	writer.String(query.c_str());
	writer.Key("limit");
	writer.Int(std::clamp(limit, 1, 100));
	writer.Key("presences");
	writer.Bool(true);
	writer.EndObject();
	writer.EndObject();
	queueSend(s.GetString());
}

std::vector<Member> DiscordClient::getGuildMembers(const std::string &guildId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	for (const auto &g : guilds) {
		if (g.id == guildId) {
			std::vector<Member> list = g.members;
			for (auto &m : list) {
				auto st = userStatuses.find(m.user_id);
				if (st != userStatuses.end()) {
					m.status = st->second;
				}
				auto cs = userCustomStatuses.find(m.user_id);
				if (cs != userCustomStatuses.end()) {
					m.customStatus = cs->second;
				}
			}
			return list;
		}
	}
	return {};
}

std::vector<Relationship> DiscordClient::getRelationships() {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	std::vector<Relationship> out = relationships;
	for (auto &r : out) {
		auto st = userStatuses.find(r.id);
		if (st != userStatuses.end()) {
			r.user.status = st->second;
		}
		auto cs = userCustomStatuses.find(r.id);
		if (cs != userCustomStatuses.end()) {
			r.user.customStatus = cs->second;
		}
	}
	return out;
}

int DiscordClient::getPendingIncomingFriendCount() {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	int count = 0;
	for (const auto &r : relationships) {
		if (r.type == 3) {
			count++;
		}
	}
	return count;
}

int DiscordClient::getRelationshipType(const std::string &userId) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	for (const auto &r : relationships) {
		if (r.id == userId) {
			return r.type;
		}
	}
	return 0;
}

void DiscordClient::fetchRelationships(std::function<void(std::vector<Relationship>, bool)> cb) {
	if (token.empty()) {
		if (cb) {
			cb({}, false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/relationships", "GET", "", Network::RequestPriority::INTERACTIVE,
	    [this, cb](const Network::HttpResponse &resp) {
		    if (!resp.success || resp.statusCode != 200) {
			    if (cb) {
				    cb(getRelationships(), false);
			    }
			    return;
		    }
		    rapidjson::Document doc;
		    doc.Parse(resp.body.c_str());
		    if (doc.HasParseError() || !doc.IsArray()) {
			    if (cb) {
				    cb(getRelationships(), false);
			    }
			    return;
		    }
		    std::vector<Relationship> list;
		    for (const auto &item : doc.GetArray()) {
			    if (item.IsObject()) {
				    Relationship rel = parseRelationshipObject(item);
				    if (!rel.id.empty()) {
					    list.push_back(std::move(rel));
				    }
			    }
		    }
		    {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    for (auto &r : list) {
				    auto st = userStatuses.find(r.id);
				    if (st != userStatuses.end()) {
					    r.user.status = st->second;
				    }
				    auto cs = userCustomStatuses.find(r.id);
				    if (cs != userCustomStatuses.end()) {
					    r.user.customStatus = cs->second;
				    }
			    }
			    relationships = list;
		    }
		    if (cb) {
			    cb(std::move(list), true);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::sendFriendRequest(const std::string &username, SuccessCallback cb) {
	std::string trimmed = Utils::String::trim(username);
	if (token.empty() || trimmed.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	size_t hashPos = trimmed.find('#');
	if (hashPos != std::string::npos && hashPos + 1 < trimmed.size()) {
		writer.Key("username");
		writer.String(trimmed.substr(0, hashPos).c_str());
		writer.Key("discriminator");
		writer.Int(atoi(trimmed.substr(hashPos + 1).c_str()));
	} else {
		writer.Key("username");
		writer.String(trimmed.c_str());
		writer.Key("discriminator");
		writer.Null();
	}
	writer.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/relationships", "POST", s.GetString(),
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::acceptFriendRequest(const std::string &userId, SuccessCallback cb) {
	if (token.empty() || userId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/relationships/" + userId, "PUT", "{}",
	    Network::RequestPriority::INTERACTIVE,
	    [this, userId, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    for (auto &r : relationships) {
				    if (r.id == userId) {
					    r.type = 1;
					    break;
				    }
			    }
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::removeRelationship(const std::string &userId, SuccessCallback cb) {
	if (token.empty() || userId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/relationships/" + userId, "DELETE", "",
	    Network::RequestPriority::INTERACTIVE,
	    [this, userId, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    relationships.erase(std::remove_if(relationships.begin(), relationships.end(),
			                                       [&](const Relationship &r) { return r.id == userId; }),
			                        relationships.end());
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::blockUser(const std::string &userId, SuccessCallback cb) {
	if (token.empty() || userId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/relationships/" + userId, "PUT", "{\"type\":2}",
	    Network::RequestPriority::INTERACTIVE,
	    [this, userId, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    for (auto &r : relationships) {
				    if (r.id == userId) {
					    r.type = 2;
					    break;
				    }
			    }
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::openOrCreateDM(const std::string &userId, std::function<void(const Channel &, bool)> cb) {
	if (token.empty() || userId.empty()) {
		if (cb) {
			cb(Channel(), false);
		}
		return;
	}
	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		for (const auto &ch : privateChannels) {
			if (ch.type == 1 && ch.recipients.size() == 1 && ch.recipients[0].id == userId) {
				if (cb) {
					cb(ch, true);
				}
				return;
			}
		}
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("recipient_id");
	writer.String(userId.c_str());
	writer.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/channels", "POST", s.GetString(), Network::RequestPriority::INTERACTIVE,
	    [this, cb](const Network::HttpResponse &resp) {
		    Channel ch;
		    if (!resp.success || resp.statusCode < 200 || resp.statusCode >= 300) {
			    if (cb) {
				    cb(ch, false);
			    }
			    return;
		    }
		    rapidjson::Document doc;
		    doc.Parse(resp.body.c_str());
		    if (doc.HasParseError() || !doc.IsObject()) {
			    if (cb) {
				    cb(ch, false);
			    }
			    return;
		    }
		    parseChannelObject(doc, ch);
		    if (!ch.id.empty()) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    bool exists = false;
			    for (auto &existing : privateChannels) {
				    if (existing.id == ch.id) {
					    existing = ch;
					    exists = true;
					    break;
				    }
			    }
			    if (!exists) {
				    privateChannels.insert(privateChannels.begin(), ch);
			    }
			    privateChannelsDirty.store(true);
		    }
		    if (cb) {
			    cb(ch, !ch.id.empty());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::closeDM(const std::string &channelId, SuccessCallback cb) {
	if (token.empty() || channelId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId, "DELETE", "", Network::RequestPriority::INTERACTIVE,
	    [this, channelId, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    privateChannels.erase(std::remove_if(privateChannels.begin(), privateChannels.end(),
			                                         [&](const Channel &c) { return c.id == channelId; }),
			                          privateChannels.end());
			    privateChannelsDirty.store(true);
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::fetchPinnedMessages(const std::string &channelId, MessagesCallback cb) {
	if (token.empty() || channelId.empty()) {
		if (cb) {
			cb({});
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId + "/pins", "GET", "", Network::RequestPriority::INTERACTIVE,
	    [this, cb](const Network::HttpResponse &resp) {
		    if (!resp.success || resp.statusCode != 200) {
			    if (cb) {
				    cb({});
			    }
			    return;
		    }
		    if (cb) {
			    cb(parseMessages(resp.body));
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::pinMessage(const std::string &channelId, const std::string &messageId, SuccessCallback cb) {
	if (token.empty() || channelId.empty() || messageId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId + "/pins/" + messageId, "PUT", "",
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    if (cb) {
			    cb(resp.success && resp.statusCode >= 200 && resp.statusCode < 300);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::unpinMessage(const std::string &channelId, const std::string &messageId, SuccessCallback cb) {
	if (token.empty() || channelId.empty() || messageId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId + "/pins/" + messageId, "DELETE", "",
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    if (cb) {
			    cb(resp.success && resp.statusCode >= 200 && resp.statusCode < 300);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::searchMessages(const std::string &guildId, const std::string &channelId, const std::string &query,
                                   MessagesCallback cb) {
	std::string q = Utils::String::trim(query);
	if (token.empty() || q.empty()) {
		if (cb) {
			cb({});
		}
		return;
	}
	std::string url;
	if (!guildId.empty() && guildId != "DM") {
		url = "https://discord.com/api/v10/guilds/" + guildId + "/messages/search?content=" + percentEncodeQuery(q);
		if (!channelId.empty()) {
			url += "&channel_id=" + channelId;
		}
	} else if (!channelId.empty()) {
		url = "https://discord.com/api/v10/channels/" + channelId + "/messages/search?content=" + percentEncodeQuery(q);
	} else {
		if (cb) {
			cb({});
		}
		return;
	}

	Network::NetworkManager::getInstance().enqueue(
	    url, "GET", "", Network::RequestPriority::INTERACTIVE,
	    [this, cb](const Network::HttpResponse &resp) {
		    std::vector<Message> results;
		    if (resp.success && resp.statusCode == 200) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("messages") && doc["messages"].IsArray()) {
				    for (const auto &group : doc["messages"].GetArray()) {
					    if (!group.IsArray()) {
						    continue;
					    }
					    for (const auto &mObj : group.GetArray()) {
						    if (mObj.IsObject() && Utils::Json::getBool(mObj, "hit")) {
							    results.push_back(parseSingleMessage(mObj));
							    break;
						    }
					    }
				    }
			    }
		    }
		    if (cb) {
			    cb(results);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::forwardMessage(const std::string &targetChannelId, const std::string &sourceChannelId,
                                   const std::string &sourceMessageId, SuccessCallback cb) {
	if (token.empty() || targetChannelId.empty() || sourceChannelId.empty() || sourceMessageId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("content");
	writer.String("");
	writer.Key("message_reference");
	writer.StartObject();
	writer.Key("type");
	writer.Int(1); // FORWARD
	writer.Key("channel_id");
	writer.String(sourceChannelId.c_str());
	writer.Key("message_id");
	writer.String(sourceMessageId.c_str());
	writer.EndObject();
	writer.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + targetChannelId + "/messages", "POST", s.GetString(),
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    if (cb) {
			    cb(resp.success && resp.statusCode >= 200 && resp.statusCode < 300);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::createPoll(const std::string &channelId, const std::string &question,
                               const std::vector<std::string> &answers, int durationHours, bool allowMultiselect,
                               SendMessageCallback cb) {
	if (token.empty() || channelId.empty() || question.empty() || answers.size() < 2) {
		if (cb) {
			cb(Message(), false, 0);
		}
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("poll");
	writer.StartObject();
	writer.Key("question");
	writer.StartObject();
	writer.Key("text");
	writer.String(question.c_str());
	writer.EndObject();
	writer.Key("answers");
	writer.StartArray();
	for (const auto &ans : answers) {
		if (ans.empty()) {
			continue;
		}
		writer.StartObject();
		writer.Key("poll_media");
		writer.StartObject();
		writer.Key("text");
		writer.String(ans.c_str());
		writer.EndObject();
		writer.EndObject();
	}
	writer.EndArray();
	writer.Key("duration");
	writer.Int(std::clamp(durationHours, 1, 168));
	writer.Key("allow_multiselect");
	writer.Bool(allowMultiselect);
	writer.Key("layout_type");
	writer.Int(1);
	writer.EndObject();
	writer.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId + "/messages", "POST", s.GetString(),
	    Network::RequestPriority::INTERACTIVE,
	    [this, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (cb) {
			    cb(ok ? parseSingleMessage(resp.body) : Message(), ok, (int)resp.statusCode);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::fetchRecentMentions(MessagesCallback cb) {
	if (token.empty()) {
		if (cb) {
			cb({});
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/mentions?limit=25&roles=true&everyone=true", "GET", "",
	    Network::RequestPriority::INTERACTIVE,
	    [this, cb](const Network::HttpResponse &resp) {
		    if (!resp.success || resp.statusCode != 200) {
			    if (cb) {
				    cb({});
			    }
			    return;
		    }
		    if (cb) {
			    cb(parseMessages(resp.body));
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::createThread(const std::string &channelId, const std::string &name, const std::string &messageId,
                                 const std::string &initialContent, std::function<void(const Channel &, bool)> cb) {
	std::string trimmedName = Utils::String::trim(name);
	if (token.empty() || channelId.empty() || trimmedName.empty()) {
		if (cb) {
			cb(Channel(), false);
		}
		return;
	}

	Channel parent = getChannel(channelId);
	bool isForum = (parent.type == 15 || parent.type == 16);
	std::string url = messageId.empty()
	                      ? ("https://discord.com/api/v10/channels/" + channelId + "/threads")
	                      : ("https://discord.com/api/v10/channels/" + channelId + "/messages/" + messageId + "/threads");

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> writer(s);
	writer.StartObject();
	writer.Key("name");
	writer.String(trimmedName.c_str());
	writer.Key("auto_archive_duration");
	writer.Int(1440);
	if (messageId.empty() && !isForum) {
		writer.Key("type");
		writer.Int(11); // PUBLIC_THREAD
	}
	if (isForum) {
		writer.Key("message");
		writer.StartObject();
		writer.Key("content");
		std::string bodyText = initialContent.empty() ? trimmedName : initialContent;
		writer.String(bodyText.c_str());
		writer.EndObject();
	}
	writer.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    url, "POST", s.GetString(), Network::RequestPriority::INTERACTIVE,
	    [this, channelId, initialContent, isForum, cb](const Network::HttpResponse &resp) {
		    Channel thread;
		    if (!resp.success || resp.statusCode < 200 || resp.statusCode >= 300) {
			    if (cb) {
				    cb(thread, false);
			    }
			    return;
		    }
		    rapidjson::Document doc;
		    doc.Parse(resp.body.c_str());
		    if (doc.HasParseError() || !doc.IsObject()) {
			    if (cb) {
				    cb(thread, false);
			    }
			    return;
		    }
		    parseChannelObject(doc, thread);
		    if (!thread.id.empty()) {
			    handleChannelCreateUpdate(doc, getGuildIdFromChannel(channelId));
			    if (!isForum && !initialContent.empty()) {
				    sendMessage(thread.id, initialContent);
			    }
		    }
		    if (cb) {
			    cb(thread, !thread.id.empty());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::joinThread(const std::string &threadId, SuccessCallback cb) {
	if (token.empty() || threadId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + threadId + "/thread-members/@me", "PUT", "",
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    if (cb) {
			    cb(resp.success && resp.statusCode >= 200 && resp.statusCode < 300);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::leaveThread(const std::string &threadId, SuccessCallback cb) {
	if (token.empty() || threadId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + threadId + "/thread-members/@me", "DELETE", "",
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    if (cb) {
			    cb(resp.success && resp.statusCode >= 200 && resp.statusCode < 300);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::acceptInvite(const std::string &inviteCodeOrUrl, std::function<void(const InviteInfo &, bool)> cb) {
	std::string code = extractInviteCode(inviteCodeOrUrl);
	if (token.empty() || code.empty()) {
		if (cb) {
			cb(InviteInfo(), false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/invites/" + code, "POST", "{}", Network::RequestPriority::INTERACTIVE,
	    [cb, code](const Network::HttpResponse &resp) {
		    InviteInfo info;
		    info.code = code;
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    if (!doc.HasParseError() && doc.IsObject()) {
				    if (doc.HasMember("guild") && doc["guild"].IsObject()) {
					    info.guildId = Utils::Json::getString(doc["guild"], "id");
					    info.guildName = Utils::Json::getString(doc["guild"], "name");
				    }
				    if (doc.HasMember("channel") && doc["channel"].IsObject()) {
					    info.channelName = Utils::Json::getString(doc["channel"], "name");
				    }
			    }
		    }
		    if (cb) {
			    cb(info, ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::createInvite(const std::string &channelId, int maxAgeSeconds,
                                 std::function<void(const std::string &, bool)> cb) {
	if (token.empty() || channelId.empty()) {
		if (cb) {
			cb("", false);
		}
		return;
	}
	std::string body = "{\"max_age\":" + std::to_string(maxAgeSeconds) + ",\"max_uses\":0,\"unique\":false}";
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId + "/invites", "POST", body,
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    std::string code;
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    if (!doc.HasParseError() && doc.IsObject()) {
				    code = Utils::Json::getString(doc, "code");
			    }
		    }
		    if (cb) {
			    cb(code, ok && !code.empty());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::leaveGuild(const std::string &guildId, SuccessCallback cb) {
	if (token.empty() || guildId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/guilds/" + guildId, "DELETE", "", Network::RequestPriority::INTERACTIVE,
	    [this, guildId, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    guilds.erase(std::remove_if(guilds.begin(), guilds.end(),
			                                [&](const Guild &g) { return g.id == guildId; }),
			                 guilds.end());
			    guildDataDirty.store(true);
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::fetchApplicationCommands(const std::string &guildId,
                                             std::function<void(std::vector<ApplicationCommand>, bool)> cb) {
	if (token.empty()) {
		if (cb) {
			cb({}, false);
		}
		return;
	}
	std::string url = guildId.empty() || guildId == "DM"
	                      ? "https://discord.com/api/v10/users/@me/application-command-index"
	                      : "https://discord.com/api/v10/guilds/" + guildId + "/application-command-index";
	Network::NetworkManager::getInstance().enqueue(
	    url, "GET", "", Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    std::vector<ApplicationCommand> commands;
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("application_commands") &&
			        doc["application_commands"].IsArray()) {
				    for (const auto &cObj : doc["application_commands"].GetArray()) {
					    if (!cObj.IsObject()) {
						    continue;
					    }
					    // Type 1 = CHAT_INPUT (slash command)
					    int cmdType = Utils::Json::getInt(cObj, "type", 1);
					    if (cmdType != 1) {
						    continue;
					    }
					    ApplicationCommand cmd;
					    cmd.id = Utils::Json::getString(cObj, "id");
					    cmd.applicationId = Utils::Json::getString(cObj, "application_id");
					    cmd.name = Utils::Json::getString(cObj, "name");
					    cmd.description = Utils::Json::getString(cObj, "description");
					    cmd.version = Utils::Json::getString(cObj, "version");
					    if (cmd.id.empty() || cmd.name.empty()) {
						    continue;
					    }
					    bool hasSubcommands = false;
					    if (cObj.HasMember("options") && cObj["options"].IsArray()) {
						    for (const auto &oObj : cObj["options"].GetArray()) {
							    if (!oObj.IsObject()) {
								    continue;
							    }
							    int oType = Utils::Json::getInt(oObj, "type", 3);
							    if (oType == 1 || oType == 2) {
								    hasSubcommands = true;
								    continue;
							    }
							    ApplicationCommandOption opt;
							    opt.name = Utils::Json::getString(oObj, "name");
							    opt.description = Utils::Json::getString(oObj, "description");
							    opt.type = oType;
							    opt.required = Utils::Json::getBool(oObj, "required", false);
							    if (oObj.HasMember("choices") && oObj["choices"].IsArray()) {
								    for (const auto &ch : oObj["choices"].GetArray()) {
									    if (!ch.IsObject()) {
										    continue;
									    }
									    std::string cname = Utils::Json::getString(ch, "name");
									    std::string cval;
									    if (ch.HasMember("value")) {
										    if (ch["value"].IsString()) {
											    cval = ch["value"].GetString();
										    } else if (ch["value"].IsInt64()) {
											    cval = std::to_string(ch["value"].GetInt64());
										    } else if (ch["value"].IsDouble()) {
											    cval = std::to_string(ch["value"].GetDouble());
										    }
									    }
									    if (!cname.empty()) {
										    opt.choices.push_back({cname, cval});
									    }
								    }
							    }
							    if (!opt.name.empty()) {
								    cmd.options.push_back(std::move(opt));
							    }
						    }
					    }
					    if (!hasSubcommands) {
						    commands.push_back(std::move(cmd));
					    }
					    if (commands.size() >= 100) {
						    break;
					    }
				    }
				    std::sort(commands.begin(), commands.end(),
				              [](const ApplicationCommand &a, const ApplicationCommand &b) { return a.name < b.name; });
			    }
		    }
		    if (cb) {
			    cb(std::move(commands), ok);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::sendSlashCommand(const std::string &channelId, const std::string &guildId,
                                     const ApplicationCommand &cmd,
                                     const std::vector<std::pair<std::string, std::string>> &optionValues,
                                     const std::string &nonce, SuccessCallback cb) {
	if (token.empty() || channelId.empty() || cmd.id.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> w(s);
	w.StartObject();
	w.Key("type");
	w.Int(2); // APPLICATION_COMMAND
	w.Key("application_id");
	w.String(cmd.applicationId.c_str());
	if (!guildId.empty() && guildId != "DM") {
		w.Key("guild_id");
		w.String(guildId.c_str());
	}
	w.Key("channel_id");
	w.String(channelId.c_str());
	w.Key("session_id");
	w.String(getSessionId().c_str());
	w.Key("nonce");
	w.String(nonce.empty() ? std::to_string(osGetTime()).c_str() : nonce.c_str());

	w.Key("data");
	w.StartObject();
	w.Key("version");
	w.String(cmd.version.c_str());
	w.Key("id");
	w.String(cmd.id.c_str());
	w.Key("name");
	w.String(cmd.name.c_str());
	w.Key("type");
	w.Int(1);
	w.Key("options");
	w.StartArray();
	for (const auto &ov : optionValues) {
		if (ov.second.empty()) {
			continue;
		}
		int oType = 3;
		for (const auto &opt : cmd.options) {
			if (opt.name == ov.first) {
				oType = opt.type;
				break;
			}
		}
		w.StartObject();
		w.Key("type");
		w.Int(oType);
		w.Key("name");
		w.String(ov.first.c_str());
		w.Key("value");
		if (oType == 4) {
			w.Int64(std::strtoll(ov.second.c_str(), nullptr, 10));
		} else if (oType == 10) {
			w.Double(std::strtod(ov.second.c_str(), nullptr));
		} else if (oType == 5) {
			bool bval = (ov.second == "true" || ov.second == "1" || ov.second == "yes");
			w.Bool(bval);
		} else {
			w.String(ov.second.c_str());
		}
		w.EndObject();
	}
	w.EndArray();
	w.EndObject();
	w.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/interactions", "POST", s.GetString(), Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::createGroupDM(const std::vector<std::string> &recipientIds,
                                  std::function<void(const Channel &, bool)> cb) {
	if (token.empty() || recipientIds.empty()) {
		if (cb) {
			cb(Channel(), false);
		}
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> w(s);
	w.StartObject();
	w.Key("recipients");
	w.StartArray();
	for (const auto &id : recipientIds) {
		w.String(id.c_str());
	}
	w.EndArray();
	w.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me/channels", "POST", s.GetString(), Network::RequestPriority::INTERACTIVE,
	    [this, cb](const Network::HttpResponse &resp) {
		    Channel ch;
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    if (!doc.HasParseError() && doc.IsObject()) {
				    parseChannelObject(doc, ch);
				    std::lock_guard<std::recursive_mutex> lock(clientMutex);
				    bool exists = false;
				    for (auto &existing : privateChannels) {
					    if (existing.id == ch.id) {
						    existing = ch;
						    exists = true;
						    break;
					    }
				    }
				    if (!exists && !ch.id.empty()) {
					    privateChannels.insert(privateChannels.begin(), ch);
				    }
				    privateChannelsDirty.store(true);
			    }
		    }
		    if (cb) {
			    cb(ch, ok && !ch.id.empty());
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::addGroupDMRecipient(const std::string &channelId, const std::string &userId, SuccessCallback cb) {
	if (token.empty() || channelId.empty() || userId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId + "/recipients/" + userId, "PUT", "{}",
	    Network::RequestPriority::INTERACTIVE,
	    [this, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    privateChannelsDirty.store(true);
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::removeGroupDMRecipient(const std::string &channelId, const std::string &userId,
                                           SuccessCallback cb) {
	if (token.empty() || channelId.empty() || userId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId + "/recipients/" + userId, "DELETE", "",
	    Network::RequestPriority::INTERACTIVE,
	    [this, channelId, userId, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    for (auto &ch : privateChannels) {
				    if (ch.id == channelId) {
					    ch.recipients.erase(std::remove_if(ch.recipients.begin(), ch.recipients.end(),
					                                       [&](const User &u) { return u.id == userId; }),
					                        ch.recipients.end());
					    break;
				    }
			    }
			    privateChannelsDirty.store(true);
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::renameGroupDM(const std::string &channelId, const std::string &name, SuccessCallback cb) {
	if (token.empty() || channelId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> w(s);
	w.StartObject();
	w.Key("name");
	w.String(name.c_str());
	w.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId, "PATCH", s.GetString(),
	    Network::RequestPriority::INTERACTIVE,
	    [this, channelId, name, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    for (auto &ch : privateChannels) {
				    if (ch.id == channelId) {
					    ch.name = name;
					    break;
				    }
			    }
			    privateChannelsDirty.store(true);
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::updateMyProfile(const std::string &displayName, const std::string &bio, const std::string &pronouns,
                                    SuccessCallback cb) {
	if (token.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}

	auto patchProfile = [this, bio, pronouns, cb]() {
		rapidjson::StringBuffer s;
		rapidjson::Writer<rapidjson::StringBuffer> w(s);
		w.StartObject();
		if (bio != "__UNCHANGED__") {
			w.Key("bio");
			w.String(bio.c_str());
		}
		if (pronouns != "__UNCHANGED__") {
			w.Key("pronouns");
			w.String(pronouns.c_str());
		}
		w.EndObject();

		Network::NetworkManager::getInstance().enqueue(
		    "https://discord.com/api/v10/users/@me/profile", "PATCH", s.GetString(),
		    Network::RequestPriority::INTERACTIVE,
		    [this, bio, pronouns, cb](const Network::HttpResponse &resp) {
			    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
			    if (ok) {
				    std::lock_guard<std::recursive_mutex> lock(clientMutex);
				    auto &prof = profileCache[currentUser.id];
				    prof.userId = currentUser.id;
				    if (bio != "__UNCHANGED__") {
					    prof.bio = bio;
				    }
				    if (pronouns != "__UNCHANGED__") {
					    prof.pronouns = pronouns;
				    }
				    prof.loaded = true;
			    }
			    if (cb) {
				    cb(ok);
			    }
		    },
		    {{"Authorization", token}, {"Content-Type", "application/json"}});
	};

	if (displayName != "__UNCHANGED__") {
		rapidjson::StringBuffer s;
		rapidjson::Writer<rapidjson::StringBuffer> w(s);
		w.StartObject();
		w.Key("global_name");
		if (displayName.empty()) {
			w.Null();
		} else {
			w.String(displayName.c_str());
		}
		w.EndObject();

		Network::NetworkManager::getInstance().enqueue(
		    "https://discord.com/api/v10/users/@me", "PATCH", s.GetString(), Network::RequestPriority::INTERACTIVE,
		    [this, displayName, bio, pronouns, patchProfile, cb](const Network::HttpResponse &resp) {
			    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
			    if (ok) {
				    std::lock_guard<std::recursive_mutex> lock(clientMutex);
				    currentUser.global_name = displayName;
				    self.global_name = displayName;
			    }
			    if (bio != "__UNCHANGED__" || pronouns != "__UNCHANGED__") {
				    patchProfile();
			    } else if (cb) {
				    cb(ok);
			    }
		    },
		    {{"Authorization", token}, {"Content-Type", "application/json"}});
	} else {
		patchProfile();
	}
}

void DiscordClient::updateMyAvatar(const std::string &imagePath, SuccessCallback cb) {
	if (token.empty() || imagePath.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	std::vector<unsigned char> data = Utils::File::readFileBinary(imagePath);
	if (data.empty() || data.size() > 4 * 1024 * 1024) {
		if (cb) {
			cb(false);
		}
		return;
	}
	std::string mime = "image/png";
	if (data.size() >= 3 && data[0] == 0xFF && data[1] == 0xD8) {
		mime = "image/jpeg";
	} else if (data.size() >= 6 && memcmp(data.data(), "GIF8", 4) == 0) {
		mime = "image/gif";
	} else if (data.size() >= 12 && memcmp(data.data(), "RIFF", 4) == 0 && memcmp(data.data() + 8, "WEBP", 4) == 0) {
		mime = "image/webp";
	}
	std::string dataUri = "data:" + mime + ";base64," + Utils::Base64::encode(data.data(), data.size());

	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> w(s);
	w.StartObject();
	w.Key("avatar");
	w.String(dataUri.c_str());
	w.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/users/@me", "PATCH", s.GetString(), Network::RequestPriority::BACKGROUND,
	    [this, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    if (!doc.HasParseError() && doc.IsObject()) {
				    std::string newHash = Utils::Json::getString(doc, "avatar");
				    std::lock_guard<std::recursive_mutex> lock(clientMutex);
				    currentUser.avatar = newHash;
				    self.avatar = newHash;
			    }
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::updateMyServerNickname(const std::string &guildId, const std::string &nickname,
                                           SuccessCallback cb) {
	if (token.empty() || guildId.empty() || guildId == "DM") {
		if (cb) {
			cb(false);
		}
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> w(s);
	w.StartObject();
	w.Key("nick");
	if (nickname.empty()) {
		w.Null();
	} else {
		w.String(nickname.c_str());
	}
	w.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/guilds/" + guildId + "/members/@me", "PATCH", s.GetString(),
	    Network::RequestPriority::INTERACTIVE,
	    [this, guildId, nickname, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    if (Guild *g = findGuildLocked(guildId)) {
				    for (auto &m : g->members) {
					    if (m.user_id == currentUser.id) {
						    m.nickname = nickname;
						    break;
					    }
				    }
			    }
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::fetchReactionUsers(const std::string &channelId, const std::string &messageId, const Emoji &emoji,
                                       std::function<void(std::vector<User>, bool)> cb) {
	if (token.empty() || channelId.empty() || messageId.empty()) {
		if (cb) {
			cb({}, false);
		}
		return;
	}
	std::string encoded = urlEncode(emoji.id.empty() ? emoji.name : emoji.name + ":" + emoji.id);
	std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages/" + messageId + "/reactions/" +
	                  encoded + "?limit=25";
	Network::NetworkManager::getInstance().enqueue(
	    url, "GET", "", Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    std::vector<User> users;
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    if (!doc.HasParseError() && doc.IsArray()) {
				    for (const auto &uObj : doc.GetArray()) {
					    if (uObj.IsObject()) {
						    users.push_back(parseUserObject(uObj));
					    }
				    }
			    }
		    }
		    if (cb) {
			    cb(std::move(users), ok);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::downloadUrlToSd(const std::string &url, const std::string &filename,
                                    std::function<void(const std::string &savedPath, bool success)> cb) {
	if (url.empty()) {
		if (cb) {
			cb("", false);
		}
		return;
	}
	struct stat st = {0};
	if (stat("sdmc:/3ds", &st) == -1) {
		mkdir("sdmc:/3ds", 0700);
	}
	if (stat(CONFIG_DIR_PATH, &st) == -1) {
		mkdir(CONFIG_DIR_PATH, 0700);
	}
	std::string dlDir = std::string(CONFIG_DIR_PATH) + "/downloads";
	if (stat(dlDir.c_str(), &st) == -1) {
		mkdir(dlDir.c_str(), 0700);
	}

	std::string safeName = filename;
	if (safeName.empty()) {
		size_t slash = url.find_last_of('/');
		safeName = (slash != std::string::npos) ? url.substr(slash + 1) : "download.bin";
	}
	size_t qPos = safeName.find_first_of("?#");
	if (qPos != std::string::npos) {
		safeName.erase(qPos);
	}
	for (char &c : safeName) {
		if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
			c = '_';
		}
	}
	if (safeName.empty() || safeName == "." || safeName == "..") {
		safeName = "file_" + std::to_string(osGetTime()) + ".bin";
	}
	if (safeName.size() > 80) {
		size_t dot = safeName.find_last_of('.');
		std::string ext = (dot != std::string::npos && safeName.size() - dot <= 8) ? safeName.substr(dot) : "";
		safeName = safeName.substr(0, 72) + ext;
	}

	std::string outPath = dlDir + "/" + safeName;
	// Avoid overwriting an existing download with the same name.
	if (stat(outPath.c_str(), &st) == 0) {
		size_t dot = safeName.find_last_of('.');
		std::string stem = (dot != std::string::npos) ? safeName.substr(0, dot) : safeName;
		std::string ext = (dot != std::string::npos) ? safeName.substr(dot) : "";
		outPath = dlDir + "/" + stem + "_" + std::to_string(osGetTime() % 100000) + ext;
	}

	FILE *rawFile = fopen(outPath.c_str(), "wb");
	if (!rawFile) {
		if (cb) {
			cb("", false);
		}
		return;
	}
	auto filePtr = std::shared_ptr<FILE>(rawFile, [](FILE *f) {
		if (f) {
			fclose(f);
		}
	});
	auto writeFailed = std::make_shared<bool>(false);

	Network::HttpRequest req;
	req.url = url;
	req.method = "GET";
	req.timeoutSeconds = 180;
	req.bodyWriter = [filePtr, writeFailed](const char *data, size_t len) -> size_t {
		if (*writeFailed) {
			return 0;
		}
		size_t written = fwrite(data, 1, len, filePtr.get());
		if (written != len) {
			*writeFailed = true;
			return 0;
		}
		return written;
	};

	bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(req), Network::RequestPriority::BACKGROUND,
	    [filePtr, writeFailed, outPath, cb](const Network::HttpResponse &resp) mutable {
		    filePtr.reset();
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300 && !(*writeFailed);
		    if (!ok) {
			    remove(outPath.c_str());
		    }
		    if (cb) {
			    cb(ok ? outPath : "", ok);
		    }
	    });
	if (!queued) {
		filePtr.reset();
		remove(outPath.c_str());
		if (cb) {
			cb("", false);
		}
	}
}

void DiscordClient::fetchInviteInfo(const std::string &code, std::function<void(const InviteInfo &, bool)> cb) {
	if (code.empty()) {
		if (cb) {
			cb(InviteInfo(), false);
		}
		return;
	}
	{
		std::lock_guard<std::recursive_mutex> lock(clientMutex);
		auto it = inviteCache.find(code);
		if (it != inviteCache.end() && (it->second.loaded || it->second.failed)) {
			if (cb) {
				cb(it->second, it->second.loaded);
			}
			return;
		}
		if (inviteFetching.count(code) > 0) {
			return;
		}
		inviteFetching.insert(code);
	}

	std::map<std::string, std::string> headers;
	if (!token.empty()) {
		headers["Authorization"] = token;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/invites/" + urlEncode(code) + "?with_counts=true", "GET", "",
	    Network::RequestPriority::BACKGROUND,
	    [this, code, cb](const Network::HttpResponse &resp) {
		    InviteInfo info;
		    info.code = code;
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    rapidjson::Document doc;
			    doc.Parse(resp.body.c_str());
			    if (!doc.HasParseError() && doc.IsObject()) {
				    if (doc.HasMember("guild") && doc["guild"].IsObject()) {
					    info.guildId = Utils::Json::getString(doc["guild"], "id");
					    info.guildName = Utils::Json::getString(doc["guild"], "name");
					    info.guildIcon = Utils::Json::getString(doc["guild"], "icon");
				    }
				    if (doc.HasMember("channel") && doc["channel"].IsObject()) {
					    info.channelName = Utils::Json::getString(doc["channel"], "name");
				    }
				    info.memberCount = Utils::Json::getInt(doc, "approximate_member_count", 0);
				    info.presenceCount = Utils::Json::getInt(doc, "approximate_presence_count", 0);
				    info.loaded = !info.guildName.empty();
			    }
		    }
		    info.failed = !info.loaded;
		    {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    inviteFetching.erase(code);
			    inviteCache[code] = info;
		    }
		    Utils::requestRedraw();
		    if (cb) {
			    cb(info, info.loaded);
		    }
	    },
	    headers);
}

InviteInfo DiscordClient::getCachedInviteInfo(const std::string &code) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	auto it = inviteCache.find(code);
	if (it != inviteCache.end()) {
		return it->second;
	}
	InviteInfo empty;
	empty.code = code;
	return empty;
}

bool DiscordClient::hasGuildPermission(const std::string &guildId, uint64_t perm) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	if (guildId.empty() || guildId == "DM") {
		return false;
	}
	const Guild *guild = getGuildPtr(guildId);
	if (!guild) {
		return false;
	}
	uint64_t base = calcBasePermissions(*guild, currentUser.id, guild->myRoles);
	return (base & Permissions::ADMINISTRATOR) != 0 || (base & perm) != 0;
}

bool DiscordClient::hasChannelPermission(const std::string &channelId, uint64_t perm) {
	std::lock_guard<std::recursive_mutex> lock(clientMutex);
	std::string guildId = getGuildIdFromChannel(channelId);
	if (guildId.empty() || guildId == "DM") {
		return false;
	}
	const Guild *guild = getGuildPtr(guildId);
	if (!guild) {
		return false;
	}
	for (const auto &ch : guild->channels) {
		if (ch.id == channelId) {
			uint64_t perms = computeChannelPermissions(*guild, ch, currentUser.id, guild->myRoles);
			return (perms & Permissions::ADMINISTRATOR) != 0 || (perms & perm) != 0;
		}
	}
	return false;
}

void DiscordClient::kickMember(const std::string &guildId, const std::string &userId, SuccessCallback cb) {
	if (token.empty() || guildId.empty() || userId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/guilds/" + guildId + "/members/" + userId, "DELETE", "",
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    if (cb) {
			    cb(resp.success && resp.statusCode >= 200 && resp.statusCode < 300);
		    }
	    },
	    {{"Authorization", token}});
}

void DiscordClient::banMember(const std::string &guildId, const std::string &userId, SuccessCallback cb) {
	if (token.empty() || guildId.empty() || userId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/guilds/" + guildId + "/bans/" + userId, "PUT", "{\"delete_message_seconds\":0}",
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    if (cb) {
			    cb(resp.success && resp.statusCode >= 200 && resp.statusCode < 300);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::timeoutMember(const std::string &guildId, const std::string &userId, int minutes,
                                  SuccessCallback cb) {
	if (token.empty() || guildId.empty() || userId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> w(s);
	w.StartObject();
	w.Key("communication_disabled_until");
	if (minutes <= 0) {
		w.Null();
	} else {
		time_t until = time(nullptr) + (time_t)minutes * 60;
		struct tm gmt;
		gmtime_r(&until, &gmt);
		char isoBuf[80];
		snprintf(isoBuf, sizeof(isoBuf), "%04d-%02d-%02dT%02d:%02d:%02d.000Z", gmt.tm_year + 1900, gmt.tm_mon + 1,
		         gmt.tm_mday, gmt.tm_hour, gmt.tm_min, gmt.tm_sec);
		w.String(isoBuf);
	}
	w.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/guilds/" + guildId + "/members/" + userId, "PATCH", s.GetString(),
	    Network::RequestPriority::INTERACTIVE,
	    [cb](const Network::HttpResponse &resp) {
		    if (cb) {
			    cb(resp.success && resp.statusCode >= 200 && resp.statusCode < 300);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::editChannelTopic(const std::string &channelId, const std::string &topic, SuccessCallback cb) {
	if (token.empty() || channelId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	rapidjson::StringBuffer s;
	rapidjson::Writer<rapidjson::StringBuffer> w(s);
	w.StartObject();
	w.Key("topic");
	w.String(topic.c_str());
	w.EndObject();

	Network::NetworkManager::getInstance().enqueue(
	    "https://discord.com/api/v10/channels/" + channelId, "PATCH", s.GetString(),
	    Network::RequestPriority::INTERACTIVE,
	    [this, channelId, topic, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    for (auto &g : guilds) {
				    for (auto &ch : g.channels) {
					    if (ch.id == channelId) {
						    ch.topic = topic;
						    break;
					    }
				    }
			    }
			    guildDataDirty.store(true);
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}, {"Content-Type", "application/json"}});
}

void DiscordClient::toggleMemberRole(const std::string &guildId, const std::string &userId, const std::string &roleId,
                                     bool add, SuccessCallback cb) {
	if (token.empty() || guildId.empty() || userId.empty() || roleId.empty()) {
		if (cb) {
			cb(false);
		}
		return;
	}
	std::string url = "https://discord.com/api/v10/guilds/" + guildId + "/members/" + userId + "/roles/" + roleId;
	Network::NetworkManager::getInstance().enqueue(
	    url, add ? "PUT" : "DELETE", "", Network::RequestPriority::INTERACTIVE,
	    [this, guildId, userId, roleId, add, cb](const Network::HttpResponse &resp) {
		    bool ok = resp.success && resp.statusCode >= 200 && resp.statusCode < 300;
		    if (ok) {
			    std::lock_guard<std::recursive_mutex> lock(clientMutex);
			    if (Guild *g = findGuildLocked(guildId)) {
				    for (auto &m : g->members) {
					    if (m.user_id == userId) {
						    auto it = std::find(m.role_ids.begin(), m.role_ids.end(), roleId);
						    if (add && it == m.role_ids.end()) {
							    m.role_ids.push_back(roleId);
						    } else if (!add && it != m.role_ids.end()) {
							    m.role_ids.erase(it);
						    }
						    break;
					    }
				    }
			    }
		    }
		    if (cb) {
			    cb(ok);
		    }
	    },
	    {{"Authorization", token}});
}

} // namespace Discord
