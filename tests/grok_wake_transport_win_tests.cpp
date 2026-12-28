#include "grok_wake_transport.h"
#include "grok_chat_projection.h"
#include "grok_delivery_tests.h"
#include "grok_json.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/session_chat.h>
#include <logonomic_cli_addon/session_wake.h>
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace {
namespace addon = logonomic::cli_addon;
namespace json  = addon::json;
using grok::Json;
using Clock = std::chrono::steady_clock;

void require(bool condition, const char* message)
{
    if (!condition) {
        throw std::runtime_error(std::string(message) + " (Windows " + std::to_string(GetLastError()) + ")");
    }
}

class Handle
{
public:
    explicit Handle(HANDLE value = nullptr)
    :
        m_value(value)
    {}
    ~Handle() { if (*this) { CloseHandle(m_value); } }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept
    :
        m_value(std::exchange(other.m_value, nullptr))
    {}
    HANDLE get() const { return m_value; }
    explicit operator bool() const { return m_value && m_value != INVALID_HANDLE_VALUE; }

private:
    HANDLE m_value;
};

std::wstring wide(const std::string& value)
{
    return addon::path_from_utf8(value).wstring();
}

std::wstring event_name(const std::string& token, const char* action)
{
    return L"Local\\Logonomic.Grok.Test." + wide(token) + L"." + wide(action);
}

Handle event(const std::string& token, const char* action, bool signaled = false)
{
    Handle result(CreateEventW(nullptr, TRUE, signaled, event_name(token, action).c_str()));
    require(bool(result), "fixture event creation failed");
    return result;
}

void emit(const Json& value)
{
    const auto line = addon::serialize_json(value) + '\n';
    DWORD written = 0;
    require(WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line.data(), (DWORD)line.size(), &written, nullptr) &&
        written == line.size(), "native fixture output failed");
}

std::string form_text()
{
    // The entire first piece fits in the native pipe. Two more must drain.
    return std::string(3 * 65536, 'a') + "End of form";
}

void emit_chunk(std::string text)
{
    auto frame = json::parse(R"({
        "jsonrpc":"2.0","method":"session/update","params":{
            "sessionId":"native-session","update":{"sessionUpdate":"agent_message_chunk",
            "content":{"type":"text"}}}})").value();
    frame.find("params")->find("update")->find("content")->set("text", Json(std::move(text)));
    emit(frame);
}

int native_peer(const std::vector<std::string>& args)
{
    const auto socket = std::find(args.begin(), args.end(), "--leader-socket");
    require(socket != args.end() && socket + 1 != args.end(), "native fixture endpoint missing");
    const auto stem = std::filesystem::path(*(socket + 1)).stem().string();
    const auto token = stem.substr(std::string("logonomic-grok-").size());
    const auto has = [&](const char* value) { return std::find(args.begin(), args.end(), value) != args.end(); };
    if (has("leader")) {
        const auto name = L"\\\\.\\pipe\\grok-leader-test-" + wide(token);
        Handle listener(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr));
        require(bool(listener), "native fixture leader pipe failed");
        auto stop = event(token, "leader-exit");
        WaitForSingleObject(stop.get(), INFINITE);
        return 23;
    }
    if (!has("stdio")) {
        auto stop = event(token, "tui-exit");
        auto ready = event(token, "tui-ready");
        SetEvent(ready.get());
        WaitForSingleObject(stop.get(), INFINITE);
        return 17;
    }
    auto stop = event(token, "control-exit");
    std::thread([handle = stop.get()] {
        WaitForSingleObject(handle, INFINITE);
        ExitProcess(19);
    }).detach();
    auto read_allowed = event(token, "read-allowed", true);
    auto read_paused  = event(token, "read-paused");
    auto form_requested = event(token, "form-requested");
    auto form_received  = event(token, "form-received");
    auto response_allowed = event(token, "response-allowed", true);
    auto prompt_seen = event(token, "prompt-seen");
    auto control_initialized = event(token, "control-initialized");
    if (const auto traffic = grok::test::fixture_variable("GROK_TEST_TRAFFIC"); !traffic.empty()) {
        return grok::test::delivery_peer(traffic, [&] { SetEvent(control_initialized.get()); });
    }
    for (std::string line; std::getline(std::cin, line);) {
        const auto query = grok::parse_message(line);
        require(query.has_value(), "native fixture input was not JSON");
        const auto method = json::text(*query, "method");
        if (json::member(*query, "id") == Json(34)) {
            const auto& form = json::member(json::member(*query, "result"), "result");
            require(!query->find("method") && json::text(form, "outcome") == "accept" &&
                json::text(json::member(form, "content"), "text") == form_text(),
                "native form response changed");
            SetEvent(form_received.get());
            emit_chunk(std::string(17 * 1024 * 1024, 'x'));
            continue;
        }
        if (method == "test/pause") {
            ResetEvent(read_allowed.get());
            SetEvent(read_paused.get());
            WaitForSingleObject(read_allowed.get(), INFINITE);
            continue;
        }
        if (method == "test/eof") {
            CloseHandle(GetStdHandle(STD_OUTPUT_HANDLE));
            WaitForSingleObject(stop.get(), INFINITE);
            return 19;
        }
        if (method == "test/burst") {
            std::string bytes(1024 * 1024, 'x');
            bytes += "\nlast\n";
            DWORD written = 0;
            require(WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), bytes.data(), (DWORD)bytes.size(), &written, nullptr),
                "native burst write failed");
            continue;
        }
        Json result = Json::object();
        if (method == "test/length") {
            result = Json((std::int64_t)json::text(json::member(*query, "params"), "text").size());
        }
        else if (method == "initialize") {
            result = json::object({{"protocolVersion", Json(1)},
                {"_meta", json::object({{"agentInstanceId", Json("fixture-leader")}})}});
        }
        else if (method == "_x.ai/sessions/list") {
            auto sessions = Json::array();
            sessions.push_back(json::object({{"sessionId", Json("native-session")}, {"cwd", Json("/work")},
                {"resident", Json(true)}, {"activity", Json("idle")},
                {"origin", json::object({{"kind", Json("local")}})}}));
            result = json::object({{"result", json::object({{"sessions", std::move(sessions)}})}});
        }
        else if (method == "_x.ai/session/info") {
            if (WaitForSingleObject(form_requested.get(), 0) == WAIT_OBJECT_0) {
                grok::test::emit_form();
            }
            else {
                emit_chunk("During subscription");
            }
            result = json::object({{"result", json::object({{"sessionId", Json("native-session")}})}});
        }
        else if (method == "session/prompt") {
            SetEvent(prompt_seen.get());
            WaitForSingleObject(response_allowed.get(), INFINITE);
            const auto& params = json::member(*query, "params");
            emit(json::object({{"jsonrpc", Json("2.0")}, {"method", Json("_x.ai/queue/changed")},
                {"params", json::object({{"sessionId", Json("native-session")},
                    {"runningPromptId", json::member(json::member(params, "_meta"), "promptId")}})}}));
            result = json::object({{"stopReason", Json("end_turn")}});
        }
        emit(json::object({{"jsonrpc", Json("2.0")}, {"id", json::member(*query, "id")},
            {"result", std::move(result)}}));
        if (method == "initialize") {
            SetEvent(control_initialized.get());
        }
        if (method == "_x.ai/session/info" && WaitForSingleObject(form_requested.get(), 0) == WAIT_OBJECT_0) {
            ResetEvent(read_allowed.get());
            SetEvent(read_paused.get());
            WaitForSingleObject(read_allowed.get(), INFINITE);
        }
    }
    return 0;
}

