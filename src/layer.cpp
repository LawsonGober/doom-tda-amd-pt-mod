#include "benchmark.h"
#include "config.h"
#include "spirv_inspect.h"
#include "spirv_patch.h"

#include <windows.h>

#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace amdpt {

namespace {

constexpr uint32_t kFrameSlots = 8;
constexpr uint32_t kMaxQueriesPerSlot = 4096; // up to 2048 timed spans per frame

inline void* DispatchKey(const void* obj) {
    return *reinterpret_cast<void* const*>(obj);
}

// ---------- Thread-safe logger ----------
class Logger {
public:
    void Init(const std::string& out_dir, int level) {
        std::lock_guard<std::mutex> lk(mu_);
        level_ = level;
        if (file_.is_open()) return;
        std::filesystem::path log_dir = std::filesystem::path(out_dir) / "logs";
        std::error_code ec;
        std::filesystem::create_directories(log_dir, ec);
        file_.open(log_dir / "layer.log", std::ios::out | std::ios::trunc);
    }

    void Log(int level, const char* fmt, ...) {
        if (level > level_) return;
        char buf[2048];
        va_list args;
        va_start(args, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);

        std::lock_guard<std::mutex> lk(mu_);
        if (file_.is_open()) {
            file_ << buf << "\n";
            if (level <= 1) file_.flush();
        }
    }

private:
    std::mutex mu_;
    std::ofstream file_;
    int level_ = 1;
};

Logger g_log;
ModConfig g_cfg;
std::once_flag g_init_once;

void EnsureGlobalInit() {
    std::call_once(g_init_once, []() {
        g_cfg = LoadConfig();
        if (!g_cfg.target_process_matched) {
            return; // Silent zero-overhead bypass for all non-DOOM Vulkan apps
        }
        g_log.Init(g_cfg.output_dir, g_cfg.log_level);
        g_log.Log(1, "[amd_pt] Layer initialized for '%s'. enabled=%d passthrough=%d config=%s out=%s",
                  g_cfg.host_process_name.c_str(),
                  g_cfg.enabled ? 1 : 0, g_cfg.passthrough_mode ? 1 : 0,
                  g_cfg.config_path.c_str(), g_cfg.output_dir.c_str());
    });
}

// ---------- Dispatch tables & state ----------
struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    PFN_vkDestroyInstance DestroyInstance = nullptr;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
};

struct ShaderRecord {
    SpirvInfo info;
    std::string dumped_file;
};

struct PipelineRecord {
    bool is_rt_pipeline = false;
    bool is_rayquery_compute = false;
    uint64_t pipeline_hash = 0;
    std::string shader_hashes;
    uint32_t stage_count = 0;
    uint32_t group_count = 0;
    uint32_t max_recursion_depth = 0;
    uint32_t create_flags = 0;
};

struct SpanMeta {
    uint32_t query_start = 0;
    PassKind kind = PassKind::TraceRays;
    uint64_t pipeline_hash = 0;
    std::string shader_hashes;
    uint32_t dim_x = 0;
    uint32_t dim_y = 0;
    uint32_t dim_z = 0;
    uint64_t tlas_instances = 0;
};

struct FrameQuerySlot {
    VkQueryPool pool = VK_NULL_HANDLE;
    std::atomic<uint64_t> frame_id{0};
    std::atomic<uint32_t> next_query{0};
    std::mutex spans_mu;
    std::vector<SpanMeta> spans;
};

struct CmdBufState {
    uint32_t queue_family_index = UINT32_MAX;
    bool supports_timestamps = false;
    bool inside_render_pass = false;
    VkPipeline bound_rt_pipeline = VK_NULL_HANDLE;
    VkPipeline bound_compute_pipeline = VK_NULL_HANDLE;
};

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    std::vector<uint32_t> qf_timestamp_bits;
    bool supports_wave32_compute = false;
    bool device_has_subgroup_size_control = false;
    uint32_t required_subgroup_stages = 0;

    PFN_vkGetDeviceProcAddr next_gdpa = nullptr;
    PFN_vkDestroyDevice DestroyDevice = nullptr;
    PFN_vkCreateCommandPool CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers FreeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer ResetCommandBuffer = nullptr;
    PFN_vkResetCommandPool ResetCommandPool = nullptr;
    PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;

    PFN_vkCreateShaderModule CreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule DestroyShaderModule = nullptr;
    PFN_vkCreateRayTracingPipelinesKHR CreateRayTracingPipelinesKHR = nullptr;
    PFN_vkCreateComputePipelines CreateComputePipelines = nullptr;
    PFN_vkDestroyPipeline DestroyPipeline = nullptr;

    PFN_vkCmdBindPipeline CmdBindPipeline = nullptr;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass = nullptr;
    PFN_vkCmdEndRenderPass CmdEndRenderPass = nullptr;
    PFN_vkCmdBeginRenderPass2 CmdBeginRenderPass2 = nullptr;
    PFN_vkCmdEndRenderPass2 CmdEndRenderPass2 = nullptr;
    PFN_vkCmdBeginRendering CmdBeginRendering = nullptr;
    PFN_vkCmdEndRendering CmdEndRendering = nullptr;

    PFN_vkCmdTraceRaysKHR CmdTraceRaysKHR = nullptr;
    PFN_vkCmdTraceRaysIndirectKHR CmdTraceRaysIndirectKHR = nullptr;
    PFN_vkCmdTraceRaysIndirect2KHR CmdTraceRaysIndirect2KHR = nullptr;
    PFN_vkCmdBuildAccelerationStructuresKHR CmdBuildAccelerationStructuresKHR = nullptr;
    PFN_vkCmdBuildAccelerationStructuresIndirectKHR CmdBuildAccelerationStructuresIndirectKHR = nullptr;
    PFN_vkCmdDispatch CmdDispatch = nullptr;
    PFN_vkCmdDispatchIndirect CmdDispatchIndirect = nullptr;

    PFN_vkCreateQueryPool CreateQueryPool = nullptr;
    PFN_vkDestroyQueryPool DestroyQueryPool = nullptr;
    PFN_vkCmdResetQueryPool CmdResetQueryPool = nullptr;
    PFN_vkCmdWriteTimestamp CmdWriteTimestamp = nullptr;
    PFN_vkGetQueryPoolResults GetQueryPoolResults = nullptr;
    PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;

    // Timestamp ring
    bool query_pools_ready = false;
    FrameQuerySlot slots[kFrameSlots];
    std::atomic<uint64_t> active_frame_id{0};

    // High-res CPU present timer
    std::mutex present_mu;
    LARGE_INTEGER qpc_freq{};
    LARGE_INTEGER last_present_qpc{};
    bool has_last_present = false;
    BenchmarkController benchmark;

    // Shader & pipeline tracking
    std::shared_mutex res_mu;
    std::unordered_map<VkShaderModule, ShaderRecord> shader_modules;
    std::unordered_set<uint64_t> dumped_shader_hashes;
    std::vector<ShaderRecord> all_seen_shaders;
    std::unordered_map<VkPipeline, PipelineRecord> pipelines;
    std::vector<PipelineRecord> all_rt_and_rq_pipelines;

    // Command pool & command buffer tracking
    std::shared_mutex cmd_mu;
    std::unordered_map<VkCommandPool, uint32_t> cmd_pool_qf;
    std::unordered_map<VkCommandBuffer, CmdBufState> cmd_bufs;

    std::atomic<uint32_t> patched_shader_count{0};
    std::atomic<uint32_t> wave32_pipeline_count{0};

    void WriteActivationStatus(const char* event_tag) {
        std::filesystem::path p = std::filesystem::path(g_cfg.output_dir) / "logs" / "last_activation.txt";
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
        std::ofstream out(p, std::ios::out | std::ios::trunc);
        if (!out.is_open()) return;
        out << "STATUS=ACTIVE\n"
            << "EVENT=" << event_tag << "\n"
            << "PROCESS=" << g_cfg.host_process_name << "\n"
            << "GPU=" << props.deviceName << "\n"
            << "PRESET_LABEL=" << g_cfg.label << "\n"
            << "CONFIG_FILE=" << g_cfg.config_path << "\n"
            << "CONFIG_HASH=" << g_cfg.config_hash << "\n"
            << "PATCHED_RT_SHADERS=" << patched_shader_count.load() << "\n"
            << "WAVE32_COMPUTE_PIPELINES=" << wave32_pipeline_count.load() << "\n";
    }

    void FlushDumpCsvs() {
        std::shared_lock<std::shared_mutex> lk(res_mu);
        std::filesystem::path dump_dir = std::filesystem::path(g_cfg.output_dir) / "dumps";
        std::error_code ec;
        std::filesystem::create_directories(dump_dir, ec);

        {
            std::ofstream f(dump_dir / "shaders_index.csv");
            f << "hash,stage,size_bytes,entry_point,is_rt,cap_ray_query,cap_ray_tracing,cap_ser,cap_omm,"
                 "op_trace_ray,op_ray_query_proceed,op_ignore_hit,op_terminate_ray,op_reorder,dumped_file\n";
            for (const auto& s : all_seen_shaders) {
                const auto& i = s.info;
                f << i.hash_hex << ","
                  << i.primary_stage_tag << ","
                  << i.code_size_bytes << ","
                  << "\"" << i.entry_point_name << "\","
                  << (i.IsRayTracingRelated() ? 1 : 0) << ","
                  << (i.cap_ray_query ? 1 : 0) << ","
                  << (i.cap_ray_tracing ? 1 : 0) << ","
                  << (i.cap_invocation_reorder ? 1 : 0) << ","
                  << (i.cap_opacity_micromap ? 1 : 0) << ","
                  << i.op_trace_ray_count << ","
                  << i.op_ray_query_proceed_count << ","
                  << i.op_ignore_intersection_count << ","
                  << i.op_terminate_ray_count << ","
                  << i.op_reorder_thread_count << ","
                  << "\"" << s.dumped_file << "\"\n";
            }
        }

        {
            std::ofstream p(dump_dir / "rt_pipelines.csv");
            p << "pipeline_hash,type,stage_count,group_count,max_recursion_depth,create_flags,shader_hashes\n";
            for (const auto& pr : all_rt_and_rq_pipelines) {
                p << Hex64(pr.pipeline_hash) << ","
                  << (pr.is_rt_pipeline ? "RT_PIPELINE" : "RAYQUERY_COMPUTE") << ","
                  << pr.stage_count << ","
                  << pr.group_count << ","
                  << pr.max_recursion_depth << ","
                  << pr.create_flags << ","
                  << "\"" << pr.shader_hashes << "\"\n";
            }
        }
        g_log.Log(1, "[amd_pt] Flushed dump CSVs: %zu shaders, %zu RT/RQ pipelines",
                  all_seen_shaders.size(), all_rt_and_rq_pipelines.size());
    }
};

