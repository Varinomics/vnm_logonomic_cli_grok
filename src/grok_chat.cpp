#include "grok_chat.h"
#include "grok_chat_native.h"
#include "grok_chat_projection.h"
#include "grok_wake_transport.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/session_contracts.h>
#include <logonomic_cli_addon/sha256.h>

#include <QByteArray>
#include <QString>
#include <QUrl>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace grok {
namespace addon = logonomic::cli_addon;
namespace j = addon::json;
namespace {

using Clock = std::chrono::steady_clock;
using Cancel = std::function<bool(int)>;

bool lock(std::unique_lock<std::timed_mutex>& guard, const Cancel& cancelled)
{
    const auto deadline = Clock::now() + std::chrono::seconds(6);
    while (!cancelled(0) && Clock::now() < deadline) {
        if (guard.try_lock_for(std::chrono::milliseconds(10))) return true;
    }
    return false;
}

Cancel cancellation(addon::Invocation_context& context)
{
    return [&context](int delay) { return delay ? context.wait_for_cancel(delay) : context.cancel_requested(); };
}

std::optional<std::string> binding(const addon::Session_chat_target& target)
{
    const auto token = j::text(target.binding, "token");
    if (!target.binding.is_object() || target.binding.as_object().size() != 2 ||
        j::text(target.binding, "transport") != "grok-private-leader-v1" || token.size() != 32 ||
        token.find_first_not_of("0123456789abcdef") != std::string::npos || target.launcher_argv.size() < 4 ||
        target.launcher_argv[1] != "--serve" || target.launcher_argv[2] != token) return {};
    std::error_code error;
    if (!std::filesystem::equivalent(addon::path_from_utf8(target.launcher_argv.front()),
            addon::path_from_utf8(session_bridge_path()), error) || error) return {};
    return token;
}

addon::Session_chat_mutation_result unavailable(std::string reason)
{
    return {addon::Session_chat_disposition::UNAVAILABLE, std::move(reason)};
}

struct Exchange
{
    std::optional<Json> value;
    bool written = false;
    Chat_reader_handle reader;
};

struct Stream
{
    std::string identity;
    addon::Session_chat_open_result result;
    std::shared_ptr<addon::Session_chat_channel> channel;
    std::unique_ptr<Chat_projection> projection;
};

class Connection : public std::enable_shared_from_this<Connection>
{
public:
    explicit Connection(std::string token) : m_token(std::move(token)), m_consumer(addon::random_nonce_hex()) {}

    ~Connection()
    {
        m_stopping.store(true);
        if (m_reader.joinable()) m_reader.join();
    }

    std::optional<addon::Session_chat_list_result> list(const addon::Session_chat_list_request& request, const Cancel& cancelled)
    {
        std::unique_lock guard(m_io, std::defer_lock);
        if (!lock(guard, cancelled)) return {};
        auto response = exchange("chat-list", j::object({{"cursor", Json(request.cursor)},
            {"limit", Json(static_cast<std::int64_t>(request.limit))}}), cancelled);
        if (!response.value) return {};
        const auto result = addon::decode_session_chat_list_result(*response.value, nullptr);
        if (result && result->available) {
            start_reader(std::move(response.reader));
        }
        return result;
    }