std::wstring quote(const std::string& value)
{
    // These arguments are executable paths and hexadecimal fixture tokens.
    return L"\"" + wide(value) + L"\"";
}

struct Peers
{
    std::string token = addon::random_nonce_hex();
    Handle tui_exit = event(token, "tui-exit");
    Handle leader_exit = event(token, "leader-exit");
    Handle control_exit = event(token, "control-exit");
    Handle tui_ready = event(token, "tui-ready");
    Handle read_allowed = event(token, "read-allowed", true);
    Handle read_paused = event(token, "read-paused");
    Handle form_requested = event(token, "form-requested");
    Handle form_received  = event(token, "form-received");
    Handle response_allowed = event(token, "response-allowed", true);
    Handle prompt_seen = event(token, "prompt-seen");
    Handle control_initialized = event(token, "control-initialized");
};

HANDLE start_hidden(const std::string& executable, std::wstring arguments)
{
    std::wstring command = quote(executable) + L" " + arguments;
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle null(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &security, OPEN_EXISTING, 0, nullptr));
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = startup.hStdOutput = startup.hStdError = null.get();
    PROCESS_INFORMATION process{};
    require(CreateProcessW(wide(executable).c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process), "fixture process creation failed");
    CloseHandle(process.hThread);
    return process.hProcess;
}

Json private_request(const std::string& token, const Json& request, grok::Chat_reader_handle* reader = nullptr,
    grok::Chat_reader_endpoint* progress = nullptr)
{
    const auto response = grok::exchange_wake_request(token, addon::serialize_json(request), [](int delay) {
        if (delay) { Sleep((DWORD)delay); }
        return false;
    }, {}, reader, progress);
    require(response.response.has_value(), "bridge exchange lost its response");
    const auto parsed = grok::parse_message(*response.response);
    require(parsed.has_value(), "bridge response was not JSON");
    return *parsed;
}

class Session : public Peers
{
public:
    Session(const std::string& bridge, const std::string& peer)
    {
        m_process = start_hidden(bridge, L"--serve " + wide(token) + L" " + quote(peer));
        require(WaitForSingleObject(tui_ready.get(), 12000) == WAIT_OBJECT_0, "native TUI did not start");
    }

    ~Session()
    {
        if (m_process) {
            SetEvent(tui_exit.get());
            if (WaitForSingleObject(m_process, 6000) != WAIT_OBJECT_0) {
                TerminateProcess(m_process, 3);
                WaitForSingleObject(m_process, 6000);
            }
            CloseHandle(m_process);
        }
    }

    HANDLE process() const { return m_process; }

    Json exchange(const Json& request) { return private_request(token, request); }

