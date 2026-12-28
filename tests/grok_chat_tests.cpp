#include "grok_chat_native.h"
#include "grok_chat_projection.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/session_contracts.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace addon = logonomic::cli_addon;
namespace j = addon::json;
using grok::Json;
namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

Json parse(const std::string& bytes)
{
    const auto value = j::parse(bytes);
    require(value.has_value(), "invalid fixture JSON");
    return *value;
}

class Context final : public addon::Invocation_context
{
public:
    const addon::Invoke_request& request() const override { return invocation; }
    bool cancel_requested() const override { return cancelled.load(); }
    bool wait_for_cancel(int delay) override
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        return cancelled.load();
    }
    void report_progress(std::uint64_t, std::optional<std::uint64_t>, std::string) override {}
    void succeed(Json) override {}
    void fail(addon::Result_status, std::string, std::string) override {}
    bool finished() const override { return false; }
    addon::Invoke_request invocation;
    std::atomic<bool> cancelled = false;
};

Json event(std::string method, Json params)
{
    return j::object({{"jsonrpc", Json("2.0")}, {"method", Json(std::move(method))}, {"params", std::move(params)}});
}

Json content_chunk(std::string id, Json content, const char* kind = "agent_message_chunk", const char* turn = "turn-one")
{
    return event("session/update", j::object({{"sessionId", Json("native-session")},
        {"_meta", j::object({{"eventId", Json(std::move(id))}, {"promptId", Json(turn)}})},
        {"update", j::object({{"sessionUpdate", Json(kind)},
            {"content", std::move(content)}})}}));
}

Json chunk(std::string id, std::string text, const char* kind = "agent_message_chunk", const char* turn = "turn-one")
{
    return content_chunk(std::move(id), j::object({{"type", Json("text")}, {"text", Json(std::move(text))}}), kind, turn);
}

struct Protocol
{
    std::string token = addon::random_nonce_hex();
    std::string consumer = addon::random_nonce_hex();
    std::string stream = addon::random_nonce_hex();
    grok::Chat_native native{token};

    Protocol()
    {
        native.receive(parse(R"({"jsonrpc":"2.0","id":"logonomic-wake-initialize","result":{"protocolVersion":1,"agentCapabilities":{"promptCapabilities":{"image":true,"embeddedContext":true}},"_meta":{"agentInstanceId":"owned-leader"}}})"));
    }

    void request(const char* operation, Json payload)
    {
        native.request(j::object({{"operation", Json(operation)}, {"token", Json(token)},
            {"consumer", Json(consumer)}, {"native_instance", Json("owned-leader")}, {"payload", std::move(payload)}}));
    }

    Json reply(bool expect_reader = false)
    {
        auto reply = native.take_reply();
        require(reply.has_value(), "private request did not finish");
        require(reply->retain_reader == expect_reader, "reader ownership changed outside first admission");
        require(j::text(reply->value, "native_instance") == "owned-leader", "reply lost native instance");
        reply->value.erase("native_instance");
        return std::move(reply->value);
    }

    void response(const Json& query, Json result)
    {
        native.receive(j::object({{"jsonrpc", Json("2.0")},
            {"id", j::member(query, "id")}, {"result", std::move(result)}}));
    }

    void roster(const Json& query)
    {
        response(query, parse(R"({"result":{"sessions":[{"sessionId":"saved","title":"Saved","resident":false,"activity":"dormant","origin":{"kind":"local"}},{"sessionId":"native-session","title":"Original terminal","resident":true,"activity":"idle","origin":{"kind":"local"}},{"sessionId":"remote","title":"Remote","resident":true,"activity":"idle","origin":{"kind":"remote"}}]}})"));
    }

