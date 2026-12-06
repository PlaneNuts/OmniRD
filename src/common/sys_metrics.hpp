#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <iphlpapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "logger.hpp"

namespace omni::common {

struct SystemMetricsSnapshot {
    double cpu_sys_pct = -1.0;
    double cpu_proc_pct = -1.0;
    uint64_t ram_sys_used_mb = 0;
    uint64_t ram_sys_total_mb = 0;
    double ram_sys_pct = 0.0;
    uint64_t ram_proc_mb = 0;
    double gpu_3d_pct = -1.0;
    double gpu_venc_pct = -1.0;
    double gpu_vdec_pct = -1.0;
    uint64_t gpu_vram_proc_mb = 0;
    uint64_t gpu_vram_total_mb = 0;
    double net_nic_rx_mbps = -1.0;
    double net_nic_tx_mbps = -1.0;
    double net_nic_link_mbps = 0.0;
    double net_nic_util_pct = -1.0;
};

// Lightweight cross-component Windows resource sampler (CPU, RAM, GPU 3D/Video/VRAM, NIC Rx/Tx).
// Uses dynamically resolved Win32/PDH/IPHelper APIs and DXGI1_4 so Host and Client need zero extra link libs.
class SystemMetricsSampler {
public:
    SystemMetricsSampler() {
        SYSTEM_INFO si = {};
        GetSystemInfo(&si);
        cpu_count_ = std::max<DWORD>(1, si.dwNumberOfProcessors);
        Prime();
    }

    ~SystemMetricsSampler() {
        shutting_down_.store(true, std::memory_order_release);
        if (async_worker_.joinable()) {
            async_worker_.join();
        }
        if (pdh_query_ && pfn_pdh_close_) {
            pfn_pdh_close_(pdh_query_);
            pdh_query_ = nullptr;
        }
    }

    SystemMetricsSnapshot Sample() {
        std::lock_guard<std::mutex> lock(mutex_);
        SystemMetricsSnapshot s;
        auto now = std::chrono::steady_clock::now();
        double elapsed_sec = 0.0;
        if (has_prev_wall_) {
            elapsed_sec = std::chrono::duration<double>(now - prev_wall_).count();
        }
        prev_wall_ = now;
        has_prev_wall_ = true;

        SampleCpu(elapsed_sec, s);
        SampleRam(s);
        SampleGpu(s);
        SampleNetwork(elapsed_sec, s);
        {
            std::lock_guard<std::mutex> slk(snap_mutex_);
            last_snapshot_ = s;
            has_snapshot_ = true;
        }
        return s;
    }

    // Non-blocking metrics reader for latency-critical input/render loops: triggers a background
    // PDH/DXGI refresh if needed and immediately returns the latest cached snapshot.
    SystemMetricsSnapshot SampleAsyncCached() {
        auto now = std::chrono::steady_clock::now();
        bool need_refresh = !has_snapshot_atomic_.load(std::memory_order_acquire);
        if (!need_refresh) {
            std::lock_guard<std::mutex> slk(snap_mutex_);
            need_refresh = (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_async_tp_).count() >= 4000);
        }
        if (need_refresh && !shutting_down_.load(std::memory_order_acquire) &&
            !async_busy_.exchange(true, std::memory_order_acq_rel)) {
            if (async_worker_.joinable()) {
                async_worker_.join();
            }
            async_worker_ = std::thread([this]() {
                if (!shutting_down_.load(std::memory_order_acquire)) {
                    Sample();
                    std::lock_guard<std::mutex> slk(snap_mutex_);
                    last_async_tp_ = std::chrono::steady_clock::now();
                    has_snapshot_atomic_.store(true, std::memory_order_release);
                }
                async_busy_.store(false, std::memory_order_release);
            });
        }
        std::lock_guard<std::mutex> slk(snap_mutex_);
        return last_snapshot_;
    }

