// REFACTOR-SGT-308: Rasterizer's draw history, image dependencies and draw sets (diagnostics), moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


// DIAG-044: a history of the images each draw and dispatch read and wrote, to find what a picture
// was made from (GT Sport's car thumbnail comes out as a black silhouette).
namespace {
enum class DiagRole : u8 { Sampled, Target, Storage, Depth };

struct DiagImageRef {
    u64 uid;
    u32 slot;
    VAddr address;
    u32 width;
    u32 height;
    vk::Format format;
    u64 version;
    VideoCore::ImageFlagBits flags;
    DiagRole role;
};

struct DiagDrawRecord {
    u64 seq;
    u64 vs;
    u64 fs;
    bool compute;
    u32 count;
    boost::container::small_vector<DiagImageRef, 6> images;
    struct BufferRef {
        VAddr address;
        u32 size;
        bool written;
    };
    boost::container::small_vector<BufferRef, 4> buffers;
    std::string empty;
};

std::mutex g_diag_history_mutex;
std::deque<DiagDrawRecord> g_diag_history;
u64 g_diag_seq = 0;
constexpr size_t DiagHistorySize = 150000;

} // namespace

} // namespace Vulkan
