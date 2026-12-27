#include "grok_chat_projection.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/session_contracts.h>
#include <logonomic_cli_addon/sha256.h>

#include <algorithm>
#include <utility>

namespace grok {
namespace addon = logonomic::cli_addon;
namespace j = addon::json;
namespace {

std::string identity(std::string_view kind, const std::string& native)
{
    return std::string(kind) + addon::to_hex(addon::Sha256::digest(native));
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

std::string session(const Json& params)
{
    auto id = j::text(params, "sessionId");
    return id.empty() ? j::text(params, "session_id") : id;
}

std::string tool_call(const Json& params)
{
    auto id = j::text(params, "toolCallId");
    if (id.empty()) id = j::text(params, "tool_call_id");
    if (id.empty()) id = j::text(j::member(params, "toolCall"), "toolCallId");
    return id;
}

std::string label(std::string value, const char* fallback)
{
    return value.empty() || value.size() > addon::k_max_session_chat_label_bytes ? fallback : value;
}

bool scalar_choice(const Json& value, const Json& options)
{
    if (!value.is_string() || !options.is_array()) return false;
    return std::any_of(options.as_array().begin(), options.as_array().end(), [&](const Json& option) {
        return j::member(option, "label") == value;
    });
}

addon::Session_chat_record_state state(const std::string& value)
{
    if (value == "failed") return addon::Session_chat_record_state::FAILED;
    if (value == "cancelled" || value == "canceled") return addon::Session_chat_record_state::CANCELLED;
    if (value == "completed") return addon::Session_chat_record_state::COMPLETED;
    return addon::Session_chat_record_state::IN_PROGRESS;
}

} // namespace

std::vector<addon::Session_chat_feature> chat_features(bool image_input, bool file_input)
{
    return {{"text", true, {}}, {"markdown", true, {}}, {"reasoning", true, {}},
        {"tools", true, {}}, {"image", true, {}}, {"audio", true, {}}, {"file", true, {}},
        {"input_text", true, {}}, {"approval", true, {}}, {"choice", true, {}},
        {"form", true, {}}, {"url", true, {}}, {"resources", true, {}},
        {"input_image", image_input, image_input ? "" : "native_image_input_unavailable"},
        {"input_audio", false, "native_audio_input_unavailable"},
        {"input_file", file_input, file_input ? "" : "native_file_input_unavailable"},
        {"widgets", false, "native_mcp_apps_unavailable"}};
}

std::optional<Chat_request> chat_request(const Json& frame)
{
    if (!frame.find("id")) return {};
    const auto [method, params] = envelope(frame);
    if (method != "session/request_permission" && method != "x.ai/ask_user_question" &&
        method != "x.ai/exit_plan_mode" && method != "x.ai/mcp/elicit") return {};
    const auto& id = j::member(frame, "id");
    if (!id.is_string() && !id.is_integer()) return {};
    Chat_request result;
    result.session = session(*params);
    result.method = method;
    result.tool_call = tool_call(*params);
    result.native_id = id;
    result.parameters = *params;
    if (result.session.empty() || result.tool_call.empty()) return {};
    auto& request = result.request;
    request.id = identity("rpc-", addon::serialize_json(id));
    request.record_id = identity("tool-", result.tool_call);
    request.message_id = request.record_id;
    request.response_available = true;
    request.title = "Grok";
    if (method == "session/request_permission") {
        request.kind = addon::Session_chat_request_kind::APPROVAL;
        request.title = "Tool permission";
        request.prompt = j::text(j::member(*params, "toolCall"), "title");
        Json decisions = Json::array();
        const auto& options = j::member(*params, "options");
        if (!options.is_array() || options.as_array().empty()) return {};
        for (const auto& option : options.as_array()) {
            const auto option_id = j::text(option, "optionId");
            if (option_id.empty()) return {};
            decisions.push_back(j::object({{"id", Json(option_id)},
                {"label", Json(label(j::text(option, "name"), "Permission"))}, {"value", Json(option_id)}}));
        }
        request.data = j::object({{"decisions", std::move(decisions)}, {"detail", *params}});
    }
    else if (method == "x.ai/exit_plan_mode") {
        request.kind = addon::Session_chat_request_kind::APPROVAL;
        request.title = "Plan approval";
        request.prompt = j::text(*params, "planContent");
        Json decisions = Json::array();
        for (const auto& [id, text] : {std::pair{"approved", "Approve plan"},
                std::pair{"abandoned", "Abandon plan"}})
            decisions.push_back(j::object({{"id", Json(id)}, {"label", Json(text)}, {"value", Json(id)}}));
        request.data = j::object({{"decisions", std::move(decisions)}, {"detail", *params}});
    }
    else if (method == "x.ai/ask_user_question") {
        request.kind = addon::Session_chat_request_kind::CHOICE;
        request.title = "Question";
        Json questions = Json::array();
        const auto& native = j::member(*params, "questions");
        if (!native.is_array() || native.as_array().empty()) return {};
        std::size_t index = 0;
        for (const auto& question : native.as_array()) {
            Json options = Json::array();
            const auto& choices = j::member(question, "options");
            if (!choices.is_array()) return {};
            for (const auto& choice : choices.as_array()) options.push_back(j::object({
                {"label", j::member(choice, "label")}, {"value", j::member(choice, "label")},
                {"description", j::member(choice, "description")}}));
            questions.push_back(j::object({{"id", Json(std::to_string(index++))},
                {"label", j::member(question, "question")}, {"prompt", j::member(question, "question")},
                {"multiple", Json(j::member(question, "multiSelect") == Json(true) ||
                    j::member(question, "multi_select") == Json(true))}, {"options", std::move(options)}}));
        }
        request.data = j::object({{"questions", std::move(questions)}, {"detail", *params}});
    }
    else {
        request.prompt = j::text(*params, "message");
        if (j::text(*params, "mode") == "url") {
            request.kind = addon::Session_chat_request_kind::URL;
            request.data = j::object({{"url", j::member(*params, "url")}, {"detail", *params}});
        }
        else {
            request.kind = addon::Session_chat_request_kind::FORM;
            auto schema = j::member(*params, "requestedSchema");
            if (schema.is_null()) schema = j::object({{"type", Json("object")}, {"properties", Json::object()}});
            if (!schema.is_object()) return {};
            request.data = j::object({{"schema", schema}, {"detail", *params}});
            if (j::text(schema, "type") != "object") request.data.set("response_wrapper", Json("value"));
        }
    }
    return result;
}

std::optional<std::pair<std::string, std::string>> chat_resolved(const Json& frame)
{
    const auto [method, params] = envelope(frame);
    const auto& update = j::member(*params, "update");
    if (method != "x.ai/session_notification" || j::text(update, "sessionUpdate") != "interaction_resolved") return {};
    return std::pair{session(*params), tool_call(update)};
}

std::optional<Json> chat_answer(const Chat_request& request, bool cancelled, const Json& answer)
{
    if (!answer.is_object()) return {};
    Json result;
    if (request.method == "session/request_permission") {
        Json outcome;
        if (cancelled) outcome = j::object({{"outcome", Json("cancelled")}});
        else {
            const auto selected = j::text(answer, "decision");
            const auto& options = j::member(request.parameters, "options");
            if (!std::any_of(options.as_array().begin(), options.as_array().end(), [&](const Json& option) {
                    return j::text(option, "optionId") == selected;
                })) return {};
            outcome = j::object({{"outcome", Json("selected")}, {"optionId", Json(selected)}});
        }
        return j::object({{"outcome", std::move(outcome)}});
    }
    if (request.method == "x.ai/exit_plan_mode") {
        const auto decision = cancelled ? "cancelled" : j::text(answer, "decision");
        if (decision != "approved" && decision != "abandoned" && decision != "cancelled") return {};
        result = j::object({{"outcome", Json(decision)}});
    }
    else if (request.method == "x.ai/ask_user_question") {
        if (cancelled) result = j::object({{"outcome", Json("cancelled")}});
        else {
            const auto& supplied = j::member(answer, "answers");
            const auto& questions = j::member(request.parameters, "questions");
            if (!supplied.is_object() || supplied.as_object().size() != questions.as_array().size()) return {};
            Json answers = Json::object();
            std::size_t index = 0;
            for (const auto& question : questions.as_array()) {
                const auto& value = j::member(supplied, std::to_string(index++));
                const auto& options = j::member(question, "options");
                const bool multiple = j::member(question, "multiSelect") == Json(true) ||
                    j::member(question, "multi_select") == Json(true);
                Json values = Json::array();
                if (multiple) {
                    if (!value.is_array()) return {};
                    for (const auto& selected : value.as_array()) {
                        if (!scalar_choice(selected, options)) return {};
                        values.push_back(selected);
                    }
                }
                else {
                    if (!scalar_choice(value, options)) return {};
                    values.push_back(value);
                }
                answers.set(j::text(question, "question"), std::move(values));
            }
            result = j::object({{"outcome", Json("accepted")}, {"answers", std::move(answers)}});
        }
    }
    else if (request.method == "x.ai/mcp/elicit") {
        result = j::object({{"outcome", Json(cancelled ? "cancel" : "accept")}});
        if (!cancelled && j::text(request.parameters, "mode") != "url") {
            const auto scalar = j::text(request.request.data, "response_wrapper") == "value";
            if (scalar && !answer.find("value")) return {};
            result.set("content", scalar ? j::member(answer, "value") : answer);
        }
    }
    else return {};
    // ACP extension responses wrap the provider's JSON response in `result`.
    return j::object({{"result", std::move(result)}});
}

Chat_projection::Chat_projection(std::string session,
    std::shared_ptr<addon::Session_chat_channel> channel)
    : m_session(std::move(session)), m_channel(std::move(channel))
{}

void Chat_projection::close(std::string reason) { m_channel->invalidate(std::move(reason)); }

addon::Session_chat_record& Chat_projection::record(const std::string& id)
{
    const auto found = m_positions.find(id);
    if (found != m_positions.end()) return m_records[found->second];
    m_positions.emplace(id, m_records.size());
    m_records.emplace_back();
    m_records.back().id = id;
    return m_records.back();
}

std::optional<addon::Session_chat_resource> Chat_projection::resource(std::string bytes, std::string mime)
{
    const auto key = mime + ":" + addon::to_hex(addon::Sha256::digest(bytes));
    if (const auto found = m_resources.find(key); found != m_resources.end()) return found->second;
    addon::Session_chat_resource resource{addon::random_nonce_hex(), "1", std::move(mime), bytes.size()};
    if (!m_channel->add_resource(resource, std::move(bytes))) {
        close("native_chat_resource_capacity"); return {};
    }
    m_resources.emplace(key, resource);
    return resource;
}

void Chat_projection::changed(const addon::Session_chat_record& record)
{
    const auto position = m_positions.at(record.id);
    addon::Session_chat_change change;
    change.kind   = addon::Session_chat_change_kind::UPSERT;
    change.record = record;
    if (position) change.after_id = m_records[position - 1].id;
    m_changes.push_back(std::move(change));
}

void Chat_projection::data(addon::Session_chat_record& record, Json value)
{
    const auto bytes = addon::serialize_json(value);
    record.data_resource.reset();
    if (bytes.size() > addon::k_max_session_chat_data_bytes) {
        record.data = Json::object();
        record.data_resource = resource(bytes, "application/json");
    }
    else record.data = std::move(value);
}

void Chat_projection::content(const Json& content, std::string id, std::string message,
    std::string turn, std::string role, bool reasoning, bool append)
{
    const auto type = j::text(content, "type");
    const auto record_id = identity("block-", id);
    auto& output = record(record_id);
    if (!output.message_id.empty()) ++output.revision;
    if (append) {
        const auto text = j::text(content, "text");
        output.text += text;
        addon::Session_chat_change change;
        change.kind     = addon::Session_chat_change_kind::APPEND_TEXT;
        change.id       = output.id;
        change.revision = output.revision;
        change.text     = text;
        m_changes.push_back(std::move(change));
        return;
    }
    output.message_id = identity("message-", message);
    output.turn_id = turn.empty() ? std::string{} : identity("turn-", turn);
    output.role = role;
    output.state = role == "assistant" ? addon::Session_chat_record_state::IN_PROGRESS : addon::Session_chat_record_state::COMPLETED;
    output.phase = reasoning ? addon::Session_chat_phase::COMMENTARY : addon::Session_chat_phase::UNKNOWN;
    if (type == "text") {
        output.kind = reasoning ? addon::Session_chat_record_kind::REASONING : addon::Session_chat_record_kind::MARKDOWN;
        output.text = j::text(content, "text");
    }
    else if (type == "image" || type == "audio") {
        const auto bytes = addon::decode_base64(j::text(content, "data"));
        if (!bytes) { close("native_chat_media_invalid"); return; }
        output.kind = type == "image" ? addon::Session_chat_record_kind::IMAGE : addon::Session_chat_record_kind::AUDIO;
        output.resource = resource(*bytes, j::text(content, "mimeType"));
    }
    else if (type == "resource") {
        const auto& embedded = j::member(content, "resource");
        const auto text = j::text(embedded, "text");
        const auto blob = j::text(embedded, "blob");
        std::optional<std::string> bytes = blob.empty() ? std::optional(text) : addon::decode_base64(blob);
        if (!bytes) { close("native_chat_resource_invalid"); return; }
        output.kind = addon::Session_chat_record_kind::FILE;
        output.label = label(j::text(embedded, "uri"), "Resource");
        output.resource = resource(*bytes, label(j::text(embedded, "mimeType"), "application/octet-stream"));
    }
    else {
        output.kind = addon::Session_chat_record_kind::FILE;
        output.label = label(j::text(content, "name"), "Native resource");
        data(output, j::object({{"native", content}}));
        // A URI is display metadata. It grants no local path or URL read.
    }
    changed(output);
}

void Chat_projection::tool(const Json& update, const std::string& turn)
{
    const auto call = tool_call(update);
    if (call.empty()) { close("native_chat_tool_identity_missing"); return; }
    auto& native = m_tools[call];
    if (!native.is_object()) native = Json::object();
    for (const auto& member : update.as_object()) native.set(member.name, member.value);
    auto& output = record(identity("tool-", call));
    if (!output.message_id.empty()) ++output.revision;
    output.message_id = turn.empty() ? output.id : identity("message-", turn + ":assistant");
    output.turn_id = turn.empty() ? std::string{} : identity("turn-", turn);
    output.role = "assistant";
    output.kind = addon::Session_chat_record_kind::TOOL_CALL;
    output.tool_call_id = identity("call-", call);
    output.label = label(j::text(native, "title"), "Tool");
    output.state = state(j::text(native, "status"));
    data(output, j::object({{"native", native}}));
    changed(output);
    const auto& contents = j::member(native, "content");
    const auto& raw = j::member(native, "rawOutput");
    if (contents.is_array() || !raw.is_null()) {
        auto& result = record(identity("result-", call));
        if (!result.message_id.empty()) ++result.revision;
        result.message_id = identity("message-", call + ":result");
        result.turn_id = turn.empty() ? std::string{} : identity("turn-", turn);
        result.role = "tool";
        result.kind = addon::Session_chat_record_kind::TOOL_RESULT;
        result.tool_call_id = identity("call-", call);
        result.label = label(j::text(native, "title"), "Tool result");
        result.state = state(j::text(native, "status"));
        result.text.clear();
        if (contents.is_array()) for (const auto& item : contents.as_array()) {
            if (j::text(item, "type") == "content" && j::text(j::member(item, "content"), "type") == "text")
                result.text += j::text(j::member(item, "content"), "text");
        }
        data(result, j::object({{"native", native}}));
        changed(result);
        if (contents.is_array()) {
            std::size_t index = 0;
            for (const auto& item : contents.as_array()) {
                const auto& value = j::member(item, "content");
                if (j::text(item, "type") == "content" && j::text(value, "type") != "text") {
                    content(value, call + ":media:" + std::to_string(index), call + ":result",
                        turn, "tool", false, false);
                }
                ++index;
            }
        }
    }
    m_chunk.clear();
    m_chunk_group.clear();
}

void Chat_projection::completed(const std::string& turn, const std::string& reason, const Json& detail)
{
    if (turn.empty() || reason.empty()) { close("native_chat_completion_identity_missing"); return; }
    const auto id = identity("turn-", turn);
    const bool failed = reason == "error" || reason == "rate_limit";
    for (auto& record : m_records) {
        if (record.turn_id != id || (record.state != addon::Session_chat_record_state::IN_PROGRESS &&
            !(record.role == "user" && reason == "cancelled"))) continue;
        record.state = reason == "cancelled" ? addon::Session_chat_record_state::CANCELLED :
            failed ? addon::Session_chat_record_state::FAILED : addon::Session_chat_record_state::COMPLETED;
        ++record.revision;
        changed(record);
    }
    if (failed || reason == "cancelled") {
        auto& terminal = record(identity("terminal-", turn));
        if (!terminal.message_id.empty()) ++terminal.revision;
        terminal.message_id = identity("message-", turn + ":assistant");
        terminal.turn_id = id;
        terminal.role = "assistant";
        terminal.kind = addon::Session_chat_record_kind::TEXT;
        terminal.state = failed ? addon::Session_chat_record_state::FAILED : addon::Session_chat_record_state::CANCELLED;
        terminal.label = reason;
        terminal.text = j::text(detail, "agentResult");
        if (terminal.text.empty()) terminal.text = j::text(detail, "agent_result");
        data(terminal, j::object({{"native_completion", detail}}));
        changed(terminal);
    }
    m_chunk.clear();
    m_chunk_group.clear();
}

void Chat_projection::update(const Json& params)
{
    const auto& update = j::member(params, "update");
    const auto& meta = j::member(params, "_meta");
    const auto event_id = j::text(meta, "eventId");
    if (!event_id.empty()) {
        if (!m_events.insert(event_id).second) return;
    }
    const auto kind = j::text(update, "sessionUpdate");
    auto turn = j::text(meta, "promptId");
    if (turn.empty()) turn = m_turn;
    if (kind == "agent_message_chunk" || kind == "agent_thought_chunk" || kind == "user_message_chunk") {
        if (event_id.empty()) { close("native_chat_content_identity_missing"); return; }
        const auto& value = j::member(update, "content");
        const bool user = kind == "user_message_chunk";
        const bool reasoning = kind == "agent_thought_chunk";
        const auto group = turn + ":" + kind;
        const bool text = j::text(value, "type") == "text";
        const bool append = text && !m_chunk.empty() && m_chunk_group == group;
        if (!append) {
            m_chunk = event_id;
            m_chunk_group = group;
        }
        content(value, m_chunk, turn.empty() ? m_chunk : turn + (user ? ":user" : ":assistant"),
            turn, user ? "user" : "assistant", reasoning, append);
        // Only contiguous text chunks share a block. Media retains its native
        // identity and ends the text run before any following text arrives.
        if (!text) {
            m_chunk.clear();
            m_chunk_group.clear();
        }
    }
    else if (kind == "tool_call" || kind == "tool_call_update") tool(update, turn);
    else if (kind == "turn_completed") completed(j::text(update, "prompt_id"), j::text(update, "stop_reason"), update);
}

void Chat_projection::publish()
{
    std::vector<addon::Session_chat_pending_request> requests;
    for (const auto& [id, request] : m_requests) requests.push_back(request.request);
    if (!m_channel->change_records(std::exchange(m_changes, {})) || !m_channel->replace_requests(std::move(requests)))
        close("native_chat_projection_invalid");
}

void Chat_projection::event(const Json& frame)
{
    if (m_channel->closed() || m_channel->unavailable_reason()) return;
    const auto [method, params] = envelope(frame);
    if (method == "x.ai/sessions/changed") {
        const auto& removed = j::member(*params, "removed");
        if (removed.is_array()) for (const auto& id : removed.as_array()) if (id == Json(m_session)) {
            close("native_chat_session_closed"); return;
        }
        const auto& upserted = j::member(*params, "upserted");
        if (upserted.is_array()) for (const auto& row : upserted.as_array()) if (session(row) == m_session) {
            if (j::member(row, "resident") != Json(true) || j::text(row, "activity") == "dead" || j::text(row, "activity") == "dormant") {
                close("native_chat_session_closed"); return;
            }
            const bool available = j::text(row, "activity") != "needs_input";
            m_channel->set_input_available(available, available ? std::string{} : "native_interaction_pending");
        }
        return;
    }
    if (session(*params) != m_session) return;
    if (const auto request = chat_request(frame)) {
        if (const auto found = m_requests.find(request->request.id); found != m_requests.end()) {
            if (found->second.parameters != request->parameters) close("native_chat_request_identity_changed");
            return;
        }
        auto projected = *request;
        const auto bytes = addon::serialize_json(projected.request.data);
        if (bytes.size() > addon::k_max_session_chat_data_bytes) {
            projected.request.data_resource = resource(bytes, "application/json");
            projected.request.data = Json::object();
        }
        if (projected.request.prompt.size() > addon::k_max_session_chat_text_chunk_bytes) {
            // Full native details remain in the typed data resource.
            projected.request.prompt = projected.request.title;
        }
        m_requests[projected.request.id] = std::move(projected);
    }
    else if (const auto resolved = chat_resolved(frame)) {
        for (auto iterator = m_requests.begin(); iterator != m_requests.end();) {
            if (iterator->second.tool_call == resolved->second) iterator = m_requests.erase(iterator);
            else ++iterator;
        }
    }
    else if (method == "session/update" || method == "x.ai/session/update") update(*params);
    else if (method == "x.ai/session/prompt_complete") completed(j::text(*params, "promptId"), j::text(*params, "stopReason"), *params);
    else if (method == "x.ai/queue/changed") {
        const auto turn = j::text(*params, "runningPromptId");
        if (!turn.empty()) m_turn = turn;
    }
    publish();
}

} // namespace grok