    void open(bool first_reader = true)
    {
        request("chat-open", j::object({{"stream_id", Json(stream)}, {"conversation_id", Json("native-session")}}));
        const auto query = parse(native.take_write());
        require(j::text(query, "method") == "_x.ai/sessions/list" && j::member(query, "params") == Json::object(),
            "selection must establish residency without acquiring a saved actor");
        roster(query);
        const auto subscribe = parse(native.take_write());
        require(j::text(subscribe, "method") == "_x.ai/session/info" &&
            j::text(j::member(subscribe, "params"), "sessionId") == "native-session", "open did not subscribe to selected actor");
        response(subscribe, parse(R"({"result":{"sessionId":"native-session","cwd":"/work","data":{}}})"));
        const auto opened = addon::decode_session_chat_open_result(reply(first_reader), nullptr);
        require(opened && opened->available && opened->stream_id == stream, "open did not satisfy shared contract");
    }
};

void cancelled_before_dispatch(const std::vector<Json>& interactions)
{
    Protocol fixture;
    fixture.open();
    fixture.native.receive(interactions[0]);
    fixture.native.receive(interactions[1]);
    const auto request = grok::chat_request(interactions[1]).value();
    auto answer = j::object({{"stream_id", Json(fixture.stream)}, {"operation_id", Json(addon::random_nonce_hex())},
        {"request_id", Json(request.request.id)}, {"revision", Json(1)}, {"kind", Json("answer")},
        {"response", parse(R"({"decision":"allow"})")}});
    fixture.request("chat-respond", answer);
    // The bridge ticks between preparing a native line and handing it to the writer.
    std::this_thread::sleep_for(std::chrono::seconds(4));
    fixture.native.tick();
    const auto expired = fixture.reply();
    require(j::text(expired, "disposition") == "unavailable" && j::text(expired, "reason") == "native_chat_timeout",
        "expired answer claimed dispatch");
    require(fixture.native.take_write().empty(), "an expired answer left a native line ready for dispatch");
    fixture.request("chat-respond", answer);
    require(fixture.reply() == expired && fixture.native.take_write().empty(), "expired answer replay changed");

    answer.set("operation_id", Json(addon::random_nonce_hex()));
    fixture.request("chat-respond", answer);
    fixture.native.abandon();
    require(fixture.native.take_write().empty() && !fixture.native.take_reply(), "abandoned answer escaped");
    answer.set("operation_id", Json(addon::random_nonce_hex()));
    fixture.request("chat-respond", answer);
    require(!fixture.native.take_write().empty() && j::text(fixture.reply(), "disposition") == "uncertain",
        "a cancelled caller claimed the unsubmitted answer");
}

