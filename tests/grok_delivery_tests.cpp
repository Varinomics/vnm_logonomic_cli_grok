#include "grok_delivery_tests.h"
#include "grok_json.h"
#include "grok_wake_transport.h"

#include <logonomic_cli_addon/host_simulator.h>
#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/session_chat.h>
#include <logonomic_cli_addon/session_wake.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace grok::test {
namespace addon = logonomic::cli_addon;
namespace j = addon::json;
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t k_form_bytes = 8 * 1024 * 1024;
constexpr auto k_session = "native-session";
constexpr auto k_delivered = "Native form received";

void check(bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void send(const Json& frame)
{
    std::cout << addon::serialize_json(frame) << std::endl;
}

void update(const std::string& text)
{
    std::cout << R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"native-session",)"
        R"("_meta":{"eventId":"native-update","promptId":"turn"},"update":{"sessionUpdate":"agent_message_chunk",)"
        R"("content":{"type":"text","text":")" << text << R"("}}}})" << std::endl;
}

void read_form()
{
    // More than six seconds in total, but a full pipe piece every 60 ms.
    std::string line;
    std::array<char, 65536> buffer{};
    while (line.size() < k_form_bytes) {
        std::cin.read(buffer.data(), buffer.size());
        check(std::cin.good(), "short native answer");
        line.append(buffer.data(), buffer.size());
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    std::string tail;
    std::getline(std::cin, tail);
    const auto frame = parse_message(line + tail);
    check(frame && j::member(*frame, "id") == Json(34), "native answer identity changed");
    const auto& result = j::member(j::member(*frame, "result"), "result");
    check(j::text(result, "outcome") == "accept" &&
        j::text(j::member(result, "content"), "text") == std::string(k_form_bytes, 'a'),
        "native form bytes changed");
    update(k_delivered);
}

Json private_exchange(const std::string& token, const Json& envelope)
{
    const auto response = exchange_wake_request(token, addon::serialize_json(envelope), [](int delay) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        return false;
    });
    check(response.response.has_value(), "missing private reply");
    return parse_message(*response.response).value();
}

addon::Session_wake_target observe(const std::string& token, const std::string& bridge, const std::string& peer)
{
    addon::Session_wake_target target;
    target.provider_session_id = k_session;
    target.working_directory   = "/work";
    target.launcher_argv       = {bridge, "--serve", token, peer};
    target.launch_environment  = {addon::host_platform_id(), Json::object(), std::nullopt};
    target.correlation         = {addon::random_nonce_hex()};
    target.binding             = j::object({{"transport", Json("grok-private-leader-v1")}, {"token", Json(token)}});
    const auto observed = private_exchange(token, j::object({{"operation", Json("observe")}, {"token", Json(token)},
        {"transition_nonce", Json(target.correlation.transition_nonce)},
        {"event", j::object({{"hook_event_name", Json("SessionStart")}, {"sessionId", Json(k_session)}})}}));
    check(j::member(observed, "observed") == Json(true), "bridge did not observe the original session");
    return target;
}

bool inspect(const addon::Session_wake_target& target)
{
    const auto result = private_exchange(target.launcher_argv[2], j::object({{"operation", Json("inspect")},
        {"payload", addon::encode_session_wake_inspect_request({target})}}));
    return j::member(result, "available") == Json(true);
}

void notification(const addon::Session_wake_target& target)
{
    const auto before = Clock::now();
    const auto reply = private_exchange(target.launcher_argv[2], j::object({{"operation", Json("notify")},
        {"payload", addon::encode_session_wake_notify_request({target, "mailbox-17", "Read the mailbox."})}}));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - before);
    const auto ready = inspect(target);
    std::cout << "notify " << addon::serialize_json(reply) << " in " << elapsed.count()
        << " ms, following inspect " << ready << std::endl;
    check(ready, "legal native activity disabled the next inspect");
    check(j::text(reply, "disposition") == "accepted", "legal native activity displaced the sole acknowledgement");
}