std::shared_mutex g_inst_mu;
std::unordered_map<void*, std::shared_ptr<InstanceData>> g_instances;

std::shared_mutex g_dev_mu;
std::unordered_map<void*, std::shared_ptr<DeviceData>> g_devices;

std::shared_ptr<InstanceData> GetInstance(const void* handle) {
    if (!handle) return nullptr;
    void* key = DispatchKey(handle);
    std::shared_lock<std::shared_mutex> lk(g_inst_mu);
    auto it = g_instances.find(key);
    return (it != g_instances.end()) ? it->second : nullptr;
}

std::shared_ptr<DeviceData> GetDevice(const void* handle) {
    if (!handle) return nullptr;
    void* key = DispatchKey(handle);
    std::shared_lock<std::shared_mutex> lk(g_dev_mu);
    auto it = g_devices.find(key);
    return (it != g_devices.end()) ? it->second : nullptr;
}

// Helper to begin a GPU timestamp span if profiling is active and safe
struct ActiveTimestampSpan {
    FrameQuerySlot* slot = nullptr;
    uint32_t q_start = 0;
    bool active = false;
};

ActiveTimestampSpan BeginGpuSpan(DeviceData* dev,
                                 VkCommandBuffer cmd,
                                 PassKind kind,
                                 uint64_t pipeline_hash,
                                 const std::string& shader_hashes,
                                 uint32_t dim_x,
                                 uint32_t dim_y,
                                 uint32_t dim_z,
                                 uint64_t tlas_instances) {
    ActiveTimestampSpan out;
    if (!dev || !dev->query_pools_ready || g_cfg.passthrough_mode || !g_cfg.enabled) return out;
    if (!dev->benchmark.IsProfilingActive()) return out;

    bool supports_ts = false;
    bool in_rp = false;
    {
        std::shared_lock<std::shared_mutex> lk(dev->cmd_mu);
        auto it = dev->cmd_bufs.find(cmd);
        if (it != dev->cmd_bufs.end()) {
            supports_ts = it->second.supports_timestamps;
            in_rp = it->second.inside_render_pass;
        }
    }
    if (!supports_ts || in_rp) return out;

    uint64_t fid = dev->active_frame_id.load(std::memory_order_acquire);
    FrameQuerySlot* slot = &dev->slots[fid % kFrameSlots];
    if (slot->frame_id.load(std::memory_order_acquire) != fid) return out;

    uint32_t q = slot->next_query.fetch_add(2, std::memory_order_relaxed);
    if (q + 2 > kMaxQueriesPerSlot) return out;

    // Reset ONLY our own 2-query range in this command buffer (guaranteed outside render pass)
    dev->CmdResetQueryPool(cmd, slot->pool, q, 2);
    dev->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, slot->pool, q);

    {
        std::lock_guard<std::mutex> lk(slot->spans_mu);
        slot->spans.push_back(SpanMeta{q, kind, pipeline_hash, shader_hashes, dim_x, dim_y, dim_z, tlas_instances});
    }

    out.slot = slot;
    out.q_start = q;
    out.active = true;
    return out;
}

void EndGpuSpan(DeviceData* dev, VkCommandBuffer cmd, const ActiveTimestampSpan& span) {
    if (!span.active || !dev || !span.slot) return;
    dev->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, span.slot->pool, span.q_start + 1);
}

// ---------- Intercepted Instance Functions ----------
VKAPI_ATTR VkResult VKAPI_CALL Hook_vkCreateInstance(
    const VkInstanceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkInstance* pInstance) {
    EnsureGlobalInit();

    auto* chain_info = const_cast<VkLayerInstanceCreateInfo*>(
        reinterpret_cast<const VkLayerInstanceCreateInfo*>(pCreateInfo->pNext));
    while (chain_info &&
           !(chain_info->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
             chain_info->function == VK_LAYER_LINK_INFO)) {
        chain_info = const_cast<VkLayerInstanceCreateInfo*>(
            reinterpret_cast<const VkLayerInstanceCreateInfo*>(chain_info->pNext));
    }
    if (!chain_info || !chain_info->u.pLayerInfo) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    PFN_vkGetInstanceProcAddr next_gipa = chain_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain_info->u.pLayerInfo = chain_info->u.pLayerInfo->pNext;

    auto next_create = reinterpret_cast<PFN_vkCreateInstance>(next_gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = next_create(pCreateInfo, pAllocator, pInstance);
    if (res != VK_SUCCESS) return res;

    auto data = std::make_shared<InstanceData>();
    data->instance = *pInstance;
    data->next_gipa = next_gipa;
    data->DestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(next_gipa(*pInstance, "vkDestroyInstance"));
    data->GetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        next_gipa(*pInstance, "vkGetPhysicalDeviceProperties"));
    data->GetPhysicalDeviceProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        next_gipa(*pInstance, "vkGetPhysicalDeviceProperties2"));
    data->GetPhysicalDeviceQueueFamilyProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        next_gipa(*pInstance, "vkGetPhysicalDeviceQueueFamilyProperties"));

    {
        std::unique_lock<std::shared_mutex> lk(g_inst_mu);
        g_instances[DispatchKey(*pInstance)] = data;
    }

    g_log.Log(1, "[amd_pt] vkCreateInstance succeeded (instance=%p)", reinterpret_cast<void*>(*pInstance));
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL Hook_vkDestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks* pAllocator) {
    if (!instance) return;
    std::shared_ptr<InstanceData> data;
    {
        std::unique_lock<std::shared_mutex> lk(g_inst_mu);
        auto it = g_instances.find(DispatchKey(instance));
        if (it != g_instances.end()) {
            data = it->second;
            g_instances.erase(it);
        }
    }
    if (data && data->DestroyInstance) {
        data->DestroyInstance(instance, pAllocator);
    }
}

