#include "grok_wake_transport.h"

#if defined(__linux__) || defined(__APPLE__)

#include "grok_wake_termination.h"

#include <fcntl.h>
#include <poll.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#else
#include <sys/prctl.h>
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace grok {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// How long the other side of a connection may leave it standing still. A
// message may be of any length, and each piece that moves shows that it is there.
constexpr auto k_client_wait = std::chrono::seconds(6);
constexpr auto k_write_wait  = std::chrono::milliseconds(250);

class Descriptor
{
public:
    explicit Descriptor(int value = -1) : m_value(value) {}
    ~Descriptor() { reset(); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const { return m_value; }
    int release() { return std::exchange(m_value, -1); }
    void reset(int value = -1)
    {
        if (m_value >= 0) ::close(m_value);
        m_value = value;
    }

private:
    int m_value;
};

bool valid_token(std::string_view token)
{
    return token.size() == 32 && std::all_of(token.begin(), token.end(), [](char value) {
        return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
    });
}

std::string runtime_directory(std::string_view token)
{
    return "/tmp/logonomic-grok-" + std::to_string(::geteuid()) + "-" + std::string(token);
}

sockaddr_un socket_address(const std::string& path)
{
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
#if defined(__APPLE__)
    address.sun_len = sizeof(address);
#endif
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    return address;
}

bool same_user(int descriptor)
{
#if defined(__APPLE__)
    uid_t user = 0;
    gid_t group = 0;
    return ::getpeereid(descriptor, &user, &group) == 0 && user == ::geteuid();
#else
    ucred credentials{};
    socklen_t size = sizeof(credentials);
    return ::getsockopt(descriptor, SOL_SOCKET, SO_PEERCRED, &credentials, &size) == 0 &&
        size == sizeof(credentials) && credentials.uid == ::geteuid();
#endif
}

bool configure_socket(int descriptor, bool nonblocking)
{
    if (::fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0) {
        return false;
    }
#if defined(__APPLE__)
    const int enabled = 1;
    if (::setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0) {
        return false;
    }
#endif
    if (nonblocking) {
        const int flags = ::fcntl(descriptor, F_GETFL);
        if (flags < 0 || ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) != 0) {
            return false;
        }
    }
    return true;
}

int open_socket()
{
#if defined(__APPLE__)
    const int descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (descriptor >= 0 && !configure_socket(descriptor, true)) {
        ::close(descriptor);
        return -1;
    }
    return descriptor;
#else
    return ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#endif
}

int accept_socket(int listener)
{
#if defined(__APPLE__)
    const int descriptor = ::accept(listener, nullptr, nullptr);
    if (descriptor >= 0 && !configure_socket(descriptor, true)) {
        ::close(descriptor);
        return -1;
    }
    return descriptor;
#else
    return ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
#endif
}

ssize_t send_socket(int descriptor, const char* bytes, std::size_t size)
{
#if defined(__APPLE__)
    return ::send(descriptor, bytes, size, 0);
#else
    return ::send(descriptor, bytes, size, MSG_NOSIGNAL);
#endif
}

bool private_path(const std::string& path, bool directory)
{
    struct stat status{};
    return ::lstat(path.c_str(), &status) == 0 && status.st_uid == ::geteuid() &&
        (directory ? S_ISDIR(status.st_mode) : S_ISSOCK(status.st_mode)) &&
        (status.st_mode & 0777) == (directory ? 0700 : 0600);
}

pid_t spawn_native(const std::vector<std::string>& arguments, int input, int output, int error)
{
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);
#if defined(__linux__)
    const pid_t parent = ::getpid();
#endif
    const pid_t child = ::fork();
    if (child != 0) return child;

    // The original terminal's PTY owner retains cleanup authority. Linux also
    // ends each direct child when this bridge dies; Darwin's retained PTY session
    // owns its original groups, including ordinary foreground/background jobs.
#if defined(__linux__)
    if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent) ::_exit(126);
