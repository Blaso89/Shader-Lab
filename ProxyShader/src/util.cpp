#include "types.h"
#include "diag_shader_pair_config.h"
#include "shader_use_ledger.h"
#include <bcrypt.h>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <sys/stat.h>
#include <direct.h>
#include <limits>
#include <system_error>
#include <thread>

// ------------------------------------------------------------------ configurazione e log
static Config g_cfg;
Config& Cfg() { return g_cfg; }

static std::mutex g_logMu;
static FILE* g_logFile = nullptr;
static std::string g_logPath;
static bool g_logOpenFailureReported = false;
static d3d12on11::ShaderUseLedger g_shaderUseLedger;
static std::atomic<int> g_liveDescriptorHeaps{0};

static std::string EnvOr(const char* name, const std::string& def) {
    char buf[1024];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return (n > 0 && n < sizeof(buf)) ? std::string(buf) : def;
}

static std::string IniStr(const std::string& ini, const char* key, const char* def) {
    char buf[1024];
    GetPrivateProfileStringA("d3d12on11", key, def, buf, sizeof(buf), ini.c_str());
    return buf;
}

static DWORD ParseHotReloadInterval(const std::string& value, bool& valid) {
    valid = false;
    if (value.empty()) return 750;
    for (unsigned char ch : value) {
        if (ch < '0' || ch > '9') return 750;
    }
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
    if (!end || *end || parsed < 50 || parsed > 60000) return 750;
    valid = true;
    return static_cast<DWORD>(parsed);
}

static bool ParseHex64(const std::string& text, uint64_t& out) {
    return d3d12on11::diag_config::ParseHex64(text, out);
}

