#pragma once
// The PC live (native/STATUS_ENGINE_PLAN.md §1): what the Status page and the alerts read, without
// PowerShell or helper programs. The same figures as driver_updater.py's samplers (cpu_times,
// core_times, memory_status, process_snapshot, LiveCounters, read_sensors, read_system_specs,
// battery_status, read_power_plans), plus each program's graphics and disk use and the graphics
// card's temperature, fan and power from its driver (NVIDIA's NVML).
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "orbit/json.h"

namespace orbit::monitor {

// ---- the kernel's own counters (cheap: a few system calls) ----
std::pair<std::uint64_t, std::uint64_t> cpu_times();                      // (idle, busy), 100 ns
std::vector<std::pair<std::uint64_t, std::uint64_t>> core_times();         // per logical processor
double usage_from(std::pair<std::uint64_t, std::uint64_t> prev, std::pair<std::uint64_t, std::uint64_t> cur);   // 0-100
Json memory_status();   // {total, avail, used, pct, commit, commit_limit}

struct Proc {
    std::uint32_t pid = 0;
    std::wstring name;              // the image name ("chrome.exe"); "System Idle Process" for 0
    std::uint64_t cpu = 0;          // user + kernel time, 100 ns
    std::uint64_t mem = 0;          // private working set, bytes
    std::uint32_t threads = 0, handles = 0;
    std::uint64_t io = 0;           // bytes read and written so far (disk and network)
};
std::vector<Proc> process_snapshot();
double uptime_seconds();

// ---- Windows' performance counters (PDH) ----
// rates: disk_read, disk_write, disk_busy, net_down, net_up, swap, gpu (3D engines, all cards),
// gpu_mem (dedicated memory in use), cpu_temp (thermal zones, °C, Python's rule); absent until the
// second collect or when Windows has no such counter. Per process: gpu % by pid.
class Counters {
public:
    Counters();
    ~Counters();
    Counters(const Counters&) = delete;
    Counters& operator=(const Counters&) = delete;
    struct Sample {
        std::map<std::string, double> rates;
        std::map<std::uint32_t, double> gpu_by_pid;
    };
    Sample collect();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
double thermal_zone_celsius(const std::vector<double>& tenths_of_kelvin);   // Python's filter; NaN when none

// ---- the graphics card's own driver (NVIDIA NVML; nothing when absent) ----
// [{name, temp, load, mem_used, mem_total (MiB), fan (%), power (W)}]
Json gpu_sensors();

// ---- the system summary (well under a second) ----
// {cpu, cores, threads, base_ghz, gpus [...], ram_desc, ram_total, os, build, model, disks {"C:": {kind, model}}}
Json system_specs();
std::string tidy_cpu_name(const std::string& name);   // '13th Gen Intel(R) Core(TM) i9-13900K' -> '13th Gen Intel Core i9-13900K'

// ---- battery, power plan, network ----
Json battery_status();   // {pct, plugged, charging, secs_left} or null without a battery
// {active (guid), name, plans {guid: name}}
Json power_plans();
bool set_power_plan(const std::string& guid);   // (changes Windows' setting: only on the user's click)
Json network();          // {name (the adapter with the default route), ip}

// ---- programs grouped by name with CPU % (ProcessTracker) ----
class Tracker {
public:
    // Takes a snapshot at time t (seconds, monotonic); fills each program's CPU % since the last.
    void update(const std::vector<Proc>& snap, double t, unsigned ncpu = 0);
    struct Row {
        std::uint32_t pid;
        std::wstring exe;
        double cpu, io_rate;   // %, bytes/s
        std::uint64_t mem;
        std::uint32_t threads;
    };
    const std::vector<Row>& rows() const { return rows_; }
    std::uint32_t processes() const { return processes_; }

private:
    std::map<std::uint32_t, std::pair<std::wstring, std::pair<std::uint64_t, std::uint64_t>>> prev_;   // pid -> (name, (cpu, io))
    double prev_t_ = 0;
    std::vector<Row> rows_;
    std::uint32_t processes_ = 0;
};

std::wstring process_path(std::uint32_t pid);   // "" when it can't be read

}  // namespace orbit::monitor
