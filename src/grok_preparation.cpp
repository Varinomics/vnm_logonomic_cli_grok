#include "grok_preparation.h"
#include "grok_accounts.h"
#include "grok_acp.h"
#include "grok_launcher.h"
#include "grok_resume.h"
#include "grok_wake.h"
#include <logonomic_cli_addon/launch_preparation.h>
#include <logonomic_cli_addon/launcher_utilities.h>
#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/session_contracts.h>
#ifndef _WIN32
#include <pwd.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
namespace grok {
namespace addon = logonomic::cli_addon;
namespace fs = std::filesystem;
namespace {
bool environment_name_equal(std::string_view left, std::string_view right)
{
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
#ifdef _WIN32
        const auto fold = [](char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + 'a' - 'A') : ch; };
        if (fold(left[i]) != fold(right[i])) return false;
#else
        if (left[i] != right[i]) return false;
#endif
    }
    return true;
}
struct interactive_arguments_t
{
    bool no_leader = false;
};

std::optional<interactive_arguments_t> interactive_arguments(
    const std::vector<std::string>& arguments, bool fresh_session = false)
{
    // A subcommand or single-shot request has a different lifetime and output
    // contract. Preserve all native interactive option values verbatim.
    interactive_arguments_t result;
    std::vector<std::string> values{
        "--model", "-m", "--cwd", "--rules", "--append-system-prompt", "--system-prompt",
        "--resume", "-r", "--load", "--session-id", "-s", "--agent", "--agents",
        "--allow", "--deny", "--allowedTools", "--disallowedTools", "--permission-mode",
        "--reasoning-effort", "--effort", "--profile", "--debug-file", "--leader-socket"};
    if (fresh_session) {
        values.insert(values.end(), {"--system-prompt-override", "--sandbox", "--worktree", "-w",
            "--worktree-ref", "--ref", "--add-dir"});
    }
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const auto& argument = arguments[i];
        const auto option = argument.substr(0, argument.find('='));
        if (option == "--single" || option == "--print" || option == "-p" ||
            option == "--prompt-file" || option == "--prompt-json" || option == "--version" ||
            option == "--help" || option == "-h" || option == "-v" || option == "-V" ||
            option == "--leader" || argument.empty() || argument[0] != '-')
        {
            return std::nullopt;
        }
        if (fresh_session &&
            (option == "--resume" || option == "-r" || option == "--load" ||
                option == "--continue" || option == "-c" || option == "--fork-session"))
        {
            return std::nullopt;
        }
        if (std::find(values.begin(), values.end(), option) != values.end() && argument.find('=') == std::string::npos) {
            if (i + 1 == arguments.size() || arguments[i + 1].starts_with('-')) {
                if (option == "--resume" || option == "-r" ||
                    (fresh_session && (option == "--worktree" || option == "-w"))) continue;
                return std::nullopt;
            }
            ++i;
        }
        if (argument == "--no-leader") {
            result.no_leader = true;
        }
    }
    return result;
}

bool verbatim_initial_prompt(std::string_view text)
{
    // The TUI's positional prompt is trimmed before its ordinary SendPrompt
    // dispatch. --verbatim belongs to the headless path and cannot bypass it.
    if (addon::trim(text) != text || text.starts_with('/')) {
        return false;
    }
    const auto folded = addon::lower(std::string(text));
    for (const auto* alias : {"exit", "quit", ":q", ":q!", ":wq", ":wq!"}) {
        if (folded == alias) {
            return false;
        }
    }
    // The request excludes ASCII controls, leaving space as the only native
    // pre-slash whitespace. Tokens end at Unicode whitespace. Absolute paths
    // remain ordinary text; these complete tokens hoist or refuse submission.
    for (const std::string_view token : {" /btw", " /goal"}) {
        for (auto position = text.find(token); position != std::string_view::npos;
             position = text.find(token, position + token.size()))
        {
            const auto suffix = text.substr(position + token.size());
            if (suffix.empty() || addon::trim(suffix) != suffix) {
                return false;
            }
        }
    }
    return true;
}

std::optional<std::string_view> native_option_value(
    const std::vector<std::string>& arguments, std::string_view name)
{
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::string_view argument = arguments[index];
        const auto separator           = argument.find('=');
        if (argument.substr(0, separator) != name) {
            continue;
        }
        if (separator != std::string_view::npos) {
            return argument.substr(separator + 1);
        }
        if (index + 1 < arguments.size()) {
            return arguments[index + 1];
        }
    }
    return std::nullopt;
}