    static std::string FormatSummary(const SystemMetricsSnapshot& s) {
        char gpu_str[96] = {};
        if (s.gpu_3d_pct >= 0.0 || s.gpu_venc_pct >= 0.0 || s.gpu_vdec_pct >= 0.0) {
            double g3d = std::max(0.0, s.gpu_3d_pct);
            double gve = std::max(0.0, s.gpu_venc_pct);
            double gvd = std::max(0.0, s.gpu_vdec_pct);
            std::snprintf(gpu_str, sizeof(gpu_str), "3D=%.1f%% VEnc=%.1f%% VDec=%.1f%% VRAM=%llu/%llu MB",
                          g3d, gve, gvd,
                          static_cast<unsigned long long>(s.gpu_vram_proc_mb),
                          static_cast<unsigned long long>(s.gpu_vram_total_mb));
        } else if (s.gpu_vram_total_mb > 0) {
            std::snprintf(gpu_str, sizeof(gpu_str), "N/A VRAM=%llu/%llu MB",
                          static_cast<unsigned long long>(s.gpu_vram_proc_mb),
                          static_cast<unsigned long long>(s.gpu_vram_total_mb));
        } else {
            std::snprintf(gpu_str, sizeof(gpu_str), "N/A (Software/Basic)");
        }

        char net_str[96] = {};
        if (s.net_nic_rx_mbps >= 0.0 && s.net_nic_link_mbps > 0.0) {
            std::snprintf(net_str, sizeof(net_str), "NIC Rx=%.2f Tx=%.2f Mbps (%.1f%% of %.0f Mbps)",
                          s.net_nic_rx_mbps, s.net_nic_tx_mbps,
                          std::max(0.0, s.net_nic_util_pct), s.net_nic_link_mbps);
        } else if (s.net_nic_rx_mbps >= 0.0) {
            std::snprintf(net_str, sizeof(net_str), "NIC Rx=%.2f Tx=%.2f Mbps",
                          s.net_nic_rx_mbps, s.net_nic_tx_mbps);
        } else {
            std::snprintf(net_str, sizeof(net_str), "NIC N/A");
        }

        char buf[320] = {};
        std::snprintf(buf, sizeof(buf),
                      "CPU: sys=%.1f%% proc=%.1f%% | RAM: sys=%.1f/%.1f GB (%.0f%%) proc=%llu MB | GPU: %s | %s",
                      std::max(0.0, s.cpu_sys_pct),
                      std::max(0.0, s.cpu_proc_pct),
                      static_cast<double>(s.ram_sys_used_mb) / 1024.0,
                      static_cast<double>(s.ram_sys_total_mb) / 1024.0,
                      s.ram_sys_pct,
                      static_cast<unsigned long long>(s.ram_proc_mb),
                      gpu_str,
                      net_str);
        return std::string(buf);
    }

private:
    static uint64_t FileTimeToU64(const FILETIME& ft) {
        return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
    }

    void Prime() {
        InitDynamicApis();
        FILETIME ft_idle{}, ft_kern{}, ft_user{};
        if (GetSystemTimes(&ft_idle, &ft_kern, &ft_user)) {
            prev_sys_idle_ = FileTimeToU64(ft_idle);
            prev_sys_kern_ = FileTimeToU64(ft_kern);
            prev_sys_user_ = FileTimeToU64(ft_user);
            has_prev_sys_cpu_ = true;
        }
        FILETIME ft_c{}, ft_e{}, ft_pk{}, ft_pu{};
        if (GetProcessTimes(GetCurrentProcess(), &ft_c, &ft_e, &ft_pk, &ft_pu)) {
            prev_proc_time_ = FileTimeToU64(ft_pk) + FileTimeToU64(ft_pu);
            has_prev_proc_cpu_ = true;
        }
        prev_wall_ = std::chrono::steady_clock::now();
        has_prev_wall_ = true;

        if (pdh_query_ && pfn_pdh_collect_) {
            pfn_pdh_collect_(pdh_query_);
        }
        QueryNicOctets(prev_nic_rx_, prev_nic_tx_, prev_nic_link_bps_, has_prev_nic_);
    }

