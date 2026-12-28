#include "grok_wake_transport.h"

#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <filesystem>
#include <set>
#include <thread>
#include <utility>

namespace grok {
namespace {
using Clock = std::chrono::steady_clock;

// What one read or write moves. A message may be any number of these, and each
// one that arrives shows that the other side is there.
constexpr std::size_t k_piece_bytes = 64 * 1024;
constexpr auto k_client_wait  = std::chrono::seconds(8);
constexpr auto k_native_wait  = std::chrono::milliseconds(250);
constexpr auto k_request_wait = std::chrono::seconds(6);

struct Handle
{
    HANDLE value = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(other.value) { other.value = INVALID_HANDLE_VALUE; }
    Handle& operator=(Handle&& other) noexcept
    {
        reset(); value = other.value; other.value = INVALID_HANDLE_VALUE; return *this;
    }
    explicit operator bool() const { return value && value != INVALID_HANDLE_VALUE; }
    void reset(HANDLE next = INVALID_HANDLE_VALUE)
    {
        if (*this) CloseHandle(value);
        value = next;
    }
};

struct io_result_t
{
    DWORD error;
    DWORD count;
};

class Pipe_operation
{
public:
    Pipe_operation() { m_overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~Pipe_operation()
    {
        cancel();
        if (m_overlapped.hEvent) {
            CloseHandle(m_overlapped.hEvent);
        }
    }
    Pipe_operation(const Pipe_operation&) = delete;
    Pipe_operation& operator=(const Pipe_operation&) = delete;

    bool valid() const { return m_overlapped.hEvent != nullptr; }
    bool active() const { return m_file != INVALID_HANDLE_VALUE; }
    HANDLE event() const { return m_overlapped.hEvent; }
    const char* data() const { return m_buffer.data(); }

    std::string_view received(const io_result_t& result) const { return {m_buffer.data(), result.count}; }

    void connect(HANDLE file)
    {
        begin(file);
        complete(ConnectNamedPipe(file, &m_overlapped));
        if (m_result.error == ERROR_PIPE_CONNECTED) {
            m_result.error = ERROR_SUCCESS;
        }
    }

    void read(HANDLE file, std::size_t size)
    {
        m_buffer.resize(size);
        begin(file);
        complete(ReadFile(file, m_buffer.data(), (DWORD)m_buffer.size(), &m_result.count, &m_overlapped));
    }

    void write(HANDLE file, std::string_view bytes)
    {
        // A message-mode pipe needs one WriteFile call for the whole message.
        if (bytes.size() > MAXDWORD) {
            begin(file);
            m_result.error = ERROR_BAD_LENGTH;
            SetEvent(m_overlapped.hEvent);
            return;
        }
        m_buffer.assign(bytes.begin(), bytes.end());
        begin(file);
        complete(WriteFile(file, m_buffer.data(), (DWORD)m_buffer.size(), &m_result.count, &m_overlapped));
    }

    std::optional<io_result_t> take()
    {
        if (!active()) {
            return std::nullopt;
        }
        if (m_result.error == ERROR_IO_PENDING) {
            if (!GetOverlappedResult(m_file, &m_overlapped, &m_result.count, FALSE)) {
                const auto error = GetLastError();
                if (error == ERROR_IO_INCOMPLETE) {
                    return std::nullopt;
                }
                m_result.error = error;
            }
            else {
                m_result.error = ERROR_SUCCESS;
            }
        }
        m_file = INVALID_HANDLE_VALUE;
        return m_result;
    }

    void cancel()
    {
        if (active() && m_result.error == ERROR_IO_PENDING) {
            // CancelIoEx requests cancellation; only completion releases the
            // kernel's access to this OVERLAPPED, event and buffer.
            CancelIoEx(m_file, &m_overlapped);
            DWORD count = 0;
            GetOverlappedResult(m_file, &m_overlapped, &count, TRUE);
        }
        m_file = INVALID_HANDLE_VALUE;
    }

private:
    void begin(HANDLE file)
    {
        ResetEvent(m_overlapped.hEvent);
        const auto event = m_overlapped.hEvent;
        m_overlapped = {};
        m_overlapped.hEvent = event;
        m_result = {};
        m_file = file;
    }

    void complete(BOOL success)
    {
        m_result.error = success ? ERROR_SUCCESS : GetLastError();
        if (m_result.error == ERROR_MORE_DATA) {
            // A part of a message was read at once; ReadFile itself does not say how much.
            GetOverlappedResult(m_file, &m_overlapped, &m_result.count, FALSE);
        }
        if (m_result.error != ERROR_IO_PENDING) {
            SetEvent(m_overlapped.hEvent);
        }
    }

    OVERLAPPED m_overlapped{};
    HANDLE m_file = INVALID_HANDLE_VALUE;
    io_result_t m_result{};
    std::vector<char> m_buffer;
};

std::wstring wide(std::string_view value)
{
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (!length) return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), length);
    return result;
}

std::string utf8(std::wstring_view value)
{
    const int length = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), length, nullptr, nullptr);
    return result;
}