// ---------- Intercepted Device Lifecycle ----------
VKAPI_ATTR VkResult VKAPI_CALL Hook_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkDevice* pDevice) {
    auto inst = GetInstance(physicalDevice);

    auto* chain_info = const_cast<VkLayerDeviceCreateInfo*>(
        reinterpret_cast<const VkLayerDeviceCreateInfo*>(pCreateInfo->pNext));
    while (chain_info &&
           !(chain_info->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
             chain_info->function == VK_LAYER_LINK_INFO)) {
        chain_info = const_cast<VkLayerDeviceCreateInfo*>(
            reinterpret_cast<const VkLayerDeviceCreateInfo*>(chain_info->pNext));
    }
    if (!chain_info || !chain_info->u.pLayerInfo) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    PFN_vkGetInstanceProcAddr next_gipa = chain_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = chain_info->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain_info->u.pLayerInfo = chain_info->u.pLayerInfo->pNext;

    auto next_create = reinterpret_cast<PFN_vkCreateDevice>(
        next_gipa(inst ? inst->instance : VK_NULL_HANDLE, "vkCreateDevice"));
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    VkPhysicalDeviceProperties props{};
    std::vector<uint32_t> qf_ts_bits;
    bool supports_wave32_comp = false;
    uint32_t req_sg_stages = 0;
    if (inst && inst->GetPhysicalDeviceProperties) {
        inst->GetPhysicalDeviceProperties(physicalDevice, &props);
    }
    if (inst && inst->GetPhysicalDeviceProperties2 && props.apiVersion >= VK_API_VERSION_1_3) {
        VkPhysicalDeviceVulkan13Properties props13{};
        props13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &props13;
        inst->GetPhysicalDeviceProperties2(physicalDevice, &props2);
        req_sg_stages = props13.requiredSubgroupSizeStages;
        supports_wave32_comp = ((req_sg_stages & VK_SHADER_STAGE_COMPUTE_BIT) != 0) &&
                               (props13.minSubgroupSize <= 32u) &&
                               (props13.maxSubgroupSize >= 32u);
    }

    // Check if the application enabled subgroupSizeControl on this VkDevice
    bool dev_has_sg_ctrl = false;
    for (const auto* p = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo->pNext);
         p != nullptr; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
            const auto* f13 = reinterpret_cast<const VkPhysicalDeviceVulkan13Features*>(p);
            if (f13->subgroupSizeControl) dev_has_sg_ctrl = true;
        } else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES) {
            const auto* fsg = reinterpret_cast<const VkPhysicalDeviceSubgroupSizeControlFeatures*>(p);
            if (fsg->subgroupSizeControl) dev_has_sg_ctrl = true;
        }
    }
    if (inst && inst->GetPhysicalDeviceQueueFamilyProperties) {
        uint32_t qf_count = 0;
        inst->GetPhysicalDeviceQueueFamilyProperties(physicalDevice, &qf_count, nullptr);
        if (qf_count > 0) {
            std::vector<VkQueueFamilyProperties> qfps(qf_count);
            inst->GetPhysicalDeviceQueueFamilyProperties(physicalDevice, &qf_count, qfps.data());
            qf_ts_bits.resize(qf_count);
            for (uint32_t i = 0; i < qf_count; ++i) {
                qf_ts_bits[i] = qfps[i].timestampValidBits;
            }
        }
    }

    VkResult res = next_create(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (res != VK_SUCCESS) return res;

    auto dev = std::make_shared<DeviceData>();
    dev->device = *pDevice;
    dev->physical_device = physicalDevice;
    dev->props = props;
    dev->qf_timestamp_bits = std::move(qf_ts_bits);
    dev->supports_wave32_compute = supports_wave32_comp;
    dev->device_has_subgroup_size_control = dev_has_sg_ctrl;
    dev->required_subgroup_stages = req_sg_stages;
    dev->next_gdpa = next_gdpa;

    auto load = [&](const char* name) { return next_gdpa(*pDevice, name); };
    dev->DestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(load("vkDestroyDevice"));
    dev->CreateCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(load("vkCreateCommandPool"));
    dev->DestroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(load("vkDestroyCommandPool"));
    dev->AllocateCommandBuffers = reinterpret_cast<PFN_vkAllocateCommandBuffers>(load("vkAllocateCommandBuffers"));
    dev->FreeCommandBuffers = reinterpret_cast<PFN_vkFreeCommandBuffers>(load("vkFreeCommandBuffers"));
    dev->BeginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(load("vkBeginCommandBuffer"));
    dev->ResetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(load("vkResetCommandBuffer"));
    dev->ResetCommandPool = reinterpret_cast<PFN_vkResetCommandPool>(load("vkResetCommandPool"));
    dev->EndCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(load("vkEndCommandBuffer"));

    dev->CreateShaderModule = reinterpret_cast<PFN_vkCreateShaderModule>(load("vkCreateShaderModule"));
    dev->DestroyShaderModule = reinterpret_cast<PFN_vkDestroyShaderModule>(load("vkDestroyShaderModule"));
    dev->CreateRayTracingPipelinesKHR = reinterpret_cast<PFN_vkCreateRayTracingPipelinesKHR>(load("vkCreateRayTracingPipelinesKHR"));
    dev->CreateComputePipelines = reinterpret_cast<PFN_vkCreateComputePipelines>(load("vkCreateComputePipelines"));
    dev->DestroyPipeline = reinterpret_cast<PFN_vkDestroyPipeline>(load("vkDestroyPipeline"));

    dev->CmdBindPipeline = reinterpret_cast<PFN_vkCmdBindPipeline>(load("vkCmdBindPipeline"));
    dev->CmdBeginRenderPass = reinterpret_cast<PFN_vkCmdBeginRenderPass>(load("vkCmdBeginRenderPass"));
    dev->CmdEndRenderPass = reinterpret_cast<PFN_vkCmdEndRenderPass>(load("vkCmdEndRenderPass"));
    dev->CmdBeginRenderPass2 = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(load("vkCmdBeginRenderPass2"));
    dev->CmdEndRenderPass2 = reinterpret_cast<PFN_vkCmdEndRenderPass2>(load("vkCmdEndRenderPass2"));
    dev->CmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(load("vkCmdBeginRendering"));
    dev->CmdEndRendering = reinterpret_cast<PFN_vkCmdEndRendering>(load("vkCmdEndRendering"));

    dev->CmdTraceRaysKHR = reinterpret_cast<PFN_vkCmdTraceRaysKHR>(load("vkCmdTraceRaysKHR"));
    dev->CmdTraceRaysIndirectKHR = reinterpret_cast<PFN_vkCmdTraceRaysIndirectKHR>(load("vkCmdTraceRaysIndirectKHR"));
    dev->CmdTraceRaysIndirect2KHR = reinterpret_cast<PFN_vkCmdTraceRaysIndirect2KHR>(load("vkCmdTraceRaysIndirect2KHR"));
    dev->CmdBuildAccelerationStructuresKHR = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(load("vkCmdBuildAccelerationStructuresKHR"));
    dev->CmdBuildAccelerationStructuresIndirectKHR = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresIndirectKHR>(load("vkCmdBuildAccelerationStructuresIndirectKHR"));
    dev->CmdDispatch = reinterpret_cast<PFN_vkCmdDispatch>(load("vkCmdDispatch"));
    dev->CmdDispatchIndirect = reinterpret_cast<PFN_vkCmdDispatchIndirect>(load("vkCmdDispatchIndirect"));

    dev->CreateQueryPool = reinterpret_cast<PFN_vkCreateQueryPool>(load("vkCreateQueryPool"));
    dev->DestroyQueryPool = reinterpret_cast<PFN_vkDestroyQueryPool>(load("vkDestroyQueryPool"));
    dev->CmdResetQueryPool = reinterpret_cast<PFN_vkCmdResetQueryPool>(load("vkCmdResetQueryPool"));
    dev->CmdWriteTimestamp = reinterpret_cast<PFN_vkCmdWriteTimestamp>(load("vkCmdWriteTimestamp"));
    dev->GetQueryPoolResults = reinterpret_cast<PFN_vkGetQueryPoolResults>(load("vkGetQueryPoolResults"));
    dev->QueuePresentKHR = reinterpret_cast<PFN_vkQueuePresentKHR>(load("vkQueuePresentKHR"));

    QueryPerformanceFrequency(&dev->qpc_freq);
    dev->benchmark.Init(g_cfg, props.deviceName, props.driverVersion, props.apiVersion, props.limits.timestampPeriod);

    // Create ring of timestamp query pools when not in passthrough mode
    if (g_cfg.enabled && !g_cfg.passthrough_mode && g_cfg.enable_gpu_timestamps &&
        dev->CreateQueryPool && dev->CmdResetQueryPool && dev->CmdWriteTimestamp && dev->GetQueryPoolResults) {
        bool all_ok = true;
        for (uint32_t i = 0; i < kFrameSlots; ++i) {
            VkQueryPoolCreateInfo qci{};
            qci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qci.queryCount = kMaxQueriesPerSlot;
            if (dev->CreateQueryPool(*pDevice, &qci, nullptr, &dev->slots[i].pool) != VK_SUCCESS) {
                all_ok = false;
                break;
            }
            dev->slots[i].frame_id.store(i == 0 ? 0 : UINT64_MAX, std::memory_order_relaxed);
            dev->slots[i].next_query.store(0, std::memory_order_relaxed);
        }
        dev->query_pools_ready = all_ok;
    }

    {
        std::unique_lock<std::shared_mutex> lk(g_dev_mu);
        g_devices[DispatchKey(*pDevice)] = dev;
    }

    g_log.Log(1, "[amd_pt] vkCreateDevice succeeded: GPU='%s' driver=%u tsPeriod=%.3fns queryPools=%d wave32Comp=%d(devFeat=%d stages=0x%x)",
              props.deviceName, props.driverVersion, props.limits.timestampPeriod,
              dev->query_pools_ready ? 1 : 0,
              dev->supports_wave32_compute ? 1 : 0,
              dev->device_has_subgroup_size_control ? 1 : 0,
              dev->required_subgroup_stages);

    if (g_cfg.enabled && !g_cfg.passthrough_mode) {
        dev->WriteActivationStatus("DEVICE_CREATED");
        if (g_cfg.startup_beep) {
            static std::atomic<bool> beeped{false};
            if (!beeped.exchange(true)) {
                std::thread([]() {
                    Beep(660, 60);
                    Sleep(40);
                    Beep(990, 90);
                }).detach();
            }
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL Hook_vkDestroyDevice(
    VkDevice device,
    const VkAllocationCallbacks* pAllocator) {
    if (!device) return;
    std::shared_ptr<DeviceData> dev;
    {
        std::unique_lock<std::shared_mutex> lk(g_dev_mu);
        auto it = g_devices.find(DispatchKey(device));
        if (it != g_devices.end()) {
            dev = it->second;
            g_devices.erase(it);
        }
    }
    if (!dev) return;

    if (g_cfg.enabled && !g_cfg.passthrough_mode) {
        dev->FlushDumpCsvs();
    }

    if (dev->DestroyQueryPool) {
        for (uint32_t i = 0; i < kFrameSlots; ++i) {
            if (dev->slots[i].pool != VK_NULL_HANDLE) {
                dev->DestroyQueryPool(device, dev->slots[i].pool, nullptr);
                dev->slots[i].pool = VK_NULL_HANDLE;
            }
        }
    }

    if (dev->DestroyDevice) {
        dev->DestroyDevice(device, pAllocator);
    }
}

// ---------- Shader & Pipeline Hooks ----------
VKAPI_ATTR VkResult VKAPI_CALL Hook_vkCreateShaderModule(
    VkDevice device,
    const VkShaderModuleCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkShaderModule* pShaderModule) {
    auto dev = GetDevice(device);
    if (!dev || !dev->CreateShaderModule) return VK_ERROR_INITIALIZATION_FAILED;

    if (!g_cfg.enabled || g_cfg.passthrough_mode || !pCreateInfo || !pCreateInfo->pCode) {
        return dev->CreateShaderModule(device, pCreateInfo, pAllocator, pShaderModule);
    }

    SpirvInfo info = InspectSpirv(pCreateInfo->pCode, pCreateInfo->codeSize);

    std::vector<uint32_t> patched_words;
    SpirvPatchStats pstats;
    VkShaderModuleCreateInfo effective_ci = *pCreateInfo;
    if (info.valid) {
        pstats = PatchSpirvModule(pCreateInfo->pCode, pCreateInfo->codeSize, info, g_cfg, patched_words);
        if (pstats.modified && !patched_words.empty()) {
            effective_ci.codeSize = patched_words.size() * sizeof(uint32_t);
            effective_ci.pCode = patched_words.data();
        }
    }

    VkResult res = dev->CreateShaderModule(device, &effective_ci, pAllocator, pShaderModule);
    if (res != VK_SUCCESS && pstats.modified) {
        // Safety fallback: if patched shader ever fails creation, retry with untouched original SPIR-V
        g_log.Log(0, "[amd_pt] WARNING: Patched shader %s_%s failed CreateShaderModule (res=%d); falling back to original.",
                  info.primary_stage_tag.c_str(), info.hash_hex.c_str(), static_cast<int>(res));
        res = dev->CreateShaderModule(device, pCreateInfo, pAllocator, pShaderModule);
        pstats.modified = false;
    }
    if (res != VK_SUCCESS || !info.valid) {
        return res;
    }

    if (pstats.modified) {
        dev->patched_shader_count.fetch_add(1, std::memory_order_relaxed);
        g_log.Log(1, "[amd_pt] Patched %s_%s: opaque=%u firstHit=%u skipTransl=%u clampTmax=%u skipBounce=%u rqFlags=%u",
                  info.primary_stage_tag.c_str(), info.hash_hex.c_str(),
                  pstats.trace_rays_opaque_patched, pstats.trace_rays_firsthit_patched,
                  pstats.trace_rays_translucent_skipped, pstats.trace_rays_tmax_clamped,
                  pstats.trace_rays_bounce_skipped, pstats.rayquery_flags_patched);
    }

    bool should_dump = g_cfg.dump_all_shaders ||
                       (g_cfg.dump_rt_shaders && info.IsRayTracingRelated()) ||
                       (g_cfg.dump_all_compute_shaders && info.is_compute);

    std::string dumped_rel;
    bool first_seen = false;
    {
        std::unique_lock<std::shared_mutex> lk(dev->res_mu);
        first_seen = (dev->dumped_shader_hashes.find(info.hash) == dev->dumped_shader_hashes.end());
        if (first_seen) {
            dev->dumped_shader_hashes.insert(info.hash);
            if (should_dump) {
                dumped_rel = "shaders/" + info.primary_stage_tag + "_" + info.hash_hex + ".spv";
            }
            dev->all_seen_shaders.push_back(ShaderRecord{info, dumped_rel});
        }
        dev->shader_modules[*pShaderModule] = ShaderRecord{info, dumped_rel};
    }

    if (first_seen && should_dump && !dumped_rel.empty()) {
        std::filesystem::path out_path = std::filesystem::path(g_cfg.output_dir) / "dumps" / dumped_rel;
        std::error_code ec;
        std::filesystem::create_directories(out_path.parent_path(), ec);
        std::ofstream out(out_path, std::ios::binary);
        if (out.is_open()) {
            out.write(reinterpret_cast<const char*>(pCreateInfo->pCode),
                      static_cast<std::streamsize>(pCreateInfo->codeSize));
        }
    }

    return res;
}

VKAPI_ATTR void VKAPI_CALL Hook_vkDestroyShaderModule(
    VkDevice device,
    VkShaderModule shaderModule,
    const VkAllocationCallbacks* pAllocator) {
    auto dev = GetDevice(device);
    if (!dev) return;
    if (shaderModule != VK_NULL_HANDLE) {
        std::unique_lock<std::shared_mutex> lk(dev->res_mu);
        dev->shader_modules.erase(shaderModule);
    }
    if (dev->DestroyShaderModule) {
        dev->DestroyShaderModule(device, shaderModule, pAllocator);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_vkCreateRayTracingPipelinesKHR(
    VkDevice device,
    VkDeferredOperationKHR deferredOperation,
    VkPipelineCache pipelineCache,
    uint32_t createInfoCount,
    const VkRayTracingPipelineCreateInfoKHR* pCreateInfos,
    const VkAllocationCallbacks* pAllocator,
    VkPipeline* pPipelines) {
    auto dev = GetDevice(device);
    if (!dev || !dev->CreateRayTracingPipelinesKHR) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = dev->CreateRayTracingPipelinesKHR(
        device, deferredOperation, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    if ((res != VK_SUCCESS && res != VK_OPERATION_DEFERRED_KHR && res != VK_OPERATION_NOT_DEFERRED_KHR) ||
        !g_cfg.enabled || g_cfg.passthrough_mode) {
        return res;
    }

    {
        std::unique_lock<std::shared_mutex> lk(dev->res_mu);
        for (uint32_t i = 0; i < createInfoCount; ++i) {
            if (pPipelines[i] == VK_NULL_HANDLE) continue;
            const auto& ci = pCreateInfos[i];
            std::ostringstream sh;
            for (uint32_t s = 0; s < ci.stageCount; ++s) {
                if (s > 0) sh << ";";
                auto it = dev->shader_modules.find(ci.pStages[s].module);
                if (it != dev->shader_modules.end()) {
                    sh << it->second.info.primary_stage_tag << ":" << it->second.info.hash_hex;
                } else {
                    sh << "unk:0";
                }
            }
            std::string sh_str = sh.str();
            PipelineRecord pr;
            pr.is_rt_pipeline = true;
            pr.pipeline_hash = Fnv1a64(sh_str.data(), sh_str.size());
            pr.shader_hashes = sh_str;
            pr.stage_count = ci.stageCount;
            pr.group_count = ci.groupCount;
            pr.max_recursion_depth = ci.maxPipelineRayRecursionDepth;
            pr.create_flags = ci.flags;
            dev->pipelines[pPipelines[i]] = pr;
            dev->all_rt_and_rq_pipelines.push_back(pr);

            g_log.Log(1, "[amd_pt] RT Pipeline created: hash=%s stages=%u groups=%u maxRec=%u",
                      Hex64(pr.pipeline_hash).c_str(), pr.stage_count, pr.group_count, pr.max_recursion_depth);
        }
    }

    dev->WriteActivationStatus("RT_PIPELINE_PATCHED");
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_vkCreateComputePipelines(
    VkDevice device,
    VkPipelineCache pipelineCache,
    uint32_t createInfoCount,
    const VkComputePipelineCreateInfo* pCreateInfos,
    const VkAllocationCallbacks* pAllocator,
    VkPipeline* pPipelines) {
    auto dev = GetDevice(device);
    if (!dev || !dev->CreateComputePipelines) return VK_ERROR_INITIALIZATION_FAILED;

    // Optional lossless Wave32 subgroup size forcing on eligible compute shaders
    const VkComputePipelineCreateInfo* effective_infos = pCreateInfos;
    std::vector<VkComputePipelineCreateInfo> patched_infos;
    std::vector<VkPipelineShaderStageRequiredSubgroupSizeCreateInfo> sg_infos;
    uint32_t wave32_patched = 0;

    if (g_cfg.enabled && !g_cfg.passthrough_mode && g_cfg.force_wave32_compute > 0 &&
        dev->supports_wave32_compute && dev->device_has_subgroup_size_control &&
        createInfoCount > 0 && pCreateInfos) {
        patched_infos.assign(pCreateInfos, pCreateInfos + createInfoCount);
        sg_infos.resize(createInfoCount);

        std::shared_lock<std::shared_mutex> lk(dev->res_mu);
        for (uint32_t i = 0; i < createInfoCount; ++i) {
            auto it = dev->shader_modules.find(patched_infos[i].stage.module);
            if (it == dev->shader_modules.end()) continue;
            const auto& info = it->second.info;

            bool match = (g_cfg.force_wave32_compute == 1 && info.IsRayTracingRelated()) ||
                         (g_cfg.force_wave32_compute >= 2);
            if (!match) continue;
            if (!g_cfg.wave32_blocklist.empty() &&
                g_cfg.wave32_blocklist.find(info.hash_hex) != std::string::npos) {
                g_log.Log(1, "[amd_pt] Skipping Wave32 on blocklisted compute shader %s", info.hash_hex.c_str());
                continue;
            }
            if (info.op_subgroup_count > 0 || info.cap_subgroup_ballot || info.cap_group_non_uniform) continue;

            uint32_t wg_threads = info.local_size_x * info.local_size_y * info.local_size_z;
            if (wg_threads == 0 || (wg_threads % 32u) != 0) continue;

            // Skip if stage already specifies required subgroup size
            bool already_has_sg = false;
            for (const auto* p = reinterpret_cast<const VkBaseInStructure*>(patched_infos[i].stage.pNext);
                 p != nullptr; p = p->pNext) {
                if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO) {
                    already_has_sg = true;
                    break;
                }
            }
            if (already_has_sg) continue;

            sg_infos[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO;
            sg_infos[i].pNext = const_cast<void*>(patched_infos[i].stage.pNext);
            sg_infos[i].requiredSubgroupSize = 32;
            patched_infos[i].stage.pNext = &sg_infos[i];
            patched_infos[i].stage.flags &= ~VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT;
            wave32_patched++;
        }
        if (wave32_patched > 0) {
            effective_infos = patched_infos.data();
        }
    }

    VkResult res = dev->CreateComputePipelines(device, pipelineCache, createInfoCount, effective_infos, pAllocator, pPipelines);
    if (res != VK_SUCCESS && wave32_patched > 0) {
        g_log.Log(0, "[amd_pt] WARNING: Wave32 compute pipeline creation returned %d; retrying untouched.", static_cast<int>(res));
        res = dev->CreateComputePipelines(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
        wave32_patched = 0;
    }
    if (wave32_patched > 0) {
        dev->wave32_pipeline_count.fetch_add(wave32_patched, std::memory_order_relaxed);
        g_log.Log(1, "[amd_pt] Forced Wave32 on %u compute pipeline(s)", wave32_patched);
    }
    if (res != VK_SUCCESS || !g_cfg.enabled || g_cfg.passthrough_mode) {
        return res;
    }

    {
        std::unique_lock<std::shared_mutex> lk(dev->res_mu);
        for (uint32_t i = 0; i < createInfoCount; ++i) {
            if (pPipelines[i] == VK_NULL_HANDLE) continue;
            auto it = dev->shader_modules.find(pCreateInfos[i].stage.module);
            if (it == dev->shader_modules.end()) continue;

            const auto& info = it->second.info;
            PipelineRecord pr;
            pr.is_rt_pipeline = false;
            pr.is_rayquery_compute = info.IsRayTracingRelated();
            pr.pipeline_hash = info.hash;
            pr.shader_hashes = info.primary_stage_tag + ":" + info.hash_hex;
            pr.stage_count = 1;
            pr.create_flags = pCreateInfos[i].flags;
            dev->pipelines[pPipelines[i]] = pr;
            if (pr.is_rayquery_compute) {
                dev->all_rt_and_rq_pipelines.push_back(pr);
            }
        }
    }

    return res;
}

VKAPI_ATTR void VKAPI_CALL Hook_vkDestroyPipeline(
    VkDevice device,
    VkPipeline pipeline,
    const VkAllocationCallbacks* pAllocator) {
    auto dev = GetDevice(device);
    if (!dev) return;
    if (pipeline != VK_NULL_HANDLE) {
        std::unique_lock<std::shared_mutex> lk(dev->res_mu);
        dev->pipelines.erase(pipeline);
    }
    if (dev->DestroyPipeline) {
        dev->DestroyPipeline(device, pipeline, pAllocator);
    }
}

// ---------- Command Pool & Command Buffer Lifecycle ----------
VKAPI_ATTR VkResult VKAPI_CALL Hook_vkCreateCommandPool(
    VkDevice device,
    const VkCommandPoolCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator,
    VkCommandPool* pCommandPool) {
    auto dev = GetDevice(device);
    if (!dev || !dev->CreateCommandPool) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = dev->CreateCommandPool(device, pCreateInfo, pAllocator, pCommandPool);
    if (res == VK_SUCCESS && pCreateInfo) {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        dev->cmd_pool_qf[*pCommandPool] = pCreateInfo->queueFamilyIndex;
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL Hook_vkDestroyCommandPool(
    VkDevice device,
    VkCommandPool commandPool,
    const VkAllocationCallbacks* pAllocator) {
    auto dev = GetDevice(device);
    if (!dev) return;
    if (commandPool != VK_NULL_HANDLE) {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        dev->cmd_pool_qf.erase(commandPool);
    }
    if (dev->DestroyCommandPool) {
        dev->DestroyCommandPool(device, commandPool, pAllocator);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_vkAllocateCommandBuffers(
    VkDevice device,
    const VkCommandBufferAllocateInfo* pAllocateInfo,
    VkCommandBuffer* pCommandBuffers) {
    auto dev = GetDevice(device);
    if (!dev || !dev->AllocateCommandBuffers) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = dev->AllocateCommandBuffers(device, pAllocateInfo, pCommandBuffers);
    if (res == VK_SUCCESS && pAllocateInfo) {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        uint32_t qf = UINT32_MAX;
        auto it = dev->cmd_pool_qf.find(pAllocateInfo->commandPool);
        if (it != dev->cmd_pool_qf.end()) qf = it->second;
        bool ts_ok = (qf < dev->qf_timestamp_bits.size() && dev->qf_timestamp_bits[qf] > 0);
        for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; ++i) {
            CmdBufState st;
            st.queue_family_index = qf;
            st.supports_timestamps = ts_ok;
            dev->cmd_bufs[pCommandBuffers[i]] = st;
        }
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL Hook_vkFreeCommandBuffers(
    VkDevice device,
    VkCommandPool commandPool,
    uint32_t commandBufferCount,
    const VkCommandBuffer* pCommandBuffers) {
    auto dev = GetDevice(device);
    if (!dev) return;
    if (pCommandBuffers) {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        for (uint32_t i = 0; i < commandBufferCount; ++i) {
            dev->cmd_bufs.erase(pCommandBuffers[i]);
        }
    }
    if (dev->FreeCommandBuffers) {
        dev->FreeCommandBuffers(device, commandPool, commandBufferCount, pCommandBuffers);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_vkBeginCommandBuffer(
    VkCommandBuffer commandBuffer,
    const VkCommandBufferBeginInfo* pBeginInfo) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->BeginCommandBuffer) return VK_ERROR_INITIALIZATION_FAILED;
    {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        auto it = dev->cmd_bufs.find(commandBuffer);
        if (it != dev->cmd_bufs.end()) {
            it->second.inside_render_pass = false;
            it->second.bound_rt_pipeline = VK_NULL_HANDLE;
            it->second.bound_compute_pipeline = VK_NULL_HANDLE;
        }
    }
    return dev->BeginCommandBuffer(commandBuffer, pBeginInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_vkResetCommandBuffer(
    VkCommandBuffer commandBuffer,
    VkCommandBufferResetFlags flags) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->ResetCommandBuffer) return VK_ERROR_INITIALIZATION_FAILED;
    {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        auto it = dev->cmd_bufs.find(commandBuffer);
        if (it != dev->cmd_bufs.end()) {
            it->second.inside_render_pass = false;
            it->second.bound_rt_pipeline = VK_NULL_HANDLE;
            it->second.bound_compute_pipeline = VK_NULL_HANDLE;
        }
    }
    return dev->ResetCommandBuffer(commandBuffer, flags);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdBindPipeline(
    VkCommandBuffer commandBuffer,
    VkPipelineBindPoint pipelineBindPoint,
    VkPipeline pipeline) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdBindPipeline) return;
    if (g_cfg.enabled && !g_cfg.passthrough_mode &&
        (pipelineBindPoint == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR ||
         pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE)) {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        auto it = dev->cmd_bufs.find(commandBuffer);
        if (it != dev->cmd_bufs.end()) {
            if (pipelineBindPoint == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR) {
                it->second.bound_rt_pipeline = pipeline;
            } else {
                it->second.bound_compute_pipeline = pipeline;
            }
        }
    }
    dev->CmdBindPipeline(commandBuffer, pipelineBindPoint, pipeline);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdBeginRenderPass(
    VkCommandBuffer commandBuffer,
    const VkRenderPassBeginInfo* pRenderPassBegin,
    VkSubpassContents contents) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdBeginRenderPass) return;
    {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        auto it = dev->cmd_bufs.find(commandBuffer);
        if (it != dev->cmd_bufs.end()) it->second.inside_render_pass = true;
    }
    dev->CmdBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdEndRenderPass(VkCommandBuffer commandBuffer) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdEndRenderPass) return;
    dev->CmdEndRenderPass(commandBuffer);
    std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
    auto it = dev->cmd_bufs.find(commandBuffer);
    if (it != dev->cmd_bufs.end()) it->second.inside_render_pass = false;
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdBeginRenderPass2(
    VkCommandBuffer commandBuffer,
    const VkRenderPassBeginInfo* pRenderPassBegin,
    const VkSubpassBeginInfo* pSubpassBeginInfo) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdBeginRenderPass2) return;
    {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        auto it = dev->cmd_bufs.find(commandBuffer);
        if (it != dev->cmd_bufs.end()) it->second.inside_render_pass = true;
    }
    dev->CmdBeginRenderPass2(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdEndRenderPass2(
    VkCommandBuffer commandBuffer,
    const VkSubpassEndInfo* pSubpassEndInfo) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdEndRenderPass2) return;
    dev->CmdEndRenderPass2(commandBuffer, pSubpassEndInfo);
    std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
    auto it = dev->cmd_bufs.find(commandBuffer);
    if (it != dev->cmd_bufs.end()) it->second.inside_render_pass = false;
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdBeginRendering(
    VkCommandBuffer commandBuffer,
    const VkRenderingInfo* pRenderingInfo) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdBeginRendering) return;
    {
        std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
        auto it = dev->cmd_bufs.find(commandBuffer);
        if (it != dev->cmd_bufs.end()) it->second.inside_render_pass = true;
    }
    dev->CmdBeginRendering(commandBuffer, pRenderingInfo);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdEndRendering(VkCommandBuffer commandBuffer) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdEndRendering) return;
    dev->CmdEndRendering(commandBuffer);
    std::unique_lock<std::shared_mutex> lk(dev->cmd_mu);
    auto it = dev->cmd_bufs.find(commandBuffer);
    if (it != dev->cmd_bufs.end()) it->second.inside_render_pass = false;
}

// ---------- Ray Tracing, Acceleration Structure & Compute Hooks ----------
void LookupBoundPipeline(DeviceData* dev, VkCommandBuffer cmd, bool rt, uint64_t* out_hash, std::string* out_shaders, bool* out_is_rq) {
    *out_hash = 0;
    *out_is_rq = false;
    VkPipeline pipe = VK_NULL_HANDLE;
    {
        std::shared_lock<std::shared_mutex> lk(dev->cmd_mu);
        auto it = dev->cmd_bufs.find(cmd);
        if (it != dev->cmd_bufs.end()) {
            pipe = rt ? it->second.bound_rt_pipeline : it->second.bound_compute_pipeline;
        }
    }
    if (pipe == VK_NULL_HANDLE) return;
    std::shared_lock<std::shared_mutex> lk(dev->res_mu);
    auto pit = dev->pipelines.find(pipe);
    if (pit != dev->pipelines.end()) {
        *out_hash = pit->second.pipeline_hash;
        *out_shaders = pit->second.shader_hashes;
        *out_is_rq = pit->second.is_rayquery_compute;
    }
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdTraceRaysKHR(
    VkCommandBuffer commandBuffer,
    const VkStridedDeviceAddressRegionKHR* pRaygenShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR* pMissShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR* pHitShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR* pCallableShaderBindingTable,
    uint32_t width,
    uint32_t height,
    uint32_t depth) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdTraceRaysKHR) return;

    // Optional temporal half-rate for the low-res SHaRC/GI cache pass (e.g. 512x288)
    if (g_cfg.enabled && !g_cfg.passthrough_mode && g_cfg.lowres_rt_frame_skip > 1 &&
        width >= 128 && width <= 640 && height >= 128 && height <= 360 && depth == 1) {
        uint64_t fid = dev->active_frame_id.load(std::memory_order_relaxed);
        if ((fid % static_cast<uint64_t>(g_cfg.lowres_rt_frame_skip)) != 0) {
            return;
        }
    }

    ActiveTimestampSpan span;
    if (dev->benchmark.IsProfilingActive()) {
        uint64_t ph = 0;
        std::string sh;
        bool rq = false;
        LookupBoundPipeline(dev.get(), commandBuffer, true, &ph, &sh, &rq);
        // Split each distinct TraceRays dispatch (by raygen SBT offset & dimensions) so multi-pass RT pipelines show separately!
        uint64_t rgen_addr = pRaygenShaderBindingTable ? pRaygenShaderBindingTable->deviceAddress : 0ULL;
        uint64_t key_words[4] = { ph, rgen_addr & 0xFFFFULL, (static_cast<uint64_t>(width) << 32) | height, depth };
        uint64_t split_hash = Fnv1a64(key_words, sizeof(key_words));
        char tag[96];
        std::snprintf(tag, sizeof(tag), "sbt=0x%04llx|dim=%ux%ux%u|",
                      static_cast<unsigned long long>(rgen_addr & 0xFFFFULL), width, height, depth);
        span = BeginGpuSpan(dev.get(), commandBuffer, PassKind::TraceRays, split_hash, std::string(tag) + sh, width, height, depth, 0);
    }

    dev->CmdTraceRaysKHR(commandBuffer, pRaygenShaderBindingTable, pMissShaderBindingTable,
                         pHitShaderBindingTable, pCallableShaderBindingTable, width, height, depth);

    EndGpuSpan(dev.get(), commandBuffer, span);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdTraceRaysIndirectKHR(
    VkCommandBuffer commandBuffer,
    const VkStridedDeviceAddressRegionKHR* pRaygenShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR* pMissShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR* pHitShaderBindingTable,
    const VkStridedDeviceAddressRegionKHR* pCallableShaderBindingTable,
    VkDeviceAddress indirectDeviceAddress) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdTraceRaysIndirectKHR) return;

    ActiveTimestampSpan span;
    if (dev->benchmark.IsProfilingActive()) {
        uint64_t ph = 0;
        std::string sh;
        bool rq = false;
        LookupBoundPipeline(dev.get(), commandBuffer, true, &ph, &sh, &rq);
        span = BeginGpuSpan(dev.get(), commandBuffer, PassKind::TraceRays, ph, sh, 0, 0, 0, 0);
    }

    dev->CmdTraceRaysIndirectKHR(commandBuffer, pRaygenShaderBindingTable, pMissShaderBindingTable,
                                 pHitShaderBindingTable, pCallableShaderBindingTable, indirectDeviceAddress);

    EndGpuSpan(dev.get(), commandBuffer, span);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdTraceRaysIndirect2KHR(
    VkCommandBuffer commandBuffer,
    VkDeviceAddress indirectDeviceAddress) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdTraceRaysIndirect2KHR) return;

    ActiveTimestampSpan span;
    if (dev->benchmark.IsProfilingActive()) {
        uint64_t ph = 0;
        std::string sh;
        bool rq = false;
        LookupBoundPipeline(dev.get(), commandBuffer, true, &ph, &sh, &rq);
        span = BeginGpuSpan(dev.get(), commandBuffer, PassKind::TraceRays, ph, sh, 0, 0, 0, 0);
    }

    dev->CmdTraceRaysIndirect2KHR(commandBuffer, indirectDeviceAddress);

    EndGpuSpan(dev.get(), commandBuffer, span);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdBuildAccelerationStructuresKHR(
    VkCommandBuffer commandBuffer,
    uint32_t infoCount,
    const VkAccelerationStructureBuildGeometryInfoKHR* pInfos,
    const VkAccelerationStructureBuildRangeInfoKHR* const* ppBuildRangeInfos) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdBuildAccelerationStructuresKHR) return;

    ActiveTimestampSpan span;
    if (dev->benchmark.IsProfilingActive() && infoCount > 0 && pInfos) {
        bool has_tlas = false;
        uint64_t tlas_inst = 0;
        uint32_t total_geoms = 0;
        for (uint32_t i = 0; i < infoCount; ++i) {
            total_geoms += pInfos[i].geometryCount;
            if (pInfos[i].type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) {
                has_tlas = true;
                if (ppBuildRangeInfos && ppBuildRangeInfos[i]) {
                    for (uint32_t g = 0; g < pInfos[i].geometryCount; ++g) {
                        tlas_inst += ppBuildRangeInfos[i][g].primitiveCount;
                    }
                }
            }
        }
        PassKind kind = has_tlas ? PassKind::AccelBuildTLAS : PassKind::AccelBuildBLAS;
        span = BeginGpuSpan(dev.get(), commandBuffer, kind,
                            has_tlas ? 0x1001ULL : 0x1002ULL,
                            has_tlas ? "TLAS_BUILD" : "BLAS_BUILD",
                            infoCount, total_geoms, 0, tlas_inst);
    }

    dev->CmdBuildAccelerationStructuresKHR(commandBuffer, infoCount, pInfos, ppBuildRangeInfos);

    EndGpuSpan(dev.get(), commandBuffer, span);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdBuildAccelerationStructuresIndirectKHR(
    VkCommandBuffer commandBuffer,
    uint32_t infoCount,
    const VkAccelerationStructureBuildGeometryInfoKHR* pInfos,
    const VkDeviceAddress* pIndirectDeviceAddresses,
    const uint32_t* pIndirectStrides,
    const uint32_t* const* ppMaxPrimitiveCounts) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdBuildAccelerationStructuresIndirectKHR) return;

    ActiveTimestampSpan span;
    if (dev->benchmark.IsProfilingActive() && infoCount > 0 && pInfos) {
        bool has_tlas = false;
        for (uint32_t i = 0; i < infoCount; ++i) {
            if (pInfos[i].type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) has_tlas = true;
        }
        PassKind kind = has_tlas ? PassKind::AccelBuildTLAS : PassKind::AccelBuildBLAS;
        span = BeginGpuSpan(dev.get(), commandBuffer, kind,
                            has_tlas ? 0x1003ULL : 0x1004ULL,
                            has_tlas ? "TLAS_BUILD_INDIRECT" : "BLAS_BUILD_INDIRECT",
                            infoCount, 0, 0, 0);
    }

    dev->CmdBuildAccelerationStructuresIndirectKHR(
        commandBuffer, infoCount, pInfos, pIndirectDeviceAddresses, pIndirectStrides, ppMaxPrimitiveCounts);

    EndGpuSpan(dev.get(), commandBuffer, span);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdDispatch(
    VkCommandBuffer commandBuffer,
    uint32_t groupCountX,
    uint32_t groupCountY,
    uint32_t groupCountZ) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdDispatch) return;

    ActiveTimestampSpan span;
    if (dev->benchmark.IsProfilingActive()) {
        uint64_t ph = 0;
        std::string sh;
        bool is_rq = false;
        LookupBoundPipeline(dev.get(), commandBuffer, false, &ph, &sh, &is_rq);
        if (is_rq || g_cfg.profile_all_compute) {
            span = BeginGpuSpan(dev.get(), commandBuffer,
                                is_rq ? PassKind::RayQueryCompute : PassKind::OtherCompute,
                                ph, sh, groupCountX, groupCountY, groupCountZ, 0);
        }
    }

    dev->CmdDispatch(commandBuffer, groupCountX, groupCountY, groupCountZ);

    EndGpuSpan(dev.get(), commandBuffer, span);
}

VKAPI_ATTR void VKAPI_CALL Hook_vkCmdDispatchIndirect(
    VkCommandBuffer commandBuffer,
    VkBuffer buffer,
    VkDeviceSize offset) {
    auto dev = GetDevice(commandBuffer);
    if (!dev || !dev->CmdDispatchIndirect) return;

    ActiveTimestampSpan span;
    if (dev->benchmark.IsProfilingActive()) {
        uint64_t ph = 0;
        std::string sh;
        bool is_rq = false;
        LookupBoundPipeline(dev.get(), commandBuffer, false, &ph, &sh, &is_rq);
        if (is_rq || g_cfg.profile_all_compute) {
            span = BeginGpuSpan(dev.get(), commandBuffer,
                                is_rq ? PassKind::RayQueryCompute : PassKind::OtherCompute,
                                ph, sh, 0, 0, 0, 0);
        }
    }

    dev->CmdDispatchIndirect(commandBuffer, buffer, offset);

    EndGpuSpan(dev.get(), commandBuffer, span);
}

// ---------- Present & Non-Blocking GPU Timestamp Readback ----------
void ReadbackCompletedSlot(DeviceData* dev, uint64_t target_frame_id) {
    if (!dev->query_pools_ready) return;
    FrameQuerySlot* slot = &dev->slots[target_frame_id % kFrameSlots];
    if (slot->frame_id.load(std::memory_order_acquire) != target_frame_id) return;

    uint32_t count = std::min(slot->next_query.load(std::memory_order_acquire), kMaxQueriesPerSlot);
    if (count < 2) return;

    std::vector<SpanMeta> spans;
    {
        std::lock_guard<std::mutex> lk(slot->spans_mu);
        spans = slot->spans;
    }
    if (spans.empty()) return;

    // 2 uint64_t per query: [timestamp, availability]
    std::vector<uint64_t> data(static_cast<size_t>(count) * 2u, 0);
    VkResult res = dev->GetQueryPoolResults(
        dev->device, slot->pool, 0, count,
        data.size() * sizeof(uint64_t), data.data(),
        2u * sizeof(uint64_t),
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (res != VK_SUCCESS && res != VK_NOT_READY) return;

    const double ns_to_ms = static_cast<double>(dev->props.limits.timestampPeriod) * 1e-6;
    std::vector<GpuPassSample> samples;
    samples.reserve(spans.size());

    for (const auto& s : spans) {
        if (s.query_start + 1 >= count) continue;
        size_t i0 = static_cast<size_t>(s.query_start) * 2u;
        size_t i1 = static_cast<size_t>(s.query_start + 1) * 2u;
        uint64_t ts0 = data[i0];
        uint64_t av0 = data[i0 + 1];
        uint64_t ts1 = data[i1];
        uint64_t av1 = data[i1 + 1];
        if (av0 == 0 || av1 == 0 || ts1 < ts0) continue;

        GpuPassSample sample;
        sample.kind = s.kind;
        sample.pipeline_hash = s.pipeline_hash;
        sample.shader_hashes = s.shader_hashes;
        sample.gpu_ms = static_cast<double>(ts1 - ts0) * ns_to_ms;
        sample.dim_x = s.dim_x;
        sample.dim_y = s.dim_y;
        sample.dim_z = s.dim_z;
        sample.tlas_instances = s.tlas_instances;
        samples.push_back(std::move(sample));
    }

    if (!samples.empty()) {
        dev->benchmark.OnGpuFrameResults(target_frame_id, samples);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL Hook_vkQueuePresentKHR(
    VkQueue queue,
    const VkPresentInfoKHR* pPresentInfo) {
    auto dev = GetDevice(queue);
    if (!dev || !dev->QueuePresentKHR) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = dev->QueuePresentKHR(queue, pPresentInfo);
    if (!g_cfg.enabled) return res;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    bool dump_pressed = false;
    {
        std::lock_guard<std::mutex> lk(dev->present_mu);
        double present_ms = 0.0;
        if (dev->has_last_present && dev->qpc_freq.QuadPart > 0) {
            present_ms = static_cast<double>(now.QuadPart - dev->last_present_qpc.QuadPart) * 1000.0 /
                         static_cast<double>(dev->qpc_freq.QuadPart);
        }
        dev->last_present_qpc = now;
        dev->has_last_present = true;

        uint64_t cur_fid = dev->active_frame_id.load(std::memory_order_acquire);

        // Read back GPU timestamps from 4 frames ago (non-blocking)
        if (!g_cfg.passthrough_mode && cur_fid >= 4) {
            ReadbackCompletedSlot(dev.get(), cur_fid - 4);
        }

        // Advance present frame + check hotkeys
        dump_pressed = dev->benchmark.OnPresent(present_ms, cur_fid, nullptr);

        // Prepare next frame's query ring slot (7 frames old, already drained)
        uint64_t next_fid = cur_fid + 1;
        if (!g_cfg.passthrough_mode && dev->query_pools_ready) {
            FrameQuerySlot* next_slot = &dev->slots[next_fid % kFrameSlots];
            {
                std::lock_guard<std::mutex> slk(next_slot->spans_mu);
                next_slot->spans.clear();
            }
            next_slot->next_query.store(0, std::memory_order_relaxed);
            next_slot->frame_id.store(next_fid, std::memory_order_release);
        }
        dev->active_frame_id.store(next_fid, std::memory_order_release);
    }

    if (dump_pressed && !g_cfg.passthrough_mode) {
        dev->FlushDumpCsvs();
    }

    return res;
}

} // namespace
} // namespace amdpt

// ---------- Exported Vulkan Layer Entrypoints ----------
extern "C" {

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!pName) return nullptr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr);
    }

    auto dev = amdpt::GetDevice(device);
    if (!dev || !dev->next_gdpa) return nullptr;

    PFN_vkVoidFunction next_fn = dev->next_gdpa(device, pName);
    if (!next_fn) return nullptr; // Never claim support for an extension the driver doesn't implement!

    // For non-DOOM processes (or when disabled), only hook vkDestroyDevice for clean teardown -> 0% overhead
    if (!amdpt::g_cfg.enabled) {
        if (std::strcmp(pName, "vkDestroyDevice") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(amdpt::Hook_vkDestroyDevice);
        }
        return next_fn;
    }