    std::shared_ptr<Stream> open(const addon::Session_chat_open_request& request,
        std::string identity, const Cancel& cancelled, addon::Session_chat_open_result& outcome)
    {
        std::unique_lock guard(m_io, std::defer_lock);
        if (!lock(guard, cancelled)) { outcome.reason = "native_chat_control_busy"; return {}; }
        auto response = exchange("chat-open", j::object({{"stream_id", Json(request.subscription_id)},
            {"conversation_id", Json(request.conversation_id)}}), cancelled);
        if (!response.value) { outcome.reason = "native_chat_control_unavailable"; return {}; }
        const auto decoded = addon::decode_session_chat_open_result(*response.value, nullptr);
        if (!decoded || !decoded->available || decoded->stream_id != request.subscription_id ||
            decoded->conversation_id != request.conversation_id)
        {
            outcome.reason = decoded && !decoded->available ? decoded->reason : "native_chat_open_invalid";
            return {};
        }
        auto stream = std::make_shared<Stream>();
        stream->identity = std::move(identity);
        stream->result = *decoded;
        const std::weak_ptr<Connection> weak = shared_from_this();
        const std::weak_ptr<Stream> selected = stream;
        addon::Session_chat_channel::Handlers handlers;
        handlers.submit = [weak, selected](addon::Invocation_context& context, const addon::Session_chat_submit_request& value) {
            const auto connection = weak.lock();
            const auto stream = selected.lock();
            return connection && stream ? connection->submit(context, value, stream) : unavailable("native_chat_stream_closed");
        };
        handlers.respond = [weak, selected](addon::Invocation_context& context, const addon::Session_chat_respond_request& value) {
            const auto connection = weak.lock();
            const auto stream = selected.lock();
            return connection && stream ? connection->mutate(context, "chat-respond",
                addon::encode_session_chat_respond_request(value), stream, value.operation_id) : unavailable("native_chat_stream_closed");
        };
        stream->channel = std::make_shared<addon::Session_chat_channel>(request.subscription_id, std::move(handlers));
        stream->channel->set_features(decoded->features);
        stream->channel->set_input_available(decoded->input_available, decoded->input_reason);
        stream->channel->set_history_state(true, addon::Session_chat_history_coverage::RETAINED_WINDOW);
        stream->projection = std::make_unique<Chat_projection>(request.conversation_id, stream->channel);
        // The I/O lock keeps the event reader behind this admission. Frames
        // delivered during native subscription are still queued at the source.
        for (const auto& event : m_retained) stream->projection->event(*parse_message(event));
        m_streams.emplace(request.subscription_id, stream);
        outcome = *decoded;
        start_reader(std::move(response.reader));
        return stream;
    }

    void close(const std::string& stream, const Cancel& cancelled)
    {
        std::unique_lock guard(m_io, std::defer_lock);
        if (lock(guard, cancelled)) {
            if (const auto found = m_streams.find(stream); found != m_streams.end()) found->second->projection.reset();
            (void)exchange("chat-close", j::object({{"stream_id", Json(stream)}}), cancelled);
        }
    }

private:
    void invalidate(std::string reason)
    {
        if (m_reason.empty()) m_reason = std::move(reason);
        for (const auto& [id, stream] : m_streams) {
            stream->channel->invalidate(m_reason);
            stream->projection.reset();
        }
        m_retained.clear();
    }

    Exchange exchange(std::string operation, Json payload, const Cancel& cancelled, const Wake_dispatch& dispatch = {})
    {
        if (!m_reason.empty()) return {};
        const bool first_reader = (operation == "chat-list" || operation == "chat-open") && !m_reader.joinable();
        const auto request = j::object({{"operation", Json(std::move(operation))}, {"token", Json(m_token)},
            {"consumer", Json(m_consumer)}, {"native_instance", Json(m_instance)}, {"payload", std::move(payload)}});
        Exchange result;
        const auto reader = m_admission.lock();
        const auto response = exchange_wake_request(m_token, addon::serialize_json(request), [&](int delay) {
            return m_stopping.load() || cancelled(delay);
        }, dispatch, first_reader ? &result.reader : nullptr, reader.get());
        result.written = response.request_written;
        if (!response.response) {
            if (!m_instance.empty() && !cancelled(0) && !m_stopping.load() && (!dispatch || response.request_written))
                invalidate("native_chat_transport_closed");
            return result;
        }
        result.value = parse_message(*response.response);
        if (!result.value || !result.value->is_object()) {
            invalidate("native_chat_response_invalid");
            return {std::nullopt, response.request_written, {}};
        }
        const auto instance = j::text(*result.value, "native_instance");
        if ((!m_instance.empty() && instance != m_instance) || instance.size() > 256) {
            invalidate("native_chat_instance_changed");
            return {std::nullopt, response.request_written, {}};
        }
        if (!instance.empty()) m_instance = instance;
        result.value->erase("native_instance");
        return result;
    }

