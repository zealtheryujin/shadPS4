// SPDX-License-Identifier: GPL-2.0-or-later
// vulkan-1.dll proxy that adds NVIDIA DLSS Frame Generation (through Streamline) to shadPS4.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

HMODULE g_self{};
HMODULE g_real{};
HMODULE g_interposer{};
std::wstring g_dir;
FILE* g_log{};
std::recursive_mutex g_mutex;
std::recursive_timed_mutex g_present_mutex;

struct Settings {
    bool enabled = true;
    int generated_frames = 1;
    bool only_generated = false;
    bool verbose = false;
} g_cfg;

PFN_vkGetInstanceProcAddr real_gipa{};
PFN_vkGetDeviceProcAddr real_gdpa{};
PFN_vkGetInstanceProcAddr sl_gipa{};
PFN_vkGetDeviceProcAddr sl_gdpa{};

#define SL_CORE(X)                                                                                 \
    X(slInit) X(slShutdown) X(slIsFeatureSupported) X(slGetFeatureRequirements)                    \
    X(slGetFeatureFunction) X(slGetNewFrameToken) X(slSetConstants) X(slSetTagForFrame)
#define DECLARE(name) PFun_##name* p_##name{};
SL_CORE(DECLARE)
#undef DECLARE

PFun_slDLSSGGetState* p_slDLSSGGetState{};
PFun_slDLSSGSetOptions* p_slDLSSGSetOptions{};
PFun_slReflexSleep* p_slReflexSleep{};
PFun_slReflexSetOptions* p_slReflexSetOptions{};
PFun_slPCLSetMarker* p_slPCLSetMarker{};

#define DEVICE_FUNCS(X)                                                                            \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory)         \
    X(vkFreeMemory) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView)                \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers)                     \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdPipelineBarrier)                          \
    X(vkCmdClearColorImage) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkDeviceWaitIdle)                \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkQueuePresentKHR)                          \
    X(vkAcquireNextImageKHR) X(vkDestroyDevice)

struct Guide {
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
    VkFormat format{};
};

constexpr VkImageUsageFlags GuideUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

struct State {
    bool init_done = false;
    bool sl_ready = false;
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    uint32_t queue_family{};
    bool supported = false;

    VkExtent2D extent{};
    VkFormat swapchain_format{};
    VkExtent2D guide_extent{};
    Guide depth;
    Guide motion;
    bool guides_ready = false;

    bool want_on = true;
    bool is_on = false;
    uint32_t generating = 0;
    bool reset = true;
    bool memory_low = false;
    ULONGLONG memory_checked = 0;
    ULONGLONG first_present = 0;
    int key_down = 0;
    uint32_t frame_index = 0;
    sl::FrameToken* token{};
    bool slept = false;

    uint32_t presents = 0;
    uint64_t shown = 0;
    uint32_t reports = 0;
    uint32_t min_dimension = 0;
    uint32_t max_generated = 1;
    LARGE_INTEGER report_time{};

#define DECLARE(name) PFN_##name name{};
    DEVICE_FUNCS(DECLARE)
#undef DECLARE
} g;

const sl::ViewportHandle g_viewport{0u};

// The only functions Streamline has to see (sl_hooks.h). It also wraps some that a game calls from
// several threads all the time, such as vkCmdBindPipeline, and those must go straight to the driver.
bool NeedsStreamline(const char* name) {
    static constexpr std::array<std::string_view, 8> names{
        "vkQueuePresentKHR",       "vkCreateSwapchainKHR",  "vkDestroySwapchainKHR",
        "vkGetSwapchainImagesKHR", "vkAcquireNextImageKHR", "vkDeviceWaitIdle",
        "vkCreateWin32SurfaceKHR", "vkDestroySurfaceKHR"};
    return std::find(names.begin(), names.end(), name) != names.end();
}

void Log(const char* fmt, ...) {
    if (!g_log) {
        return;
    }
    static std::mutex mutex;
    std::scoped_lock lock{mutex};
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d  ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    vfprintf(g_log, fmt, args);
    va_end(args);
    fputc('\n', g_log);
    fflush(g_log);
}

// Writes where a thread is, as module + offset, so that a log is enough to find a crash or a hang.
void LogStack(CONTEXT context) {
    for (int i = 0; i < 24 && context.Rip; ++i) {
        HMODULE module{};
        wchar_t path[MAX_PATH] = L"?";
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(context.Rip), &module);
        if (module) {
            GetModuleFileNameW(module, path, MAX_PATH);
        }
        const wchar_t* slash = wcsrchr(path, L'\\');
        Log("    %ls + 0x%llx", slash ? slash + 1 : path,
            context.Rip - reinterpret_cast<DWORD64>(module));
        DWORD64 base = 0;
        if (auto* function = RtlLookupFunctionEntry(context.Rip, &base, nullptr)) {
            void* handler = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler,
                             &frame, nullptr);
        } else {
            DWORD64 next = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(context.Rsp), &next,
                                   sizeof(next), nullptr)) {
                break;
            }
            context.Rip = next;
            context.Rsp += sizeof(next);
        }
    }
}

// Counts runs in a row in which a crash or a hang was seen during the first minute. After the first
// one frame generation starts switched off, after the second one Vulkan is not touched at all.
// A run that is simply closed does not count: the Stop button of shadPS4 kills the process.
int g_early_crashes = 0;
std::atomic<bool> g_starting{true};
std::atomic<ULONGLONG> g_crash_time{0};

std::wstring GuardPath() {
    return g_dir + L"dlss_bridge_guard.txt";
}

void WriteGuard(int crashes) {
    if (crashes == 0) {
        DeleteFileW(GuardPath().c_str());
    } else if (FILE* file = _wfopen(GuardPath().c_str(), L"w")) {
        fprintf(file, "crashes %d\n", crashes);
        fclose(file);
    }
}

void ReadGuard() {
    if (FILE* file = _wfopen(GuardPath().c_str(), L"r")) {
        if (fscanf(file, "crashes %d", &g_early_crashes) != 1) {
            g_early_crashes = 0;
        }
        fclose(file);
    }
}