#endif
    if ((input >= 0 && ::dup2(input, STDIN_FILENO) < 0) ||
        (output >= 0 && ::dup2(output, STDOUT_FILENO) < 0) ||
        (error >= 0 && ::dup2(error, STDERR_FILENO) < 0))
    {
        ::_exit(126);
    }
    ::execv(argv.front(), argv.data());
    ::_exit(127);
}

std::optional<int> collect_exit(pid_t& child)
{
    if (child <= 0) return std::nullopt;
    int status = 0;
    const pid_t result = ::waitpid(child, &status, WNOHANG);
    if (result != child) return std::nullopt;
    child = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

bool write_bounded(int descriptor, std::string_view bytes, int waiting_client = -1, int reader = -1)
{
    std::size_t offset = 0;
    auto deadline = Clock::now() + k_write_wait;
    while (offset < bytes.size() && Clock::now() < deadline && !Wake_termination::requested()) {
        const ssize_t count = send_socket(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count > 0) {
            offset += static_cast<std::size_t>(count);
            deadline = Clock::now() + k_write_wait;
            if (offset < bytes.size()) {
                // The reader can be waiting in the listen queue after the
                // caller leaves. Neither nonblocking hint owns the write.
                for (const int peer : {waiting_client, reader}) {
                    if (peer >= 0) (void)send_socket(peer, k_native_progress.data(), k_native_progress.size());
                }
            }
        }
        else
        if (count < 0 && errno == EINTR) {
            continue;
        }
        else
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pending{descriptor, POLLOUT, 0};
            (void)::poll(&pending, 1, 10);
        }
        else {
            return false;
        }
    }
    return offset == bytes.size();
}

class Posix_wake_runtime final : public Wake_runtime
{
public:
    explicit Posix_wake_runtime(std::string directory)

    :
        m_directory(std::move(directory))
    {}

    ~Posix_wake_runtime() override
    {
        for (const pid_t child : {m_tui, m_control, m_leader}) {
            if (child > 0) (void)::kill(child, SIGKILL);
        }
        const auto deadline = Clock::now() + std::chrono::milliseconds(500);
        while ((m_tui > 0 || m_control > 0 || m_leader > 0) && Clock::now() < deadline) {
            (void)collect_exit(m_tui);
            (void)collect_exit(m_control);
            (void)collect_exit(m_leader);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // No recursive deletion: only this runtime's two endpoints and native
        // leader lock can exist here. The outer PTY owner settles descendants.
        for (const auto* name : {"/control.sock", "/leader.sock", "/leader.lock"}) {
            (void)::unlink((m_directory + name).c_str());
        }
        (void)::rmdir(m_directory.c_str());
    }

    bool start(const std::vector<std::string>& native_argv)
    {
        if (Wake_termination::requested()) {
            return false;
        }
        m_listener.reset(open_socket());
        const std::string channel_path = m_directory + "/control.sock";
        const auto address = socket_address(channel_path);
        if (m_listener.get() < 0 ||
            ::bind(m_listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
            ::chmod(channel_path.c_str(), 0600) != 0 || ::listen(m_listener.get(), 4) != 0)
        {
            return false;
        }
        Descriptor null_stream(::open("/dev/null", O_RDWR | O_CLOEXEC));
        if (null_stream.get() < 0) return false;
        const std::string leader_path = m_directory + "/leader.sock";
        m_leader = spawn_native(
            {native_argv.front(), "agent", "--leader-socket", leader_path,
                "leader", "--relay-on-demand", "--no-auto-update"},
            null_stream.get(), null_stream.get(), null_stream.get());
        if (m_leader < 0) return false;
        m_native_admitted = true;

        const auto deadline = Clock::now() + std::chrono::seconds(10);
        while (true) {
            if (Wake_termination::requested()) {
                return false;
            }
            if (collect_exit(m_leader).has_value()) return false;
            struct stat endpoint{};
            if (::lstat(leader_path.c_str(), &endpoint) == 0 &&
                S_ISSOCK(endpoint.st_mode) && endpoint.st_uid == ::geteuid()) break;
            if (Clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        int endpoints[2];
#if defined(__APPLE__)
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, endpoints) != 0) return false;
#else
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, endpoints) != 0) return false;
#endif
        m_control_channel.reset(endpoints[0]);
        Descriptor native_channel(endpoints[1]);
        if (!configure_socket(m_control_channel.get(), true) ||
            !configure_socket(native_channel.get(), false))
        {
            return false;
        }
        if (Wake_termination::requested()) {
            return false;
        }
        m_control = spawn_native(
            {native_argv.front(), "agent", "--leader", "--leader-socket", leader_path, "stdio"},
            native_channel.get(), native_channel.get(), null_stream.get());
        if (m_control < 0) return false;
        if (Wake_termination::requested()) {
            return false;
        }
        std::vector<std::string> tui{native_argv.front(), "--leader", "--leader-socket", leader_path};
        tui.insert(tui.end(), native_argv.begin() + 1, native_argv.end());
        m_tui = spawn_native(tui, -1, -1, -1);
        return m_tui > 0;
    }