void native_protocol(const std::vector<Json>& interactions)
{
    Protocol fixture;
    fixture.request("chat-list", parse(R"({"cursor":"","limit":32})"));
    fixture.roster(parse(fixture.native.take_write()));
    const auto listed = addon::decode_session_chat_list_result(fixture.reply(true), nullptr);
    require(listed && listed->available && listed->candidates.size() == 1 &&
        listed->candidates.front().id == "native-session", "dormant or remote conversation advertised");
    fixture.open(false);
    fixture.request("chat-events", parse(R"({"cursor":"0"})"));
    require(fixture.native.take_write().empty() && !fixture.native.take_reply(), "idle event read acquired native history");
    fixture.native.receive(chunk("event-one", "Hello"));
    fixture.native.tick();
    const auto page = fixture.reply();
    require(j::member(page, "events").as_array().size() == 1, "native event not delivered");
    fixture.request("chat-events", parse(R"({"cursor":"0"})"));
    require(fixture.reply() == page, "lost event page did not replay unchanged");

    const auto operation = addon::random_nonce_hex();
    const auto input = j::object({{"stream_id", Json(fixture.stream)}, {"operation_id", Json(operation)},
        {"prompt", parse(R"([{"type":"text","text":"A human message"}])")}});
    fixture.request("chat-submit", input);
    const auto prompt = parse(fixture.native.take_write());
    require(j::text(prompt, "method") == "session/prompt" &&
        j::text(j::member(prompt, "params"), "sessionId") == "native-session", "text retargeted or bypassed native prompt");
    require(!fixture.native.take_reply(), "writing bytes claimed acceptance");
    const auto prompt_id = j::text(j::member(j::member(prompt, "params"), "_meta"), "promptId");
    fixture.native.receive(event("_x.ai/queue/changed", j::object({
        {"sessionId", Json("native-session")}, {"runningPromptId", Json(prompt_id)}, {"entries", Json::array()}})));
    const auto accepted = fixture.reply();
    const auto receipt = addon::decode_session_chat_mutation_result(accepted, nullptr);
    require(receipt && receipt->disposition == addon::Session_chat_disposition::ACCEPTED &&
        receipt->receipt == prompt_id, "native queue admission did not retain receipt");
    fixture.request("chat-submit", input);
    require(fixture.reply() == accepted && fixture.native.take_write().empty(), "duplicate input dispatched twice");
    auto changed = input;
    changed.set("prompt", parse(R"([{"type":"text","text":"Changed"}])"));
    fixture.request("chat-submit", changed);
    require(j::text(fixture.reply(), "disposition") == "rejected", "operation identity accepted different input");

    fixture.native.receive(interactions[0]);
    fixture.native.receive(interactions[1]);
    const auto permission = grok::chat_request(interactions[1]);
    require(permission.has_value(), "native permission did not decode");
    const auto response = j::object({{"stream_id", Json(fixture.stream)},
        {"operation_id", Json(addon::random_nonce_hex())}, {"request_id", Json(permission->request.id)},
        {"revision", Json(1)}, {"kind", Json("answer")}, {"response", parse(R"({"decision":"allow"})")}});
    fixture.request("chat-respond", response);
    const auto answer = parse(fixture.native.take_write());
    require(!answer.find("method") && j::member(answer, "id") == j::member(interactions[1], "id") &&
        j::text(j::member(j::member(answer, "result"), "outcome"), "optionId") == "allow", "permission became prompt text");
    require(j::text(fixture.reply(), "disposition") == "uncertain", "unacknowledged reverse response claimed to win");
    fixture.request("chat-respond", response);
    require(j::text(fixture.reply(), "disposition") == "uncertain" && fixture.native.take_write().empty(), "response replay dispatched again");
    fixture.native.receive(interactions[9]);
    auto stale = response;
    stale.set("operation_id", Json(addon::random_nonce_hex()));
    fixture.request("chat-respond", stale);
    require(j::text(fixture.reply(), "disposition") == "unavailable" && fixture.native.take_write().empty(), "withdrawn response dispatched");
    fixture.native.receive(interactions[1]);
    fixture.request("chat-respond", stale);
    require(j::text(fixture.reply(), "disposition") == "unavailable", "late reverse RPC revived a withdrawn guard");

    fixture.request("chat-close", j::object({{"stream_id", Json(fixture.stream)}}));
    (void)fixture.reply();
    require(fixture.native.take_write().empty(), "view closure unloaded/cancelled native actor");
    fixture.request("chat-open", j::object({{"stream_id", Json(fixture.stream)}, {"conversation_id", Json("native-session")}}));
    require(j::member(fixture.reply(), "available") == Json(false), "closed subscription was revived");
    fixture.request("chat-submit", input);
    require(fixture.reply() == accepted, "closure relabelled original admission receipt");
    fixture.native.receive(parse(R"({"jsonrpc":"2.0","id":"logonomic-wake-initialize","result":{"protocolVersion":1,"_meta":{"agentInstanceId":"owned-leader"}}})"));
    fixture.request("chat-list", parse(R"({"cursor":"","limit":32})"));
    require(j::member(fixture.reply(), "available") == Json(false) && fixture.native.take_write().empty(),
        "a reconnected native initialize revived selected authority");
}