void CountCrash() {
    if (g_starting) {
        WriteGuard(g_early_crashes + 1);
    }
}

LPTOP_LEVEL_EXCEPTION_FILTER g_next_filter{};

void LogException(const char* title, const EXCEPTION_POINTERS* info) {
    const auto* record = info->ExceptionRecord;
    Log("%s 0x%lx, access type %llu, address 0x%llx, thread %lu", title, record->ExceptionCode,
        record->NumberParameters > 1 ? record->ExceptionInformation[0] : 0,
        record->NumberParameters > 1 ? record->ExceptionInformation[1] : 0, GetCurrentThreadId());
    const CONTEXT& c = *info->ContextRecord;
    Log("    rax %llx rbx %llx rcx %llx rdx %llx rsi %llx rdi %llx r8 %llx r9 %llx r10 %llx r12 %llx "
        "r13 %llx r14 %llx r15 %llx",
        c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rsi, c.Rdi, c.R8, c.R9, c.R10, c.R12, c.R13, c.R14, c.R15);
    unsigned char code[48];
    if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(c.Rip - 40), code,
                          sizeof(code), nullptr)) {
        char text[sizeof(code) * 2 + 1];
        for (size_t i = 0; i < sizeof(code); ++i) {
            snprintf(text + i * 2, 3, "%02x", code[i]);
        }
        Log("    code from 40 bytes before: %s", text);
    }
    LogStack(c);
}

LONG WINAPI OnCrash(EXCEPTION_POINTERS* info) {
    static std::atomic<bool> seen{false};
    if (!seen.exchange(true)) {
        LogException("CRASH", info);
        CountCrash();
        g_crash_time = GetTickCount64();
    }
    return g_next_filter ? g_next_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}

// Windows does not reach the filter above from game code, which has no unwind information. This
// handler is kept behind the one of the emulator and so sees only what the emulator did not handle.
LONG CALLBACK OnUnclaimedException(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_STACK_OVERFLOW && code != STATUS_HEAP_CORRUPTION &&
        code != EXCEPTION_BREAKPOINT) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    static std::atomic<int> count{0};
    static std::atomic<int> stops{0};
    if ((code == EXCEPTION_BREAKPOINT ? stops : count).fetch_add(1) < 5) {
        HMODULE module{};
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(info->ContextRecord->Rip), &module);
        const bool fatal = !module || code == STATUS_HEAP_CORRUPTION || code == EXCEPTION_BREAKPOINT;
        LogException(code == EXCEPTION_BREAKPOINT ? "CRASH, the program stopped itself"
                     : !module ? "CRASH in game code"
                     : fatal ? "CRASH, damaged heap"
                             : "exception, maybe harmless",
                     info);
        if (fatal) {
            CountCrash();
            g_crash_time = GetTickCount64();
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void WatchForCrash() {
    const auto previous = SetUnhandledExceptionFilter(OnCrash);
    if (previous != OnCrash) {
        g_next_filter = previous;
    }
    static void* handler = nullptr;
    if (handler) {
        RemoveVectoredExceptionHandler(handler);
    }
    handler = AddVectoredExceptionHandler(0, OnUnclaimedException);
}

struct Activity {
    std::atomic<const char*> call{"start"};
    std::atomic<ULONGLONG> since{0};
    std::atomic<DWORD> thread{0};

    void Enter(const char* name) {
        thread = GetCurrentThreadId();
        call = name;
        since = GetTickCount64();
    }
} g_activity;

DWORD WINAPI WatchForHang(void*) {
    ULONGLONG reported = 0;
    for (int seconds = 1;; ++seconds) {
        Sleep(1000);
        // Others install their handlers during the start, stay the last one.
        if (seconds < 60) {
            WatchForCrash();
        }
        if (seconds <= 30) {
            MEMORYSTATUSEX memory{};
            memory.dwLength = sizeof(memory);
            GlobalMemoryStatusEx(&memory);
            Log("alive %d s, free RAM %llu MB, free RAM and page file %llu MB, last step: %s", seconds,
                memory.ullAvailPhys >> 20, memory.ullAvailPageFile >> 20, g_activity.call.load());
        }
        const ULONGLONG crash_time = g_crash_time;
        if (crash_time != 0 && GetTickCount64() - crash_time > 3000) {
            Log("the program went on after the crash above, it does not count");
            WriteGuard(g_early_crashes);
            g_crash_time = 0;
        }
        const ULONGLONG since = g_activity.since;
        if (since == 0 || since == reported || GetTickCount64() - since < 5000) {
            continue;
        }
        reported = since;
        Log("HANG? no new picture for 5 s, last step: %s, thread %lu", g_activity.call.load(),
            g_activity.thread.load());
        if (std::string_view{g_activity.call.load()}.find("emulator") == std::string_view::npos) {
            CountCrash();
        }
        const HANDLE thread =
            OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_activity.thread);
        CONTEXT context{};
        context.ContextFlags = CONTEXT_FULL;
        if (thread && SuspendThread(thread) != static_cast<DWORD>(-1)) {
            const BOOL ok = GetThreadContext(thread, &context);
            ResumeThread(thread);
            if (ok) {
                LogStack(context);
            }
        }
        if (thread) {
            CloseHandle(thread);
        }
    }
}

const char* ResultName(sl::Result r) {
    switch (r) {
    case sl::Result::eOk:
        return "ok";
    case sl::Result::eErrorDriverOutOfDate:
        return "NVIDIA driver is too old";
    case sl::Result::eErrorOSOutOfDate:
        return "Windows is too old";
    case sl::Result::eErrorOSDisabledHWS:
        return "Hardware-accelerated GPU scheduling is off (Settings > System > Display > Graphics)";
    case sl::Result::eErrorAdapterNotSupported:
    case sl::Result::eErrorNoSupportedAdapterFound:
        return "this GPU does not support DLSS Frame Generation";
    default:
        return "error";
    }
}