    Json request(bool notify, const std::string& id = "mailbox-17") const
    {
        addon::Session_wake_target target;
        target.provider_session_id = "native-session";
        target.working_directory = "/work";
        target.launcher_argv = {"bridge", "--serve", token, "grok"};
        target.correlation = {std::string(32, 'b')};
        target.launch_environment = {addon::host_platform_id(), Json::object(), std::nullopt};
        target.binding = json::object({{"transport", Json("grok-private-leader-v1")}, {"token", Json(token)}});
        const auto payload = notify
            ? addon::encode_session_wake_notify_request({target, id, "Read your mailbox."})
            : addon::encode_session_wake_inspect_request({target});
        return json::object({{"operation", Json(notify ? "notify" : "inspect")}, {"payload", payload}});
    }

    void initialize()
    {
        // The TUI and ACP client start independently. Inspect only after the
        // native initialize reply is in the bridge's pending control read.
        require(WaitForSingleObject(control_initialized.get(), 12000) == WAIT_OBJECT_0,
            "native control initialization did not complete");
        const auto observed = exchange(json::object({{"operation", Json("observe")}, {"token", Json(token)},
            {"transition_nonce", Json(std::string(32, 'b'))},
            {"event", json::object({{"hook_event_name", Json("SessionStart")}, {"sessionId", Json("native-session")}})}}));
        require(json::member(observed, "observed") == Json(true), "session observation failed");
        const auto ready = exchange(request(false));
        require(json::member(ready, "available") == Json(true), "native session was unavailable");
    }

private:
    HANDLE m_process = nullptr;
};

class Chat_client
{
public:
    explicit Chat_client(std::string token, std::string consumer = addon::random_nonce_hex())
    :
        m_token(std::move(token)),
        m_consumer(std::move(consumer))
    {}

    Json request(const char* operation, Json payload)
    {
        grok::Chat_reader_handle reader;
        const auto result = private_request(m_token, json::object({
            {"operation", Json(operation)}, {"token", Json(m_token)}, {"consumer", Json(m_consumer)},
            {"native_instance", Json("fixture-leader")}, {"payload", std::move(payload)}}),
            m_reader ? nullptr : &reader, m_reader.get());
        if (reader && json::member(result, "available") == Json(true)) {
            m_reader = std::move(reader);
        }
        return result;
    }

    Json open(const std::string& stream, const char* session = "native-session")
    {
        return request("chat-open", json::object({
            {"stream_id", Json(stream)}, {"conversation_id", Json(session)}}));
    }

    Json list() { return request("chat-list", json::object({{"cursor", Json("")}, {"limit", Json(1)}})); }

    Json events(const std::string& cursor = "0")
    {
        return request("chat-events", json::object({{"cursor", Json(cursor)}}));
    }

    void stop_reader() { m_reader.reset(); }

private:
    std::string m_token;
    std::string m_consumer;
    grok::Chat_reader_handle m_reader;
};

enum class After_receipt { DRAIN, STALL, LOSE_READER };

void answer_form(const std::string& bridge, const std::string& peer, After_receipt action)
{
    Session session(bridge, peer);
    session.initialize();
    SetEvent(session.form_requested.get());
    Chat_client chat{session.token};
    const auto stream = addon::random_nonce_hex();
    require(json::member(chat.open(stream), "available") == Json(true), "form chat did not open");
    require(WaitForSingleObject(session.read_paused.get(), 3000) == WAIT_OBJECT_0,
        "native form reader did not pause");
    const auto page   = chat.events();
    const auto& lines = json::member(page, "events");
    require(lines.is_array() && lines.as_array().size() == 2, "native form and guard were not delivered");
    const auto form = grok::chat_request(lines.as_array().back());
    require(form && form->request.kind == addon::Session_chat_request_kind::FORM, "native form did not decode");
    const auto answer = addon::encode_session_chat_respond_request({
        stream, addon::random_nonce_hex(), form->request.id, 1, addon::Session_chat_response_kind::ANSWER,
        json::object({{"text", Json(form_text())}})});
    require(addon::decode_session_chat_respond_request(answer, nullptr).has_value(), "invalid SDK form answer");

    // The adapter closes the request pipe as soon as its receipt arrives.
    const auto receipt = chat.request("chat-respond", answer);
    if (action == After_receipt::LOSE_READER) {
        chat.stop_reader();
    }
    if (action != After_receipt::STALL) {
        SetEvent(session.read_allowed.get());
    }
    require(json::text(receipt, "disposition") == "uncertain", "a form receipt claimed native acceptance");
    if (action == After_receipt::LOSE_READER) {
        const auto ready = session.exchange(session.request(false));
        require(json::member(ready, "available") == Json(true) &&
            WaitForSingleObject(session.form_received.get(), 0) == WAIT_OBJECT_0,
            "reader loss interrupted a committed native form or disabled wake");
        require(json::text(chat.events(), "reason") == "native_chat_reader_lost",
            "the lost reader retained events from the drain");
        return;
    }
    const auto roster = chat.list();
    if (action == After_receipt::STALL) {
        require(json::member(roster, "available") == Json(false) &&
            json::text(roster, "reason") == "native_control_closed",
            "a stalled native write left chat control available");
        return;
    }
    if (json::member(roster, "available") != Json(true)) {
        std::cerr << "Native control reported " << json::text(roster, "reason")
            << ", whole form received " << (WaitForSingleObject(session.form_received.get(), 0) == WAIT_OBJECT_0)
            << '\n';
    }
    require(json::member(roster, "available") == Json(true), "chat lost native control after the form receipt");
    require(WaitForSingleObject(session.form_received.get(), 0) == WAIT_OBJECT_0,
        "the next request overtook an incomplete native form");
    require(chat.request("chat-respond", answer) == receipt, "form replay changed the original receipt");
    const auto following = chat.events(json::text(page, "cursor"));
    const auto& updates  = json::member(following, "events");
    require(updates.is_array() && updates.as_array().size() == 1, "post-form event did not arrive alone");
    const auto& update  = json::member(json::member(updates.as_array().front(), "params"), "update");
    const auto& content = json::member(update, "content");
    require(json::text(content, "text") == std::string(17 * 1024 * 1024, 'x'), "post-form event changed");
    require(json::member(session.exchange(session.request(false)), "available") == Json(true),
        "a legal post-form chat event stopped wake");
}