std::wstring quote(std::wstring_view value)
{
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (const wchar_t ch : value) {
        if (ch == L'\\') { ++slashes; continue; }
        result.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        result += ch;
    }
    result.append(slashes * 2, L'\\');
    return result + L'"';
}

std::wstring pipe_name(std::string_view token)
{
    if (token.size() != 32 || token.find_first_not_of("0123456789abcdef") != std::string_view::npos) return {};
    return L"\\\\.\\pipe\\Logonomic.Grok." + wide(token);
}

Handle duplicate(HANDLE original)
{
    HANDLE result = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), original, GetCurrentProcess(), &result, 0, TRUE, DUPLICATE_SAME_ACCESS)) return {};
    return Handle(result);
}

Handle spawn(const std::vector<std::string>& argv, HANDLE job, const std::array<HANDLE, 3>& streams, bool interactive)
{
    std::wstring command;
    for (const auto& argument : argv) {
        if (!command.empty()) command += L' ';
        command += quote(wide(argument));
    }
    std::array<Handle, 3> inherited{duplicate(streams[0]), duplicate(streams[1]), duplicate(streams[2])};
    if (!inherited[0] || !inherited[1] || !inherited[2]) return {};
    std::array<HANDLE, 3> handles{inherited[0].value, inherited[1].value, inherited[2].value};
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<unsigned char> storage(bytes);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) return {};
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb         = sizeof(startup);
    startup.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput  = handles[0];
    startup.StartupInfo.hStdOutput = handles[1];
    startup.StartupInfo.hStdError  = handles[2];
    startup.lpAttributeList       = attributes;
    PROCESS_INFORMATION process{};
    const DWORD hidden = interactive && GetConsoleCP() ? 0 : CREATE_NO_WINDOW;
    const bool started = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        handles.data(), sizeof(handles), nullptr, nullptr) &&
        CreateProcessW(wide(argv.front()).c_str(), command.data(), nullptr, nullptr, TRUE,
            EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | hidden,
            nullptr, nullptr, &startup.StartupInfo, &process);
    DeleteProcThreadAttributeList(attributes);
    if (!started) return {};
    Handle child(process.hProcess);
    Handle thread(process.hThread);
    // Assign before the first instruction: even native reconnect/spawn paths
    // cannot escape this launch's nested job or outlive the original TUI.
    if ((job && !AssignProcessToJobObject(job, child.value)) || ResumeThread(thread.value) == static_cast<DWORD>(-1)) {
        TerminateProcess(child.value, 3);
        WaitForSingleObject(child.value, INFINITE);
        return {};
    }
    return child;
}

std::set<std::wstring> leader_pipes()
{
    std::set<std::wstring> result;
    WIN32_FIND_DATAW data{};
    const HANDLE search = FindFirstFileW(L"\\\\.\\pipe\\grok-leader-*", &data);
    if (search == INVALID_HANDLE_VALUE) return result;
    do { result.emplace(data.cFileName); } while (FindNextFileW(search, &data));
    FindClose(search);
    return result;
}