    bool native_admitted() const { return m_native_admitted; }
    void fail_start() { m_start_failed = true; }

    bool request_connected() const override
    {
        // A complete request may have been queued together with EOF.
        // Leave the socket intact for the usual disconnect handling.
        char byte;
        ssize_t count;
        do {
            count = ::recv(m_client.get(), &byte, 1, MSG_PEEK);
        } while (count < 0 && errno == EINTR);
        return count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
    }

    bool write_control(std::string_view bytes) override { return write_native(bytes, -1); }
    bool write_chat(std::string_view bytes) override { return write_native(bytes, m_reader.get()); }

    void wait(std::optional<Clock::time_point>) override
    {
        // Wake on either input. A partial private request can fill a small
        // local socket thousands of times before the native peer sees it.
        // Only watch the listener while the request slot is free.
        pollfd inputs[] = {
            {m_control_channel.get(), POLLIN, 0},
            {m_client.get() >= 0 ? m_client.get() : m_listener.get(), POLLIN, 0}
        };
        (void)::poll(inputs, std::size(inputs), 10);
    }

    Wake_poll poll() override
    {
        Wake_poll result;
        if (m_start_failed) {
            result.exit_code = 125;
            return result;
        }
        if (const auto exit = collect_exit(m_tui)) result.exit_code = *exit;
        if (collect_exit(m_leader).has_value()) result.exit_code = 125;
        if (result.exit_code.has_value()) return result;
        if (collect_exit(m_control).has_value()) m_control_channel.reset();

        result.reader_disconnected = std::exchange(m_reader_failed, false);
        if (m_reader.get() >= 0) {
            // This connection carries no further requests. EOF is definitive
            // even between pages, when there is no event request in flight.
            char byte;
            const auto count = ::recv(m_reader.get(), &byte, 1, 0);
            if (count >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                m_reader.reset();
                result.reader_disconnected = true;
            }
        }
        read_control(result);
        if (m_client.get() < 0) {
            const int client = accept_socket(m_listener.get());
            if (client >= 0) {
                m_client.reset(client);
                m_client_deadline = Clock::now() + k_client_wait;
                if (!same_user(client)) disconnect_request(result);
            }
        }
        read_request(result);
        return result;
    }

    void reply(std::string_view bytes, bool retain_reader) override
    {
        if (m_client.get() >= 0) {
            std::string response(bytes);
            if (response.empty() || response.back() != '\n') response += '\n';
            const bool delivered = write_bounded(m_client.get(), response);
            if (retain_reader) {
                if (delivered) {
                    m_reader.reset(m_client.release());
                }
                else {
                    m_reader_failed = true;
                }
            }
        }
        m_client.reset();
        m_request.clear();
        m_request_delivered = false;
    }

private:
    bool write_native(std::string_view bytes, int reader)
    {
        if (m_start_failed || m_control_channel.get() < 0) return false;
        const bool written = write_bounded(m_control_channel.get(), bytes,
            m_request_delivered ? m_client.get() : -1, reader);
        if (!written) m_control_channel.reset();
        return written;
    }