void form_delivery(const std::string& bridge, const std::string& peer)
{
    answer_form(bridge, peer, After_receipt::DRAIN);
    answer_form(bridge, peer, After_receipt::STALL);
    answer_form(bridge, peer, After_receipt::LOSE_READER);
}

void inspection_during_drain(const std::string& bridge, const std::string& peer)
{
    require(_putenv_s("GROK_TEST_TRAFFIC", "paced") == 0, "could not select paced native reads");
    Session session(bridge, peer);
    session.initialize();
    require(_putenv_s("GROK_TEST_TRAFFIC", "") == 0, "could not clear paced native reads");
    Chat_client chat{session.token};
    const auto stream = addon::random_nonce_hex();
    require(json::member(chat.open(stream), "available") == Json(true), "first view did not open");
    const auto page   = chat.events();
    const auto& lines = json::member(page, "events");
    require(lines.is_array() && lines.as_array().size() == 2, "paced form guard was missing");
    const auto form = grok::chat_request(lines.as_array().back()).value();
    require(json::member(chat.open(addon::random_nonce_hex()), "available") == Json(true),
        "second view did not open");
    const auto receipt = chat.request("chat-respond", addon::encode_session_chat_respond_request({
        stream, addon::random_nonce_hex(), form.request.id, 1, addon::Session_chat_response_kind::ANSWER,
        json::object({{"text", Json(std::string(grok::test::k_form_bytes, 'a'))}})}));
    require(json::text(receipt, "disposition") == "uncertain", "paced form claimed acceptance");

    // Start the reader only after an independent caller has the request pipe.
    std::promise<bool> started;
    auto writing = started.get_future();
    auto inspect = std::async(std::launch::async, [&] {
        return grok::exchange_wake_request(session.token, addon::serialize_json(session.request(false)),
            [](int delay) {
                if (delay) Sleep((DWORD)delay);
                return false;
            }, [&](const std::function<bool()>& write) {
                const bool sent = write();
                started.set_value(sent);
                return sent;
            });
    });
    require(writing.wait_for(std::chrono::seconds(2)) == std::future_status::ready && writing.get(),
        "inspection did not take the private slot");
    const auto begin = Clock::now();
    auto reading = std::async(std::launch::async, [&] { return chat.events(json::text(page, "cursor")); });
    const auto result  = inspect.get();
    const auto elapsed = Clock::now() - begin;
    require(result.response && json::member(json::parse(*result.response).value(), "available") == Json(true),
        "inspection failed during the paced form");
    require(elapsed > std::chrono::seconds(6), "inspection did not hold the pipe beyond the reader idle bound");
    std::cout << "inspection succeeded after holding the private slot for "
        << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms during chat-events\n";
    const auto after = reading.get();
    const auto& events = json::member(after, "events");
    require(events.is_array() && events.as_array().size() == 1, "the reader lost the paced update");
    const auto& update = json::member(json::member(events.as_array().front(), "params"), "update");
    require(json::text(json::member(update, "content"), "text") == grok::test::k_delivered,
        "the update changed while inspection held the pipe");
}

void reader_process(const std::string& token, const std::string& consumer)
{
    Chat_client chat{token, consumer};
    const auto stream = addon::random_nonce_hex();
    require(json::member(chat.open(stream), "available") == Json(true), "reader did not open");
    chat.request("chat-close", json::object({{"stream_id", Json(stream)}}));
    const auto page   = chat.events();
    const auto& lines = json::member(page, "events");
    require(lines.is_array() && lines.as_array().size() == 1, "closing a view lost its subscribed event");
    require(json::member(chat.open(addon::random_nonce_hex()), "available") == Json(true),
        "the live reader could not reopen a view");
    // Stop between requests, without running any client cleanup.
    ExitProcess(0);
}

void reader_loss(const std::string& bridge, const std::string& peer)
{
    Session session(bridge, peer);
    session.initialize();
    const auto consumer = addon::random_nonce_hex();
    Chat_client observer{session.token, consumer};
    Handle reader(start_hidden(peer, L"--reader " + wide(session.token) + L" " + wide(consumer)));
    DWORD status = 0;
    require(WaitForSingleObject(reader.get(), 12000) == WAIT_OBJECT_0 &&
        GetExitCodeProcess(reader.get(), &status) && status == 0,
        "live reader lost events or could not close and reopen its view");
    for (const auto* id : {"after-exit-one", "after-exit-two"}) {
        const auto wake = session.exchange(session.request(true, id));
        require(json::text(wake, "disposition") == "accepted", "reader exit disabled native wake");
    }
    const auto page = observer.events();
    require(addon::serialize_json(page).find("after-exit-two") == std::string::npos,
        "the bridge queued both later wake events for a reader that had exited");
    require(json::member(page, "available") == Json(false),
        "the bridge retained chat authority after its sole reader exited");
}

