// Textures uploaded in a native form (textures.hpp: TexelForm) against the CPU's RGBA8 decode of the same guest bytes.
// On the CPU: the native layouts (BC blocks level by level, a linear top level's pitch taken out, mip levels below 4 by 4
// still a block, cube faces at 128 bytes in guest memory; B8 as R8, linear with a pitch and swizzled), and the image view's
// components standing for the channel remap (decoding with a remap = decoding as stored, then the components applied).
// On the GPU: DXT1 (with blocks in its 1-bit alpha mode), DXT3 and DXT5 uploaded as BC1/2/3 and B8 as R8, each level blitted
// to RGBA8 and read back, against the CPU's decode: R8 exactly; BC within the tolerance a BC decoder is allowed (its two
// interpolated colours and DXT5's six alphas may round differently: 3% of the endpoints' distance and one step), endpoints
// and DXT3's alphas within one, the 1-bit alpha mode's fourth colour transparent black exactly. Skipped (77) for the GPU part
// with no Vulkan 1.3 GPU, no textureCompressionBC, or BC images that can't be blitted.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "qilin/host/vulkan.hpp"
#include "textures.hpp"

namespace {

namespace host = qilin::host;

constexpr int kSkip = 77;
int g_failures = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                \
        }                                                                \
    } while (0)

constexpr uint32_t kB8 = 1, kA8R8G8B8 = 5, kDxt1 = 6, kDxt23 = 7, kDxt45 = 8;
constexpr uint32_t kLinear = 1u << 13;
constexpr uint32_t kAsStored = 0xaae4;  // each output its own input

rr7::TextureUnit unit(uint32_t format, uint32_t width, uint32_t height, uint32_t levels, uint32_t pitch, uint32_t remap = kAsStored,
                      bool linear = true, bool cube = false) {
    rr7::TextureUnit t;
    t.address = 0;
    t.format = 2 | (cube ? 4u : 0u) | (2u << 4) | (format << 8) | (linear ? kLinear : 0u) | (levels << 16);
    t.rect = (width << 16) | height;
    t.control3 = (1u << 20) | pitch;
    t.remap = remap;
    t.control0 = 1u << 31;
    return t;
}

uint32_t g_seed = 12345;
uint8_t random_byte() {
    g_seed = g_seed * 1664525u + 1013904223u;
    return static_cast<uint8_t>(g_seed >> 24);
}

// Guest bytes for a texture, every byte random, except DXT1's (and DXT3/5's colour) endpoints: every other block in the
// 1-bit alpha mode (c0 <= c1) and every other in the four-colour one.
std::vector<uint8_t> guest_bytes(const rr7::TextureUnit& t, size_t bytes) {
    std::vector<uint8_t> out(bytes);
    for (uint8_t& b : out) b = random_byte();
    const uint32_t f = (t.format >> 8) & 0x1f;
    if (f == kDxt1 || f == kDxt23 || f == kDxt45) {
        const size_t block = f == kDxt1 ? 8 : 16, colour = f == kDxt1 ? 0 : 8;
        for (size_t at = 0, n = 0; at + block <= bytes; at += block, ++n) {
            uint8_t* c = out.data() + at + colour;
            uint16_t c0 = static_cast<uint16_t>(c[0] | (c[1] << 8)), c1 = static_cast<uint16_t>(c[2] | (c[3] << 8));
            if (c0 == c1) c1 = static_cast<uint16_t>(c1 ^ 0x0821);
            const bool want_alpha_mode = (n & 1) != 0;
            if ((c0 <= c1) != want_alpha_mode) std::swap(c0, c1);
            c[0] = static_cast<uint8_t>(c0), c[1] = static_cast<uint8_t>(c0 >> 8), c[2] = static_cast<uint8_t>(c1), c[3] = static_cast<uint8_t>(c1 >> 8);
        }
    }
    return out;
}

