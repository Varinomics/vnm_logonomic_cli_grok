#include "grok_chat_native.h"
#include "grok_chat_projection.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/session_chat.h>
#include <logonomic_cli_addon/sha256.h>

#include <algorithm>
#include <charconv>
#include <limits>
#include <string_view>
#include <utility>

namespace grok {
namespace addon = logonomic::cli_addon;
namespace j = addon::json;
namespace {

// What one reply to the adapter carries. A longer event goes alone.
constexpr std::size_t k_event_page_bytes = 8 * 1024 * 1024;

// The leader receives an ACP line as a string inside its own JSON frame.
bool fits_grok(const std::string& line)
{
    if (line.size() >= k_grok_message_bytes) return false;
    return addon::serialize_json(j::object({{"type", Json("acp")}, {"payload", Json(line)}})).size() <=
        k_grok_message_bytes;
}

Json unavailable(std::string reason)
{
    return j::object({{"available", Json(false)}, {"reason", Json(std::move(reason))}});
}

Json disposition(const char* value, std::string reason, std::string receipt = {})
{
    auto result = j::object({{"disposition", Json(value)}});
    if (std::string_view(value) == "accepted") result.set("data", Json::object());
    else result.set("reason", Json(std::move(reason)));
    if (!receipt.empty()) result.set("receipt", Json(std::move(receipt)));
    return result;
}

bool nonce(const std::string& value)
{
    return value.size() == 32 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::optional<std::uint64_t> number(const std::string& value)
{
    std::uint64_t parsed = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
    return !value.empty() && result.ec == std::errc{} && result.ptr == value.data() + value.size()
        ? std::optional(parsed) : std::nullopt;
}

bool resident(const Json& row)
{
    return j::member(row, "resident") == Json(true) &&
        j::text(j::member(row, "origin"), "kind") == "local" &&
        j::text(row, "activity") != "dormant" && j::text(row, "activity") != "dead";
}

std::pair<std::string, const Json*> envelope(const Json& frame)
{
    auto method = j::text(frame, "method");
    const Json* params = &j::member(frame, "params");
    if (method.starts_with('_')) {
        method.erase(0, 1);
        if (j::text(*params, "method") == method) params = &j::member(*params, "params");
    }
    return {method, params};
}

std::string interaction_kind(const std::string& method)
{
    if (method == "session/request_permission") return "permission";
    if (method == "x.ai/ask_user_question") return "question";
    if (method == "x.ai/exit_plan_mode") return "plan_approval";
    if (method == "x.ai/mcp/elicit") return "mcp_elicitation";
    return {};
}

Json open_result(const std::string& stream, const std::string& session,
    const std::string& title, bool input, bool image_input, bool file_input)
{
    addon::Session_chat_open_result result;
    result.available = true;
    result.stream_id = stream;
    result.conversation_id = session;
    result.title = title;
    result.features = chat_features(image_input, file_input);
    result.input_available = input;
    if (!input) result.input_reason = "native_interaction_pending_in_terminal";
    return addon::encode_session_chat_open_result(result);
}

} // namespace

Chat_native::Chat_native(std::string token) : m_token(std::move(token)) {}

bool Chat_native::pending() const { return m_pending.has_value(); }

void Chat_native::finish(Json result)
{
    // A prepared line still belongs to this request until take_write().
    // In particular, tick() can expire the request between preparation and dispatch.
    m_write.clear();
    const bool first_reader = m_pending && m_pending->first_reader;
    const bool admitted     = first_reader && j::member(result, "available") == Json(true);
    if (first_reader && !admitted) {
        // Events can precede the subscription reply. Only an admitted reader
        // will drain them, including while its views are closed.
        m_consumer.clear();
        m_events.clear();
        m_sequence = 0;
        m_catalog = Json::array();
        m_catalog_id.clear();
    }
    result.set("native_instance", Json(m_instance));
    m_reply = Reply{std::move(result), admitted};
    m_pending.reset();
}

void Chat_native::fail(std::string reason)
{
    if (m_pending && (m_pending->operation == "chat-submit" || m_pending->operation == "chat-respond")) {
        mutation(disposition(m_pending->dispatched ? "uncertain" : "unavailable", std::move(reason)));
    }
    else finish(unavailable(std::move(reason)));
}

void Chat_native::query(std::string method, Json params)
{
    m_pending->native_id = "logonomic-chat-" + std::to_string(++m_next_request);
    m_write = addon::serialize_json(j::object({{"jsonrpc", Json("2.0")},
        {"id", Json(m_pending->native_id)}, {"method", Json(std::move(method))}, {"params", std::move(params)}}));
}

void Chat_native::request(const Json& request)
{
    // The private endpoint admits one caller at a time. A violated transport
    // invariant retires authority instead of replacing an in-flight operation.
    if (m_pending) { close("native_chat_concurrent_request"); return; }
    const auto operation = j::text(request, "operation");
    const auto consumer = j::text(request, "consumer");
    const bool first_reader = m_consumer.empty();
    if (j::text(request, "token") != m_token || !nonce(consumer) ||
        (first_reader && operation != "chat-list" && operation != "chat-open") ||
        (!first_reader && m_consumer != consumer))
    {
        finish(unavailable("native_chat_launch_binding_unavailable"));
        return;
    }
    if (!m_reason.empty() || m_instance.empty()) {
        finish(unavailable(m_reason.empty() ? "native_chat_not_initialized" : m_reason));
        return;
    }
    const auto instance = j::text(request, "native_instance");
    if (!instance.empty() && instance != m_instance) {
        finish(unavailable("native_chat_instance_changed"));
        return;
    }
    m_pending = Pending{operation, j::member(request, "payload"), {}, {}, {}, {}, true, false,
        Clock::now() + std::chrono::seconds(4), first_reader};
    if (first_reader) {
        m_consumer = consumer;
    }
    const auto& payload = m_pending->payload;
    if (!payload.is_object()) { fail("native_chat_request_invalid"); return; }
    if (operation == "chat-events") {
        m_pending->deadline = Clock::now() + std::chrono::milliseconds(250);
        events();
        return;
    }
    if (operation == "chat-list") {
        if (j::text(payload, "cursor").empty()) query("_x.ai/sessions/list", Json::object());
        else receive_response(Json::object());
        return;
    }
    const auto stream_id = j::text(payload, "stream_id");
    if (!nonce(stream_id)) { fail("native_chat_stream_invalid"); return; }
    auto stream = m_streams.find(stream_id);
    if (operation == "chat-open") {
        const auto session = j::text(payload, "conversation_id");
        if (!j::bounded_string(Json(session), addon::k_max_session_chat_identity_bytes)) {
            fail("native_chat_conversation_invalid"); return;
        }
        if (stream != m_streams.end()) {
            if (!stream->second.live || stream->second.session != session) fail("native_chat_open_conflict");
            else finish(open_result(stream_id, session, stream->second.title, stream->second.input_available,
                m_image_input, m_file_input));
            return;
        }
        if (m_streams.size() >= 4096 || std::count_if(m_streams.begin(), m_streams.end(),
                [](const auto& entry) { return entry.second.live; }) >= 128)
        {
            fail("native_chat_stream_capacity"); return;
        }
        m_pending->session = session;
        query("_x.ai/sessions/list", Json::object());
        return;
    }
    if (operation == "chat-close") {
        if (stream != m_streams.end()) stream->second.live = false;
        // Local view closure never cancels/unloads the original conversation.
        finish(Json::object());
        return;
    }
    if (stream == m_streams.end()) { fail("native_chat_stream_unavailable"); return; }
    const auto operation_id = j::text(payload, "operation_id");
    if (!nonce(operation_id) || (operation != "chat-submit" && operation != "chat-respond")) {
        fail("native_chat_operation_invalid"); return;
    }
    const auto digest = addon::to_hex(addon::Sha256::digest(addon::serialize_json_canonical(payload)));
    const auto receipt = stream->second.receipts.find(operation_id);
    if (receipt != stream->second.receipts.end()) {
        if (receipt->second.first != digest) finish(disposition("rejected", "native_chat_operation_conflict"));
        else finish(receipt->second.second);
        return;
    }
    if (!stream->second.live) { fail("native_chat_stream_closed"); return; }
    if (stream->second.receipts.size() >= addon::k_max_session_chat_mutations || m_receipts >= 16384) {
        fail("native_chat_operation_capacity"); return;
    }
    m_pending->session = stream->second.session;
    if (operation == "chat-submit") {
        if (!stream->second.input_available) { fail("native_interaction_pending_in_terminal"); return; }
        const auto& prompt = j::member(payload, "prompt");
        if (!prompt.is_array() || prompt.as_array().empty()) {
            fail("native_chat_prompt_invalid"); return;
        }
        // Validate the strings here. Admission depends on the encoded frame.
        constexpr auto unbounded = std::numeric_limits<std::size_t>::max();
        for (const auto& input : prompt.as_array()) {
            const auto type = j::text(input, "type");
            const bool text = type == "text" && j::bounded_string(j::member(input, "text"), unbounded);
            const bool image = type == "image" && m_image_input &&
                j::text(input, "mimeType").starts_with("image/") &&
                j::bounded_string(j::member(input, "data"), unbounded);
            const bool file = type == "resource" && m_file_input && j::member(input, "resource").is_object();
            if (!text && !image && !file) {
                fail("native_chat_input_unavailable"); return;
            }
        }
        m_pending->prompt_id = "logonomic-chat-" + stream_id + "-" + operation_id;
        stream->second.receipts.emplace(operation_id, std::pair{digest,
            disposition("uncertain", "native_chat_operation_pending")});
        ++m_receipts;
        query("session/prompt", j::object({{"sessionId", Json(m_pending->session)}, {"prompt", prompt},
            {"_meta", j::object({{"promptId", Json(m_pending->prompt_id)}, {"verbatim", Json(true)}})}}));
    }
    else {
        const auto request_id = j::text(payload, "request_id");
        const auto found = m_requests.find(request_id);
        const auto native_request = found == m_requests.end() ? std::optional<Chat_request>{} : chat_request(found->second);
        if (!native_request || native_request->session != m_pending->session ||
            j::member(payload, "revision") != Json(1) || m_claims.contains(request_id))
        {
            fail("native_chat_request_stale"); return;
        }
        const auto answer = chat_answer(*native_request, j::text(payload, "kind") == "cancel", j::member(payload, "response"));
        if (!answer) { fail("native_chat_response_invalid"); return; }
        stream->second.receipts.emplace(operation_id, std::pair{digest,
            disposition("uncertain", "native_chat_response_unconfirmed")});
        ++m_receipts;
        m_write = addon::serialize_json(j::object({{"jsonrpc", Json("2.0")},
            {"id", native_request->native_id}, {"result", *answer}}));
    }
    if (!fits_grok(m_write)) {
        mutation(disposition("rejected", addon::reason::k_payload_too_large));
    }
}

bool Chat_native::has_mutation_write() const
{
    return !m_write.empty() && m_pending &&
        (m_pending->operation == "chat-submit" || m_pending->operation == "chat-respond");
}

std::string Chat_native::take_write()
{
    const bool committing = has_mutation_write();
    auto bytes = std::exchange(m_write, {});
    if (bytes.empty()) return bytes;
    // The stdio client consumes the delimiter before forwarding the payload.
    bytes += '\n';
    if (committing) {
        m_pending->dispatched = true;
        if (m_pending->operation == "chat-respond") {
            const auto& payload = m_pending->payload;
            m_claims.emplace(j::text(payload, "request_id"),
                j::text(payload, "stream_id") + j::text(payload, "operation_id"));
            // ACP reverse responses have no winner acknowledgement. Neither
            // socket write nor a later disappearance proves this answer won.
            mutation(disposition("uncertain", "native_chat_response_unconfirmed"));
        }
    }
    return bytes;
}

std::optional<Chat_native::Reply> Chat_native::take_reply() { return std::exchange(m_reply, {}); }

void Chat_native::mutation(Json result)
{
    if (m_pending) {
        const auto stream = m_streams.find(j::text(m_pending->payload, "stream_id"));
        if (stream != m_streams.end()) {
            const auto operation = stream->second.receipts.find(j::text(m_pending->payload, "operation_id"));
            if (operation != stream->second.receipts.end()) operation->second.second = result;
        }
    }
    finish(std::move(result));
}

void Chat_native::abandon()
{
    if (m_pending) fail("native_chat_request_cancelled");
    m_reply.reset();
    m_write.clear();
}

void Chat_native::close(std::string reason)
{
    if (!m_reason.empty()) {
        return;
    }
    m_reason = std::move(reason);
    if (m_pending) {
        fail(m_reason);
    }
    m_events.clear();
    m_streams.clear();
    m_requests.clear();
    m_interactions.clear();
    m_claims.clear();
    m_catalog = Json::array();
    m_write.clear();
}

void Chat_native::tick()
{
    if (!m_pending) return;
    if (m_pending->operation == "chat-events") events();
    else if (Clock::now() >= m_pending->deadline) fail("native_chat_timeout");
}

void Chat_native::publish(const Json& event)
{
    if (m_consumer.empty() || !m_reason.empty()) return;
    const auto bytes = addon::serialize_json(event).size();
    m_events.push_back({++m_sequence, event, bytes});
}

void Chat_native::events()
{
    const auto after = number(j::text(m_pending->payload, "cursor"));
    if (!after || *after < m_acknowledged || *after > m_sequence) { fail("native_chat_cursor_invalid"); return; }
    while (!m_events.empty() && m_events.front().sequence <= *after) m_events.pop_front();
    m_acknowledged = *after;
    if (m_events.empty() && Clock::now() < m_pending->deadline) return;
    Json frames = Json::array();
    std::uint64_t cursor = *after;
    std::size_t bytes = 0;
    for (const auto& event : m_events) {
        if (frames.as_array().size() >= k_event_page_frames || (bytes && bytes + event.bytes > k_event_page_bytes)) break;
        frames.push_back(event.value);
        bytes += event.bytes;
        cursor = event.sequence;
    }
    finish(j::object({{"available", Json(true)}, {"cursor", Json(std::to_string(cursor))}, {"events", std::move(frames)}}));
}

void Chat_native::retire(const std::string& session)
{
    for (auto& [id, stream] : m_streams) if (stream.session == session) stream.live = false;
    for (auto iterator = m_requests.begin(); iterator != m_requests.end();) {
        const auto request = chat_request(iterator->second);
        if (request && request->session == session) iterator = m_requests.erase(iterator);
        else ++iterator;
    }
    std::erase_if(m_interactions, [&](const auto& item) { return item.first.first == session; });
}

void Chat_native::receive_event(const Json& event)
{
    const auto [method, parameters] = envelope(event);
    const auto& params = *parameters;
    if (method == "x.ai/sessions/changed") {
        const auto& removed = j::member(params, "removed");
        if (removed.is_array()) for (const auto& id : removed.as_array()) if (id.is_string()) retire(id.as_string());
        const auto& changed = j::member(params, "upserted");
        if (changed.is_array()) for (const auto& row : changed.as_array()) {
            const auto session = j::text(row, "sessionId");
            if (!resident(row)) retire(session);
            else for (auto& [id, stream] : m_streams) if (stream.session == session)
                stream.input_available = j::text(row, "activity") != "needs_input";
        }
    }
    if (method == "x.ai/session_notification") {
        const auto& update = j::member(params, "update");
        if (j::text(update, "sessionUpdate") == "pending_interaction") {
            const auto key = std::pair{j::text(params, "sessionId"), j::text(update, "tool_call_id")};
            if (!j::bounded_string(Json(key.first), addon::k_max_session_chat_identity_bytes) ||
                !j::bounded_string(Json(key.second), addon::k_max_session_chat_identity_bytes))
            {
                close("native_chat_interaction_invalid"); return;
            }
            if (!m_interactions.contains(key)) {
                m_interactions.emplace(key, std::pair{j::text(update, "kind"), std::string{}});
            }
        }
    }
    if (const auto request = chat_request(event)) {
        const auto guard = m_interactions.find({request->session, request->tool_call});
        if (guard == m_interactions.end() || guard->second.first != interaction_kind(request->method) ||
            (!guard->second.second.empty() && guard->second.second != request->request.id)) return;
        guard->second.second = request->request.id;
        if (const auto previous = m_requests.find(request->request.id); previous != m_requests.end()) {
            const auto decoded = chat_request(previous->second);
            if (!decoded || decoded->parameters != request->parameters || decoded->method != request->method) {
                close("native_chat_request_identity_changed"); return;
            }
        }
        m_requests[request->request.id] = event;
    }
    if (const auto resolved = chat_resolved(event)) {
        m_interactions.erase(*resolved);
        for (auto iterator = m_requests.begin(); iterator != m_requests.end();) {
            const auto request = chat_request(iterator->second);
            if (request && request->session == resolved->first && request->tool_call == resolved->second)
                iterator = m_requests.erase(iterator);
            else ++iterator;
        }
    }
    publish(event);
    if (method == "x.ai/queue/changed" && m_pending && m_pending->operation == "chat-submit" &&
        m_pending->dispatched && j::text(params, "sessionId") == m_pending->session)
    {
        bool accepted = j::text(params, "runningPromptId") == m_pending->prompt_id;
        const auto& entries = j::member(params, "entries");
        if (entries.is_array()) for (const auto& entry : entries.as_array())
            accepted |= j::text(entry, "id") == m_pending->prompt_id;
        if (accepted) mutation(disposition("accepted", {}, m_pending->prompt_id));
    }
}

void Chat_native::receive_response(const Json& response)
{
    if (!m_pending) return;
    const auto operation = m_pending->operation;
    const auto& result = j::member(response, "result");
    if (response.find("error")) {
        if (operation == "chat-submit") mutation(disposition("rejected", "native_chat_rpc_rejected"));
        else fail("native_chat_rpc_rejected");
        return;
    }
    if (operation == "chat-list") {
        auto cursor = j::text(m_pending->payload, "cursor");
        std::uint64_t offset = 0;
        if (cursor.empty()) {
            const auto& sessions = j::member(j::member(result, "result"), "sessions");
            if (!sessions.is_array() || sessions.as_array().size() > 4096) { fail("native_chat_roster_invalid"); return; }
            m_catalog = Json::array();
            for (const auto& session : sessions.as_array()) if (resident(session)) {
                const auto id = j::text(session, "sessionId");
                auto title = j::text(session, "title");
                if (title.empty()) title = id;
                if (id.empty() || id.size() > 256 || title.size() > 1024) { fail("native_chat_roster_invalid"); return; }
                m_catalog.push_back(j::object({{"id", Json(id)}, {"title", Json(title)}}));
            }
            m_catalog_id = addon::random_nonce_hex();
        }
        else {
            if (!cursor.starts_with(m_catalog_id + ":")) { fail("native_chat_catalog_expired"); return; }
            const auto parsed = number(cursor.substr(m_catalog_id.size() + 1));
            if (!parsed || *parsed > m_catalog.as_array().size()) { fail("native_chat_cursor_invalid"); return; }
            offset = *parsed;
        }
        const auto& limit_value = j::member(m_pending->payload, "limit");
        const auto limit = limit_value.is_integer() ? limit_value.as_integer() : 0;
        if (limit < 1 || limit > 32) { fail("native_chat_limit_invalid"); return; }
        Json page = Json::array();
        for (; offset < m_catalog.as_array().size() && page.as_array().size() < static_cast<std::size_t>(limit); ++offset)
            page.push_back(m_catalog.as_array()[offset]);
        const bool more = offset < m_catalog.as_array().size();
        finish(j::object({{"available", Json(true)}, {"candidates", std::move(page)},
            {"cursor", Json(more ? m_catalog_id + ":" + std::to_string(offset) : std::string{})}, {"more", Json(more)}}));
    }
    else if (operation == "chat-open") {
        const auto& sessions = j::member(j::member(result, "result"), "sessions");
        if (sessions.is_array()) {
            const Json* selected = nullptr;
            for (const auto& session : sessions.as_array()) if (j::text(session, "sessionId") == m_pending->session && resident(session)) {
                if (selected) { fail("native_chat_session_ambiguous"); return; }
                selected = &session;
            }
            if (!selected) { fail("native_chat_session_unavailable"); return; }
            m_pending->title = j::text(*selected, "title");
            if (m_pending->title.empty()) m_pending->title = m_pending->session;
            m_pending->input_available = j::text(*selected, "activity") != "needs_input";
            query("_x.ai/session/info", j::object({{"sessionId", Json(m_pending->session)}}));
        }
        else {
            if (j::text(j::member(result, "result"), "sessionId") != m_pending->session) {
                fail("native_chat_session_unavailable"); return;
            }
            const auto id = j::text(m_pending->payload, "stream_id");
            m_streams.emplace(id, Stream{m_pending->session, m_pending->title, true, m_pending->input_available, {}});
            finish(open_result(id, m_pending->session, m_pending->title, m_pending->input_available,
                m_image_input, m_file_input));
        }
    }
    else if (operation == "chat-submit") {
        // A successful final prompt response also proves admission, though the
        // normal receipt is the earlier native queue notification.
        if (!j::text(result, "stopReason").empty()) mutation(disposition("accepted", {}, m_pending->prompt_id));
        else fail("native_chat_admission_unconfirmed");
    }
}

void Chat_native::receive(const Json& frame)
{
    if (j::text(frame, "jsonrpc") != "2.0") {
        close("native_chat_record_invalid");
        return;
    }
    const auto id = j::text(frame, "id");
    if (id == "logonomic-wake-initialize") {
        const auto& result = j::member(frame, "result");
        const auto instance = j::text(j::member(result, "_meta"), "agentInstanceId");
        if (frame.find("error") || j::member(result, "protocolVersion") != Json(1) || instance.empty() ||
            !m_instance.empty()) close("native_chat_instance_unavailable");
        else {
            m_instance = instance;
            const auto& capabilities = j::member(j::member(result, "agentCapabilities"), "promptCapabilities");
            m_image_input = j::member(capabilities, "image") == Json(true);
            m_file_input = j::member(capabilities, "embeddedContext") == Json(true);
        }
    }
    if (!m_reason.empty() || m_instance.empty()) return;
    if (frame.find("method")) {
        receive_event(frame);
    }
    else
    if (m_pending && id == m_pending->native_id) {
        receive_response(frame);
    }
}

} // namespace grok