#define INTERCEPT(name) \
    if (std::strcmp(pName, #name) == 0) return reinterpret_cast<PFN_vkVoidFunction>(amdpt::Hook_##name)

    INTERCEPT(vkDestroyDevice);
    INTERCEPT(vkCreateCommandPool);
    INTERCEPT(vkDestroyCommandPool);
    INTERCEPT(vkAllocateCommandBuffers);
    INTERCEPT(vkFreeCommandBuffers);
    INTERCEPT(vkBeginCommandBuffer);
    INTERCEPT(vkResetCommandBuffer);
    INTERCEPT(vkCreateShaderModule);
    INTERCEPT(vkDestroyShaderModule);
    INTERCEPT(vkCreateRayTracingPipelinesKHR);
    INTERCEPT(vkCreateComputePipelines);
    INTERCEPT(vkDestroyPipeline);
    INTERCEPT(vkCmdBindPipeline);
    INTERCEPT(vkCmdBeginRenderPass);
    INTERCEPT(vkCmdEndRenderPass);
    INTERCEPT(vkCmdBeginRenderPass2);
    INTERCEPT(vkCmdEndRenderPass2);
    INTERCEPT(vkCmdBeginRendering);
    INTERCEPT(vkCmdEndRendering);
    INTERCEPT(vkCmdTraceRaysKHR);
    INTERCEPT(vkCmdTraceRaysIndirectKHR);
    INTERCEPT(vkCmdTraceRaysIndirect2KHR);
    INTERCEPT(vkCmdBuildAccelerationStructuresKHR);
    INTERCEPT(vkCmdBuildAccelerationStructuresIndirectKHR);
    INTERCEPT(vkCmdDispatch);
    INTERCEPT(vkCmdDispatchIndirect);
    INTERCEPT(vkQueuePresentKHR);

#undef INTERCEPT
    return next_fn;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) return nullptr;

    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(vkGetInstanceProcAddr);
    }
    if (std::strcmp(pName, "vkCreateInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(amdpt::Hook_vkCreateInstance);
    }
    if (std::strcmp(pName, "vkDestroyInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(amdpt::Hook_vkDestroyInstance);
    }
    if (std::strcmp(pName, "vkCreateDevice") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(amdpt::Hook_vkCreateDevice);
    }
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr);
    }

    auto inst = amdpt::GetInstance(instance);
    if (!inst || !inst->next_gipa) return nullptr;
    return inst->next_gipa(instance, pName);
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion >= 2) {
        pVersionStruct->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
        pVersionStruct->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
        pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion > 2) {
        pVersionStruct->loaderLayerInterfaceVersion = 2;
    }
    return VK_SUCCESS;
}

} // extern "C"
