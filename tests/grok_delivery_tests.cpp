#include "grok_delivery_tests.h"
#include "grok_json.h"
#include "grok_wake_transport.h"

#include <logonomic_cli_addon/host_simulator.h>
#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/session_chat.h>
#include <logonomic_cli_addon/session_wake.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace grok::test {
namespace addon = logonomic::cli_addon;
namespace fs = std::filesystem;
namespace j = addon::json;

std::string fixture_variable(const char* name)
{
#ifdef _MSC_VER
    char* value = nullptr;
    std::size_t count = 0;
    if (_dupenv_s(&value, &count, name) != 0) throw std::runtime_error("could not read fixture environment");
    const std::unique_ptr<char, decltype(&std::free)> owner(value, std::free);
#else
    const auto* value = std::getenv(name);
#endif
    return value ? value : "";
}

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto k_session   = "native-session";
constexpr auto k_submitted = "Native prompt received";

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

void confirm(const Json& prompt)
{
    const auto& meta = j::member(j::member(prompt, "params"), "_meta");
    send(j::object({{"jsonrpc", Json("2.0")}, {"method", Json("_x.ai/queue/changed")},
        {"params", j::object({{"sessionId", Json(k_session)}, {"runningPromptId", j::member(meta, "promptId")}})}}));
}

void environment(const char* name, const char* value)
{
#ifdef _WIN32
    check(_putenv_s(name, value) == 0, "could not set fixture environment");
#else
    check(::setenv(name, value, 1) == 0, "could not set fixture environment");
#endif
}

// The bridge cannot relay a native update while writing synchronously on POSIX.
// Signal the first actual read independently of either private connection.
fs::path checkpoints()
{
    const auto run = fixture_variable("GROK_TEST_RUN");
    return run.empty() ? fs::path{} : fs::temp_directory_path() / ("grok-delivery-" + run);
}

class Trial
{
public:
    Trial()
    {
        environment("GROK_TEST_RUN", addon::random_nonce_hex().c_str());
        m_path = checkpoints();
        check(fs::create_directory(m_path), "fixture directory already exists");
    }

    ~Trial()
    {
        std::error_code error;
        for (const auto* marker : {"first", "read", "settled"}) {
            fs::remove(m_path / marker, error);
        }
        fs::remove(m_path, error);
    }

    Trial(const Trial&) = delete;
    Trial& operator=(const Trial&) = delete;

private:
    fs::path m_path;
};

bool wait_for(const fs::path& marker, std::chrono::milliseconds timeout)
{
    const auto deadline = Clock::now() + timeout;
    while (!fs::exists(marker) && Clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    return fs::exists(marker);
}

void read_delivery(std::string_view traffic)
{
    const auto path = checkpoints();
    const auto pace = traffic == "submit" ? 5ms : 60ms;
    std::string line;
    std::array<char, 65536> buffer{};
    Clock::time_point first;
    Clock::time_point previous;
    std::optional<Clock::time_point> settled;
    auto longest = 0ms;
    while (line.size() < k_form_bytes) {
        // Measure only native reads after the host has the cancellation
        // receipt. Waiting for the views must not count towards this span.
        if (traffic.ends_with("-cancel") && !settled && !path.empty() && fs::exists(path / "settled")) {
            settled = Clock::now();
        }
        std::cin.read(buffer.data(), buffer.size());
        const auto now = Clock::now();
        if (line.empty()) {
            first = now;
            if (std::cin.good() && !path.empty()) {
                check(fs::create_directory(path / "first"), "native delivery repeated");
            }
        }
        else {
            longest = std::max(longest, std::chrono::duration_cast<std::chrono::milliseconds>(now - previous));
        }
        previous = now;
        if (!std::cin.good()) {
            break;
        }
        line.append(buffer.data(), buffer.size());
        std::this_thread::sleep_for(pace);
    }
    std::string tail;
    std::getline(std::cin, tail);
    if (!path.empty()) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - first);
        const auto remaining = settled ?
            std::chrono::duration_cast<std::chrono::milliseconds>(previous - *settled) : 0ms;
        std::ofstream(path / "read") << line.size() << ' ' << elapsed.count() << ' ' << longest.count()
            << ' ' << remaining.count();
    }
    check(std::cin.good(), "short or unterminated native line");
    const auto frame = parse_message(line + tail);
    check(frame && j::text(*frame, "jsonrpc") == "2.0", "invalid native line");
    if (traffic.starts_with("submit")) {
        const auto& params = j::member(*frame, "params");
        const auto& prompt = j::member(params, "prompt");
        check(j::text(*frame, "method") == "session/prompt" && j::text(params, "sessionId") == k_session,
            "native prompt identity changed");
        check(prompt.is_array() && prompt.as_array().size() == 1, "expected one native input");
        const auto& input = prompt.as_array().front();
        check(j::text(input, "type") == "text" && j::text(input, "text") == std::string(k_form_bytes, 'a'),
            "native prompt bytes changed");
        if (traffic == "submit-late") {
            check(wait_for(path / "settled", 6s), "missing initial submit receipt");
        }
        confirm(*frame);
        update(k_submitted);
        return;
    }
    check(!frame->find("method") && j::member(*frame, "id") == Json(34), "native answer identity changed");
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
                if (change.kind == addon::Session_chat_change_kind::UPSERT &&
                    (change.record.text == k_delivered || change.record.text == k_submitted))
                {
                    return change.record.text;
                }
            }
        }
    }
};

