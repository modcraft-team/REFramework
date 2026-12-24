#include <algorithm>
#include <chrono>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>

#include <spdlog/spdlog.h>
#include <utility/Config.hpp>

#include "Mods.hpp"
#include "REFramework.hpp"
#include "mods/LooseFileLoader.hpp"
#include "mods/ScriptRunner.hpp"
#include "mods/tools/ObjectExplorer.hpp"

#include "DebugApi.hpp"

using nlohmann::json;

namespace {
constexpr int DEBUG_API_VERSION = 1;
// Loading screens can hold the frame for a while.
constexpr auto REQUEST_TIMEOUT = std::chrono::seconds{30};

std::map<std::string, std::string> read_options(Mod& mod) {
    utility::Config cfg{};
    mod.on_config_save(cfg);
    return cfg.get_key_values();
}
} // namespace

DebugApi& DebugApi::get() {
    static DebugApi instance{};
    return instance;
}

void DebugApi::on_frame() {
    std::deque<std::shared_ptr<Job>> jobs{};

    {
        std::scoped_lock _{m_mutex};
        jobs.swap(m_jobs);
    }

    for (auto& job : jobs) {
        job->task();
    }
}

json DebugApi::request(const json& request) {
    auto job = std::make_shared<Job>(Job{std::packaged_task<json()>{[this, request] { return run(request); }}});
    auto result = job->task.get_future();

    {
        std::scoped_lock _{m_mutex};
        m_jobs.push_back(job);
    }

    if (result.wait_for(REQUEST_TIMEOUT) != std::future_status::ready) {
        std::unique_lock lock{m_mutex};

        // Still queued: take it back, so that it does not run after the caller was told it did not.
        if (std::erase(m_jobs, job) > 0) {
            throw std::runtime_error{"the game drew no frame in time, nothing was done"};
        }

        lock.unlock();
    }

    return result.get();
}

json DebugApi::run(const json& request) {
    const auto op = request.at("op").get<std::string>();

    if (op == "status") {
        return status();
    }

    if (op == "reset_scripts") {
        return reset_scripts();
    }

    if (op == "dump_il2cpp") {
        return dump_il2cpp();
    }

    if (op == "get_config") {
        return get_config();
    }

    if (op == "set_config") {
        return set_config(request.at("values"));
    }

    if (op == "set_menu") {
        g_framework->set_draw_ui(request.at("open").get<bool>());

        if (request.value("scripts", false)) {
            auto& scripts = *ScriptRunner::get();
            std::scoped_lock _{scripts.m_access_mutex};
            scripts.m_reveal_generated_ui = true;
        }

        return status();
    }

    if (op == "clear_loose_file_cache") {
        LooseFileLoader::get()->clear_existence_cache();
        return json::object();
    }

    throw std::invalid_argument{"unknown op: " + op};
}

json DebugApi::status() {
    auto& scripts = *ScriptRunner::get();
    auto& explorer = *ObjectExplorer::get();

    std::scoped_lock _{scripts.m_access_mutex};
    std::shared_lock error_lock{scripts.m_script_error_mutex};

    return {
        {"api_version", DEBUG_API_VERSION},
        {"menu_open", g_framework->is_drawing_ui()},
        {"scripts",
            {
                {"ready", scripts.m_main_state != nullptr},
                {"known", scripts.m_known_scripts},
                {"loaded", scripts.m_loaded_scripts},
                {"last_error", scripts.m_last_script_error},
                {"blocked_by_online_match", scripts.m_last_online_match_state},
            }},
        {"dump",
            {
                {"running", explorer.m_dumping_sdk.load()},
                {"stage", static_cast<int>(explorer.m_sdk_dump_stage.load())},
                {"stage_progress", explorer.m_sdk_dump_progress.load()},
                {"path", REFramework::get_persistent_dir("il2cpp_dump.json").string()},
            }},
    };
}

json DebugApi::reset_scripts() {
    auto& scripts = *ScriptRunner::get();

    if (scripts.m_last_online_match_state) {
        throw std::runtime_error{"scripts are not loaded during online matches"};
    }

    if (scripts.m_needs_first_reset) {
        throw std::runtime_error{"scripts have not been loaded for the first time yet"};
    }

    scripts.reset_scripts();
    return status();
}

json DebugApi::dump_il2cpp() {
    auto& explorer = *ObjectExplorer::get();

    if (explorer.m_dumping_sdk) {
        throw std::runtime_error{"a dump is already running"};
    }

    if (explorer.m_do_init) {
        explorer.init();
        explorer.m_do_init = false;
    }

    // generate_sdk sets this too, but only once its thread runs.
    explorer.m_dumping_sdk = true;
    std::thread{&ObjectExplorer::generate_sdk, &explorer, true}.detach();
    return status();
}

json DebugApi::get_config() {
    std::scoped_lock _{g_framework->m_config_mtx};
    auto result = json::object();

    for (auto& mod : g_framework->get_mods()->get_mods()) {
        for (const auto& [key, value] : read_options(*mod)) {
            result[key] = value;
        }
    }

    return result;
}

json DebugApi::set_config(const json& values) {
    std::scoped_lock _{g_framework->m_config_mtx};
    const auto& mods = g_framework->get_mods()->get_mods();

    // Find the mod of every key first, so that a misspelled one changes nothing.
    std::map<Mod*, std::map<std::string, std::string>> changed{};

    for (const auto& [key, value] : values.items()) {
        const auto owner = std::find_if(mods.begin(), mods.end(), [&](auto& mod) { return read_options(*mod).contains(key); });

        if (owner == mods.end()) {
            throw std::invalid_argument{"unknown option: " + key};
        }

        changed[owner->get()][key] = value.is_string() ? value.get<std::string>() : value.dump();
    }

    for (const auto& [mod, options] : changed) {
        // Loading takes all options of a mod, as some fall back to their default when absent.
        utility::Config cfg{};
        mod->on_config_save(cfg);

        for (const auto& [key, value] : options) {
            cfg.set(key, value);
        }

        mod->on_config_load(cfg);
    }

    g_framework->request_save_config();

    auto result = json::object();

    for (const auto& [mod, options] : changed) {
        const auto now = read_options(*mod);

        for (const auto& [key, _value] : options) {
            result[key] = now.at(key);
        }
    }

    return result;
}

// Takes a JSON object {"op": ...} and gives {"ok": true, "result": ...} or {"ok": false, "error": "..."} to reply,
// which is called once before returning. Must not be called from a frame callback, as it waits for the next frame.
extern "C" __declspec(dllexport) void reframework_debug_request(
    const char* request, void (*reply)(void* context, const char* data, size_t size), void* context) {
    json response{};

    try {
        if (g_framework == nullptr || !g_framework->is_ready()) {
            throw std::runtime_error{"REFramework is still initializing"};
        }

        response = {{"ok", true}, {"result", DebugApi::get().request(json::parse(request))}};
    } catch (const std::exception& e) {
        response = {{"ok", false}, {"error", e.what()}};
    }

    const auto text = response.dump(-1, ' ', false, json::error_handler_t::replace);
    reply(context, text.data(), text.size());
}