bool authored_environment_name(const addon::Launcher_request& launcher, const Launcher_command& command,
    std::string_view name)
{
    if (std::find(command.environment_names.begin(), command.environment_names.end(), name) !=
        command.environment_names.end())
    {
        return true;
    }
    std::istringstream lines(launcher.environment_text);
    for (std::string line; std::getline(lines, line);) {
        const auto assignment = addon::environment_assignment(line, addon::Launcher_whitespace::ASCII);
        if (assignment && assignment->first == name) {
            return true;
        }
    }
    return false;
}

fs::path native_home(const Environment& environment)
{
    const auto home = addon::environment_value(environment, "HOME");
    if (!home.empty()) {
        return addon::path_from_utf8(home);
    }
#ifndef _WIN32
    // Rust's home_dir uses the current user's passwd entry when HOME is empty.
    const auto hint = sysconf(_SC_GETPW_R_SIZE_MAX);
    std::vector<char> buffer(hint > 0 ? static_cast<std::size_t>(hint) : 1024);
    passwd record{};
    passwd* found = nullptr;
    int status = 0;
    while ((status = getpwuid_r(getuid(), &record, buffer.data(), buffer.size(), &found)) == ERANGE) {
        buffer.resize(buffer.size() * 2);
    }
    if (status == 0 && found && found->pw_dir) {
        return addon::path_from_utf8(found->pw_dir);
    }
#endif
    return "/root";
}

bool under_readable_root(const fs::path& file, const fs::path& root)
{
    std::error_code error;
    const auto resolved = fs::canonical(root, error);
    if (error) {
        return false;
    }
    for (auto ancestor = file; !ancestor.empty();) {
        // Identity also handles case-insensitive volumes without changing the
        // user's path spelling or treating a sibling prefix as containment.
        if (ancestor == resolved || (fs::equivalent(ancestor, resolved, error) && !error)) {
            return true;
        }
        const auto parent = ancestor.parent_path();
        if (parent == ancestor) {
            break;
        }
        ancestor = parent;
    }
    return false;
}

bool stock_writable_root(const fs::path& path, const fs::path& grok_home, const fs::path& user_home,
    const fs::path& launch_cwd)
{
    const auto absolute = path.is_absolute() ? path : launch_cwd / path;
    std::error_code error;
    const auto status = fs::symlink_status(absolute, error);
    if (error) {
        return false;
    }
    const auto mismatch = std::mismatch(grok_home.begin(), grok_home.end(), path.begin(), path.end());
    if (!fs::is_symlink(status) || path == grok_home || mismatch.first != grok_home.end()) {
        return true;
    }
    // Native strict skips an escaping symlink below GROK_HOME except for its
    // supported link to the user's default sessions directory.
    const auto target = fs::canonical(absolute, error);
    if (error || !fs::is_directory(target, error) || error) {
        return false;
    }
    return target == grok_home / path.filename() ||
        (path.filename() == "sessions" && target == user_home / ".grok" / "sessions");
}