// The CPU part.
void check_layouts() {
    // DXT1 20x12, 5 levels (20x12, 10x6, 5x3, 2x1, 1x1: the last three under a block), linear with a pitch of 48 (40 a row).
    {
        const auto t = unit(kDxt1, 20, 12, 5, 48);
        const auto l = rr7::texture_layout_validated(t, *rr7::texture_extent(t), rr7::kNativeBc);
        CHECK(l && l->form == rr7::TexelForm::bc1);
        if (l) {
            // 5x3 blocks of 8, 3x2, 2x1, 1x1, 1x1, each level on 16 bytes.
            const size_t sizes[5] = {120, 48, 16, 8, 8};
            size_t at = 0;
            for (uint32_t i = 0; i < 5; ++i) {
                CHECK(l->level_offset[i] == at);
                at = (at + sizes[i] + 15) & ~size_t{15};
            }
            CHECK(l->bytes == at);
            const auto guest = guest_bytes(t, l->guest_bytes);
            std::vector<uint8_t> out(l->bytes);
            rr7::decode_texels(*l, guest.data(), out.data());
            // Level 0's rows without the pitch's 8 bytes; the levels after it packed in guest memory after 48 * 3.
            for (uint32_t row = 0; row < 3; ++row) CHECK(std::memcmp(out.data() + row * 40, guest.data() + row * 48, 40) == 0);
            size_t from = 48 * 3;
            for (uint32_t i = 1; i < 5; ++i) {
                CHECK(std::memcmp(out.data() + l->level_offset[i], guest.data() + from, sizes[i]) == 0);
                from += sizes[i];
            }
        }
        // Not asked for: RGBA8 as before.
        const auto rgba = rr7::texture_layout(t);
        CHECK(rgba && rgba->form == rr7::TexelForm::rgba8 && rgba->bytes == size_t{4} * (240 + 60 + 15 + 2 + 1));
    }
    // A DXT5 cube map 8x8, 2 levels: each face's levels after the last face's, the faces at 128 bytes in guest memory.
    {
        const auto t = unit(kDxt45, 8, 8, 2, 0, kAsStored, false, true);
        const auto l = rr7::texture_layout_validated(t, *rr7::texture_extent(t), rr7::kNativeBc);
        CHECK(l && l->form == rr7::TexelForm::bc3 && l->faces == 6 && l->bytes == 6 * 80);
        if (l) {
            const auto guest = guest_bytes(t, l->guest_bytes);
            std::vector<uint8_t> out(l->bytes);
            rr7::decode_texels(*l, guest.data(), out.data());
            for (uint32_t face = 0; face < 6; ++face) CHECK(std::memcmp(out.data() + face * 80, guest.data() + face * 128, 80) == 0);
        }
    }
    // B8 as R8: linear 6x3 with a pitch of 8, and swizzled 8x4 with mipmaps; each byte is the RGBA8 decode's B (with every output
    // taking B, as the film planes' remap 0xaaff has it).
    for (const bool linear : {true, false}) {
        const auto t = linear ? unit(kB8, 6, 3, 1, 8, 0xaaff) : unit(kB8, 8, 4, 3, 0, 0xaaff, false);
        const auto l = rr7::texture_layout_validated(t, *rr7::texture_extent(t), rr7::kNativeR8 | rr7::kNativeBc);
        const auto rgba = rr7::texture_layout(t);
        CHECK(l && rgba && l->form == rr7::TexelForm::r8);
        if (!l || !rgba) continue;
        CHECK(rr7::texture_components(*l) == (std::array<uint8_t, 4>{0, 0, 0, 0}));
        const auto guest = guest_bytes(t, l->guest_bytes);
        std::vector<uint8_t> out(l->bytes), expect(rgba->bytes);
        rr7::decode_texels(*l, guest.data(), out.data());
        rr7::decode_texels(*rgba, guest.data(), expect.data());
        for (uint32_t level = 0; level < l->levels; ++level) {
            const size_t n = size_t{std::max(1u, l->width >> level)} * std::max(1u, l->height >> level);
            for (size_t i = 0; i < n; ++i) CHECK(out[l->level_offset[level] + i] == expect[rgba->level_offset[level] + 4 * i]);
        }
    }
    // Linear A8R8G8B8 copied as it is (argb8): rows put together without the pitch, each texel's bytes A, R, G, B unturned;
    // through the components (B8G8R8A8's channels), for each remap, exactly the RGBA8 decode with the remap. Swizzled, and not
    // asked for: decoded as before.
    for (const uint32_t remap : {0xaae4u, 0xaa1bu, 0xa5e4u, 0x5ae4u, 0x96c6u, 0x0000u, 0x55ffu}) {
        const auto t = unit(kA8R8G8B8, 7, 5, 1, 36, remap);
        const auto l = rr7::texture_layout_validated(t, *rr7::texture_extent(t), rr7::kNativeArgb);
        const auto rgba = rr7::texture_layout(t);
        CHECK(l && rgba && l->form == rr7::TexelForm::argb8 && l->bytes == 7 * 5 * 4);
        if (!l || !rgba) continue;
        const auto guest = guest_bytes(t, l->guest_bytes);
        std::vector<uint8_t> out(l->bytes), expect(rgba->bytes);
        rr7::decode_texels(*l, guest.data(), out.data());
        rr7::decode_texels(*rgba, guest.data(), expect.data());
        if (remap == kAsStored)
            for (uint32_t row = 0; row < 5; ++row) CHECK(std::memcmp(out.data() + row * 28, guest.data() + row * 36, 28) == 0);
        // The image's channels R, G, B, A are a B8G8R8A8 texel's bytes 2, 1, 0, 3.
        const auto c = rr7::texture_components(*l);
        static constexpr unsigned kByte[4] = {2, 1, 0, 3};
        bool same = true;
        for (size_t i = 0; i < out.size(); i += 4)
            for (unsigned k = 0; k < 4; ++k) same = same && expect[i + k] == (c[k] < 4 ? out[i + kByte[c[k]]] : c[k] == 4 ? 0 : 255);
        if (!same) std::printf("A8R8G8B8 remap %04x: the copy and its components (%u %u %u %u) don't give the decode\n", remap, c[0], c[1], c[2], c[3]);
        CHECK(same);
    }
    {
        const auto swizzled = unit(kA8R8G8B8, 8, 8, 4, 0, kAsStored, false);
        const auto l = rr7::texture_layout_validated(swizzled, *rr7::texture_extent(swizzled), rr7::kNativeArgb);
        CHECK(l && l->form == rr7::TexelForm::rgba8);
        const auto linear = unit(kA8R8G8B8, 7, 5, 1, 36);
        const auto plain = rr7::texture_layout_validated(linear, *rr7::texture_extent(linear), rr7::kNativeR8 | rr7::kNativeBc);
        CHECK(plain && plain->form == rr7::TexelForm::rgba8);
    }
    // The components: for remaps reading each channel, zero and one, decoding with the remap gives the decode as stored with
    // the components applied (as the image view applies them to what the GPU decodes).
    for (const uint32_t remap : {0xaae4u, 0xaa1bu, 0xa5e4u, 0x5ae4u, 0x96c6u, 0x0000u, 0x55ffu}) {
        const auto t = unit(kDxt23, 8, 8, 1, 0, remap, false);
        const auto native = rr7::texture_layout_validated(t, *rr7::texture_extent(t), rr7::kNativeBc);
        const auto stored = rr7::texture_layout(unit(kDxt23, 8, 8, 1, 0, kAsStored, false));
        const auto remapped = rr7::texture_layout(t);
        CHECK(native && stored && remapped);
        if (!native || !stored || !remapped) continue;
        const auto guest = guest_bytes(t, stored->guest_bytes);
        std::vector<uint8_t> a(stored->bytes), b(remapped->bytes);
        rr7::decode_texels(*stored, guest.data(), a.data());
        rr7::decode_texels(*remapped, guest.data(), b.data());
        const auto c = rr7::texture_components(*native);
        bool same = true;
        for (size_t i = 0; i < a.size(); i += 4)
            for (unsigned k = 0; k < 4; ++k) same = same && b[i + k] == (c[k] < 4 ? a[i + c[k]] : c[k] == 4 ? 0 : 255);
        if (!same) std::printf("remap %04x: the view's components (%u %u %u %u) don't give the remapped decode\n", remap, c[0], c[1], c[2], c[3]);
        CHECK(same);
    }
}