void cancelled_first_open()
{
    Protocol fixture;
    fixture.request("chat-open", j::object({
        {"stream_id", Json(fixture.stream)}, {"conversation_id", Json("native-session")}}));
    const auto query = parse(fixture.native.take_write());
    fixture.native.receive(chunk("before-admission", "Unclaimed event"));
    fixture.native.abandon();
    fixture.roster(query);
    require(fixture.native.take_write().empty() && !fixture.native.take_reply(),
        "a cancelled initial roster lookup established a subscription");

    fixture.consumer = addon::random_nonce_hex();
    fixture.open();
    const auto current = chunk("after-admission", "Admitted event");
    fixture.native.receive(current);
    fixture.request("chat-events", parse(R"({"cursor":"0"})"));
    const auto page    = fixture.reply();
    const auto& frames = j::member(page, "events").as_array();
    require(frames.size() == 1 && frames.front() == current && j::text(page, "cursor") == "1",
        "a cancelled first open passed provisional events to another reader");
}

// The stdio client and leader protocol linked in docs/session_chat.md
// determine what both a prompt and a response can carry in one frame.
void form_response_size(const std::vector<Json>& interactions)
{
    Protocol fixture;
    fixture.open();
    fixture.native.receive(interactions[6]);
    fixture.native.receive(interactions[7]);
    const auto form = grok::chat_request(interactions[7]);
    require(form && form->method == "x.ai/mcp/elicit", "native form did not decode");
    const auto respond = [&](std::string value) {
        fixture.request("chat-respond", j::object({{"stream_id", Json(fixture.stream)},
            {"operation_id", Json(addon::random_nonce_hex())}, {"request_id", Json(form->request.id)},
            {"revision", Json(1)}, {"kind", Json("answer")},
            {"response", j::object({{"text", Json(std::move(value))}})}}));
        return fixture.native.take_write();
    };

    // Each quotation mark needs four bytes in the leader frame, before the envelope.
    require(respond(std::string(16 * 1024 * 1024, '"')).empty(), "an oversized form answer was sent to Grok");
    const auto refused = fixture.reply();
    require(j::text(refused, "disposition") == "rejected" && j::text(refused, "reason") == "payload_too_large",
        "the host did not learn why the answer was refused");
    require(!respond("short answer").empty() && j::text(fixture.reply(), "disposition") == "uncertain",
        "a refused answer claimed the form");
}

void messages_of_any_length()
{
    Protocol fixture;
    fixture.open();
    const auto submit = [&](Json prompt) {
        fixture.request("chat-submit", j::object({{"stream_id", Json(fixture.stream)},
            {"operation_id", Json(addon::random_nonce_hex())}, {"prompt", std::move(prompt)}}));
    };
    const auto accepts = [&](const Json& prompt) {
        submit(prompt);
        auto line = fixture.native.take_write();
        require(!line.empty() && line.back() == '\n', "a prompt within Grok's frame did not reach the native link");
        line.pop_back();
        const auto sent = grok::parse_message(line);
        require(sent && j::member(j::member(*sent, "params"), "prompt") == prompt, "prompt did not reach Grok whole");
        const auto prompt_id = j::text(j::member(j::member(*sent, "params"), "_meta"), "promptId");
        fixture.native.receive(event("_x.ai/queue/changed", j::object({
            {"sessionId", Json("native-session")}, {"runningPromptId", Json(prompt_id)}, {"entries", Json::array()}})));
        require(j::text(fixture.reply(), "disposition") == "accepted", "native queue admission was lost");
        return line;
    };

    auto parts = Json::array();
    for (int part = 0; part < 100; ++part) {
        parts.push_back(j::object({{"type", Json("text")}, {"text", Json(std::string(100 * 1024, 'x'))}}));
    }
    accepts(parts);

    // The stdio client strips the delimiter. The leader counts the enclosing
    // JSON object. A quotation mark takes two bytes in the line and four there.
    const auto message = [](std::string text) {
        auto prompt = Json::array();
        prompt.push_back(j::object({{"type", Json("text")}, {"text", Json(std::move(text))}}));
        return prompt;
    };
    const auto size = [](const std::string& line) {
        return addon::serialize_json(j::object({{"type", Json("acp")}, {"payload", Json(line)}})).size();
    };
    constexpr std::size_t limit = 64 * 1024 * 1024;
    const auto room = limit - size(accepts(message("x"))) + 1;
    std::string ending(room / 4, '"');
    ending.append(room % 4, 'x');
    require(size(accepts(message(ending))) == limit, "the prompt did not fill the leader frame");
    submit(message(ending + "x"));
    const auto refused = fixture.reply();
    require(j::text(refused, "disposition") == "rejected" && j::text(refused, "reason") == "payload_too_large" &&
        fixture.native.take_write().empty(), "a message that ends Grok's connection was sent");
    accepts(parse(R"([{"type":"text","text":"A short one"}])"));
}

