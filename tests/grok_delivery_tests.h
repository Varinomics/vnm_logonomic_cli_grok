#pragma once

#include <cstddef>
#include <functional>
#include <string>

namespace grok::test {

inline constexpr std::size_t k_form_bytes = 8 * 1024 * 1024;
inline constexpr auto        k_delivered  = "Native form received";

// Each transport fixture launches the real bridge with its own local peers.
using Exercise = std::function<void(const std::string& token)>;
std::string fixture_variable(const char* name);
void with_bridge(const std::string& bridge, const std::string& peer, const Exercise& exercise);
int wake_traffic(const std::string& bridge, const std::string& peer);
int chat_traffic(const std::string& package, const std::string& peer);
int delivery_peer(const std::string& traffic, const std::function<void()>& initialized);
void emit_form();

} // namespace grok::test