    addon::Session_chat_mutation_result mutate(addon::Invocation_context& context, std::string operation,
        Json payload, const std::shared_ptr<Stream>& stream, const std::string& operation_id)
    {
        const auto cancelled = cancellation(context);
        std::unique_lock guard(m_io, std::defer_lock);
        if (!lock(guard, cancelled)) return unavailable("native_chat_control_busy");
        auto response = exchange(std::move(operation), std::move(payload), cancelled,
            [&](const std::function<bool()>& write) { return stream->channel->dispatch_if_current(operation_id, write); });
        if (response.value) {
            const auto result = addon::decode_session_chat_mutation_result(*response.value, nullptr);
            if (result) return *result;
        }
        return {response.written ? addon::Session_chat_disposition::UNCERTAIN : addon::Session_chat_disposition::UNAVAILABLE,
            response.written ? "native_chat_response_unconfirmed" : "native_chat_control_unavailable"};
    }

    addon::Session_chat_mutation_result submit(addon::Invocation_context& context,
        const addon::Session_chat_submit_request& request, const std::shared_ptr<Stream>& stream)
    {
        // Text and selected bytes can only grow when encoded. Leave the final
        // decision to the bridge, which has the complete ACP frame.
        const addon::Session_chat_mutation_result too_large{
            addon::Session_chat_disposition::REJECTED, addon::reason::k_payload_too_large};
        auto remaining = k_grok_message_bytes;
        Json prompt = Json::array();
        for (const auto& input : request.inputs) {
            if (context.cancel_requested()) return unavailable("native_chat_cancelled");
            if (input.kind == addon::Session_chat_input_kind::TEXT) {
                if (input.text.size() > remaining) return too_large;
                remaining -= input.text.size();
                prompt.push_back(j::object({{"type", Json("text")}, {"text", Json(input.text)}}));
                continue;
            }
            if (input.kind != addon::Session_chat_input_kind::IMAGE && input.kind != addon::Session_chat_input_kind::FILE)
                return unavailable("native_audio_input_unavailable");
            const auto path = QString::fromUtf8(input.path.data(), static_cast<qsizetype>(input.path.size()));
            const auto native_path = addon::path_from_utf8(input.path);
            if (!native_path.is_absolute() || native_path.filename().empty())
                return unavailable("native_chat_attachment_unavailable");
            addon::Directory_package_source source(native_path.parent_path());
            addon::Source_error error;
            const auto content = source.read(addon::path_to_utf8(native_path.filename()), remaining, &error);
            if (!content && error.kind == addon::Source_error_kind::TOO_LARGE) return too_large;
            if (!content) return unavailable("native_chat_attachment_unavailable");
            remaining -= content->size();
            if (input.kind == addon::Session_chat_input_kind::IMAGE) {
                if (!input.mime_type.starts_with("image/")) return unavailable("native_chat_image_type_invalid");
                prompt.push_back(j::object({{"type", Json("image")}, {"mimeType", Json(input.mime_type)},
                    {"data", Json(addon::encode_base64(*content))}}));
            }
            else {
                // Paths come only from the host's native file picker. Embedded
                // bytes avoid making a model-provided URI into read authority.
                auto resource = j::object({{"uri", Json(QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded).toStdString())},
                    {"mimeType", Json(input.mime_type.empty() ? "application/octet-stream" : input.mime_type)}});
                const auto decoded = QString::fromUtf8(content->data(), static_cast<qsizetype>(content->size()));
                if (input.mime_type.starts_with("text/") && decoded.toUtf8().toStdString() == *content)
                    resource.set("text", Json(*content));
                else resource.set("blob", Json(addon::encode_base64(*content)));
                prompt.push_back(j::object({{"type", Json("resource")}, {"resource", std::move(resource)}}));
            }
        }
        return mutate(context, "chat-submit", j::object({{"stream_id", Json(request.stream_id)},
            {"operation_id", Json(request.operation_id)}, {"prompt", std::move(prompt)}}), stream, request.operation_id);
    }

