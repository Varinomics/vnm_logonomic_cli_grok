#pragma once

#include <logonomic_cli_addon/adapter_runtime.h>
#include <chrono>
#include <memory>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace grok {

// One private runtime belongs to one original terminal launch. Its native ACP
// client stays connected for that lifetime; a notification never starts or
// reconnects a provider process.
struct Wake_poll
{
    std::vector<std::string> control_lines;
    std::optional<std::string> request;
    bool control_closed = false;
    bool request_disconnected = false;
    bool reader_disconnected = false;
    std::optional<int> exit_code;
};

class Wake_runtime
{
public:
    virtual ~Wake_runtime() = default;
    virtual bool write_control(std::string_view bytes) = 0;
    // Check for a departed caller immediately before committing a mutation.
    // Once handed to write_chat, the complete line belongs to the bridge.
    virtual bool request_connected() const = 0;
    virtual bool write_chat(std::string_view bytes) = 0;
    virtual Wake_poll poll() = 0;
    virtual void wait(std::optional<std::chrono::steady_clock::time_point> deadline) = 0;
    virtual void reply(std::string_view bytes, bool retain_reader = false) = 0;
};

std::unique_ptr<Wake_runtime> start_wake_runtime(
    const std::string& token, const std::vector<std::string>& native_argv);
int run_standalone_native(const std::vector<std::string>& native_argv);

struct Wake_channel_result
{
    std::optional<std::string> response;
    bool request_written = false;
};

// While a native line drains, the paired bridge may send an empty record
// before the private reply. It signals completed I/O only. Discard it as it
// arrives, including when several records and the JSON share a socket read.
inline constexpr std::string_view k_native_progress = "\n";

inline std::string_view private_reply_data(std::string_view piece, bool at_start)
{
    while (at_start && piece.starts_with(k_native_progress)) {
        piece.remove_prefix(k_native_progress.size());
    }
    return piece;
}

// Keep the first successful list/open connection until the reader exits.
// Later requests, including view closure, have independent short lifetimes.
// A serialized chat exchange may borrow the admitted endpoint for fresh
// evidence of native movement, even before a request slot is available.
struct Chat_reader_endpoint;
using Chat_reader_handle = std::shared_ptr<Chat_reader_endpoint>;

// Used by the shared chat channel to fence only the first nonblocking write
// against subscription retirement. The remaining exchange keeps its receipt.
using Wake_dispatch = std::function<bool(const std::function<bool()>&)>;

Wake_channel_result exchange_wake_request(
    std::string_view token, std::string_view request,
    const std::function<bool(int)>& wait_for_cancel,
    const Wake_dispatch& dispatch = {},
    Chat_reader_handle* reader = nullptr,
    Chat_reader_endpoint* progress = nullptr);

inline Wake_channel_result exchange_wake_request(std::string_view token, std::string_view request,
    logonomic::cli_addon::Invocation_context& context)
{
    return exchange_wake_request(token, request, [&](int delay) {
        return delay ? context.wait_for_cancel(delay) : context.cancel_requested();
    });
}

// Resolves the indexed helper alongside the currently executing adapter. The
// host retains that package generation for the prepared terminal's lifetime.
std::string session_bridge_path();

} // namespace grok