bool wait_for_leader(HANDLE leader, const std::set<std::wstring>& preceding)
{
    const DWORD leader_pid = GetProcessId(leader);
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    while (Clock::now() < deadline && WaitForSingleObject(leader, 0) == WAIT_TIMEOUT) {
        for (const auto& name : leader_pipes()) {
            if (preceding.contains(name)) continue;
            Handle pipe(CreateFileW((L"\\\\.\\pipe\\" + name).c_str(), GENERIC_READ | GENERIC_WRITE,
                0, nullptr, OPEN_EXISTING, 0, nullptr));
            ULONG server = 0;
            if (pipe && GetNamedPipeServerProcessId(pipe.value, &server) && server == leader_pid) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

Handle create_owned_pipe(const std::wstring& name, DWORD access, DWORD mode, bool first_instance = true)
{
    if (name.empty()) return {};
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) return {};
    Handle process_token(raw_token);
    DWORD size = 0;
    GetTokenInformation(process_token.value, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> user(size);
    if (!GetTokenInformation(process_token.value, TokenUser, user.data(), size, &size)) return {};
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &sid)) return {};
    const std::wstring descriptor = L"D:P(A;;GA;;;SY)(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR security = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(descriptor.c_str(), SDDL_REVISION_1, &security, nullptr)) return {};
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), security, FALSE};
    // One instance can stay with the chat reader. Each native byte stream
    // and the remaining private request slot still have exactly one user.
    const DWORD instances = (mode & PIPE_TYPE_MESSAGE) ? 2 : 1;
    const DWORD first     = first_instance ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0;
    Handle pipe(CreateNamedPipeW(name.c_str(), access | FILE_FLAG_OVERLAPPED | first,
        mode | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        instances, 65536, 65536, 0, &attributes));
    LocalFree(security);
    return pipe;
}