void LoadConfig(HMODULE self) {
    char path[MAX_PATH] = {};
    GetModuleFileNameA(self, path, MAX_PATH);
    std::string p = path;
    size_t slash = p.find_last_of("\\/");
    g_cfg.baseDir = slash == std::string::npos ? "." : p.substr(0, slash);
    LogModuleFingerprint("d3d12", self);
    std::string ini = g_cfg.baseDir + "\\d3d12on11.ini";
    if (GetFileAttributesA(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const std::string patchIni = g_cfg.baseDir + "\\D3D12On11Patch\\d3d12on11.ini";
        if (GetFileAttributesA(patchIni.c_str()) != INVALID_FILE_ATTRIBUTES)
            ini = patchIni;
    }
    auto rel = [&](const std::string& v) { return (v.size() > 1 && v[1] == ':') ? v : g_cfg.baseDir + "\\" + v; };

    g_cfg.log = EnvOr("D3D12ON11_LOG", IniStr(ini, "log", "1")) != "0";
    g_cfg.debugLayer = EnvOr("D3D12ON11_DEBUG", IniStr(ini, "debug", "0")) == "1";
    g_cfg.diagnosticCapabilities = EnvOr("D3D12ON11_DIAGNOSTIC_CAPABILITIES",
        IniStr(ini, "diagnostic_capabilities", "0")) == "1";
    g_cfg.traceCallers = EnvOr("D3D12ON11_TRACE_CALLERS",
        IniStr(ini, "trace_callers", "0")) == "1";
    g_cfg.diagnosticRenderTrace = EnvOr("D3D12ON11_DIAGNOSTIC_RENDER_TRACE",
        IniStr(ini, "diagnostic_render_trace", "0")) == "1";
    g_cfg.crashDiagnostics = EnvOr("D3D12ON11_CRASH_DIAGNOSTICS",
        IniStr(ini, "crash_diagnostics", "0")) == "1";
    g_cfg.experimentFailOnMissingShader = EnvOr("D3D12ON11_EXPERIMENT_FAIL_ON_MISSING_SHADER",
        IniStr(ini, "experiment_fail_on_missing_shader", "0")) == "1";
    g_cfg.hotReloadEnabled = EnvOr("D3D12ON11_HOTRELOAD_ENABLED",
        IniStr(ini, "hot_reload_enabled", "0")) == "1";
    const std::string hotReloadInterval = EnvOr(
        "D3D12ON11_HOTRELOAD_INTERVAL_MS", IniStr(ini, "hot_reload_interval_ms", "750"));
    bool hotReloadIntervalValid = false;
    g_cfg.hotReloadIntervalMs = ParseHotReloadInterval(hotReloadInterval, hotReloadIntervalValid);
    if (!hotReloadIntervalValid)
        Log("Config hot-reload interval invalid; using default 750ms");
    g_cfg.skipShaderPairEnabled = false;
    g_cfg.skipShaderPairVs = 0;
    g_cfg.skipShaderPairPs = 0;
    const std::string skipPair = EnvOr("D3D12ON11_SKIP_SHADER_PAIR",
        IniStr(ini, "skip_shader_pair", ""));
    if (!skipPair.empty()) {
        const auto sep = skipPair.find(':');
        uint64_t vsHash = 0, psHash = 0;
        if (sep != std::string::npos &&
            ParseHex64(skipPair.substr(0, sep), vsHash) &&
            ParseHex64(skipPair.substr(sep + 1), psHash)) {
            g_cfg.skipShaderPairVs = vsHash;
            g_cfg.skipShaderPairPs = psHash;
            g_cfg.skipShaderPairEnabled = true;
            Log("Forced shader-pair skip enabled vs=%s ps=%s",
                Hex64(vsHash).c_str(), Hex64(psHash).c_str());
        } else {
            Log("D3D12ON11_SKIP_SHADER_PAIR malformed, ignoring: %s", skipPair.c_str());
        }
    }
    // --- MVP draw-audit + trio condiviso: configurazione indipendente, letta una sola volta qui ---
    const std::string targetTrio = EnvOr("D3D12ON11_DIAG_TARGET_PAIR",
        IniStr(ini, "diag_target_pair", ""));
    if (!targetTrio.empty()) {
        uint64_t vs = 0, ps0 = 0, ps1 = 0;
        if (d3d12on11::diag_config::ParseDiagTargetTrio(targetTrio, vs, ps0, ps1)) {
            g_cfg.diagTargetVs = vs;
            g_cfg.diagTargetPs0 = ps0;
            g_cfg.diagTargetPs1 = ps1;
            Log("Diag target trio overridden vs=%s ps0=%s ps1=%s",
                Hex64(vs).c_str(), Hex64(ps0).c_str(), Hex64(ps1).c_str());
        } else {
            Log("D3D12ON11_DIAG_TARGET_PAIR malformed, keeping default trio: %s",
                targetTrio.c_str());
        }
    }
    g_cfg.diagAuditEnabled = EnvOr("D3D12ON11_DIAG_AUDIT_ENABLED",
        IniStr(ini, "diag_audit_enabled", "0")) == "1";
    g_cfg.diagAuditEventCap = 64;
    const std::string auditCap = EnvOr("D3D12ON11_DIAG_AUDIT_CAP",
        IniStr(ini, "diag_audit_cap", ""));
    if (!auditCap.empty()) {
        UINT cap = 64;
        if (d3d12on11::diag_config::ParseDiagAuditCap(auditCap, cap)) {
            g_cfg.diagAuditEventCap = cap;
        } else {
            Log("D3D12ON11_DIAG_AUDIT_CAP malformed, using default cap=64: %s",
                auditCap.c_str());
        }
    }
    if (g_cfg.diagAuditEnabled)
        Log("Diag shader-pair audit enabled vs=%s ps0=%s ps1=%s cap=%u",
            Hex64(g_cfg.diagTargetVs).c_str(), Hex64(g_cfg.diagTargetPs0).c_str(),
            Hex64(g_cfg.diagTargetPs1).c_str(), g_cfg.diagAuditEventCap);
    // --- fine MVP draw-audit + trio condiviso ---
    g_cfg.dumpShaders = EnvOr("D3D12ON11_DUMP_SHADERS", IniStr(ini, "dump_shaders", "1")) != "0";
    g_cfg.overridesDir = rel(EnvOr("D3D12ON11_OVERRIDES", IniStr(ini, "overrides", "d3d12on11\\overrides")));
    g_cfg.dumpDir = rel(EnvOr("D3D12ON11_DUMP", IniStr(ini, "dump", "d3d12on11\\dump")));
    const std::string bindingMap = EnvOr("D3D12ON11_BINDING_MAP", IniStr(ini, "binding_map", ""));
    if (!bindingMap.empty()) {
        g_cfg.bindingMapPath = rel(bindingMap);
        std::vector<uint8_t> bytes;
        if (ReadFileBytes(g_cfg.bindingMapPath, bytes)) {
            const std::string contents(bytes.begin(), bytes.end());
            const std::regex entry("\"([btsu]):([0-9]+):([0-9]+)\"\\s*:\\s*([0-9]+)");
            for (std::sregex_iterator it(contents.begin(), contents.end(), entry), end; it != end; ++it) {
                const auto& match = *it;
                g_cfg.bindingMap[match[1].str() + ":" + match[2].str() + ":" + match[3].str()] =
                    static_cast<UINT>(std::stoul(match[4].str()));
            }
            Log("Loaded %zu register binding overrides from %s", g_cfg.bindingMap.size(), g_cfg.bindingMapPath.c_str());
        } else {
            Log("Configured binding map could not be read: %s", g_cfg.bindingMapPath.c_str());
        }
    }
    std::string sm = EnvOr("D3D12ON11_SHADER_MODEL", IniStr(ini, "shader_model", "5_1"));
    g_cfg.shaderModel = sm == "5_0" ? 0x50 : sm == "6_0" ? 0x60 : sm == "6_1" ? 0x61 : sm == "6_2" ? 0x62
                       : sm == "6_3" ? 0x63 : sm == "6_4" ? 0x64 : sm == "6_5" ? 0x65 : sm == "6_6" ? 0x66
                       : sm == "6_7" ? 0x67 : 0x51;
    Log("=== D3D12On11 diagnostic session ===");
    Log("Config ini=%s log=%u debug-layer=%u advertised-shader-model=%u_%u",
        ini.c_str(), g_cfg.log, g_cfg.debugLayer, g_cfg.shaderModel >> 4, g_cfg.shaderModel & 0xf);
    Log("Config diagnostic-capabilities=%u%s", g_cfg.diagnosticCapabilities,
        g_cfg.diagnosticCapabilities ? " (UNSAFE: reports selected capabilities not fully implemented by D3D11 proxy)" : "");
    Log("Config caller-trace=%u", g_cfg.traceCallers);
    Log("Config diagnostic-render-trace=%u", g_cfg.diagnosticRenderTrace);
    Log("Config crash-diagnostics=%u", g_cfg.crashDiagnostics);
    Log("Config experiment-fail-on-missing-shader=%u", g_cfg.experimentFailOnMissingShader);
    Log("Config shader-hot-reload=%u interval-ms=%lu",
        g_cfg.hotReloadEnabled, static_cast<unsigned long>(g_cfg.hotReloadIntervalMs));
    Log("Config shader-dump=%u dump-dir=%s overrides-dir=%s binding-map=%s entries=%zu",
        g_cfg.dumpShaders, g_cfg.dumpDir.c_str(), g_cfg.overridesDir.c_str(),
        g_cfg.bindingMapPath.empty() ? "(none)" : g_cfg.bindingMapPath.c_str(), g_cfg.bindingMap.size());
    Log("Note: DXIL is not compiled by the proxy; a matching SM5 .cso override is required.");

    auto& stats = TraceStats();
    const uint64_t now = GetTickCount64();
    stats.startTickMs.store(now, std::memory_order_relaxed);
    stats.lastApiTickMs.store(now, std::memory_order_relaxed);
    if (g_cfg.diagnosticRenderTrace) {
        try {
            std::thread([] {
                for (;;) {
                    Sleep(2000);
                    auto& s = TraceStats();
                    const uint64_t tick = GetTickCount64();
                    const uint64_t start = s.startTickMs.load(std::memory_order_relaxed);
                    const uint64_t lastTick = s.lastApiTickMs.load(std::memory_order_relaxed);
                    const char* lastApi = s.lastApiName.load(std::memory_order_relaxed);
                    Log("[RENDER_TRACE] [HEARTBEAT] tid=%lu up=%llums last-api=%s(tid=%lu,ago=%llums) "
                        "exec=%llu sig=%llu wait=%llu wctx=%llu(fail=%llu,max-spin=%llu) "
                        "swap=%llu present=%llu pso(G=%llu,C=%llu,last=%016llx) "
                        "draw(ok=%llu,rtv=%llu,bb=%llu,nullrtv=%llu,skip-pso=%llu,skip-vs=%llu,"
                        "skip-other=%llu,skip-vb=%llu,skip-ib=%llu,skip-map=%llu,missing-vb=%llu,missing-ib=%llu) "
                        "disp(ok=%llu,skip-pso=%llu,skip-cs=%llu) placed(ok=%llu,ovl=%llu,rel=%llu,live=%lld) heap_live=%d",
                        GetCurrentThreadId(),
                        static_cast<unsigned long long>(tick - start),
                        lastApi ? lastApi : "none",
                        s.lastApiTid.load(std::memory_order_relaxed),
                        static_cast<unsigned long long>(tick >= lastTick ? tick - lastTick : 0),
                        static_cast<unsigned long long>(s.execCmdLists.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.signalCount.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.waitCount.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.waitCtxCalls.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.waitCtxFail.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.waitCtxMaxSpins.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.swapChainCreated.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.presentCount.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.psoGraphics.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.psoCompute.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.lastPsoHash.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawExec.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawWithRtv.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawWithBackbuffer.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawNullRtv.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawSkipNoPso.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawSkipPlaceholderVs.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawSkipPlaceholderOther.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawSkipNoVb.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawSkipNoIb.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawSkipMapFail.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawMissingVb.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.drawMissingIb.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.dispatchExec.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.dispatchSkipNoPso.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.dispatchSkipPlaceholderCs.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.placedOk.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.placedOverlap.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(s.placedReleased.load(std::memory_order_relaxed)),
                        static_cast<long long>(s.placedLive.load(std::memory_order_relaxed)),
                        g_liveDescriptorHeaps.load(std::memory_order_relaxed));
                    DumpShaderUseSummary();
                }
            }).detach();
        } catch (const std::system_error& error) {
            Log("Could not start render-trace heartbeat: %s", error.what());
        }
    }
}

RenderTraceStats& TraceStats() {
    static RenderTraceStats stats;
    return stats;
}

void TraceApi(const char* apiName) {
    if (!Cfg().diagnosticRenderTrace || !apiName) return;
    auto& stats = TraceStats();
    stats.lastApiName.store(apiName, std::memory_order_relaxed);
    stats.lastApiTickMs.store(GetTickCount64(), std::memory_order_relaxed);
    stats.lastApiTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
}

void RecordDrawShaderUse(uint64_t vsHash, uint64_t psHash, uint64_t gsHash,
    uint64_t hsHash, uint64_t dsHash, UINT missingStageMask,
    bool hasGraphicsPipeline, bool skipped, bool backbuffer,
    uint64_t executionCount) {
    if (!Cfg().diagnosticRenderTrace) return;
    const uint64_t presentCall =
        TraceStats().presentCount.load(std::memory_order_relaxed);
    d3d12on11::ShaderUseKey key;
    key.vsHash = vsHash;
    key.psHash = psHash;
    key.gsHash = gsHash;
    key.hsHash = hsHash;
    key.dsHash = dsHash;
    key.missingStageMask = missingStageMask;
    key.hasGraphicsPipeline = hasGraphicsPipeline;
    key.skipped = skipped;
    key.backbuffer = backbuffer;
    g_shaderUseLedger.Record(key, presentCall, executionCount);
}

void RecordComputeShaderUse(uint64_t csHash, UINT missingStageMask, bool skipped,
    uint64_t executionCount) {
    if (!Cfg().diagnosticRenderTrace) return;
    const uint64_t presentCall =
        TraceStats().presentCount.load(std::memory_order_relaxed);
    d3d12on11::ShaderUseKey key;
    key.compute = true;
    key.csHash = csHash;
    key.missingStageMask = missingStageMask;
    key.skipped = skipped;
    g_shaderUseLedger.Record(key, presentCall, executionCount);
}

void DumpShaderUseSummary() {
    if (!Cfg().diagnosticRenderTrace) return;
    constexpr size_t maxLoggedGroups = 64;
    const auto snapshot = g_shaderUseLedger.TakeSnapshot(maxLoggedGroups);
    if (!snapshot.totalDraws && !snapshot.totalDispatches) return;

    const uint64_t presentCall =
        TraceStats().presentCount.load(std::memory_order_relaxed);
    Log("[SHADER_USE_SUMMARY] window=since_previous_heartbeat "
        "present_calls_process_wide=%llu draw_commands=%llu dispatch_commands=%llu "
        "groups=%zu omitted_groups=%llu omitted_draw_commands=%llu "
        "omitted_dispatch_commands=%llu overflow_draw_commands=%llu "
        "overflow_dispatch_commands=%llu",
        static_cast<unsigned long long>(presentCall),
        static_cast<unsigned long long>(snapshot.totalDraws),
        static_cast<unsigned long long>(snapshot.totalDispatches),
        snapshot.entries.size(),
        static_cast<unsigned long long>(snapshot.omittedGroups),
        static_cast<unsigned long long>(snapshot.omittedDraws),
        static_cast<unsigned long long>(snapshot.omittedDispatches),
        static_cast<unsigned long long>(snapshot.overflowDraws),
        static_cast<unsigned long long>(snapshot.overflowDispatches));

    for (const auto& entry : snapshot.entries) {
        if (entry.key.compute) {
            Log("[COMPUTE_SHADER_USE] outcome=%s cs=%016llx missing_mask=0x%02x "
                "dispatch_commands=%llu first_observed_present_count_process_wide=%llu "
                "last_observed_present_count_process_wide=%llu",
                entry.key.skipped ? "skipped" : "executed",
                static_cast<unsigned long long>(entry.key.csHash),
                entry.key.missingStageMask,
                static_cast<unsigned long long>(entry.count.executions),
                static_cast<unsigned long long>(entry.count.firstPresentCall),
                static_cast<unsigned long long>(entry.count.lastPresentCall));
        } else {
            Log("[DRAW_SHADER_USE] outcome=%s vs=%016llx ps=%016llx gs=%016llx "
                "hs=%016llx ds=%016llx missing_mask=0x%02x "
                "graphics_pso_bound=%u rtv_is_backbuffer=%u draw_commands=%llu "
                "first_observed_present_count_process_wide=%llu "
                "last_observed_present_count_process_wide=%llu",
                entry.key.skipped ? "skipped" : "executed",
                static_cast<unsigned long long>(entry.key.vsHash),
                static_cast<unsigned long long>(entry.key.psHash),
                static_cast<unsigned long long>(entry.key.gsHash),
                static_cast<unsigned long long>(entry.key.hsHash),
                static_cast<unsigned long long>(entry.key.dsHash),
                entry.key.missingStageMask,
                entry.key.hasGraphicsPipeline ? 1u : 0u,
                entry.key.backbuffer ? 1u : 0u,
                static_cast<unsigned long long>(entry.count.executions),
                static_cast<unsigned long long>(entry.count.firstPresentCall),
                static_cast<unsigned long long>(entry.count.lastPresentCall));
        }
    }
}

void DumpRecentShaderUseEvents(uint64_t readbackPresentCount) {
    if (!Cfg().diagnosticRenderTrace) return;

    constexpr size_t maxLoggedEvents = d3d12on11::ShaderUseEventRing::Capacity;
    const auto events = g_shaderUseLedger.RecentEvents(maxLoggedEvents);
    const uint64_t presentCallsReturned =
        TraceStats().presentCount.load(std::memory_order_relaxed);
    Log("[SHADER_USE_RECENT] readback_present_count=%llu "
        "present_calls_returned=%llu record_events=%zu first_ordinal=%llu "
        "last_ordinal=%llu capacity=%zu gpu_completion=not_waited",
        static_cast<unsigned long long>(readbackPresentCount),
        static_cast<unsigned long long>(presentCallsReturned),
        events.size(),
        static_cast<unsigned long long>(events.empty() ? 0 : events.front().ordinal),
        static_cast<unsigned long long>(events.empty() ? 0 : events.back().ordinal),
        maxLoggedEvents);

    for (const auto& event : events) {
        const auto& key = event.key;
        if (key.compute) {
            Log("[SHADER_USE_EVENT] ordinal=%llu observed_present_calls_returned=%llu "
                "kind=dispatch outcome=%s execution_count=%llu cs=%016llx "
                "missing_mask=0x%02x",
                static_cast<unsigned long long>(event.ordinal),
                static_cast<unsigned long long>(event.presentCall),
                key.skipped ? "skipped" : "executed",
                static_cast<unsigned long long>(event.executionCount),
                static_cast<unsigned long long>(key.csHash),
                key.missingStageMask);
        } else {
            Log("[SHADER_USE_EVENT] ordinal=%llu observed_present_calls_returned=%llu "
                "kind=draw outcome=%s execution_count=%llu vs=%016llx ps=%016llx "
                "gs=%016llx hs=%016llx ds=%016llx missing_mask=0x%02x "
                "graphics_pso_bound=%u rtv_is_backbuffer=%u",
                static_cast<unsigned long long>(event.ordinal),
                static_cast<unsigned long long>(event.presentCall),
                key.skipped ? "skipped" : "executed",
                static_cast<unsigned long long>(event.executionCount),
                static_cast<unsigned long long>(key.vsHash),
                static_cast<unsigned long long>(key.psHash),
                static_cast<unsigned long long>(key.gsHash),
                static_cast<unsigned long long>(key.hsHash),
                static_cast<unsigned long long>(key.dsHash),
                key.missingStageMask,
                key.hasGraphicsPipeline ? 1u : 0u,
                key.backbuffer ? 1u : 0u);
        }
    }
}

void Log(const char* fmt, ...) {
    if (!g_cfg.log) return;
    std::lock_guard<std::mutex> l(g_logMu);
    if (!g_logFile) {
        g_logPath = g_cfg.baseDir + "\\d3d12on11.log";
        g_logFile = fopen(g_logPath.c_str(), "w");
        if (!g_logFile) {
            char tempPath[MAX_PATH] = {};
            const DWORD length = GetTempPathA(ARRAYSIZE(tempPath), tempPath);
            if (length && length < ARRAYSIZE(tempPath)) {
                char fallbackPath[MAX_PATH] = {};
                const int written = snprintf(fallbackPath, ARRAYSIZE(fallbackPath),
                    "%sd3d12on11_%lu.log", tempPath, GetCurrentProcessId());
                if (written > 0 && static_cast<size_t>(written) < ARRAYSIZE(fallbackPath)) {
                    g_logPath = fallbackPath;
                    g_logFile = fopen(g_logPath.c_str(), "w");
                }
            }
        }
        if (!g_logFile) {
            if (!g_logOpenFailureReported) {
                OutputDebugStringA("d3d12on11: unable to open log beside the proxy or in the temp directory\n");
                g_logOpenFailureReported = true;
            }
            return;
        }
        if (g_cfg.diagnosticRenderTrace)
            fprintf(g_logFile, "Log file: %s [tid=%lu]\n", g_logPath.c_str(), GetCurrentThreadId());
        else
            fprintf(g_logFile, "Log file: %s\n", g_logPath.c_str());
    }
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_logFile, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    if (g_cfg.diagnosticRenderTrace)
        fprintf(g_logFile, "[tid=%lu] ", GetCurrentThreadId());
    va_list ap; va_start(ap, fmt);
    vfprintf(g_logFile, fmt, ap);
    va_end(ap);
    fputc('\n', g_logFile);
    fflush(g_logFile);
}

void Unimpl(const char* name) {
    static std::mutex m;
    static std::set<std::string> seen;
    std::lock_guard<std::mutex> l(m);
    if (seen.insert(name).second) Log("UNIMPL %s", name);
}

// ------------------------------------------------------------------ utilita' varie
UINT64 AlignUp(UINT64 v, UINT64 a) { return (v + a - 1) / a * a; }

uint64_t Fnv1a64(const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}
std::string Hex64(uint64_t v) { char b[32]; snprintf(b, sizeof(b), "%016llx", (unsigned long long)v); return b; }

bool Sha256Hex(const void* data, size_t size, std::string& result) {
    result.clear();
    if ((!data && size) || size > static_cast<size_t>(std::numeric_limits<ULONG>::max()))
        return false;

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD objectSize = 0;
    DWORD hashSize = 0;
    DWORD bytesReturned = 0;
    std::vector<uint8_t> hashObject;
    std::array<uint8_t, 32> digest{};
    NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    if (!BCRYPT_SUCCESS(status)) return false;

    status = BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
        reinterpret_cast<PUCHAR>(&objectSize), sizeof(objectSize), &bytesReturned, 0);
    if (BCRYPT_SUCCESS(status)) {
        status = BCryptGetProperty(algorithm, BCRYPT_HASH_LENGTH,
            reinterpret_cast<PUCHAR>(&hashSize), sizeof(hashSize), &bytesReturned, 0);
    }
    if (BCRYPT_SUCCESS(status) && hashSize == digest.size()) {
        hashObject.resize(objectSize);
        status = BCryptCreateHash(algorithm, &hash, hashObject.data(), objectSize, nullptr, 0, 0);
    } else if (BCRYPT_SUCCESS(status)) {
        status = STATUS_INVALID_PARAMETER;
    }
    if (BCRYPT_SUCCESS(status) && size) {
        status = BCryptHashData(hash, const_cast<PUCHAR>(static_cast<const UCHAR*>(data)),
            static_cast<ULONG>(size), 0);
    }
    if (BCRYPT_SUCCESS(status)) {
        status = BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
    }
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!BCRYPT_SUCCESS(status)) return false;

    static constexpr char hex[] = "0123456789abcdef";
    result.reserve(digest.size() * 2);
    for (uint8_t byte : digest) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 0x0f]);
    }
    return true;
}