    void start_reader(Chat_reader_handle reader)
    {
        if (m_reader.joinable()) return;
        // The lifetime of the thread, including all its failure returns, owns
        // the admission handle. A closed view still has a draining reader.
        m_admission = reader;
        m_reader = std::thread([this](Chat_reader_handle) {
            const Cancel cancelled = [this](int delay) {
                if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                return m_stopping.load();
            };
            while (!m_stopping.load()) {
                {
                    std::unique_lock guard(m_io, std::defer_lock);
                    if (!lock(guard, cancelled)) continue;
                    if (!m_reason.empty()) return;
                    auto response = exchange("chat-events", j::object({{"cursor", Json(m_cursor)}}), cancelled);
                    if (!response.value) return;
                    if (j::member(*response.value, "available") != Json(true)) {
                        invalidate(j::text(*response.value, "reason")); return;
                    }
                    const auto& events = j::member(*response.value, "events");
                    const auto cursor = j::text(*response.value, "cursor");
                    if (!events.is_array() || events.as_array().size() > k_event_page_frames ||
                        cursor.empty() || cursor.size() > 32)
                    {
                        invalidate("native_chat_event_page_invalid"); return;
                    }
                    for (const auto& event : events.as_array()) {
                        m_retained.push_back(addon::serialize_json(event));
                        for (const auto& [id, stream] : m_streams) {
                            if (stream->channel->closed() || stream->channel->unavailable_reason()) stream->projection.reset();
                            else if (stream->projection) stream->projection->event(event);
                        }
                    }
                    m_cursor = cursor;
                }
                // Yield the single private endpoint to mutations and lifecycle
                // hook delivery. This never acquires native history or roster.
                if (cancelled(1)) return;
            }
        }, std::move(reader));
    }

    std::string m_token;
    std::string m_consumer;
    std::string m_instance;
    std::string m_reason;
    std::string m_cursor = "0";
    std::timed_mutex m_io;
    std::atomic<bool> m_stopping = false;
    std::weak_ptr<Chat_reader_endpoint> m_admission;
    std::thread m_reader;
    std::map<std::string, std::shared_ptr<Stream>> m_streams;
    std::vector<std::string> m_retained; // Each event as JSON text, which takes less memory than its values.
};

} // namespace

struct Chat_provider::Impl
{
    std::mutex mutex;
    std::timed_mutex opens;
    std::map<std::string, std::shared_ptr<Connection>> connections;
    std::map<std::string, std::pair<std::shared_ptr<Connection>, std::shared_ptr<Stream>>> streams;

    std::shared_ptr<Connection> connection(const addon::Session_chat_target& target)
    {
        const auto token = binding(target);
        if (!token) return {};
        std::lock_guard guard(mutex);
        if (const auto found = connections.find(*token); found != connections.end()) return found->second;
        if (connections.size() >= 32) return {};
        auto connection = std::make_shared<Connection>(*token);
        connections.emplace(*token, connection);
        return connection;
    }

    std::pair<std::shared_ptr<Connection>, std::shared_ptr<Stream>> stream(const std::string& id)
    {
        std::lock_guard guard(mutex);
        const auto found = streams.find(id);
        return found == streams.end() ? std::pair<std::shared_ptr<Connection>, std::shared_ptr<Stream>>{} : found->second;
    }
};

Chat_provider::Chat_provider() : m_impl(std::make_unique<Impl>()) {}
Chat_provider::~Chat_provider() = default;