void failed_admission(const std::string& bridge, const std::string& peer)
{
    Session session(bridge, peer);
    session.initialize();
    Chat_client chat{session.token};
    const auto missing = chat.open(addon::random_nonce_hex(), "missing-session");
    require(json::member(missing, "available") == Json(false), "missing actor was available");
    const auto wake = session.exchange(session.request(true));
    require(json::text(wake, "disposition") == "accepted", "failed admission disabled native wake");
    require(json::member(chat.events(), "available") == Json(false),
        "a failed open retained native events without admitting a reader");
    const auto consumer = addon::random_nonce_hex();
    {
        Chat_client next{session.token, consumer};
        require(json::member(next.list(), "available") == Json(true), "a failed open kept the reader binding");
    }
    // Admission succeeded but the reader stopped before its very first poll.
    require(json::member(session.exchange(session.request(false)), "available") == Json(true),
        "reader setup loss disabled wake");
    Chat_client observer{session.token, consumer};
    require(json::text(observer.events(), "reason") == "native_chat_reader_lost",
        "a lost list connection left provisional events live");
}

Handle connect_client(const std::string& token, bool overlapped = false)
{
    const auto name = L"\\\\.\\pipe\\Logonomic.Grok." + wide(token);
    Handle client(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE,
        0, nullptr, OPEN_EXISTING, overlapped ? FILE_FLAG_OVERLAPPED : 0, nullptr));
    require(bool(client), "private client connect failed");
    DWORD mode = PIPE_READMODE_MESSAGE;
    require(SetNamedPipeHandleState(client.get(), &mode, nullptr, nullptr), "private client message mode failed");
    return client;
}

void write(HANDLE pipe, std::string_view bytes)
{
    DWORD count = 0;
    require(WriteFile(pipe, bytes.data(), (DWORD)bytes.size(), &count, nullptr) && count == bytes.size(),
        "private client write failed");
}

std::vector<Handle> original_children()
{
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    require(bool(snapshot), "child snapshot failed");
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    require(Process32FirstW(snapshot.get(), &entry), "child enumeration failed");
    std::vector<Handle> children;
    do {
        if (entry.th32ParentProcessID == GetCurrentProcessId()) {
            children.emplace_back(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                FALSE, entry.th32ProcessID));
            require(bool(children.back()), "original child handle could not be retained");
        }
    } while (Process32NextW(snapshot.get(), &entry));
    require(children.size() == 3, "fixture did not retain exactly its three native children");
    return children;
}

grok::Wake_poll until(grok::Wake_runtime& runtime, const std::function<bool(const grok::Wake_poll&)>& done,
    std::chrono::milliseconds timeout = std::chrono::seconds(3))
{
    const auto deadline = Clock::now() + timeout;
    for (;;) {
        auto result = runtime.poll();
        if (done(result)) {
            return result;
        }
        require(!result.exit_code, "runtime exited before expected event");
        require(Clock::now() < deadline, "runtime event deadline expired");
        runtime.wait(deadline);
    }
}