Json mutation(const View& view, bool submit)
{
    const auto operation = addon::random_nonce_hex();
    if (submit) {
        return addon::encode_session_chat_submit_request({view.stream, operation,
            {{addon::Session_chat_input_kind::TEXT, std::string(k_form_bytes, 'a'), {}, {}}}, {}});
    }
    return addon::encode_session_chat_respond_request({
        view.stream, operation, view.form, 1, addon::Session_chat_response_kind::ANSWER,
        j::object({{"text", Json(std::string(k_form_bytes, 'a'))}})});
}

addon::Host_outcome deliver(
    addon::Host_simulator& host,
    const char*            operation,
    const Json&            payload,
    std::string_view       traffic)
{
    const auto before = Clock::now();
    const auto id = host.invoke({"session-chat", 2}, operation, payload, addon::k_session_chat_deadline_ms);
    const auto path    = checkpoints();
    const bool cancel  = traffic.ends_with("-cancel");
    const bool pending = cancel || traffic.starts_with("submit");
    if (pending) {
        while (!fs::exists(path / "first")) {
            check(Clock::now() - before < 10s && !host.wait_outcome(id, 5),
                "expected native consumption with a pending invocation");
        }
    }
    const auto first = Clock::now();
    if (cancel) {
        host.cancel(id);
    }
    const auto receipt = host.wait_outcome(id, cancel ? addon::limits::k_cancel_grace_ms : 20000);
    const auto settled = Clock::now();
    check(receipt.has_value(), "no terminal outcome for chat mutation");
    if (cancel || traffic == "submit-late") {
        fs::create_directory(path / "settled");
    }
    std::cout << operation << ' ' << addon::host_status_name(receipt->status)
        << ' ' << addon::serialize_json(receipt->payload)
        << " in " << std::chrono::duration_cast<std::chrono::milliseconds>(settled - before).count()
        << " ms, " << std::chrono::duration_cast<std::chrono::milliseconds>(settled - first).count()
        << " ms after " << (cancel ? "cancellation" : pending ? "first read" : "invoke") << std::endl;
    if (cancel) {
        check(settled - first < std::chrono::milliseconds(addon::limits::k_cancel_grace_ms),
            "cancellation exceeded the SDK grace period");
    }
    if (traffic == "submit") {
        check(settled - first < 4s, "timely confirmation missed the native admission deadline");
    }
#ifdef _WIN32
    // POSIX resumes its admission checks only on return from the native write.
    if (traffic == "submit-late") {
        check(settled - first >= 3s && settled - first < 6s, "progress changed the native admission deadline");
    }
#endif
    return *receipt;
}

bool drained(std::string_view traffic)
{
    const auto path = checkpoints();
    if (!fs::exists(path / "read")) {
        std::cout << "no completed native read after the first piece" << std::endl;
        return false;
    }
    std::size_t bytes   = 0;
    long long duration  = 0;
    long long gap       = 0;
    long long remaining = 0;
    check(bool(std::ifstream(path / "read") >> bytes >> duration >> gap >> remaining), "missing native read sample");
    std::cout << "native payload pieces " << bytes << " bytes in " << duration
        << " ms, longest read gap " << gap << " ms" << std::endl;
    if (bytes != k_form_bytes) {
        return false;
    }
    check(gap < 250, "inconclusive delivery sample, a native read gap reached the writer stall budget");
    if (traffic != "submit") {
        check(duration > 6000, "native read did not span the private idle budget");
    }
    if (traffic.ends_with("-cancel")) {
        std::cout << "native reads continued for " << remaining << " ms after the cancellation receipt" << std::endl;
        check(remaining > 6000, "cancellation left less than a full idle window to drain");
    }
    return true;
}