void LogModuleFingerprint(const char* role, HMODULE module) {
    if (!role || !module) {
        Log("MODULE_FINGERPRINT_FAILED role=%s reason=invalid-module", role ? role : "(null)");
        return;
    }

    char path[MAX_PATH] = {};
    const DWORD pathLength = GetModuleFileNameA(module, path, ARRAYSIZE(path));
    if (!pathLength || pathLength >= ARRAYSIZE(path)) {
        Log("MODULE_FINGERPRINT_FAILED role=%s reason=module-path-error win32=%lu",
            role, GetLastError());
        return;
    }

    std::vector<uint8_t> image;
    if (!ReadFileBytes(path, image)) {
        Log("MODULE_FINGERPRINT_FAILED role=%s path=%s reason=read-failed win32=%lu",
            role, path, GetLastError());
        return;
    }

    std::string digest;
    if (!Sha256Hex(image.data(), image.size(), digest)) {
        Log("MODULE_FINGERPRINT_FAILED role=%s path=%s reason=sha256-failed bytes=%zu",
            role, path, image.size());
        return;
    }
    Log("MODULE_FINGERPRINT role=%s path=%s bytes=%zu sha256=%s",
        role, path, image.size(), digest.c_str());
}

UINT MapRegister(char kind, UINT space, UINT reg) {
    if (!space) return reg;
    const std::string key = std::string(1, kind) + ":" + std::to_string(space) + ":" + std::to_string(reg);
    auto it = Cfg().bindingMap.find(key);
    if (it != Cfg().bindingMap.end()) return it->second;
    Log("No binding-map entry for %s; using register %u (possible collision)", key.c_str(), reg);
    return reg;
}