    void InitDynamicApis() {
        if (apis_init_) return;
        apis_init_ = true;

        HMODULE hK32 = GetModuleHandleA("kernel32.dll");
        if (hK32) {
            pfn_get_proc_mem_ = reinterpret_cast<PfnGetProcessMemoryInfo>(
                GetProcAddress(hK32, "K32GetProcessMemoryInfo"));
        }
        if (!pfn_get_proc_mem_) {
            HMODULE hPsapi = LoadLibraryA("psapi.dll");
            if (hPsapi) {
                pfn_get_proc_mem_ = reinterpret_cast<PfnGetProcessMemoryInfo>(
                    GetProcAddress(hPsapi, "GetProcessMemoryInfo"));
            }
        }

        HMODULE hIphlp = LoadLibraryA("iphlpapi.dll");
        if (hIphlp) {
            pfn_get_if_table2_ = reinterpret_cast<PfnGetIfTable2>(GetProcAddress(hIphlp, "GetIfTable2"));
            pfn_free_mib_ = reinterpret_cast<PfnFreeMibTable>(GetProcAddress(hIphlp, "FreeMibTable"));
        }

        HMODULE hPdh = LoadLibraryA("pdh.dll");
        if (hPdh) {
            pfn_pdh_open_ = reinterpret_cast<PfnPdhOpenQueryA>(GetProcAddress(hPdh, "PdhOpenQueryA"));
            pfn_pdh_add_ = reinterpret_cast<PfnPdhAddEnglishCounterA>(GetProcAddress(hPdh, "PdhAddEnglishCounterA"));
            pfn_pdh_collect_ = reinterpret_cast<PfnPdhCollectQueryData>(GetProcAddress(hPdh, "PdhCollectQueryData"));
            pfn_pdh_array_ = reinterpret_cast<PfnPdhGetFormattedCounterArrayA>(GetProcAddress(hPdh, "PdhGetFormattedCounterArrayA"));
            pfn_pdh_close_ = reinterpret_cast<PfnPdhCloseQuery>(GetProcAddress(hPdh, "PdhCloseQuery"));
            if (pfn_pdh_open_ && pfn_pdh_add_ && pfn_pdh_collect_ && pfn_pdh_array_ && pfn_pdh_close_) {
                if (pfn_pdh_open_(nullptr, 0, &pdh_query_) == ERROR_SUCCESS && pdh_query_) {
                    if (pfn_pdh_add_(pdh_query_, "\\GPU Engine(*)\\Utilization Percentage", 0, &pdh_gpu_counter_) != ERROR_SUCCESS) {
                        pfn_pdh_close_(pdh_query_);
                        pdh_query_ = nullptr;
                        pdh_gpu_counter_ = nullptr;
                    }
                }
            }
        }
    }

    void SampleCpu(double elapsed_sec, SystemMetricsSnapshot& out) {
        FILETIME ft_idle{}, ft_kern{}, ft_user{};
        if (GetSystemTimes(&ft_idle, &ft_kern, &ft_user)) {
            uint64_t idle = FileTimeToU64(ft_idle);
            uint64_t kern = FileTimeToU64(ft_kern);
            uint64_t user = FileTimeToU64(ft_user);
            if (has_prev_sys_cpu_) {
                uint64_t d_idle = idle - prev_sys_idle_;
                uint64_t d_total = (kern - prev_sys_kern_) + (user - prev_sys_user_);
                if (d_total > 0 && d_idle <= d_total) {
                    out.cpu_sys_pct = std::clamp(
                        (1.0 - static_cast<double>(d_idle) / static_cast<double>(d_total)) * 100.0, 0.0, 100.0);
                }
            }
            prev_sys_idle_ = idle;
            prev_sys_kern_ = kern;
            prev_sys_user_ = user;
            has_prev_sys_cpu_ = true;
        }

        FILETIME ft_c{}, ft_e{}, ft_pk{}, ft_pu{};
        if (GetProcessTimes(GetCurrentProcess(), &ft_c, &ft_e, &ft_pk, &ft_pu)) {
            uint64_t p_time = FileTimeToU64(ft_pk) + FileTimeToU64(ft_pu);
            if (has_prev_proc_cpu_ && elapsed_sec > 0.05) {
                uint64_t d_proc = p_time - prev_proc_time_;
                // FILETIME uses 100ns units (1e7 ticks per second)
                double util = (static_cast<double>(d_proc) / (elapsed_sec * 10'000'000.0 * static_cast<double>(cpu_count_))) * 100.0;
                out.cpu_proc_pct = std::clamp(util, 0.0, 100.0);
            }
            prev_proc_time_ = p_time;
            has_prev_proc_cpu_ = true;
        }
    }