bool Check(const char* what, sl::Result r) {
    // Out of video memory is only a warning, the call itself was carried out.
    if (r != sl::Result::eOk && r != sl::Result::eWarnOutOfVRAM) {
        Log("%s failed: %d (%s)", what, static_cast<int>(r), ResultName(r));
        return false;
    }
    return true;
}

void OnStreamlineLog(sl::LogType type, const char* msg) {
    if (type != sl::LogType::eError && !g_cfg.verbose) {
        return;
    }
    std::string text{msg ? msg : ""};
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    Log("[SL %s] %s",
        type == sl::LogType::eError  ? "error"
        : type == sl::LogType::eWarn ? "warn"
                                     : "info",
        text.c_str());
}

void LoadSettings() {
    const std::wstring ini = g_dir + L"dlss_bridge.ini";
    const auto read = [&](const wchar_t* key, int fallback) {
        return static_cast<int>(GetPrivateProfileIntW(L"DLSS", key, fallback, ini.c_str()));
    };
    g_cfg.enabled = read(L"Enabled", 1) != 0;
    g_cfg.generated_frames = read(L"GeneratedFrames", 1);
    g_cfg.only_generated = read(L"ShowOnlyGenerated", 0) != 0;
    g_cfg.verbose = read(L"VerboseLog", 0) != 0;
}

void LoadRealVulkan() {
    if (g_real) {
        return;
    }
    wchar_t path[MAX_PATH];
    const UINT n = GetSystemDirectoryW(path, MAX_PATH);
    const std::wstring full = std::wstring(path, n) + L"\\vulkan-1.dll";
    g_real = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (g_real) {
        real_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            reinterpret_cast<void*>(GetProcAddress(g_real, "vkGetInstanceProcAddr")));
        real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            reinterpret_cast<void*>(GetProcAddress(g_real, "vkGetDeviceProcAddr")));
    }
}

bool StartStreamline() {
    const std::wstring plugin_dir = g_dir + L"dlss";
    const std::wstring path = plugin_dir + L"\\sl.interposer.dll";
    if (!g_interposer) {
        g_interposer = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (!g_interposer) {
        Log("could not load dlss\\sl.interposer.dll (Windows error %lu)", GetLastError());
        return false;
    }
    const auto import = [](const char* name) {
        void* f = reinterpret_cast<void*>(GetProcAddress(g_interposer, name));
        if (!f) {
            Log("sl.interposer.dll has no %s", name);
        }
        return f;
    };
    bool ok = true;
#define IMPORT(name) ok &= (p_##name = reinterpret_cast<PFun_##name*>(import(#name))) != nullptr;
    SL_CORE(IMPORT)
#undef IMPORT
    sl_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(import("vkGetInstanceProcAddr"));
    sl_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(import("vkGetDeviceProcAddr"));
    if (!ok || !sl_gipa || !sl_gdpa) {
        return false;
    }

    const wchar_t* plugin_paths[] = {plugin_dir.c_str()};
    const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
    sl::Preferences pref{};
    pref.logLevel = g_cfg.verbose ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;
    pref.logMessageCallback = OnStreamlineLog;
    pref.pathsToPlugins = plugin_paths;
    pref.numPathsToPlugins = 1;
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking |
                 sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = static_cast<uint32_t>(std::size(features));
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = "1.0.0";
    pref.projectId = "6d1f7f0e-5a0b-4a38-9a53-0c5f3d1f4c77";
    pref.renderAPI = sl::RenderAPI::eVulkan;
    return Check("slInit", p_slInit(pref, sl::kSDKVersion));
}

void EnsureInit() {
    std::scoped_lock lock{g_mutex};
    LoadRealVulkan();
    if (g.init_done) {
        return;
    }
    g.init_done = true;
    LoadSettings();
    if (!g_log) {
        const std::wstring path = g_dir + L"dlss_bridge.log";
        WIN32_FILE_ATTRIBUTE_DATA old{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &old) &&
            old.nFileSizeLow > (1u << 20)) {
            MoveFileExW(path.c_str(), (g_dir + L"dlss_bridge_previous.log").c_str(),
                        MOVEFILE_REPLACE_EXISTING);
        }
        g_log = _wfopen(path.c_str(), L"a");
        CreateThread(nullptr, 0, WatchForHang, nullptr, 0, nullptr);
    }
    ReadGuard();
    SYSTEMTIME now;
    GetLocalTime(&now);
    Log("===== start %04d-%02d-%02d, version 1.0, %d generated frames wanted, %d early crashes before",
        now.wYear, now.wMonth, now.wDay, g_cfg.generated_frames, g_early_crashes);
    if (!g_cfg.enabled) {
        Log("disabled in dlss_bridge.ini, Vulkan is passed through unchanged");
        return;
    }
    if (g_early_crashes > 1) {
        Log("two runs in a row crashed early, DLSS is left out. Delete dlss_bridge_guard.txt to try again");
        return;
    }
    g.sl_ready = StartStreamline();
    g.want_on = true;
    Log(g.sl_ready ? "Streamline started" : "Streamline is not available, running without DLSS");
}

uint32_t FindMemory(uint32_t type_bits) {
    const auto get = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        real_gipa(g.instance, "vkGetPhysicalDeviceMemoryProperties"));
    VkPhysicalDeviceMemoryProperties props;
    get(g.physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) &&
            (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            return i;
        }
    }
    return UINT32_MAX;
}

void DestroyGuide(Guide& guide) {
    if (guide.view) {
        g.vkDestroyImageView(g.device, guide.view, nullptr);
    }
    if (guide.image) {
        g.vkDestroyImage(g.device, guide.image, nullptr);
    }
    if (guide.memory) {
        g.vkFreeMemory(g.device, guide.memory, nullptr);
    }
    guide = {};
}

void DestroyGuides() {
    DestroyGuide(g.depth);
    DestroyGuide(g.motion);
    g.guides_ready = false;
}