bool ReadFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return false; }
    out.resize((size_t)n);
    size_t rd = n ? fread(out.data(), 1, (size_t)n, f) : 0;
    fclose(f);
    return rd == (size_t)n;
}
void MakeDirs(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur += path[i];
        if ((path[i] == '\\' || path[i] == '/') && cur.size() > 3) _mkdir(cur.c_str());
    }
    _mkdir(path.c_str());
}
bool WriteFileBytes(const std::string& path, const void* data, size_t len) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    fwrite(data, 1, len, f);
    fclose(f);
    return true;
}

// ------------------------------------------------------------------ container DXBC
DxbcInfo InspectContainer(const void* data, size_t len) {
    DxbcInfo r;
    const uint8_t* b = (const uint8_t*)data;
    if (len < 32 || memcmp(b, "DXBC", 4) != 0) return r;
    r.isDxbc = true;
    uint32_t chunks; memcpy(&chunks, b + 28, 4);
    if (chunks > 64 || 32 + chunks * 4 > len) return r;
    for (uint32_t i = 0; i < chunks; ++i) {
        uint32_t off; memcpy(&off, b + 32 + i * 4, 4);
        if (off + 8 > len) continue;
        const char* cc = (const char*)b + off;
        if (!memcmp(cc, "DXIL", 4) || !memcmp(cc, "ILDB", 4)) r.hasDxil = true;
        if (!memcmp(cc, "SHDR", 4) || !memcmp(cc, "SHEX", 4)) {
            r.hasLegacy = true;
            if (off + 12 <= len) {
                uint32_t ver; memcpy(&ver, b + off + 8, 4);
                r.versionMajor = (ver >> 4) & 0xF; r.versionMinor = ver & 0xF;
            }
        }
        if (!memcmp(cc, "RTS0", 4)) r.hasRts0 = true;
    }
    return r;
}