    void read_control(Wake_poll& result)
    {
        std::array<char, 4096> buffer{};
        std::size_t read_bytes = 0;
        while (m_control_channel.get() >= 0 && read_bytes < 128 * 1024) {
            const ssize_t count = ::recv(m_control_channel.get(), buffer.data(), buffer.size(), 0);
            if (count > 0) {
                read_bytes += static_cast<std::size_t>(count);
                std::string_view incoming(buffer.data(), static_cast<std::size_t>(count));
                while (!incoming.empty()) {
                    const auto newline = incoming.find('\n');
                    m_control_buffer.append(incoming.substr(0, newline));
                    if (newline == std::string_view::npos) break;
                    result.control_lines.push_back(std::move(m_control_buffer));
                    m_control_buffer.clear();
                    incoming.remove_prefix(newline + 1);
                }
            }
            else
            if (count < 0 && errno == EINTR) {
                continue;
            }
            else {
                if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) m_control_channel.reset();
                break;
            }
        }
        result.control_closed = m_control_channel.get() < 0;
    }

    void disconnect_request(Wake_poll& result)
    {
        m_client.reset();
        m_request.clear();
        m_request_delivered = false;
        result.request_disconnected = true;
    }

    void read_request(Wake_poll& result)
    {
        if (m_client.get() < 0) return;
        // Once the request has arrived, its protocol owns the reply deadline.
        if (!m_request_delivered && Clock::now() >= m_client_deadline) {
            disconnect_request(result);
            return;
        }
        std::array<char, 4096> buffer{};
        while (m_client.get() >= 0) {
            const ssize_t count = ::recv(m_client.get(), buffer.data(), buffer.size(), 0);
            if (count > 0) {
                if (m_request_delivered) {
                    disconnect_request(result);
                    return;
                }
                const auto known = m_request.size();
                m_request.append(buffer.data(), static_cast<std::size_t>(count));
                m_client_deadline = Clock::now() + k_client_wait;
                const auto newline = m_request.find('\n', known);
                if (newline != std::string::npos) {
                    if (newline + 1 != m_request.size()) {
                        disconnect_request(result);
                        return;
                    }
                    result.request = m_request.substr(0, newline);
                    m_request_delivered = true;
                    return;
                }
            }
            else
            if (count < 0 && errno == EINTR) {
                continue;
            }
            else {
                if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) disconnect_request(result);
                return;
            }
        }
    }

    std::string m_directory;
    Descriptor m_listener;
    Descriptor m_control_channel;
    Descriptor m_client;
    Descriptor m_reader;
    bool m_reader_failed = false;
    pid_t m_leader = -1;
    pid_t m_control = -1;
    pid_t m_tui = -1;
    bool m_native_admitted = false;
    bool m_start_failed = false;
    std::string m_control_buffer;
    std::string m_request;
    bool m_request_delivered = false;
    Clock::time_point m_client_deadline;
};

} // namespace

struct Chat_reader_endpoint
{
    Descriptor socket;

    bool drain_progress() const
    {
        std::array<char, 4096> buffer;
        bool moved = false;
        for (;;) {
            const auto count = ::recv(socket.get(), buffer.data(), buffer.size(), 0);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return moved;
            const std::string_view data(buffer.data(), static_cast<std::size_t>(count));
            if (!private_reply_data(data, true).empty()) return moved;
            moved = true;
        }
    }
};

std::unique_ptr<Wake_runtime> start_wake_runtime(
    const std::string& token, const std::vector<std::string>& native_argv)
{
    if (!valid_token(token) || native_argv.empty() || native_argv.front().empty() ||
        native_argv.front().front() != '/') return {};
    const auto directory = runtime_directory(token);
    if (::mkdir(directory.c_str(), 0700) != 0) return {};
    auto runtime = std::make_unique<Posix_wake_runtime>(directory);
    if (!runtime->start(native_argv)) {
        if (!runtime->native_admitted()) return {};
        // The original terminal owner must settle all admitted descendants
        // before another native execution can start. An exec fallback here
        // would keep that owner's root alive and postpone its settlement.
        if (!Wake_termination::requested()) {
            std::fputs("Grok's isolated session could not start; closing its admitted native processes.\n", stderr);
        }
        runtime->fail_start();
    }
    return runtime;
}