bool create_control_pipe(const std::wstring& name, bool parent_reads, Handle& parent, Handle& child)
{
    parent = create_owned_pipe(name, parent_reads ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND, PIPE_TYPE_BYTE);
    Pipe_operation connection;
    if (!parent || !connection.valid()) {
        return false;
    }
    connection.connect(parent.value);
    child.reset(CreateFileW(name.c_str(), parent_reads ? GENERIC_WRITE : GENERIC_READ,
        0, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!child || WaitForSingleObject(connection.event(), 5000) != WAIT_OBJECT_0) {
        return false;
    }
    const auto connected = connection.take();
    return connected && connected->error == ERROR_SUCCESS;
}

class Windows_wake_runtime final : public Wake_runtime
{
public:
    explicit Windows_wake_runtime(std::wstring name)
    :
        m_name(std::move(name))
    {
        server = listener(true);
    }

    Handle job, leader, tui, control, input, output, server;

    bool initialize_io()
    {
        if (!m_connect.valid() || !m_client_read.valid() || !m_client_write.valid() ||
            !m_control_read.valid() || !m_control_write.valid() || !m_reader_read.valid() || !m_reader_write.valid())
        {
            return false;
        }
        m_connect.connect(server.value);
        m_control_read.read(output.value, 16384);
        return true;
    }

    ~Windows_wake_runtime() override
    {
        m_connect.cancel();
        m_client_read.cancel();
        m_client_write.cancel();
        m_reader_read.cancel();
        m_reader_write.cancel();
        m_control_read.cancel();
        m_control_write.cancel();
        if (job) TerminateJobObject(job.value, 0);
        for (HANDLE process : {tui.value, control.value, leader.value}) {
            if (process != INVALID_HANDLE_VALUE) WaitForSingleObject(process, 5000);
        }
    }

    bool request_connected() const override
    {
        // After the complete request the only legal inbound signal is EOF.
        // Leave the actual disconnect and its cleanup to poll_client().
        return m_client_read.active() && WaitForSingleObject(m_client_read.event(), 0) == WAIT_TIMEOUT;
    }

    bool write_control(std::string_view bytes) override { return enqueue(bytes, false); }
    bool write_chat(std::string_view bytes) override { return enqueue(bytes, true); }

    void wait(std::optional<Clock::time_point> deadline) override
    {
        const auto include_deadline = [&](Clock::time_point value) {
            if (!deadline || value < *deadline) {
                deadline = value;
            }
        };
        if (m_connected) {
            include_deadline(m_client_deadline);
        }
        if (m_control_write.active()) {
            include_deadline(m_write_deadline);
        }
        std::vector<HANDLE> handles{tui.value, leader.value};
        if (!m_closed) {
            handles.push_back(control.value);
        }
        for (const auto* operation : {
            &m_connect, &m_client_read, &m_client_write, &m_reader_read, &m_control_read, &m_control_write})
        {
            if (operation->active()) {
                handles.push_back(operation->event());
            }
        }
        DWORD timeout = INFINITE;
        if (deadline) {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(*deadline - Clock::now()).count();
            timeout = (DWORD)std::clamp<long long>(remaining, 0, INFINITE - 1);
        }
        if (WaitForMultipleObjects((DWORD)handles.size(), handles.data(), FALSE, timeout) == WAIT_FAILED) {
            m_wait_failed = true;
        }
    }

    Wake_poll poll() override
    {
        Wake_poll result;
        if (m_wait_failed) {
            result.exit_code = 3;
            return result;
        }
        DWORD exit_code = 0;
        if (WaitForSingleObject(tui.value, 0) != WAIT_TIMEOUT) {
            GetExitCodeProcess(tui.value, &exit_code);
            result.exit_code = static_cast<int>(exit_code);
        }
        else if (WaitForSingleObject(leader.value, 0) != WAIT_TIMEOUT) result.exit_code = 3;
        if (result.exit_code) {
            return result;
        }

        bool progressed = false;
        if (const auto written = m_control_write.take()) {
            if (written->error != ERROR_SUCCESS || written->count != m_control_piece) {
                close_control(result);
            }
            else {
                progressed = true;
                m_control_written += written->count;
                if (m_control_written == m_control_queue.front().bytes.size()) {
                    m_control_queue.pop_front();
                    m_control_written = 0;
                }
                else if (m_reader && m_control_queue.front().committed) {
                    // This indication has no receipt. Drop redundant progress
                    // while a previous indication is still being written.
                    (void)m_reader_write.take();
                    if (!m_reader_write.active()) m_reader_write.write(m_reader.value, k_native_progress);
                }
                if (!m_control_queue.empty()) {
                    start_control_write();
                }
            }
        }
        if (m_reader_read.take()) {
            m_reader_write.cancel();
            m_reader.reset();
            result.reader_disconnected = true;
        }
        poll_client(result);
        if (m_control_write.active() && Clock::now() >= m_write_deadline) {
            close_control(result);
        }
        for (int read = 0; read < 8; ++read) {
            const auto completed = m_control_read.take();
            if (!completed) {
                break;
            }
            if (completed->error != ERROR_SUCCESS) {
                close_control(result);
                break;
            }
            for (DWORD i = 0; i < completed->count; ++i) {
                const auto ch = m_control_read.data()[i];
                if (ch == '\n') {
                    result.control_lines.push_back(std::move(m_pending_output));
                    m_pending_output.clear();
                }
                else {
                    m_pending_output += ch;
                }
            }
            m_control_read.read(output.value, 16384);
        }
        if (!m_closed && WaitForSingleObject(control.value, 0) != WAIT_TIMEOUT) {
            close_control(result);
        }
        // A waiting caller can see movement but cannot dispatch or cancel
        // the previous native line, even if its owner left before the receipt.
        if (m_request_state == Request_state::WAITING && !m_client_write.active()) {
            if (!m_control_write.active()) {
                result.request = std::exchange(m_request, {});
                m_request_state = Request_state::DISPATCHED;
            }
            else
            if (progressed) {
                m_client_write.write(server.value, k_native_progress);
                m_client_deadline = Clock::now() + k_client_wait;
            }
        }
        if (!m_connected && !m_connect.active()) {
            m_connect.connect(server.value);
        }
        return result;
    }

    void reply(std::string_view bytes, bool retain_reader) override
    {
        if (!m_connected || m_client_write.active()) {
            return;
        }
        m_retain_reader = retain_reader;
        m_reply_size    = bytes.size();
        m_client_write.write(server.value, bytes);
        // A completed write can still leave unread pipe bytes. The outstanding
        // read observes client closure; only that or expiry reclaims the pipe.
    }

private:
    enum class Request_state { READING, WAITING, DISPATCHED };

    struct Native_line
    {
        std::string bytes;
        bool committed;
    };

    Handle listener(bool first_instance) const
    {
        return create_owned_pipe(m_name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE,
            first_instance);
    }

    bool enqueue(std::string_view bytes, bool committed)
    {
        if (m_closed) return false;
        m_control_queue.push_back({std::string(bytes), committed});
        if (!m_control_write.active()) start_control_write();
        return true;
    }

    void start_control_write()
    {
        const auto piece = std::string_view(m_control_queue.front().bytes).substr(m_control_written, k_piece_bytes);
        m_control_piece = piece.size();
        m_control_write.write(input.value, piece);
        m_write_deadline = Clock::now() + k_native_wait;
    }

    void close_control(Wake_poll& result)
    {
        if (m_closed) {
            return;
        }
        m_control_read.cancel();
        m_control_write.cancel();
        m_control_queue.clear();
        m_control_written = 0;
        m_closed = result.control_closed = true;
    }

    void disconnect_client(Wake_poll& result)
    {
        if (m_request_state == Request_state::DISPATCHED && !m_reply_size && m_control_write.active() &&
            std::none_of(m_control_queue.begin(), m_control_queue.end(),
                [](const auto& line) { return line.committed; }))
        {
            close_control(result);
        }
        m_client_read.cancel();
        m_client_write.cancel();
        DisconnectNamedPipe(server.value);
        if (m_retain_reader) {
            result.reader_disconnected = true;
        }
        m_retain_reader = false;
        m_reply_size.reset();
        m_connected = false;
        m_request_state = Request_state::READING;
        m_request.clear();
        result.request_disconnected = true;
    }

    void watch_reader(Wake_poll& result)
    {
        auto next = listener(false);
        if (!next) {
            disconnect_client(result);
            return;
        }
        // The outstanding one-byte read now belongs to a lifetime watch.
        // Reissue it in stable storage before reusing the normal client slot.
        m_client_read.cancel();
        m_reader = std::move(server);
        server   = std::move(next);
        m_reader_read.read(m_reader.value, 1);
        m_retain_reader = false;
        m_reply_size.reset();
        m_connected = false;
        m_request_state = Request_state::READING;
    }

    void poll_client(Wake_poll& result)
    {
        if (const auto connected = m_connect.take()) {
            if (connected->error != ERROR_SUCCESS) {
                m_wait_failed = true;
                result.exit_code = 3;
                return;
            }
            m_connected = true;
            m_client_deadline = Clock::now() + k_client_wait;
            m_client_read.read(server.value, k_piece_bytes);
        }
        if (!m_connected) {
            return;
        }
        if (Clock::now() >= m_client_deadline) {
            disconnect_client(result);
            return;
        }
        if (const auto received = m_client_read.take()) {
            const bool more = received->error == ERROR_MORE_DATA;
            if ((received->error != ERROR_SUCCESS && !more) || m_request_state != Request_state::READING) {
                disconnect_client(result);
                return;
            }
            m_request.append(m_client_read.received(*received));
            m_client_deadline = Clock::now() + k_client_wait;
            if (more) {
                m_client_read.read(server.value, k_piece_bytes);
            }
            else {
                m_request_state = Request_state::WAITING;
                m_client_read.read(server.value, 1);
            }
        }
        if (const auto written = m_client_write.take()) {
            if (written->error != ERROR_SUCCESS || written->count != m_reply_size.value_or(k_native_progress.size())) {
                disconnect_client(result);
            }
            else
            if (m_retain_reader) {
                watch_reader(result);
            }
        }
    }

    std::wstring m_name;
    Handle m_reader;
    Pipe_operation m_connect, m_client_read, m_client_write, m_reader_read, m_reader_write;
    Pipe_operation m_control_read, m_control_write;
    bool m_connected = false;
    Request_state m_request_state = Request_state::READING;
    bool m_retain_reader = false;
    bool m_closed = false;
    bool m_wait_failed = false;
    std::optional<std::size_t> m_reply_size;
    std::size_t m_control_written = 0;
    std::size_t m_control_piece = 0;
    std::string m_request;
    std::string m_pending_output;
    std::deque<Native_line> m_control_queue;
    Clock::time_point m_client_deadline;
    Clock::time_point m_write_deadline;
};
} // namespace