bool strict_blocks_initial_brief(const addon::Prepare_request& request, const Launcher_command& command,
    std::string_view profile_home)
{
    const auto& launch = *request.launch_environment;
    if (!request.initial_prompt ||
        (!launch.platform_id.starts_with("linux-") && !launch.platform_id.starts_with("macos-")))
    {
        return false;
    }
    const auto environment = addon::environment_pairs(launch.effective_environment);
    auto selection = native_option_value(command.prefix_arguments, "--sandbox");
    const auto authored_profile = authored_environment_name(request.launcher, command, "GROK_SANDBOX")
        ? addon::environment_value(environment, "GROK_SANDBOX") : std::string{};
    if (!selection && !authored_profile.empty()) {
        selection = authored_profile;
    }
    if (!selection || *selection != "strict") {
        return false;
    }

    const auto launch_cwd = addon::path_from_utf8(request.working_directory);
    const auto absolute = [&launch_cwd](fs::path path) {
        return path.is_absolute() ? path : launch_cwd / path;
    };
    std::error_code error;
    const auto file = fs::canonical(addon::path_from_utf8(request.initial_prompt->referenced_file), error);
    if (error) {
        return false;
    }
    auto workspace = launch_cwd;
    if (const auto cwd = native_option_value(command.prefix_arguments, "--cwd")) {
        const auto selected = fs::canonical(absolute(addon::path_from_utf8(*cwd)), error);
        if (!error) {
            workspace = selected;
        }
    }
    // Stock strict's process-wide read roots. --add-dir is session input and
    // never reaches startup sandbox application. User/custom policy is not
    // inspected or replaced by this one known-profile check.
    const auto home      = native_home(environment);
    const auto grok_home = addon::path_from_utf8(profile_home);
    const std::vector<fs::path> roots{
        "/usr", "/lib", "/lib64", "/bin", "/sbin", "/etc", "/dev", "/proc", "/sys",
        "/tmp", "/run", "/var", "/System", "/Library", "/private",
        absolute(home) / "Library", workspace, absolute(grok_home),
    };
    if (std::any_of(roots.begin(), roots.end(), [&file](const auto& root) {
        return under_readable_root(file, root);
    })) {
        return false;
    }
    std::vector<fs::path> writable{grok_home / "sessions", "/tmp", "/var/tmp"};
    if (launch.platform_id.starts_with("macos-")) {
        for (const auto* directory : {"/private/tmp", "/private/var/tmp", "/private/var/folders"}) {
            if (fs::is_directory(directory, error) && !error) {
                writable.emplace_back(directory);
            }
        }
    }
    const auto temporary = addon::environment_value(environment, "TMPDIR");
    if (!temporary.empty()) {
        const auto path = addon::path_from_utf8(temporary);
        if (fs::is_directory(absolute(path), error) && !error) {
            writable.push_back(path);
        }
    }
    return std::none_of(writable.begin(), writable.end(), [&](const auto& root) {
        return stock_writable_root(root, grok_home, home, launch_cwd) && under_readable_root(file, absolute(root));
    });
}

void refuse_initial_prompt(addon::Invocation_context& context, std::string detail)
{
    context.fail(addon::Result_status::UNAVAILABLE, addon::reason::k_initial_prompt_unavailable, std::move(detail));
}

struct Resume_scope
{
    Launcher_command command;
    interactive_arguments_t interactive;
    std::string session_id;
    std::string home;
    Environment assignments;
};

std::optional<Resume_scope> resolve_resume_scope(
    const addon::Session_launch_context& request,
    const addon::Json_value& record,
    addon::Invocation_context& context)
{
    const auto* id = record.find("provider_session_id");
    static const std::regex uuid("[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}");
    if (!record.is_object() || record.as_object().size() != 1 ||
        !id || !id->is_string() || !std::regex_match(id->as_string(), uuid))
    {
        context.fail(addon::Result_status::FAILED, "invalid_resume_record");
        return std::nullopt;
    }
    const auto command = recognize_launcher(
        request.launcher, request.launch_environment->platform_id, request.launcher_argv);
    const auto interactive = command ? interactive_arguments(command->prefix_arguments) : std::nullopt;
    if (!interactive) {
        context.fail(addon::Result_status::UNAVAILABLE, "resume_launcher_unavailable");
        return std::nullopt;
    }
    for (const auto& argument : command->prefix_arguments) {
        const auto option = argument.substr(0, argument.find('='));
        if (option == "--cwd" || option == "--resume" || option == "-r" || option == "--load" ||
            option == "--continue" || option == "-c" || option == "--session-id" || option == "-s" ||
            option == "--fork-session")
        {
            context.fail(addon::Result_status::UNAVAILABLE, "resume_identity_option_conflict");
            return std::nullopt;
        }
    }
    const auto home = launch_profile_home(request, context);
    if (!home) {
        return std::nullopt;
    }
    const auto assignments = launcher_environment(*command, request.launch_environment->effective_environment);
    if (!assignments) {
        context.fail(addon::Result_status::UNAVAILABLE, "launcher_environment_unavailable");
        return std::nullopt;
    }
    return Resume_scope{*command, *interactive, id->as_string(), *home, *assignments};
}