// ------------------------------------------------------------------ formati DXGI
FormatInfo GetFormatInfo(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: return {128, 1, 1};
    case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT: return {96, 1, 1};
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: return {64, 1, 1};
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM: return {32, 1, 1};
    case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM: return {16, 1, 1};
    case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_A8_UNORM: return {8, 1, 1};
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM: return {64, 4, 4};
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB: return {128, 4, 4};
    default: return {0, 1, 1};
    }
}

// ------------------------------------------------------------------ registro indirizzi virtuali GPU
static std::mutex g_vaMu;
static std::map<UINT64, std::pair<UINT64, Resource*>> g_va;   // base -> (size, risorsa)
static UINT64 g_nextVa = 0x100000000ull;

UINT64 AllocVA(UINT64 size, Resource* r) {
    std::lock_guard<std::mutex> l(g_vaMu);
    UINT64 base = g_nextVa;
    g_nextVa += AlignUp(size ? size : 1, 0x10000) + 0x10000;
    g_va[base] = {size, r};
    return base;
}
void FreeVA(UINT64 va) { std::lock_guard<std::mutex> l(g_vaMu); g_va.erase(va); }
Resource* ResolveVA(UINT64 va, UINT64* offset) {
    std::lock_guard<std::mutex> l(g_vaMu);
    auto it = g_va.upper_bound(va);
    if (it == g_va.begin()) return nullptr;
    --it;
    if (va >= it->first + std::max<UINT64>(it->second.first, 1)) return nullptr;
    if (offset) *offset = va - it->first;
    return it->second.second;
}