bool CreateGuide(Guide& guide, VkFormat format) {
    guide.format = format;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {g.guide_extent.width, g.guide_extent.height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = GuideUsage;
    if (g.vkCreateImage(g.device, &info, nullptr, &guide.image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    g.vkGetImageMemoryRequirements(g.device, guide.image, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = FindMemory(req.memoryTypeBits);
    if (alloc.memoryTypeIndex == UINT32_MAX ||
        g.vkAllocateMemory(g.device, &alloc, nullptr, &guide.memory) != VK_SUCCESS ||
        g.vkBindImageMemory(g.device, guide.image, guide.memory, 0) != VK_SUCCESS) {
        return false;
    }
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = guide.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return g.vkCreateImageView(g.device, &view, nullptr, &guide.view) == VK_SUCCESS;
}

// The game's depth and motion vectors are unknown to the emulator. A flat depth and zero motion
// leave the motion estimation to DLSS-G's own optical flow.
bool CreateGuides(VkQueue queue) {
    DestroyGuides();
    g.guide_extent = {(g.extent.width + 1) / 2, (g.extent.height + 1) / 2};
    if (!CreateGuide(g.depth, VK_FORMAT_R32_SFLOAT) ||
        !CreateGuide(g.motion, VK_FORMAT_R16G16_SFLOAT)) {
        return false;
    }

    VkCommandPool pool{};
    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool_info.queueFamilyIndex = g.queue_family;
    if (g.vkCreateCommandPool(g.device, &pool_info, nullptr, &pool) != VK_SUCCESS) {
        return false;
    }
    VkCommandBuffer cmd{};
    VkCommandBufferAllocateInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cmd_info.commandPool = pool;
    cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmd_info.commandBufferCount = 1;
    bool ok = g.vkAllocateCommandBuffers(g.device, &cmd_info, &cmd) == VK_SUCCESS;
    if (ok) {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        g.vkBeginCommandBuffer(cmd, &begin);
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const auto clear = [&](const Guide& guide, float value) {
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = guide.image;
            barrier.subresourceRange = range;
            g.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                   &barrier);
            const VkClearColorValue color{{value, value, value, value}};
            g.vkCmdClearColorImage(cmd, guide.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color,
                                   1, &range);
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            g.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                   &barrier);
        };
        clear(g.depth, 0.9f);
        clear(g.motion, 0.0f);
        g.vkEndCommandBuffer(cmd);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        ok = g.vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS &&
             g.vkQueueWaitIdle(queue) == VK_SUCCESS;
    }
    g.vkDestroyCommandPool(g.device, pool, nullptr);
    g.guides_ready = ok;
    return ok;
}

sl::Resource MakeResource(const Guide& guide) {
    sl::Resource res{sl::ResourceType::eTex2d, guide.image, guide.memory, guide.view,
                     static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)};
    res.width = g.guide_extent.width;
    res.height = g.guide_extent.height;
    res.nativeFormat = guide.format;
    res.mipLevels = 1;
    res.arrayLayers = 1;
    res.flags = 0;
    res.usage = GuideUsage;
    return res;
}

sl::Constants MakeConstants() {
    constexpr float near_plane = 0.1f;
    constexpr float far_plane = 1000.0f;
    constexpr float fov = 1.0472f;
    const float aspect = static_cast<float>(g.extent.width) / static_cast<float>(g.extent.height);
    const float ys = 1.0f / std::tan(fov * 0.5f);
    const float xs = ys / aspect;
    const float zs = far_plane / (far_plane - near_plane);
    const float zt = -near_plane * zs;

    sl::Constants c{};
    c.cameraViewToClip[0] = {xs, 0, 0, 0};
    c.cameraViewToClip[1] = {0, ys, 0, 0};
    c.cameraViewToClip[2] = {0, 0, zs, 1};
    c.cameraViewToClip[3] = {0, 0, zt, 0};
    c.clipToCameraView[0] = {1 / xs, 0, 0, 0};
    c.clipToCameraView[1] = {0, 1 / ys, 0, 0};
    c.clipToCameraView[2] = {0, 0, 0, 1 / zt};
    c.clipToCameraView[3] = {0, 0, 1, -zs / zt};
    for (sl::float4x4* m : {&c.clipToLensClip, &c.clipToPrevClip, &c.prevClipToClip}) {
        (*m)[0] = {1, 0, 0, 0};
        (*m)[1] = {0, 1, 0, 0};
        (*m)[2] = {0, 0, 1, 0};
        (*m)[3] = {0, 0, 0, 1};
    }
    c.jitterOffset = {0, 0};
    c.mvecScale = {1, 1};
    c.cameraPinholeOffset = {0, 0};
    c.cameraPos = {0, 0, 0};
    c.cameraUp = {0, 1, 0};
    c.cameraRight = {1, 0, 0};
    c.cameraFwd = {0, 0, 1};
    c.cameraNear = near_plane;
    c.cameraFar = far_plane;
    c.cameraFOV = fov;
    c.cameraAspectRatio = aspect;
    c.depthInverted = sl::Boolean::eFalse;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = g.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    return c;
}

uint32_t WantedFrames() {
    return std::clamp(static_cast<uint32_t>(std::max(g_cfg.generated_frames, 1)), 1u,
                      g.max_generated);
}

void SetGeneration(bool on) {
    const uint32_t wanted = on ? WantedFrames() : 0;
    if (!p_slDLSSGSetOptions || (g.is_on == on && g.generating == wanted)) {
        return;
    }
    sl::DLSSGOptions options{};
    options.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    options.numFramesToGenerate = WantedFrames();
    if (g_cfg.only_generated) {
        options.flags |= sl::DLSSGFlags::eShowOnlyInterpolatedFrame;
    }
    if (Check("slDLSSGSetOptions", p_slDLSSGSetOptions(g_viewport, options))) {
        g.is_on = on;
        g.generating = wanted;
        g.reset = true;
        Log("frame generation %s (%ux%u, %u generated per real frame)", on ? "ON" : "OFF",
            g.extent.width, g.extent.height, on ? options.numFramesToGenerate : 0u);
    } else if (on) {
        g.supported = false;
    }
}

void QuerySupport() {
    sl::AdapterInfo adapter{};
    adapter.vkPhysicalDevice = g.physical;
    g.supported = Check("DLSS Frame Generation support",
                        p_slIsFeatureSupported(sl::kFeatureDLSS_G, adapter)) &&
                  Check("Reflex support", p_slIsFeatureSupported(sl::kFeatureReflex, adapter));
    if (!g.supported) {
        return;
    }
    const auto import = [](sl::Feature feature, const char* name) {
        void* f{};
        Check(name, p_slGetFeatureFunction(feature, name, f));
        return f;
    };
#define IMPORT(feature, name)                                                                      \
    p_##name = reinterpret_cast<PFun_##name*>(import(feature, #name));                             \
    g.supported &= p_##name != nullptr;
    IMPORT(sl::kFeatureDLSS_G, slDLSSGGetState)
    IMPORT(sl::kFeatureDLSS_G, slDLSSGSetOptions)
    IMPORT(sl::kFeatureReflex, slReflexSleep)
    IMPORT(sl::kFeatureReflex, slReflexSetOptions)
    IMPORT(sl::kFeaturePCL, slPCLSetMarker)
#undef IMPORT
    if (!g.supported) {
        return;
    }
    sl::ReflexOptions reflex{};
    reflex.mode = sl::ReflexMode::eLowLatency;
    g.supported = Check("slReflexSetOptions", p_slReflexSetOptions(reflex));
    Log("DLSS Frame Generation is %s", g.supported ? "supported" : "not usable");
}

// DLSS Frame Generation only works for the window that has the focus.
bool IsWindowInFront() {
    DWORD process = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &process);
    return process == GetCurrentProcessId();
}