struct Chat_reader_endpoint
{
    Handle pipe;
    Pipe_operation progress;

    bool drain_progress()
    {
        bool moved = false;
        if (!progress.active()) progress.read(pipe.value, k_native_progress.size());
        while (const auto read = progress.take()) {
            if (read->error != ERROR_SUCCESS || progress.received(*read) != k_native_progress) break;
            moved = true;
            progress.read(pipe.value, k_native_progress.size());
        }
        return moved;
    }
};

std::unique_ptr<Wake_runtime> start_wake_runtime(const std::string& token, const std::vector<std::string>& native_argv)
{
    if (native_argv.empty() || pipe_name(token).empty()) return {};
    auto runtime = std::make_unique<Windows_wake_runtime>(pipe_name(token));
    runtime->job.reset(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!runtime->server || !runtime->job || !SetInformationJobObject(runtime->job.value,
        JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return {};
    Handle null(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, 0, nullptr));
    if (!null) return {};
    const auto endpoint = utf8((std::filesystem::temp_directory_path() / ("logonomic-grok-" + token + ".sock")).wstring());
    const auto preceding = leader_pipes();
    // The attachability probe is a short connection. Native last-client exit
    // must not race the real clients; the job, rather than client count, owns
    // this private leader's lifetime, including supervisor crash cleanup.
    runtime->leader = spawn({native_argv[0], "agent", "--leader-socket", endpoint, "leader",
        "--no-exit-on-disconnect", "--relay-on-demand", "--no-auto-update"},
        runtime->job.value, {null.value, null.value, null.value}, false);
    if (!runtime->leader || !wait_for_leader(runtime->leader.value, preceding)) return {};
    Handle control_input, control_output;
    if (!create_control_pipe(pipe_name(token) + L".Input", false, runtime->input, control_input) ||
        !create_control_pipe(pipe_name(token) + L".Output", true, runtime->output, control_output))
    {
        return {};
    }
    runtime->control = spawn({native_argv[0], "agent", "--leader", "--leader-socket", endpoint, "stdio"},
        runtime->job.value, {control_input.value, control_output.value, null.value}, false);
    if (!runtime->control) return {};
    auto tui = native_argv;
    tui.insert(tui.begin() + 1, {"--leader", "--leader-socket", endpoint});
    runtime->tui = spawn(tui, runtime->job.value,
        {GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE)}, true);
    if (!runtime->tui) return {};
    if (!runtime->initialize_io()) return {};
    return runtime;
}