void chat(const std::string& package, const addon::Session_wake_target& launch, std::string_view traffic)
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
    const bool submit = traffic.starts_with("submit");
    std::array<View, 2> views;
    for (auto& view : views) {
        const auto opened = invoke(host, "open", addon::encode_session_chat_open_request({target, view.stream, k_session}));
        check(j::member(opened.payload, "available") == Json(true), "adapter could not open the native session");
        if (!submit) {
            check(view.read(host) == "form", "adapter did not publish the guarded form");
        }
    }
    if (!submit) {
        check(views[0].form == views[1].form, "views did not receive the same native form");
    }
    const auto operation = submit ? "submit" : "respond";
    const auto payload   = mutation(views[0], submit);
    const auto receipt   = deliver(host, operation, payload, traffic);
    // The peer publishes the update only after recording the sample and
    // validating the whole line. Observe it directly on both open streams.
    const auto first    = views[0].read(host);
    const auto second   = views[1].read(host);
    const auto complete = traffic != "stalled" && drained(traffic);
    if (complete) {
        const auto repeated = invoke(host, operation, payload);
        check(repeated.status == receipt.status && repeated.payload == receipt.payload,
            "the SDK revised a settled receipt");
        if (!submit) {
            const auto competing = invoke(host, operation, mutation(views[1], false));
            check(j::text(competing.payload, "disposition") == "unavailable",
                "another view could answer the same form");
        }
    }
    const auto listed = invoke(host, "list", addon::encode_session_chat_list_request({target, {}}));
    const auto ready  = inspect(launch);
    std::cout << "views " << first << " and " << second
        << ", list " << addon::serialize_json(listed.payload) << ", following inspect " << ready << std::endl;
    int status = -1;
    check(host.shutdown(5000, &status) && status == 0, "adapter did not stop cleanly");
    const auto result = addon::decode_session_chat_mutation_result(receipt.payload, nullptr);
    check(receipt.status == addon::Host_status::SUCCESS && result, "invalid mutation receipt");
    if (traffic == "submit") {
        check(result->disposition == addon::Session_chat_disposition::ACCEPTED && result->receipt,
            "matching queue admission did not confirm the submission");
    }
    else {
        check(result->disposition == addon::Session_chat_disposition::UNCERTAIN,
            "unacknowledged chat mutation lost its uncertainty");
        if (traffic == "submit-late") {
            check(result->reason == "native_chat_timeout", "the unconfirmed caller lost its admission timeout");
        }
    }
    const bool available = j::member(listed.payload, "available") == Json(true);
    if (traffic == "stalled") {
        check(!ready && !available && second == first &&
            (first == "native_control_closed" || first == "native_control_write_failed"),
            "a stalled native write retained control");
    }
    else {
        check(complete, "committed native line did not finish");
        check(ready && available, "list or inspect failed after the native drain");
        check(first == (submit ? k_submitted : k_delivered) && second == first,
            "a progressing native write retired the views");
    }
}

int exercise(
    const std::string&                 bridge,
    const std::string&                 peer,
    const std::string&                 package,
    std::initializer_list<const char*> modes)
{
    bool passed = true;
    for (const auto* mode : modes) {
        try {
            std::cout << mode << std::endl;
            environment("GROK_TEST_TRAFFIC", mode);
            Trial trial;
            with_bridge(bridge, peer, [&](const std::string& token) {
                const auto target = observe(token, bridge, peer);
                if (package.empty()) {
                    notification(target);
                }
                else {
                    chat(package, target, mode);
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
        // After the one complete mutation, list and inspect fence any replay.
        if (views == 2 && method != "_x.ai/sessions/list") {
            return 2;
        }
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
            confirm(query);
            continue;
        }
        else
        if (method == "_x.ai/session/info") {
            if (++views == 1 && !traffic.starts_with("submit")) {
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
            read_delivery(traffic);
        }
    }
    return 0;
}

int wake_traffic(const std::string& bridge, const std::string& peer)
{
    return exercise(bridge, peer, {}, {"before-write", "after-write"});
}

int chat_traffic(const std::string& package, const std::string& peer)
{
    check(private_reply_data("\n\n\n", true).empty() &&
        private_reply_data("\n\n{\"accepted\":true}\n", true) == "{\"accepted\":true}\n" &&
        private_reply_data("\n", false) == "\n", "private progress changed the response body or its terminator");
#ifdef _WIN32
    const auto bridge = "grok_session_bridge.exe";
    // A Windows form receipt may already have won by the first native read.
    const auto cancel = "submit-cancel";
#else
    const auto bridge = "grok_session_bridge";
    const auto cancel = "respond-cancel";
#endif
    return exercise(addon::path_to_utf8(addon::path_from_utf8(package) / "helpers" / bridge),
        peer, package, {"paced", "stalled", "submit", "submit-late", cancel});
}

} // namespace grok::test