// Small panel over the game. It never takes the focus, because frame generation would pause.
constexpr UINT ShowPanel = WM_APP;
constexpr UINT SaveChoice = WM_APP + 1;
constexpr int PanelItems = 6;

struct Panel {
    HWND window{};
    int selected = 0;
    int available = 0;
    int unit = 0;
} g_panel;

void PlacePanel(HWND window) {
    const HWND game = GetForegroundWindow();
    RECT client;
    POINT corner{0, 0};
    if (!GetClientRect(game, &client) || !ClientToScreen(game, &corner)) {
        return;
    }
    g_panel.unit = std::clamp(static_cast<int>(client.bottom) / 40, 14, 48);
    const int width = g_panel.unit * 26, height = g_panel.unit * 5;
    SetWindowPos(window, HWND_TOPMOST, corner.x + (client.right - width) / 2,
                 corner.y + g_panel.unit * 2, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void PaintPanel(HWND window) {
    PAINTSTRUCT paint;
    const HDC dc = BeginPaint(window, &paint);
    const int unit = g_panel.unit;
    RECT area;
    GetClientRect(window, &area);
    const auto fill = [dc](const RECT& rect, COLORREF color) {
        const HBRUSH brush = CreateSolidBrush(color);
        FillRect(dc, &rect, brush);
        DeleteObject(brush);
    };
    const auto text = [dc](RECT rect, const wchar_t* string, COLORREF color) {
        SetTextColor(dc, color);
        DrawTextW(dc, string, -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    };
    const HFONT font = CreateFontW(-unit, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    const HGDIOBJ old = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    fill(area, RGB(24, 24, 27));
    text({0, unit / 4, area.right, unit * 2}, L"DLSS Frame Generation   (Ctrl + 1 \u2026 6)",
         RGB(200, 200, 205));
    const int cell = (area.right - unit) / PanelItems;
    for (int i = 0; i < PanelItems; ++i) {
        const RECT box{unit / 2 + i * cell + 2, unit * 2 + unit / 4, unit / 2 + (i + 1) * cell - 2,
                       area.bottom - unit / 2};
        const bool selected = i == g_panel.selected;
        fill(box, selected ? RGB(118, 185, 0) : RGB(45, 45, 50));
        const std::wstring label = i == 0 ? L"Off" : std::to_wstring(i + 1) + L"x";
        text(box, label.c_str(),
             selected                 ? RGB(0, 0, 0)
             : i <= g_panel.available ? RGB(235, 235, 235)
                                      : RGB(100, 100, 105));
    }
    SelectObject(dc, old);
    DeleteObject(font);
    EndPaint(window, &paint);
}

LRESULT CALLBACK PanelProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    constexpr UINT_PTR HideTimer = 1;
    switch (message) {
    case ShowPanel:
        g_panel.selected = static_cast<int>(wparam);
        g_panel.available = static_cast<int>(lparam);
        PlacePanel(window);
        InvalidateRect(window, nullptr, FALSE);
        SetTimer(window, HideTimer, 2500, nullptr);
        return 0;
    case SaveChoice:
        WritePrivateProfileStringW(L"DLSS", L"GeneratedFrames", std::to_wstring(wparam).c_str(),
                                   (g_dir + L"dlss_bridge.ini").c_str());
        return 0;
    case WM_TIMER:
        KillTimer(window, HideTimer);
        ShowWindow(window, SW_HIDE);
        return 0;
    case WM_PAINT:
        PaintPanel(window);
        return 0;
    default:
        return DefWindowProcW(window, message, wparam, lparam);
    }
}

DWORD WINAPI PanelThread(void* ready) {
    WNDCLASSW type{};
    type.lpfnWndProc = PanelProc;
    type.hInstance = g_self;
    type.lpszClassName = L"dlss_bridge_panel";
    RegisterClassW(&type);
    g_panel.window = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT,
        type.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, g_self, nullptr);
    if (g_panel.window) {
        SetLayeredWindowAttributes(g_panel.window, 0, 235, LWA_ALPHA);
    }
    SetEvent(ready);
    MSG message;
    while (g_panel.window && GetMessageW(&message, nullptr, 0, 0) > 0) {
        DispatchMessageW(&message);
    }
    return 0;
}

HWND PanelWindow() {
    static const bool started = [] {
        const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const HANDLE thread = CreateThread(nullptr, 0, PanelThread, ready, 0, nullptr);
        if (thread) {
            WaitForSingleObject(ready, INFINITE);
            CloseHandle(thread);
        }
        CloseHandle(ready);
        return thread != nullptr;
    }();
    return started ? g_panel.window : nullptr;
}

// Ctrl+F5 switches on and off, Ctrl+1 is off and Ctrl+2 to Ctrl+6 choose 2x to 6x.
void PollHotkey() {
    const auto held = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
    int key = 0;
    if (held(VK_CONTROL) && !held(VK_MENU)) {
        for (const int candidate : {VK_F5, int{'1'}, int{'2'}, int{'3'}, int{'4'}, int{'5'}, int{'6'}}) {
            if (held(candidate)) {
                key = candidate;
                break;
            }
        }
    }
    const bool pressed = key != 0 && key != g.key_down;
    g.key_down = key;
    if (!pressed || !IsWindowInFront()) {
        return;
    }
    const HWND panel = PanelWindow();
    if (g_early_crashes != 0) {
        g_early_crashes = 0;
        WriteGuard(0);
    }
    if (key == VK_F5) {
        g.want_on = !g.want_on;
    } else {
        g.want_on = key != '1';
        if (g.want_on) {
            g_cfg.generated_frames = std::min(key - '1', static_cast<int>(g.max_generated));
            PostMessageW(panel, SaveChoice, static_cast<WPARAM>(g_cfg.generated_frames), 0);
        }
    }
    PostMessageW(panel, ShowPanel, g.want_on ? WantedFrames() : 0, g.max_generated);
}

std::pair<uint64_t, uint64_t> VideoMemory() {
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 properties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget};
    reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(real_gipa(
        g.instance, "vkGetPhysicalDeviceMemoryProperties2"))(g.physical, &properties);
    uint64_t used = 0, available = 0;
    for (uint32_t i = 0; i < properties.memoryProperties.memoryHeapCount; ++i) {
        if (properties.memoryProperties.memoryHeaps[i].size > (uint64_t{1} << 30) &&
            (properties.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) {
            used += budget.heapUsage[i];
            available += budget.heapBudget[i];
        }
    }
    return {used >> 20, available >> 20};
}

// The emulator treats a failed allocation as fatal, so the game always comes first: frame generation
// gives its memory back when the card is nearly full and returns once there is room again.
void CheckVideoMemory() {
    const ULONGLONG now = GetTickCount64();
    if (now - g.memory_checked < (g.memory_low ? 5000 : 250)) {
        return;
    }
    g.memory_checked = now;
    const auto [used, available] = VideoMemory();
    const uint64_t room = available > used ? available - used : 0;
    const uint64_t cost = 300 + uint64_t{g.extent.width} * g.extent.height / 8000;
    const bool low = room < (g.is_on ? 400 : 400 + cost);
    if (low != g.memory_low) {
        Log("video memory %llu of %llu MB, frame generation %s", static_cast<unsigned long long>(used),
            static_cast<unsigned long long>(available),
            low ? "is paused so that the game does not run out" : "can run again");
        g.memory_low = low;
    }
}

void Report() {
    sl::DLSSGState state{};
    const sl::Result state_result = p_slDLSSGGetState(g_viewport, state, nullptr);
    if (state_result != sl::Result::eOk && state_result != sl::Result::eWarnOutOfVRAM) {
        return;
    }
    g.min_dimension = state.minWidthOrHeight;
    g.max_generated = std::max(1u, state.numFramesToGenerateMax);
    ++g.presents;
    g.shown += state.numFramesActuallyPresented;

    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if (g.report_time.QuadPart == 0) {
        g.report_time = now;
        g.presents = 0;
        g.shown = 0;
        return;
    }
    const double seconds =
        static_cast<double>(now.QuadPart - g.report_time.QuadPart) / static_cast<double>(freq.QuadPart);
    if (seconds < (g.reports < 15 ? 2.0 : 30.0)) {
        return;
    }
    const auto [used, available] = VideoMemory();
    Log("game %.1f fps -> shown %.1f fps  (status 0x%x, up to %u generated, %s, video memory %llu of "
        "%llu MB)",
        g.presents / seconds, static_cast<double>(g.shown) / seconds,
        static_cast<unsigned>(state.status), state.numFramesToGenerateMax,
        !g.is_on ? "off" : IsWindowInFront() ? "on" : "paused, window is not in front",
        static_cast<unsigned long long>(used), static_cast<unsigned long long>(available));
    ++g.reports;
    g.presents = 0;
    g.shown = 0;
    g.report_time = now;
}

void NextToken() {
    if (!g.token) {
        ++g.frame_index;
        Check("slGetNewFrameToken", p_slGetNewFrameToken(g.token, &g.frame_index));
        g.slept = false;
    }
}

void Marker(sl::PCLMarker marker) {
    if (g.token) {
        p_slPCLSetMarker(marker, *g.token);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL My_vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                        uint64_t timeout, VkSemaphore semaphore,
                                                        VkFence fence, uint32_t* index) {
    if (g.supported) {
        std::scoped_lock lock{g_present_mutex};
        g_activity.Enter("Reflex sleep");
        NextToken();
        if (g.token && !g.slept) {
            p_slReflexSleep(*g.token);
            Marker(sl::PCLMarker::eSimulationStart);
            g.slept = true;
        }
    }
    g_activity.Enter("vkAcquireNextImageKHR");
    const VkResult result =
        g.vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, index);
    g_activity.Enter("emulator, between acquire and present");
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL My_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info) {
    std::scoped_lock lock{g_present_mutex};
    if (!g.supported) {
        return g.vkQueuePresentKHR(queue, info);
    }
    g_activity.Enter("present, preparing");
    if (g.first_present == 0) {
        g.first_present = GetTickCount64();
        if (g_early_crashes != 0) {
            Log("the last run crashed early, frame generation starts switched off (Ctrl+2 to 6 turns it on)");
            g.want_on = false;
            PostMessageW(PanelWindow(), ShowPanel, 0, g.max_generated);
        }
    } else if (g.first_present != ~0ull && GetTickCount64() - g.first_present > 60000) {
        g.first_present = ~0ull;
        g_starting = false;
        WriteGuard(g_early_crashes);
    }
    PollHotkey();
    CheckVideoMemory();
    const bool large_enough = std::min(g.extent.width, g.extent.height) >= g.min_dimension;
    bool on = g.want_on && !g.memory_low && large_enough && g.extent.width != 0;
    if (on && !g.guides_ready && !CreateGuides(queue)) {
        Log("could not create the helper images, frame generation stays off");
        DestroyGuides();
        g.want_on = false;
        on = false;
    }
    SetGeneration(on);
    NextToken();

    Marker(sl::PCLMarker::eSimulationEnd);
    Marker(sl::PCLMarker::eRenderSubmitStart);
    if (g.is_on && g.token) {
        const sl::Constants constants = MakeConstants();
        Check("slSetConstants", p_slSetConstants(constants, *g.token, g_viewport));
        sl::Resource depth = MakeResource(g.depth);
        sl::Resource motion = MakeResource(g.motion);
        const sl::Extent extent{0, 0, g.guide_extent.width, g.guide_extent.height};
        const sl::ResourceTag tags[] = {
            {&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent},
            {&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent,
             &extent},
        };
        Check("slSetTagForFrame",
              p_slSetTagForFrame(*g.token, g_viewport, tags, static_cast<uint32_t>(std::size(tags)),
                                 nullptr));
        g.reset = false;
    }
    Marker(sl::PCLMarker::eRenderSubmitEnd);
    Marker(sl::PCLMarker::ePresentStart);
    g_activity.Enter("vkQueuePresentKHR");
    const VkResult result = g.vkQueuePresentKHR(queue, info);
    g_activity.Enter("emulator, after present");
    Marker(sl::PCLMarker::ePresentEnd);
    g.token = nullptr;
    Report();
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL My_vkCreateSwapchainKHR(VkDevice device,
                                                       const VkSwapchainCreateInfoKHR* info,
                                                       const VkAllocationCallbacks* allocator,
                                                       VkSwapchainKHR* swapchain) {
    std::scoped_lock lock{g_present_mutex};
    VkSwapchainCreateInfoKHR copy = *info;
    if (g.supported) {
        SetGeneration(false);
        g.vkDeviceWaitIdle(device);
        DestroyGuides();
        // Vulkan frame generation does not work with V-Sync present modes.
        if (copy.presentMode == VK_PRESENT_MODE_FIFO_KHR ||
            copy.presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR) {
            const auto get_modes = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(
                real_gipa(g.instance, "vkGetPhysicalDeviceSurfacePresentModesKHR"));
            VkPresentModeKHR modes[16];
            uint32_t count = 16;
            get_modes(g.physical, copy.surface, &count, modes);
            for (const VkPresentModeKHR wanted :
                 {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR}) {
                if (std::find(modes, modes + count, wanted) != modes + count) {
                    copy.presentMode = wanted;
                    Log("present mode changed from Fifo to %s, frame generation needs it",
                        wanted == VK_PRESENT_MODE_MAILBOX_KHR ? "Mailbox" : "Immediate");
                    break;
                }
            }
        }
    }
    g_activity.Enter("vkCreateSwapchainKHR");
    const VkResult result = g.vkCreateSwapchainKHR(device, &copy, allocator, swapchain);
    g_activity.Enter("emulator, after swapchain creation");
    g.extent = copy.imageExtent;
    g.swapchain_format = copy.imageFormat;
    g.reset = true;
    Log("swapchain %ux%u, format %d, present mode %d, %u images: result %d", g.extent.width,
        g.extent.height, copy.imageFormat, copy.presentMode, copy.minImageCount, result);
    return result;
}

VKAPI_ATTR void VKAPI_CALL My_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                    const VkAllocationCallbacks* allocator) {
    std::scoped_lock lock{g_present_mutex};
    SetGeneration(false);
    g.vkDestroySwapchainKHR(device, swapchain, allocator);
}

VKAPI_ATTR void VKAPI_CALL My_vkDestroyDevice(VkDevice device,
                                              const VkAllocationCallbacks* allocator) {
    if (device != g.device) {
        return reinterpret_cast<PFN_vkDestroyDevice>(real_gdpa(device, "vkDestroyDevice"))(
            device, allocator);
    }
    std::scoped_lock lock{g_mutex};
    SetGeneration(false);
    g.vkDeviceWaitIdle(device);
    DestroyGuides();
    const auto destroy = g.vkDestroyDevice;
    Check("slShutdown", p_slShutdown());
    destroy(device, allocator);
    const VkInstance instance = g.instance;
    g = {};
    g.instance = instance;
    WriteGuard(g_early_crashes);
    Log("device destroyed, Streamline stopped");
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL My_vkGetDeviceProcAddr(VkDevice device, const char* name) {
    if (device != g.device) {
        return real_gdpa(device, name);
    }
#define HOOK(fn)                                                                                   \
    if (!std::strcmp(name, #fn)) {                                                                 \
        return reinterpret_cast<PFN_vkVoidFunction>(My_##fn);                                      \
    }
    HOOK(vkGetDeviceProcAddr)
    HOOK(vkCreateSwapchainKHR)
    HOOK(vkDestroySwapchainKHR)
    HOOK(vkAcquireNextImageKHR)
    HOOK(vkQueuePresentKHR)
    HOOK(vkDestroyDevice)
    return NeedsStreamline(name) ? sl_gdpa(device, name) : real_gdpa(device, name);
}

// shadPS4 leaves through quick_exit without destroying the device. Streamline has to be stopped
// before Windows unloads it, otherwise its worker threads bring the process down with an error.
void OnQuickExit() {
    if (!g.device || !g_present_mutex.try_lock_for(std::chrono::seconds(1))) {
        return;
    }
    // The lock is kept on purpose, nothing may be presented from here on.
    SetGeneration(false);
    WriteGuard(g_early_crashes);
    Check("slShutdown", p_slShutdown());
    Log("emulator is closing, Streamline stopped");
}

void RegisterQuickExit() {
    static bool registered = false;
    const HMODULE crt = GetModuleHandleW(L"ucrtbase.dll");
    const auto add = crt ? reinterpret_cast<int (*)(void (*)())>(reinterpret_cast<void*>(
                               GetProcAddress(crt, "_crt_at_quick_exit")))
                         : nullptr;
    if (!registered && add) {
        registered = add(OnQuickExit) == 0;
    }
}

void ReleaseAddressGap() {
    const HMODULE helper = GetModuleHandleW((g_dir + L"version.dll").c_str());
    const auto release = helper ? reinterpret_cast<BOOL (*)()>(reinterpret_cast<void*>(
                                      GetProcAddress(helper, "DlssBridgeReleaseGap")))
                                : nullptr;
    if (!release) {
        Log("version.dll of the bridge is not loaded, the emulator may leave no room for DLSS");
    } else if (!release()) {
        Log("no address gap to release");
    }
}

VKAPI_ATTR VkResult VKAPI_CALL My_vkCreateDevice(VkPhysicalDevice physical,
                                                 const VkDeviceCreateInfo* info,
                                                 const VkAllocationCallbacks* allocator,
                                                 VkDevice* device) {
    std::scoped_lock lock{g_mutex};
    ReleaseAddressGap();
    const auto sl_create =
        reinterpret_cast<PFN_vkCreateDevice>(sl_gipa(g.instance, "vkCreateDevice"));
    const VkResult result = sl_create(physical, info, allocator, device);
    if (result != VK_SUCCESS) {
        Log("vkCreateDevice through Streamline failed (%d), continuing without DLSS", result);
        g.device = VK_NULL_HANDLE;
        g.sl_ready = false;
        return reinterpret_cast<PFN_vkCreateDevice>(real_gipa(g.instance, "vkCreateDevice"))(
            physical, info, allocator, device);
    }
    g.physical = physical;
    g.device = *device;
    g.queue_family = info->pQueueCreateInfos[0].queueFamilyIndex;
    bool ok = true;
#define LOAD(name)                                                                                 \
    g.name = reinterpret_cast<PFN_##name>(                                                         \
        (NeedsStreamline(#name) ? sl_gdpa : real_gdpa)(*device, #name));                                \
    if (!g.name) {                                                                                 \
        Log("missing device function %s", #name);                                                  \
        ok = false;                                                                                \
    }
    DEVICE_FUNCS(LOAD)
#undef LOAD
    VkPhysicalDeviceProperties props;
    reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        real_gipa(g.instance, "vkGetPhysicalDeviceProperties"))(physical, &props);
    Log("device: %s, queue family %u", props.deviceName, g.queue_family);
    if (ok) {
        QuerySupport();
    }
    RegisterQuickExit();
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL My_vkCreateInstance(const VkInstanceCreateInfo* info,
                                                   const VkAllocationCallbacks* allocator,
                                                   VkInstance* instance) {
    std::scoped_lock lock{g_mutex};
    EnsureInit();
    bool has_surface = false;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        has_surface |=
            !std::strcmp(info->ppEnabledExtensionNames[i], VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
    }
    if (has_surface && g.sl_ready) {
        const auto create =
            reinterpret_cast<PFN_vkCreateInstance>(sl_gipa(nullptr, "vkCreateInstance"));
        const VkResult result = create(info, allocator, instance);
        if (result == VK_SUCCESS) {
            g.instance = *instance;
            return result;
        }
        Log("vkCreateInstance through Streamline failed (%d), continuing without DLSS", result);
    }
    return reinterpret_cast<PFN_vkCreateInstance>(real_gipa(nullptr, "vkCreateInstance"))(
        info, allocator, instance);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL AppGetInstanceProcAddr(VkInstance instance,
                                                                const char* name) {
    EnsureInit();
    if (!real_gipa) {
        return nullptr;
    }
    if (!g.sl_ready) {
        return real_gipa(instance, name);
    }
    if (!std::strcmp(name, "vkGetInstanceProcAddr")) {
        return reinterpret_cast<PFN_vkVoidFunction>(AppGetInstanceProcAddr);
    }
    HOOK(vkCreateInstance)
    if (!instance || instance != g.instance) {
        return real_gipa(instance, name);
    }
    HOOK(vkCreateDevice)
    HOOK(vkGetDeviceProcAddr)
    return sl_gipa(instance, name);
}
#undef HOOK

} // namespace

extern "C" {

extern const char* const g_export_names[];

// Streamline and NGX also load "vulkan-1.dll" by name and get this module. Only the emulator
// itself is routed through Streamline, everybody else must reach the real loader.
__declspec(dllexport) PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance,
                                                                          const char* name) {
    HMODULE caller{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(__builtin_return_address(0)), &caller);
    if (caller == GetModuleHandleW(nullptr)) {
        return AppGetInstanceProcAddr(instance, name);
    }
    {
        std::scoped_lock lock{g_mutex};
        LoadRealVulkan();
    }
    return real_gipa ? real_gipa(instance, name) : nullptr;
}

void* ResolveExport(unsigned index) {
    std::scoped_lock lock{g_mutex};
    LoadRealVulkan();
    return reinterpret_cast<void*>(GetProcAddress(g_real, g_export_names[index]));
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = module;
        DisableThreadLibraryCalls(module);
        wchar_t path[MAX_PATH];
        const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
        g_dir.assign(path, n);
        g_dir.resize(g_dir.find_last_of(L'\\') + 1);
    } else if (reason == DLL_PROCESS_DETACH && g_log) {
        fputs("              process ended by itself\n", g_log);
        fflush(g_log);
    }
    return TRUE;
}

} // extern "C"