addon::Host_outcome invoke(addon::Host_simulator& host, const char* operation, Json payload)
{
    const auto id = host.invoke({"session-chat", 2}, operation, std::move(payload), addon::k_session_chat_deadline_ms);
    const auto result = host.wait_outcome(id, 20000);
    check(result.has_value(), std::string("missing adapter response to ") + operation);
    return *result;
}

struct View
{
    std::string stream = addon::random_nonce_hex();
    std::string cursor;
    std::string form;

    std::string read(addon::Host_simulator& host)
    {
        for (;;) {
            const auto response = invoke(host, "observe", addon::encode_session_chat_observe_request({stream, cursor}));
            if (response.status != addon::Host_status::SUCCESS) {
                return response.reason_code;
            }
            const auto batch = addon::decode_session_chat_batch(response.payload, nullptr);
            check(batch.has_value(), "invalid adapter event page");
            cursor = batch->cursor;
            for (const auto& change : batch->changes) {
                if (change.kind == addon::Session_chat_change_kind::REQUEST_UPSERT &&
                    change.request.kind == addon::Session_chat_request_kind::FORM && change.request.response_available)
                {
                    form = change.request.id;
                    return "form";
                }
                if (change.kind == addon::Session_chat_change_kind::UPSERT && change.record.text == k_delivered) {
                    return "delivered";
                }
            }
        }
    }
};

void answer(const std::string& package, const addon::Session_wake_target& launch, bool stalled)
{
    addon::Simulator_options options;
    options.package_directory      = addon::path_from_utf8(package);
    options.validation.platform_id = addon::host_platform_id();
    options.limits.max_frame_bytes = addon::limits::k_max_negotiated_frame_bytes;
    addon::Host_simulator host(options, nullptr);
    addon::Contract_failure failure;
    const auto started = host.start(&failure);
    check(started, "package failed to start " + failure.reason_code);
    const addon::Session_chat_target target{launch.provider_session_id, launch.working_directory,
        launch.launcher_argv, launch.launch_environment, launch.correlation, launch.binding};
    std::array<View, 2> views;
    for (auto& view : views) {
        const auto opened = invoke(host, "open", addon::encode_session_chat_open_request({target, view.stream, k_session}));
        check(j::member(opened.payload, "available") == Json(true), "adapter could not open the native session");
        check(view.read(host) == "form", "adapter did not publish the guarded form");
    }
    check(views[0].form == views[1].form, "views did not receive the same native form");
    const auto before = Clock::now();
    const auto receipt = invoke(host, "respond", addon::encode_session_chat_respond_request({
        views[0].stream, addon::random_nonce_hex(), views[0].form, 1, addon::Session_chat_response_kind::ANSWER,
        j::object({{"text", Json(std::string(k_form_bytes, 'a'))}})}));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - before);
    check(j::text(receipt.payload, "disposition") == "uncertain", "unacknowledged answer lost its uncertainty");
    const auto first  = views[0].read(host);
    const auto second = views[1].read(host);
    const auto listed = invoke(host, "list", addon::encode_session_chat_list_request({target, {}}));
    const auto ready  = inspect(launch);
    std::cout << "form receipt in " << elapsed.count() << " ms, views " << first << " and " << second
        << ", list " << addon::serialize_json(listed.payload) << ", following inspect " << ready << std::endl;
    int status = -1;
    check(host.shutdown(5000, &status) && status == 0, "adapter did not stop cleanly");
    if (stalled) {
        check(!ready && (first == "native_control_closed" || first == "native_control_write_failed") &&
            second == first, "a stalled native write retained control");
    }
    else {
        check(ready, "the native peer did not receive the whole paced form");
        check(first == "delivered" && second == first && j::member(listed.payload, "available") == Json(true),
            "a progressing native form write retired the views");
    }
}