void native_contracts(const std::string& bridge, const std::string& peer)
{
    // The oracles are the owned launch/protocol contract and Win32 overlapped
    // completion, pipe message framing and process-handle wait semantics.
    {
        Peers peers;
        auto runtime = grok::start_wake_runtime(peers.token, {peer});
        require(bool(runtime), "native runtime did not start");
        const auto begin = Clock::now();
        runtime->wait(begin + std::chrono::milliseconds(150));
        require(Clock::now() - begin >= std::chrono::milliseconds(140), "quiet wait returned without an event/deadline");
        {
            auto client = connect_client(peers.token);
            write(client.get(), "request");
            // Both connection and request can complete before entering wait.
            runtime->wait(Clock::now() + std::chrono::seconds(1));
            const auto request = until(*runtime, [](const auto& value) { return value.request.has_value(); });
            require(request.request == "request", "pre-wait request was lost");
            runtime->reply("retained response");
            (void)runtime->poll();
            Sleep(200);
            char buffer[128]{};
            DWORD count = 0;
            require(ReadFile(client.get(), buffer, sizeof(buffer), &count, nullptr) &&
                std::string_view(buffer, count) == "retained response", "reply was discarded before client read");
        }
        until(*runtime, [](const auto& value) { return value.request_disconnected; });
        auto replacement = connect_client(peers.token);
        const std::string filling_request(65536, 'r');
        write(replacement.get(), filling_request);
        require(until(*runtime, [](const auto& value) { return value.request.has_value(); }).request == filling_request,
            "closed client listener did not rearm or a request that fills the pipe changed");
    }
    std::cout << "pre-wait connect/read, reply retention, disconnect and rearm passed\n";
    {
        Peers peers;
        auto runtime = grok::start_wake_runtime(peers.token, {peer});
        require(bool(runtime), "reader timeout runtime did not start");
        const auto wait = [](int delay) {
            if (delay) Sleep((DWORD)delay);
            return false;
        };
        grok::Chat_reader_handle reader;
        auto admitting = std::async(std::launch::async, [&] {
            return grok::exchange_wake_request(peers.token, "first", wait, {}, &reader);
        });
        until(*runtime, [](const auto& value) { return value.request.has_value(); });
        runtime->reply("opened", true);
        require(admitting.get().response == "opened" && reader, "failed to admit the event reader");
        (void)runtime->poll();

        const auto line = addon::serialize_json(json::object({{"id", Json("length")},
            {"method", Json("test/length")}, {"params", json::object({
                {"text", Json(std::string(grok::test::k_form_bytes, 'x'))}})}})) + '\n';
        require(runtime->write_chat(line), "the previous native line did not start");
        until(*runtime, [](const auto& value) { return !value.control_lines.empty(); });
        // Stop servicing the live bridge. Earlier movement cannot renew a fresh wait.
        const auto begin = Clock::now();
        const auto silent = grok::exchange_wake_request(peers.token, "events", wait, {}, nullptr, reader.get());
        const auto elapsed = Clock::now() - begin;
        require(silent.request_written && !silent.response &&
            elapsed >= std::chrono::seconds(6) && elapsed < std::chrono::seconds(7),
            "a silent bridge with earlier progress outlived its idle wait");
    }
    std::cout << "silent bridge timed out with the reader handle still open\n";
    {
        // Far above every buffer on the way, in both directions of both links.
        std::string text(20 * 1024 * 1024, 't');
        text[65536] = '\n'; // Ordinary data even at the start of another piece.
        Peers peers;
        auto runtime = grok::start_wake_runtime(peers.token, {peer});
        require(bool(runtime), "long message runtime did not start");
        auto exchanged = std::async(std::launch::async, [&] {
            return grok::exchange_wake_request(peers.token, text, [](int delay) {
                if (delay) { Sleep((DWORD)delay); }
                return false;
            });
        });
        const auto request = until(*runtime, [](const auto& value) { return value.request.has_value(); },
            std::chrono::seconds(30));
        require(request.request == text, "long private request changed on the way");
        require(runtime->write_control(addon::serialize_json(json::object({{"id", Json("length")},
            {"method", Json("test/length")}, {"params", json::object({{"text", Json(text)}})}})) + '\n'),
            "long native line was refused");
        const auto counted = until(*runtime, [](const auto& value) { return !value.control_lines.empty(); },
            std::chrono::seconds(30));
        const auto answer = json::parse(counted.control_lines.front());
        require(answer && json::member(*answer, "result") == Json((std::int64_t)text.size()),
            "long native line did not arrive whole");
        runtime->reply(text);
        until(*runtime, [](const auto& value) { return value.request_disconnected; }, std::chrono::seconds(30));
        const auto response = exchanged.get();
        require(response.request_written && response.response == text, "long private response changed on the way");
    }
    std::cout << "messages of any length passed in both directions\n";
    {
        Peers peers;
        auto runtime = grok::start_wake_runtime(peers.token, {peer});
        require(bool(runtime), "expiry runtime did not start");
        auto client = connect_client(peers.token);
        const auto begin = Clock::now();
        until(*runtime, [](const auto& value) { return value.request_disconnected; }, std::chrono::seconds(10));
        require(Clock::now() - begin >= std::chrono::seconds(7), "connected client expired before its bound");
    }
    std::cout << "incomplete client eight-second deadline passed\n";
    {
        Peers peers;
        auto runtime = grok::start_wake_runtime(peers.token, {peer});
        require(bool(runtime), "framing runtime did not start");
        require(runtime->write_control("{\"method\":\"test/burst\"}\n"), "burst request write failed");
        std::vector<std::string> lines;
        until(*runtime, [&](const auto& value) {
            lines.insert(lines.end(), value.control_lines.begin(), value.control_lines.end());
            return lines.size() == 2;
        });
        require(lines[0].size() == 1024 * 1024 && lines[1] == "last", "maximum native line or trailing frame lost");
        require(runtime->write_control("{\"method\":\"test/eof\"}\n"), "EOF request write failed");
        until(*runtime, [](const auto& value) { return value.control_closed; });
        // A settled EOF/control handle must leave the idle wait set.
        const auto begin = Clock::now();
        runtime->wait(begin + std::chrono::milliseconds(150));
        require(Clock::now() - begin >= std::chrono::milliseconds(140), "settled native EOF spins the wait loop");
    }
    std::cout << "maximum-line burst, native EOF and settled wait source passed\n";
    for (const bool disconnect : {false, true}) {
        Peers peers;
        auto runtime = grok::start_wake_runtime(peers.token, {peer});
        require(bool(runtime), "backpressure runtime did not start");
        require(runtime->write_control("{\"method\":\"test/pause\"}\n"), "pause request write failed");
        require(WaitForSingleObject(peers.read_paused.get(), 3000) == WAIT_OBJECT_0, "native reader did not pause");
        (void)runtime->poll();
        {
            auto client = connect_client(peers.token);
            write(client.get(), "request");
            until(*runtime, [](const auto& value) { return value.request.has_value(); });
            require(runtime->write_control(std::string(65536, 'x')), "first full native buffer rejected");
            (void)runtime->poll();
            require(runtime->write_control(std::string(65536, 'y')), "pending native write rejected");
            if (!disconnect) {
                until(*runtime, [](const auto& value) { return value.control_closed; });
            }
        }
        if (disconnect) {
            const auto cancelled = until(*runtime, [](const auto& value) { return value.request_disconnected; });
            require(cancelled.control_closed, "client disconnect did not cancel outstanding native write");
        }
        require(!runtime->write_control("replay"), "cancelled native write reopened for replay");
    }
    std::cout << "pending native write deadline and disconnect cancellation passed\n";
    {
        Peers peers;
        auto runtime = grok::start_wake_runtime(peers.token, {peer});
        require(bool(runtime), "drain runtime did not start");
        require(runtime->write_control("{\"method\":\"test/pause\"}\n"), "pause request write failed");
        require(WaitForSingleObject(peers.read_paused.get(), 3000) == WAIT_OBJECT_0, "native reader did not pause");
        const auto text = form_text();
        const auto line = addon::serialize_json(json::object({{"id", Json("length")},
            {"method", Json("test/length")}, {"params", json::object({{"text", Json(text)}})}})) + '\n';
        {
            auto owner = connect_client(peers.token);
            write(owner.get(), "owner");
            until(*runtime, [](const auto& value) { return value.request.has_value(); });
            require(runtime->write_chat(line), "native line did not start");
            runtime->reply("receipt");
            char buffer[16]{};
            DWORD count = 0;
            require(ReadFile(owner.get(), buffer, sizeof(buffer), &count, nullptr) &&
                std::string_view(buffer, count) == "receipt", "owner did not receive its receipt");
        }
        const auto disconnected = [](const auto& value) {
            require(!value.request && !value.control_closed, "a later connection interrupted the committed line");
            return value.request_disconnected;
        };
        until(*runtime, disconnected);
        {
            // Cancel a private request after the first piece, before dispatch.
            auto partial = connect_client(peers.token, true);
            OVERLAPPED operation{};
            DWORD count = 0;
            const auto sent = WriteFile(partial.get(), text.data(), (DWORD)text.size(), &count, &operation);
            require(sent || GetLastError() == ERROR_IO_PENDING, "could not start the partial request");
            const auto first = runtime->poll();
            CancelIoEx(partial.get(), &operation);
            GetOverlappedResult(partial.get(), &operation, &count, TRUE);
            require(!first.request && !first.control_closed, "partial request escaped admission");
        }
        until(*runtime, disconnected);
        {
            auto queued = connect_client(peers.token);
            write(queued.get(), "waiting");
            const auto held = runtime->poll();
            require(!held.request && !held.control_closed, "a waiting request overtook the committed line");
        }
        until(*runtime, disconnected);
        SetEvent(peers.read_allowed.get());
        const auto drained = until(*runtime, [](const auto& value) {
            require(!value.request && !value.control_closed, "a cancelled request was dispatched");
            return !value.control_lines.empty();
        });
        const auto result = json::parse(drained.control_lines.front());
        require(result && json::member(*result, "result") == Json((std::int64_t)text.size()),
            "cancelling another caller truncated the committed line");
    }
    std::cout << "partial and waiting callers cancelled without truncating the committed line\n";
    for (int source = 0; source != 3; ++source) {
        Peers peers;
        auto runtime = grok::start_wake_runtime(peers.token, {peer});
        require(bool(runtime), "process exit runtime did not start");
        const HANDLE stop = source == 0 ? peers.tui_exit.get() :
            source == 1 ? peers.leader_exit.get() : peers.control_exit.get();
        SetEvent(stop);
        const auto exited = until(*runtime, [source](const auto& value) {
            return source == 2 ? value.control_closed : value.exit_code.has_value();
        });
        if (source != 2) {
            require(exited.exit_code == (source == 0 ? 17 : 3), "original child exit status changed");
        }
        else {
            const auto begin = Clock::now();
            runtime->wait(begin + std::chrono::milliseconds(150));
            require(Clock::now() - begin >= std::chrono::milliseconds(140), "settled child spins the wait loop");
            SetEvent(peers.tui_exit.get());
            require(until(*runtime, [](const auto& value) { return value.exit_code.has_value(); }).exit_code == 17,
                "TUI exit was lost after control exit");
        }
    }
    std::cout << "original TUI/leader/control exits and settled handles passed\n";
    {
        Session session(bridge, peer);
        session.initialize();
        ResetEvent(session.response_allowed.get());
        const auto begin = Clock::now();
        const auto receipt = session.exchange(session.request(true));
        require(json::text(receipt, "disposition") == "uncertain", "timed-out native prompt lost uncertainty");
        require(Clock::now() - begin >= std::chrono::seconds(3) &&
            Clock::now() - begin < std::chrono::seconds(6), "protocol request deadline was not observed");
        ResetEvent(session.prompt_seen.get());
        SetEvent(session.response_allowed.get());
        const auto repeat = session.exchange(session.request(true));
        require(json::text(repeat, "disposition") != "accepted" &&
            WaitForSingleObject(session.prompt_seen.get(), 0) == WAIT_TIMEOUT, "uncertain prompt was replayed");
    }
    {
        Session session(bridge, peer);
        session.initialize();
        ResetEvent(session.response_allowed.get());
        const auto result = grok::exchange_wake_request(session.token,
            addon::serialize_json(session.request(true)), [&](int delay) {
                return WaitForSingleObject(session.prompt_seen.get(), (DWORD)delay) == WAIT_OBJECT_0;
            });
        require(result.request_written && !result.response, "request cancellation did not disconnect pending caller");
        ResetEvent(session.prompt_seen.get());
        SetEvent(session.response_allowed.get());
        require(json::text(session.exchange(session.request(true)), "disposition") != "accepted" &&
            WaitForSingleObject(session.prompt_seen.get(), 0) == WAIT_TIMEOUT, "disconnected prompt was replayed");
    }
    std::cout << "actual bridge request deadline, cancelled receipt and uncertain no-replay passed\n";
    DWORD before = 0, after = 0;
    require(GetProcessHandleCount(GetCurrentProcess(), &before), "initial handle sample failed");
    for (int trial = 0; trial != 8; ++trial) {
        Peers peers;
        auto runtime = grok::start_wake_runtime(peers.token, {peer});
        require(bool(runtime), "teardown runtime did not start");
        auto children = original_children();
        if (trial % 2) {
            auto client = connect_client(peers.token);
            write(client.get(), "request");
            until(*runtime, [](const auto& value) { return value.request.has_value(); });
            runtime->reply(std::string(128 * 1024, 'z'));
            // The reader stays alive without draining the oversized response,
            // so destruction must cancel and reap both outstanding directions.
            runtime.reset();
        }
        else {
            runtime.reset();
        }
        for (const auto& child : children) {
            require(WaitForSingleObject(child.get(), 0) == WAIT_OBJECT_0,
                "runtime teardown left an original child running");
        }
    }
    require(GetProcessHandleCount(GetCurrentProcess(), &after), "final handle sample failed");
    require(after == before, "pending operation teardown leaked handles");
    std::cout << "repeated pending connect/read/write destruction settled without handle leaks\n";
}

