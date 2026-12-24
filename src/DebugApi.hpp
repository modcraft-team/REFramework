#pragma once

#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>

#include <json.hpp>

// Lets a plugin or tool in the same process do what the menu does: reset scripts, change options, dump the TDB.
// Reached through the exported reframework_debug_request, see DebugApi.cpp for the operations.
class DebugApi {
public:
    static DebugApi& get();

    // Runs the queued requests. Called once per frame where the menu is drawn, as the menu's buttons run there.
    void on_frame();

    // Blocks until the request ran on a frame. Any thread except the one calling on_frame.
    nlohmann::json request(const nlohmann::json& request);

private:
    struct Job {
        std::packaged_task<nlohmann::json()> task;
    };

    nlohmann::json run(const nlohmann::json& request);

    nlohmann::json status();
    nlohmann::json reset_scripts();
    nlohmann::json dump_il2cpp();
    nlohmann::json get_config();
    nlohmann::json set_config(const nlohmann::json& values);

    std::mutex m_mutex{};
    std::deque<std::shared_ptr<Job>> m_jobs{};
};