int exercise(const std::string& bridge, const std::string& peer, const std::string& package)
{
    const std::array<const char*, 2> modes = package.empty()
        ? std::array{"before-write", "after-write"} : std::array{"paced", "stalled"};
    bool passed = true;
    for (const auto* mode : modes) {
        try {
            std::cout << mode << std::endl;
#ifdef _WIN32
            check(_putenv_s("GROK_TEST_TRAFFIC", mode) == 0, "could not set fixture traffic");
#else
            check(::setenv("GROK_TEST_TRAFFIC", mode, 1) == 0, "could not set fixture traffic");
#endif
            with_bridge(bridge, peer, [&](const std::string& token) {
                const auto target = observe(token, bridge, peer);
                if (package.empty()) {
                    notification(target);
                }
                else {
                    answer(package, target, std::string_view(mode) == "stalled");
                }
            });
        }
        catch (const std::exception& error) {
            std::cerr << mode << " failed, " << error.what() << '\n';
            passed = false;
        }
    }
    return passed ? 0 : 1;
}

} // namespace

void emit_form()
{
    send(j::parse(R"({
        "jsonrpc":"2.0","method":"_x.ai/session_notification",
        "params":{"method":"x.ai/session_notification","params":{
            "sessionId":"native-session","update":{"sessionUpdate":"pending_interaction",
            "tool_call_id":"call-form","kind":"mcp_elicitation"}}}})").value());
    send(j::parse(R"({
        "jsonrpc":"2.0","id":34,"method":"_x.ai/mcp/elicit",
        "params":{"method":"x.ai/mcp/elicit","params":{
            "message":"Provide the report.","sessionId":"native-session","toolCallId":"call-form",
            "serverName":"review","mode":"form","requestedSchema":{
                "type":"object","properties":{"text":{"type":"string"}}}}}})").value());
}

int delivery_peer(const std::string& traffic, const std::function<void()>& initialized)
{
    int rosters = 0;
    int views = 0;
    for (std::string line; std::getline(std::cin, line);) {
        const auto query  = parse_message(line).value();
        const auto method = j::text(query, "method");
        Json result;
        if (method == "initialize") {
            result = j::parse(R"({"protocolVersion":1,"_meta":{"agentInstanceId":"fixture-leader"}})").value();
        }
        else
        if (method == "_x.ai/sessions/list") {
            if (++rosters == 2 && traffic == "before-write") {
                update(std::string(56 * 1024 * 1024, 'x'));
            }
            result = j::parse(R"({"result":{"sessions":[{"sessionId":"native-session","cwd":"/work",)"
                R"("resident":true,"activity":"idle","origin":{"kind":"local"}}]}})").value();
        }
        else
        if (method == "session/prompt") {
            if (traffic == "after-write") {
                update(std::string(56 * 1024 * 1024, 'x'));
            }
            const auto& meta = j::member(j::member(query, "params"), "_meta");
            send(j::object({{"jsonrpc", Json("2.0")}, {"method", Json("_x.ai/queue/changed")},
                {"params", j::object({{"sessionId", Json(k_session)}, {"runningPromptId", j::member(meta, "promptId")}})}}));
            continue;
        }
        else
        if (method == "_x.ai/session/info") {
            if (++views == 1) {
                emit_form();
            }
            result = j::parse(R"({"result":{"sessionId":"native-session"}})").value();
        }
        else {
            return 2;
        }
        send(j::object({{"jsonrpc", Json("2.0")}, {"id", j::member(query, "id")}, {"result", std::move(result)}}));
        if (method == "initialize") {
            initialized();
        }
        if (method == "_x.ai/session/info" && views == 2) {
            if (traffic == "stalled") {
                // This child belongs to the bridge. Only fixture teardown wakes it.
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
            }
            read_form();
        }
    }
    return 0;
}

int wake_traffic(const std::string& bridge, const std::string& peer)
{
    return exercise(bridge, peer, {});
}

int chat_traffic(const std::string& package, const std::string& peer)
{
    check(private_reply_data("\n\n\n", true).empty() &&
        private_reply_data("\n\n{\"accepted\":true}\n", true) == "{\"accepted\":true}\n" &&
        private_reply_data("\n", false) == "\n", "private progress changed the response body or its terminator");
#ifdef _WIN32
    const auto bridge = "grok_session_bridge.exe";
#else
    const auto bridge = "grok_session_bridge";
#endif
    return exercise(addon::path_to_utf8(addon::path_from_utf8(package) / "helpers" / bridge), peer, package);
}

} // namespace grok::test