// ------------------------------------------------------------------ registro descriptor heap (handle GPU)
static std::mutex g_hpMu;
static std::map<UINT64, DescriptorHeap*> g_heaps;
static std::map<SIZE_T, DescriptorHeap*> g_cpuHeaps;
static UINT64 g_nextGpu = 0x1000;

DescriptorHeap::DescriptorHeap(Device* d, const D3D12_DESCRIPTOR_HEAP_DESC& x)
    : Stub_ID3D12DescriptorHeap(d), hd(x), items(x.NumDescriptors) {
    std::lock_guard<std::mutex> l(g_hpMu);
    g_cpuHeaps[(SIZE_T)items.data()] = this;
    if (x.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
        gpuBase = g_nextGpu;
        g_nextGpu += AlignUp((UINT64)(x.NumDescriptors + 1) * kDescStride, 0x1000);
        g_heaps[gpuBase] = this;
    }
    g_liveDescriptorHeaps.fetch_add(1, std::memory_order_relaxed);
}
DescriptorHeap::~DescriptorHeap() {
    std::lock_guard<std::mutex> l(g_hpMu);
    if (gpuBase) g_heaps.erase(gpuBase);
    g_cpuHeaps.erase((SIZE_T)items.data());
    g_liveDescriptorHeaps.fetch_sub(1, std::memory_order_relaxed);
}
DescriptorHeap* FindHeapByGpu(UINT64 p, UINT* index) {
    if (!p) return nullptr;
    std::lock_guard<std::mutex> l(g_hpMu);
    auto it = g_heaps.upper_bound(p);
    if (it == g_heaps.begin()) return nullptr;
    --it;
    UINT64 idx = (p - it->first) / kDescStride;
    if (idx >= it->second->items.size()) return nullptr;
    if (index) *index = (UINT)idx;
    return it->second;
}

DescriptorHeap* FindHeapByCpu(SIZE_T p, UINT* index) {
    std::lock_guard<std::mutex> l(g_hpMu);
    auto it = g_cpuHeaps.upper_bound(p);
    if (it == g_cpuHeaps.begin()) return nullptr;
    --it;
    const SIZE_T base = it->first;
    const SIZE_T bytes = it->second->items.size() * sizeof(Descriptor);
    if (p < base || p - base >= bytes || (p - base) % sizeof(Descriptor) != 0) return nullptr;
    if (index) *index = static_cast<UINT>((p - base) / sizeof(Descriptor));
    return it->second;
}

void ClearBackbufferDescriptors(Device* device) {
    std::lock_guard<std::mutex> lock(g_hpMu);
    for (auto& entry : g_cpuHeaps) {
        DescriptorHeap* heap = entry.second;
        if (heap->dev != device) continue;
        for (auto& descriptor : heap->items)
            if (descriptor.res && descriptor.res->backbuffer) descriptor = {};
    }
}