bool have_gpu() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
    volkLoadInstanceOnly(instance);
    uint32_t count = 0;
    bool any = false;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) == VK_SUCCESS && count) {
        VkPhysicalDevice devices[16];
        count = count > 16 ? 16 : count;
        if (vkEnumeratePhysicalDevices(instance, &count, devices) >= VK_SUCCESS)
            for (uint32_t i = 0; i < count; ++i) {
                VkPhysicalDeviceProperties p;
                vkGetPhysicalDeviceProperties(devices[i], &p);
                any = any || p.apiVersion >= VK_API_VERSION_1_3;
            }
    }
    vkDestroyInstance(instance, nullptr);
    return any;
}

struct Gpu {
    host::Gpu& gpu;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
};

// A texture uploaded in its native form, as the renderer uploads it, each level blitted to RGBA8 and read back (every level
// one after the other, as the RGBA8 decode lays them out).
std::vector<uint8_t> upload_and_read(Gpu& g, const rr7::TextureLayout& l, VkFormat format, const std::vector<uint8_t>& texels) {
    host::Gpu& gpu = g.gpu;
    host::Image image = host::Image::create(gpu, l.width, l.height, format,
                                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, l.levels);
    host::Image rgba = host::Image::create(gpu, l.width, l.height, VK_FORMAT_R8G8B8A8_UNORM,
                                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, l.levels);
    host::Buffer staging = host::Buffer::host_visible(gpu, texels.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    std::memcpy(staging.mapped, texels.data(), texels.size());
    size_t rgba_bytes = 0;
    std::vector<size_t> rgba_offset;
    for (uint32_t i = 0; i < l.levels; ++i)
        rgba_offset.push_back(rgba_bytes), rgba_bytes += size_t{std::max(1u, l.width >> i)} * std::max(1u, l.height >> i) * 4;
    bool coherent = true;
    host::Buffer readback = host::Buffer::readback(gpu, rgba_bytes, coherent);

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    host::check(vkBeginCommandBuffer(g.cmd, &bi), "vkBeginCommandBuffer");
    host::transition(g.cmd, image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    host::transition(g.cmd, rgba.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    std::vector<VkBufferImageCopy> copies(l.levels);
    for (uint32_t i = 0; i < l.levels; ++i) {
        copies[i].bufferOffset = l.level_offset[i];
        copies[i].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
        copies[i].imageExtent = {std::max(1u, l.width >> i), std::max(1u, l.height >> i), 1};
    }
    vkCmdCopyBufferToImage(g.cmd, staging.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, l.levels, copies.data());
    host::transition(g.cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    for (uint32_t i = 0; i < l.levels; ++i) {
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
        blit.srcOffsets[1] = blit.dstOffsets[1] = {static_cast<int32_t>(std::max(1u, l.width >> i)), static_cast<int32_t>(std::max(1u, l.height >> i)), 1};
        vkCmdBlitImage(g.cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rgba.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    }
    host::transition(g.cmd, rgba.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    std::vector<VkBufferImageCopy> back(l.levels);
    for (uint32_t i = 0; i < l.levels; ++i) {
        back[i].bufferOffset = rgba_offset[i];
        back[i].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
        back[i].imageExtent = copies[i].imageExtent;
    }
    vkCmdCopyImageToBuffer(g.cmd, rgba.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, l.levels, back.data());
    host::transfer_to_host(g.cmd);
    host::check(vkEndCommandBuffer(g.cmd), "vkEndCommandBuffer");
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1, si.pCommandBuffers = &g.cmd;
    host::check(vkQueueSubmit(gpu.queue, 1, &si, g.fence), "vkQueueSubmit");
    host::wait_fence(gpu.device, g.fence, "the native texture test's upload");
    host::check(vkResetFences(gpu.device, 1, &g.fence), "vkResetFences");
    host::check(vkResetCommandBuffer(g.cmd, 0), "vkResetCommandBuffer");
    if (!coherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = readback.memory, range.size = VK_WHOLE_SIZE;
        host::check(vkInvalidateMappedMemoryRanges(gpu.device, 1, &range), "vkInvalidateMappedMemoryRanges");
    }
    std::vector<uint8_t> out(rgba_bytes);
    std::memcpy(out.data(), readback.mapped, rgba_bytes);
    readback.destroy(gpu);
    staging.destroy(gpu);
    rgba.destroy(gpu);
    image.destroy(gpu);
    return out;
}

// One texture: its native upload read back against the CPU's RGBA8 decode.
void compare(Gpu& g, const char* name, const rr7::TextureUnit& t, uint32_t native, VkFormat format) {
    const auto l = rr7::texture_layout_validated(t, *rr7::texture_extent(t), native);
    const auto rgba = rr7::texture_layout(t);
    if (!l || !rgba || !l->native()) {
        std::printf("%s: no native layout\n", name);
        ++g_failures;
        return;
    }
    const auto guest = guest_bytes(t, l->guest_bytes);
    std::vector<uint8_t> texels(l->bytes), expect(rgba->bytes);
    rr7::decode_texels(*l, guest.data(), texels.data());
    rr7::decode_texels(*rgba, guest.data(), expect.data());
    const std::vector<uint8_t> got = upload_and_read(g, *l, format, texels);
    const bool r8 = l->form == rr7::TexelForm::r8, argb8 = l->form == rr7::TexelForm::argb8;
    const auto components = rr7::texture_components(*l);
    int worst_colour = 0, worst_alpha = 0;
    uint64_t wrong = 0, transparent = 0;
    for (size_t i = 0; i + 3 < got.size() && i + 3 < expect.size(); i += 4) {
        if (argb8) {
            // The B8G8R8A8 image blitted to RGBA8, its channels then taken as the view's components take them: exactly the
            // decode with the remap.
            for (unsigned k = 0; k < 4; ++k) {
                const uint8_t c = components[k];
                if (expect[i + k] != (c < 4 ? got[i + c] : c == 4 ? 0 : 255)) {
                    ++wrong;
                    break;
                }
            }
            continue;
        }
        if (r8) {
            // R8 blitted to RGBA8: R the byte, G and B 0, A 1 (the view's components aren't the blit's).
            if (got[i] != expect[i] || got[i + 1] != 0 || got[i + 2] != 0 || got[i + 3] != 255) ++wrong;
            continue;
        }
        // The CPU decode as stored: R, G, B, A.
        if (expect[i + 3] == 0 && l->form == rr7::TexelForm::bc1) {
            ++transparent;
            if (got[i] || got[i + 1] || got[i + 2] || got[i + 3]) ++wrong;  // (transparent black, exactly)
            continue;
        }
        for (unsigned k = 0; k < 3; ++k) worst_colour = std::max(worst_colour, std::abs(int{got[i + k]} - int{expect[i + k]}));
        worst_alpha = std::max(worst_alpha, std::abs(int{got[i + 3]} - int{expect[i + 3]}));
    }
    // (3% of the full range and one more step, as the BC formats' decoders are allowed.)
    const int colour_slack = r8 || argb8 ? 0 : 9, alpha_slack = l->form == rr7::TexelForm::bc3 ? 9 : 1;
    const bool ok = !wrong && worst_colour <= colour_slack && worst_alpha <= (r8 || argb8 ? 0 : alpha_slack);
    std::printf("%s %ux%u, %u levels: %s (largest difference colour %d, alpha %d; %llu transparent texels; %llu wrong)\n", name, l->width, l->height,
                l->levels, ok ? "as the CPU decodes it" : "DIFFERENT", worst_colour, worst_alpha, static_cast<unsigned long long>(transparent),
                static_cast<unsigned long long>(wrong));
    g_failures += !ok;
}

}  // namespace

int main() {
    check_layouts();
    std::printf("native layouts and components: %s\n", g_failures ? "FAILED" : "as the RGBA8 decode has them");
    if (!have_gpu()) {
        std::printf("skipped: no Vulkan 1.3 GPU\n");
        return g_failures ? 1 : kSkip;
    }
    host::Gpu gpu = host::Gpu::create({}, false);
    Gpu g{gpu};
    VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, ci.queueFamilyIndex = gpu.family;
    host::check(vkCreateCommandPool(gpu.device, &ci, nullptr, &g.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = g.pool, ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, ai.commandBufferCount = 1;
    host::check(vkAllocateCommandBuffers(gpu.device, &ai, &g.cmd), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    host::check(vkCreateFence(gpu.device, &fi, nullptr, &g.fence), "vkCreateFence");

    compare(g, "B8 as R8 (linear, pitch 40)", unit(kB8, 33, 17, 1, 40, 0xaaff), rr7::kNativeR8, VK_FORMAT_R8_UNORM);
    compare(g, "B8 as R8 (swizzled)", unit(kB8, 32, 16, 6, 0, 0xaaff, false), rr7::kNativeR8, VK_FORMAT_R8_UNORM);
    // Linear A8R8G8B8 copied as it is into B8G8R8A8: as stored with a pitch, and with a remap that moves every channel.
    compare(g, "A8R8G8B8 copied (linear, pitch 132)", unit(kA8R8G8B8, 31, 9, 1, 132), rr7::kNativeArgb, VK_FORMAT_B8G8R8A8_UNORM);
    compare(g, "A8R8G8B8 copied (remap 1b)", unit(kA8R8G8B8, 16, 8, 1, 64, 0xaa1b), rr7::kNativeArgb, VK_FORMAT_B8G8R8A8_UNORM);
    bool bc = gpu.texture_bc;
    for (const VkFormat f : {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK}) {
        VkFormatProperties p{};
        vkGetPhysicalDeviceFormatProperties(gpu.physical, f, &p);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        bc = bc && (p.optimalTilingFeatures & need) == need;
    }
    int result = 0;
    if (!bc) {
        std::printf("skipped: %s has no BC textures it can blit (the renderer decodes DXT to RGBA8 there)\n", gpu.name.c_str());
        result = kSkip;
    } else {
        // Sides that aren't multiples of 4, levels down to 1 by 1, a linear top level with a pitch.
        compare(g, "DXT1 as BC1", unit(kDxt1, 36, 20, 6, 80), rr7::kNativeBc, VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
        compare(g, "DXT3 as BC2", unit(kDxt23, 64, 32, 7, 0, kAsStored, false), rr7::kNativeBc, VK_FORMAT_BC2_UNORM_BLOCK);
        compare(g, "DXT5 as BC3", unit(kDxt45, 20, 12, 5, 96), rr7::kNativeBc, VK_FORMAT_BC3_UNORM_BLOCK);
    }
    vkDestroyFence(gpu.device, g.fence, nullptr);
    vkDestroyCommandPool(gpu.device, g.pool, nullptr);
    gpu.destroy();
    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : result;
}