unsigned long long cpu_ticks(HANDLE process)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    require(GetProcessTimes(process, &created, &exited, &kernel, &user), "process CPU sample failed");
    const auto ticks = [](FILETIME value) {
        return ((unsigned long long)value.dwHighDateTime << 32) | value.dwLowDateTime;
    };
    return ticks(kernel) + ticks(user);
}

void measure(const std::string& bridge, const std::string& peer)
{
    for (int trial = 0; trial != 3; ++trial) {
        Session session(bridge, peer);
        session.initialize();
        Sleep(150);
        unsigned long long before_cycles = 0, after_cycles = 0;
        QueryProcessCycleTime(session.process(), &before_cycles);
        const auto before_cpu = cpu_ticks(session.process());
        const auto before = Clock::now();
        Sleep(3000);
        const auto elapsed = std::chrono::duration<double>(Clock::now() - before).count();
        const auto cpu = cpu_ticks(session.process()) - before_cpu;
        QueryProcessCycleTime(session.process(), &after_cycles);
        std::vector<double> latency;
        for (int i = 0; i != 24; ++i) {
            Sleep((DWORD)((i * 7 + trial * 3) % 18));
            const auto begin = Clock::now();
            const auto receipt = session.exchange(session.request(true, "mailbox-" + std::to_string(i)));
            latency.push_back(std::chrono::duration<double, std::milli>(Clock::now() - begin).count());
            require(json::text(receipt, "disposition") == "accepted", "native notification not accepted");
        }
        std::sort(latency.begin(), latency.end());
        std::cout << "trial=" << trial << " idle_seconds=" << elapsed << " cpu_ms=" << cpu / 10000.0
            << " cycles=" << after_cycles - before_cycles << " latency_ms_min=" << latency.front()
            << " p50=" << latency[12] << " p95=" << latency[22] << " max=" << latency.back() << '\n';
    }
}
} // namespace

