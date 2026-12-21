#include "zwirl/ml/telemetry.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#endif

namespace zwirl::ml {

namespace {

std::int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

void query_nvidia_smi(TelemetrySample& out) {
#ifdef _WIN32
    FILE* pipe = _popen(
        "nvidia-smi --query-gpu=utilization.gpu,memory.used,memory.total --format=csv,noheader,nounits 2>NUL",
        "r");
#else
    FILE* pipe = popen(
        "nvidia-smi --query-gpu=utilization.gpu,memory.used,memory.total --format=csv,noheader,nounits 2>/dev/null",
        "r");
#endif
    if (pipe == nullptr) return;
    char buf[256];
    if (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
        std::istringstream iss(buf);
        double util = 0.0, used = 0.0, total = 0.0;
        char c1 = 0, c2 = 0;
        if (iss >> util >> c1 >> used >> c2 >> total) {
            out.gpu_available = true;
            out.gpu_util_pct = util;
            out.vram_used_mb = used;
            out.vram_total_mb = total;
        }
    }
#ifdef _WIN32
    _pclose(pipe);
#else
    pclose(pipe);
#endif
}

}  // namespace

TelemetrySample HardwareTelemetrySampler::sample_once() {
    TelemetrySample s;
    s.timestamp_ms = now_ms();

#ifdef _WIN32
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        s.ram_total_mb = static_cast<double>(mem.ullTotalPhys) / (1024.0 * 1024.0);
        s.ram_used_mb =
            static_cast<double>(mem.ullTotalPhys - mem.ullAvailPhys) / (1024.0 * 1024.0);
    }

    FILETIME idle_ft{}, kernel_ft{}, user_ft{};
    if (GetSystemTimes(&idle_ft, &kernel_ft, &user_ft)) {
        auto to_u64 = [](const FILETIME& ft) -> std::uint64_t {
            return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        };
        std::uint64_t idle = to_u64(idle_ft);
        std::uint64_t total = to_u64(kernel_ft) + to_u64(user_ft);
        if (has_prev_cpu_ && total > prev_cpu_total_) {
            std::uint64_t d_idle = idle - prev_cpu_idle_;
            std::uint64_t d_total = total - prev_cpu_total_;
            s.cpu_pct = 100.0 * (1.0 - static_cast<double>(d_idle) / static_cast<double>(d_total));
        }
        prev_cpu_idle_ = idle;
        prev_cpu_total_ = total;
        has_prev_cpu_ = true;
    }

    IO_COUNTERS ioc{};
    if (GetProcessIoCounters(GetCurrentProcess(), &ioc)) {
        s.disk_read_mb = static_cast<double>(ioc.ReadTransferCount) / (1024.0 * 1024.0);
        s.disk_write_mb = static_cast<double>(ioc.WriteTransferCount) / (1024.0 * 1024.0);
    }
#else
    std::ifstream meminfo("/proc/meminfo");
    std::string key;
    std::uint64_t kb = 0;
    std::string unit;
    double mem_total_kb = 0.0, mem_avail_kb = 0.0;
    while (meminfo >> key >> kb >> unit) {
        if (key == "MemTotal:") mem_total_kb = static_cast<double>(kb);
        else if (key == "MemAvailable:") mem_avail_kb = static_cast<double>(kb);
    }
    if (mem_total_kb > 0.0) {
        s.ram_total_mb = mem_total_kb / 1024.0;
        s.ram_used_mb = (mem_total_kb - mem_avail_kb) / 1024.0;
    }

    std::ifstream statf("/proc/stat");
    std::string cpu_lbl;
    std::uint64_t user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, sirq = 0;
    if (statf >> cpu_lbl >> user >> nice >> sys >> idle >> iowait >> irq >> sirq) {
        std::uint64_t idle_all = idle + iowait;
        std::uint64_t total = user + nice + sys + idle + iowait + irq + sirq;
        if (has_prev_cpu_ && total > prev_cpu_total_) {
            std::uint64_t d_idle = idle_all - prev_cpu_idle_;
            std::uint64_t d_total = total - prev_cpu_total_;
            s.cpu_pct = 100.0 * (1.0 - static_cast<double>(d_idle) / static_cast<double>(d_total));
        }
        prev_cpu_idle_ = idle_all;
        prev_cpu_total_ = total;
        has_prev_cpu_ = true;
    }
#endif

    query_nvidia_smi(s);
    if (s.gpu_available) {
        vram_peak_mb_ = std::max(vram_peak_mb_, s.vram_used_mb);
    }
    return s;
}

std::vector<RunDiagnostic> HardwareTelemetrySampler::analyze_sample(const TelemetrySample& sample,
                                                                    double vram_peak_mb) {
    std::vector<RunDiagnostic> diags;
    if (sample.gpu_available && sample.vram_total_mb > 0.0) {
        double vram_ratio = std::max(sample.vram_used_mb, vram_peak_mb) / sample.vram_total_mb;
        if (vram_ratio >= 0.92) {
            diags.push_back({"warning", "NEAR_VRAM_OOM",
                             "GPU VRAM usage exceeded 92% of capacity",
                             "Reduce micro-batch size or enable gradient checkpointing"});
        }
        if (sample.gpu_util_pct < 25.0 && (sample.cpu_pct > 75.0 || sample.disk_read_mb > 500.0)) {
            diags.push_back({"warning", "DATALOADER_BOTTLENECK",
                             "Low GPU utilization (<25%) with high CPU/disk activity",
                             "Increase DataLoader num_workers, pin_memory, or pre-cache shards"});
        }
    }
    if (sample.ram_total_mb > 0.0 && (sample.ram_used_mb / sample.ram_total_mb) >= 0.92) {
        diags.push_back({"warning", "NEAR_RAM_OOM",
                         "Host RAM usage exceeded 92% of capacity",
                         "Lower prefetch_factor or stream dataset shards"});
    }
    return diags;
}

std::vector<RunDiagnostic> HardwareTelemetrySampler::record_and_analyze(
    MetricStore& metrics,
    const std::string& run_id,
    std::int64_t step,
    const TelemetrySample& sample) {
    if (sample.gpu_available) {
        vram_peak_mb_ = std::max(vram_peak_mb_, sample.vram_used_mb);
    }
    auto log_one = [&](const char* name, double val) {
        std::vector<MetricPoint> pts = {{step, sample.timestamp_ms, val}};
        (void)metrics.append(run_id, name, pts);
    };
    log_one("sys.cpu_pct", sample.cpu_pct);
    log_one("sys.ram_used_mb", sample.ram_used_mb);
    log_one("sys.disk_read_mb", sample.disk_read_mb);
    log_one("sys.disk_write_mb", sample.disk_write_mb);
    if (sample.gpu_available) {
        log_one("sys.gpu_util_pct", sample.gpu_util_pct);
        log_one("sys.vram_used_mb", sample.vram_used_mb);
        log_one("sys.vram_peak_mb", vram_peak_mb_);
    }
    return analyze_sample(sample, vram_peak_mb_);
}

}  // namespace zwirl::ml