bool local_history_arguments(const std::vector<std::string>& arguments)
{
    // Only options whose native meaning leaves local history selection intact
    // establish this inspection scope. Other launchers retain explicit resume;
    // an unrecognized scope supplies unknown history evidence.
    const std::vector<std::string_view> values{
        "--model", "-m", "--rules", "--append-system-prompt", "--system-prompt", "--agent", "--agents",
        "--allow", "--deny", "--allowedTools", "--disallowedTools", "--permission-mode",
        "--reasoning-effort", "--effort", "--debug-file"};
    const std::vector<std::string_view> flags{
        "--no-leader", "--always-approve", "--yolo", "--dangerously-skip-permissions"};
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const auto& argument = arguments[index];
        const auto separator = argument.find('=');
        const auto option    = argument.substr(0, separator);
        if (std::find(values.begin(), values.end(), option) != values.end()) {
            if (separator == std::string::npos) {
                ++index;
            }
        }
        else
        if (separator != std::string::npos || std::find(flags.begin(), flags.end(), option) == flags.end()) {
            return false;
        }
    }
    return true;
}

addon::Resume_inspect_result inspect_resume_scope(
    const Resume_scope& scope,
    const addon::Session_launch_context& request,
    bool inspect_content,
    addon::Invocation_context& context)
{
    auto profile = addon::path_from_utf8(scope.home);
    if (!profile.is_absolute()) {
        profile = addon::path_from_utf8(request.working_directory) / profile;
    }
    return profile.is_absolute() && local_history_arguments(scope.command.prefix_arguments)
        ? inspect_resume_history(profile, scope.session_id, inspect_content, context)
        : addon::Resume_inspect_result{};
}
}
void prepare_delegated(addon::Invocation_context& context)
{
    addon::Contract_failure failure;
    const bool structured = context.request().capability.capability_id == "structured-session";
    std::optional<addon::Delegated_prepare_request> request;
    if (structured) {
        const auto input = addon::decode_structured_prepare_request(context.request().payload, &failure);
        if (input) {
            request.emplace();
            request->purpose = input->purpose;
            request->context = input->context;
            request->prompt = input->prompt;
        }
    }
    else request = addon::decode_delegated_prepare_request(context.request().payload, &failure);
    if (!request) { context.fail(addon::Result_status::FAILED, failure.reason_code, failure.detail); return; }
    if (!structured && !request->control.connection) {
        context.fail(addon::Result_status::UNAVAILABLE, "task_server_connection_unavailable");
        return;
    }
    if (request->purpose != addon::Structured_purpose::IMPLEMENTATION) {
        context.fail(addon::Result_status::UNAVAILABLE, "purpose_unavailable"); return;
    }
    const auto command = recognize_launcher(request->context.launcher,
        request->context.launch_environment->platform_id, request->context.launcher_argv);
    const auto home = launch_profile_home(request->context, context);
    if (!home) return;
    if (!command) { context.fail(addon::Result_status::UNAVAILABLE, "launcher_unavailable"); return; }
    const auto assignments = launcher_environment(*command, request->context.launch_environment->effective_environment);
    if (!assignments) { context.fail(addon::Result_status::UNAVAILABLE, "launcher_environment_unavailable"); return; }
    std::vector<std::string> arguments{"agent", "--no-leader"};
    for (std::size_t i = 0; i < command->prefix_arguments.size(); ++i) {
        const auto& argument = command->prefix_arguments[i];
        const auto separator = argument.find('=');
        const auto option = argument.substr(0, separator);
        // The launcher's own approval posture carries over; grok agent has no
        // equivalent of the interactive permission mode or rule options.
        if (argument == "--always-approve") {
            arguments.push_back(option);
            continue;
        }
        if (option != "--model" && option != "-m" && option != "--reasoning-effort" && option != "--effort") {
            context.fail(addon::Result_status::UNAVAILABLE, "delegated_launcher_options_unavailable",
                "Grok runs a delegated task in its agent mode, which takes only --model, --reasoning-effort and "
                "--always-approve from a launcher; the launcher's " + option +
                " has no agent-mode equivalent.");
            return;
        }
        // Normalize both native spellings without consuming the next option
        // after an equals value or changing repeated-option order.
        std::string_view value;
        if (separator != std::string::npos) {
            value = std::string_view(argument).substr(separator + 1);
        }
        else {
            if (++i == command->prefix_arguments.size()) {
                context.fail(addon::Result_status::FAILED, "invalid_launcher_option"); return;
            }
            value = command->prefix_arguments[i];
        }
        if (value.empty() || value.starts_with('-')) {
            context.fail(addon::Result_status::FAILED, "invalid_launcher_option"); return;
        }
        const bool replaced = request->model_selection &&
            (((option == "--model" || option == "-m") && request->model_selection->model) ||
             ((option == "--reasoning-effort" || option == "--effort") &&
                 request->model_selection->reasoning_effort));
        if (!replaced) {
            arguments.push_back(option);
            arguments.emplace_back(value);
        }
    }
    if (request->model_selection) {
        const auto& selection = *request->model_selection;
        if (selection.model) {
            arguments.push_back("--model=" + *selection.model);
        }
        if (selection.reasoning_effort) {
            arguments.push_back("--reasoning-effort=" + *selection.reasoning_effort);
        }
    }
    arguments.push_back("stdio");
    const auto argv = resolve_probe_launcher(*command, arguments,
        request->context.launch_environment->effective_environment, request->context.working_directory);
    if (!argv) { context.fail(addon::Result_status::UNAVAILABLE, "launcher_program_unavailable"); return; }
    addon::Delegated_prepare_result result;
#ifdef _WIN32
    result.process.executable = "adapter/grok_launch_bridge.exe";
#else
    result.process.executable = "adapter/grok_launch_bridge";
#endif
    result.process.argv = *argv;
    result.model_selection = request->model_selection;
    result.process.stdin_behavior = addon::Stdin_behavior::PAYLOAD;
    result.process.stdin_payload = acp_initialize();
    result.process.environment = *assignments;
    std::erase_if(result.process.environment, [](const auto& item) { return environment_name_equal(item.first, "GROK_HOME"); });
    result.process.environment.emplace_back("GROK_HOME", *home);
    for (const auto& member : request->context.launch_environment->effective_environment.as_object()) {
        const bool assigned = std::any_of(result.process.environment.begin(), result.process.environment.end(),
            [&](const auto& item) { return environment_name_equal(item.first, member.name); });
        if (!assigned) {
            result.process.environment_names.push_back(member.name);
        }
    }
    result.inspection.incremental = true;
    result.inspection.keep_stdin_open = true;
    result.inspection.protocol_state = acp_initial_state(*request);
    if (!structured) {
        result.acknowledgment.connection_version = addon::k_delegated_connection_version;
    }
    result.profile_storage = request->context.profile_storage;
    result.account_context = request->context.account_context;
    for (const auto& server : request->control.servers) result.acknowledgment.server_ids.push_back(server.server_id);
    addon::Json_value payload;
    if (structured) {
        addon::Structured_prepare_result prepared;
        prepared.process = std::move(result.process);
        prepared.inspection = std::move(result.inspection);
        prepared.profile_storage = result.profile_storage;
        prepared.account_context = result.account_context;
        payload = addon::encode_structured_prepare_result(prepared);
    }
    else payload = addon::encode_delegated_prepare_result(result);
    if (!addon::validate_session_exchange_payload(payload, &failure)) {
        context.fail(addon::Result_status::FAILED, failure.reason_code, failure.detail); return;
    }
    context.succeed(std::move(payload));
}
void prepare_resume(addon::Invocation_context& context)
{
    addon::Contract_failure failure;
    const auto request = addon::decode_resume_prepare_request(context.request().payload, &failure, 2);
    if (!request) { context.fail(addon::Result_status::FAILED, failure.reason_code, failure.detail); return; }
    const auto scope = resolve_resume_scope(request->context, request->resume_record, context);
    if (!scope) {
        return;
    }
    // @3 requires a fresh native availability read before preparation effects.
    // Both available and unknown permit exact --resume: local misses, invalid
    // or unsupported evidence cannot rule out Grok's broader native lookup.
    inspect_resume_scope(*scope, request->context, false, context);
    if (context.cancel_requested()) {
        context.fail(addon::Result_status::CANCELLED, "cancelled");
        return;
    }
    const auto& command = scope->command;
    auto arguments = command.prefix_arguments;
    if (!scope->interactive.no_leader) {
        arguments.push_back("--no-leader");
    }
    arguments.insert(arguments.end(), {"--resume", scope->session_id});
    const auto argv = resolve_probe_launcher(command, arguments,
        request->context.launch_environment->effective_environment, request->context.working_directory);
    if (!argv) { context.fail(addon::Result_status::UNAVAILABLE, "launcher_program_unavailable"); return; }
    addon::Resume_prepare_result result;
#ifdef _WIN32
    result.process.executable = "adapter/grok_launch_bridge.exe";
#else
    result.process.executable = "adapter/grok_launch_bridge";
#endif
    result.process.argv = *argv;
    result.process.stdin_behavior = addon::Stdin_behavior::INHERIT;
    result.patch.set = scope->assignments;
    std::erase_if(result.patch.set, [](const auto& item) { return environment_name_equal(item.first, "GROK_HOME"); });
    result.patch.set.emplace_back("GROK_HOME", scope->home);
    result.patch.profile_storage = request->context.profile_storage;
    result.patch.account_context = request->context.account_context;
    if (request->context.session_wake || request->context.session_chat) {
        auto launch = result.patch;
        launch.argv = *argv;
        auto wake_arguments = command.prefix_arguments;
        wake_arguments.insert(wake_arguments.end(), {"--resume", scope->session_id});
        Environment environment;
        for (const auto& member : request->context.launch_environment->effective_environment.as_object())
            environment.emplace_back(member.name, member.value.as_string());
        const auto help = run_probe({argv->front(), "--help"}, environment,
            request->context.working_directory, 3000, context);
        prepare_wake(launch, wake_arguments, help ? help->output : std::string{},
            request->context.session_wake.has_value(), request->context.session_chat.has_value());
        result.patch.session_wake = launch.session_wake;
        result.patch.session_chat = launch.session_chat;
        if ((launch.session_wake && launch.session_wake->available) ||
            (launch.session_chat && launch.session_chat->available)) {
            result.patch.set = std::move(launch.set);
#ifdef _WIN32
            result.process.executable = "adapter/grok_session_bridge.exe";
#else
            result.process.executable = "adapter/grok_session_bridge";
#endif
            result.process.argv.assign(launch.argv->begin() + 1, launch.argv->end());
        }
    }
    result.acknowledgment.record_digest_hex = addon::resume_record_digest_hex(request->resume_record);
    context.succeed(addon::encode_resume_prepare_result(result, 2));
}