void Chat_provider::handle(addon::Invocation_context& context)
{
    addon::Contract_failure failure;
    const auto& operation = context.request().operation;
    const auto& payload = context.request().payload;
    const auto invalid = [&] { context.fail(addon::Result_status::FAILED, failure.reason_code, failure.detail); };
    if (operation == addon::k_session_chat_list_operation) {
        const auto request = addon::decode_session_chat_list_request(payload, &failure);
        if (!request) { invalid(); return; }
        const auto connection = m_impl->connection(request->target);
        auto result = connection ? connection->list(*request, cancellation(context)) : std::nullopt;
        context.succeed(addon::encode_session_chat_list_result(result.value_or(
            addon::Session_chat_list_result{false, "native_chat_launch_unavailable", {}, {}, false})));
        return;
    }
    if (operation == addon::k_session_chat_open_operation) {
        const auto request = addon::decode_session_chat_open_request(payload, &failure);
        if (!request) { invalid(); return; }
        addon::Session_chat_open_result result;
        result.reason = "native_chat_launch_unavailable";
        std::unique_lock opening(m_impl->opens, std::defer_lock);
        if (!lock(opening, cancellation(context))) { context.succeed(addon::encode_session_chat_open_result(result)); return; }
        const auto identity = addon::to_hex(addon::Sha256::digest(addon::serialize_json_canonical(payload)));
        if (const auto existing = m_impl->stream(request->subscription_id); existing.second) {
            if (existing.second->identity == identity && !existing.second->channel->closed() &&
                !existing.second->channel->unavailable_reason()) result = existing.second->result;
            else result.reason = "native_chat_subscription_retired_or_conflicting";
        }
        else {
            bool capacity = false;
            {
                std::lock_guard guard(m_impl->mutex);
                capacity = m_impl->streams.size() < 128;
            }
            if (capacity) if (const auto connection = m_impl->connection(request->target)) {
                const auto stream = connection->open(*request, identity, cancellation(context), result);
                if (stream) {
                    std::lock_guard guard(m_impl->mutex);
                    m_impl->streams.emplace(request->subscription_id, std::pair{connection, stream});
                }
            }
        }
        context.succeed(addon::encode_session_chat_open_result(result));
        return;
    }
    if (operation == addon::k_session_chat_observe_operation) {
        const auto request = addon::decode_session_chat_observe_request(payload, &failure);
        if (!request) { invalid(); return; }
        const auto selected = m_impl->stream(request->stream_id);
        if (!selected.second) { context.fail(addon::Result_status::UNAVAILABLE, "native_chat_stream_unavailable"); return; }
        const auto result = selected.second->channel->observe(context, *request, &failure);
        if (result) context.succeed(addon::encode_session_chat_batch(*result));
        else context.fail(context.cancel_requested() ? addon::Result_status::CANCELLED : addon::Result_status::UNAVAILABLE,
            failure.reason_code, failure.detail);
        return;
    }
    if (operation == addon::k_session_chat_close_operation) {
        const auto request = addon::decode_session_chat_close_request(payload, &failure);
        if (!request) { invalid(); return; }
        const auto selected = m_impl->stream(request->stream_id);
        if (selected.second) {
            selected.second->channel->close();
            selected.first->close(request->stream_id, cancellation(context));
        }
        context.succeed(Json::object());
        return;
    }
    if (operation == addon::k_session_chat_read_resource_operation) {
        const auto request = addon::decode_session_chat_read_resource_request(payload, &failure);
        if (!request) { invalid(); return; }
        const auto selected = m_impl->stream(request->stream_id);
        addon::Session_chat_read_resource_result result;
        result.reason = "native_chat_stream_unavailable";
        if (selected.second) result = selected.second->channel->read_resource(context, *request);
        context.succeed(addon::encode_session_chat_read_resource_result(result));
        return;
    }
    auto result = unavailable("native_chat_stream_unavailable");
    if (operation == addon::k_session_chat_submit_operation) {
        const auto request = addon::decode_session_chat_submit_request(payload, &failure);
        if (!request) { invalid(); return; }
        const auto selected = m_impl->stream(request->stream_id);
        if (selected.second) result = selected.second->channel->submit(context, *request);
    }
    else if (operation == addon::k_session_chat_respond_operation) {
        const auto request = addon::decode_session_chat_respond_request(payload, &failure);
        if (!request) { invalid(); return; }
        const auto selected = m_impl->stream(request->stream_id);
        if (selected.second) result = selected.second->channel->respond(context, *request);
    }
    else if (operation == addon::k_session_chat_app_action_operation) {
        const auto request = addon::decode_session_chat_app_action_request(payload, &failure);
        if (!request) { invalid(); return; }
        const auto selected = m_impl->stream(request->stream_id);
        if (selected.second) result = selected.second->channel->app_action(context, *request);
    }
    else { context.reject_unknown_operation(); return; }
    context.succeed(addon::encode_session_chat_mutation_result(result));
}

} // namespace grok
