#pragma once

#include "grok_json.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace grok {

// Grok's leader protocol closes the connection on a larger JSON frame.
inline constexpr std::size_t k_grok_message_bytes = 64 * 1024 * 1024;
inline constexpr std::size_t k_event_page_frames  = 64;

// Runs on the original session bridge's native event loop. There is one native
// ACP connection and one finite private request at a time; event reads never
// issue a native acquisition. The adapter multiplexes host observes locally.
class Chat_native
{
public:
    struct Reply
    {
        Json value;
        bool retain_reader = false;
    };

    explicit Chat_native(std::string token);
    void request(const Json& request);
    void receive(const Json& frame);
    void abandon();
    void close(std::string reason);
    void tick();
    bool has_mutation_write() const;
    std::string take_write();
    std::optional<Reply> take_reply();
    bool pending() const;

private:
    using Clock = std::chrono::steady_clock;
    struct Stream
    {
        std::string session;
        std::string title;
        bool live = true;
        bool input_available = true;
        std::map<std::string, std::pair<std::string, Json>> receipts;
    };
    struct Pending
    {
        std::string operation;
        Json payload;
        std::string native_id;
        std::string session;
        std::string title;
        std::string prompt_id;
        bool input_available = true;
        bool dispatched = false;
        Clock::time_point deadline;
        bool first_reader = false;
    };
    struct Event
    {
        std::uint64_t sequence;
        Json value;
        std::size_t bytes;
    };

    void finish(Json result);
    void fail(std::string reason);
    void query(std::string method, Json params);
    void publish(const Json& event);
    void events();
    void mutation(Json result);
    void receive_response(const Json& response);
    void receive_event(const Json& event);
    void retire(const std::string& session);

    std::string m_token;
    std::string m_consumer;
    std::string m_instance;
    std::string m_reason;
    std::string m_write;
    std::optional<Reply> m_reply;
    std::optional<Pending> m_pending;
    std::map<std::string, Stream> m_streams;
    std::map<std::string, Json> m_requests;
    std::map<std::pair<std::string, std::string>, std::pair<std::string, std::string>> m_interactions;
    std::map<std::string, std::string> m_claims;
    std::deque<Event> m_events;
    std::uint64_t m_sequence = 0;
    std::uint64_t m_acknowledged = 0;
    std::uint64_t m_next_request = 0;
    std::size_t m_receipts = 0;
    bool m_image_input = false;
    bool m_file_input = false;
    Json m_catalog = Json::array();
    std::string m_catalog_id;
};

} // namespace grok