    void SampleRam(SystemMetricsSnapshot& out) {
        MEMORYSTATUSEX ms = { sizeof(ms) };
        if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
            out.ram_sys_total_mb = ms.ullTotalPhys / (1024ULL * 1024ULL);
            uint64_t avail_mb = ms.ullAvailPhys / (1024ULL * 1024ULL);
            out.ram_sys_used_mb = (out.ram_sys_total_mb >= avail_mb) ? (out.ram_sys_total_mb - avail_mb) : 0;
            out.ram_sys_pct = static_cast<double>(ms.dwMemoryLoad);
        }

        if (pfn_get_proc_mem_) {
            PROCESS_MEMORY_COUNTERS_EX pmc = { sizeof(pmc) };
            if (pfn_get_proc_mem_(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
                SIZE_T bytes = (pmc.PrivateUsage > 0) ? pmc.PrivateUsage : pmc.WorkingSetSize;
                out.ram_proc_mb = static_cast<uint64_t>(bytes) / (1024ULL * 1024ULL);
            }
        }
    }

    void SampleGpu(SystemMetricsSnapshot& out) {
        static const bool disable_gpu_pdh = []() {
            char env_buf[16] = {};
            DWORD n = GetEnvironmentVariableA("OMNI_DISABLE_GPU_PDH", env_buf, sizeof(env_buf));
            return (n > 0 && (env_buf[0] == '1' || env_buf[0] == 't' || env_buf[0] == 'T'));
        }();
        if (!disable_gpu_pdh && pdh_query_ && pdh_gpu_counter_ && pfn_pdh_collect_ && pfn_pdh_array_) {
            if (pfn_pdh_collect_(pdh_query_) == ERROR_SUCCESS) {
                DWORD buf_size = 0;
                DWORD item_count = 0;
                PDH_STATUS st = pfn_pdh_array_(pdh_gpu_counter_, PDH_FMT_DOUBLE, &buf_size, &item_count, nullptr);
                if ((st == static_cast<PDH_STATUS>(PDH_MORE_DATA) || buf_size > 0) && buf_size < (4u * 1024u * 1024u)) {
                    pdh_scratch_.resize(buf_size);
                    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_A*>(pdh_scratch_.data());
                    if (pfn_pdh_array_(pdh_gpu_counter_, PDH_FMT_DOUBLE, &buf_size, &item_count, items) == ERROR_SUCCESS &&
                        item_count > 0) {
                        double sum_3d = 0.0, sum_venc = 0.0, sum_vdec = 0.0;
                        for (DWORD i = 0; i < item_count; ++i) {
                            if (!items[i].szName || items[i].FmtValue.CStatus != ERROR_SUCCESS) continue;
                            double v = std::max(0.0, items[i].FmtValue.doubleValue);
                            if (std::strstr(items[i].szName, "engtype_3D")) {
                                sum_3d += v;
                            } else if (std::strstr(items[i].szName, "engtype_VideoEncode")) {
                                sum_venc += v;
                            } else if (std::strstr(items[i].szName, "engtype_VideoDecode")) {
                                sum_vdec += v;
                            }
                        }
                        out.gpu_3d_pct = std::clamp(sum_3d, 0.0, 100.0);
                        out.gpu_venc_pct = std::clamp(sum_venc, 0.0, 100.0);
                        out.gpu_vdec_pct = std::clamp(sum_vdec, 0.0, 100.0);
                    }
                }
            }
        }

        // Query process & dedicated VRAM via cached IDXGIAdapter3 (avoids CreateDXGIFactory1 every 5s,
        // which can trigger WDDM kernel sync stalls on older NVIDIA drivers alongside active DXGI capture).
        if (!cached_dxgi_adapter_) {
            Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
            if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf())))) {
                Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
                for (UINT i = 0; factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++i) {
                    DXGI_ADAPTER_DESC1 desc = {};
                    adapter->GetDesc1(&desc);
                    if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
                    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
                    if (SUCCEEDED(adapter.As(&adapter3)) && adapter3) {
                        DXGI_QUERY_VIDEO_MEMORY_INFO vmi = {};
                        if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
                            cached_dxgi_adapter_ = adapter3;
                            cached_vram_ded_mb_ = static_cast<uint64_t>(desc.DedicatedVideoMemory) / (1024ULL * 1024ULL);
                            out.gpu_vram_proc_mb = vmi.CurrentUsage / (1024ULL * 1024ULL);
                            uint64_t bud_mb = vmi.Budget / (1024ULL * 1024ULL);
                            out.gpu_vram_total_mb = (cached_vram_ded_mb_ > 0) ? cached_vram_ded_mb_ : bud_mb;
                            return;
                        }
                    }
                }
            }
            return;
        }

        DXGI_QUERY_VIDEO_MEMORY_INFO vmi = {};
        if (SUCCEEDED(cached_dxgi_adapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
            out.gpu_vram_proc_mb = vmi.CurrentUsage / (1024ULL * 1024ULL);
            uint64_t bud_mb = vmi.Budget / (1024ULL * 1024ULL);
            out.gpu_vram_total_mb = (cached_vram_ded_mb_ > 0) ? cached_vram_ded_mb_ : bud_mb;
        } else {
            cached_dxgi_adapter_.Reset();
            cached_vram_ded_mb_ = 0;
        }
    }

    bool QueryNicOctets(uint64_t& out_rx_bytes, uint64_t& out_tx_bytes, uint64_t& out_max_link_bps, bool& out_ok) {
        out_rx_bytes = 0;
        out_tx_bytes = 0;
        out_max_link_bps = 0;
        out_ok = false;
        if (!pfn_get_if_table2_ || !pfn_free_mib_) return false;

        PMIB_IF_TABLE2 tbl = nullptr;
        if (pfn_get_if_table2_(&tbl) != NO_ERROR || !tbl) return false;

        for (ULONG i = 0; i < tbl->NumEntries; ++i) {
            const MIB_IF_ROW2& row = tbl->Table[i];
            if (row.InterfaceAndOperStatusFlags.FilterInterface) continue;
            if (!row.InterfaceAndOperStatusFlags.HardwareInterface) continue;
            if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if (row.OperStatus != IfOperStatusUp) continue;
            out_rx_bytes += row.InOctets;
            out_tx_bytes += row.OutOctets;
            uint64_t spd = std::max(row.ReceiveLinkSpeed, row.TransmitLinkSpeed);
            if (spd > 0 && spd < 1'000'000'000'000ULL) {
                out_max_link_bps = std::max(out_max_link_bps, spd);
            }
            out_ok = true;
        }
        pfn_free_mib_(tbl);
        return out_ok;
    }

    void SampleNetwork(double elapsed_sec, SystemMetricsSnapshot& out) {
        uint64_t rx = 0, tx = 0, link_bps = 0;
        bool ok = false;
        if (!QueryNicOctets(rx, tx, link_bps, ok) || !ok) return;

        if (has_prev_nic_ && elapsed_sec > 0.05 && rx >= prev_nic_rx_ && tx >= prev_nic_tx_) {
            double rx_mbps = (static_cast<double>(rx - prev_nic_rx_) * 8.0) / (elapsed_sec * 1'000'000.0);
            double tx_mbps = (static_cast<double>(tx - prev_nic_tx_) * 8.0) / (elapsed_sec * 1'000'000.0);
            out.net_nic_rx_mbps = rx_mbps;
            out.net_nic_tx_mbps = tx_mbps;
            if (link_bps > 0) {
                out.net_nic_link_mbps = static_cast<double>(link_bps) / 1'000'000.0;
                double peak_mbps = std::max(rx_mbps, tx_mbps);
                out.net_nic_util_pct = std::clamp((peak_mbps / out.net_nic_link_mbps) * 100.0, 0.0, 100.0);
            }
        }
        prev_nic_rx_ = rx;
        prev_nic_tx_ = tx;
        prev_nic_link_bps_ = link_bps;
        has_prev_nic_ = true;
    }

    using PfnGetProcessMemoryInfo = BOOL(WINAPI*)(HANDLE, PROCESS_MEMORY_COUNTERS*, DWORD);
    using PfnGetIfTable2 = DWORD(WINAPI*)(PMIB_IF_TABLE2*);
    using PfnFreeMibTable = void(WINAPI*)(PVOID);
    using PfnPdhOpenQueryA = PDH_STATUS(WINAPI*)(LPCSTR, DWORD_PTR, PDH_HQUERY*);
    using PfnPdhAddEnglishCounterA = PDH_STATUS(WINAPI*)(PDH_HQUERY, LPCSTR, DWORD_PTR, PDH_HCOUNTER*);
    using PfnPdhCollectQueryData = PDH_STATUS(WINAPI*)(PDH_HQUERY);
    using PfnPdhGetFormattedCounterArrayA = PDH_STATUS(WINAPI*)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_A);
    using PfnPdhCloseQuery = PDH_STATUS(WINAPI*)(PDH_HQUERY);

    std::mutex mutex_;
    std::mutex snap_mutex_;
    SystemMetricsSnapshot last_snapshot_{};
    bool has_snapshot_ = false;
    std::atomic<bool> has_snapshot_atomic_{false};
    std::chrono::steady_clock::time_point last_async_tp_{};
    std::atomic<bool> async_busy_{false};
    std::atomic<bool> shutting_down_{false};
    std::thread async_worker_;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> cached_dxgi_adapter_;
    uint64_t cached_vram_ded_mb_ = 0;
    DWORD cpu_count_ = 1;
    bool apis_init_ = false;

    bool has_prev_wall_ = false;
    std::chrono::steady_clock::time_point prev_wall_{};

    bool has_prev_sys_cpu_ = false;
    uint64_t prev_sys_idle_ = 0;
    uint64_t prev_sys_kern_ = 0;
    uint64_t prev_sys_user_ = 0;

    bool has_prev_proc_cpu_ = false;
    uint64_t prev_proc_time_ = 0;

    bool has_prev_nic_ = false;
    uint64_t prev_nic_rx_ = 0;
    uint64_t prev_nic_tx_ = 0;
    uint64_t prev_nic_link_bps_ = 0;

    PDH_HQUERY pdh_query_ = nullptr;
    PDH_HCOUNTER pdh_gpu_counter_ = nullptr;
    std::vector<uint8_t> pdh_scratch_;

    PfnGetProcessMemoryInfo pfn_get_proc_mem_ = nullptr;
    PfnGetIfTable2 pfn_get_if_table2_ = nullptr;
    PfnFreeMibTable pfn_free_mib_ = nullptr;
    PfnPdhOpenQueryA pfn_pdh_open_ = nullptr;
    PfnPdhAddEnglishCounterA pfn_pdh_add_ = nullptr;
    PfnPdhCollectQueryData pfn_pdh_collect_ = nullptr;
    PfnPdhGetFormattedCounterArrayA pfn_pdh_array_ = nullptr;
    PfnPdhCloseQuery pfn_pdh_close_ = nullptr;
};

} // namespace omni::common
