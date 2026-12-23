// Vulkan renderer: see renderer_vk.h.
//
// D3D9 -> Vulkan in brief:
//   - shaders: vkd3d-shader translates each D3D9 token stream to SPIR-V when the game creates it. A pixel shader has a
//     variant per alpha-test state (vkd3d's ALPHA_TEST parameters); a vertex shader a variant per pixel shader it is
//     drawn with (shader model 3 links varyings by semantic: vkd3d_shader_build_varying_map).
//   - descriptors: one push-descriptor set for both stages: binding 0/1 the vertex/pixel float constants (c#) as uniform
//     buffers in a per-frame arena, 2..5 the vertex texture samplers, 6..21 the pixel samplers (combined image samplers).
//   - state: Vulkan 1.3 dynamic state covers viewport, scissor, cull, winding, topology, depth, stencil, bias and blend
//     constants, so a pipeline is fixed by its shader variants, vertex layout, attachment formats and blend state.
//   - formats: D3D formats Vulkan lacks become image-view swizzles (L8, A8L8, A8, X8R8G8B8, R16F/R32F's 1-filled
//     channels); integer vertex types become USCALED/SSCALED (D3D9 reads them as floats).
//   - y: D3D9's clip space has y up and its pixel centres on integers: the viewport is flipped (negative height) and
//     moved by half a pixel.
//   - order: the game may rewrite a buffer or texture between two draws of a frame, so uploads are copies recorded in
//     stream order (rendering ends around them). Every image stays in the GENERAL layout and a global barrier follows
//     each rendering and each copy: simple and correct first; finer tracking is a later optimisation.
#include "renderer_vk.h"
#include "fxaa_spv.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <atomic>
#ifdef __SWITCH__
#include <switch/arm/counter.h>
#endif
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

extern "C" {
#include <vkd3d_shader.h>
}
#include <zlib.h>

#include "pal.h"
#include "pal_d3d9.h"
#include "megaton_ui.h"
#include "megaton_perf.h"
#include "guest_heap.h"

extern "C" void pal_frame_done_notify();
extern "C" uint32_t pal_frames_ahead();
extern "C" uint64_t* fnv_present_stats();
void host_flush_log();                               // host_posix.cpp (global scope): flush the batched log to the card now