int run_standalone_native(const std::vector<std::string>& native_argv)
{
    if (native_argv.empty()) return 127;
    std::vector<std::string> arguments{native_argv.front(), "--no-leader"};
    arguments.insert(arguments.end(), native_argv.begin() + 1, native_argv.end());
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (auto& argument : arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);
    ::execv(argv.front(), argv.data());
    return 127;
}

Wake_channel_result exchange_wake_request(
    std::string_view token, std::string_view request,
    const std::function<bool(int)>& wait_for_cancel, const Wake_dispatch& dispatch, Chat_reader_handle* reader,
    Chat_reader_endpoint* progress)
{
    Wake_channel_result result;
    if (!valid_token(token) || wait_for_cancel(0)) return result;
    const auto directory = runtime_directory(token);
    const auto path = directory + "/control.sock";
    if (!private_path(directory, true) || !private_path(path, false)) return result;
    if (progress) (void)progress->drain_progress();
    auto deadline = Clock::now() + k_client_wait;
    const auto waiting = [&] {
        if (wait_for_cancel(0)) return false;
        if (progress && progress->drain_progress()) deadline = Clock::now() + k_client_wait;
        return Clock::now() < deadline;
    };
    Descriptor channel;
    const auto address = socket_address(path);
    for (;;) {
        channel.reset(open_socket());
        if (channel.get() < 0) return result;
        if (::connect(channel.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) break;
        // A full local listen queue can outlast the caller of a committed
        // line. No request bytes have been sent while waiting for a slot.
        if (!progress || (errno != EAGAIN && errno != EWOULDBLOCK) ||
            wait_for_cancel(10) || !waiting()) return result;
    }
    if (!same_user(channel.get())) return result;

    std::string message(request);
    if (message.empty() || message.back() != '\n') message += '\n';
    std::size_t offset = 0;
    std::string response;
    std::array<char, 65536> buffer{};
    while (waiting()) {
        if (offset < message.size()) {
            ssize_t count = 0;
            const auto write = [&] {
                count = send_socket(channel.get(), message.data() + offset, message.size() - offset);
                if (count > 0) result.request_written = true;
                return count > 0;
            };
            if (!offset && dispatch) {
                if (!dispatch(write)) return result;
            }
            else (void)write();
            if (count > 0) {
                offset += static_cast<std::size_t>(count);
                deadline = Clock::now() + k_client_wait;
                continue;
            }
            else
            if (count < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                return result;
            }
        }
        else {
            const ssize_t count = ::recv(channel.get(), buffer.data(), buffer.size(), 0);
            if (count > 0) {
                const auto known = response.size();
                response.append(private_reply_data({buffer.data(), static_cast<std::size_t>(count)}, known == 0));
                deadline = Clock::now() + k_client_wait;
                const auto newline = response.find('\n', known);
                if (newline != std::string::npos) {
                    if (newline + 1 == response.size()) {
                        result.response = response.substr(0, newline);
                        if (reader) {
                            *reader = std::make_shared<Chat_reader_endpoint>();
                            (*reader)->socket.reset(channel.release());
                        }
                    }
                    return result;
                }
                continue;
            }
            else
            if (count == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                return result;
            }
        }
        // Let the socket wake us as soon as its peer makes room or replies.
        // The loop still checks cancellation and the idle deadline every turn.
        pollfd pending{channel.get(), 0, 0};
        pending.events = offset < message.size() ? POLLOUT : POLLIN;
        (void)::poll(&pending, 1, 10);
    }
    return result;
}

std::string session_bridge_path()
{
    std::error_code error;
#if defined(__APPLE__)
    std::uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    std::vector<char> path(size);
    if (size == 0 || _NSGetExecutablePath(path.data(), &size) != 0) {
        return {};
    }
    const auto executable = fs::canonical(path.data(), error);
#else
    const auto executable = fs::read_symlink("/proc/self/exe", error);
#endif
    if (error) return {};
    return (executable.parent_path().parent_path() / "helpers" / "grok_session_bridge").string();
}

} // namespace grok

#endif