struct View
{
    Context context;
    std::string cursor;
    std::map<std::string, addon::Session_chat_record> records;
    std::vector<std::string> order;
    std::map<std::string, addon::Session_chat_pending_request> requests;
    void drain(const std::shared_ptr<addon::Session_chat_channel>& channel)
    {
        for (;;) {
            addon::Contract_failure failure;
            const auto batch = channel->observe(context, {channel->stream_id(), cursor}, &failure);
            require(batch.has_value(), failure.reason_code.c_str());
            require(addon::decode_session_chat_batch(addon::encode_session_chat_batch(*batch), nullptr).has_value(),
                "published page violated shared contract");
            cursor = batch->cursor;
            for (const auto& change : batch->changes) {
                if (change.kind == addon::Session_chat_change_kind::RESET) { records.clear(); order.clear(); requests.clear(); }
                if (change.kind == addon::Session_chat_change_kind::UPSERT) {
                    if (!records.insert_or_assign(change.record.id, change.record).second)
                        std::erase(order, change.record.id);
                    auto insertion = order.begin();
                    if (!change.after_id.empty()) {
                        insertion = std::find(order.rbegin(), order.rend(), change.after_id).base();
                        require(insertion != order.begin(), "ordered change lost its predecessor");
                    }
                    order.insert(insertion, change.record.id);
                }
                if (change.kind == addon::Session_chat_change_kind::APPEND_TEXT) {
                    records.at(change.id).text += change.text;
                    records.at(change.id).revision = change.revision;
                }
                if (change.kind == addon::Session_chat_change_kind::REQUEST_UPSERT) requests[change.request.id] = change.request;
                if (change.kind == addon::Session_chat_change_kind::REQUEST_REMOVE) requests.erase(change.id);
                if (change.kind == addon::Session_chat_change_kind::REMOVE) { records.erase(change.id); std::erase(order, change.id); }
            }
            if (!batch->more) return;
        }
    }
};

void a_conversation_of_any_length()
{
    Protocol fixture;
    fixture.open();
    const auto channel = std::make_shared<addon::Session_chat_channel>(addon::random_nonce_hex());
    channel->set_features(grok::chat_features(true, true));
    channel->set_input_available(true);
    channel->set_history_state(true, addon::Session_chat_history_coverage::RETAINED_WINDOW);
    grok::Chat_projection projection("native-session", channel);

    constexpr std::size_t messages = 17000;
    const std::string long_answer(12 * 1024 * 1024, 'x');
    for (std::size_t message = 0; message < messages; ++message) {
        const auto number = std::to_string(message);
        fixture.native.receive(
            chunk("event-" + number, "Message " + number, "user_message_chunk", ("turn-" + number).c_str()));
    }
    fixture.native.receive(chunk("event-long", long_answer));
    fixture.native.receive(chunk("event-last", " The end."));

    std::string cursor = "0";
    for (std::size_t received = 0; received < messages + 2;) {
        fixture.request("chat-events", j::object({{"cursor", Json(cursor)}}));
        const auto page = fixture.reply();
        cursor = j::text(page, "cursor");
        const auto& events = j::member(page, "events").as_array();
        require(!events.empty(), "waiting events were not handed over");
        for (const auto& event : events) projection.event(event);
        received += events.size();
    }
    View view;
    view.drain(channel);
    require(view.order.size() == messages + 1 && view.records.at(view.order.front()).text == "Message 0" &&
        view.records.at(view.order.back()).text == long_answer + " The end.", "a long conversation did not arrive whole");
}