namespace {
// ---- logging -------------------------------------------------------------------------------------------------------
void rlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void rlog(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fnv_host_log(buf);
}
// A readable name for the VkResult codes a crash is likely to surface.
static const char* vk_result_name(VkResult r)
{
    switch (r)
    {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        default: return "VK_ERROR_?";
    }
}
// The Switch's GPU driver can kill the process (svcBreak) on a bad submit without ever returning an error to us, and
// the log is only flushed once a second, so the frame that crashed is normally gone. With crash logging on, present()
// flushes the log every frame: a silent driver abort then loses at most that one frame. FNV_CRASH_LOG=0 turns it off.
static bool crash_log()
{
    static const bool on = [] { const char* e = getenv("FNV_CRASH_LOG"); return !e || strcmp(e, "0"); }();
    return on;
}
// where the renderer thread's time goes, logged every 5 s: waiting for the game (an empty draw ring: the game's CPU
// work is the limit), for a swapchain image (vsync), for the GPU (the GPU is the limit), and the rest (translating)
struct Perf { double idle = 0, acquire = 0, gpu = 0, gpu_busy = 0; double last_frame = 0, max_frame = 0;
              uint64_t frames = 0, gpu_frames = 0; uint32_t slow40 = 0, slow60 = 0;
              uint32_t hist[kPerfHistBuckets] = {};   // frame time between presents, 1 ms buckets (megaton_perf.h)
              std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now(); } g_perf;
double perf_now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
// Session-wide frame statistics for the stats overlay: they never reset with the 5 s [perf] window. The worst frame
// since the first one, the average fps, a whole-session histogram for the 1% low, and the last 64 half-second slices
// (the worst frame in each) for the stutter graph.
struct SessionStats
{
    uint64_t frames = 0;
    double ms_sum = 0, worst_ms = 0, t_first = 0;
    uint32_t hist[kPerfHistBuckets] = {};
    uint16_t spark[64] = {};
    uint32_t spark_n = 0, spark_head = 0, spark_max = 0;
    double slice_t = 0, slice_worst = 0;
};
SessionStats g_sess;
double g_t_init = perf_now();                    // boot-relative times in the log
std::mutex g_warn_mx;
std::map<std::string, int> g_warned;
void warn_once(const std::string& m)
{
    std::lock_guard<std::mutex> lk(g_warn_mx);
    if (g_warned[m]++) return;
    rlog("[vk] %s\n", m.c_str());
}
#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { rlog("[vk] %s failed: %d (%s:%d)\n", #x, (int)r_, __FILE__, __LINE__); abort(); } } while (0)

// ---- device --------------------------------------------------------------------------------------------------------
const int kFrames = 2;
// The arenas are a big part of the host heap, and a full arena only flushes early (a wait, no data loss). Staging
// went 64 -> 32 -> 16 -> 8 MB: the measured peaks were 2.3 MB with 0 early flushes, while the uniform arena reaches
// its full 8 MB (so it stays). The frame line reports the peak use and the flushes of all three.
// Vertex is tiny now: the game's draws use its own vertex buffers, and the measured peak of the up-draw arena was
// 0 KB. 16 -> 2 MB frees 28 MB of host heap; a full arena only flushes early.
const uint32_t kUniformArena = 8u << 20, kVertexArena = 2u << 20, kStagingArena = 8u << 20;
const uint32_t kVsConstBytes = 256 * 16, kPsConstBytes = 224 * 16;
const int kMaxTex = 20;                       // 0..15 pixel samplers, 16..19 vertex samplers

VkInstance g_inst;
VkPhysicalDevice g_phys;
VkDevice g_dev;
VkQueue g_queue;
uint32_t g_qfam;
std::atomic<uint64_t> g_present_count;       // frames presented (also the pipeline LRU tick)
VkSurfaceKHR g_surface;
VkPhysicalDeviceMemoryProperties g_memprops;
VkPhysicalDeviceProperties g_props;
PFN_vkCmdPushDescriptorSetKHR p_vkCmdPushDescriptorSetKHR;
PFN_vkGetDeviceFaultInfoEXT p_vkGetDeviceFaultInfoEXT;   // set only when VK_EXT_device_fault is available on the device

// A GPU error that comes back to us (device/surface lost, out of memory). The driver may instead svcBreak and skip
// this entirely, which is why present() flushes every frame; but when we do get a code, name it -- and, if the driver
// offers VK_EXT_device_fault, dump the GPU address and vendor fault that tripped it -- then abort through the normal
// path (the SIGABRT handler writes "aborted" and flushes). This turns a silent death into a named one.
[[noreturn]] void report_gpu_lost(const char* where, VkResult r)
{
    rlog("[vk] %s returned %s (%d) -- GPU/device lost\n", where, vk_result_name(r), (int)r);
    if (r == VK_ERROR_DEVICE_LOST && p_vkGetDeviceFaultInfoEXT)
    {
        VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        if (p_vkGetDeviceFaultInfoEXT(g_dev, &counts, nullptr) == VK_SUCCESS)
        {
            std::vector<VkDeviceFaultAddressInfoEXT> addrs(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vend(counts.vendorInfoCount);
            VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            info.pAddressInfos = addrs.data();
            info.pVendorInfos = vend.data();
            if (p_vkGetDeviceFaultInfoEXT(g_dev, &counts, &info) == VK_SUCCESS)
            {
                rlog("[vk] device fault: %s\n", info.description);
                for (uint32_t i = 0; i < counts.addressInfoCount; ++i)
                    rlog("[vk]   fault addr %#llx type %u precision %#llx\n",
                         (unsigned long long)addrs[i].reportedAddress, (unsigned)addrs[i].addressType,
                         (unsigned long long)addrs[i].addressPrecision);
                for (uint32_t i = 0; i < counts.vendorInfoCount; ++i)
                    rlog("[vk]   vendor fault '%s' code %#llx data %#llx\n", vend[i].description,
                         (unsigned long long)vend[i].vendorFaultCode, (unsigned long long)vend[i].vendorFaultData);
            }
        }
    }
    host_flush_log();
    abort();
}
VkFormat g_depth_format = VK_FORMAT_D32_SFLOAT_S8_UINT;
bool g_a4r4g4b4;

VkSwapchainKHR g_swapchain;
VkFormat g_swap_format;
VkExtent2D g_swap_extent;
std::vector<VkImageView> g_swap_views;            // one per swapchain image, for the passes that render into it
std::vector<VkImage> g_swap_images;
std::vector<VkSemaphore> g_swap_done;         // per swapchain image: rendering finished, presentable
// One frame of present latency (PRESENT DELAY): the frame submitted last time is presented now, so the CPU records
// the next frame while the GPU still draws this one. vkQueuePresentKHR then usually finds the work done instead of
// blocking the renderer for the whole GPU frame (measured: present was ~19 ms, the GPU frame time).
struct PendingPresent { VkSemaphore sem = VK_NULL_HANDLE; uint32_t idx = 0; bool valid = false; };
PendingPresent g_pending_present;
// Off: enabling it made vkAcquireNextImageKHR fail with a device-lost after the first frame (image starvation).
// The code is kept for a later try with a deeper swapchain, but nothing turns it on.
std::atomic<bool> g_present_delay{false};
std::atomic<bool> g_swap_dirty{false};
std::atomic<uint32_t> g_win_w{1280}, g_win_h{720};

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < g_memprops.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (g_memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

// ---- device memory: a suballocator --------------------------------------------------------------------------------------
// One VkDeviceMemory per texture or buffer runs into maxMemoryAllocationCount (4,096 on the Switch 2 and on NVIDIA's
// desktop drivers; the game keeps thousands of textures). Blocks of 64 MB per memory type, images and buffers in
// separate pools (so bufferImageGranularity never matters), first fit with coalescing; above 32 MB, a dedicated
// allocation. Only the renderer thread allocates, so no lock.
struct GpuMem { VkDeviceMemory mem = VK_NULL_HANDLE; VkDeviceSize off = 0, size = 0; int block = -1; };
struct MemBlock { VkDeviceMemory mem; VkDeviceSize size; std::map<VkDeviceSize, VkDeviceSize> free; };   // off -> size
std::vector<MemBlock> g_blocks;
std::map<uint64_t, std::vector<int>> g_pools;   // (type << 1 | image) -> blocks
const VkDeviceSize kBlock = 64ull << 20, kDedicated = 32ull << 20;
uint32_t g_dedicated_count;

bool block_take(MemBlock& b, VkDeviceSize size, VkDeviceSize align, VkDeviceSize* out)
{
    for (auto it = b.free.begin(); it != b.free.end(); ++it)
    {
        VkDeviceSize start = (it->first + align - 1) / align * align, end = it->first + it->second;
        if (start + size > end) continue;
        VkDeviceSize lo = it->first;
        b.free.erase(it);
        if (start > lo) b.free[lo] = start - lo;
        if (end > start + size) b.free[start + size] = end - start - size;
        *out = start;
        return true;
    }
    return false;
}

bool gpu_alloc(const VkMemoryRequirements& mr, VkMemoryPropertyFlags want, bool image, GpuMem* out)
{
    uint32_t type = mem_type(mr.memoryTypeBits, want);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.memoryTypeIndex = type;
    if (mr.size > kDedicated)
    {
        ai.allocationSize = mr.size;
        if (vkAllocateMemory(g_dev, &ai, nullptr, &out->mem) != VK_SUCCESS) return false;
        out->off = 0; out->size = mr.size; out->block = -1;
        ++g_dedicated_count;
        return true;
    }
    std::vector<int>& pool = g_pools[(uint64_t)type << 1 | (image ? 1 : 0)];
    VkDeviceSize align = std::max<VkDeviceSize>(mr.alignment, 16);
    for (int bi : pool)
        if (block_take(g_blocks[bi], mr.size, align, &out->off))
        { out->mem = g_blocks[bi].mem; out->size = mr.size; out->block = bi; return true; }
    // A 64 MB block is the right unit while there is room, but near the end of the process budget (the death and menu
    // loads get close) failing to get 64 MB must not lose a 4 MB texture: the game answers a failed texture creation by
    // retrying, and each retry leaked blocks until the guest heap was full. Step down to the smallest block that fits.
    static const VkDeviceSize kSteps[] = {64ull << 20, 32ull << 20, 16ull << 20, 8ull << 20, 4ull << 20, 2ull << 20, 1ull << 20};
    MemBlock nb;
    VkDeviceSize block = 0;
    for (VkDeviceSize step : kSteps)
    {
        if (step < mr.size) continue;
        ai.allocationSize = step;
        if (vkAllocateMemory(g_dev, &ai, nullptr, &nb.mem) == VK_SUCCESS) { block = step; break; }
    }
    if (!block)
    {
        ai.allocationSize = (mr.size + (1u << 20) - 1) & ~((VkDeviceSize)1u << 20 - 1);   // the request itself
        if (ai.allocationSize < mr.size) ai.allocationSize = mr.size;
        if (vkAllocateMemory(g_dev, &ai, nullptr, &nb.mem) != VK_SUCCESS) return false;
        block = ai.allocationSize;
    }
    nb.size = block;
    nb.free.clear();
    nb.free[0] = block;
    g_blocks.push_back(std::move(nb));
    int bi = (int)g_blocks.size() - 1;
    pool.push_back(bi);
    block_take(g_blocks[bi], mr.size, align, &out->off);
    out->mem = g_blocks[bi].mem; out->size = mr.size; out->block = bi;
    return true;
}

void gpu_free(GpuMem& m)
{
    if (!m.mem) return;
    if (m.block < 0) { vkFreeMemory(g_dev, m.mem, nullptr); --g_dedicated_count; }
    else
    {
        auto& fr = g_blocks[m.block].free;
        VkDeviceSize off = m.off, size = m.size;
        auto next = fr.lower_bound(off);
        if (next != fr.end() && next->first == off + size) { size += next->second; next = fr.erase(next); }
        if (next != fr.begin())
        {
            auto prev = std::prev(next);
            if (prev->first + prev->second == off) { off = prev->first; size += prev->second; fr.erase(prev); }
        }
        fr[off] = size;
    }
    m = GpuMem{};
}

struct HostBuffer { VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; uint8_t* map = nullptr; VkDeviceSize size = 0; };
HostBuffer make_host_buffer(VkDeviceSize size, VkBufferUsageFlags usage)
{
    HostBuffer b;
    b.size = size;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VKC(vkCreateBuffer(g_dev, &bi, nullptr, &b.buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_dev, b.buf, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKC(vkAllocateMemory(g_dev, &ai, nullptr, &b.mem));
    VKC(vkBindBufferMemory(g_dev, b.buf, b.mem, 0));
    VKC(vkMapMemory(g_dev, b.mem, 0, VK_WHOLE_SIZE, 0, (void**)&b.map));
    return b;
}

// ---- per-frame state -------------------------------------------------------------------------------------------------
struct Deferred { VkImage img = VK_NULL_HANDLE; VkBuffer buf = VK_NULL_HANDLE; VkPipeline pipe = VK_NULL_HANDLE; GpuMem mem; std::vector<VkImageView> views; };
struct Frame
{
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired;
    HostBuffer uniforms, vertices, staging;
    uint32_t uni_used = 0, vtx_used = 0, stg_used = 0;
    std::vector<Deferred> dead;
    bool ts_written = false;                    // both GPU timestamps of this slot's command buffer were recorded
};
Frame g_frames[kFrames];
int g_fi;
Frame& F() { return g_frames[g_fi]; }
// GPU time per command buffer (the perf log's "GPU busy"): a timestamp at its start and end, read once its fence has
// signalled. Off where the queue has no timestamps.
VkQueryPool g_tsq;
double g_ts_ns;                                 // nanoseconds per timestamp tick
uint64_t g_ts_mask;
VkCommandBuffer g_cmd;

// ---- resources -------------------------------------------------------------------------------------------------------
struct FormatInfo
{
    VkFormat vk;
    uint32_t bpp;                    // bytes per pixel, 0 for block formats
    uint32_t block;                  // bytes per 4x4 block, 0 otherwise
    VkComponentMapping swz;
    bool depth;
};
const VkComponentSwizzle R_ = VK_COMPONENT_SWIZZLE_R, G_ = VK_COMPONENT_SWIZZLE_G, B_ = VK_COMPONENT_SWIZZLE_B,
                         A_ = VK_COMPONENT_SWIZZLE_A, I_ = VK_COMPONENT_SWIZZLE_IDENTITY, ONE = VK_COMPONENT_SWIZZLE_ONE,
                         ZERO = VK_COMPONENT_SWIZZLE_ZERO;
constexpr uint32_t fourcc(const char* s) { return (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24); }
const uint32_t kDXT1 = fourcc("DXT1"), kDXT2 = fourcc("DXT2"), kDXT3 = fourcc("DXT3"), kDXT4 = fourcc("DXT4"),
               kDXT5 = fourcc("DXT5"), kATI1 = fourcc("ATI1"), kATI2 = fourcc("ATI2"), kINTZ = fourcc("INTZ"),
               kNULL = fourcc("NULL");

FormatInfo format_info(uint32_t fmt)
{
    VkComponentMapping id{I_, I_, I_, I_};
    switch (fmt)
    {
    case 21: return {VK_FORMAT_B8G8R8A8_UNORM, 4, 0, id, false};
    case 22: return {VK_FORMAT_B8G8R8A8_UNORM, 4, 0, {I_, I_, I_, ONE}, false};
    case 32: return {VK_FORMAT_R8G8B8A8_UNORM, 4, 0, id, false};
    case 33: return {VK_FORMAT_R8G8B8A8_UNORM, 4, 0, {I_, I_, I_, ONE}, false};
    case 31: return {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, 0, id, false};
    case 35: return {VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4, 0, id, false};
    case 23: return {VK_FORMAT_R5G6B5_UNORM_PACK16, 2, 0, id, false};
    case 24: return {VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2, 0, {I_, I_, I_, ONE}, false};
    case 25: return {VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2, 0, id, false};
    case 26: return {g_a4r4g4b4 ? VK_FORMAT_A4R4G4B4_UNORM_PACK16 : VK_FORMAT_B4G4R4A4_UNORM_PACK16, 2, 0,
                     g_a4r4g4b4 ? id : VkComponentMapping{G_, R_, A_, B_}, false};
    case 28: return {VK_FORMAT_R8_UNORM, 1, 0, {ZERO, ZERO, ZERO, R_}, false};
    case 50: return {VK_FORMAT_R8_UNORM, 1, 0, {R_, R_, R_, ONE}, false};
    case 51: return {VK_FORMAT_R8G8_UNORM, 2, 0, {R_, R_, R_, G_}, false};
    case 81: return {VK_FORMAT_R16_UNORM, 2, 0, {R_, R_, R_, ONE}, false};
    case 34: return {VK_FORMAT_R16G16_UNORM, 4, 0, {R_, G_, ONE, ONE}, false};
    case 36: return {VK_FORMAT_R16G16B16A16_UNORM, 8, 0, id, false};
    case 60: return {VK_FORMAT_R8G8_SNORM, 2, 0, {R_, G_, ONE, ONE}, false};
    case 63: return {VK_FORMAT_R8G8B8A8_SNORM, 4, 0, id, false};
    case 64: return {VK_FORMAT_R16G16_SNORM, 4, 0, {R_, G_, ONE, ONE}, false};
    case 111: return {VK_FORMAT_R16_SFLOAT, 2, 0, {R_, ONE, ONE, ONE}, false};
    case 112: return {VK_FORMAT_R16G16_SFLOAT, 4, 0, {R_, G_, ONE, ONE}, false};
    case 113: return {VK_FORMAT_R16G16B16A16_SFLOAT, 8, 0, id, false};
    case 114: return {VK_FORMAT_R32_SFLOAT, 4, 0, {R_, ONE, ONE, ONE}, false};
    case 115: return {VK_FORMAT_R32G32_SFLOAT, 8, 0, {R_, G_, ONE, ONE}, false};
    case 116: return {VK_FORMAT_R32G32B32A32_SFLOAT, 16, 0, id, false};
    case 70: case 71: case 73: case 75: case 77: case 79: case 80: case 82: case 83:
        return {g_depth_format, 0, 0, {R_, R_, R_, R_}, true};
    }
    if (fmt == kDXT1) return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 0, 8, id, false};
    if (fmt == kDXT2 || fmt == kDXT3) return {VK_FORMAT_BC2_UNORM_BLOCK, 0, 16, id, false};
    if (fmt == kDXT4 || fmt == kDXT5) return {VK_FORMAT_BC3_UNORM_BLOCK, 0, 16, id, false};
    if (fmt == kATI1) return {VK_FORMAT_BC4_UNORM_BLOCK, 0, 8, {R_, ZERO, ZERO, ONE}, false};
    if (fmt == kATI2) return {VK_FORMAT_BC5_UNORM_BLOCK, 0, 16, {R_, G_, ZERO, ONE}, false};
    if (fmt == kINTZ) return {g_depth_format, 0, 0, {R_, R_, R_, R_}, true};
    warn_once("texture format " + std::to_string(fmt) + " treated as BGRA8");
    return {VK_FORMAT_B8G8R8A8_UNORM, 4, 0, id, false};
}

struct Tex
{
    uint32_t id, kind, fmt, w, h, depth, levels, usage;
    FormatInfo fi;
    VkImage img = VK_NULL_HANDLE;
    GpuMem mem;
    VkImageView sample = VK_NULL_HANDLE;       // swizzled, all levels/faces
    std::map<uint32_t, VkImageView> targets;   // (face << 8 | level) -> 2D identity view
    bool attachable = false, null_rt = false;
    int8_t linear = -1;                        // the format filters linearly (asked once, not per draw)
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;   // current layout (only tracked/changed when layouts=optimal)
};
struct Buf
{
    uint32_t id, size, kind;                   // kind: 0 vertex, 1 index16, 2 index32
    VkBuffer buf = VK_NULL_HANDLE;
    GpuMem mem;
};
struct DeclEl { uint16_t stream, offset; uint8_t type, method, usage, index; };
struct Decl { std::vector<DeclEl> el; uint32_t id; };

// a translated shader: its token stream (variants compile from it), signatures and samplers
struct SigEl { std::string name; uint32_t index, reg, mask; };
struct Shader
{
    uint32_t id, stage;                        // 0 vertex, 1 pixel
    std::vector<uint32_t> tokens;
    std::vector<SigEl> in, out;
    vkd3d_shader_signature in_sig{}, out_sig{};
    uint32_t sampler_mask = 0;                 // sampler registers it reads
    VkImageViewType sampler_dim[16];
    bool uses_consts = false, ok = false;
    uint32_t const_bytes = 0;                  // float constants it can read, from c0 (d3d9_const_bytes)
    std::map<uint64_t, VkShaderModule> variants;
    std::string name;
};

VkPipelineCache g_pcache = VK_NULL_HANDLE;
std::string g_pcache_path;                       // <game folder>/mesa-cache/megaton.pcache, our own blob
std::atomic<uint32_t> g_pcache_kb{0};
uint32_t g_pcache_pipes_seen = 0;
double g_pcache_saved_at = 0;
std::atomic<uint32_t> g_pipe_total{0}, g_pipe_compiled{0};
std::atomic<double> g_last_compile{0};     // NVK/Mesa keep compiled pipelines here (and back it with its disk cache)
std::unordered_map<uint32_t, std::unique_ptr<Tex>> g_tex;
std::unordered_map<uint32_t, std::unique_ptr<Buf>> g_buf;
std::unordered_map<uint32_t, std::unique_ptr<Shader>> g_sh;
std::unordered_map<uint32_t, std::unique_ptr<Decl>> g_decl;
std::unordered_map<uint32_t, std::unique_ptr<Decl>> g_fvf;
uint32_t g_next_fvf_id = 0x40000000u;

VkImageView g_dummy[3];                        // 2D, cube, 3D: 1x1 opaque black
VkImage g_dummy_img[3];
VkBuffer g_zero_vb;
GpuMem g_zero_mem;
VkDescriptorSetLayout g_set_layout;
VkPipelineLayout g_pipe_layout;
std::unordered_map<uint64_t, VkSampler> g_samplers;

// ---- D3D state -------------------------------------------------------------------------------------------------------
enum RS : uint32_t
{
    ZENABLE = 7, FILLMODE = 8, ZWRITEENABLE = 14, ALPHATESTENABLE = 15, SRCBLEND = 19, DESTBLEND = 20, CULLMODE = 22,
    ZFUNC = 23, ALPHAREF = 24, ALPHAFUNC = 25, ALPHABLENDENABLE = 27, STENCILENABLE = 52, STENCILFAIL = 53,
    STENCILZFAIL = 54, STENCILPASS = 55, STENCILFUNC = 56, STENCILREF = 57, STENCILMASK = 58, STENCILWRITEMASK = 59,
    COLORWRITEENABLE = 168, BLENDOP = 171, SCISSORTESTENABLE = 174, SLOPESCALEDEPTHBIAS = 175, TWOSIDEDSTENCILMODE = 185,
    CCW_STENCILFAIL = 186, CCW_STENCILZFAIL = 187, CCW_STENCILPASS = 188, CCW_STENCILFUNC = 189, COLORWRITEENABLE1 = 190,
    COLORWRITEENABLE2 = 191, COLORWRITEENABLE3 = 192, BLENDFACTOR = 193, DEPTHBIAS = 195, SEPARATEALPHABLENDENABLE = 206,
    SRCBLENDALPHA = 207, DESTBLENDALPHA = 208, BLENDOPALPHA = 209,
};
uint32_t rs[256];
uint32_t ss[kMaxTex][14];
uint32_t g_texbind[kMaxTex];
uint32_t g_vs, g_ps;
float g_vsc[256 * 4], g_psc[224 * 4];
uint32_t g_vsc_ver = 1, g_psc_ver = 1;
struct Stream { uint32_t id, offset, stride, freq = 1; } g_streams[16];
uint32_t g_indices, g_decl_id, g_fvf_cur;
struct Target { uint32_t id, face, level; } g_rt[4] = {{1, 0, 0}, {}, {}, {}};
uint32_t g_depth;
float g_vp[6] = {0, 0, 1280, 720, 0, 1};
int32_t g_scissor[4] = {0, 0, 1280, 720};

void default_states()
{
    memset(rs, 0, sizeof rs);
    rs[ZENABLE] = 1; rs[FILLMODE] = 3; rs[ZWRITEENABLE] = 1; rs[SRCBLEND] = 2; rs[DESTBLEND] = 1; rs[CULLMODE] = 3;
    rs[ZFUNC] = 4; rs[ALPHAFUNC] = 8; rs[STENCILFAIL] = 1; rs[STENCILZFAIL] = 1; rs[STENCILPASS] = 1; rs[STENCILFUNC] = 8;
    rs[STENCILMASK] = 0xffffffffu; rs[STENCILWRITEMASK] = 0xffffffffu; rs[COLORWRITEENABLE] = 15; rs[BLENDOP] = 1;
    rs[CCW_STENCILFAIL] = 1; rs[CCW_STENCILZFAIL] = 1; rs[CCW_STENCILPASS] = 1; rs[CCW_STENCILFUNC] = 8;
    rs[COLORWRITEENABLE1] = 15; rs[COLORWRITEENABLE2] = 15; rs[COLORWRITEENABLE3] = 15; rs[BLENDFACTOR] = 0xffffffffu;
    rs[SRCBLENDALPHA] = 2; rs[DESTBLENDALPHA] = 1; rs[BLENDOPALPHA] = 1;
    for (auto& s : ss) { uint32_t d[14] = {0, 1, 1, 1, 0, 2, 2, 0, 0, 0, 1, 0, 0, 0}; memcpy(s, d, sizeof d); }
}

// ---- command recording -----------------------------------------------------------------------------------------------
bool g_rendering;                               // inside vkCmdBeginRendering
bool g_hazard;                                  // writes since the last barrier
struct Attach { Tex* color[4]; VkImageView cview[4]; VkFormat cfmt[4]; int ncolor; Tex* depth; VkImageView dview;
                uint32_t w, h; } g_att;
struct Stats { uint64_t draws, skipped, passes, copies, pipelines, shaders, variants; } g_stats;

// The writes a barrier orders are render-target, depth and copy writes; the reads after it are shaders sampling those
// targets, attachments, and copies. Off by default (FNV_BARRIER=fine turns it on): on PC the GPU is busy 1.2 ms a
// frame either way, so only the console can say whether it helps.
bool fine_barriers()
{
    static const bool on = [] { const char* e = getenv("FNV_BARRIER"); return e && !strcmp(e, "fine"); }();
    return on;
}
VkImageAspectFlags aspect_of(const Tex* t);     // defined below
// layouts=optimal: images move through per-use layouts (color/depth attachment, shader-read, transfer) so the GPU can
// compress render targets and depth, instead of staying in VK_IMAGE_LAYOUT_GENERAL (which turns compression off on
// NVK/Ampere). The picture is identical either way; this is purely a GPU-bandwidth lever. Off by default.
bool optimal_layouts()
{
    static const bool on = [] { const char* e = getenv("FNV_LAYOUTS"); return e && !strcmp(e, "optimal"); }();
    return on;
}
// Move one tracked image to `want` if it is not already there. MUST be called outside a render pass (dynamic
// rendering forbids layout transitions inside one). Source scope is conservative (ALL_COMMANDS / MEMORY_WRITE):
// correct, and the win comes from the destination layout, not the barrier scope. A no-op in general-layout mode.
void tex_layout(Tex* t, VkImageLayout want, VkPipelineStageFlags dstStage, VkAccessFlags dstAccess)
{
    if (!optimal_layouts() || !t || t->img == VK_NULL_HANDLE || t->layout == want) return;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = dstAccess;
    b.oldLayout = t->layout;
    b.newLayout = want;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t->img;
    b.subresourceRange = {aspect_of(t), 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    t->layout = want;
}
void barrier()
{
    if (!g_hazard) return;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    if (fine_barriers())
    {
        const VkPipelineStageFlags src = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_TRANSFER_BIT;
        const VkPipelineStageFlags dst = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        vkCmdPipelineBarrier(g_cmd, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    else
        vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
    g_hazard = false;
}
void end_rendering()
{
    if (!g_rendering) return;
    vkCmdEndRendering(g_cmd);
    g_rendering = false;
    g_hazard = true;
    // optimal mode: the targets just written may be sampled next, so move them to shader-read now (outside the pass).
    // If instead they are rendered again next pass, begin_rendering moves them back. Correct either way.
    if (optimal_layouts())
    {
        for (int i = 0; i < g_att.ncolor; ++i)
            tex_layout(g_att.color[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        tex_layout(g_att.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
}
// before a copy, blit or clear outside rendering
void transfer_begin() { end_rendering(); barrier(); }
void transfer_end() { g_hazard = true; ++g_stats.copies; }

// What draw() last set in the current command buffer (dynamic state persists for the whole buffer): a value the next
// draw wants again is not set again. Reset with each new command buffer.
struct DynState
{
    VkPipeline pipe;
    VkViewport vp;
    VkRect2D sc;
    uint32_t cull, front, topo, ztest, zwrite, zcmp, bias_en;
    float bias[2];
    uint32_t st_en, sop_front[4], sop_back[4], cmask, wmask, ref;
    float blend[4];
};
DynState g_dyn;
bool g_dyn_valid;

// What the last draw bound: vertex buffers, index buffer and pushed descriptors. A saloon frame is ~1800
// draws, and vkCmdBindVertexBuffers2 / vkCmdBindIndexBuffer / vkCmdPushDescriptorSetKHR were issued for every
// one of them even when nothing had changed. One entry per argument, compared exactly (no hash): rebinding
// only when a value actually differs.
struct DrawBound
{
    bool valid = false;
    uint32_t nvbs = 0;
    VkBuffer vbs[17];
    VkDeviceSize offs[17], strides[17];
    VkBuffer ib = VK_NULL_HANDLE;
    VkDeviceSize ib_off = 0;
    VkIndexType ib_type = VK_INDEX_TYPE_UINT16;
    struct Desc
    {
        uint32_t binding, count, type;
        VkSampler sampler;
        VkImageView view;
        VkBuffer buf;
        VkDeviceSize off, range;
    } desc[22];
    uint32_t ndesc = 0;
};
DrawBound g_bound;

void begin_cmd()
{
    g_dyn_valid = false;
    g_bound.valid = false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKC(vkResetCommandPool(g_dev, F().pool, 0));
    VKC(vkBeginCommandBuffer(F().cmd, &bi));
    g_cmd = F().cmd;
    g_hazard = true;
    if (g_tsq)
    {
        vkCmdResetQueryPool(g_cmd, g_tsq, 2 * g_fi, 2);
        vkCmdWriteTimestamp(g_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_tsq, 2 * g_fi);
    }
    F().ts_written = false;
}
// before vkEndCommandBuffer
void stamp_end()
{
    if (!g_tsq) return;
    vkCmdWriteTimestamp(g_cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_tsq, 2 * g_fi + 1);
    F().ts_written = true;
}
// after this slot's fence has signalled
void stamp_read(Frame& f, int fi)
{
    if (!g_tsq || !f.ts_written) return;
    uint64_t ts[2];
    if (vkGetQueryPoolResults(g_dev, g_tsq, 2 * fi, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
    {
        g_perf.gpu_busy += (double)((ts[1] - ts[0]) & g_ts_mask) * g_ts_ns * 1e-9;
        ++g_perf.gpu_frames;
    }
    f.ts_written = false;
}
void free_dead(Frame& f)
{
    for (Deferred& d : f.dead)
    {
        for (VkImageView v : d.views) vkDestroyImageView(g_dev, v, nullptr);
        if (d.img) vkDestroyImage(g_dev, d.img, nullptr);
        if (d.buf) vkDestroyBuffer(g_dev, d.buf, nullptr);
        if (d.pipe) vkDestroyPipeline(g_dev, d.pipe, nullptr);
        gpu_free(d.mem);
    }
    f.dead.clear();
}
void defer_pipeline(VkPipeline p)
{
    if (!p) return;
    Deferred d;
    d.pipe = p;
    F().dead.push_back(d);
}
void forget_constants();
void arena_note();                          // peak arena use, for the frame line (defined with arena_put)
// submit what is recorded and wait for it: the arenas of this frame are free again (a loading spike that fills them)
void flush_wait()
{
    end_rendering();
    stamp_end();
    VKC(vkEndCommandBuffer(g_cmd));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cmd;
    VKC(vkResetFences(g_dev, 1, &F().fence));
    VKC(vkQueueSubmit(g_queue, 1, &si, F().fence));
    VKC(vkWaitForFences(g_dev, 1, &F().fence, VK_TRUE, UINT64_MAX));
    stamp_read(F(), g_fi);
    arena_note();
    F().uni_used = F().vtx_used = F().stg_used = 0;
    forget_constants();
    free_dead(F());
    begin_cmd();
}

uint32_t g_arena_max[3];                    // peak bytes used: uniform, vertex, staging
uint32_t g_arena_flush[3];                  // times each arena filled and flushed early (a wait, not an error)
void arena_note()
{
    const Frame& f = g_frames[g_fi];
    g_arena_max[0] = std::max(g_arena_max[0], f.uni_used);
    g_arena_max[1] = std::max(g_arena_max[1], f.vtx_used);
    g_arena_max[2] = std::max(g_arena_max[2], f.stg_used);
}
// space in one of this frame's arenas (flushes when it is full)
uint32_t arena_put(HostBuffer Frame::*which, uint32_t Frame::*used, uint32_t cap, const void* data, uint32_t n, uint32_t align)
{
    if (n > cap) return UINT32_MAX;
    uint32_t off = (F().*used + align - 1) & ~(align - 1);
    if (off + n > cap)
    {
        ++g_arena_flush[used == &Frame::uni_used ? 0 : used == &Frame::vtx_used ? 1 : 2];
        flush_wait();
        off = 0;
    }
    if (data) memcpy((F().*which).map + off, data, n);
    F().*used = off + n;
    return off;
}

// ---- images ----------------------------------------------------------------------------------------------------------
VkImageView make_view(VkImage img, VkImageViewType type, VkFormat fmt, VkComponentMapping swz, VkImageAspectFlags aspect,
                      uint32_t level0, uint32_t nlevels, uint32_t layer0, uint32_t nlayers)
{
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = type;
    vi.format = fmt;
    vi.components = swz;
    vi.subresourceRange = {aspect, level0, nlevels, layer0, nlayers};
    VkImageView v;
    VKC(vkCreateImageView(g_dev, &vi, nullptr, &v));
    return v;
}
void to_general(VkImage img, VkImageAspectFlags aspect)
{
    end_rendering();
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}
VkImageAspectFlags aspect_of(const Tex* t)
{
    if (!t->fi.depth) return VK_IMAGE_ASPECT_COLOR_BIT;
    return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
}
void defer_tex(Tex* t)
{
    Deferred d;
    d.img = t->img; d.mem = t->mem;
    if (t->sample) d.views.push_back(t->sample);
    for (auto& v : t->targets) d.views.push_back(v.second);
    F().dead.push_back(d);
}

void create_texture(uint32_t id, uint32_t kind, uint32_t fmt, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels,
                    uint32_t usage)
{
    auto old = g_tex.find(id);
    if (old != g_tex.end()) { defer_tex(old->second.get()); g_tex.erase(old); }
    auto t = std::make_unique<Tex>();
    t->id = id; t->kind = kind; t->fmt = fmt; t->w = std::max(1u, w); t->h = std::max(1u, h); t->depth = std::max(1u, depth);
    t->usage = usage;
    if (fmt == kNULL) { t->null_rt = true; g_tex[id] = std::move(t); return; }
    t->fi = format_info(kind == 4 ? (fmt == kINTZ ? fmt : 75) : fmt);
    uint32_t maxdim = std::max(t->w, std::max(t->h, kind == 2 ? t->depth : 1u));
    uint32_t maxlv = 1;
    while (maxdim >> maxlv) ++maxlv;
    t->levels = std::max(1u, std::min(levels ? levels : maxlv, maxlv));
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_phys, t->fi.vk, &fp);
    bool rt = kind == 3 || kind == 4 || (usage & 3) || t->fi.depth;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = kind == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ii.format = t->fi.vk;
    ii.extent = {t->w, t->h, kind == 2 ? t->depth : 1u};
    ii.mipLevels = t->levels;
    ii.arrayLayers = kind == 1 ? 6 : 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (rt && t->fi.depth && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
    { ii.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT; t->attachable = true; }
    else if (rt && !t->fi.depth && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
    { ii.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; t->attachable = true; }
    else if (rt) warn_once("render target format " + std::to_string(fmt) + " cannot be an attachment");
    if (kind == 1) ii.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g_dev, &ii, nullptr, &t->img) != VK_SUCCESS)
    {
        warn_once("cannot create texture " + std::to_string(w) + "x" + std::to_string(h) + " format " + std::to_string(fmt));
        return;
    }
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_dev, t->img, &mr);
    if (!gpu_alloc(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, &t->mem))
    {
        static std::atomic<int> oom{0};
        const int n = oom.fetch_add(1);
        if (n < 8)
            rlog("[vk] out of video memory for a %ux%u texture, format %u, %llu MB (process free %llu MB)\n", t->w,
                 t->h, fmt, (unsigned long long)(mr.size >> 20), (unsigned long long)fnv_host_free_mb());
        else if (n == 8)
            rlog("[vk] out of video memory for textures (further failures not logged)\n");
        vkDestroyImage(g_dev, t->img, nullptr);
        t->img = VK_NULL_HANDLE;
        return;
    }
    VKC(vkBindImageMemory(g_dev, t->img, t->mem.mem, t->mem.off));
    VkImageViewType vt = kind == 1 ? VK_IMAGE_VIEW_TYPE_CUBE : kind == 2 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    t->sample = make_view(t->img, vt, t->fi.vk, t->fi.swz, t->fi.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                          0, t->levels, 0, kind == 1 ? 6 : 1);
    if (!optimal_layouts()) to_general(t->img, aspect_of(t.get()));   // optimal: stay UNDEFINED until first real use
    g_hazard = true;
    g_tex[id] = std::move(t);
}

VkImageView target_view(Tex* t, uint32_t face, uint32_t level)
{
    uint32_t k = face << 8 | level;
    auto it = t->targets.find(k);
    if (it != t->targets.end()) return it->second;
    VkImageView v = make_view(t->img, VK_IMAGE_VIEW_TYPE_2D, t->fi.vk, {I_, I_, I_, I_}, aspect_of(t), level, 1, face, 1);
    t->targets[k] = v;
    return v;
}

void upload_texture(const uint32_t* w, const uint8_t* data)
{
    uint32_t id = w[0], face = w[1], level = w[2], x = w[3], y = w[4], ww = w[5], hh = w[6], row_bytes = w[7], rows = w[8];
    auto it = g_tex.find(id);
    if (it == g_tex.end() || !it->second->img) return;
    Tex* t = it->second.get();
    if (level >= t->levels || t->fi.depth) return;
    uint32_t lw = std::max(1u, t->w >> level), lh = std::max(1u, t->h >> level), ld = std::max(1u, t->depth >> level);
    uint32_t bytes = row_bytes * rows;
    uint32_t align = t->fi.block ? t->fi.block : std::max(4u, t->fi.bpp);
    uint32_t off = arena_put(&Frame::staging, &Frame::stg_used, kStagingArena, data, bytes, std::max(16u, align));
    if (off == UINT32_MAX) { warn_once("texture upload larger than the staging arena"); return; }
    VkBufferImageCopy c{};
    c.bufferOffset = off;
    uint32_t slices = 1;
    if (t->fi.block)
    {
        c.bufferRowLength = row_bytes / t->fi.block * 4;
        c.bufferImageHeight = rows * 4;
        if (x >= lw || y >= lh) return;
        ww = std::min((ww + 3) & ~3u, ((lw + 3) & ~3u) - x);
        hh = std::min((hh + 3) & ~3u, ((lh + 3) & ~3u) - y);
        ww = std::min(ww, lw - x); hh = std::min(hh, lh - y);   // the copy may end at the level's edge
    }
    else
    {
        c.bufferRowLength = row_bytes / t->fi.bpp;
        c.bufferImageHeight = hh;
        if (t->kind == 2) slices = std::max(1u, rows / std::max(1u, hh));
        ww = std::min(ww, lw - std::min(x, lw)); hh = std::min(hh, lh - std::min(y, lh));
    }
    if (!ww || !hh) return;
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, t->kind == 1 ? face : 0u, 1};
    c.imageOffset = {(int32_t)x, (int32_t)y, 0};
    c.imageExtent = {ww, hh, t->kind == 2 ? std::min(slices, ld) : 1u};
    transfer_begin();
    tex_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdCopyBufferToImage(g_cmd, F().staging.buf, t->img,
                           optimal_layouts() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    transfer_end();
    // an uploaded texture is sampled next; leave it shader-read (outside the pass, so this is a valid moment)
    tex_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
}

void create_buffer(uint32_t id, uint32_t size, uint32_t kind)
{
    auto old = g_buf.find(id);
    if (old != g_buf.end()) { Deferred d; d.buf = old->second->buf; d.mem = old->second->mem; F().dead.push_back(d); }
    auto b = std::make_unique<Buf>();
    b->id = id; b->size = size; b->kind = kind;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = std::max(16u, (size + 15) & ~15u);
    bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VKC(vkCreateBuffer(g_dev, &bi, nullptr, &b->buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_dev, b->buf, &mr);
    if (!gpu_alloc(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, &b->mem))
    {
        warn_once("out of video memory for buffers");
        vkDestroyBuffer(g_dev, b->buf, nullptr);
        g_buf.erase(id);                           // uploads to it are dropped, draws that use it skipped
        return;
    }
    VKC(vkBindBufferMemory(g_dev, b->buf, b->mem.mem, b->mem.off));
    g_buf[id] = std::move(b);
}
void upload_buffer(uint32_t id, uint32_t off, uint32_t size, const uint8_t* data)
{
    auto it = g_buf.find(id);
    if (it == g_buf.end() || !size) return;
    Buf* b = it->second.get();
    if (off >= b->size) return;
    size = std::min(size, b->size - off);
    uint32_t so = arena_put(&Frame::staging, &Frame::stg_used, kStagingArena, data, size, 16);
    if (so == UINT32_MAX) { warn_once("buffer upload larger than the staging arena"); return; }
    VkBufferCopy c{so, off, size};
    transfer_begin();
    vkCmdCopyBuffer(g_cmd, F().staging.buf, b->buf, 1, &c);
    transfer_end();
}

void destroy(uint32_t id)
{
    if (id == 1) return;
    auto t = g_tex.find(id);
    if (t != g_tex.end())
    {
        for (int i = 0; i < 4; ++i) if (g_att.color[i] == t->second.get()) end_rendering();
        if (g_att.depth == t->second.get()) end_rendering();
        if (t->second->img) defer_tex(t->second.get());
        g_tex.erase(t);
    }
    auto b = g_buf.find(id);
    if (b != g_buf.end()) { Deferred d; d.buf = b->second->buf; d.mem = b->second->mem; F().dead.push_back(d); g_buf.erase(b); }
    g_sh.erase(id);
    g_decl.erase(id);
}

// ---- shaders ---------------------------------------------------------------------------------------------------------
void copy_sig(const vkd3d_shader_signature& s, std::vector<SigEl>& out)
{
    for (unsigned i = 0; i < s.element_count; ++i)
    {
        const vkd3d_shader_signature_element& e = s.elements[i];
        out.push_back({e.semantic_name ? e.semantic_name : "", e.semantic_index, e.register_index, e.mask});
    }
}

uint32_t d3d9_const_bytes(const std::vector<uint32_t>& tok, uint32_t stage);
void create_shader(uint32_t id, uint32_t stage, const uint32_t* tokens, uint32_t bytes)
{
    auto sh = std::make_unique<Shader>();
    sh->id = id; sh->stage = stage;
    sh->tokens.assign(tokens, tokens + bytes / 4);
    char nm[32];
    snprintf(nm, sizeof nm, "%s%u", stage ? "ps" : "vs", id);
    sh->name = nm;
    for (auto& d : sh->sampler_dim) d = VK_IMAGE_VIEW_TYPE_2D;
    vkd3d_shader_scan_signature_info sig{VKD3D_SHADER_STRUCTURE_TYPE_SCAN_SIGNATURE_INFO};
    vkd3d_shader_scan_descriptor_info desc{VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO};
    desc.next = &sig;
    vkd3d_shader_compile_info ci{VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    ci.next = &desc;
    ci.source = {sh->tokens.data(), sh->tokens.size() * 4};
    ci.source_type = VKD3D_SHADER_SOURCE_D3D_BYTECODE;
    ci.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
    ci.log_level = VKD3D_SHADER_LOG_NONE;
    char* msg = nullptr;
    int r = vkd3d_shader_scan(&ci, &msg);
    if (r < 0)
    {
        rlog("[vk] cannot scan %s: %s\n", nm, msg ? msg : "?");
        vkd3d_shader_free_messages(msg);
        g_sh[id] = std::move(sh);
        return;
    }
    vkd3d_shader_free_messages(msg);
    for (unsigned i = 0; i < desc.descriptor_count; ++i)
    {
        const vkd3d_shader_descriptor_info& d = desc.descriptors[i];
        if (d.type == VKD3D_SHADER_DESCRIPTOR_TYPE_CBV) sh->uses_consts = true;
        if (d.type == VKD3D_SHADER_DESCRIPTOR_TYPE_SRV && d.register_index < 16)
        {
            sh->sampler_mask |= 1u << d.register_index;
            sh->sampler_dim[d.register_index] = d.resource_type == VKD3D_SHADER_RESOURCE_TEXTURE_CUBE ? VK_IMAGE_VIEW_TYPE_CUBE
                                                : d.resource_type == VKD3D_SHADER_RESOURCE_TEXTURE_3D ? VK_IMAGE_VIEW_TYPE_3D
                                                                                                       : VK_IMAGE_VIEW_TYPE_2D;
        }
    }
    vkd3d_shader_free_scan_descriptor_info(&desc);
    copy_sig(sig.input, sh->in);
    copy_sig(sig.output, sh->out);
    sh->in_sig = sig.input;                    // kept for building varying maps (freed with the process)
    sh->out_sig = sig.output;
    sh->const_bytes = d3d9_const_bytes(sh->tokens, stage);
    sh->ok = true;
    ++g_stats.shaders;
    g_sh[id] = std::move(sh);
}

// The float constant registers a D3D9 shader can read: c0 up to the highest one it names, or all of them when it
// indexes them (c[a0.x + n]) or the token stream is not SM2+ (SM1 instructions carry no length). draw() copies only
// these per draw instead of the whole 4 KB block: the game changes constants for nearly every draw.
uint32_t d3d9_const_bytes(const std::vector<uint32_t>& tok, uint32_t stage)
{
    const uint32_t full = stage ? kPsConstBytes : kVsConstBytes;
    if (tok.empty() || ((tok[0] >> 8) & 0xff) < 2) return full;
    uint32_t hi = 0;
    bool any = false;
    for (size_t i = 1; i < tok.size();)
    {
        uint32_t t = tok[i];
        if (t == 0x0000ffffu) break;                                   // end
        uint32_t op = t & 0xffff;
        if (op == 0xfffe) { i += 1 + ((t >> 16) & 0x7fff); continue; }   // comment
        uint32_t len = (t >> 24) & 0xf;
        if (op == 0x51 || op == 0x30 || op == 0x2f || op == 0x1f)       // def, defi, defb, dcl: not reads
        {
            i += 1 + len;
            continue;
        }
        for (uint32_t k = 1; k <= len && i + k < tok.size(); ++k)
        {
            uint32_t p = tok[i + k];
            if (!(p & 0x80000000u)) continue;
            uint32_t type = ((p >> 28) & 7) | ((p >> 8) & 0x18);
            if (type == 2 || type == 11 || type == 12 || type == 13)  // CONST, CONST2..4
            {
                if (p & 0x2000) return full;                           // relative addressing
                uint32_t reg = (p & 0x7ff) + (type == 11 ? 2048 : type == 12 ? 4096 : type == 13 ? 6144 : 0);
                hi = std::max(hi, reg);
                any = true;
            }
        }
        i += 1 + len;
    }
    if (!any) return 16;
    return std::min(full, (hi + 1) * 16);
}

// binding numbers of the push-descriptor set
uint32_t sampler_binding(uint32_t stage, uint32_t n) { return stage ? 6 + n : 2 + n; }

VkShaderModule compile_variant(Shader* sh, uint64_t key, Shader* ps, uint32_t alpha_func, float alpha_ref, uint32_t shadow)
{
    auto it = sh->variants.find(key);
    if (it != sh->variants.end()) return it->second;
    std::vector<vkd3d_shader_resource_binding> binds;
    vkd3d_shader_resource_binding cb{};
    cb.type = VKD3D_SHADER_DESCRIPTOR_TYPE_CBV;
    cb.register_index = VKD3D_SHADER_D3DBC_FLOAT_CONSTANT_REGISTER;
    cb.shader_visibility = sh->stage ? VKD3D_SHADER_VISIBILITY_PIXEL : VKD3D_SHADER_VISIBILITY_VERTEX;
    cb.flags = VKD3D_SHADER_BINDING_FLAG_BUFFER;
    cb.binding = {0, sh->stage ? 1u : 0u, 1};
    binds.push_back(cb);
    std::vector<vkd3d_shader_combined_resource_sampler> comb;
    for (uint32_t n = 0; n < 16; ++n)
        if (sh->sampler_mask & (1u << n))
        {
            vkd3d_shader_combined_resource_sampler c{};
            c.resource_index = n;
            c.sampler_index = n;
            c.shader_visibility = cb.shader_visibility;
            c.flags = VKD3D_SHADER_BINDING_FLAG_IMAGE;
            c.binding = {0, sampler_binding(sh->stage, n), 1};
            comb.push_back(c);
        }
    vkd3d_shader_interface_info ii{VKD3D_SHADER_STRUCTURE_TYPE_INTERFACE_INFO};
    ii.bindings = binds.data();
    ii.binding_count = (unsigned)binds.size();
    ii.combined_samplers = comb.data();
    ii.combined_sampler_count = (unsigned)comb.size();
    vkd3d_shader_spirv_target_info ti{VKD3D_SHADER_STRUCTURE_TYPE_SPIRV_TARGET_INFO};
    ti.environment = VKD3D_SHADER_SPIRV_ENVIRONMENT_VULKAN_1_0;
    ii.next = &ti;
    const void** tail = &ti.next;
    std::vector<vkd3d_shader_varying_map> varyings;
    vkd3d_shader_varying_map_info vmi{VKD3D_SHADER_STRUCTURE_TYPE_VARYING_MAP_INFO};
    if (!sh->stage && ps)
    {
        varyings.resize(std::max(1u, ps->in_sig.element_count));
        unsigned n = 0;
        vkd3d_shader_build_varying_map(&sh->out_sig, &ps->in_sig, &n, varyings.data());
        // D3D9 lets a pixel shader read components the vertex shader never writes (they are undefined); vkd3d refuses
        // that, so each varying consumes only what is written
        for (unsigned i = 0; i < n; ++i)
            if (varyings[i].output_signature_index < sh->out_sig.element_count)
                varyings[i].input_mask &= sh->out_sig.elements[varyings[i].output_signature_index].mask;
        vmi.varying_map = varyings.data();
        vmi.varying_count = n;
        *tail = &vmi;
        tail = &vmi.next;
    }
    vkd3d_shader_parameter1 params[2] = {};
    vkd3d_shader_parameter_info pi{VKD3D_SHADER_STRUCTURE_TYPE_PARAMETER_INFO};
    if (sh->stage && alpha_func != 8)
    {
        params[0].name = VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_FUNC;
        params[0].type = VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT;
        params[0].data_type = VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32;
        params[0].u.immediate_constant.u.u32 = alpha_func;
        params[1].name = VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_REF;
        params[1].type = VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT;
        params[1].data_type = VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32;
        params[1].u.immediate_constant.u.f32 = alpha_ref;
        pi.parameters = params;
        pi.parameter_count = 2;
        *tail = &pi;
        tail = &pi.next;
    }
    vkd3d_shader_d3dbc_source_info src{VKD3D_SHADER_STRUCTURE_TYPE_D3DBC_SOURCE_INFO};
    if (shadow)
    {
        src.shadow_samplers = shadow;
        *tail = &src;
        tail = &src.next;
    }
    vkd3d_shader_compile_info ci{VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    ci.next = &ii;
    ci.source = {sh->tokens.data(), sh->tokens.size() * 4};
    ci.source_type = VKD3D_SHADER_SOURCE_D3D_BYTECODE;
    ci.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
    ci.log_level = VKD3D_SHADER_LOG_WARNING;
    vkd3d_shader_code out{};
    char* msg = nullptr;
    const double t_shader = perf_now();
    int r = vkd3d_shader_compile(&ci, &out, &msg);
    VkShaderModule m = VK_NULL_HANDLE;
    if (r < 0)
        warn_once("cannot translate " + sh->name + ": " + (msg ? std::string(msg).substr(0, 300) : "?"));
    else
    {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = out.size;
        mi.pCode = (const uint32_t*)out.code;
        if (vkCreateShaderModule(g_dev, &mi, nullptr, &m) != VK_SUCCESS) { warn_once("bad SPIR-V for " + sh->name); m = VK_NULL_HANDLE; }
        vkd3d_shader_free_shader_code(&out);
        ++g_stats.variants;
    }
    vkd3d_shader_free_messages(msg);
    const double shader_s = perf_now() - t_shader;
    if (shader_s > 0.02)
        perf_log_slow("shader_compile", sh->name.c_str(), shader_s * 1e3);
    sh->variants[key] = m;
    return m;
}

// ---- vertex layouts --------------------------------------------------------------------------------------------------
struct DeclType { VkFormat f; uint32_t size; };
const DeclType kDeclTypes[17] = {
    {VK_FORMAT_R32_SFLOAT, 4}, {VK_FORMAT_R32G32_SFLOAT, 8}, {VK_FORMAT_R32G32B32_SFLOAT, 12},
    {VK_FORMAT_R32G32B32A32_SFLOAT, 16}, {VK_FORMAT_B8G8R8A8_UNORM, 4}, {VK_FORMAT_R8G8B8A8_USCALED, 4},
    {VK_FORMAT_R16G16_SSCALED, 4}, {VK_FORMAT_R16G16B16A16_SSCALED, 8}, {VK_FORMAT_R8G8B8A8_UNORM, 4},
    {VK_FORMAT_R16G16_SNORM, 4}, {VK_FORMAT_R16G16B16A16_SNORM, 8}, {VK_FORMAT_R16G16_UNORM, 4},
    {VK_FORMAT_R16G16B16A16_UNORM, 8}, {VK_FORMAT_A2B10G10R10_USCALED_PACK32, 4},
    {VK_FORMAT_A2B10G10R10_SNORM_PACK32, 4}, {VK_FORMAT_R16G16_SFLOAT, 4}, {VK_FORMAT_R16G16B16A16_SFLOAT, 8}};
const char* const kUsageNames[14] = {"POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD", "TANGENT",
                                     "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE"};

Decl* fvf_decl(uint32_t fvf)
{
    auto it = g_fvf.find(fvf);
    if (it != g_fvf.end()) return it->second.get();
    auto d = std::make_unique<Decl>();
    d->id = g_next_fvf_id++;
    uint16_t off = 0;
    uint32_t pos = fvf & 0x400e;
    if (pos == 0x004) { d->el.push_back({0, off, 3, 0, 9, 0}); off += 16; }
    else if (pos)
    {
        d->el.push_back({0, off, (uint8_t)(pos == 0x4002 ? 3 : 2), 0, 0, 0});
        off += pos == 0x4002 ? 16 : 12;
        uint32_t betas = pos >= 0x006 && pos <= 0x00e ? (pos - 0x004) / 2 : 0;
        if (betas) { d->el.push_back({0, off, (uint8_t)(std::min(betas, 4u) - 1), 0, 1, 0}); off += 4 * betas; }
    }
    if (fvf & 0x010) { d->el.push_back({0, off, 2, 0, 3, 0}); off += 12; }
    if (fvf & 0x020) { d->el.push_back({0, off, 0, 0, 4, 0}); off += 4; }
    if (fvf & 0x040) { d->el.push_back({0, off, 4, 0, 10, 0}); off += 4; }
    if (fvf & 0x080) { d->el.push_back({0, off, 4, 0, 10, 1}); off += 4; }
    uint32_t ntex = (fvf >> 8) & 15;
    for (uint32_t i = 0; i < ntex; ++i)
    {
        uint32_t f = (fvf >> (16 + 2 * i)) & 3, comps = f == 0 ? 2 : f == 1 ? 3 : f == 2 ? 4 : 1;
        d->el.push_back({0, off, (uint8_t)(comps - 1), 0, 5, (uint8_t)i});
        off += 4 * comps;
    }
    Decl* r = d.get();
    g_fvf[fvf] = std::move(d);
    return r;
}

struct VLayout
{
    std::vector<VkVertexInputAttributeDescription> attrs;
    std::vector<VkVertexInputBindingDescription> binds;
    std::vector<uint32_t> streams;              // the D3D stream of each binding (UINT32_MAX: the zero buffer)
    uint32_t id;
};
std::map<std::string, std::unique_ptr<VLayout>> g_vlayouts;

bool same_semantic(const std::string& name, uint32_t usage)
{
    if (usage >= 14) return false;
    return !strcasecmp(name.c_str(), kUsageNames[usage]) || (usage == 0 && !strcasecmp(name.c_str(), "SV_Position"));
}

VLayout* vertex_layout_slow(Shader* vs, Decl* decl, bool instanced)
{
    std::string key = std::to_string((uintptr_t)vs) + ":" + std::to_string(decl->id) + (instanced ? "i" : "");
    for (int s = 0; s < 16 && instanced; ++s) if (g_streams[s].freq & 0x80000000u) key += ":" + std::to_string(s);
    auto it = g_vlayouts.find(key);
    if (it != g_vlayouts.end()) return it->second.get();
    auto L = std::make_unique<VLayout>();
    L->id = (uint32_t)g_vlayouts.size() + 1;
    bool zero = false;
    for (const SigEl& in : vs->in)
    {
        const DeclEl* el = nullptr;
        for (const DeclEl& e : decl->el)
            if (e.index == in.index && same_semantic(in.name, e.usage)) { el = &e; break; }
        uint32_t binding;
        if (!el)
        {
            zero = true;
            binding = UINT32_MAX;
        }
        else
        {
            auto bi = std::find(L->streams.begin(), L->streams.end(), (uint32_t)el->stream);
            if (bi == L->streams.end()) { L->streams.push_back(el->stream); bi = L->streams.end() - 1; }
            binding = (uint32_t)(bi - L->streams.begin());
        }
        VkVertexInputAttributeDescription a{};
        a.location = in.reg;
        a.binding = binding;
        a.format = el && el->type < 17 ? kDeclTypes[el->type].f : VK_FORMAT_R32G32B32A32_SFLOAT;
        a.offset = el ? el->offset : 0;
        L->attrs.push_back(a);
    }
    for (size_t b = 0; b < L->streams.size(); ++b)
    {
        uint32_t s = L->streams[b];
        L->binds.push_back({(uint32_t)b, 0, instanced && (g_streams[s].freq & 0x80000000u) ? VK_VERTEX_INPUT_RATE_INSTANCE
                                                                                               : VK_VERTEX_INPUT_RATE_VERTEX});
    }
    if (zero)
    {
        uint32_t zb = (uint32_t)L->streams.size();
        L->streams.push_back(UINT32_MAX);
        L->binds.push_back({zb, 0, VK_VERTEX_INPUT_RATE_VERTEX});
        for (auto& a : L->attrs) if (a.binding == UINT32_MAX) a.binding = zb;
    }
    VLayout* r = L.get();
    g_vlayouts[key] = std::move(L);
    return r;
}

// the per-draw lookup in front of vertex_layout_slow (its text key built with to_string every draw)
struct VLKey
{
    const void* vs;
    uint32_t decl, inst;                       // inst: 0, or 1 << 16 | the streams with per-instance data
    bool operator==(const VLKey& o) const { return vs == o.vs && decl == o.decl && inst == o.inst; }
};
struct VLKeyHash
{
    size_t operator()(const VLKey& k) const { return std::hash<const void*>()(k.vs) ^ ((size_t)k.decl * 0x9e3779b97f4a7c15ull) ^ k.inst; }
};
std::unordered_map<VLKey, VLayout*, VLKeyHash> g_vl_fast;
VLayout* vertex_layout(Shader* vs, Decl* decl, bool instanced)
{
    VLKey k{vs, decl->id, 0};
    if (instanced)
    {
        k.inst = 1u << 16;
        for (int s = 0; s < 16; ++s) if (g_streams[s].freq & 0x80000000u) k.inst |= 1u << s;
    }
    auto it = g_vl_fast.find(k);
    if (it != g_vl_fast.end()) return it->second;
    return g_vl_fast[k] = vertex_layout_slow(vs, decl, instanced);
}

// ---- pipelines -------------------------------------------------------------------------------------------------------
const VkBlendFactor kBlend[16] = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
    VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR,
    VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_SRC_ALPHA,
    VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR};
const VkBlendOp kBlendOp[6] = {VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT,
                               VK_BLEND_OP_MIN, VK_BLEND_OP_MAX};
VkBlendFactor bf(uint32_t v) { return v < 16 ? kBlend[v] : VK_BLEND_FACTOR_ONE; }
VkBlendOp bo(uint32_t v) { return v < 6 ? kBlendOp[v] : VK_BLEND_OP_ADD; }
VkCompareOp cmp(uint32_t v) { return v >= 1 && v <= 8 ? (VkCompareOp)(v - 1) : VK_COMPARE_OP_ALWAYS; }
VkStencilOp sop(uint32_t v) { return v >= 1 && v <= 8 ? (VkStencilOp)(v - 1) : VK_STENCIL_OP_KEEP; }

VkPipeline pipeline_slow(VkShaderModule vsm, VkShaderModule psm, VLayout* L, VkPrimitiveTopology topo)
{
    bool blend = rs[ALPHABLENDENABLE] != 0;
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vsm; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = psm; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = (uint32_t)L->binds.size();
    vi.pVertexBindingDescriptions = L->binds.data();
    vi.vertexAttributeDescriptionCount = (uint32_t)L->attrs.size();
    vi.pVertexAttributeDescriptions = L->attrs.data();
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = topo;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rz{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rz.polygonMode = VK_POLYGON_MODE_FILL;
    rz.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[4] = {};
    const uint32_t masks[4] = {rs[COLORWRITEENABLE], rs[COLORWRITEENABLE1], rs[COLORWRITEENABLE2], rs[COLORWRITEENABLE3]};
    for (int i = 0; i < g_att.ncolor; ++i)
    {
        VkPipelineColorBlendAttachmentState& c = cba[i];
        c.colorWriteMask = masks[i] & 15;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_phys, g_att.cfmt[i], &fp);
        if (!blend || !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) continue;
        c.blendEnable = VK_TRUE;
        uint32_t sb = rs[SRCBLEND], db = rs[DESTBLEND];
        c.srcColorBlendFactor = bf(sb);
        c.dstColorBlendFactor = bf(db);
        if (sb == 12) { c.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; c.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; }
        if (sb == 13) { c.srcColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; c.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; }
        c.colorBlendOp = bo(rs[BLENDOP]);
        c.srcAlphaBlendFactor = c.srcColorBlendFactor;
        c.dstAlphaBlendFactor = c.dstColorBlendFactor;
        c.alphaBlendOp = c.colorBlendOp;
        if (rs[SEPARATEALPHABLENDENABLE])
        {
            c.srcAlphaBlendFactor = bf(rs[SRCBLENDALPHA]);
            c.dstAlphaBlendFactor = bf(rs[DESTBLENDALPHA]);
            c.alphaBlendOp = bo(rs[BLENDOPALPHA]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = (uint32_t)g_att.ncolor;
    cb.pAttachments = cba;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT,
        VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
        VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = sizeof dyn / sizeof dyn[0];
    dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = (uint32_t)g_att.ncolor;
    ri.pColorAttachmentFormats = g_att.cfmt;
    ri.depthAttachmentFormat = g_att.depth ? g_depth_format : VK_FORMAT_UNDEFINED;
    ri.stencilAttachmentFormat = ri.depthAttachmentFormat;
    VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pi.pNext = &ri;
    pi.stageCount = 2;
    pi.pStages = st;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rz;
    pi.pMultisampleState = &ms;
    pi.pDepthStencilState = &ds;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dy;
    pi.layout = g_pipe_layout;
    VkPipeline p = VK_NULL_HANDLE;
    const double t_create = perf_now();
    if (vkCreateGraphicsPipelines(g_dev, g_pcache, 1, &pi, nullptr, &p) != VK_SUCCESS)
    {
        warn_once("pipeline creation failed");
        p = VK_NULL_HANDLE;
    }
    ++g_stats.pipelines;
    ++g_pipe_total;
    const double create_s = perf_now() - t_create;
    if (p && create_s > 0.05)                      // a real compile, not a cache hit
    {
        ++g_pipe_compiled;
        g_last_compile = perf_now();
        perf_log_slow("pipeline_compile", "vkCreateGraphicsPipelines", create_s * 1e3);
    }
    return p;
}

// The per-draw lookup: a binary key over everything pipeline_slow depends on, checked against the previous draw's
// first (consecutive draws mostly share a pipeline) and then a hash map; pipeline_slow builds a new one.
// Building a text key (snprintf, to_string) and hashing it cost microseconds per draw on the Switch.
struct PipeKey
{
    const void* vsm;
    const void* psm;
    uint32_t lid, topo_class, depth_fmt, ncolor, cfmt[4], blend[8], wmask[4];
    bool operator==(const PipeKey& o) const { return !memcmp(this, &o, sizeof *this); }
};
struct BytesHash
{
    template <class T> size_t operator()(const T& k) const
    {
        const uint8_t* p = (const uint8_t*)&k;
        uint64_t h = 1469598103934665603ull;
        for (size_t i = 0; i < sizeof k; ++i) h = (h ^ p[i]) * 1099511628211ull;
        return (size_t)h;
    }
};
struct PipeEntry { VkPipeline pipe; uint64_t last_use; };
std::unordered_map<PipeKey, PipeEntry, BytesHash> g_pipes_fast;
PipeKey g_pk_last;
VkPipeline g_pk_last_p = VK_NULL_HANDLE;
bool g_pk_last_ok;
uint64_t g_pipe_evicted = 0;

// Host heap pressure: every Mesa/Vulkan pipeline object lives in the 992 MB newlib heap next to the NVK device
// memory and the game's thread stacks, and the game keeps creating pipeline variants as new materials appear. When
// the heap gets close to its ceiling, retire the least recently used pipelines (the VkPipeline objects only; the
// pipeline cache and the shader cache keep their data). Their destruction is deferred until the frame's fence so a
// pipeline referenced by a command buffer in flight is never destroyed under the GPU. The next use rebuilds it from
// the pipeline cache. This is a safety valve against std::bad_alloc on long sessions, not part of normal play.
//
// It must be bounded and it must prove it works. Measured in River City (2026-12-16): the heap crossed 900 MB when
// NVK allocated one more 64 MB device-memory block, and the first sweep evicted 829 pipelines for 1 MB - the memory
// was not in the pipeline objects. The old loop then evicted on every new pipeline (the heap never fell), so every
// draw rebuilt its pipeline: ~400 a second, 2 fps. Now a sweep keeps a floor, takes a quarter of the cache at most,
// runs once every kPipeSweepGap frames, and after two sweeps that did not lower the heap it stops for the run: the
// cache stays useful and the valve does not fight a consumer it cannot free. A separate hard cap keeps the map
// bounded whatever the heap does.
const uint64_t kPipeHeapHighMb = 900;
const size_t kPipeCap = 4096;                   // hard bound on cached pipelines (LRU beyond it)
const size_t kPipeFloor = 256;                  // a pressure sweep never goes below this
const uint64_t kPipeSweepGap = 600;             // present frames between pressure sweeps
const uint64_t kPipeSweepGainMb = 8;            // a sweep must lower the heap by this much to count as working
uint64_t g_pipe_sweep_frame, g_pipe_sweep_heap;
int g_pipe_sweep_futile;
bool g_pipe_sweeps_off;

// Evicts the least recently used pipeline (not `keep`); true if one was found.
bool evict_one(const PipeKey& keep)
{
    auto victim = g_pipes_fast.end();
    for (auto it = g_pipes_fast.begin(); it != g_pipes_fast.end(); ++it)
    {
        if (it->first == keep) continue;
        if (victim == g_pipes_fast.end() || it->second.last_use < victim->second.last_use) victim = it;
    }
    if (victim == g_pipes_fast.end()) return false;
    defer_pipeline(victim->second.pipe);
    g_pipes_fast.erase(victim);
    ++g_pipe_evicted;
    g_pk_last_ok = false;
    return true;
}

void evict_pipelines(const PipeKey& keep)
{
    // the hard bound: independent of the heap, so a session with more material variants than memory stays predictable
    if (g_pipes_fast.size() >= kPipeCap)
    {
        const size_t target = kPipeCap * 3 / 4;
        size_t n = 0;
        while (g_pipes_fast.size() > target && evict_one(keep)) ++n;
        rlog("[vk] pipeline cache full: evicted %zu (cap %zu, %zu cached, %llu evicted so far)\n", n, kPipeCap,
             g_pipes_fast.size(), (unsigned long long)g_pipe_evicted);
    }
    if (g_pipe_sweeps_off) return;
    const uint64_t heap = fnv_host_heap_used_mb();
    if (heap < kPipeHeapHighMb) return;
    const uint64_t use = g_present_count.load(std::memory_order_relaxed);
    if (g_pipe_sweep_frame && use - g_pipe_sweep_frame < kPipeSweepGap) return;
    // judge the previous sweep now: its pipelines were destroyed at the end of their frames
    if (g_pipe_sweep_frame)
    {
        if (heap + kPipeSweepGainMb <= g_pipe_sweep_heap) g_pipe_sweep_futile = 0;
        else if (++g_pipe_sweep_futile >= 2)
        {
            g_pipe_sweeps_off = true;
            rlog("[vk] host heap pressure: pipeline eviction does not lower the heap (%llu -> %llu MB, %zu cached): "
                 "the memory is elsewhere (device memory, thread stacks); stopping pipeline eviction for this run\n",
                 (unsigned long long)g_pipe_sweep_heap, (unsigned long long)heap, g_pipes_fast.size());
            return;
        }
    }
    g_pipe_sweep_frame = use ? use : 1;
    g_pipe_sweep_heap = heap;
    const size_t target = std::max(kPipeFloor, g_pipes_fast.size() * 3 / 4);
    size_t n = 0;
    while (g_pipes_fast.size() > target && evict_one(keep)) ++n;
    if (n)
        rlog("[vk] host heap pressure: evicted %zu old pipelines (heap %llu MB, %zu cached, %llu evicted so far)\n",
             n, (unsigned long long)heap, g_pipes_fast.size(), (unsigned long long)g_pipe_evicted);
}

VkPipeline pipeline(VkShaderModule vsm, VkShaderModule psm, VLayout* L, VkPrimitiveTopology topo)
{
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.vsm = (const void*)vsm;
    k.psm = (const void*)psm;
    k.lid = L->id;
    k.topo_class = topo == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ? 0 : topo <= VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ? 1 : 2;
    k.depth_fmt = (uint32_t)(g_att.depth ? g_depth_format : 0);
    k.ncolor = (uint32_t)g_att.ncolor;
    for (int i = 0; i < g_att.ncolor && i < 4; ++i) k.cfmt[i] = (uint32_t)g_att.cfmt[i];
    k.blend[0] = rs[ALPHABLENDENABLE] != 0;
    k.blend[1] = rs[SRCBLEND]; k.blend[2] = rs[DESTBLEND]; k.blend[3] = rs[BLENDOP];
    k.blend[4] = rs[SEPARATEALPHABLENDENABLE]; k.blend[5] = rs[SRCBLENDALPHA]; k.blend[6] = rs[DESTBLENDALPHA];
    k.blend[7] = rs[BLENDOPALPHA];
    k.wmask[0] = rs[COLORWRITEENABLE] & 15; k.wmask[1] = rs[COLORWRITEENABLE1] & 15;
    k.wmask[2] = rs[COLORWRITEENABLE2] & 15; k.wmask[3] = rs[COLORWRITEENABLE3] & 15;
    const uint64_t use = g_present_count.load(std::memory_order_relaxed);
    if (g_pk_last_ok && k == g_pk_last) return g_pk_last_p;
    VkPipeline p;
    auto it = g_pipes_fast.find(k);
    if (it != g_pipes_fast.end())
    {
        it->second.last_use = use;
        p = it->second.pipe;
    }
    else
    {
        evict_pipelines(k);
        p = pipeline_slow(vsm, psm, L, topo);
        g_pipes_fast.emplace(k, PipeEntry{p, use});
    }
    g_pk_last = k;
    g_pk_last_p = p;
    g_pk_last_ok = true;
    return p;
}

VkSampler sampler_for(uint32_t stage, bool nearest_only)
{
    const uint32_t* s = ss[stage];
    uint32_t aniso = (s[5] == 3 || s[6] == 3) && !nearest_only ? std::max(1u, std::min(16u, s[10])) : 1;
    uint64_t key = (uint64_t)s[1] | (uint64_t)s[2] << 3 | (uint64_t)s[3] << 6 | (uint64_t)(s[5] & 7) << 9 |
                   (uint64_t)(s[6] & 7) << 12 | (uint64_t)(s[7] & 3) << 15 | (uint64_t)aniso << 17 |
                   (uint64_t)(nearest_only ? 1 : 0) << 22 | (uint64_t)(s[9] & 15) << 23 | (uint64_t)(s[4] == 0xffffffffu) << 27;
    auto it = g_samplers.find(key);
    if (it != g_samplers.end()) return it->second;
    auto addr = [](uint32_t v) {
        switch (v) { case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                     case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; case 5: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
                     default: return VK_SAMPLER_ADDRESS_MODE_REPEAT; }
    };
    auto filt = [nearest_only](uint32_t v) { return !nearest_only && v >= 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; };
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = aniso > 1 ? VK_FILTER_LINEAR : filt(s[5]);
    si.minFilter = aniso > 1 ? VK_FILTER_LINEAR : filt(s[6]);
    si.mipmapMode = s[7] == 2 && !nearest_only ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = addr(s[1]);
    si.addressModeV = addr(s[2]);
    si.addressModeW = addr(s[3]);
    si.anisotropyEnable = aniso > 1;
    si.maxAnisotropy = (float)aniso;
    si.minLod = (float)s[9];
    si.maxLod = s[7] == 0 ? (float)s[9] : VK_LOD_CLAMP_NONE;   // D3DTEXF_NONE: no mipmapping
    si.borderColor = s[4] == 0xffffffffu ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : (s[4] >> 24) ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                                                                                          : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler smp;
    VKC(vkCreateSampler(g_dev, &si, nullptr, &smp));
    g_samplers[key] = smp;
    return smp;
}

// ---- attachments and rendering ---------------------------------------------------------------------------------------
Tex* g_sub_depth = nullptr;                     // a depth buffer of the targets' size when the game's is smaller
void compute_attachments(Attach& a)
{
    memset(&a, 0, sizeof a);
    uint32_t w = 0, h = 0;
    for (int i = 0; i < 4; ++i)
    {
        if (!g_rt[i].id) continue;
        auto it = g_tex.find(g_rt[i].id);
        if (it == g_tex.end()) continue;
        Tex* t = it->second.get();
        if (t->null_rt || !t->img || !t->attachable || t->fi.depth) continue;
        uint32_t lw = std::max(1u, t->w >> g_rt[i].level), lh = std::max(1u, t->h >> g_rt[i].level);
        if (a.ncolor && (lw != w || lh != h)) { warn_once("render targets of different sizes"); continue; }
        while (a.ncolor < i) { a.cfmt[a.ncolor] = VK_FORMAT_UNDEFINED; ++a.ncolor; }
        a.color[i] = t;
        a.cview[i] = target_view(t, g_rt[i].face, g_rt[i].level);
        a.cfmt[i] = t->fi.vk;
        a.ncolor = i + 1;
        w = lw; h = lh;
    }
    if (g_depth)
    {
        auto it = g_tex.find(g_depth);
        if (it != g_tex.end() && it->second->img && it->second->fi.depth && it->second->attachable)
        {
            Tex* t = it->second.get();
            if (!w || (t->w >= w && t->h >= h)) { a.depth = t; if (!w) { w = t->w; h = t->h; } }
            else
            {
                if (!g_sub_depth || g_sub_depth->w != w || g_sub_depth->h != h)
                {
                    create_texture(0xfffffff0u, 4, 75, w, h, 1, 1, 2);
                    g_sub_depth = g_tex[0xfffffff0u].get();
                }
                a.depth = g_sub_depth;
            }
            a.dview = target_view(a.depth, 0, 0);
        }
    }
    a.w = w; a.h = h;
}

bool begin_rendering()
{
    if (g_rendering) return true;
    compute_attachments(g_att);
    if (!g_att.ncolor && !g_att.depth) return false;
    barrier();
    // optimal mode: put each target into its attachment-optimal layout before the pass (compression on). Done here,
    // outside the pass. In general mode every layout below stays GENERAL and no transition is emitted.
    const VkImageLayout col_lo = optimal_layouts() ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    const VkImageLayout dep_lo = optimal_layouts() ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    for (int i = 0; i < g_att.ncolor; ++i)
        tex_layout(g_att.color[i], col_lo, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
    if (g_att.depth)
        tex_layout(g_att.depth, dep_lo, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
    VkRenderingAttachmentInfo ca[4];
    for (int i = 0; i < g_att.ncolor; ++i)
    {
        ca[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca[i].imageView = g_att.cview[i];
        ca[i].imageLayout = col_lo;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    da.imageView = g_att.dview;
    da.imageLayout = dep_lo;
    da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {g_att.w, g_att.h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = (uint32_t)g_att.ncolor;
    ri.pColorAttachments = ca;
    ri.pDepthAttachment = g_att.depth ? &da : nullptr;
    ri.pStencilAttachment = g_att.depth ? &da : nullptr;
    vkCmdBeginRendering(g_cmd, &ri);
    g_rendering = true;
    ++g_stats.passes;
    return true;
}

VkRect2D viewport_rect()
{
    int32_t x = std::max(0, (int32_t)g_vp[0]), y = std::max(0, (int32_t)g_vp[1]);
    int32_t w = std::min((int32_t)g_vp[2], (int32_t)g_att.w - x), h = std::min((int32_t)g_vp[3], (int32_t)g_att.h - y);
    return {{x, y}, {(uint32_t)std::max(0, w), (uint32_t)std::max(0, h)}};
}
VkRect2D scissor_rect()
{
    VkRect2D r = viewport_rect();
    if (rs[SCISSORTESTENABLE])
    {
        int32_t l = std::max(g_scissor[0], r.offset.x), t = std::max(g_scissor[1], r.offset.y);
        int32_t rr = std::min(g_scissor[2], r.offset.x + (int32_t)r.extent.width), b = std::min(g_scissor[3], r.offset.y + (int32_t)r.extent.height);
        r = {{l, t}, {(uint32_t)std::max(0, rr - l), (uint32_t)std::max(0, b - t)}};
    }
    return r;
}

void clear(uint32_t flags, uint32_t color, float z, uint32_t stencil)
{
    end_rendering();
    if (!begin_rendering()) return;
    VkClearAttachment ca[5];
    uint32_t n = 0;
    if (flags & 1)
        for (int i = 0; i < g_att.ncolor; ++i)
        {
            if (!g_att.color[i]) continue;
            ca[n] = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)i, {}};
            ca[n].clearValue.color = {{((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f,
                                       (color >> 24) / 255.0f}};
            ++n;
        }
    if (g_att.depth && (flags & 6))
    {
        ca[n] = {(VkImageAspectFlags)((flags & 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (flags & 4 ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)), 0, {}};
        ca[n].clearValue.depthStencil = {std::min(1.0f, std::max(0.0f, z)), stencil & 255};
        ++n;
    }
    VkClearRect cr{scissor_rect(), 0, 1};
    if (n && cr.rect.extent.width && cr.rect.extent.height) vkCmdClearAttachments(g_cmd, n, ca, 1, &cr);
}

// ---- draws -----------------------------------------------------------------------------------------------------------
uint32_t vert_count(uint32_t prim, uint32_t pc)
{
    switch (prim)
    {
    case 1: return pc;
    case 2: return pc * 2;
    case 3: return pc + 1;
    case 4: return pc * 3;
    case 5: case 6: return pc + 2;
    }
    return 0;
}
const VkPrimitiveTopology kTopo[7] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
    VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN};

struct ConstSlot { uint32_t ver = 0, off = 0, bytes = 0; } g_cslot[2];
void forget_constants() { g_cslot[0].ver = g_cslot[1].ver = 0; }
// a draw puts its user-pointer data and constants in the arenas only after this: no flush can come between them
void ensure_room(uint32_t vtx_bytes)
{
    uint32_t align = (uint32_t)g_props.limits.minUniformBufferOffsetAlignment;
    uint32_t uni = 2 * (kVsConstBytes + align);
    if (F().vtx_used + vtx_bytes + 64 > kVertexArena || F().uni_used + uni > kUniformArena) flush_wait();
}

// Where the per-draw CPU time goes (reported every 600 frames): setup (shaders, pipeline, dynamic state),
// descriptors (building and pushing them) and geometry (vertex buffers, the draw call).
uint64_t g_draw_ns[4];                      // setup, descriptors, geometry, total
uint32_t g_draw_count;
uint64_t now_ns()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void draw(uint32_t op, const uint32_t* w, const uint8_t* data)
{
    const uint64_t t0 = now_ns();
    auto vi = g_sh.find(g_vs), pi = g_sh.find(g_ps);
    if (vi == g_sh.end() || pi == g_sh.end() || !vi->second->ok || !pi->second->ok)
    {
        ++g_stats.skipped;
        if (!g_vs || !g_ps) warn_once("draw without shaders (fixed function) skipped");
        return;
    }
    Shader* vs = vi->second.get();
    Shader* ps = pi->second.get();
    uint32_t prim = w[0], count = 0, start = 0, instances = 1;
    int32_t base_vertex = 0;
    bool indexed = false, up = op == OP_DRAW_UP || op == OP_DRAW_INDEXED_UP, up32 = false;
    uint32_t up_vtx = 0, up_idx = 0, up_stride = 0;
    if (prim < 1 || prim > 6) return;
    if (op == OP_DRAW_UP) ensure_room(w[3]);
    else if (op == OP_DRAW_INDEXED_UP) ensure_room(w[6] + w[7] + 16);
    else ensure_room(0);
    if (op == OP_DRAW) { start = w[1]; count = vert_count(prim, w[2]); }
    else if (op == OP_DRAW_INDEXED) { base_vertex = (int32_t)w[1]; start = w[4]; count = vert_count(prim, w[5]); indexed = true; }
    else if (op == OP_DRAW_UP)
    {
        count = vert_count(prim, w[1]); up_stride = w[2];
        up_vtx = arena_put(&Frame::vertices, &Frame::vtx_used, kVertexArena, data, w[3], 16);
    }
    else
    {
        count = vert_count(prim, w[3]); up32 = w[4] != 0; up_stride = w[5];
        uint32_t ib = w[6], vb = w[7];
        up_idx = arena_put(&Frame::vertices, &Frame::vtx_used, kVertexArena, data, ib, 16);
        up_vtx = arena_put(&Frame::vertices, &Frame::vtx_used, kVertexArena, data + ((ib + 3) & ~3u), vb, 16);
        indexed = true;
    }
    if (!count || up_vtx == UINT32_MAX || up_idx == UINT32_MAX) return;
    Decl* decl = nullptr;
    if (g_decl_id) { auto d = g_decl.find(g_decl_id); if (d != g_decl.end()) decl = d->second.get(); }
    else decl = fvf_decl(g_fvf_cur);
    if (!decl) { ++g_stats.skipped; return; }
    Stream saved0 = g_streams[0];
    if (up) g_streams[0] = {0xfffffffeu, up_vtx, up_stride, 1};
    bool instanced = !up && (g_streams[0].freq & 0x40000000u);
    if (instanced) instances = std::max(1u, g_streams[0].freq & 0xffff);

    // shader variants
    uint32_t afunc = rs[ALPHATESTENABLE] ? std::max(1u, std::min(8u, rs[ALPHAFUNC])) : 8u;
    uint32_t aref = afunc == 8 ? 0 : rs[ALPHAREF] & 255;
    uint32_t shadow = 0;
    for (uint32_t n = 0; n < 16; ++n)
        if (ps->sampler_mask & (1u << n))
        {
            auto t = g_tex.find(g_texbind[n]);
            if (t != g_tex.end() && t->second->fi.depth && t->second->fmt != kINTZ) shadow |= 1u << n;
        }
    VkShaderModule psm = compile_variant(ps, (uint64_t)afunc << 8 | aref | (uint64_t)shadow << 16, nullptr, afunc, aref / 255.0f, shadow);
    VkShaderModule vsm = compile_variant(vs, ps->id, ps, 8, 0, 0);
    if (!psm || !vsm) { ++g_stats.skipped; g_streams[0] = saved0; return; }

    if (!begin_rendering()) { g_streams[0] = saved0; return; }
    VLayout* L = vertex_layout(vs, decl, instanced);
    VkPipeline p = pipeline(vsm, psm, L, kTopo[prim]);
    if (!p) { ++g_stats.skipped; g_streams[0] = saved0; return; }
    // dynamic state (only what changed since the last draw in this command buffer)
    VkRect2D vr = viewport_rect();
    VkViewport v{(float)vr.offset.x + 0.5f, (float)(vr.offset.y + (int32_t)vr.extent.height) + 0.5f, (float)vr.extent.width,
                 -(float)vr.extent.height, std::min(g_vp[4], g_vp[5]), std::max(g_vp[4], g_vp[5])};
    VkRect2D sc = scissor_rect();
    if (!vr.extent.width || !vr.extent.height || !sc.extent.width || !sc.extent.height) { g_streams[0] = saved0; return; }
    DynState n;
    memset(&n, 0, sizeof n);
    n.pipe = p;
    n.vp = v;
    n.sc = sc;
    n.cull = rs[CULLMODE] == 1 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
    n.front = rs[CULLMODE] == 3 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    n.topo = kTopo[prim];
    bool z = g_att.depth && rs[ZENABLE];
    n.ztest = z;
    n.zwrite = z && rs[ZWRITEENABLE];
    n.zcmp = cmp(rs[ZFUNC]);
    float bias, slope;
    memcpy(&bias, &rs[DEPTHBIAS], 4);
    memcpy(&slope, &rs[SLOPESCALEDEPTHBIAS], 4);
    n.bias_en = bias != 0 || slope != 0;
    n.bias[0] = bias * 16777215.0f;
    n.bias[1] = slope;
    n.st_en = g_att.depth && rs[STENCILENABLE];
    n.sop_front[0] = sop(rs[STENCILFAIL]); n.sop_front[1] = sop(rs[STENCILPASS]); n.sop_front[2] = sop(rs[STENCILZFAIL]);
    n.sop_front[3] = cmp(rs[STENCILFUNC]);
    if (rs[TWOSIDEDSTENCILMODE])
    {
        n.sop_back[0] = sop(rs[CCW_STENCILFAIL]); n.sop_back[1] = sop(rs[CCW_STENCILPASS]); n.sop_back[2] = sop(rs[CCW_STENCILZFAIL]);
        n.sop_back[3] = cmp(rs[CCW_STENCILFUNC]);
    }
    else memcpy(n.sop_back, n.sop_front, sizeof n.sop_back);
    n.cmask = rs[STENCILMASK] & 255;
    n.wmask = rs[STENCILWRITEMASK] & 255;
    n.ref = rs[STENCILREF] & 255;
    uint32_t bfc = rs[BLENDFACTOR];
    n.blend[0] = ((bfc >> 16) & 255) / 255.0f; n.blend[1] = ((bfc >> 8) & 255) / 255.0f;
    n.blend[2] = (bfc & 255) / 255.0f; n.blend[3] = (bfc >> 24) / 255.0f;
    const bool all = !g_dyn_valid;
    DynState& o = g_dyn;
#define DYN_CHANGED(f) (all || memcmp(&n.f, &o.f, sizeof n.f) != 0)
    if (DYN_CHANGED(pipe)) vkCmdBindPipeline(g_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    if (DYN_CHANGED(vp)) vkCmdSetViewportWithCount(g_cmd, 1, &n.vp);
    if (DYN_CHANGED(sc)) vkCmdSetScissorWithCount(g_cmd, 1, &n.sc);
    if (DYN_CHANGED(cull)) vkCmdSetCullMode(g_cmd, (VkCullModeFlags)n.cull);
    if (DYN_CHANGED(front)) vkCmdSetFrontFace(g_cmd, (VkFrontFace)n.front);
    if (DYN_CHANGED(topo)) vkCmdSetPrimitiveTopology(g_cmd, (VkPrimitiveTopology)n.topo);
    if (DYN_CHANGED(ztest)) vkCmdSetDepthTestEnable(g_cmd, n.ztest);
    if (DYN_CHANGED(zwrite)) vkCmdSetDepthWriteEnable(g_cmd, n.zwrite);
    if (DYN_CHANGED(zcmp)) vkCmdSetDepthCompareOp(g_cmd, (VkCompareOp)n.zcmp);
    if (DYN_CHANGED(bias_en)) vkCmdSetDepthBiasEnable(g_cmd, n.bias_en);
    if (DYN_CHANGED(bias)) vkCmdSetDepthBias(g_cmd, n.bias[0], 0, n.bias[1]);
    if (DYN_CHANGED(st_en)) vkCmdSetStencilTestEnable(g_cmd, n.st_en);
    if (DYN_CHANGED(sop_front))
        vkCmdSetStencilOp(g_cmd, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp)n.sop_front[0], (VkStencilOp)n.sop_front[1],
                          (VkStencilOp)n.sop_front[2], (VkCompareOp)n.sop_front[3]);
    if (DYN_CHANGED(sop_back))
        vkCmdSetStencilOp(g_cmd, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp)n.sop_back[0], (VkStencilOp)n.sop_back[1],
                          (VkStencilOp)n.sop_back[2], (VkCompareOp)n.sop_back[3]);
    if (DYN_CHANGED(cmask)) vkCmdSetStencilCompareMask(g_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, n.cmask);
    if (DYN_CHANGED(wmask)) vkCmdSetStencilWriteMask(g_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, n.wmask);
    if (DYN_CHANGED(ref)) vkCmdSetStencilReference(g_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, n.ref);
    if (DYN_CHANGED(blend)) vkCmdSetBlendConstants(g_cmd, n.blend);
#undef DYN_CHANGED
    g_dyn = n;
    g_dyn_valid = true;

    const uint64_t t1 = now_ns();
    g_draw_ns[0] += t1 - t0;
    // descriptors: constants (reuploaded when they changed) and samplers
    VkWriteDescriptorSet wr[22];
    VkDescriptorBufferInfo cbi[2];
    VkDescriptorImageInfo ii[20];
    DrawBound::Desc nd[22];
    uint32_t nw = 0, ni = 0;
    for (int s = 0; s < 2; ++s)
    {
        uint32_t ver = s ? g_psc_ver : g_vsc_ver;
        uint32_t need = (s ? ps : vs)->const_bytes;
        if (g_cslot[s].ver != ver || g_cslot[s].bytes < need)
        {
            // the full block is reserved (the descriptor covers it), only what this shader reads is copied
            uint32_t off = arena_put(&Frame::uniforms, &Frame::uni_used, kUniformArena, nullptr,
                                     s ? kPsConstBytes : kVsConstBytes, (uint32_t)g_props.limits.minUniformBufferOffsetAlignment);
            if (off != UINT32_MAX) memcpy(F().uniforms.map + off, s ? (const void*)g_psc : (const void*)g_vsc, need);
            g_cslot[s] = {ver, off, need};
        }
        cbi[s] = {F().uniforms.buf, g_cslot[s].off, s ? kPsConstBytes : kVsConstBytes};
        wr[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr[nw].dstBinding = (uint32_t)s;
        wr[nw].descriptorCount = 1;
        wr[nw].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        wr[nw].pBufferInfo = &cbi[s];
        nd[nw] = {wr[nw].dstBinding, 1, (uint32_t)VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_NULL_HANDLE, VK_NULL_HANDLE,
                  cbi[s].buffer, cbi[s].offset, cbi[s].range};
        ++nw;
    }
    for (int s = 0; s < 2; ++s)
    {
        Shader* sh = s ? ps : vs;
        for (uint32_t n = 0; n < 16; ++n)
        {
            if (!(sh->sampler_mask & (1u << n))) continue;
            uint32_t stage = s ? n : 16 + n;
            if (stage >= kMaxTex) continue;
            VkImageViewType dim = sh->sampler_dim[n];
            VkImageView view = g_dummy[dim == VK_IMAGE_VIEW_TYPE_CUBE ? 1 : dim == VK_IMAGE_VIEW_TYPE_3D ? 2 : 0];
            bool nearest = false;
            auto t = g_tex.find(g_texbind[stage]);
            if (t != g_tex.end() && t->second->sample)
            {
                Tex* tx = t->second.get();
                bool bound = tx == g_att.depth;
                for (int c = 0; c < g_att.ncolor; ++c) bound |= tx == g_att.color[c];
                VkImageViewType tdim = tx->kind == 1 ? VK_IMAGE_VIEW_TYPE_CUBE : tx->kind == 2 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
                // optimal mode: only sample a real texture if it is actually in the shader-read layout right now
                // (uploaded or finished as a target). Otherwise fall back to the dummy, which is always shader-read.
                const bool ready = !optimal_layouts() || tx->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                if (!bound && tdim == dim && ready) view = tx->sample;
                else if (bound) warn_once("a texture sampled while it is a render target: dummy bound");
                if (tx->linear < 0)
                {
                    VkFormatProperties fp;
                    vkGetPhysicalDeviceFormatProperties(g_phys, tx->fi.vk, &fp);
                    tx->linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 1 : 0;
                }
                nearest = !tx->linear;
            }
            ii[ni] = {sampler_for(stage, nearest), view,
                      optimal_layouts() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL};
            wr[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wr[nw].dstBinding = sampler_binding((uint32_t)s, n);
            wr[nw].descriptorCount = 1;
            wr[nw].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr[nw].pImageInfo = &ii[ni];
            nd[nw] = {wr[nw].dstBinding, 1, (uint32_t)VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, ii[ni].sampler,
                      ii[ni].imageView, VK_NULL_HANDLE, 0, 0};
            ++nw; ++ni;
        }
    }
    if (!g_bound.valid || g_bound.ndesc != nw || memcmp(g_bound.desc, nd, nw * sizeof nd[0]))
    {
        p_vkCmdPushDescriptorSetKHR(g_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipe_layout, 0, nw, wr);
        memcpy(g_bound.desc, nd, nw * sizeof nd[0]);
        g_bound.ndesc = nw;
    }
    const uint64_t t2 = now_ns();
    g_draw_ns[1] += t2 - t1;

    // vertex buffers
    VkBuffer vbs[17];
    VkDeviceSize offs[17], strides[17];
    for (size_t b = 0; b < L->streams.size(); ++b)
    {
        uint32_t s = L->streams[b];
        if (s == UINT32_MAX) { vbs[b] = g_zero_vb; offs[b] = 0; strides[b] = 0; continue; }
        const Stream& st = g_streams[s];
        strides[b] = st.stride;
        if (st.id == 0xfffffffeu) { vbs[b] = F().vertices.buf; offs[b] = st.offset; continue; }
        auto bi = g_buf.find(st.id);
        if (bi == g_buf.end()) { ++g_stats.skipped; g_streams[0] = saved0; return; }
        vbs[b] = bi->second->buf;
        offs[b] = st.offset;
    }
    const uint32_t nvb = (uint32_t)L->streams.size();
    if (nvb && (!g_bound.valid || g_bound.nvbs != nvb ||
                memcmp(g_bound.vbs, vbs, nvb * sizeof vbs[0]) || memcmp(g_bound.offs, offs, nvb * sizeof offs[0]) ||
                memcmp(g_bound.strides, strides, nvb * sizeof strides[0])))
    {
        vkCmdBindVertexBuffers2(g_cmd, 0, nvb, vbs, offs, nullptr, strides);
        memcpy(g_bound.vbs, vbs, nvb * sizeof vbs[0]);
        memcpy(g_bound.offs, offs, nvb * sizeof offs[0]);
        memcpy(g_bound.strides, strides, nvb * sizeof strides[0]);
        g_bound.nvbs = nvb;
    }
    g_streams[0] = saved0;
    ++g_stats.draws;
    auto bind_ib = [&](VkBuffer b, VkDeviceSize o, VkIndexType t) {
        if (g_bound.valid && g_bound.ib == b && g_bound.ib_off == o && g_bound.ib_type == t) return;
        vkCmdBindIndexBuffer(g_cmd, b, o, t);
        g_bound.ib = b;
        g_bound.ib_off = o;
        g_bound.ib_type = t;
    };
    if (op == OP_DRAW_INDEXED_UP)
    {
        bind_ib(F().vertices.buf, up_idx, up32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(g_cmd, count, 1, 0, 0, 0);
    }
    else if (indexed)
    {
        auto ib = g_buf.find(g_indices);
        if (ib == g_buf.end()) return;
        bind_ib(ib->second->buf, 0, ib->second->kind == 2 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(g_cmd, count, instances, start, base_vertex, 0);
    }
    else vkCmdDraw(g_cmd, count, instances, up ? 0 : start, 0);
    g_bound.valid = true;
    const uint64_t t3 = now_ns();
    g_draw_ns[2] += t3 - t2;
    g_draw_ns[3] += t3 - t0;
    ++g_draw_count;
}

// ---- stretch, fill, present ----------------------------------------------------------------------------------------
void stretch(const uint32_t* w)
{
    auto si = g_tex.find(w[0]), di = g_tex.find(w[7]);
    if (si == g_tex.end() || di == g_tex.end() || !si->second->img || !di->second->img) return;
    Tex* s = si->second.get();
    Tex* d = di->second.get();
    if (s->fi.depth || d->fi.depth) { warn_once("depth StretchRect skipped"); return; }
    if (d->fi.block) return;
    uint32_t sl = w[2], dl = w[9];
    int32_t sw = (int32_t)std::max(1u, s->w >> sl), sh = (int32_t)std::max(1u, s->h >> sl);
    int32_t dw = (int32_t)std::max(1u, d->w >> dl), dh = (int32_t)std::max(1u, d->h >> dl);
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, sl, s->kind == 1 ? w[1] : 0u, 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dl, d->kind == 1 ? w[8] : 0u, 1};
    bool sfull = w[5] == 0xffffffffu || (w[3] == 0 && w[4] == 0 && w[5] == 0 && w[6] == 0);
    bool dfull = w[12] == 0xffffffffu || (w[10] == 0 && w[11] == 0 && w[12] == 0 && w[13] == 0);
    b.srcOffsets[0] = {sfull ? 0 : (int32_t)w[3], sfull ? 0 : (int32_t)w[4], 0};
    b.srcOffsets[1] = {sfull ? sw : std::min(sw, (int32_t)w[5]), sfull ? sh : std::min(sh, (int32_t)w[6]), 1};
    b.dstOffsets[0] = {dfull ? 0 : (int32_t)w[10], dfull ? 0 : (int32_t)w[11], 0};
    b.dstOffsets[1] = {dfull ? dw : std::min(dw, (int32_t)w[12]), dfull ? dh : std::min(dh, (int32_t)w[13]), 1};
    transfer_begin();
    tex_layout(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    tex_layout(d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkImageLayout tsrc = optimal_layouts() ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    const VkImageLayout tdst = optimal_layouts() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    vkCmdBlitImage(g_cmd, s->img, tsrc, d->img, tdst, 1, &b, w[14] == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    transfer_end();
    tex_layout(s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    tex_layout(d, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
}
void color_fill(const uint32_t* w)
{
    auto it = g_tex.find(w[0]);
    if (it == g_tex.end() || !it->second->img || it->second->fi.depth || it->second->fi.block) return;
    Tex* t = it->second.get();
    uint32_t c = w[7];
    VkClearColorValue cv{{((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, (c >> 24) / 255.0f}};
    VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, w[2], 1, t->kind == 1 ? w[1] : 0u, 1};
    transfer_begin();
    tex_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdClearColorImage(g_cmd, t->img, optimal_layouts() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
    transfer_end();
    tex_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
}

void create_swapchain()
{
    vkDeviceWaitIdle(g_dev);
    g_pending_present.valid = false;         // its semaphore is destroyed below: one frame may be lost on a resize
    VkSurfaceCapabilitiesKHR caps;
    VKC(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys, g_surface, &caps));
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &n, fmts.data());
    VkSurfaceFormatKHR f = fmts[0];
    for (auto& x : fmts) if (x.format == VK_FORMAT_B8G8R8A8_UNORM) f = x;
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == UINT32_MAX) ext = {g_win_w.load(), g_win_h.load()};
    ext.width = std::max(caps.minImageExtent.width, std::min(caps.maxImageExtent.width, ext.width));
    ext.height = std::max(caps.minImageExtent.height, std::min(caps.maxImageExtent.height, ext.height));
    VkSwapchainCreateInfoKHR si{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    si.surface = g_surface;
    si.minImageCount = std::max(caps.minImageCount, std::min(3u, caps.maxImageCount ? caps.maxImageCount : 3u));
    si.imageFormat = f.format;
    si.imageColorSpace = f.colorSpace;
    si.imageExtent = ext;
    si.imageArrayLayers = 1;
    si.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    si.preTransform = caps.currentTransform;
    si.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    si.presentMode = getenv("FNV_NO_VSYNC") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    if (si.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR)
    {
        uint32_t pm = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &pm, nullptr);
        std::vector<VkPresentModeKHR> modes(pm);
        vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &pm, modes.data());
        if (std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR) == modes.end()) si.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    }
    si.clipped = VK_TRUE;
    si.oldSwapchain = g_swapchain;
    VkSwapchainKHR sc;
    VKC(vkCreateSwapchainKHR(g_dev, &si, nullptr, &sc));
    for (VkImageView v : g_swap_views) vkDestroyImageView(g_dev, v, nullptr);   // before the images they view
    g_swap_views.clear();
    if (g_swapchain) vkDestroySwapchainKHR(g_dev, g_swapchain, nullptr);
    for (VkSemaphore s : g_swap_done) vkDestroySemaphore(g_dev, s, nullptr);
    g_swapchain = sc;
    g_swap_format = f.format;
    g_swap_extent = ext;
    vkGetSwapchainImagesKHR(g_dev, sc, &n, nullptr);
    g_swap_images.resize(n);
    vkGetSwapchainImagesKHR(g_dev, sc, &n, g_swap_images.data());
    g_swap_done.resize(n);
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto& s : g_swap_done) VKC(vkCreateSemaphore(g_dev, &sci, nullptr, &s));
    g_swap_views.assign(n, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < n; ++i)
    {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = g_swap_images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = f.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VKC(vkCreateImageView(g_dev, &vi, nullptr, &g_swap_views[i]));
    }
    rlog("[vk] swapchain %ux%u, %u images, %s\n", ext.width, ext.height, n,
         si.presentMode == VK_PRESENT_MODE_FIFO_KHR ? "vsync" : "no vsync");
}

void image_barrier(VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                   VkPipelineStageFlags ss_, VkPipelineStageFlags ds_)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src; b.dstAccessMask = dst; b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(g_cmd, ss_, ds_, 0, 0, nullptr, 0, nullptr, 1, &b);
}

D3dRing* g_ring;

// FNV_SNAP=300,1200 writes the back buffer of those frames to FNV_SNAP_DIR (default .)/frame_NNNN.png (debugging)
void write_png(const char* path, const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t pitch)
{
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    for (uint32_t y = 0; y < h; ++y)
    {
        raw.push_back(0);
        for (uint32_t x = 0; x < w; ++x)
        {
            const uint8_t* s = bgra + (size_t)y * pitch + x * 4;
            raw.push_back(s[2]); raw.push_back(s[1]); raw.push_back(s[0]);
        }
    }
    uLongf zn = compressBound((uLong)raw.size());
    std::vector<uint8_t> z(zn);
    compress2(z.data(), &zn, raw.data(), (uLong)raw.size(), 6);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    auto be = [](uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; };
    auto chunk = [&](const char* type, const uint8_t* d, uint32_t n) {
        uint8_t hdr[8];
        be(hdr, n); memcpy(hdr + 4, type, 4);
        fwrite(hdr, 1, 8, f);
        if (n) fwrite(d, 1, n, f);
        uLong crc = crc32(0, (const Bytef*)type, 4);
        if (n) crc = crc32(crc, d, n);
        uint8_t c[4]; be(c, (uint32_t)crc);
        fwrite(c, 1, 4, f);
    };
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ih[13]; be(ih, w); be(ih + 4, h); ih[8] = 8; ih[9] = 2; ih[10] = ih[11] = ih[12] = 0;
    chunk("IHDR", ih, 13);
    chunk("IDAT", z.data(), (uint32_t)zn);
    chunk("IEND", nullptr, 0);
    fclose(f);
}
std::mutex g_snap_extra_mx;
std::vector<uint64_t> g_snap_extra;               // added at run time by rvk_snap_pair (the menu's A/B tool)
bool want_snap(uint64_t frame)
{
    static std::vector<uint64_t> frames = [] {
        std::vector<uint64_t> v;
        if (const char* s = getenv("FNV_SNAP"))
            for (const char* p = s; *p;) { v.push_back(strtoull(p, (char**)&p, 10)); if (*p == ',') ++p; else break; }
        return v;
    }();
    if (std::find(frames.begin(), frames.end(), frame) != frames.end()) return true;
    std::lock_guard<std::mutex> lk(g_snap_extra_mx);
    return std::find(g_snap_extra.begin(), g_snap_extra.end(), frame) != g_snap_extra.end();
}
bool movie_snap(const char* path);
void snap_to(const char* path)
{
    if (movie_snap(path)) return;                // a movie is showing: it is what is on screen
    auto bb = g_tex.find(1);
    if (bb == g_tex.end() || !bb->second->img) return;
    Tex* t = bb->second.get();
    uint32_t pitch = t->w * 4, bytes = pitch * t->h;
    flush_wait();
    uint32_t off = arena_put(&Frame::staging, &Frame::stg_used, kStagingArena, nullptr, bytes, 16);
    VkBufferImageCopy c{};
    c.bufferOffset = off;
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {t->w, t->h, 1};
    transfer_begin();
    tex_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(g_cmd, t->img, optimal_layouts() ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL, F().staging.buf, 1, &c);
    transfer_end();
    tex_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    std::vector<uint8_t> copy;
    flush_wait();                               // resets the arena, but the bytes are still there until reused
    copy.assign(F().staging.map + off, F().staging.map + off + bytes);
    write_png(path, copy.data(), t->w, t->h, pitch);
    rlog("[vk] wrote %s\n", path);
}
void snap(uint64_t frame)
{
    char path[512];
    snprintf(path, sizeof path, "%s/frame_%04llu.png", getenv("FNV_SNAP_DIR") ? getenv("FNV_SNAP_DIR") : ".", (unsigned long long)frame);
    snap_to(path);
}

// ---- movies: frames from pal_bink.cpp drawn over the game's picture at present ----------------------------------------
// The game draws its movie tiles with fixed-function Direct3D, which this renderer does not do; the decoder hands its
// frames here instead (rvk_movie_frame) and they are scaled over the back buffer, letterboxed, until the movie closes.
std::mutex g_movie_mx;
std::vector<uint8_t> g_movie_px;              // the newest frame, B G R x
uint32_t g_movie_w, g_movie_h;
uint64_t g_movie_seq, g_movie_shown;
bool g_movie_on;
VkImage g_movie_img = VK_NULL_HANDLE;
GpuMem g_movie_mem;
uint32_t g_movie_img_w, g_movie_img_h;

bool movie_snap(const char* path)
{
    std::lock_guard<std::mutex> lk(g_movie_mx);
    if (!g_movie_on || !g_movie_w) return false;
    write_png(path, g_movie_px.data(), g_movie_w, g_movie_h, g_movie_w * 4);
    rlog("[vk] wrote %s (movie frame)\n", path);
    return true;
}

void movie_blit(VkImage sw)
{
    std::lock_guard<std::mutex> lk(g_movie_mx);
    if (!g_movie_on || !g_movie_w) return;
    if (!g_movie_img || g_movie_img_w != g_movie_w || g_movie_img_h != g_movie_h)
    {
        if (g_movie_img) { Deferred d; d.img = g_movie_img; d.mem = g_movie_mem; F().dead.push_back(d); g_movie_img = VK_NULL_HANDLE; }
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_B8G8R8A8_UNORM;
        ii.extent = {g_movie_w, g_movie_h, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (vkCreateImage(g_dev, &ii, nullptr, &g_movie_img) != VK_SUCCESS) { g_movie_img = VK_NULL_HANDLE; return; }
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g_dev, g_movie_img, &mr);
        if (!gpu_alloc(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, &g_movie_mem))
        { vkDestroyImage(g_dev, g_movie_img, nullptr); g_movie_img = VK_NULL_HANDLE; return; }
        VKC(vkBindImageMemory(g_dev, g_movie_img, g_movie_mem.mem, g_movie_mem.off));
        to_general(g_movie_img, VK_IMAGE_ASPECT_COLOR_BIT);
        g_movie_img_w = g_movie_w;
        g_movie_img_h = g_movie_h;
        g_movie_shown = 0;
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    if (g_movie_shown != g_movie_seq)
    {
        uint32_t off = arena_put(&Frame::staging, &Frame::stg_used, kStagingArena, g_movie_px.data(),
                                 (uint32_t)g_movie_px.size(), 16);
        if (off != UINT32_MAX)
        {
            VkBufferImageCopy c{};
            c.bufferOffset = off;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {g_movie_w, g_movie_h, 1};
            vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            vkCmdCopyBufferToImage(g_cmd, F().staging.buf, g_movie_img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            g_movie_shown = g_movie_seq;
        }
    }
    float sa = (float)g_movie_w / g_movie_h, da = (float)g_swap_extent.width / g_swap_extent.height;
    int32_t ow = (int32_t)g_swap_extent.width, oh = (int32_t)g_swap_extent.height, ox = 0, oy = 0;
    if (da > sa) { ow = (int32_t)(oh * sa); ox = ((int32_t)g_swap_extent.width - ow) / 2; }
    else { oh = (int32_t)(ow / sa); oy = ((int32_t)g_swap_extent.height - oh) / 2; }
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {(int32_t)g_movie_w, (int32_t)g_movie_h, 1};
    b.dstOffsets[0] = {ox, oy, 0};
    b.dstOffsets[1] = {ox + ow, oy + oh, 1};
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    vkCmdBlitImage(g_cmd, g_movie_img, VK_IMAGE_LAYOUT_GENERAL, sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
}

// ---- the fps counter: "NN FPS" in a 3x5 pixel font, white on black, scaled up into the top-left corner -------------
std::atomic<bool> g_hud_on{false};
VkImage g_hud_img = VK_NULL_HANDLE;
GpuMem g_hud_mem;
const uint32_t kHudW = 40, kHudH = 9, kHudScale = 4;
uint32_t g_hud_fps_shown = UINT32_MAX;
uint32_t g_hud_fps = 0;
std::chrono::steady_clock::time_point g_hud_t0 = std::chrono::steady_clock::now();
uint32_t g_hud_frames = 0;
const uint16_t* glyph(char c)
{
    // rows top to bottom, 3 bits each (bit 2 = left column)
    static const uint16_t digits[10][5] = {{7, 5, 5, 5, 7}, {2, 6, 2, 2, 7}, {7, 1, 7, 4, 7}, {7, 1, 7, 1, 7}, {5, 5, 7, 1, 1},
                                           {7, 4, 7, 1, 7}, {7, 4, 7, 5, 7}, {7, 1, 1, 1, 1}, {7, 5, 7, 5, 7}, {7, 5, 7, 1, 7}};
    static const uint16_t F[5] = {7, 4, 6, 4, 4}, P[5] = {6, 5, 6, 4, 4}, S[5] = {7, 4, 7, 1, 7}, sp[5] = {0, 0, 0, 0, 0};
    if (c >= '0' && c <= '9') return digits[c - '0'];
    return c == 'F' ? F : c == 'P' ? P : c == 'S' ? S : sp;
}
bool g_overlay_panel = false;     // the stats panel owns the top-left corner this frame
void hud_blit(VkImage sw)
{
    if (!g_hud_on || g_overlay_panel) return;
    ++g_hud_frames;
    const double span = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_hud_t0).count();
    if (span >= 0.5)
    {
        g_hud_fps = (uint32_t)(g_hud_frames / span + 0.5);
        g_hud_frames = 0;
        g_hud_t0 = std::chrono::steady_clock::now();
    }
    if (!g_hud_img)
    {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_B8G8R8A8_UNORM;
        ii.extent = {kHudW, kHudH, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (vkCreateImage(g_dev, &ii, nullptr, &g_hud_img) != VK_SUCCESS) { g_hud_img = VK_NULL_HANDLE; g_hud_on = false; return; }
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g_dev, g_hud_img, &mr);
        if (!gpu_alloc(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, &g_hud_mem))
        { vkDestroyImage(g_dev, g_hud_img, nullptr); g_hud_img = VK_NULL_HANDLE; g_hud_on = false; return; }
        VKC(vkBindImageMemory(g_dev, g_hud_img, g_hud_mem.mem, g_hud_mem.off));
        to_general(g_hud_img, VK_IMAGE_ASPECT_COLOR_BIT);
        g_hud_fps_shown = UINT32_MAX;
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    if (g_hud_fps_shown != g_hud_fps)
    {
        uint32_t px[kHudW * kHudH];
        for (uint32_t& v : px) v = 0xff000000u;                  // opaque black
        char text[16];
        snprintf(text, sizeof text, "%u FPS", g_hud_fps > 999 ? 999 : g_hud_fps);
        uint32_t x = 2;
        for (const char* c = text; *c && x + 3 <= kHudW; ++c, x += 4)
        {
            const uint16_t* g = glyph(*c);
            for (uint32_t row = 0; row < 5; ++row)
                for (uint32_t col = 0; col < 3; ++col)
                    if (g[row] & (4u >> col)) px[(2 + row) * kHudW + x + col] = 0xffffffffu;
        }
        uint32_t off = arena_put(&Frame::staging, &Frame::stg_used, kStagingArena, px, sizeof px, 16);
        if (off != UINT32_MAX)
        {
            VkBufferImageCopy c{};
            c.bufferOffset = off;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {kHudW, kHudH, 1};
            vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            vkCmdCopyBufferToImage(g_cmd, F().staging.buf, g_hud_img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            g_hud_fps_shown = g_hud_fps;
        }
    }
    const int32_t scale = (int32_t)(kHudScale * g_swap_extent.height / 1080 > 0 ? kHudScale * g_swap_extent.height / 1080 : 1);
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {(int32_t)kHudW, (int32_t)kHudH, 1};
    b.dstOffsets[0] = {16, 16, 0};
    b.dstOffsets[1] = {16 + (int32_t)kHudW * scale, 16 + (int32_t)kHudH * scale, 1};
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    vkCmdBlitImage(g_cmd, g_hud_img, VK_IMAGE_LAYOUT_GENERAL, sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
}
void hud_set(bool on) { g_hud_on = on; }

// ---- the in-game menu (megaton_ui.cpp): an opaque 960x540 screen drawn over the game's picture ----------------------
std::mutex g_snap_mx;
std::string g_snap_path;
// Two overlay surfaces (the full-screen menu and the small stats panel): switching between them must not destroy an
// image the GPU may still be reading, so each has its own image and an old one is retired through the deferred queue.
// ---- anti-aliasing ---------------------------------------------------------------------------------------------
// The game asks Direct3D 9 for no multisampling (its own settings have no AA), so every edge in the picture is hard.
// MSAA would mean making every one of the game's render targets multisampled and resolving them, which is both a rewrite
// of the attachment path and a large bandwidth cost on this GPU. FXAA is one fullscreen pass on the finished picture:
// it finds the pixels whose neighbourhood covers a luminance range and averages along the edge, which removes the
// stair-stepping on fences, wires, grass and Megaton's corrugated walls at ~9 texture fetches a pixel.
std::atomic<int> g_aa_mode{1};                    // 0 off, 1 FXAA, 2 FXAA + a light unsharp mask
VkDescriptorSetLayout g_aa_dsl = VK_NULL_HANDLE;
VkPipelineLayout g_aa_pl = VK_NULL_HANDLE;
VkPipeline g_aa_pipe = VK_NULL_HANDLE;
VkFormat g_aa_fmt = VK_FORMAT_UNDEFINED;
VkSampler g_aa_smp = VK_NULL_HANDLE;

void aa_release()
{
    if (g_aa_pipe) { vkDestroyPipeline(g_dev, g_aa_pipe, nullptr); g_aa_pipe = VK_NULL_HANDLE; }
    if (g_aa_pl) { vkDestroyPipelineLayout(g_dev, g_aa_pl, nullptr); g_aa_pl = VK_NULL_HANDLE; }
    if (g_aa_dsl) { vkDestroyDescriptorSetLayout(g_dev, g_aa_dsl, nullptr); g_aa_dsl = VK_NULL_HANDLE; }
    g_aa_fmt = VK_FORMAT_UNDEFINED;
}

bool aa_ready()
{
    if (g_aa_pipe && g_aa_fmt == g_swap_format) return true;
    if (g_aa_pipe) aa_release();
    if (!g_aa_smp)
    {
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = 0.0f;
        if (vkCreateSampler(g_dev, &si, nullptr, &g_aa_smp) != VK_SUCCESS) return false;
    }
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    dl.bindingCount = 1;
    dl.pBindings = &b;
    if (vkCreateDescriptorSetLayout(g_dev, &dl, nullptr, &g_aa_dsl) != VK_SUCCESS) return false;
    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.size = 16;
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &g_aa_dsl;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g_dev, &pl, nullptr, &g_aa_pl) != VK_SUCCESS) return false;
    auto module = [](const uint32_t* code, uint32_t words) {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = (size_t)words * 4;
        ci.pCode = code;
        VkShaderModule m = VK_NULL_HANDLE;
        return vkCreateShaderModule(g_dev, &ci, nullptr, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
    };
    VkShaderModule vm = module(kFxaaVert, (uint32_t)(sizeof kFxaaVert / sizeof kFxaaVert[0]));
    VkShaderModule fm = module(kFxaaFrag, (uint32_t)(sizeof kFxaaFrag / sizeof kFxaaFrag[0]));
    if (!vm || !fm)
    {
        if (vm) vkDestroyShaderModule(g_dev, vm, nullptr);
        if (fm) vkDestroyShaderModule(g_dev, fm, nullptr);
        return false;
    }
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vm; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fm; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rz{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rz.polygonMode = VK_POLYGON_MODE_FILL;
    rz.cullMode = VK_CULL_MODE_NONE;
    rz.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &g_swap_format;
    VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pi.pNext = &ri;
    pi.stageCount = 2;
    pi.pStages = st;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rz;
    pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dy;
    pi.layout = g_aa_pl;
    const VkResult r = vkCreateGraphicsPipelines(g_dev, g_pcache, 1, &pi, nullptr, &g_aa_pipe);
    vkDestroyShaderModule(g_dev, vm, nullptr);
    vkDestroyShaderModule(g_dev, fm, nullptr);
    if (r != VK_SUCCESS) { aa_release(); rlog("[vk] antialiasing: the pass could not be created\n"); return false; }
    g_aa_fmt = g_swap_format;
    rlog("[vk] antialiasing: FXAA pass ready (%s)\n", g_aa_mode.load() >= 2 ? "with sharpening" : "plain");
    return true;
}

// Draws `t` into the swapchain through the filter, letterboxed to the rect the caller computed. Leaves the swapchain in
// TRANSFER_DST_OPTIMAL, where the movie, menu and stats blits expect it.
bool aa_draw(VkImage sw, uint32_t idx, Tex* t, VkImageLayout src_layout, int32_t ox, int32_t oy, int32_t ow, int32_t oh,
             int mode)
{
    if (!aa_ready()) { warn_once("antialiasing: the pass is not available, plain blit"); return false; }
    if (idx >= g_swap_views.size() || !g_swap_views[idx]) { warn_once("antialiasing: no view for this swapchain image"); return false; }
    image_barrier(sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = g_swap_views[idx];
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;                   // the letterbox bars
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, g_swap_extent};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(g_cmd, &ri);
    vkCmdBindPipeline(g_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_aa_pipe);
    VkViewport v{};
    v.x = (float)ox; v.y = (float)oy; v.width = (float)ow; v.height = (float)oh; v.minDepth = 0.0f; v.maxDepth = 1.0f;
    vkCmdSetViewportWithCount(g_cmd, 1, &v);
    VkRect2D sc{};
    sc.offset = {ox, oy};
    sc.extent = {(uint32_t)ow, (uint32_t)oh};
    vkCmdSetScissorWithCount(g_cmd, 1, &sc);
    VkDescriptorImageInfo ii{g_aa_smp, t->sample, src_layout};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    p_vkCmdPushDescriptorSetKHR(g_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_aa_pl, 0, 1, &w);
    struct PC { float rcp[2]; float sharpen; float pad; };
    const PC pc{{1.0f / (float)(t->w ? t->w : 1), 1.0f / (float)(t->h ? t->h : 1)}, mode >= 2 ? 0.25f : 0.0f, 0.0f};
    vkCmdPushConstants(g_cmd, g_aa_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    vkCmdDraw(g_cmd, 3, 1, 0, 0);
    vkCmdEndRendering(g_cmd);
    {
        static std::atomic<int> once{0};
        if (once.fetch_add(1) == 0)
            rlog("[vk] antialiasing: filtering %ux%u into %dx%d\n", t->w, t->h, ow, oh);
    }
    image_barrier(sw, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    return true;
}

struct Overlay { VkImage img = VK_NULL_HANDLE; GpuMem mem; uint32_t w = 0, h = 0; uint64_t ver = 0; };
Overlay g_ov[2];
std::atomic<int> g_fps_limit{0};
double g_menu_t0 = perf_now();
uint32_t g_menu_frames = 0, g_menu_fps = 0;

// Writes the pipeline cache back to the card. Called when the game is closing and, while it runs, whenever a few new
// pipelines appeared and a couple of minutes went by, so a crash or a HOME press does not throw the work away.
void pcache_save()
{
    if (!g_dev || !g_pcache || g_pcache_path.empty()) return;
    size_t n = 0;
    if (vkGetPipelineCacheData(g_dev, g_pcache, &n, nullptr) != VK_SUCCESS || n < 32) return;
    std::vector<char> blob(n);
    if (vkGetPipelineCacheData(g_dev, g_pcache, &n, blob.data()) != VK_SUCCESS) return;
    const std::string tmp = g_pcache_path + ".tmp";
    bool ok = false;
    if (FILE* f = fopen(tmp.c_str(), "wb"))
    {
        ok = fwrite(blob.data(), 1, n, f) == n;
        fclose(f);
    }
    if (!ok)                                                   // the card can refuse a rewrite of an open file
    {
        remove(g_pcache_path.c_str());
        if (FILE* f = fopen(g_pcache_path.c_str(), "wb"))
        {
            ok = fwrite(blob.data(), 1, n, f) == n;
            fclose(f);
        }
    }
    else
    {
        remove(g_pcache_path.c_str());
        rename(tmp.c_str(), g_pcache_path.c_str());
    }
    g_pcache_kb = (uint32_t)(n / 1024);
    g_pcache_saved_at = perf_now();
    rlog("[vk] pipeline cache saved: %zu KB, %u pipelines\n", n / 1024, (uint32_t)g_pipe_total.load());
}

void menu_blit(VkImage sw)
{
    ++g_menu_frames;
    static uint64_t draws_mark = 0;
    const double now = perf_now();
    if (now - g_menu_t0 >= 1.0)
    {
        g_menu_fps = (uint32_t)(g_menu_frames / (now - g_menu_t0) + 0.5);
        g_menu_frames = 0;
        g_menu_t0 = now;
    }
    MegatonStats st;
    st.fps = (double)g_menu_fps;
    st.frame_ms = g_menu_fps ? 1000.0 / (double)g_menu_fps : 0.0;
    // the session's numbers: worst frame, average fps and 1% low, all since the first frame (g_sess)
    st.worst_ms = g_sess.worst_ms;
    st.avg_fps = g_sess.frames && now > g_sess.t_first ? (double)g_sess.frames / (now - g_sess.t_first) : 0.0;
    PerfFrameStats sfs;
    perf_frame_stats(g_sess.hist, g_sess.frames, now > g_sess.t_first ? now - g_sess.t_first : 0.0, &sfs);
    st.low_1pct = sfs.p99_ms > 0 ? 1000.0 / sfs.p99_ms : 0.0;
    static uint16_t spark[64];
    const uint32_t sn = g_sess.spark_n;
    for (uint32_t i = 0; i < sn; ++i) spark[i] = g_sess.spark[(g_sess.spark_head + 64 - sn + i) % 64];
    st.spark = spark;
    st.spark_n = (int)sn;
    st.spark_max_ms = g_sess.spark_max;
    st.gpu_ms = g_perf.gpu_frames ? 1e3 * g_perf.gpu_busy / g_perf.gpu_frames : 0.0;
    st.draws = (uint32_t)(g_stats.draws - draws_mark);
    draws_mark = g_stats.draws;
    st.width = g_swap_extent.width;
    st.height = g_swap_extent.height;
    fnv_host_guest_heap(&st.heap_free_mb, &st.heap_total_mb);
    st.proc_free_mb = fnv_host_free_mb();
    st.preset = getenv("FNV_GRAPHICS");
    st.shaders_total = g_pipe_total;
    st.shaders_compiled = g_pipe_compiled;
    st.cache_kb = g_pcache_kb;
    st.compiling = perf_now() - g_last_compile.load() < 1.0;
    st.first_run = getenv("FNV_FIRST_RUN") != nullptr;
    st.cpu_mhz = fnv_host_cpu_mhz;
    st.gpu_mhz = fnv_host_gpu_mhz;
    st.emc_mhz = fnv_host_emc_mhz;
    megaton_tick(st);
    g_overlay_panel = false;
    uint32_t w = 0, h = 0;
    uint64_t ver = 0;
    bool full = true;
    const uint8_t* px = megaton_frame(&w, &h, &ver, &full);
    if (!px) return;
    g_overlay_panel = !full;
    Overlay& ov = g_ov[full ? 0 : 1];
    if (!ov.img || ov.w != w || ov.h != h)
    {
        if (ov.img)
        {
            Deferred d; d.img = ov.img; d.mem = ov.mem;
            F().dead.push_back(d);
            ov.img = VK_NULL_HANDLE;
        }
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_B8G8R8A8_UNORM;
        ii.extent = {w, h, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (vkCreateImage(g_dev, &ii, nullptr, &ov.img) != VK_SUCCESS) { ov.img = VK_NULL_HANDLE; return; }
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g_dev, ov.img, &mr);
        if (!gpu_alloc(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, &ov.mem))
        {
            vkDestroyImage(g_dev, ov.img, nullptr);
            ov.img = VK_NULL_HANDLE;
            return;
        }
        VKC(vkBindImageMemory(g_dev, ov.img, ov.mem.mem, ov.mem.off));
        to_general(ov.img, VK_IMAGE_ASPECT_COLOR_BIT);
        ov.w = w;
        ov.h = h;
        ov.ver = 0;
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    if (ver != ov.ver)
    {
        const uint32_t bytes = w * h * 4;
        const uint32_t off = arena_put(&Frame::staging, &Frame::stg_used, kStagingArena, px, bytes, 16);
        if (off == UINT32_MAX) return;
        VkBufferImageCopy c{};
        c.bufferOffset = off;
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {w, h, 1};
        vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        vkCmdCopyBufferToImage(g_cmd, F().staging.buf, ov.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        ov.ver = ver;
    }
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {(int32_t)w, (int32_t)h, 1};
    b.dstOffsets[0] = {8, 8, 0};
    b.dstOffsets[1] = full ? VkOffset3D{(int32_t)g_swap_extent.width, (int32_t)g_swap_extent.height, 1}
                           : VkOffset3D{8 + (int32_t)w, 8 + (int32_t)h, 1};
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    vkCmdBlitImage(g_cmd, ov.img, VK_IMAGE_LAYOUT_GENERAL, sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
}

void screenshot_request(const char* path)
{
    std::lock_guard<std::mutex> lk(g_snap_mx);
    g_snap_path = path ? path : "";
}

// command-stream cost counters (defined with exec(), reported below)
extern uint64_t g_op_ticks[64];
extern uint32_t g_op_calls[64];
const char* op_name(uint32_t op);
double op_ns(uint64_t ticks);

// How long vkQueuePresentKHR takes, averaged: with FIFO it blocks until the display shows the image,
// so the display is already pacing the frames.
double g_present_avg = 0;

void present_image(VkSemaphore sem, uint32_t image)
{
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &sem;
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_swapchain;
    pi.pImageIndices = &image;
    const double tp0 = perf_now();
    VkResult pr = vkQueuePresentKHR(g_queue, &pi);
    g_present_avg = g_present_avg > 0 ? g_present_avg * 0.9 + (perf_now() - tp0) * 0.1 : perf_now() - tp0;
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) g_swap_dirty = true;
    else if (pr != VK_SUCCESS) report_gpu_lost("vkQueuePresentKHR", pr);
}

void present()
{
    // Frame-time histogram for the perf log: max frame and how many ran past 40 / 60 ms in this 5 s window.
    {
        const double tp = perf_now();
        if (g_perf.last_frame > 0)
        {
            const double dt = tp - g_perf.last_frame;
            if (dt > g_perf.max_frame) g_perf.max_frame = dt;
            if (dt > 0.040) ++g_perf.slow40;
            if (dt > 0.060) ++g_perf.slow60;
            const double ms = dt * 1000.0;
            int b = (int)ms;
            if (b < 0) b = 0;
            if (b >= kPerfHistBuckets) b = kPerfHistBuckets - 1;
            ++g_perf.hist[b];
            // the session's own totals (the stats overlay): never reset, except by a load
            ++g_sess.frames;
            g_sess.ms_sum += ms;
            if (!g_sess.t_first) g_sess.t_first = tp;
            // A frame over a second is a load (the black screen of a door or a cell change), which every Bethesda
            // game has: it is not a stutter, so it neither enters the histogram nor leaves the worst at that value.
            // The worst restarts after it, and the graph gets a fresh slice.
            const bool load = ms > 1000.0;
            if (load)
            {
                g_sess.worst_ms = 0;
                g_sess.slice_t = tp;
                g_sess.slice_worst = 0;
            }
            else
            {
                if (ms > g_sess.worst_ms) g_sess.worst_ms = ms;
                ++g_sess.hist[b];
                if (!g_sess.slice_t) g_sess.slice_t = tp;
                if (ms > g_sess.slice_worst) g_sess.slice_worst = ms;
            }
            if (tp - g_sess.slice_t >= 0.5)
            {
                g_sess.spark[g_sess.spark_head] = (uint16_t)(g_sess.slice_worst > 65535.0 ? 65535.0 : g_sess.slice_worst);
                g_sess.spark_head = (g_sess.spark_head + 1) % 64;
                if (g_sess.spark_n < 64) ++g_sess.spark_n;
                g_sess.slice_t = tp;
                g_sess.slice_worst = 0;
                uint32_t mx = 0;
                for (uint32_t i = 0; i < g_sess.spark_n; ++i) mx = std::max<uint32_t>(mx, g_sess.spark[i]);
                g_sess.spark_max = mx;
            }
        }
        g_perf.last_frame = tp;
    }
    // frame limiter (megaton.ini fps_limit): the game runs ahead otherwise, and a steady 30 is smoother than 25-45
    // The frame limit: an absolute deadline that advances by exactly one frame each time. The wait is done in short
    // (<= 1 ms) sleeps plus a spin for the last ~1.5 ms: a single long usleep on the Switch can wake up well past
    // its deadline, and with vsync that late wakeup costs a whole extra refresh (33 ms -> 50 ms, 30 fps -> 20 fps).
    const int lim = g_fps_limit.load(std::memory_order_relaxed);
    if (lim > 0)
    {
        static double deadline = 0;
        static int last_lim = 0;
        const double frame = 1.0 / lim;
        double t = perf_now();
        if (lim != last_lim) { last_lim = lim; deadline = 0; }
        if (deadline == 0) deadline = t;
        deadline += frame;
        // A limit is a ceiling, never a floor: when the frame already took longer than the interval there is
        // nothing to wait for. (Waiting anyway added a whole interval to every slow frame - 40 ms became 73 -
        // and the renderer could no longer run ahead of the GPU: 25 fps free, 14 with the limit on.)
        if (deadline < t) deadline = t;
        for (;;)
        {
            t = perf_now();
            const double left = deadline - t;
            if (left <= 0) break;
            if (left > 0.002)
            {
                const double sl = left - 0.0015 < 0.001 ? left - 0.0015 : 0.001;
                if (sl > 0.0002) usleep((useconds_t)(sl * 1e6));
                else std::this_thread::yield();
            }
            else
            {
                while (perf_now() < deadline) { /* spin the last millisecond: the present then lands on the right vblank */ }
                break;
            }
        }
    }
    if (want_snap(g_present_count + 1)) snap(g_present_count + 1);
    {
        std::string p;
        {
            std::lock_guard<std::mutex> lk(g_snap_mx);
            p.swap(g_snap_path);
        }
        if (!p.empty()) snap_to(p.c_str());     // the menu's screenshot
    }
    end_rendering();
    barrier();
    if (g_swap_dirty.exchange(false)) create_swapchain();
    uint32_t idx = 0;
    const double ta = perf_now();
    VkResult ar = vkAcquireNextImageKHR(g_dev, g_swapchain, UINT64_MAX, F().acquired, VK_NULL_HANDLE, &idx);
    g_perf.acquire += perf_now() - ta;
    bool have = ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR;
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) g_swap_dirty = true;
    else if (!have) report_gpu_lost("vkAcquireNextImageKHR", ar);   // device lost etc.: say so before the driver kills us
    if (have)
    {
        VkImage sw = g_swap_images[idx];
        image_barrier(sw, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        auto bb = g_tex.find(1);
        if (bb != g_tex.end() && bb->second->img)
        {
            Tex* t = bb->second.get();
            // keep the game's aspect ratio inside the window
            float sa = (float)t->w / t->h, da = (float)g_swap_extent.width / g_swap_extent.height;
            int32_t ow = (int32_t)g_swap_extent.width, oh = (int32_t)g_swap_extent.height, ox = 0, oy = 0;
            if (da > sa) { ow = (int32_t)(oh * sa); ox = ((int32_t)g_swap_extent.width - ow) / 2; }
            else { oh = (int32_t)(ow / sa); oy = ((int32_t)g_swap_extent.height - oh) / 2; }
            // the picture, through the antialiasing pass when it is on, otherwise a plain scaled blit
            bool filtered = false;
            const int aa = g_aa_mode.load(std::memory_order_relaxed);
            if (aa > 0 && t->sample)
            {
                VkImageLayout sl = VK_IMAGE_LAYOUT_GENERAL;
                if (optimal_layouts())
                {
                    tex_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                               VK_ACCESS_SHADER_READ_BIT);
                    sl = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                }
                filtered = aa_draw(sw, idx, t, sl, ox, oy, ow, oh, aa);
            }
            if (!filtered)
            {
                VkClearColorValue black{};
                VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(g_cmd, sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &r);
                VkImageBlit b{};
                b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                b.srcOffsets[1] = {(int32_t)t->w, (int32_t)t->h, 1};
                b.dstOffsets[0] = {ox, oy, 0};
                b.dstOffsets[1] = {ox + ow, oy + oh, 1};
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
                vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
                tex_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                vkCmdBlitImage(g_cmd, t->img, optimal_layouts() ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
                               sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
            }
        }
        movie_blit(sw);
        menu_blit(sw);
        hud_blit(sw);
        image_barrier(sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
    stamp_end();
    VKC(vkEndCommandBuffer(g_cmd));
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = have ? 1 : 0;
    si.pWaitSemaphores = &F().acquired;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cmd;
    si.signalSemaphoreCount = have ? 1 : 0;
    si.pSignalSemaphores = have ? &g_swap_done[idx] : nullptr;
    VKC(vkResetFences(g_dev, 1, &F().fence));
    VKC(vkQueueSubmit(g_queue, 1, &si, F().fence));
    if (have)
    {
        if (g_present_delay.load(std::memory_order_relaxed))
        {
            if (g_pending_present.valid) present_image(g_pending_present.sem, g_pending_present.idx);
            g_pending_present = {g_swap_done[idx], idx, true};
        }
        else
        {
            if (g_pending_present.valid) { present_image(g_pending_present.sem, g_pending_present.idx); g_pending_present.valid = false; }
            present_image(g_swap_done[idx], idx);
        }
    }
    __atomic_add_fetch(&g_ring->frames_done, 1, __ATOMIC_RELEASE);
    pal_frame_done_notify();
    uint64_t n = ++g_present_count;
    if (n == 1) rlog("[vk] first frame presented at %.1f s\n", perf_now() - g_t_init);
    if (n % 600 == 0 || n == 1)
        rlog("[vk] frame %llu: %llu draws (%llu skipped), %llu passes, %llu copies; %llu pipelines, %llu shaders, %llu variants; "
             "%zu cached, %llu evicted; arenas max %u/%u/%u KB, flushes %u/%u/%u\n",
             (unsigned long long)n, (unsigned long long)g_stats.draws, (unsigned long long)g_stats.skipped,
             (unsigned long long)g_stats.passes, (unsigned long long)g_stats.copies, (unsigned long long)g_stats.pipelines,
             (unsigned long long)g_stats.shaders, (unsigned long long)g_stats.variants, g_pipes_fast.size(),
             (unsigned long long)g_pipe_evicted, g_arena_max[0] >> 10, g_arena_max[1] >> 10, g_arena_max[2] >> 10,
             g_arena_flush[0], g_arena_flush[1], g_arena_flush[2]);
    if (n % 600 == 0)
    {
        for (int i = 0; i < 3; ++i) { g_arena_max[i] = 0; g_arena_flush[i] = 0; }
        if (g_draw_count)
            rlog("[vk] draw cost: %u draws, avg us: setup %llu, descriptors %llu, geometry %llu, total %llu\n",
                 g_draw_count, (unsigned long long)(g_draw_ns[0] / g_draw_count / 1000),
                 (unsigned long long)(g_draw_ns[1] / g_draw_count / 1000),
                 (unsigned long long)(g_draw_ns[2] / g_draw_count / 1000),
                 (unsigned long long)(g_draw_ns[3] / g_draw_count / 1000));
        for (int i = 0; i < 4; ++i) g_draw_ns[i] = 0;
        g_draw_count = 0;
        // per-opcode CPU time: the part of the renderer that draw() does not cover
        {
            struct OpRow { uint64_t ticks; uint32_t calls; int op; };
            OpRow ops[33];
            for (int i = 0; i < 33; ++i) ops[i] = {g_op_ticks[i], g_op_calls[i], i};
            std::sort(ops, ops + 33, [](const OpRow& a, const OpRow& b) { return a.ticks > b.ticks; });
            std::string line = "[vk] op cost:";
            for (int i = 0; i < 8 && ops[i].ticks; ++i)
            {
                char part[64];
                snprintf(part, sizeof part, " %s %.0fms/%u", op_name(ops[i].op), op_ns(ops[i].ticks) / 1e6, ops[i].calls);
                line += part;
            }
            rlog("%s\n", line.c_str());
            for (int i = 0; i < 33; ++i) { g_op_ticks[i] = 0; g_op_calls[i] = 0; }
        }
    }
    if (n % 600 == 0 || n == 1)
    {
        VkDeviceSize total = 0;
        for (const MemBlock& b : g_blocks) total += b.size;
        rlog("[vk] memory: %zu blocks, %llu MB of device memory, %u dedicated allocations\n", g_blocks.size(),
             (unsigned long long)(total >> 20), g_dedicated_count);
    }
    g_fi = (g_fi + 1) % kFrames;
    const double tf = perf_now();
    VKC(vkWaitForFences(g_dev, 1, &F().fence, VK_TRUE, UINT64_MAX));
    g_perf.gpu += perf_now() - tf;
    stamp_read(F(), g_fi);
    ++g_perf.frames;
    if (g_perf.frames == 1) g_perf.t0 = std::chrono::steady_clock::now();   // the first interval starts at the first frame
    {
        const double span = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_perf.t0).count();
        // perf_log=2 asks for 1 s intervals; the human [perf] line keeps its 5 s cadence
        const double every = perf_log_level() >= 2 ? 1.0 : 5.0;
        if (span >= every)
        {
            uint64_t main_idle[2];
            pal_main_thread_idle(main_idle);
            static uint64_t present_wait_last;          // the game thread's wait in Present (microseconds, cumulative)
            const uint64_t present_wait = fnv_present_stats()[2];
            const double present_share = (double)(present_wait - present_wait_last) / 1e6 / span;
            present_wait_last = present_wait;
            const uint64_t platform_ns = fnv_host_call_ns_take();
            const double gpu_ms = g_perf.gpu_frames ? 1e3 * g_perf.gpu_busy / g_perf.gpu_frames : 0.0;
            if (span >= 5.0)
                rlog("[perf] %.1f fps; renderer waits for the game %.0f%%, for vsync %.0f%%, for the GPU %.0f%%, works %.0f%%; "
                     "game main thread sleeps %.0f%%, waits on other threads %.0f%%, in the platform layer %.0f%% (D3D9, files, sound; "
                     "includes the sleeps and waits); game waits in Present %.0f%% (%u frames ahead); GPU busy %.2f ms a frame; "
                     "frame max %.0f ms, %u over 40 ms, %u over 60 ms\n",
                     g_perf.frames / span, 100 * g_perf.idle / span, 100 * g_perf.acquire / span, 100 * g_perf.gpu / span,
                     100 * (span - g_perf.idle - g_perf.acquire - g_perf.gpu) / span, main_idle[0] / span / 1e4,
                     main_idle[1] / span / 1e4, platform_ns / span / 1e7, 100 * present_share,
                     pal_frames_ahead(), gpu_ms, g_perf.max_frame * 1e3, (unsigned)g_perf.slow40,
                     (unsigned)g_perf.slow60);
            if (perf_log_on())
            {
                PerfFrameStats fs;
                perf_frame_stats(g_perf.hist, g_perf.frames, span, &fs);
                PerfInterval in;
                in.span_s = span;
                in.frames = g_perf.frames;
                in.fps = g_perf.frames / span;
                memcpy(in.hist, g_perf.hist, sizeof in.hist);
                in.frame_avg_ms = fs.avg_ms;
                in.frame_p50_ms = fs.p50_ms;
                in.frame_p95_ms = fs.p95_ms;
                in.frame_p99_ms = fs.p99_ms;
                in.frame_max_ms = g_perf.max_frame * 1e3;
                in.over_22 = fs.over_22;
                in.over_33 = fs.over_33;
                in.over_40 = fs.over_40;
                in.over_60 = fs.over_60;
                in.over_100 = fs.over_100;
                in.renderer_game_pct = 100 * g_perf.idle / span;
                in.renderer_vsync_pct = 100 * g_perf.acquire / span;
                in.renderer_gpu_pct = 100 * g_perf.gpu / span;
                in.renderer_works_pct = 100 * (span - g_perf.idle - g_perf.acquire - g_perf.gpu) / span;
                in.main_sleep_pct = main_idle[0] / span / 1e4;
                in.main_wait_threads_pct = main_idle[1] / span / 1e4;
                in.platform_pct = platform_ns / span / 1e7;
                in.gpu_busy_ms = gpu_ms;
                in.present_wait_pct = 100 * present_share;
                in.frames_ahead = pal_frames_ahead();
                // counters since the previous interval (g_stats accumulates for the whole session)
                static uint64_t prev_draws, prev_passes, prev_copies, prev_pipes, prev_shaders, prev_variants;
                in.draws = g_stats.draws - prev_draws;
                prev_draws = g_stats.draws;
                in.passes = g_stats.passes - prev_passes;
                prev_passes = g_stats.passes;
                in.copies = g_stats.copies - prev_copies;
                prev_copies = g_stats.copies;
                in.pipelines = g_stats.pipelines - prev_pipes;
                prev_pipes = g_stats.pipelines;
                in.shaders = g_stats.shaders - prev_shaders;
                prev_shaders = g_stats.shaders;
                in.variants = g_stats.variants - prev_variants;
                prev_variants = g_stats.variants;
                const GheapStats gh = gheap_stats();            // guest_heap.h: byte counts (64 KB granules)
                in.guest_heap_used_kb = gh.pages_used / 1024;
                in.guest_heap_free_kb = gh.pages_free / 1024;
                in.guest_heap_largest_kb = gh.largest_free / 1024;
                in.guest_blocks = gh.blocks_used;
                in.host_heap_mb = fnv_host_heap_used_mb();
                in.pcache_kb = g_pcache_kb.load(std::memory_order_relaxed);
                in.aa = g_aa_mode.load(std::memory_order_relaxed);
                perf_log_interval(in);
            }
            g_perf = Perf{};
        }
    }
    free_dead(F());
    arena_note();
    F().uni_used = F().vtx_used = F().stg_used = 0;
    forget_constants();                         // the constants live in the frame's arena: upload again
    begin_cmd();
    if (crash_log()) host_flush_log();          // keep the log current: a silent driver abort then loses at most this frame
}

// ---- packets ---------------------------------------------------------------------------------------------------------
// Per-op CPU time in the command stream, reported every 600 frames: where the renderer's time goes besides draw().
uint64_t g_op_ticks[64];
uint32_t g_op_calls[64];
const char* const kOpNames[33] = {
    "wrap", "create_texture", "destroy", "upload_texture", "create_buffer", "upload_buffer", "create_shader",
    "create_decl", "render_state", "sampler_state", "set_texture", "set_shader", "shader_const", "set_stream",
    "set_indices", "set_decl", "set_fvf", "set_target", "set_depth", "viewport", "scissor", "clear", "draw",
    "draw_indexed", "draw_up", "draw_indexed_up", "stretch", "present", "stream_freq", "color_fill",
    "tex_stage_state", "resize", "set_transform"};
const char* op_name(uint32_t op) { return op < 33 ? kOpNames[op] : "?"; }
uint64_t op_now()
{
#ifdef __SWITCH__
    return armGetSystemTick();                  // mrs cntpct_el0: a few cycles, cheap enough per command
#else
    return (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count();
#endif
}
double op_ns(uint64_t ticks)
{
#ifdef __SWITCH__
    return (double)ticks * 1e9 / (double)armGetSystemTickFreq();
#else
    return (double)ticks;
#endif
}

void exec(uint32_t op, const uint32_t* w, const uint8_t* data, uint32_t len)
{
    const uint64_t t0 = op_now();
    switch (op)
    {
    case OP_CREATE_TEXTURE: create_texture(w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]); break;
    case OP_DESTROY: destroy(w[0]); break;
    case OP_UPLOAD_TEXTURE: upload_texture(w, data + 36); break;
    case OP_CREATE_BUFFER: create_buffer(w[0], w[1], w[2]); break;
    case OP_UPLOAD_BUFFER: upload_buffer(w[0], w[1], w[2], data + 12); break;
    case OP_CREATE_SHADER: create_shader(w[0], w[1], w + 8, w[7]); break;
    case OP_CREATE_DECL:
    {
        auto d = std::make_unique<Decl>();
        d->id = w[0];
        for (uint32_t i = 0; i < w[1] && 8 + 8 * (i + 1) <= len; ++i)
        {
            DeclEl e;
            memcpy(&e, data + 8 + 8 * i, 8);
            if (e.stream == 0xff) break;
            if (e.type == 17) continue;
            d->el.push_back(e);
        }
        g_decl[w[0]] = std::move(d);
        break;
    }
    case OP_RENDER_STATE: if (w[0] < 256) rs[w[0]] = w[1]; break;
    case OP_SAMPLER_STATE: if (w[0] < kMaxTex && w[1] < 14) ss[w[0]][w[1]] = w[2]; break;
    case OP_SET_TEXTURE: if (w[0] < kMaxTex) g_texbind[w[0]] = w[1]; break;
    case OP_SET_SHADER: if (w[0]) g_ps = w[1]; else g_vs = w[1]; break;
    case OP_SHADER_CONST:
    {
        float* arr = w[0] ? g_psc : g_vsc;
        uint32_t cap = w[0] ? 224 : 256;
        if (w[1] < cap) memcpy(arr + w[1] * 4, data + 12, std::min(w[2], cap - w[1]) * 16);
        ++(w[0] ? g_psc_ver : g_vsc_ver);
        break;
    }
    case OP_SET_STREAM: if (w[0] < 16) { g_streams[w[0]].id = w[1]; g_streams[w[0]].offset = w[2]; g_streams[w[0]].stride = w[3]; } break;
    case OP_STREAM_FREQ: if (w[0] < 16) g_streams[w[0]].freq = w[1]; break;
    case OP_SET_INDICES: g_indices = w[0]; break;
    case OP_SET_DECL: g_decl_id = w[0]; break;
    case OP_SET_FVF: g_fvf_cur = w[0]; g_decl_id = 0; break;
    case OP_SET_TARGET:
    {
        if (w[0] >= 4) break;
        Target nt{w[1], w[2], w[3]};
        Target& cur = g_rt[w[0]];
        if (cur.id != nt.id || cur.face != nt.face || cur.level != nt.level) { end_rendering(); cur = nt; }
        if (w[0] == 0 && nt.id)
        {
            auto t = g_tex.find(nt.id);
            if (t != g_tex.end())
            {
                g_vp[0] = 0; g_vp[1] = 0; g_vp[2] = (float)std::max(1u, t->second->w >> nt.level);
                g_vp[3] = (float)std::max(1u, t->second->h >> nt.level); g_vp[4] = 0; g_vp[5] = 1;
                g_scissor[0] = 0; g_scissor[1] = 0; g_scissor[2] = (int32_t)g_vp[2]; g_scissor[3] = (int32_t)g_vp[3];
            }
        }
        break;
    }
    case OP_SET_DEPTH: if (g_depth != w[0]) { end_rendering(); g_depth = w[0]; } break;
    case OP_VIEWPORT:
        g_vp[0] = (float)w[0]; g_vp[1] = (float)w[1]; g_vp[2] = (float)w[2]; g_vp[3] = (float)w[3];
        memcpy(&g_vp[4], &w[4], 4); memcpy(&g_vp[5], &w[5], 4);
        break;
    case OP_SCISSOR: for (int i = 0; i < 4; ++i) g_scissor[i] = (int32_t)w[i]; break;
    case OP_CLEAR: { float z; memcpy(&z, &w[2], 4); clear(w[0], w[1], z, w[3]); break; }
    case OP_DRAW: case OP_DRAW_INDEXED: draw(op, w, nullptr); break;
    case OP_DRAW_UP: draw(op, w, data + 16); break;
    case OP_DRAW_INDEXED_UP: draw(op, w, data + 32); break;
    case OP_STRETCH: stretch(w); break;
    case OP_COLOR_FILL: color_fill(w); break;
    case OP_PRESENT: present(); break;
    case OP_RESIZE: end_rendering(); create_texture(1, 3, 22, w[0], w[1], 1, 1, 1); break;
    case OP_TEX_STAGE_STATE: case OP_SET_TRANSFORM: break;
    default: warn_once("unknown ring op " + std::to_string(op));
    }
    if (op < 64)
    {
        g_op_ticks[op] += op_now() - t0;
        ++g_op_calls[op];
    }
}

void make_dummies()
{
    const VkImageViewType types[3] = {VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_3D};
    for (int i = 0; i < 3; ++i)
    {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = i == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {1, 1, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = i == 1 ? 6 : 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (i == 1) ii.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        VKC(vkCreateImage(g_dev, &ii, nullptr, &g_dummy_img[i]));
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g_dev, g_dummy_img[i], &mr);
        GpuMem m;
        if (!gpu_alloc(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, &m)) VKC(VK_ERROR_OUT_OF_DEVICE_MEMORY);
        VKC(vkBindImageMemory(g_dev, g_dummy_img[i], m.mem, m.off));
        g_dummy[i] = make_view(g_dummy_img[i], types[i], VK_FORMAT_R8G8B8A8_UNORM, {I_, I_, I_, I_}, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, ii.arrayLayers);
        to_general(g_dummy_img[i], VK_IMAGE_ASPECT_COLOR_BIT);
        VkClearColorValue black{{0, 0, 0, 1}};
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, ii.arrayLayers};
        vkCmdClearColorImage(g_cmd, g_dummy_img[i], VK_IMAGE_LAYOUT_GENERAL, &black, 1, &r);
        // optimal mode: the dummy is only ever sampled, so park it in shader-read to match the descriptor layout
        if (optimal_layouts())
            image_barrier(g_dummy_img[i], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = 64;
    bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VKC(vkCreateBuffer(g_dev, &bi, nullptr, &g_zero_vb));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_dev, g_zero_vb, &mr);
    if (!gpu_alloc(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, &g_zero_mem)) VKC(VK_ERROR_OUT_OF_DEVICE_MEMORY);
    VKC(vkBindBufferMemory(g_dev, g_zero_vb, g_zero_mem.mem, g_zero_mem.off));
    vkCmdFillBuffer(g_cmd, g_zero_vb, 0, 64, 0);
    g_hazard = true;
}

VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT,
                                        const VkDebugUtilsMessengerCallbackDataEXT* d, void*)
{
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
        warn_once(std::string("validation: ") + (d->pMessageIdName ? d->pMessageIdName : "") + ": " +
                  std::string(d->pMessage ? d->pMessage : "").substr(0, 400));
    return VK_FALSE;
}
} // namespace

// public (renderer_vk.h): the exit path writes the pipelines this session compiled
void rvk_pipeline_cache_save() { pcache_save(); }

// frames presented so far (host_posix.cpp's hang watchdog on the Switch)
uint64_t rvk_present_count() { return g_present_count.load(std::memory_order_relaxed); }

bool rvk_init(const RvkWindow& win)
{
    g_win_w = win.width;
    g_win_h = win.height;
    bool validate = getenv("FNV_VK_VALIDATE") != nullptr;
    std::vector<const char*> exts(win.instance_extensions, win.instance_extensions + win.instance_extension_count);
    if (validate) exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "fnv-recomp";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = (uint32_t)exts.size();
    ici.ppEnabledExtensionNames = exts.data();
    const char* layer = "VK_LAYER_KHRONOS_validation";
    if (validate) { ici.enabledLayerCount = 1; ici.ppEnabledLayerNames = &layer; }
    rlog("[vk] init: creating instance\n");
    if (vkCreateInstance(&ici, nullptr, &g_inst) != VK_SUCCESS) { rlog("[vk] no Vulkan 1.3 instance\n"); return false; }
    rlog("[vk] init: instance created\n");
    if (validate)
    {
        auto create = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT di{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        di.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        di.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
        di.pfnUserCallback = debug_cb;
        VkDebugUtilsMessengerEXT m;
        if (create) create(g_inst, &di, nullptr, &m);
    }
    g_surface = win.create_surface(g_inst, win.user);
    if (!g_surface) { rlog("[vk] no surface\n"); return false; }
    rlog("[vk] init: surface created\n");
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(g_inst, &n, devs.data());
    rlog("[vk] init: %u physical device(s)\n", n);
    int best = -1;
    for (uint32_t i = 0; i < n; ++i)
    {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        if (best < 0 || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) best = (int)i;
    }
    if (best < 0) { rlog("[vk] no Vulkan 1.3 device\n"); return false; }
    g_phys = devs[best];
    vkGetPhysicalDeviceProperties(g_phys, &g_props);
    rlog("[vk] init: props %s api %u.%u type %u\n", g_props.deviceName, VK_API_VERSION_MAJOR(g_props.apiVersion),
         VK_API_VERSION_MINOR(g_props.apiVersion), (unsigned)g_props.deviceType);
    vkGetPhysicalDeviceMemoryProperties(g_phys, &g_memprops);
    rlog("[vk] init: memory props\n");
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &n, nullptr);
    rlog("[vk] init: queue count %u\n", n);
    std::vector<VkQueueFamilyProperties> qf(n);
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &n, qf.data());
    rlog("[vk] init: queue detail\n");
    g_qfam = UINT32_MAX;
    for (uint32_t i = 0; i < n && g_qfam == UINT32_MAX; ++i)
    {
        VkBool32 pres = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_phys, i, g_surface, &pres);
        rlog("[vk] init: surface support q%u %d\n", i, (int)pres);
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && pres) g_qfam = i;
    }
    if (g_qfam == UINT32_MAX) { rlog("[vk] no graphics queue that can present\n"); return false; }
    VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan13Features have13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    have.pNext = &have13;
    vkGetPhysicalDeviceFeatures2(g_phys, &have);
    rlog("[vk] init: features dynamicRendering %d\n", (int)have13.dynamicRendering);
    if (!have13.dynamicRendering) { rlog("[vk] the device lacks dynamic rendering\n"); return false; }
    g_a4r4g4b4 = false;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_phys, VK_FORMAT_A4R4G4B4_UNORM_PACK16, &fp);
    g_a4r4g4b4 = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    vkGetPhysicalDeviceFormatProperties(g_phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
    if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
        (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
        g_depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
    rlog("[vk] init: formats checked\n");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = g_qfam;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkPhysicalDeviceFeatures2 want{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan13Features want13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    want.pNext = &want13;
    want13.dynamicRendering = VK_TRUE;
    want.features.samplerAnisotropy = have.features.samplerAnisotropy;
    want.features.textureCompressionBC = have.features.textureCompressionBC;
    want.features.independentBlend = have.features.independentBlend;
    want.features.depthBiasClamp = have.features.depthBiasClamp;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    (void)eds;                                   // core in 1.3: no extension structure needed
    std::vector<const char*> dexts{VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    // VK_EXT_device_fault, when the driver has it, lets report_gpu_lost() name the GPU address and op that faulted.
    bool have_device_fault = false;
    {
        uint32_t ne = 0;
        vkEnumerateDeviceExtensionProperties(g_phys, nullptr, &ne, nullptr);
        std::vector<VkExtensionProperties> props(ne);
        if (ne) vkEnumerateDeviceExtensionProperties(g_phys, nullptr, &ne, props.data());
        for (auto& p : props)
            if (!strcmp(p.extensionName, VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) have_device_fault = true;
    }
    rlog("[vk] init: device extensions enumerated\n");
    VkPhysicalDeviceFaultFeaturesEXT fault_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    if (have_device_fault)
    {
        dexts.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        fault_feat.deviceFault = VK_TRUE;
        fault_feat.pNext = want.pNext;               // chain ahead of the 1.3 features already on want.pNext
        want.pNext = &fault_feat;
    }
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &want;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qi;
    dci.enabledExtensionCount = (uint32_t)dexts.size();
    dci.ppEnabledExtensionNames = dexts.data();
    rlog("[vk] init: creating device\n");
    if (vkCreateDevice(g_phys, &dci, nullptr, &g_dev) != VK_SUCCESS) { rlog("[vk] cannot create the device\n"); return false; }
    rlog("[vk] init: device created\n");
    vkGetDeviceQueue(g_dev, g_qfam, 0, &g_queue);
    {
        // The pipeline cache, and our own copy of it on the card. A VkPipelineCache blob is the thing a native Vulkan
        // game ships as "precompiled shaders": the driver returns those pipelines without compiling. We cannot ship one
        // (it is built from the player's own game data and this driver build), so we keep ours at
        // <game folder>/mesa-cache/megaton.pcache and load it at boot; it grows into a complete set for the install.
        char dir[512];
        snprintf(dir, sizeof dir, "%s", fnv_host_exe_path());
        if (char* slash = strrchr(dir, '/')) *slash = 0;
        g_pcache_path = std::string(dir) + "/mesa-cache/megaton.pcache";
        std::vector<char> blob;
        if (FILE* f = fopen(g_pcache_path.c_str(), "rb"))
        {
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > 0)
            {
                blob.resize((size_t)n);
                if (fread(blob.data(), 1, (size_t)n, f) != (size_t)n) blob.clear();
            }
            fclose(f);
        }
        VkPipelineCacheCreateInfo pc{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        pc.initialDataSize = blob.size();
        pc.pInitialData = blob.empty() ? nullptr : blob.data();
        VkResult pr = vkCreatePipelineCache(g_dev, &pc, nullptr, &g_pcache);
        if (pr != VK_SUCCESS && !blob.empty())
        {
            // a blob written by another driver/build is refused rather than fatal: start empty and overwrite it
            rlog("[vk] pipeline cache: the saved %zu KB blob was refused, starting empty\n", blob.size() / 1024);
            pc.initialDataSize = 0;
            pc.pInitialData = nullptr;
            pr = vkCreatePipelineCache(g_dev, &pc, nullptr, &g_pcache);
        }
        if (pr != VK_SUCCESS) g_pcache = VK_NULL_HANDLE;
        g_pcache_kb = (uint32_t)(blob.size() / 1024);
        rlog("[vk] pipeline cache: %s, %zu KB loaded from %s\n", g_pcache ? "on" : "unavailable", blob.size() / 1024,
             g_pcache_path.c_str());
    }
    p_vkCmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(g_dev, "vkCmdPushDescriptorSetKHR");
    if (have_device_fault)
        p_vkGetDeviceFaultInfoEXT = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(g_dev, "vkGetDeviceFaultInfoEXT");
    rlog("[vk] device-fault reporting: %s\n", p_vkGetDeviceFaultInfoEXT ? "on" : "unavailable");
    rlog("[vk] %s (Vulkan %u.%u), depth %s, A4R4G4B4 %s, BC %s\n", g_props.deviceName, VK_API_VERSION_MAJOR(g_props.apiVersion),
         VK_API_VERSION_MINOR(g_props.apiVersion), g_depth_format == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8",
         g_a4r4g4b4 ? "yes" : "no", have.features.textureCompressionBC ? "yes" : "no");

    // the descriptor set: constants (0, 1), vertex samplers (2..5), pixel samplers (6..21)
    VkDescriptorSetLayoutBinding b[22];
    for (uint32_t i = 0; i < 22; ++i)
    {
        b[i] = {};
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].stageFlags = i == 0 || (i >= 2 && i < 6) ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    dl.bindingCount = 22;
    dl.pBindings = b;
    VKC(vkCreateDescriptorSetLayout(g_dev, &dl, nullptr, &g_set_layout));
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &g_set_layout;
    VKC(vkCreatePipelineLayout(g_dev, &pl, nullptr, &g_pipe_layout));

    for (Frame& f : g_frames)
    {
        VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cp.queueFamilyIndex = g_qfam;
        VKC(vkCreateCommandPool(g_dev, &cp, nullptr, &f.pool));
        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ca.commandPool = f.pool;
        ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ca.commandBufferCount = 1;
        VKC(vkAllocateCommandBuffers(g_dev, &ca, &f.cmd));
        VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fc.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VKC(vkCreateFence(g_dev, &fc, nullptr, &f.fence));
        VkSemaphoreCreateInfo sc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VKC(vkCreateSemaphore(g_dev, &sc, nullptr, &f.acquired));
        f.uniforms = make_host_buffer(kUniformArena, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        f.vertices = make_host_buffer(kVertexArena, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
        f.staging = make_host_buffer(kStagingArena, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    }
    if (qf[g_qfam].timestampValidBits && g_props.limits.timestampPeriod > 0)
    {
        VkQueryPoolCreateInfo qp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qp.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qp.queryCount = 2 * kFrames;
        if (vkCreateQueryPool(g_dev, &qp, nullptr, &g_tsq) != VK_SUCCESS) g_tsq = VK_NULL_HANDLE;
        g_ts_ns = g_props.limits.timestampPeriod;
        const uint32_t bits = qf[g_qfam].timestampValidBits;
        g_ts_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    }
    create_swapchain();
    default_states();
    rlog("[vk] init: states\n");
    g_fi = 0;
    begin_cmd();
    rlog("[vk] init: command buffer\n");
    make_dummies();
    rlog("[vk] init: placeholder textures\n");
    create_texture(1, 3, 22, 1280, 720, 1, 1, 1);
    rlog("[vk] init: done\n");
    return true;
}

void rvk_window_resized(uint32_t width, uint32_t height)
{
    g_win_w = width;
    g_win_h = height;
    g_swap_dirty = true;
}

void rvk_run()
{
    g_ring = pal_d3d_ring();                    // the host enabled it before the game started
    D3dRing* r = g_ring;
    for (;;)
    {
        uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
        if (rd == w) { const double ti = perf_now(); usleep(100); g_perf.idle += perf_now() - ti; continue; }
        uint32_t op = M32(r->data + rd), len = M32(r->data + rd + 4);
        if (op == OP_WRAP) { __atomic_store_n(&r->read, 0u, __ATOMIC_RELEASE); continue; }
        const uint8_t* payload = (const uint8_t*)gptr(r->data + rd + 8);
        exec(op, (const uint32_t*)payload, payload, len);
        __atomic_store_n(&r->read, rd + 8 + len, __ATOMIC_RELEASE);   // len includes the padding
    }
}

void rvk_show_fps(bool on) { hud_set(on); }
void rvk_screenshot(const char* path) { screenshot_request(path); }
void rvk_set_fps_limit(int fps) { g_fps_limit = fps; }
void rvk_set_present_delay(bool on) { g_present_delay = on; }

// antialiasing: 0 off, 1 FXAA, 2 FXAA + sharpening
void rvk_set_aa(int mode) { g_aa_mode = mode < 0 ? 0 : mode > 2 ? 2 : mode; }

// a movie frame (B G R x, w * h * 4 bytes) to draw over the game's picture until the next one; null ends the movie
void rvk_movie_frame(const uint8_t* bgrx, uint32_t w, uint32_t h)
{
    std::lock_guard<std::mutex> lk(g_movie_mx);
    if (!bgrx) { g_movie_on = false; return; }
    g_movie_px.assign(bgrx, bgrx + (size_t)w * h * 4);
    g_movie_w = w;
    g_movie_h = h;
    g_movie_on = true;
    ++g_movie_seq;
}

// Debug A/B snapshots (the launcher tool): two frames of the same viewpoint, `gap` frames apart.
void rvk_snap_pair(uint64_t now, uint32_t gap)
{
    std::lock_guard<std::mutex> lk(g_snap_extra_mx);
    g_snap_extra.push_back(now + gap);
    g_snap_extra.push_back(now + 2 * gap);
    if (g_snap_extra.size() > 8) g_snap_extra.erase(g_snap_extra.begin(), g_snap_extra.begin() + (g_snap_extra.size() - 8));
}
