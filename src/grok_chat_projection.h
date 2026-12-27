#pragma once

#include "grok_json.h"

#include <logonomic_cli_addon/session_chat_channel.h>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace grok {

struct Chat_request
{
    std::string session;
    std::string method;
    std::string tool_call;
    Json native_id;
    Json parameters;
    logonomic::cli_addon::Session_chat_pending_request request;
};

std::vector<logonomic::cli_addon::Session_chat_feature> chat_features(bool image_input = false, bool file_input = false);
std::optional<Chat_request> chat_request(const Json& frame);
std::optional<std::pair<std::string, std::string>> chat_resolved(const Json& frame);
std::optional<Json> chat_answer(const Chat_request& request, bool cancelled, const Json& answer);

// Only native frames populate records and request authority. No transcript
// path, file polling, terminal bytes or optimistic submitted text enters here.
class Chat_projection
{
public:
    Chat_projection(std::string session, std::shared_ptr<logonomic::cli_addon::Session_chat_channel> channel);
    void event(const Json& frame);
    void close(std::string reason);

private:
    void update(const Json& params);
    void content(const Json& content, std::string id, std::string message,
        std::string turn, std::string role, bool reasoning, bool append);
    void tool(const Json& update, const std::string& turn);
    void completed(const std::string& turn, const std::string& reason, const Json& detail);
    void publish();
    void changed(const logonomic::cli_addon::Session_chat_record& record);
    void data(logonomic::cli_addon::Session_chat_record& record, Json value);
    logonomic::cli_addon::Session_chat_record& record(const std::string& id);
    std::optional<logonomic::cli_addon::Session_chat_resource> resource(std::string bytes, std::string mime);

    std::string m_session;
    std::shared_ptr<logonomic::cli_addon::Session_chat_channel> m_channel;
    std::vector<logonomic::cli_addon::Session_chat_record> m_records;
    std::vector<logonomic::cli_addon::Session_chat_change> m_changes; // Not yet told to the channel.
    std::map<std::string, std::size_t> m_positions;
    std::map<std::string, Chat_request> m_requests;
    std::map<std::string, Json> m_tools;
    std::map<std::string, logonomic::cli_addon::Session_chat_resource> m_resources;
    std::set<std::string> m_events;
    std::string m_chunk;
    std::string m_chunk_group;
    std::string m_turn;
};

} // namespace grok
