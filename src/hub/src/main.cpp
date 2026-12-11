#include "zwirl/hub/hub_server.hpp"

#include <CLI/CLI.hpp>

#include <atomic>
#include <csignal>
#include <iostream>
#include <thread>

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true, std::memory_order_release); }
}  // namespace

int main(int argc, char** argv) {
    CLI::App app{"Zwirl Hub — collaboration and sync server"};

    zwirl::hub::HubServerConfig cfg;
    std::string data_dir = "./zwirl-hub-data";
    app.add_option("--host", cfg.bind_host, "Bind host")->default_val("127.0.0.1");
    app.add_option("--port", cfg.port, "Listen port")->default_val(7432);
    app.add_option("--data-dir", data_dir, "Hub storage directory");
    app.add_option("--token", cfg.auth_token, "Optional Bearer auth token");

    CLI11_PARSE(app, argc, argv);
    cfg.data_dir = std::filesystem::absolute(data_dir);

    zwirl::hub::HubServer server(cfg);
    auto res = server.start();
    if (!res) {
        std::cerr << "Failed to start zwirl-hub: " << res.error().message << "\n";
        return 1;
    }

    std::cout << "zwirl-hub listening on " << server.base_url() << "\n" << std::flush;
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    while (!g_stop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    server.stop();
    return 0;
}