Wake_channel_result exchange_wake_request(std::string_view token, std::string_view request,
    const std::function<bool(int)>& wait_for_cancel, const Wake_dispatch& dispatch, Chat_reader_handle* reader,
    Chat_reader_endpoint* progress)
{
    Wake_channel_result result;
    const auto name = pipe_name(token);
    if (name.empty()) return result;
    Handle pipe;
    if (progress) (void)progress->drain_progress();
    auto deadline = Clock::now() + k_request_wait;
    const auto waiting = [&] {
        if (wait_for_cancel(0)) return false;
        if (progress && progress->drain_progress()) deadline = Clock::now() + k_request_wait;
        return Clock::now() < deadline;
    };
    while (waiting()) {
        pipe.reset(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
        if (pipe) break;
        if (GetLastError() != ERROR_PIPE_BUSY) return result;
        wait_for_cancel(10);
    }
    if (!pipe || wait_for_cancel(0)) return result;
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(pipe.value, &mode, nullptr, nullptr)) return result;
    Pipe_operation operation;
    if (!operation.valid()) return result;
    std::optional<io_result_t> written;
    const auto write = [&] {
        operation.write(pipe.value, request);
        written = operation.take();
        result.request_written = !written || written->count > 0;
        return result.request_written;
    };
    if (!(dispatch ? dispatch(write) : write())) return result;
    while (!written && waiting()) {
        written = operation.take();
        if (!written) wait_for_cancel(10);
    }
    if (!written || written->error != ERROR_SUCCESS || written->count != request.size()) return result;
    std::string response;
    deadline = Clock::now() + k_request_wait;
    operation.read(pipe.value, k_piece_bytes);
    while (waiting()) {
        const auto read = operation.take();
        if (!read) {
            wait_for_cancel(10);
            continue;
        }
        if (read->error != ERROR_SUCCESS && read->error != ERROR_MORE_DATA) return result;
        response.append(private_reply_data(operation.received(*read), response.empty()));
        if (read->error == ERROR_SUCCESS && !response.empty()) {
            if (reader) {
                auto endpoint = std::make_shared<Chat_reader_endpoint>();
                if (!endpoint->progress.valid()) return result;
                endpoint->pipe = std::move(pipe);
                *reader = std::move(endpoint);
            }
            result.response = std::move(response);
            return result;
        }
        deadline = Clock::now() + k_request_wait;
        operation.read(pipe.value, k_piece_bytes);
    }
    return result;
}

int run_standalone_native(const std::vector<std::string>& native_argv)
{
    if (native_argv.empty()) return 3;
    auto argv = native_argv;
    argv.insert(argv.begin() + 1, "--no-leader");
    auto child = spawn(argv, nullptr,
        {GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE)}, true);
    if (!child) return 3;
    if (WaitForSingleObject(child.value, INFINITE) != WAIT_OBJECT_0) return 3;
    DWORD exit_code = 3;
    GetExitCodeProcess(child.value, &exit_code);
    return static_cast<int>(exit_code);
}

std::string session_bridge_path()
{
    std::wstring executable(32768, L'\0');
    const DWORD count = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!count || count >= executable.size()) return {};
    executable.resize(count);
    return utf8((std::filesystem::path(executable).parent_path().parent_path() /
        "helpers" / "grok_session_bridge.exe").wstring());
}
} // namespace grok
#endif