void grok::test::with_bridge(const std::string& bridge, const std::string& peer, const Exercise& exercise)
{
    Session session(bridge, peer);
    require(WaitForSingleObject(session.control_initialized.get(), 12000) == WAIT_OBJECT_0,
        "delivery peer did not initialize");
    exercise(session.token);
}

int main(int argc, char** argv)
{
    try {
        const std::vector<std::string> args(argv + 1, argv + argc);
        if (std::find(args.begin(), args.end(), "--leader-socket") != args.end()) {
            return native_peer(args);
        }
        if (args.size() == 3 && args[0] == "--reader") {
            reader_process(args[1], args[2]);
        }
        require(args.size() == 2, "expected a fixture and its bridge or package");
        const auto peer = addon::path_to_utf8(std::filesystem::absolute(addon::path_from_utf8(argv[0])));
        if (args[0] == "--wake-traffic") return grok::test::wake_traffic(args[1], peer);
        if (args[0] == "--chat-traffic") return grok::test::chat_traffic(args[1], peer);
        if (args[0] == "--measure") {
            measure(args[1], peer);
        }
        else if (args[0] == "--idle") {
            Session session(args[1], peer);
            session.initialize();
            std::cout << GetProcessId(session.process()) << std::endl;
            Sleep(12000);
        }
        else {
            require(args[0] == "--session-bridge", "unknown test mode");
            native_contracts(args[1], peer);
            bool passed = true;
            for (const auto check : {form_delivery, reader_loss, failed_admission, inspection_during_drain}) {
                try {
                    check(args[1], peer);
                }
                catch (const std::exception& error) {
                    std::cerr << error.what() << '\n';
                    passed = false;
                }
            }
            if (!passed) {
                return 1;
            }
            std::cout << "native form receipt, view lifetime and reader loss passed\n";
        }
        return 0;
    }
    catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