void inspect_resume(addon::Invocation_context& context)
{
    addon::Contract_failure failure;
    const auto request = addon::decode_resume_inspect_request(context.request().payload, &failure);
    if (!request) {
        context.fail(addon::Result_status::FAILED, failure.reason_code, failure.detail);
        return;
    }
    const auto scope = resolve_resume_scope(request->context, request->resume_record, context);
    if (!scope) {
        return;
    }
    const auto version = context.request().capability.version;
    auto result = inspect_resume_scope(*scope, request->context, version == 4, context);
    if (context.cancel_requested()) {
        context.fail(addon::Result_status::CANCELLED, "cancelled");
        return;
    }
    result.request_digest_hex = addon::resume_inspect_request_digest_hex(*request);
    context.succeed(addon::encode_resume_inspect_result(result, version));
}

void handle_preparation(addon::Invocation_context& context)
{
    if (context.request().capability.capability_id == "interactive-resume" &&
        context.request().operation == addon::k_prepare_resume_operation) { prepare_resume(context); return; }
    if (context.request().capability.capability_id == "interactive-resume" &&
        (context.request().capability.version == 3 || context.request().capability.version == 4) &&
        context.request().operation == addon::k_inspect_resume_operation)
    {
        inspect_resume(context);
        return;
    }

    if ((context.request().capability.capability_id == "delegated-session" ||
         context.request().capability.capability_id == "structured-session") &&
        context.request().operation == addon::k_prepare_operation) { prepare_delegated(context); return; }
    if (context.request().capability.capability_id == "structured-session" &&
        context.request().operation == addon::k_inspect_operation) {
        addon::Contract_failure failure;
        const auto request = addon::decode_structured_inspect_request(context.request().payload, &failure);
        if (!request) { context.fail(addon::Result_status::FAILED, failure.reason_code, failure.detail); return; }
        if (request->purpose != addon::Structured_purpose::IMPLEMENTATION) {
            context.fail(addon::Result_status::UNAVAILABLE, "purpose_unavailable"); return;
        }
        context.succeed(addon::encode_structured_inspect_result(inspect_acp(request->inspection))); return;
    }

    if (context.request().capability.capability_id != "launch-preparation" ||
        context.request().operation != addon::k_prepare_operation) {
        context.reject_unknown_operation(); return;
    }
    addon::Contract_failure failure;
    const auto request = addon::decode_prepare_request(context.request().payload, &failure, 3);
    if (!request) { context.fail(addon::Result_status::FAILED, failure.reason_code, failure.detail); return; }
    const auto command = recognize_launcher(request->launcher, request->launch_environment->platform_id,
        request->launcher_argv);
    const auto interactive = command
        ? interactive_arguments(command->prefix_arguments, request->initial_prompt.has_value())
        : std::nullopt;
    if (request->initial_prompt &&
        (!interactive || !verbatim_initial_prompt(request->initial_prompt->text)))
    {
        refuse_initial_prompt(context,
            "This Grok launcher cannot deliver the first message unchanged in a new interactive session.");
        return;
    }
    addon::Launch_patch patch;
    patch.account_context = request->account_context;
    patch.profile_storage = request->profile_storage;
    if (!interactive) {
        if (request->session_wake) patch.session_wake = addon::Session_wake_preparation{
            false, addon::Json_value::object(), "native_interactive_launch_unavailable"};
        if (request->session_chat) patch.session_chat = addon::Session_chat_preparation{
            false, addon::Json_value::object(), "native_interactive_launch_unavailable"};
        patch.disposition = addon::Launch_disposition{false, false, false};
        context.succeed(addon::encode_launch_patch(patch, 3)); return;
    }
    addon::Session_launch_context account;
    account.launcher = request->launcher;
    account.launcher_argv = request->launcher_argv;
    account.working_directory = request->working_directory;
    account.account_context = request->account_context;
    account.launch_environment = request->launch_environment;
    const auto profile = launch_profile_home(account, context);
    if (!profile) return;
    if (strict_blocks_initial_brief(*request, *command, *profile)) {
        refuse_initial_prompt(context, "This Grok launch's strict sandbox cannot read the continuation brief.");
        return;
    }
    const auto assignments = launcher_environment(*command, request->launch_environment->effective_environment);
    if (!assignments) { context.fail(addon::Result_status::UNAVAILABLE, "launcher_environment_unavailable"); return; }
    const auto program = resolve_probe_launcher(*command, {},
        request->launch_environment->effective_environment, request->working_directory);
    if (!program) { context.fail(addon::Result_status::UNAVAILABLE, "launcher_program_unavailable"); return; }
    Environment environment;
    for (const auto& member : request->launch_environment->effective_environment.as_object())
        environment.emplace_back(member.name, member.value.as_string());
    auto probe = *program;
    probe.push_back("--help");
    const auto help = run_probe(probe, environment, request->working_directory, 3000, context);
    if (!help || help->output.find("--session-id") == std::string::npos || help->output.find("--resume") == std::string::npos) {
        if (request->initial_prompt && !context.cancel_requested()) {
            refuse_initial_prompt(context, "This Grok does not expose the required interactive session interface.");
            return;
        }
        context.fail(context.cancel_requested() ? addon::Result_status::CANCELLED : addon::Result_status::UNAVAILABLE,
            "interactive_cli_contract_unavailable"); return;
    }
    if (request->initial_prompt && help->output.find("[PROMPT]") == std::string::npos) {
        refuse_initial_prompt(context, "This Grok cannot start an interactive session with a first message.");
        return;
    }
    auto argv = *program;
    // Standalone execution keeps this launch out of an unrelated persistent
    // leader and makes its environment visible to its own native hooks.
    if (!interactive->no_leader) {
        argv.push_back("--no-leader");
    }
    argv.insert(argv.end(), command->prefix_arguments.begin(), command->prefix_arguments.end());
    patch.argv = std::move(argv);
    patch.set = *assignments;
    std::erase_if(patch.set, [](const auto& item) { return environment_name_equal(item.first, "GROK_HOME"); });
    patch.set.emplace_back("GROK_HOME", *profile);
    patch.apply_managed_configuration = true;
    patch.disposition = addon::Launch_disposition{true, true, true};
    if (request->session_wake || request->session_chat) prepare_wake(patch, command->prefix_arguments, help->output,
        request->session_wake.has_value(), request->session_chat.has_value());
    if (request->initial_prompt) {
        // Wake preparation can replace the native invocation with its bridge;
        // both paths forward the trailing native arguments without a shell.
        patch.argv->insert(patch.argv->end(), {"--", request->initial_prompt->text});
        patch.initial_prompt = addon::Initial_prompt_acknowledgment{
            addon::initial_prompt_text_digest_hex(request->initial_prompt->text)};
        if (!addon::validate_launch_patch(patch, {}, {}, &failure)) {
            refuse_initial_prompt(context,
                "The launch with the first message exceeds the supported invocation: " + failure.detail);
            return;
        }
    }
    context.succeed(addon::encode_launch_patch(patch, 3));
}
} // namespace grok