void media_boundaries()
{
    const std::vector<std::pair<Json, addon::Session_chat_record_kind>> cases{
        {parse(R"({"type":"image","data":"YWJj","mimeType":"image/png"})"), addon::Session_chat_record_kind::IMAGE},
        {parse(R"({"type":"resource","resource":{"uri":"file:///selected.txt","mimeType":"text/plain","text":"abc"}})"),
            addon::Session_chat_record_kind::FILE}};
    for (const auto& [native, kind] : cases) for (const bool leading_text : {false, true}) {
        const auto channel = std::make_shared<addon::Session_chat_channel>(addon::random_nonce_hex());
        channel->set_features(grok::chat_features(true, true));
        channel->set_input_available(true);
        channel->set_history_state(true, addon::Session_chat_history_coverage::RETAINED_WINDOW);
        grok::Chat_projection projection("native-session", channel);
        if (leading_text) projection.event(chunk("before-media", "Before media", "user_message_chunk"));
        projection.event(content_chunk("media", native, "user_message_chunk"));
        View view;
        view.drain(channel);
        const auto media_index = leading_text ? 1U : 0U;
        require(view.order.size() == media_index + 1, "native media order was not preserved");
        const auto media = view.records.at(view.order[media_index]);
        require(media.kind == kind && media.resource.has_value(), "native media did not retain its type/resource");

        projection.event(chunk("after-media", "After media", "user_message_chunk"));
        view.drain(channel);
        require(view.order.size() == media_index + 2 && view.order[media_index] == media.id &&
            view.records.at(media.id) == media, "following text replaced or moved the native media block");
        const auto text_id = view.order.back();
        const auto text = view.records.at(text_id);
        require(text.id != media.id && text.kind == addon::Session_chat_record_kind::MARKDOWN &&
            text.text == "After media" && !text.resource && text.message_id == media.message_id &&
            text.turn_id == media.turn_id, "following text did not begin a separate ordered block");
        if (leading_text) require(view.records.at(view.order.front()).text == "Before media",
            "media boundary merged text from opposite sides");

        const auto suffix = chunk("after-media-continuation", " continuation", "user_message_chunk");
        projection.event(suffix);
        projection.event(suffix);
        view.drain(channel);
        require(view.order.size() == media_index + 2 && view.order.back() == text_id &&
            view.records.at(text_id).text == "After media continuation" && view.records.at(media.id) == media,
            "contiguous text failed to retain its own identity after a media boundary");
        const auto resource = *media.resource;
        const auto read = channel->read_resource(view.context, {channel->stream_id(), resource.id, resource.version, 0, 32768});
        require(read.available && read.eof && read.bytes == "abc", "following text changed native media resource bytes");
    }
}

void projection(const std::vector<Json>& interactions)
{
    const auto channel = std::make_shared<addon::Session_chat_channel>(addon::random_nonce_hex());
    channel->set_features(grok::chat_features(true, true));
    channel->set_input_available(true);
    channel->set_history_state(true, addon::Session_chat_history_coverage::RETAINED_WINDOW);
    grok::Chat_projection projection("native-session", channel);
    const std::string prefix = "# Heading\n\n```mermaid\nflowchart TD\nA --> B\n```\n\n";
    const std::string suffix(100000, 'x');
    projection.event(chunk("one", prefix));
    projection.event(chunk("two", suffix));
    projection.event(chunk("two", suffix));
    View view;
    view.drain(channel);
    require(view.records.size() == 1 && view.records.begin()->second.text == prefix + suffix,
        "native deltas duplicated or split intact Markdown");
    const auto block = view.records.begin()->first;
    projection.event(event("x.ai/session/prompt_complete", parse(R"({"sessionId":"native-session","promptId":"turn-one","stopReason":"end_turn"})")));
    view.drain(channel);
    require(view.records.at(block).state == addon::Session_chat_record_state::COMPLETED, "native completion lost");

    auto tool = parse(R"({"sessionId":"native-session","_meta":{"promptId":"turn-one","eventId":"tool-one"},"update":{"sessionUpdate":"tool_call","toolCallId":"call-media","title":"Structured result","status":"completed","rawInput":{},"rawOutput":{},"content":[{"type":"content","content":{"type":"image","data":"YWJj","mimeType":"image/png"}}]}})");
    tool.find("update")->find("rawOutput")->set("large", Json(std::string(18000, 'z')));
    projection.event(event("session/update", tool));
    view.drain(channel);
    std::optional<addon::Session_chat_resource> resource;
    bool media = false;
    for (const auto& [id, record] : view.records) {
        if (record.kind == addon::Session_chat_record_kind::TOOL_RESULT) resource = record.data_resource;
        if (record.kind == addon::Session_chat_record_kind::IMAGE && record.resource) media = true;
    }
    require(resource.has_value() && media, "structured tool data or native image lost");
    const auto read = channel->read_resource(view.context, {channel->stream_id(), resource->id, resource->version, 0, 32768});
    require(read.available && read.eof && read.bytes.find(std::string(18000, 'z')) != std::string::npos,
        "immutable tool resource did not preserve native data");
    auto stale_resource = channel->read_resource(view.context, {channel->stream_id(), resource->id, "other", 0, 32768});
    require(!stale_resource.available, "stale resource version granted authority");

    for (std::size_t i = 0; i < 8; ++i) projection.event(interactions[i]);
    view.drain(channel);
    require(view.requests.size() == 4, "native typed requests missing");
    const auto question = grok::chat_request(interactions[3]);
    require(question && grok::chat_answer(*question, false, parse(R"({"answers":{"0":"Staging"}})")), "native question answer unavailable");
    require(!grok::chat_answer(*question, false, parse(R"({"answers":{"0":"Invented option"}})")), "question accepted a non-native choice");
    projection.event(interactions[8]);
    view.drain(channel);
    require(view.requests.size() == 3 && !view.requests.contains(question->request.id), "withdrawn request remained actionable");
    projection.event(chunk("cancelled-user", "Cancelled human message", "user_message_chunk", "cancel-turn"));
    projection.event(event("x.ai/session/prompt_complete", parse(R"({"sessionId":"native-session","promptId":"cancel-turn","stopReason":"cancelled"})")));
    view.drain(channel);
    require(std::any_of(view.records.begin(), view.records.end(), [](const auto& entry) {
        return entry.second.role == "user" && entry.second.state == addon::Session_chat_record_state::CANCELLED;
    }), "native cancellation was not reflected on the echoed prompt");
    Context waiting;
    auto observe = std::async(std::launch::async, [&] {
        addon::Contract_failure failure;
        return channel->observe(waiting, {channel->stream_id(), view.cursor}, &failure);
    });
    require(observe.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout, "idle observe sampled or returned early");
    waiting.cancelled.store(true);
    require(observe.wait_for(std::chrono::seconds(1)) == std::future_status::ready && !observe.get(), "observe cancellation did not settle");
    projection.event(event("_x.ai/sessions/changed", parse(R"({"removed":["native-session"],"upserted":[]})")));
    require(channel->unavailable_reason().has_value(), "native removal left input authority live");
    require(!channel->read_resource(view.context, {channel->stream_id(), resource->id, resource->version, 0, 32768}).available,
        "native removal retained resource authority");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    try {
        std::ifstream input(argv[1]);
        std::vector<Json> interactions;
        for (std::string line; std::getline(input, line);) interactions.push_back(parse(line));
        require(interactions.size() >= 10, "interaction fixture unavailable");
        native_protocol(interactions);
        cancelled_first_open();
        form_response_size(interactions);
        messages_of_any_length();
        a_conversation_of_any_length();
        media_boundaries();
        projection(interactions);
        cancelled_before_dispatch(interactions);
        std::cout << "Grok native protocol and projection fixtures passed; no stock runtime was executed.\n";
        return 0;
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
