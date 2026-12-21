#include "zwirl/ml/tui.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>

namespace zwirl::ml {

std::string TerminalDashboard::render_sparkline(const std::vector<double>& values,
                                                std::size_t width,
                                                bool ascii_only) {
    if (values.empty() || width == 0) return "(no data)";

    // Downsample to at most `width` buckets.
    std::vector<double> sampled;
    if (values.size() <= width) {
        sampled = values;
    } else {
        sampled.reserve(width);
        for (std::size_t i = 0; i < width; ++i) {
            std::size_t idx = (i * (values.size() - 1)) / std::max<std::size_t>(1, width - 1);
            sampled.push_back(values[idx]);
        }
    }

    double lo = sampled.front(), hi = sampled.front();
    for (double v : sampled) {
        if (std::isfinite(v)) {
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
    }
    double span = (hi - lo);

    static constexpr const char* kAscii = " .:-=+*#%@";
    static constexpr const char* kBlocks[] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};

    std::string out;
    for (double v : sampled) {
        if (!std::isfinite(v)) {
            out += "!";
            continue;
        }
        double norm = (span > 1e-12) ? ((v - lo) / span) : 0.5;
        if (ascii_only) {
            auto idx = static_cast<std::size_t>(std::clamp(norm * 9.0, 0.0, 9.0));
            out.push_back(kAscii[idx]);
        } else {
            auto idx = static_cast<std::size_t>(std::clamp(norm * 7.0, 0.0, 7.0));
            out += kBlocks[idx];
        }
    }
    return out;
}

std::string TerminalDashboard::render_frame(RunManager& mgr,
                                            const std::filesystem::path& zwirl_dir,
                                            const TelemetrySample& telemetry,
                                            const TuiOptions& opts) {
    std::ostringstream oss;
    oss << "=== Zwirl ML Live Dashboard ===\n";

    // 1. Hardware Telemetry
    oss << std::fixed << std::setprecision(1);
    oss << "[Hardware] CPU: " << telemetry.cpu_pct << "% | RAM: " << telemetry.ram_used_mb
        << "/" << telemetry.ram_total_mb << " MB";
    if (telemetry.gpu_available) {
        oss << " | GPU: " << telemetry.gpu_util_pct << "% | VRAM: " << telemetry.vram_used_mb
            << "/" << telemetry.vram_total_mb << " MB";
    } else {
        oss << " | GPU: none";
    }
    oss << "\n\n";

    // 2. Runs & Sparklines
    std::string active_id = opts.focus_run_id;
    auto runs_res = mgr.list_runs("", 5);
    oss << "[Runs]\n";
    if (runs_res.ok() && !runs_res.value().empty()) {
        for (const auto& r : runs_res.value()) {
            if (active_id.empty()) active_id = r.run_id;
            oss << "  " << r.run_id << " [" << to_string(r.status) << "] " << r.name << "\n";
        }
    } else {
        oss << "  (no runs recorded)\n";
    }

    if (!active_id.empty()) {
        auto series_res = mgr.metrics().list_series(active_id);
        if (series_res.ok() && !series_res.value().empty()) {
            oss << "\n[Metrics: " << active_id << "]\n";
            std::size_t shown = 0;
            for (const auto& s : series_res.value()) {
                if (s.name.rfind("sys.", 0) == 0) continue;
                auto pts = mgr.metrics().read_downsampled(active_id, s.name, opts.sparkline_width);
                std::vector<double> vals;
                if (pts.ok()) {
                    for (const auto& p : pts.value()) vals.push_back(p.value);
                }
                oss << "  " << std::left << std::setw(16) << s.name << " "
                    << render_sparkline(vals, opts.sparkline_width, opts.ascii_only)
                    << "  last=" << std::setprecision(4) << s.last_val << "\n";
                if (++shown >= 6) break;
            }
        }
    }

    // 3. Job Queue
    JobQueue jq;
    oss << "\n[Queue]\n";
    if (jq.open(zwirl_dir).ok()) {
        auto jobs = jq.list_jobs();
        if (jobs.ok() && !jobs.value().empty()) {
            std::size_t shown = 0;
            for (const auto& j : jobs.value()) {
                oss << "  " << j.job_id << " [" << job_status_to_string(j.status) << "] "
                    << "prio=" << j.priority << " gpus=" << j.gpus_required << " " << j.command
                    << "\n";
                if (++shown >= 5) break;
            }
        } else {
            oss << "  (queue empty)\n";
        }
    }

    // 4. Alerts
    AlertManager am;
    oss << "\n[Alerts]\n";
    if (am.open(zwirl_dir).ok()) {
        auto evs = am.list_queue("");
        if (evs.ok() && !evs.value().empty()) {
            std::size_t start = evs.value().size() > 5 ? evs.value().size() - 5 : 0;
            for (std::size_t i = start; i < evs.value().size(); ++i) {
                const auto& e = evs.value()[i];
                oss << "  #" << e.id << " [" << e.status << "] rule=" << e.rule_id
                    << " run=" << e.run_id << "\n";
            }
        } else {
            oss << "  (no active alerts)\n";
        }
    }

    return oss.str();
}

void TerminalDashboard::run_loop(RunManager& mgr,
                                 const std::filesystem::path& zwirl_dir,
                                 HardwareTelemetrySampler& sampler,
                                 const TuiOptions& opts,
                                 const std::atomic<bool>& stop_flag) {
    do {
        auto sample = sampler.sample_once();
        if (!opts.once) {
            std::cout << "\x1b[2J\x1b[H";
        }
        std::cout << render_frame(mgr, zwirl_dir, sample, opts) << std::flush;
        if (opts.once) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(std::max(100, opts.refresh_ms)));
    } while (!stop_flag.load(std::memory_order_acquire));
}

}  // namespace zwirl::ml
