#define VK_USE_PLATFORM_WAYLAND_KHR
#include "server.h"
#include "quad_vert_spv.h"
#include "quad_frag_spv.h"

#include <fcntl.h>
#include <libdrm/drm_fourcc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <wayland-server-protocol.h>

#define MAX_FRAMES_IN_FLIGHT  2
#define MAX_DESCRIPTORS       2048
#define MAX_PENDING_UPLOADS   64
#define INITIAL_STAGING_BYTES (1ULL * 1024ULL * 1024ULL)
#define STAGING_SHRINK_THRESHOLD (4ULL * 1024ULL * 1024ULL)
#define STAGING_IDLE_FRAMES   180u
#define READBACK_IDLE_NS      (5ULL * 1000000000ULL)
#define SWM_SYNCOBJ_FRAME_BUDGET_NS 2000000ULL /* 2ms total per-frame acquire wait budget */
#define SWM_VK_WAIT_TIMEOUT_NS 2000000000ULL /* 2 seconds */

/* Deferred DMA-BUF wl_buffer.release entry (drained after frame fence signals) */
struct swm_vk_buf_release {
    struct wl_resource *buf_res;
    struct wl_listener destroy_listener;
    struct swm_syncobj_release *syncobj_rel;
    struct swm_vk_buf_release *next;
    struct swm_vk_buf_release **head_ptr;
};

struct swm_vk_shm_upload {
    VkImage dst_image;
    VkDeviceSize src_offset;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    bool is_partial;
};

struct swm_push_constants {
    float rect[4];      /* x, y, w, h in physical px */
    float viewport[2];  /* width, height in physical px */
    float radius_bw[2]; /* corner radius, border width */
    float color[4];     /* RGBA */
    float uv_rect[4];   /* u0, v0, du, dv (CSD window_geometry crop & Y_INVERT) */
    uint32_t mode;      /* 0 = textured surface, 1 = SDF rect/ring */
    uint32_t opaque;    /* 1 = force alpha=1.0 */
    uint32_t pad0;
    uint32_t pad1;
};

struct swm_vk_texture {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkDescriptorSet desc_set;
    uint32_t width;
    uint32_t height;
    VkFormat format;
    bool is_dmabuf;
    bool initialized;
    bool needs_initial_layout;
    uint64_t last_barrier_frame_seq;
    uint32_t retire_fence_mask;
    struct swm_vk_texture *retire_next;
};

#define SWM_VK_MAX_EXTRA_TARGETS 3

struct swm_vk_drm_target {
    bool active;
    VkExtent2D extent;
    uint32_t fb_count;
    VkImage images[4];
    VkDeviceMemory mems[4];
    VkImageView views[4];
    VkFramebuffer framebuffers[4];
    bool img_initialized[4];
    VkCommandBuffer cmd_bufs[MAX_FRAMES_IN_FLIGHT];
    VkFence in_flight[MAX_FRAMES_IN_FLIGHT];
    uint32_t frame_idx;
};

struct swm_vk {
    struct swm_server *server;
    bool device_lost;

    VkInstance instance;
    VkPhysicalDevice phys_dev;
    VkDevice device;
    uint32_t gfx_family;
    VkQueue gfx_queue;

    bool is_drm;
    bool has_dmabuf_ext;
    bool has_drm_mod_ext;
    bool has_foreign_queue_ext;
    bool has_ext_sem_fd_ext;
    bool drm_sync_submit;
    PFN_vkGetMemoryFdPropertiesKHR get_mem_fd_props;
    PFN_vkGetSemaphoreFdKHR get_sem_fd;

    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat swap_format;
    VkExtent2D swap_extent;
    uint32_t swap_img_count;
    VkImage *swap_images;
    VkDeviceMemory *drm_fb_mems;
    VkImageView *swap_views;
    VkFramebuffer *framebuffers;

    VkRenderPass render_pass;
    VkDescriptorSetLayout desc_layout;
    VkDescriptorPool desc_pool;
    VkPipelineLayout pipe_layout;
    VkPipeline pipeline;
    VkPipeline pipeline_opaque;
    VkPipeline bound_pipeline;
    VkSampler sampler;

    VkCommandPool cmd_pool;
    VkCommandBuffer cmd_bufs[MAX_FRAMES_IN_FLIGHT];
    VkSemaphore img_avail[MAX_FRAMES_IN_FLIGHT];
    VkSemaphore render_done[MAX_FRAMES_IN_FLIGHT];
    VkSemaphore drm_sync_sem[MAX_FRAMES_IN_FLIGHT];
    VkFence in_flight[MAX_FRAMES_IN_FLIGHT];
    uint32_t frame_idx;

    /* 1x1 white fallback texture for SDF-only draws */
    struct swm_vk_texture *dummy_tex;

    /* Cached hotkey help overlay texture & software fallback cursor */
    struct swm_vk_texture *overlay_tex;
    struct swm_vk_texture *cursor_tex;

    /* Deferred texture & DMA-BUF buffer-release rings (drained after fence wait) */
    struct swm_vk_texture *retire_ring[MAX_FRAMES_IN_FLIGHT];
    struct swm_vk_buf_release *release_ring[MAX_FRAMES_IN_FLIGHT];

    /* Reusable per-frame persistently-mapped staging ring for async wl_shm uploads */
    VkBuffer staging_buf[MAX_FRAMES_IN_FLIGHT];
    VkDeviceMemory staging_mem[MAX_FRAMES_IN_FLIGHT];
    void *staging_ptr[MAX_FRAMES_IN_FLIGHT];
    VkDeviceSize staging_cap[MAX_FRAMES_IN_FLIGHT];
    VkDeviceSize staging_used[MAX_FRAMES_IN_FLIGHT];
    bool staging_used_in_frame[MAX_FRAMES_IN_FLIGHT];
    uint32_t staging_idle_frames[MAX_FRAMES_IN_FLIGHT];

    /* Simultaneous Multi-CRTC extra scanout targets sharing this single VkDevice */
    struct swm_vk_drm_target extra_targets[SWM_VK_MAX_EXTRA_TARGETS];

    struct swm_vk_shm_upload pending_uploads[MAX_PENDING_UPLOADS];
    uint32_t pending_upload_count;
    bool frame_fence_waited;
    uint64_t barrier_frame_seq;

    bool need_recreate;
    uint32_t target_w;
    uint32_t target_h;

    /* Screencopy readback & DRM scanout foreign-queue state */
    bool swap_can_transfer_src;
    bool has_rendered_frame;
    bool swap_img_initialized[4];
    uint32_t last_rendered_img_idx;
    uint32_t last_rendered_frame_idx;
    VkBuffer readback_buf;
    VkDeviceMemory readback_mem;
    void *readback_ptr;
    VkDeviceSize readback_cap;
    bool readback_coherent;
    uint64_t readback_last_used_ns;
};

/* ---------- Vulkan Helpers ---------- */

static void vk_handle_error(struct swm_vk *vk, VkResult res, const char *op) {
    if (!vk || res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) return;
    if (res == VK_TIMEOUT) {
        if (vk->server) vk->server->diag_vk_timeouts++;
        swm_log(SWM_LOG_WARN, "vk", "%s timed out after 2000ms", op);
    } else if (res == VK_ERROR_DEVICE_LOST) {
        if (!vk->device_lost) {
            vk->device_lost = true;
            if (vk->server) {
                vk->server->diag_vk_device_lost++;
                vk->server->fatal_exit_code = 1;
                vk->server->running = false;
                if (vk->server->display) {
                    wl_display_terminate(vk->server->display);
                }
            }
            swm_log(SWM_LOG_ERROR, "vk",
                    "%s returned VK_ERROR_DEVICE_LOST; requesting clean compositor shutdown", op);
        }
    } else if (res == VK_ERROR_SURFACE_LOST_KHR) {
        vk->need_recreate = true;
        swm_log(SWM_LOG_WARN, "vk",
                "%s returned VK_ERROR_SURFACE_LOST_KHR; marking swapchain for recreate", op);
    } else if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        vk->need_recreate = true;
        swm_log(SWM_LOG_DEBUG, "vk", "%s returned VK_ERROR_OUT_OF_DATE_KHR", op);
    } else {
        swm_log(SWM_LOG_WARN, "vk", "%s failed (VkResult=%d)", op, (int)res);
    }
}

void swm_vk_set_server(struct swm_vk *vk, struct swm_server *s) {
    if (vk) vk->server = s;
}

static uint32_t find_mem_type(VkPhysicalDevice pd, uint32_t type_bits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return UINT32_MAX;
}

static VkCommandBuffer begin_oneshot_cmd(struct swm_vk *vk) {
    if (!vk || !vk->device || !vk->cmd_pool || vk->device_lost) return VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkResult ar = vkAllocateCommandBuffers(vk->device, &ai, &cmd);
    if (ar != VK_SUCCESS || cmd == VK_NULL_HANDLE) {
        vk_handle_error(vk, ar, "vkAllocateCommandBuffers(oneshot)");
        return VK_NULL_HANDLE;
    }
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VkResult br = vkBeginCommandBuffer(cmd, &bi);
    if (br != VK_SUCCESS) {
        vk_handle_error(vk, br, "vkBeginCommandBuffer(oneshot)");
        vkFreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
        return VK_NULL_HANDLE;
    }
    return cmd;
}

static bool end_oneshot_cmd(struct swm_vk *vk, VkCommandBuffer cmd) {
    if (!vk || !vk->device || cmd == VK_NULL_HANDLE) return false;
    bool ok = true;
    VkResult er = vkEndCommandBuffer(cmd);
    if (er != VK_SUCCESS) {
        vk_handle_error(vk, er, "vkEndCommandBuffer(oneshot)");
        ok = false;
    } else {
        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &cmd,
        };
        VkResult sub = vkQueueSubmit(vk->gfx_queue, 1, &si, VK_NULL_HANDLE);
        if (sub != VK_SUCCESS) {
            vk_handle_error(vk, sub, "vkQueueSubmit(oneshot)");
            ok = false;
        } else {
            VkResult wi = vkQueueWaitIdle(vk->gfx_queue);
            if (wi != VK_SUCCESS) {
                vk_handle_error(vk, wi, "vkQueueWaitIdle(oneshot)");
                ok = false;
            }
        }
    }
    vkFreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
    return ok;
}

static void transition_image(VkCommandBuffer cmd, VkImage img,
                             VkImageLayout old_l, VkImageLayout new_l,
                             VkAccessFlags src_acc, VkAccessFlags dst_acc,
                             VkPipelineStageFlags src_stg, VkPipelineStageFlags dst_stg) {
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = src_acc,
        .dstAccessMask = dst_acc,
        .oldLayout = old_l,
        .newLayout = new_l,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd, src_stg, dst_stg, 0, 0, NULL, 0, NULL, 1, &b);
}

static bool ensure_staging_slot(struct swm_vk *vk, uint32_t fi, VkDeviceSize size) {
    if (vk->staging_cap[fi] >= size && vk->staging_buf[fi] != VK_NULL_HANDLE && vk->staging_ptr[fi]) {
        return true;
    }
    VkDeviceSize alloc_sz = size > INITIAL_STAGING_BYTES ? size : INITIAL_STAGING_BYTES;
    if (vk->staging_ptr[fi]) {
        vkUnmapMemory(vk->device, vk->staging_mem[fi]);
        vk->staging_ptr[fi] = NULL;
    }
    if (vk->staging_buf[fi]) vkDestroyBuffer(vk->device, vk->staging_buf[fi], NULL);
    if (vk->staging_mem[fi]) vkFreeMemory(vk->device, vk->staging_mem[fi], NULL);
    vk->staging_buf[fi] = VK_NULL_HANDLE;
    vk->staging_mem[fi] = VK_NULL_HANDLE;
    vk->staging_cap[fi] = 0;
    vk->staging_used[fi] = 0;

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = alloc_sz,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vkCreateBuffer(vk->device, &bci, NULL, &vk->staging_buf[fi]) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(vk->device, vk->staging_buf[fi], &mr);
    uint32_t mtype = find_mem_type(vk->phys_dev, mr.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mtype == UINT32_MAX) return false;

    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mtype,
    };
    if (vkAllocateMemory(vk->device, &mai, NULL, &vk->staging_mem[fi]) != VK_SUCCESS) {
        return false;
    }
    vkBindBufferMemory(vk->device, vk->staging_buf[fi], vk->staging_mem[fi], 0);
    if (vkMapMemory(vk->device, vk->staging_mem[fi], 0, VK_WHOLE_SIZE, 0,
                    &vk->staging_ptr[fi]) != VK_SUCCESS) {
        vk->staging_ptr[fi] = NULL;
        return false;
    }
    vk->staging_cap[fi] = alloc_sz;
    return true;
}

static void record_pending_shm_uploads(VkCommandBuffer cmd, struct swm_vk *vk, uint32_t fi) {
    if (vk->pending_upload_count == 0 || !vk->staging_buf[fi]) return;
    for (uint32_t i = 0; i < vk->pending_upload_count; i++) {
        const struct swm_vk_shm_upload *u = &vk->pending_uploads[i];
        /* Preserve prior image contents on partial damage updates (GP3) and enforce
         * WAR dependency against prior frame's fragment shader reads (GP10). */
        if (u->is_partial) {
            transition_image(cmd, u->dst_image,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT);
        } else {
            transition_image(cmd, u->dst_image,
                             VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             0, VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
        VkBufferImageCopy region = {
            .bufferOffset = u->src_offset,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)u->x, (int32_t)u->y, 0 },
            .imageExtent = { u->width, u->height, 1 },
        };
        vkCmdCopyBufferToImage(cmd, vk->staging_buf[fi], u->dst_image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        transition_image(cmd, u->dst_image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }
    vk->pending_upload_count = 0;
    vk->staging_used[fi] = 0;
}

static bool flush_pending_uploads_sync(struct swm_vk *vk, uint32_t fi) {
    if (vk->pending_upload_count == 0) return true;
    VkCommandBuffer cmd = begin_oneshot_cmd(vk);
    if (cmd == VK_NULL_HANDLE) return false;
    record_pending_shm_uploads(cmd, vk, fi);
    return end_oneshot_cmd(vk, cmd);
}

static VkDescriptorSet alloc_tex_descriptor(struct swm_vk *vk, VkImageView view) {
    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = vk->desc_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &vk->desc_layout,
    };
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vk->device, &ai, &ds) != VK_SUCCESS) {
        swm_log(SWM_LOG_WARN, "vk", "descriptor pool exhausted (MAX_DESCRIPTORS=%d)", MAX_DESCRIPTORS);
        return VK_NULL_HANDLE;
    }
    VkDescriptorImageInfo ii = {
        .sampler = vk->sampler,
        .imageView = view,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &ii,
    };
    vkUpdateDescriptorSets(vk->device, 1, &w, 0, NULL);
    return ds;
}

/* Only call when guaranteed unused by GPU (after fence wait or vkDeviceWaitIdle) */
static void destroy_texture_now(struct swm_vk *vk, struct swm_vk_texture *tex) {
    if (!vk || !tex) return;
    if (tex->desc_set) vkFreeDescriptorSets(vk->device, vk->desc_pool, 1, &tex->desc_set);
    if (tex->view) vkDestroyImageView(vk->device, tex->view, NULL);
    if (tex->image) vkDestroyImage(vk->device, tex->image, NULL);
    if (tex->memory) vkFreeMemory(vk->device, tex->memory, NULL);
    free(tex);
}

static void drain_retired_textures(struct swm_vk *vk, uint32_t slot) {
    struct swm_vk_texture *cur = vk->retire_ring[slot];
    vk->retire_ring[slot] = NULL;
    while (cur) {
        struct swm_vk_texture *next = cur->retire_next;
        destroy_texture_now(vk, cur);
        cur = next;
    }
}

static bool extra_targets_all_idle(const struct swm_vk *vk) {
    if (!vk || !vk->device) return true;
    for (int i = 0; i < SWM_VK_MAX_EXTRA_TARGETS; i++) {
        const struct swm_vk_drm_target *t = &vk->extra_targets[i];
        if (!t->active) continue;
        for (int f = 0; f < MAX_FRAMES_IN_FLIGHT; f++) {
            if (t->in_flight[f] != VK_NULL_HANDLE &&
                vkGetFenceStatus(vk->device, t->in_flight[f]) != VK_SUCCESS) {
                return false;
            }
        }
    }
    return true;
}

static void drain_retired_textures_checked(struct swm_vk *vk, uint32_t slot,
                                           uint32_t signaled_mask, bool extra_idle) {
    struct swm_vk_texture *cur = vk->retire_ring[slot];
    vk->retire_ring[slot] = NULL;
    struct swm_vk_texture *keep_head = NULL;
    struct swm_vk_texture *keep_tail = NULL;
    while (cur) {
        struct swm_vk_texture *next = cur->retire_next;
        cur->retire_next = NULL;
        if (swm_vk_retire_should_destroy(&cur->retire_fence_mask, signaled_mask, extra_idle)) {
            destroy_texture_now(vk, cur);
        } else {
            if (keep_tail) {
                keep_tail->retire_next = cur;
            } else {
                keep_head = cur;
            }
            keep_tail = cur;
        }
        cur = next;
    }
    vk->retire_ring[slot] = keep_head;
}

static void purge_pending_uploads_for_image(struct swm_vk *vk, VkImage image) {
    if (!vk || image == VK_NULL_HANDLE || vk->pending_upload_count == 0) return;
    uint32_t dst = 0;
    for (uint32_t i = 0; i < vk->pending_upload_count; i++) {
        if (vk->pending_uploads[i].dst_image != image) {
            if (dst != i) {
                vk->pending_uploads[dst] = vk->pending_uploads[i];
            }
            dst++;
        }
    }
    vk->pending_upload_count = dst;
    if (dst == 0) {
        vk->staging_used[vk->frame_idx % MAX_FRAMES_IN_FLIGHT] = 0;
    }
}

static void on_deferred_buf_destroy(struct wl_listener *listener, void *data) {
    struct swm_vk_buf_release *entry = wl_container_of(listener, entry, destroy_listener);
    (void)data;
    wl_list_remove(&entry->destroy_listener.link);
    wl_list_init(&entry->destroy_listener.link);
    entry->buf_res = NULL;
}

static void drain_deferred_releases(struct swm_vk *vk, uint32_t slot) {
    struct swm_vk_buf_release *cur = vk->release_ring[slot];
    vk->release_ring[slot] = NULL;
    while (cur) {
        struct swm_vk_buf_release *next = cur->next;
        if (cur->buf_res) {
            wl_list_remove(&cur->destroy_listener.link);
            wl_buffer_send_release(cur->buf_res);
            cur->buf_res = NULL;
        }
        if (cur->syncobj_rel) {
            swm_syncobj_release_signal_and_free(cur->syncobj_rel);
            cur->syncobj_rel = NULL;
        }
        free(cur);
        cur = next;
    }
}

bool swm_vk_defer_buffer_release_ex(struct swm_vk *vk, struct wl_resource *buf_res,
                                    struct swm_syncobj_release *syncobj_rel) {
    if (!vk || (!buf_res && !syncobj_rel) || !vk->device || !vk->has_rendered_frame) return false;
    struct swm_vk_buf_release *entry = calloc(1, sizeof(*entry));
    if (!entry) return false;
    /* Bind release to the most recently submitted frame that could still sample buf_res */
    uint32_t slot = vk->last_rendered_frame_idx % MAX_FRAMES_IN_FLIGHT;
    entry->buf_res = buf_res;
    entry->syncobj_rel = syncobj_rel;
    if (buf_res) {
        entry->destroy_listener.notify = on_deferred_buf_destroy;
        wl_resource_add_destroy_listener(buf_res, &entry->destroy_listener);
    } else {
        wl_list_init(&entry->destroy_listener.link);
    }
    entry->head_ptr = &vk->release_ring[slot];
    entry->next = vk->release_ring[slot];
    vk->release_ring[slot] = entry;
    return true;
}

bool swm_vk_defer_buffer_release(struct swm_vk *vk, struct wl_resource *buf_res) {
    return swm_vk_defer_buffer_release_ex(vk, buf_res, NULL);
}

bool swm_vk_has_pending_releases(const struct swm_vk *vk) {
    if (!vk || !vk->device) return false;
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (vk->release_ring[i] || vk->retire_ring[i]) return true;
    }
    return false;
}

void swm_vk_poll_releases(struct swm_vk *vk) {
    if (!vk || !vk->device) return;
    bool extra_idle = extra_targets_all_idle(vk);
    uint32_t signaled_mask = 0u;
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (vk->in_flight[i] != VK_NULL_HANDLE &&
            vkGetFenceStatus(vk->device, vk->in_flight[i]) == VK_SUCCESS) {
            signaled_mask |= (1u << i);
        }
    }
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (vk->retire_ring[i]) {
            drain_retired_textures_checked(vk, i, signaled_mask, extra_idle);
        }
        if (vk->release_ring[i] && extra_idle && ((signaled_mask & (1u << i)) != 0u)) {
            drain_deferred_releases(vk, i);
        }
    }
}

void swm_vk_reclaim_idle_memory(struct swm_vk *vk, uint64_t now_ns) {
    if (!vk || !vk->device || vk->device_lost) return;

    /* Free oversized idle screencopy readback buffer once idle past threshold */
    if (vk->readback_buf != VK_NULL_HANDLE &&
        now_ns >= vk->readback_last_used_ns &&
        (now_ns - vk->readback_last_used_ns) >= READBACK_IDLE_NS) {
        swm_log(SWM_LOG_DEBUG, "vk", "reclaiming idle readback buffer (%llu KiB)",
                (unsigned long long)(vk->readback_cap / 1024ULL));
        if (vk->readback_ptr) {
            vkUnmapMemory(vk->device, vk->readback_mem);
            vk->readback_ptr = NULL;
        }
        vkDestroyBuffer(vk->device, vk->readback_buf, NULL);
        if (vk->readback_mem) vkFreeMemory(vk->device, vk->readback_mem, NULL);
        vk->readback_buf = VK_NULL_HANDLE;
        vk->readback_mem = VK_NULL_HANDLE;
        vk->readback_cap = 0;
    }

    /* Shrink/free oversized idle staging ring buffers after STAGING_IDLE_FRAMES */
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (vk->staging_buf[i] == VK_NULL_HANDLE || vk->staging_cap[i] <= STAGING_SHRINK_THRESHOLD) {
            continue;
        }
        if (vk->staging_used[i] > 0 || vk->staging_used_in_frame[i]) {
            vk->staging_idle_frames[i] = 0;
            continue;
        }
        if (vk->staging_idle_frames[i] >= STAGING_IDLE_FRAMES &&
            vkGetFenceStatus(vk->device, vk->in_flight[i]) == VK_SUCCESS) {
            swm_log(SWM_LOG_DEBUG, "vk", "reclaiming oversized idle staging[%u] (%llu KiB)",
                    i, (unsigned long long)(vk->staging_cap[i] / 1024ULL));
            if (vk->staging_ptr[i]) {
                vkUnmapMemory(vk->device, vk->staging_mem[i]);
                vk->staging_ptr[i] = NULL;
            }
            vkDestroyBuffer(vk->device, vk->staging_buf[i], NULL);
            if (vk->staging_mem[i]) vkFreeMemory(vk->device, vk->staging_mem[i], NULL);
            vk->staging_buf[i] = VK_NULL_HANDLE;
            vk->staging_mem[i] = VK_NULL_HANDLE;
            vk->staging_cap[i] = 0;
            vk->staging_idle_frames[i] = 0;
        }
    }
}

void swm_vk_wait_last_drm_frame(struct swm_vk *vk) {
    if (!vk || !vk->device || !vk->is_drm || !vk->has_rendered_frame || vk->device_lost) return;
    uint32_t slot = vk->last_rendered_frame_idx % MAX_FRAMES_IN_FLIGHT;
    VkResult wr = vkWaitForFences(vk->device, 1, &vk->in_flight[slot], VK_TRUE, SWM_VK_WAIT_TIMEOUT_NS);
    if (wr != VK_SUCCESS) {
        vk_handle_error(vk, wr, "vkWaitForFences(last_drm_frame)");
        return;
    }
    swm_vk_poll_releases(vk);
}

static bool prepare_frame_slot(struct swm_vk *vk) {
    if (!vk || !vk->device || vk->device_lost) return false;
    uint32_t fi = vk->frame_idx;
    if (!vk->frame_fence_waited) {
        VkResult wr = vkWaitForFences(vk->device, 1, &vk->in_flight[fi], VK_TRUE, SWM_VK_WAIT_TIMEOUT_NS);
        if (wr != VK_SUCCESS) {
            vk_handle_error(vk, wr, "vkWaitForFences(frame_slot)");
            return false;
        }
        if (!vk->staging_used_in_frame[fi] && vk->staging_cap[fi] > STAGING_SHRINK_THRESHOLD) {
            vk->staging_idle_frames[fi]++;
        } else {
            vk->staging_idle_frames[fi] = 0;
        }
        vk->staging_used_in_frame[fi] = false;
        vk->staging_used[fi] = 0;
        vk->frame_fence_waited = true;
    }
    swm_vk_poll_releases(vk);
    swm_vk_reclaim_idle_memory(vk, swm_now_ns());
    return true;
}

void swm_vk_retire_texture(struct swm_vk *vk, struct swm_vk_texture *tex) {
    if (!vk || !tex) return;
    /* Drop any queued SHM staging copies targeting this image before it can ever be freed */
    purge_pending_uploads_for_image(vk, tex->image);
    if (!vk->device) {
        free(tex);
        return;
    }

    bool extra_idle = extra_targets_all_idle(vk);
    uint32_t busy_mask = 0u;
    if (vk->has_rendered_frame) {
        for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
            if (vk->in_flight[i] != VK_NULL_HANDLE &&
                vkGetFenceStatus(vk->device, vk->in_flight[i]) != VK_SUCCESS) {
                busy_mask |= (1u << i);
            }
        }
    }

    if (busy_mask == 0u && extra_idle) {
        destroy_texture_now(vk, tex);
        return;
    }

    /* Defer destruction until every unsignaled frame fence that may sample tex completes */
    uint32_t last_idx = vk->has_rendered_frame ? vk->last_rendered_frame_idx : vk->frame_idx;
    uint32_t slot = swm_vk_retire_pick_slot(busy_mask, last_idx, MAX_FRAMES_IN_FLIGHT);
    tex->retire_fence_mask = busy_mask;
    tex->retire_next = vk->retire_ring[slot];
    vk->retire_ring[slot] = tex;
    if (vk->server) {
        swm_pacing_schedule_release_poll(vk->server, true);
    }
}

/* ---------- Swapchain Management ---------- */

static void destroy_swapchain(struct swm_vk *vk) {
    for (uint32_t i = 0; i < vk->swap_img_count; i++) {
        if (vk->framebuffers && vk->framebuffers[i])
            vkDestroyFramebuffer(vk->device, vk->framebuffers[i], NULL);
        if (vk->swap_views && vk->swap_views[i])
            vkDestroyImageView(vk->device, vk->swap_views[i], NULL);
        if (vk->is_drm) {
            if (vk->swap_images && vk->swap_images[i])
                vkDestroyImage(vk->device, vk->swap_images[i], NULL);
            if (vk->drm_fb_mems && vk->drm_fb_mems[i])
                vkFreeMemory(vk->device, vk->drm_fb_mems[i], NULL);
        }
    }
    free(vk->framebuffers); vk->framebuffers = NULL;
    free(vk->swap_views);   vk->swap_views = NULL;
    free(vk->swap_images);  vk->swap_images = NULL;
    free(vk->drm_fb_mems);  vk->drm_fb_mems = NULL;
    vk->swap_img_count = 0;
    vk->has_rendered_frame = false;
    if (vk->swapchain) {
        vkDestroySwapchainKHR(vk->device, vk->swapchain, NULL);
        vk->swapchain = VK_NULL_HANDLE;
    }
}

static bool create_render_pass(struct swm_vk *vk, VkImageLayout final_layout) {
    if (vk->render_pass) return true;
    VkAttachmentDescription att = {
        .format = vk->swap_format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = final_layout,
    };
    VkAttachmentReference ref = { .attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &ref,
    };
    VkSubpassDependency dep = {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    };
    VkRenderPassCreateInfo rpi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &att,
        .subpassCount = 1,
        .pSubpasses = &sub,
        .dependencyCount = 1,
        .pDependencies = &dep,
    };
    return vkCreateRenderPass(vk->device, &rpi, NULL, &vk->render_pass) == VK_SUCCESS;
}

static bool create_swapchain(struct swm_vk *vk, uint32_t width, uint32_t height) {
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->phys_dev, vk->surface, &caps) != VK_SUCCESS) {
        return false;
    }

    uint32_t fmt_cnt = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->phys_dev, vk->surface, &fmt_cnt, NULL);
    if (fmt_cnt == 0) return false;
    VkSurfaceFormatKHR *fmts = calloc(fmt_cnt, sizeof(*fmts));
    if (!fmts) return false;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->phys_dev, vk->surface, &fmt_cnt, fmts);

    VkSurfaceFormatKHR chosen = fmts[0];
    for (uint32_t i = 0; i < fmt_cnt; i++) {
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM &&
            fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = fmts[i];
            break;
        }
    }
    free(fmts);
    vk->swap_format = chosen.format;

    VkExtent2D ext = { width, height };
    if (caps.currentExtent.width != UINT32_MAX) {
        ext = caps.currentExtent;
    } else {
        if (ext.width < caps.minImageExtent.width) ext.width = caps.minImageExtent.width;
        if (ext.width > caps.maxImageExtent.width) ext.width = caps.maxImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    if (ext.width == 0 || ext.height == 0) return false;
    vk->swap_extent = ext;

    uint32_t img_cnt = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && img_cnt > caps.maxImageCount) {
        img_cnt = caps.maxImageCount;
    }

    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    if (getenv("SWM_VK_MAILBOX") != NULL) {
        uint32_t pm_cnt = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(vk->phys_dev, vk->surface, &pm_cnt, NULL);
        if (pm_cnt > 0) {
            VkPresentModeKHR *pms = calloc(pm_cnt, sizeof(*pms));
            if (pms) {
                vkGetPhysicalDeviceSurfacePresentModesKHR(vk->phys_dev, vk->surface, &pm_cnt, pms);
                for (uint32_t i = 0; i < pm_cnt; i++) {
                    if (pms[i] == VK_PRESENT_MODE_MAILBOX_KHR) {
                        present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
                        break;
                    }
                }
                free(pms);
            }
        }
    }

    VkImageUsageFlags swap_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    vk->swap_can_transfer_src = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (vk->swap_can_transfer_src) {
        swap_usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }

    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = vk->surface,
        .minImageCount = img_cnt,
        .imageFormat = chosen.format,
        .imageColorSpace = chosen.colorSpace,
        .imageExtent = ext,
        .imageArrayLayers = 1,
        .imageUsage = swap_usage,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = present_mode,
        .clipped = VK_TRUE,
    };
    if (vkCreateSwapchainKHR(vk->device, &sci, NULL, &vk->swapchain) != VK_SUCCESS) {
        return false;
    }

    vkGetSwapchainImagesKHR(vk->device, vk->swapchain, &vk->swap_img_count, NULL);
    vk->swap_images = calloc(vk->swap_img_count, sizeof(VkImage));
    vk->swap_views = calloc(vk->swap_img_count, sizeof(VkImageView));
    vk->framebuffers = calloc(vk->swap_img_count, sizeof(VkFramebuffer));
    if (!vk->swap_images || !vk->swap_views || !vk->framebuffers) return false;
    vkGetSwapchainImagesKHR(vk->device, vk->swapchain, &vk->swap_img_count, vk->swap_images);

    if (!create_render_pass(vk, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)) {
        return false;
    }

    for (uint32_t i = 0; i < vk->swap_img_count; i++) {
        VkImageViewCreateInfo ivci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = vk->swap_images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = vk->swap_format,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        if (vkCreateImageView(vk->device, &ivci, NULL, &vk->swap_views[i]) != VK_SUCCESS) {
            return false;
        }
        VkFramebufferCreateInfo fbci = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = vk->render_pass,
            .attachmentCount = 1,
            .pAttachments = &vk->swap_views[i],
            .width = ext.width,
            .height = ext.height,
            .layers = 1,
        };
        if (vkCreateFramebuffer(vk->device, &fbci, NULL, &vk->framebuffers[i]) != VK_SUCCESS) {
            return false;
        }
    }
    return true;
}

static VkShaderModule create_shader_module(VkDevice dev, const unsigned char *bytes, unsigned int len) {
    uint32_t *aligned = malloc(len);
    if (!aligned) return VK_NULL_HANDLE;
    memcpy(aligned, bytes, len);
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = len,
        .pCode = aligned,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    vkCreateShaderModule(dev, &ci, NULL, &mod);
    free(aligned);
    return mod;
}

static bool create_pipeline(struct swm_vk *vk) {
    VkDescriptorSetLayoutBinding bind = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &bind,
    };
    if (vkCreateDescriptorSetLayout(vk->device, &dslci, NULL, &vk->desc_layout) != VK_SUCCESS) {
        return false;
    }

    VkDescriptorPoolSize dps = {
        .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = MAX_DESCRIPTORS,
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = MAX_DESCRIPTORS,
        .poolSizeCount = 1,
        .pPoolSizes = &dps,
    };
    if (vkCreateDescriptorPool(vk->device, &dpci, NULL, &vk->desc_pool) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0,
        .size = sizeof(struct swm_push_constants),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &vk->desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (vkCreatePipelineLayout(vk->device, &plci, NULL, &vk->pipe_layout) != VK_SUCCESS) {
        return false;
    }

    VkShaderModule vs = create_shader_module(vk->device, quad_vert_spv, quad_vert_spv_len);
    VkShaderModule fs = create_shader_module(vk->device, quad_frag_spv, quad_frag_spv_len);
    if (!vs || !fs) return false;

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    /* Premultiplied alpha blending */
    VkPipelineColorBlendAttachmentState cba_blend = {
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &cba_blend,
    };
    /* Non-blending opaque fast path (skips ROP read-modify-write for opaque unrounded draws) */
    VkPipelineColorBlendAttachmentState cba_opaque = {
        .blendEnable = VK_FALSE,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb_opaque = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &cba_opaque,
    };
    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = dyn_states,
    };

    VkGraphicsPipelineCreateInfo gpci_base = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pColorBlendState = &cb_blend,
        .pDynamicState = &dyn,
        .layout = vk->pipe_layout,
        .renderPass = vk->render_pass,
        .subpass = 0,
    };
    VkGraphicsPipelineCreateInfo gpcis[2] = { gpci_base, gpci_base };
    gpcis[1].pColorBlendState = &cb_opaque;
    VkPipeline pipes[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkResult res = vkCreateGraphicsPipelines(vk->device, VK_NULL_HANDLE, 2, gpcis, NULL, pipes);
    vkDestroyShaderModule(vk->device, vs, NULL);
    vkDestroyShaderModule(vk->device, fs, NULL);
    if (res != VK_SUCCESS) {
        if (pipes[0]) vkDestroyPipeline(vk->device, pipes[0], NULL);
        if (pipes[1]) vkDestroyPipeline(vk->device, pipes[1], NULL);
        return false;
    }
    vk->pipeline = pipes[0];
    vk->pipeline_opaque = pipes[1];
    return true;
}

static bool has_device_ext(VkPhysicalDevice pd, const char *name) {
    uint32_t cnt = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &cnt, NULL);
    if (cnt == 0) return false;
    VkExtensionProperties *exts = calloc(cnt, sizeof(*exts));
    if (!exts) return false;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &cnt, exts);
    bool found = false;
    for (uint32_t i = 0; i < cnt; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) {
            found = true;
            break;
        }
    }
    free(exts);
    return found;
}

/* ---------- Texture Creation / Upload / DMA-BUF Import ---------- */

static struct swm_vk_texture *create_2d_texture(struct swm_vk *vk, uint32_t w, uint32_t h, VkFormat fmt) {
    struct swm_vk_texture *tex = calloc(1, sizeof(*tex));
    if (!tex) return NULL;
    tex->width = w;
    tex->height = h;
    tex->format = fmt;

    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt,
        .extent = { w, h, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(vk->device, &ici, NULL, &tex->image) != VK_SUCCESS) {
        free(tex);
        return NULL;
    }
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(vk->device, tex->image, &mr);
    uint32_t mtype = find_mem_type(vk->phys_dev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mtype == UINT32_MAX) {
        destroy_texture_now(vk, tex);
        return NULL;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mtype,
    };
    if (vkAllocateMemory(vk->device, &mai, NULL, &tex->memory) != VK_SUCCESS) {
        destroy_texture_now(vk, tex);
        return NULL;
    }
    vkBindImageMemory(vk->device, tex->image, tex->memory, 0);

    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = tex->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    if (vkCreateImageView(vk->device, &ivci, NULL, &tex->view) != VK_SUCCESS) {
        destroy_texture_now(vk, tex);
        return NULL;
    }
    tex->desc_set = alloc_tex_descriptor(vk, tex->view);
    if (!tex->desc_set) {
        destroy_texture_now(vk, tex);
        return NULL;
    }
    return tex;
}

bool swm_vk_upload_shm(struct swm_vk *vk, struct swm_surface *surf,
                       const void *pixels, uint32_t width, uint32_t height,
                       uint32_t stride, uint32_t shm_format,
                       int32_t dmg_x, int32_t dmg_y, int32_t dmg_w, int32_t dmg_h,
                       bool full_damage) {
    (void)shm_format;
    if (!vk || !surf || !pixels || width == 0 || height == 0 ||
        width > SWM_MAX_BUFFER_DIM || height > SWM_MAX_BUFFER_DIM) {
        return false;
    }
    uint64_t full_row_bytes64 = (uint64_t)width * 4ULL;
    if ((uint64_t)stride < full_row_bytes64 || (stride & 3u) != 0u) {
        return false;
    }

    VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;

    if (surf->vk_tex && (!surf->vk_tex_owned || surf->vk_tex->is_dmabuf ||
                         surf->vk_tex->width != width ||
                         surf->vk_tex->height != height)) {
        if (surf->vk_tex_owned) {
            swm_vk_retire_texture(vk, surf->vk_tex);
        }
        surf->vk_tex = NULL;
        surf->vk_tex_owned = false;
    }
    bool newly_created = false;
    if (!surf->vk_tex) {
        surf->vk_tex = create_2d_texture(vk, width, height, fmt);
        if (!surf->vk_tex) return false;
        surf->vk_tex_owned = true;
        newly_created = true;
    }

    /* Resolve upload region (full upload for new/uninitialized textures, partial rows/rect on damage) */
    uint32_t ux = 0, uy = 0, uw = width, uh = height;
    bool is_partial = false;
    if (!newly_created && surf->vk_tex->initialized && !full_damage &&
        dmg_w > 0 && dmg_h > 0) {
        int32_t x0 = dmg_x < 0 ? 0 : dmg_x;
        int32_t y0 = dmg_y < 0 ? 0 : dmg_y;
        int64_t x1 = (int64_t)dmg_x + (int64_t)dmg_w;
        int64_t y1 = (int64_t)dmg_y + (int64_t)dmg_h;
        if (x1 > (int64_t)width)  x1 = (int64_t)width;
        if (y1 > (int64_t)height) y1 = (int64_t)height;
        if (x1 > x0 && y1 > y0) {
            ux = (uint32_t)x0;
            uy = (uint32_t)y0;
            uw = (uint32_t)(x1 - x0);
            uh = (uint32_t)(y1 - y0);
            if (ux != 0 || uy != 0 || uw != width || uh != height) {
                is_partial = true;
            }
        }
    }

    /* Wait on 2-frame-old fence for this slot once per frame (zero stall on active GPU frame) */
    if (!prepare_frame_slot(vk)) return false;
    uint32_t fi = vk->frame_idx;

    uint64_t copy_row_bytes64 = (uint64_t)uw * 4ULL;
    VkDeviceSize row_bytes = (VkDeviceSize)copy_row_bytes64;
    VkDeviceSize total_bytes = row_bytes * (VkDeviceSize)uh;

    /* Coalesce repeated full SHM commits to the same surface within a single frame */
    VkDeviceSize dst_offset = 0;
    bool reused_slot = false;
    if (!is_partial) {
        for (uint32_t i = 0; i < vk->pending_upload_count; i++) {
            if (vk->pending_uploads[i].dst_image == surf->vk_tex->image &&
                !vk->pending_uploads[i].is_partial &&
                vk->pending_uploads[i].width == width &&
                vk->pending_uploads[i].height == height) {
                dst_offset = vk->pending_uploads[i].src_offset;
                reused_slot = true;
                break;
            }
        }
    }

    if (!reused_slot) {
        VkDeviceSize staging_used_before = vk->staging_used[fi];
        VkDeviceSize aligned = (staging_used_before + 15ULL) & ~15ULL;
        if (vk->pending_upload_count >= MAX_PENDING_UPLOADS ||
            !vk->staging_ptr[fi] || aligned + total_bytes > vk->staging_cap[fi]) {
            if (vk->pending_upload_count > 0) {
                /* Rare overflow (>staging_cap or >64 distinct SHM uploads in one frame) */
                if (!flush_pending_uploads_sync(vk, fi)) return false;
                aligned = 0;
            }
            VkDeviceSize needed = aligned + total_bytes;
            if (!vk->staging_ptr[fi] || needed > vk->staging_cap[fi]) {
                VkDeviceSize doubled = vk->staging_cap[fi] * 2ULL;
                VkDeviceSize grow_cap = needed > doubled ? needed : doubled;
                if (!ensure_staging_slot(vk, fi, grow_cap)) return false;
            }
        }
        dst_offset = aligned;
        vk->staging_used[fi] = dst_offset + total_bytes;
        vk->pending_uploads[vk->pending_upload_count++] = (struct swm_vk_shm_upload){
            .dst_image = surf->vk_tex->image,
            .src_offset = dst_offset,
            .x = ux,
            .y = uy,
            .width = uw,
            .height = uh,
            .is_partial = is_partial,
        };
    }

    uint8_t *dst = (uint8_t *)vk->staging_ptr[fi] + dst_offset;
    const uint8_t *src = (const uint8_t *)pixels +
                         (size_t)uy * (size_t)stride + (size_t)ux * 4u;
    if (!is_partial && (uint64_t)stride == copy_row_bytes64) {
        memcpy(dst, src, (size_t)total_bytes);
    } else {
        for (uint32_t row = 0; row < uh; row++) {
            memcpy(dst + (size_t)row * (size_t)row_bytes,
                   src + (size_t)row * (size_t)stride,
                   (size_t)row_bytes);
        }
    }
    vk->staging_used_in_frame[fi] = true;
    surf->vk_tex->initialized = true;
    return true;
}

static VkFormat drm_to_vk_format(uint32_t fourcc) {
    switch (fourcc) {
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_XBGR8888:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case DRM_FORMAT_NV12:
        return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    case DRM_FORMAT_P010:
        return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

int swm_vk_get_dmabuf_modifiers(const struct swm_vk *vk, uint32_t fourcc,
                                uint64_t *out_mods, int max_mods) {
    if (!vk || !out_mods || max_mods <= 0) return 0;
    if (!vk->has_drm_mod_ext) {
        out_mods[0] = DRM_FORMAT_MOD_LINEAR;
        return 1;
    }
    VkFormat fmt = drm_to_vk_format(fourcc);
    if (fmt == VK_FORMAT_UNDEFINED) return 0;

    VkDrmFormatModifierPropertiesListEXT list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
    };
    VkFormatProperties2 fp2 = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        .pNext = &list,
    };
    vkGetPhysicalDeviceFormatProperties2(vk->phys_dev, fmt, &fp2);
    if (list.drmFormatModifierCount == 0) {
        out_mods[0] = DRM_FORMAT_MOD_LINEAR;
        return 1;
    }

    VkDrmFormatModifierPropertiesEXT *props = calloc(list.drmFormatModifierCount, sizeof(*props));
    if (!props) {
        out_mods[0] = DRM_FORMAT_MOD_LINEAR;
        return 1;
    }
    list.pDrmFormatModifierProperties = props;
    vkGetPhysicalDeviceFormatProperties2(vk->phys_dev, fmt, &fp2);

    int count = 0;
    for (uint32_t i = 0; i < list.drmFormatModifierCount && count < max_mods; i++) {
        /* Advertise 1..SWM_MAX_DMABUF_PLANES sampleable modifiers confirmed DMA-BUF importable */
        if (props[i].drmFormatModifierPlaneCount < 1 ||
            props[i].drmFormatModifierPlaneCount > SWM_MAX_DMABUF_PLANES ||
            !(props[i].drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
            continue;
        }
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod_q = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
            .drmFormatModifier = props[i].drmFormatModifier,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        VkPhysicalDeviceExternalImageFormatInfo ext_q = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
            .pNext = &mod_q,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        };
        VkPhysicalDeviceImageFormatInfo2 info_q = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = &ext_q,
            .format = fmt,
            .type = VK_IMAGE_TYPE_2D,
            .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        VkExternalImageFormatProperties ext_p = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
        };
        VkImageFormatProperties2 prop_q = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
            .pNext = &ext_p,
        };
        if (vkGetPhysicalDeviceImageFormatProperties2(vk->phys_dev, &info_q, &prop_q) == VK_SUCCESS &&
            (ext_p.externalMemoryProperties.externalMemoryFeatures &
             VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
            out_mods[count++] = props[i].drmFormatModifier;
        }
    }
    free(props);

    if (count == 0) {
        out_mods[0] = DRM_FORMAT_MOD_LINEAR;
        return 1;
    }
    return count;
}

bool swm_vk_import_dmabuf(struct swm_vk *vk, struct swm_surface *surf,
                          struct swm_dmabuf *dma) {
    if (!vk || !surf || !vk->has_dmabuf_ext || !dma ||
        dma->n_planes < 1 || dma->n_planes > SWM_MAX_DMABUF_PLANES || dma->fds[0] < 0) {
        return false;
    }
    VkFormat fmt = drm_to_vk_format(dma->format);
    if (fmt == VK_FORMAT_UNDEFINED) return false;
    /* Sampling YUV planar formats directly without a VkSamplerYcbcrConversion requires
     * dedicated YCbCr pipeline support; accept RGB/compressed multi-plane CCS/DCC here. */
    if (dma->format == DRM_FORMAT_NV12 || dma->format == DRM_FORMAT_P010) {
        return false;
    }

    /* Release any previously owned SHM texture without stalling GPU */
    if (surf->vk_tex && surf->vk_tex_owned) {
        swm_vk_retire_texture(vk, surf->vk_tex);
        surf->vk_tex = NULL;
        surf->vk_tex_owned = false;
    }

    /* Fast path: reuse cached VkImage owned by this wl_buffer (0 allocs, 0 GPU waits) */
    if (dma->vk_tex) {
        surf->vk_tex = dma->vk_tex;
        surf->vk_tex_owned = false;
        return true;
    }

    /* Multi-plane compressed buffers (Intel CCS / AMD DCC) must share a single backing fd
     * unless disjoint binding is used; verify backing inode consistency before import. */
    struct stat st0;
    if (fstat(dma->fds[0], &st0) != 0) return false;
    for (int i = 1; i < dma->n_planes; i++) {
        struct stat sti;
        if (dma->fds[i] < 0 || fstat(dma->fds[i], &sti) != 0 ||
            sti.st_dev != st0.st_dev || sti.st_ino != st0.st_ino) {
            return false;
        }
    }

    int dup_fd = fcntl(dma->fds[0], F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) return false;

    struct swm_vk_texture *tex = calloc(1, sizeof(*tex));
    if (!tex) {
        close(dup_fd);
        return false;
    }
    tex->width = dma->width;
    tex->height = dma->height;
    tex->format = fmt;
    tex->is_dmabuf = true;

    VkExternalMemoryImageCreateInfo ext_info = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };

    VkSubresourceLayout plane_layouts[SWM_MAX_DMABUF_PLANES];
    memset(plane_layouts, 0, sizeof(plane_layouts));
    for (int i = 0; i < dma->n_planes; i++) {
        plane_layouts[i].offset = dma->offsets[i];
        plane_layouts[i].rowPitch = dma->strides[i];
    }
    VkImageDrmFormatModifierExplicitCreateInfoEXT mod_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .pNext = &ext_info,
        .drmFormatModifier = dma->modifier,
        .drmFormatModifierPlaneCount = (uint32_t)dma->n_planes,
        .pPlaneLayouts = plane_layouts,
    };

    bool use_mod = vk->has_drm_mod_ext && (dma->modifier != DRM_FORMAT_MOD_INVALID);
    if (!use_mod) {
        if (dma->n_planes > 1 || dma->offsets[0] != 0) {
            close(dup_fd);
            free(tex);
            return false;
        }
    } else {
        /* Validate dma->n_planes matches driver's drmFormatModifierPlaneCount */
        VkDrmFormatModifierPropertiesListEXT list = {
            .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
        };
        VkFormatProperties2 fp2 = {
            .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
            .pNext = &list,
        };
        vkGetPhysicalDeviceFormatProperties2(vk->phys_dev, fmt, &fp2);
        bool mod_ok = false;
        if (list.drmFormatModifierCount > 0) {
            VkDrmFormatModifierPropertiesEXT *props = calloc(list.drmFormatModifierCount, sizeof(*props));
            if (props) {
                list.pDrmFormatModifierProperties = props;
                vkGetPhysicalDeviceFormatProperties2(vk->phys_dev, fmt, &fp2);
                for (uint32_t i = 0; i < list.drmFormatModifierCount; i++) {
                    if (props[i].drmFormatModifier == dma->modifier &&
                        props[i].drmFormatModifierPlaneCount == (uint32_t)dma->n_planes &&
                        (props[i].drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
                        mod_ok = true;
                        break;
                    }
                }
                free(props);
            }
        }
        if (!mod_ok) {
            close(dup_fd);
            free(tex);
            return false;
        }
    }

    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = use_mod ? (const void *)&mod_info : (const void *)&ext_info,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt,
        .extent = { dma->width, dma->height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = use_mod ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
    };

    if (vkCreateImage(vk->device, &ici, NULL, &tex->image) != VK_SUCCESS) {
        swm_log(SWM_LOG_WARN, "vk", "dmabuf vkCreateImage failed (fmt=0x%x mod=0x%llx)",
                dma->format, (unsigned long long)dma->modifier);
        close(dup_fd);
        free(tex);
        return false;
    }

    if (!use_mod) {
        VkImageSubresource sub = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0,
            .arrayLayer = 0,
        };
        VkSubresourceLayout lay;
        vkGetImageSubresourceLayout(vk->device, tex->image, &sub, &lay);
        if (lay.rowPitch != dma->strides[0] || lay.offset != 0) {
            close(dup_fd);
            destroy_texture_now(vk, tex);
            return false;
        }
    }

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(vk->device, tex->image, &mr);
    uint32_t valid_bits = mr.memoryTypeBits;
    if (vk->get_mem_fd_props) {
        VkMemoryFdPropertiesKHR fdp = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
        };
        if (vk->get_mem_fd_props(vk->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                                 dup_fd, &fdp) == VK_SUCCESS) {
            valid_bits &= fdp.memoryTypeBits;
        }
    }
    uint32_t mtype = find_mem_type(vk->phys_dev, valid_bits, 0);
    if (mtype == UINT32_MAX) {
        close(dup_fd);
        destroy_texture_now(vk, tex);
        return false;
    }

    VkImportMemoryFdInfoKHR imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = dup_fd,
    };
    VkMemoryDedicatedAllocateInfo ded = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &imp,
        .image = tex->image,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &ded,
        .allocationSize = mr.size,
        .memoryTypeIndex = mtype,
    };

    if (vkAllocateMemory(vk->device, &mai, NULL, &tex->memory) != VK_SUCCESS) {
        swm_log(SWM_LOG_WARN, "vk", "dmabuf vkAllocateMemory failed (fmt=0x%x mod=0x%llx)",
                dma->format, (unsigned long long)dma->modifier);
        close(dup_fd);
        destroy_texture_now(vk, tex);
        return false;
    }
    /* Vulkan owns dup_fd upon successful import; defer initial layout transition to next frame */
    vkBindImageMemory(vk->device, tex->image, tex->memory, 0);
    tex->needs_initial_layout = true;

    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = tex->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    if (vkCreateImageView(vk->device, &ivci, NULL, &tex->view) != VK_SUCCESS) {
        destroy_texture_now(vk, tex);
        return false;
    }
    tex->desc_set = alloc_tex_descriptor(vk, tex->view);
    if (!tex->desc_set) {
        destroy_texture_now(vk, tex);
        return false;
    }

    dma->vk_tex = tex;
    surf->vk_tex = tex;
    surf->vk_tex_owned = false;
    return true;
}

bool swm_vk_upload_overlay(struct swm_vk *vk, const uint32_t *rgba_pixels,
                           uint32_t width, uint32_t height) {
    if (!vk || !rgba_pixels || width == 0 || height == 0) return false;
    struct swm_surface tmp = { .vk_tex = vk->overlay_tex, .vk_tex_owned = true };
    bool ok = swm_vk_upload_shm(vk, &tmp, rgba_pixels, width, height, width * 4, 0,
                                0, 0, (int32_t)width, (int32_t)height, true);
    vk->overlay_tex = tmp.vk_tex;
    return ok;
}

/* ---------- Init / Resize / Destroy ---------- */

static int score_device_type(VkPhysicalDeviceType type, bool prefer_dgpu) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return prefer_dgpu ? 300 : 400;
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return prefer_dgpu ? 500 : 300;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 200;
    case VK_PHYSICAL_DEVICE_TYPE_OTHER:          return 100;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return 50;
    default:                                     return 10;
    }
}

static void pick_physical_device(struct swm_vk *vk, bool is_drm, int drm_fd) {
    uint32_t dev_cnt = 0;
    vkEnumeratePhysicalDevices(vk->instance, &dev_cnt, NULL);
    if (dev_cnt == 0) return;

    VkPhysicalDevice *devs = calloc(dev_cnt, sizeof(*devs));
    if (!devs) return;
    vkEnumeratePhysicalDevices(vk->instance, &dev_cnt, devs);

    bool has_drm_rdev = false;
    int64_t drm_major = 0;
    int64_t drm_minor = 0;
    if (is_drm && drm_fd >= 0) {
        struct stat st;
        if (fstat(drm_fd, &st) == 0 && S_ISCHR(st.st_mode)) {
            has_drm_rdev = true;
            drm_major = (int64_t)major(st.st_rdev);
            drm_minor = (int64_t)minor(st.st_rdev);
        }
    }

    bool prefer_dgpu = getenv("WLS_WM_VK_PREFER_DGPU") != NULL ||
                       getenv("SWM_VK_PREFER_DGPU") != NULL;
    int best_score = -1;
    vk->gfx_family = UINT32_MAX;

    for (uint32_t i = 0; i < dev_cnt; i++) {
        uint32_t ext_cnt = 0;
        vkEnumerateDeviceExtensionProperties(devs[i], NULL, &ext_cnt, NULL);
        VkExtensionProperties *exts = ext_cnt > 0 ? calloc(ext_cnt, sizeof(*exts)) : NULL;
        if (exts) {
            vkEnumerateDeviceExtensionProperties(devs[i], NULL, &ext_cnt, exts);
        }
        bool has_ext_mem_fd = false;
        bool has_ext_dmabuf = false;
        bool has_drm_mod = false;
        bool has_phys_drm = false;
        for (uint32_t e = 0; exts && e < ext_cnt; e++) {
            if (strcmp(exts[e].extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) == 0) {
                has_ext_mem_fd = true;
            } else if (strcmp(exts[e].extensionName, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == 0) {
                has_ext_dmabuf = true;
            } else if (strcmp(exts[e].extensionName, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) == 0) {
                has_drm_mod = true;
            } else if (strcmp(exts[e].extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0) {
                has_phys_drm = true;
            }
        }
        free(exts);

        if (is_drm && (!has_ext_mem_fd || !has_ext_dmabuf)) {
            continue;
        }
        uint32_t qcnt = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcnt, NULL);
        if (qcnt == 0) continue;
        VkQueueFamilyProperties *qprops = calloc(qcnt, sizeof(*qprops));
        if (!qprops) continue;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcnt, qprops);

        uint32_t chosen_q = UINT32_MAX;
        for (uint32_t q = 0; q < qcnt; q++) {
            if (!(qprops[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            if (!is_drm) {
                VkBool32 present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(devs[i], q, vk->surface, &present);
                if (!present) continue;
            }
            chosen_q = q;
            break;
        }
        free(qprops);
        if (chosen_q == UINT32_MAX) continue;

        if (has_drm_rdev && has_phys_drm) {
            VkPhysicalDeviceDrmPropertiesEXT drm_props = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
            };
            VkPhysicalDeviceProperties2 p2 = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                .pNext = &drm_props,
            };
            vkGetPhysicalDeviceProperties2(devs[i], &p2);
            bool match_primary = drm_props.hasPrimary &&
                drm_props.primaryMajor == drm_major && drm_props.primaryMinor == drm_minor;
            bool match_render = drm_props.hasRender &&
                drm_props.renderMajor == drm_major && drm_props.renderMinor == drm_minor;
            if (match_primary || match_render) {
                /* Exact match for the active KMS DRM node: short-circuit to avoid waking idle dGPUs */
                vk->phys_dev = devs[i];
                vk->gfx_family = chosen_q;
                break;
            }
        }

        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        int score = score_device_type(p.deviceType, prefer_dgpu);
        if (has_drm_mod) {
            score += 10;
        }
        if (score > best_score) {
            best_score = score;
            vk->phys_dev = devs[i];
            vk->gfx_family = chosen_q;
        }
    }
    free(devs);
}

struct swm_vk *swm_vk_create_wayland(void *wl_display, void *wl_surface,
                                     uint32_t width, uint32_t height) {
    struct swm_vk *vk = calloc(1, sizeof(*vk));
    if (!vk) return NULL;
    vk->target_w = width;
    vk->target_h = height;

    const char *inst_exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
    };
    const char *val_layers[] = { "VK_LAYER_KHRONOS_validation" };
    bool use_val = getenv("WLS_WM_VK_VALIDATION") != NULL ||
                   getenv("SWM_VK_VALIDATION") != NULL;

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "wls-wm",
        .applicationVersion = VK_MAKE_VERSION(SWM_VERSION_MAJOR, SWM_VERSION_MINOR, SWM_VERSION_PATCH),
        .apiVersion = VK_API_VERSION_1_2,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
        .enabledLayerCount = use_val ? 1u : 0u,
        .ppEnabledLayerNames = use_val ? val_layers : NULL,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = inst_exts,
    };
    if (vkCreateInstance(&ici, NULL, &vk->instance) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk", "vkCreateInstance failed");
        free(vk);
        return NULL;
    }

    VkWaylandSurfaceCreateInfoKHR wsci = {
        .sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
        .display = wl_display,
        .surface = wl_surface,
    };
    if (vkCreateWaylandSurfaceKHR(vk->instance, &wsci, NULL, &vk->surface) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk", "vkCreateWaylandSurfaceKHR failed");
        swm_vk_destroy(vk);
        return NULL;
    }

    pick_physical_device(vk, false, -1);

    if (!vk->phys_dev) {
        swm_log(SWM_LOG_ERROR, "vk", "no suitable graphics+present queue found");
        swm_vk_destroy(vk);
        return NULL;
    }

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(vk->phys_dev, &props);
    swm_log(SWM_LOG_INFO, "vk", "using GPU: %s", props.deviceName);

    const char *dev_exts[8];
    uint32_t dev_ext_cnt = 0;
    dev_exts[dev_ext_cnt++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;

    if (has_device_ext(vk->phys_dev, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
        has_device_ext(vk->phys_dev, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
        dev_exts[dev_ext_cnt++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
        dev_exts[dev_ext_cnt++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
        vk->has_dmabuf_ext = true;
        if (has_device_ext(vk->phys_dev, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME)) {
            dev_exts[dev_ext_cnt++] = VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME;
            vk->has_drm_mod_ext = true;
        }
        if (has_device_ext(vk->phys_dev, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
            dev_exts[dev_ext_cnt++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
            vk->has_foreign_queue_ext = true;
        }
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = vk->gfx_family,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = dev_ext_cnt,
        .ppEnabledExtensionNames = dev_exts,
    };
    if (vkCreateDevice(vk->phys_dev, &dci, NULL, &vk->device) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk", "vkCreateDevice failed");
        swm_vk_destroy(vk);
        return NULL;
    }
    vkGetDeviceQueue(vk->device, vk->gfx_family, 0, &vk->gfx_queue);
    if (vk->has_dmabuf_ext) {
        vk->get_mem_fd_props = (PFN_vkGetMemoryFdPropertiesKHR)
            vkGetDeviceProcAddr(vk->device, "vkGetMemoryFdPropertiesKHR");
    }

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = vk->gfx_family,
    };
    if (vkCreateCommandPool(vk->device, &cpci, NULL, &vk->cmd_pool) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk", "vkCreateCommandPool failed");
        swm_vk_destroy(vk);
        return NULL;
    }

    VkSamplerCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    if (vkCreateSampler(vk->device, &smci, NULL, &vk->sampler) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk", "vkCreateSampler failed");
        swm_vk_destroy(vk);
        return NULL;
    }

    if (!create_swapchain(vk, width, height) || !create_pipeline(vk)) {
        swm_vk_destroy(vk);
        return NULL;
    }

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = MAX_FRAMES_IN_FLIGHT,
    };
    if (vkAllocateCommandBuffers(vk->device, &cbai, vk->cmd_bufs) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk", "vkAllocateCommandBuffers failed");
        swm_vk_destroy(vk);
        return NULL;
    }

    VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkFenceCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (vkCreateSemaphore(vk->device, &sci, NULL, &vk->img_avail[i]) != VK_SUCCESS ||
            vkCreateSemaphore(vk->device, &sci, NULL, &vk->render_done[i]) != VK_SUCCESS ||
            vkCreateFence(vk->device, &fci, NULL, &vk->in_flight[i]) != VK_SUCCESS) {
            swm_log(SWM_LOG_ERROR, "vk", "sync primitive creation failed");
            swm_vk_destroy(vk);
            return NULL;
        }
    }

    /* Create 1x1 white fallback texture for SDF-only draws */
    vk->dummy_tex = create_2d_texture(vk, 1, 1, VK_FORMAT_B8G8R8A8_UNORM);
    if (vk->dummy_tex) {
        struct swm_surface tmp = { .vk_tex = vk->dummy_tex, .vk_tex_owned = true };
        uint32_t white = 0xFFFFFFFFu;
        swm_vk_upload_shm(vk, &tmp, &white, 1, 1, 4, 0, 0, 0, 1, 1, true);
    }

    return vk;
}

static void create_fallback_cursor_tex(struct swm_vk *vk) {
    /* 64x64 ARGB8888 fallback texture updated dynamically from server->cursor_pixels */
    vk->cursor_tex = create_2d_texture(vk, SWM_CURSOR_SIZE, SWM_CURSOR_SIZE,
                                       VK_FORMAT_B8G8R8A8_UNORM);
}

static bool import_drm_scanout_fbs(struct swm_vk *vk, const struct swm_drm_fb_desc *fbs,
                                   uint32_t fb_count) {
    vk->swap_img_count = fb_count;
    vk->swap_images = calloc(fb_count, sizeof(VkImage));
    vk->drm_fb_mems = calloc(fb_count, sizeof(VkDeviceMemory));
    vk->swap_views = calloc(fb_count, sizeof(VkImageView));
    vk->framebuffers = calloc(fb_count, sizeof(VkFramebuffer));
    if (!vk->swap_images || !vk->drm_fb_mems || !vk->swap_views || !vk->framebuffers) {
        destroy_swapchain(vk);
        return false;
    }

    for (uint32_t i = 0; i < fb_count; i++) {
        int dup_fd = fcntl(fbs[i].dmabuf_fd, F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) {
            destroy_swapchain(vk);
            return false;
        }
        VkExternalMemoryImageCreateInfo ext_info = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        };
        VkSubresourceLayout plane_layout = {
            .offset = fbs[i].offset,
            .rowPitch = fbs[i].stride,
        };
        VkImageDrmFormatModifierExplicitCreateInfoEXT mod_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
            .pNext = &ext_info,
            .drmFormatModifier = fbs[i].modifier,
            .drmFormatModifierPlaneCount = 1,
            .pPlaneLayouts = &plane_layout,
        };
        if (!swm_drm_scanout_modifier_supported(fbs[i].modifier, vk->has_drm_mod_ext)) {
            swm_log(SWM_LOG_ERROR, "vk-drm",
                    "non-linear scanout modifier 0x%llx requires VK_EXT_image_drm_format_modifier",
                    (unsigned long long)fbs[i].modifier);
            close(dup_fd);
            destroy_swapchain(vk);
            return false;
        }
        bool use_mod = vk->has_drm_mod_ext && (fbs[i].modifier != DRM_FORMAT_MOD_INVALID);
        VkImageCreateInfo img_ci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = use_mod ? (const void *)&mod_info : (const void *)&ext_info,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = vk->swap_format,
            .extent = { fbs[i].width, fbs[i].height, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = use_mod ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        if (vkCreateImage(vk->device, &img_ci, NULL, &vk->swap_images[i]) != VK_SUCCESS) {
            swm_log(SWM_LOG_ERROR, "vk-drm", "failed to create scanout VkImage[%u]", i);
            close(dup_fd);
            destroy_swapchain(vk);
            return false;
        }

        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(vk->device, vk->swap_images[i], &mr);
        uint32_t valid_bits = mr.memoryTypeBits;
        if (vk->get_mem_fd_props) {
            VkMemoryFdPropertiesKHR fdp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
            if (vk->get_mem_fd_props(vk->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                                     dup_fd, &fdp) == VK_SUCCESS) {
                valid_bits &= fdp.memoryTypeBits;
            }
        }
        uint32_t mtype = find_mem_type(vk->phys_dev, valid_bits, 0);
        if (mtype == UINT32_MAX) {
            close(dup_fd);
            destroy_swapchain(vk);
            return false;
        }
        VkImportMemoryFdInfoKHR imp = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
            .fd = dup_fd,
        };
        VkMemoryDedicatedAllocateInfo ded = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .pNext = &imp,
            .image = vk->swap_images[i],
        };
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &ded,
            .allocationSize = mr.size,
            .memoryTypeIndex = mtype,
        };
        if (vkAllocateMemory(vk->device, &mai, NULL, &vk->drm_fb_mems[i]) != VK_SUCCESS) {
            swm_log(SWM_LOG_ERROR, "vk-drm", "failed to import GBM scanout BO[%u]", i);
            close(dup_fd);
            destroy_swapchain(vk);
            return false;
        }
        vkBindImageMemory(vk->device, vk->swap_images[i], vk->drm_fb_mems[i], 0);

        VkImageViewCreateInfo ivci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = vk->swap_images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = vk->swap_format,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        if (vkCreateImageView(vk->device, &ivci, NULL, &vk->swap_views[i]) != VK_SUCCESS) {
            destroy_swapchain(vk);
            return false;
        }
        VkFramebufferCreateInfo fbci = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = vk->render_pass,
            .attachmentCount = 1,
            .pAttachments = &vk->swap_views[i],
            .width = fbs[i].width,
            .height = fbs[i].height,
            .layers = 1,
        };
        if (vkCreateFramebuffer(vk->device, &fbci, NULL, &vk->framebuffers[i]) != VK_SUCCESS) {
            destroy_swapchain(vk);
            return false;
        }
    }

    vk->target_w = fbs[0].width;
    vk->target_h = fbs[0].height;
    vk->swap_extent.width = fbs[0].width;
    vk->swap_extent.height = fbs[0].height;
    vk->has_rendered_frame = false;
    vk->last_rendered_img_idx = 0;
    memset(vk->swap_img_initialized, 0, sizeof(vk->swap_img_initialized));
    return true;
}

struct swm_vk *swm_vk_create_drm(int drm_fd, const struct swm_drm_fb_desc *fbs, uint32_t fb_count) {
    if (!fbs || fb_count == 0 || fb_count > 4) return NULL;

    struct swm_vk *vk = calloc(1, sizeof(*vk));
    if (!vk) return NULL;
    vk->is_drm = true;
    vk->target_w = fbs[0].width;
    vk->target_h = fbs[0].height;
    vk->swap_extent.width = fbs[0].width;
    vk->swap_extent.height = fbs[0].height;
    vk->swap_format = drm_to_vk_format(fbs[0].drm_format);
    if (vk->swap_format == VK_FORMAT_UNDEFINED) {
        vk->swap_format = VK_FORMAT_B8G8R8A8_UNORM;
    }

    const char *val_layers[] = { "VK_LAYER_KHRONOS_validation" };
    bool use_val = getenv("WLS_WM_VK_VALIDATION") != NULL ||
                   getenv("SWM_VK_VALIDATION") != NULL;

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "wls-wm",
        .applicationVersion = VK_MAKE_VERSION(SWM_VERSION_MAJOR, SWM_VERSION_MINOR, SWM_VERSION_PATCH),
        .apiVersion = VK_API_VERSION_1_2,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
        .enabledLayerCount = use_val ? 1u : 0u,
        .ppEnabledLayerNames = use_val ? val_layers : NULL,
        .enabledExtensionCount = 0,
        .ppEnabledExtensionNames = NULL,
    };
    if (vkCreateInstance(&ici, NULL, &vk->instance) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk-drm", "vkCreateInstance failed");
        free(vk);
        return NULL;
    }

    pick_physical_device(vk, true, drm_fd);

    if (!vk->phys_dev) {
        swm_log(SWM_LOG_ERROR, "vk-drm", "no Vulkan GPU with DMA-BUF external memory found");
        swm_vk_destroy(vk);
        return NULL;
    }

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(vk->phys_dev, &props);
    swm_log(SWM_LOG_INFO, "vk-drm", "using headless GPU: %s", props.deviceName);

    const char *dev_exts[8];
    uint32_t dev_ext_cnt = 0;
    dev_exts[dev_ext_cnt++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
    dev_exts[dev_ext_cnt++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
    vk->has_dmabuf_ext = true;
    if (has_device_ext(vk->phys_dev, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME)) {
        dev_exts[dev_ext_cnt++] = VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME;
        vk->has_drm_mod_ext = true;
    }
    if (has_device_ext(vk->phys_dev, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
        dev_exts[dev_ext_cnt++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
        vk->has_foreign_queue_ext = true;
    }
    if (has_device_ext(vk->phys_dev, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
        dev_exts[dev_ext_cnt++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
        vk->has_ext_sem_fd_ext = true;
    }
    vk->drm_sync_submit = swm_vk_should_sync_drm_submit(
        vk->has_foreign_queue_ext, getenv("WLS_WM_SYNC_SUBMIT"));

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = vk->gfx_family,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = dev_ext_cnt,
        .ppEnabledExtensionNames = dev_exts,
    };
    if (vkCreateDevice(vk->phys_dev, &dci, NULL, &vk->device) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk-drm", "vkCreateDevice failed");
        swm_vk_destroy(vk);
        return NULL;
    }
    vkGetDeviceQueue(vk->device, vk->gfx_family, 0, &vk->gfx_queue);
    vk->get_mem_fd_props = (PFN_vkGetMemoryFdPropertiesKHR)
        vkGetDeviceProcAddr(vk->device, "vkGetMemoryFdPropertiesKHR");
    if (vk->has_ext_sem_fd_ext) {
        vk->get_sem_fd = (PFN_vkGetSemaphoreFdKHR)
            vkGetDeviceProcAddr(vk->device, "vkGetSemaphoreFdKHR");
    }

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = vk->gfx_family,
    };
    if (vkCreateCommandPool(vk->device, &cpci, NULL, &vk->cmd_pool) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk-drm", "vkCreateCommandPool failed");
        swm_vk_destroy(vk);
        return NULL;
    }

    VkSamplerCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    if (vkCreateSampler(vk->device, &smci, NULL, &vk->sampler) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk-drm", "vkCreateSampler failed");
        swm_vk_destroy(vk);
        return NULL;
    }

    if (!create_render_pass(vk, VK_IMAGE_LAYOUT_GENERAL) || !create_pipeline(vk)) {
        swm_vk_destroy(vk);
        return NULL;
    }

    if (!import_drm_scanout_fbs(vk, fbs, fb_count)) {
        swm_vk_destroy(vk);
        return NULL;
    }

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = MAX_FRAMES_IN_FLIGHT,
    };
    if (vkAllocateCommandBuffers(vk->device, &cbai, vk->cmd_bufs) != VK_SUCCESS) {
        swm_log(SWM_LOG_ERROR, "vk-drm", "vkAllocateCommandBuffers failed");
        swm_vk_destroy(vk);
        return NULL;
    }

    VkExportSemaphoreCreateInfo esci = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkSemaphoreCreateInfo ssci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &esci,
    };
    VkFenceCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    bool sync_fd_exportable = false;
    if (vk->has_ext_sem_fd_ext && vk->get_sem_fd) {
        VkPhysicalDeviceExternalSemaphoreInfo esi = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        VkExternalSemaphoreProperties esp = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
        };
        vkGetPhysicalDeviceExternalSemaphoreProperties(vk->phys_dev, &esi, &esp);
        sync_fd_exportable =
            (esp.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0;
    }
    for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (vkCreateFence(vk->device, &fci, NULL, &vk->in_flight[i]) != VK_SUCCESS) {
            swm_log(SWM_LOG_ERROR, "vk-drm", "vkCreateFence failed");
            swm_vk_destroy(vk);
            return NULL;
        }
        if (sync_fd_exportable) {
            if (vkCreateSemaphore(vk->device, &ssci, NULL, &vk->drm_sync_sem[i]) != VK_SUCCESS) {
                vk->drm_sync_sem[i] = VK_NULL_HANDLE;
            }
        }
    }

    vk->dummy_tex = create_2d_texture(vk, 1, 1, VK_FORMAT_B8G8R8A8_UNORM);
    if (vk->dummy_tex) {
        struct swm_surface tmp = { .vk_tex = vk->dummy_tex, .vk_tex_owned = true };
        uint32_t white = 0xFFFFFFFFu;
        swm_vk_upload_shm(vk, &tmp, &white, 1, 1, 4, 0, 0, 0, 1, 1, true);
    }
    create_fallback_cursor_tex(vk);
    vk->swap_can_transfer_src = true;
    return vk;
}

bool swm_vk_rebind_drm_fbs(struct swm_vk *vk, const struct swm_drm_fb_desc *fbs, uint32_t fb_count) {
    if (!vk || !vk->is_drm || !vk->device || !fbs || fb_count == 0 || fb_count > 4 ||
        fbs[0].width == 0 || fbs[0].height == 0) {
        return false;
    }

    vkDeviceWaitIdle(vk->device);

    /* Release screencopy readback buffer sized for the previous display */
    if (vk->readback_ptr) {
        vkUnmapMemory(vk->device, vk->readback_mem);
        vk->readback_ptr = NULL;
    }
    if (vk->readback_buf) {
        vkDestroyBuffer(vk->device, vk->readback_buf, NULL);
        vk->readback_buf = VK_NULL_HANDLE;
    }
    if (vk->readback_mem) {
        vkFreeMemory(vk->device, vk->readback_mem, NULL);
        vk->readback_mem = VK_NULL_HANDLE;
    }
    vk->readback_cap = 0;

    /* Destroy only old scanout FBs/views/images/memory; keep VkDevice & all client textures */
    destroy_swapchain(vk);

    return import_drm_scanout_fbs(vk, fbs, fb_count);
}

bool swm_vk_resize(struct swm_vk *vk, uint32_t width, uint32_t height) {
    if (!vk || width == 0 || height == 0) return false;
    vk->target_w = width;
    vk->target_h = height;
    vk->need_recreate = true;
    return true;
}

void swm_vk_destroy(struct swm_vk *vk) {
    if (!vk) return;
    if (vk->device) {
        if (!vk->device_lost) {
            vkDeviceWaitIdle(vk->device);
        }
        for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
            drain_retired_textures(vk, i);
            drain_deferred_releases(vk, i);
        }
        if (vk->cursor_tex) destroy_texture_now(vk, vk->cursor_tex);
        if (vk->overlay_tex) destroy_texture_now(vk, vk->overlay_tex);
        if (vk->dummy_tex) destroy_texture_now(vk, vk->dummy_tex);
        if (vk->readback_ptr) vkUnmapMemory(vk->device, vk->readback_mem);
        if (vk->readback_buf) vkDestroyBuffer(vk->device, vk->readback_buf, NULL);
        if (vk->readback_mem) vkFreeMemory(vk->device, vk->readback_mem, NULL);
        for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
            if (vk->staging_ptr[i]) vkUnmapMemory(vk->device, vk->staging_mem[i]);
            if (vk->staging_buf[i]) vkDestroyBuffer(vk->device, vk->staging_buf[i], NULL);
            if (vk->staging_mem[i]) vkFreeMemory(vk->device, vk->staging_mem[i], NULL);
            if (vk->img_avail[i]) vkDestroySemaphore(vk->device, vk->img_avail[i], NULL);
            if (vk->render_done[i]) vkDestroySemaphore(vk->device, vk->render_done[i], NULL);
            if (vk->drm_sync_sem[i]) vkDestroySemaphore(vk->device, vk->drm_sync_sem[i], NULL);
            if (vk->in_flight[i]) vkDestroyFence(vk->device, vk->in_flight[i], NULL);
        }
        for (int i = 0; i < SWM_VK_MAX_EXTRA_TARGETS; i++) {
            swm_vk_remove_drm_target(vk, i);
        }
        destroy_swapchain(vk);
        if (vk->pipeline_opaque) vkDestroyPipeline(vk->device, vk->pipeline_opaque, NULL);
        if (vk->pipeline) vkDestroyPipeline(vk->device, vk->pipeline, NULL);
        if (vk->pipe_layout) vkDestroyPipelineLayout(vk->device, vk->pipe_layout, NULL);
        if (vk->desc_pool) vkDestroyDescriptorPool(vk->device, vk->desc_pool, NULL);
        if (vk->desc_layout) vkDestroyDescriptorSetLayout(vk->device, vk->desc_layout, NULL);
        if (vk->render_pass) vkDestroyRenderPass(vk->device, vk->render_pass, NULL);
        if (vk->sampler) vkDestroySampler(vk->device, vk->sampler, NULL);
        if (vk->cmd_pool) vkDestroyCommandPool(vk->device, vk->cmd_pool, NULL);
        vkDestroyDevice(vk->device, NULL);
    }
    if (vk->surface) vkDestroySurfaceKHR(vk->instance, vk->surface, NULL);
    if (vk->instance) vkDestroyInstance(vk->instance, NULL);
    free(vk);
}

/* ---------- Frame Rendering ---------- */

static void draw_quad(VkCommandBuffer cmd, struct swm_vk *vk,
                      VkDescriptorSet ds, const struct swm_push_constants *pc) {
    bool use_opaque = swm_vk_use_opaque_pipeline(pc->mode, pc->opaque != 0u, pc->radius_bw[0]);
    VkPipeline want = (use_opaque && vk->pipeline_opaque) ? vk->pipeline_opaque : vk->pipeline;
    if (vk->bound_pipeline != want) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, want);
        vk->bound_pipeline = want;
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            vk->pipe_layout, 0, 1, &ds, 0, NULL);
    vkCmdPushConstants(cmd, vk->pipe_layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(*pc), pc);
    vkCmdDraw(cmd, 6, 1, 0, 0);
}

static void compute_surface_uv(const struct swm_surface *surf,
                               bool has_geom, int32_t gx, int32_t gy, int32_t gw, int32_t gh,
                               float out_uv[4]) {
    double u0 = 0.0, v0 = 0.0, du = 1.0, dv = 1.0;
    if (surf && surf->width > 0 && surf->height > 0) {
        double bscale = surf->buffer_scale > 0 ? (double)surf->buffer_scale : 1.0;
        double buf_lw = (double)surf->width / bscale;
        double buf_lh = (double)surf->height / bscale;

        /* 1. wp_viewport.set_source crop in buffer-local coordinates */
        if (surf->has_vp_src && surf->vp_src_w > 0.0 && surf->vp_src_h > 0.0 &&
            buf_lw > 0.0 && buf_lh > 0.0) {
            double sx0 = surf->vp_src_x / buf_lw;
            double sy0 = surf->vp_src_y / buf_lh;
            double sx1 = (surf->vp_src_x + surf->vp_src_w) / buf_lw;
            double sy1 = (surf->vp_src_y + surf->vp_src_h) / buf_lh;
            if (sx0 < 0.0) sx0 = 0.0;
            if (sy0 < 0.0) sy0 = 0.0;
            if (sx1 > 1.0) sx1 = 1.0;
            if (sy1 > 1.0) sy1 = 1.0;
            if (sx1 > sx0 + 1e-4 && sy1 > sy0 + 1e-4) {
                u0 = sx0;
                v0 = sy0;
                du = sx1 - sx0;
                dv = sy1 - sy0;
            }
        }

        /* 2. xdg_surface.set_window_geometry sub-crop in surface-local coordinates */
        if (has_geom && gw > 0 && gh > 0) {
            double bw = (surf->has_vp_dst && surf->vp_dst_w > 0)
                ? (double)surf->vp_dst_w
                : (surf->has_vp_src && surf->vp_src_w > 0.0 ? surf->vp_src_w : buf_lw);
            double bh = (surf->has_vp_dst && surf->vp_dst_h > 0)
                ? (double)surf->vp_dst_h
                : (surf->has_vp_src && surf->vp_src_h > 0.0 ? surf->vp_src_h : buf_lh);
            if (bw > 0.0 && bh > 0.0) {
                double x0 = (double)gx / bw;
                double y0 = (double)gy / bh;
                double x1 = ((double)gx + (double)gw) / bw;
                double y1 = ((double)gy + (double)gh) / bh;
                if (x0 < 0.0) x0 = 0.0;
                if (y0 < 0.0) y0 = 0.0;
                if (x1 > 1.0) x1 = 1.0;
                if (y1 > 1.0) y1 = 1.0;
                if (x1 > x0 + 1e-4 && y1 > y0 + 1e-4) {
                    u0 = u0 + x0 * du;
                    v0 = v0 + y0 * dv;
                    du = (x1 - x0) * du;
                    dv = (y1 - y0) * dv;
                }
            }
        }
    }
    if (surf && surf->is_y_inverted) {
        v0 = v0 + dv;
        dv = -dv;
    }
    out_uv[0] = (float)u0;
    out_uv[1] = (float)v0;
    out_uv[2] = (float)du;
    out_uv[3] = (float)dv;
}

static void draw_surface_tree(VkCommandBuffer cmd, struct swm_vk *vk,
                              const struct swm_surface *surf,
                              bool has_geom, int32_t gx, int32_t gy, int32_t gw, int32_t gh,
                              float sx, float sy, float sw, float sh,
                              float vw, float vh, float scale, float zoom,
                              float radius, int depth) {
    if (!surf || depth > 8) return;
    if (surf->vk_tex) {
        struct swm_push_constants pc = {
            .rect = { sx, sy, sw, sh },
            .viewport = { vw, vh },
            .radius_bw = { radius, 0.0f },
            .color = { 1.0f, 1.0f, 1.0f, 1.0f },
            .mode = 0,
            .opaque = surf->is_opaque ? 1u : 0u,
        };
        compute_surface_uv(surf, has_geom, gx, gy, gw, gh, pc.uv_rect);
        draw_quad(cmd, vk, surf->vk_tex->desc_set, &pc);
    }

    if (depth >= 8) return;
    float ox = has_geom ? (float)gx : 0.0f;
    float oy = has_geom ? (float)gy : 0.0f;
    const struct swm_surface *sub;
    wl_list_for_each(sub, &surf->subsurfaces, sub_link) {
        double bscale = sub->buffer_scale > 0 ? (double)sub->buffer_scale : 1.0;
        double lw = (sub->has_vp_dst && sub->vp_dst_w > 0)
            ? (double)sub->vp_dst_w : ((double)sub->width / bscale);
        double lh = (sub->has_vp_dst && sub->vp_dst_h > 0)
            ? (double)sub->vp_dst_h : ((double)sub->height / bscale);
        float sub_sx = sx + ((float)sub->sub_x - ox) * scale * zoom;
        float sub_sy = sy + ((float)sub->sub_y - oy) * scale * zoom;
        float sub_sw = (float)(lw * (double)scale * (double)zoom);
        float sub_sh = (float)(lh * (double)scale * (double)zoom);
        draw_surface_tree(cmd, vk, sub, false, 0, 0, 0, 0,
                          sub_sx, sub_sy, sub_sw, sub_sh,
                          vw, vh, scale, zoom, 0.0f, depth + 1);
    }
}

static void draw_layer_surfaces(VkCommandBuffer cmd, struct swm_vk *vk,
                                struct swm_server *s, uint32_t min_layer, uint32_t max_layer,
                                float vw, float vh, float scale,
                                const char *target_output_name) {
    bool want_secondary = (target_output_name && target_output_name[0] != '\0');
    for (uint32_t layer = min_layer; layer <= max_layer; layer++) {
        struct swm_layer_surface *ls;
        wl_list_for_each(ls, &s->layer_surfaces, link) {
            if (!ls->mapped || ls->layer != layer || !ls->surface) {
                continue;
            }
            if (want_secondary) {
                if (strcmp(ls->output_name, target_output_name) != 0) continue;
            } else {
                if (ls->output_name[0] != '\0') continue;
            }
            draw_surface_tree(cmd, vk, ls->surface, false, 0, 0, 0, 0,
                              (float)(ls->x * scale), (float)(ls->y * scale),
                              (float)(ls->w * scale), (float)(ls->h * scale),
                              vw, vh, scale, 1.0f, 0.0f, 0);
        }
    }
}

static void draw_popups(VkCommandBuffer cmd, struct swm_vk *vk,
                        struct swm_server *s, float vw, float vh, float scale) {
    if (!wl_list_empty(&s->popups)) {
        swm_popups_update_positions(s);
        struct swm_popup *p;
        wl_list_for_each(p, &s->popups, link) {
            if (!p->mapped || !p->surface) continue;
            double pw = (double)(p->w > 0 ? p->w : p->surface->width);
            double ph = (double)(p->h > 0 ? p->h : p->surface->height);
            if (pw <= 0.0 || ph <= 0.0) continue;
            draw_surface_tree(cmd, vk, p->surface,
                              p->has_geom, p->geom_x, p->geom_y, p->geom_w, p->geom_h,
                              (float)(p->screen_x * scale), (float)(p->screen_y * scale),
                              (float)(pw * scale), (float)(ph * scale),
                              vw, vh, scale, 1.0f, 0.0f, 0);
        }
    }
    /* Render mapped input-method-v2 candidate popups above windows/popups */
    struct swm_im_popup *ip;
    wl_list_for_each(ip, &s->im_popups, link) {
        double ix = 0.0, iy = 0.0;
        struct swm_surface *isurf = NULL;
        if (!swm_im_popup_get_rect(ip, &ix, &iy, &isurf) || !isurf) continue;
        double bscale = isurf->buffer_scale > 0 ? (double)isurf->buffer_scale : 1.0;
        double iw = (isurf->has_vp_dst && isurf->vp_dst_w > 0)
            ? (double)isurf->vp_dst_w : ((double)isurf->width / bscale);
        double ih = (isurf->has_vp_dst && isurf->vp_dst_h > 0)
            ? (double)isurf->vp_dst_h : ((double)isurf->height / bscale);
        if (iw <= 0.0 || ih <= 0.0) continue;
        draw_surface_tree(cmd, vk, isurf, false, 0, 0, 0, 0,
                          (float)(ix * scale), (float)(iy * scale),
                          (float)(iw * scale), (float)(ih * scale),
                          vw, vh, scale, 1.0f, 0.0f, 0);
    }
}

static void set_clamped_scissor(VkCommandBuffer cmd, const struct swm_vk *vk,
                                float sx, float sy, float sw, float sh) {
    int32_t max_w = (int32_t)vk->swap_extent.width;
    int32_t max_h = (int32_t)vk->swap_extent.height;
    int32_t x0 = (int32_t)floorf(sx);
    int32_t y0 = (int32_t)floorf(sy);
    int32_t x1 = (int32_t)ceilf(sx + sw);
    int32_t y1 = (int32_t)ceilf(sy + sh);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 > max_w) x0 = max_w;
    if (y0 > max_h) y0 = max_h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    if (x1 > max_w) x1 = max_w;
    if (y1 > max_h) y1 = max_h;
    VkRect2D sc = {
        .offset = { x0, y0 },
        .extent = { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) },
    };
    vkCmdSetScissor(cmd, 0, 1, &sc);
}

static bool surface_needs_dmabuf_barrier(const struct swm_server *s,
                                         const struct swm_surface *surf) {
    const struct swm_surface *root = surf;
    for (int guard = 0; root->parent && guard < 16; guard++) {
        root = root->parent;
    }
    if (s->session_lock_active) {
        return root->lock_surface != NULL && swm_lock_surface_mapped(s);
    }
    if (root == s->dnd_icon) {
        return root->has_buffer;
    }
    if (root->view) {
        return root->view->mapped && swm_layout_is_view_visible(&s->layout, root->view);
    }
    if (root->popup) {
        return root->popup->mapped;
    }
    if (root->layer_surface) {
        return root->layer_surface->mapped;
    }
    if (root->im_popup) {
        return root->im_popup->mapped;
    }
    return false;
}

static void barrier_dmabuf_surfaces(VkCommandBuffer cmd, struct swm_vk *vk,
                                    struct swm_server *s, bool acquire) {
    if (acquire) {
        /* Non-blocking + bounded per-frame budget for explicit-sync acquire points so a slow
         * client can never stall compositor pacing for 16ms * N. */
        uint64_t deadline = swm_now_ns() + SWM_SYNCOBJ_FRAME_BUDGET_NS;
        bool any_unready = false;
        struct swm_surface *surf;
        wl_list_for_each(surf, &s->surfaces, link) {
            if (!surf->vk_tex || !surf->vk_tex->is_dmabuf || !surf->syncobj) continue;
            if (!surface_needs_dmabuf_barrier(s, surf)) continue;
            if (swm_syncobj_surface_wait_acquire(surf, 0ULL)) {
                continue;
            }
            uint64_t rem = swm_syncobj_budget_remaining(deadline, swm_now_ns());
            if (rem == 0ULL || !swm_syncobj_surface_wait_acquire(surf, rem)) {
                any_unready = true;
            }
        }
        if (any_unready) {
            swm_schedule_redraw(s);
        }
    }
    uint64_t barrier_seq = ++vk->barrier_frame_seq;
    if (vk->has_foreign_queue_ext) {
        VkImageMemoryBarrier img_bars[64];
        uint32_t cnt = 0;
        VkPipelineStageFlags src_stg = acquire
            ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        VkPipelineStageFlags dst_stg = acquire
            ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;

        struct swm_surface *surf;
        wl_list_for_each(surf, &s->surfaces, link) {
            if (!surf->vk_tex || !surf->vk_tex->is_dmabuf) continue;
            if (!surface_needs_dmabuf_barrier(s, surf)) continue;
            if (surf->vk_tex->last_barrier_frame_seq == barrier_seq) continue;
            surf->vk_tex->last_barrier_frame_seq = barrier_seq;

            VkImageLayout old_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (acquire && surf->vk_tex->needs_initial_layout) {
                old_layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
                surf->vk_tex->needs_initial_layout = false;
            }

            img_bars[cnt++] = (VkImageMemoryBarrier){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = acquire ? 0u : VK_ACCESS_SHADER_READ_BIT,
                .dstAccessMask = acquire ? VK_ACCESS_SHADER_READ_BIT : 0u,
                .oldLayout = old_layout,
                .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                .srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_FOREIGN_EXT : vk->gfx_family,
                .dstQueueFamilyIndex = acquire ? vk->gfx_family : VK_QUEUE_FAMILY_FOREIGN_EXT,
                .image = surf->vk_tex->image,
                .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
            };
            if (cnt == 64) {
                vkCmdPipelineBarrier(cmd, src_stg, dst_stg, 0, 0, NULL, 0, NULL, cnt, img_bars);
                cnt = 0;
            }
        }
        if (cnt > 0) {
            vkCmdPipelineBarrier(cmd, src_stg, dst_stg, 0, 0, NULL, 0, NULL, cnt, img_bars);
        }
    }
    if (!vk->has_foreign_queue_ext && acquire) {
        VkImageMemoryBarrier init_bars[64];
        uint32_t init_cnt = 0;
        bool any_dmabuf = false;
        struct swm_surface *surf;
        wl_list_for_each(surf, &s->surfaces, link) {
            if (!surf->vk_tex || !surf->vk_tex->is_dmabuf) continue;
            if (!surface_needs_dmabuf_barrier(s, surf)) continue;
            if (surf->vk_tex->last_barrier_frame_seq == barrier_seq) continue;
            surf->vk_tex->last_barrier_frame_seq = barrier_seq;
            any_dmabuf = true;
            if (surf->vk_tex->needs_initial_layout) {
                init_bars[init_cnt++] = (VkImageMemoryBarrier){
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = 0,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
                    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = surf->vk_tex->image,
                    .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
                };
                surf->vk_tex->needs_initial_layout = false;
                if (init_cnt == 64) {
                    vkCmdPipelineBarrier(cmd,
                                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                         0, 0, NULL, 0, NULL, init_cnt, init_bars);
                    init_cnt = 0;
                }
            }
        }
        if (any_dmabuf || init_cnt > 0) {
            VkMemoryBarrier dmabuf_barrier = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            };
            vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0,
                                 any_dmabuf ? 1u : 0u, any_dmabuf ? &dmabuf_barrier : NULL,
                                 0, NULL,
                                 init_cnt, init_cnt > 0 ? init_bars : NULL);
        }
    }
}

static void record_scene_pass(VkCommandBuffer cmd, struct swm_vk *vk,
                              struct swm_server *s, VkFramebuffer fb,
                              const char *target_output_name) {
    /* Configurable canvas background color (default #14171E) */
    uint32_t bg = s->config.background_color;
    VkClearValue clear = { .color = { {
        (float)((bg >> 16) & 0xFFu) / 255.0f,
        (float)((bg >>  8) & 0xFFu) / 255.0f,
        (float)( bg        & 0xFFu) / 255.0f,
        1.0f
    } } };
    uint32_t frc = s->config.focus_ring_color;
    float fr_r = (float)((frc >> 16) & 0xFFu) / 255.0f;
    float fr_g = (float)((frc >>  8) & 0xFFu) / 255.0f;
    float fr_b = (float)( frc        & 0xFFu) / 255.0f;
    VkRenderPassBeginInfo rpbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = vk->render_pass,
        .framebuffer = fb,
        .renderArea = { { 0, 0 }, vk->swap_extent },
        .clearValueCount = 1,
        .pClearValues = &clear,
    };
    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vk->bound_pipeline = VK_NULL_HANDLE;

    VkViewport vp = {
        .width = (float)vk->swap_extent.width,
        .height = (float)vk->swap_extent.height,
        .maxDepth = 1.0f,
    };
    VkRect2D scissor = { { 0, 0 }, vk->swap_extent };
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    const struct swm_layout *l = &s->layout;
    float scale = (float)l->scale;
    float vw = (float)vk->swap_extent.width;
    float vh = (float)vk->swap_extent.height;

    if (s->session_lock_active) {
        struct swm_surface *ls = swm_lock_active_surface(s);
        if (ls && swm_lock_surface_mapped(s)) {
            draw_surface_tree(cmd, vk, ls, false, 0, 0, 0, 0,
                              0.0f, 0.0f, vw, vh, vw, vh, scale, 1.0f, 0.0f, 0);
        }
        goto draw_cursor;
    }
    float zoom = (float)(l->overview_zoom.pos > 0.05 ? l->overview_zoom.pos : 1.0);
    float cx = vw * 0.5f;
    float cy = vh * 0.5f;
    double half_lw = l->viewport_w * 0.5;
    double half_lh = l->viewport_h * 0.5;
    struct swm_view *focused_view = swm_layout_focused_view(l);
    struct swm_view *fs_view = (!l->overview_active && zoom > 0.98f)
        ? swm_layout_fullscreen_view_for_ws(l, l->active_ws) : NULL;

    if (fs_view && fs_view->mapped && fs_view->surface) {
        /* Dedicated fullscreen fast path: full output, zero gaps, zero wasted draws */
        draw_surface_tree(cmd, vk, fs_view->surface,
                          fs_view->has_geom, fs_view->geom_x, fs_view->geom_y,
                          fs_view->geom_w, fs_view->geom_h,
                          0.0f, 0.0f, vw, vh, vw, vh, scale, 1.0f, 0.0f, 0);
        draw_popups(cmd, vk, s, vw, vh, scale);
        goto draw_overlay;
    }

    /* 0. wlr-layer-shell BACKGROUND (0) and BOTTOM (1) shelves/wallpapers */
    draw_layer_surfaces(cmd, vk, s, 0, 1, vw, vh, scale, target_output_name);

    /* 1. Draw visible workspaces & columns on the 2D canvas (single pass, zero FBOs) */
    struct swm_workspace *ws;
    wl_list_for_each(ws, &l->workspaces, link) {
        double ws_y = (double)ws->index * l->viewport_h - l->cam_y.pos;
        double half_vis_h = half_lh / (double)zoom;
        if (ws_y + l->viewport_h < half_lh - half_vis_h - 32.0 ||
            ws_y > half_lh + half_vis_h + 32.0) {
            continue;
        }

        /* In Scale Overview (or mid-zoom), draw subtle workspace lane frame */
        if (zoom < 0.995f && vk->dummy_tex) {
            float ov_fade = (1.0f - zoom) / 0.52f;
            if (ov_fade > 1.0f) ov_fade = 1.0f;
            float lane_x = cx + (float)((0.0 - half_lw) * l->scale * zoom);
            float lane_y = cy + (float)((ws_y - half_lh) * l->scale * zoom);
            float lane_w = (float)(l->viewport_w * l->scale * zoom);
            float lane_h = (float)(l->viewport_h * l->scale * zoom);
            bool is_active_ws = (ws == l->active_ws);

            struct swm_push_constants lane = {
                .rect = { lane_x, lane_y, lane_w, lane_h },
                .viewport = { vw, vh },
                .radius_bw = { 12.0f * scale * zoom, 0.0f },
                .mode = 1,
            };
            if (is_active_ws) {
                lane.color[0] = 0.11f; lane.color[1] = 0.13f;
                lane.color[2] = 0.18f; lane.color[3] = 0.85f * ov_fade;
            } else {
                lane.color[0] = 0.08f; lane.color[1] = 0.10f;
                lane.color[2] = 0.13f; lane.color[3] = 0.70f * ov_fade;
            }
            draw_quad(cmd, vk, vk->dummy_tex->desc_set, &lane);

            if (is_active_ws) {
                float lbw = 2.0f * scale;
                struct swm_push_constants lring = {
                    .rect = { lane_x - lbw, lane_y - lbw, lane_w + 2.0f * lbw, lane_h + 2.0f * lbw },
                    .viewport = { vw, vh },
                    .radius_bw = { 12.0f * scale * zoom + lbw, lbw },
                    .color = { fr_r, fr_g, fr_b, 0.45f * ov_fade },
                    .mode = 1,
                };
                draw_quad(cmd, vk, vk->dummy_tex->desc_set, &lring);
            }
        }

        struct swm_column *col;
        wl_list_for_each(col, &ws->columns, link) {
            if (!swm_layout_is_column_visible(l, col)) {
                continue;
            }
            struct swm_view *v;
            wl_list_for_each(v, &col->views, link) {
                if (!v->mapped || !v->surface) continue;

                double lx = v->x - ws->cam_x.pos;
                double ly = v->y + ws_y;
                float sx = cx + (float)((lx - half_lw) * l->scale * zoom);
                float sy = cy + (float)((ly - half_lh) * l->scale * zoom);
                float sw = (float)(v->w * l->scale * zoom);
                float sh = (float)(v->h * l->scale * zoom);
                float r = (float)(l->corner_radius * l->scale * zoom);

                bool clip_sub = !wl_list_empty(&v->surface->subsurfaces);
                if (clip_sub) set_clamped_scissor(cmd, vk, sx, sy, sw, sh);
                draw_surface_tree(cmd, vk, v->surface,
                                  v->has_geom, v->geom_x, v->geom_y, v->geom_w, v->geom_h,
                                  sx, sy, sw, sh, vw, vh, scale, zoom, r, 0);
                if (clip_sub) vkCmdSetScissor(cmd, 0, 1, &scissor);

                /* Analytical SDF focus ring (active window or unfocused urgent attention ring) */
                if ((v == focused_view || v->urgent) && vk->dummy_tex) {
                    float bw = (float)(l->focus_ring_w * scale);
                    struct swm_push_constants ring = {
                        .rect = { sx - bw, sy - bw, sw + 2.0f * bw, sh + 2.0f * bw },
                        .viewport = { vw, vh },
                        .radius_bw = { r + bw, bw },
                        .mode = 1,
                    };
                    if (v == focused_view) {
                        ring.color[0] = fr_r; ring.color[1] = fr_g;
                        ring.color[2] = fr_b; ring.color[3] = 0.95f;
                    } else {
                        /* Distinct amber/coral attention ring for unfocused urgent window */
                        ring.color[0] = 1.0f;  ring.color[1] = 0.48f;
                        ring.color[2] = 0.28f; ring.color[3] = 0.95f;
                    }
                    draw_quad(cmd, vk, vk->dummy_tex->desc_set, &ring);
                }
            }
        }
    }

    /* 1b. Draw floating & sticky PiP windows (back-to-front so head of list is topmost) */
    if (!l->overview_active && zoom > 0.90f) {
        struct swm_view *fv;
        wl_list_for_each_reverse(fv, &l->floating_views, link) {
            if (!fv->mapped || !fv->surface || !swm_layout_is_view_visible(l, fv)) {
                continue;
            }
            float sx = (float)(fv->x * scale);
            float sy = (float)(fv->y * scale);
            float sw = (float)(fv->w * scale);
            float sh = (float)(fv->h * scale);
            float r = (float)(l->corner_radius * scale);

            bool clip_sub = !wl_list_empty(&fv->surface->subsurfaces);
            if (clip_sub) set_clamped_scissor(cmd, vk, sx, sy, sw, sh);
            draw_surface_tree(cmd, vk, fv->surface,
                              fv->has_geom, fv->geom_x, fv->geom_y, fv->geom_w, fv->geom_h,
                              sx, sy, sw, sh, vw, vh, scale, 1.0f, r, 0);
            if (clip_sub) vkCmdSetScissor(cmd, 0, 1, &scissor);

            if (vk->dummy_tex && (fv == focused_view || fv->sticky || fv->urgent)) {
                float bw = (float)(l->focus_ring_w * scale);
                struct swm_push_constants ring = {
                    .rect = { sx - bw, sy - bw, sw + 2.0f * bw, sh + 2.0f * bw },
                    .viewport = { vw, vh },
                    .radius_bw = { r + bw, bw },
                    .mode = 1,
                };
                if (fv->urgent && fv != focused_view) {
                    /* Distinct amber/coral attention ring for unfocused urgent window */
                    ring.color[0] = 1.0f;   ring.color[1] = 0.48f;
                    ring.color[2] = 0.28f;  ring.color[3] = 0.95f;
                } else if (fv->sticky) {
                    /* Warm amber ring signals pinned sticky PiP window */
                    ring.color[0] = 1.0f;   ring.color[1] = 0.76f;
                    ring.color[2] = 0.35f;  ring.color[3] = (fv == focused_view) ? 0.95f : 0.65f;
                } else {
                    ring.color[0] = fr_r;   ring.color[1] = fr_g;
                    ring.color[2] = fr_b;   ring.color[3] = 0.95f;
                }
                draw_quad(cmd, vk, vk->dummy_tex->desc_set, &ring);
            }
        }
    }

    /* 1c. wlr-layer-shell TOP (2) shelves, then XDG popups, then OVERLAY (3) launchers */
    draw_layer_surfaces(cmd, vk, s, 2, 2, vw, vh, scale, target_output_name);
    if (!l->overview_active && zoom > 0.90f) {
        draw_popups(cmd, vk, s, vw, vh, scale);
    }
    draw_layer_surfaces(cmd, vk, s, 3, 3, vw, vh, scale, target_output_name);

    /* 2. Ephemeral 2D spatial minimap (horizontal column pills + vertical workspace pills) */
    if (l->minimap_alpha > 0.01 && vk->dummy_tex) {
        float alpha = (float)l->minimap_alpha;
        if (l->active_ws && l->active_ws->column_count > 1) {
            int cc = l->active_ws->column_count;
            float pill_w = 24.0f * scale;
            float pill_h = 5.0f * scale;
            float pill_gap = 6.0f * scale;
            float total_w = (float)cc * pill_w + (float)(cc - 1) * pill_gap;
            float start_x = (vw - total_w) * 0.5f;
            float y = vh - 10.0f * scale;

            int i = 0;
            struct swm_column *col;
            wl_list_for_each(col, &l->active_ws->columns, link) {
                bool is_foc = (focused_view && focused_view->column == col);
                struct swm_push_constants pill = {
                    .rect = { start_x + (float)i * (pill_w + pill_gap), y, pill_w, pill_h },
                    .viewport = { vw, vh },
                    .radius_bw = { pill_h * 0.5f, 0.0f },
                    .mode = 1,
                };
                if (is_foc) {
                    pill.color[0] = 0.498f; pill.color[1] = 0.784f;
                    pill.color[2] = 1.0f;   pill.color[3] = 0.95f * alpha;
                } else {
                    pill.color[0] = 0.65f;  pill.color[1] = 0.68f;
                    pill.color[2] = 0.74f;  pill.color[3] = 0.45f * alpha;
                }
                draw_quad(cmd, vk, vk->dummy_tex->desc_set, &pill);
                i++;
            }
        }
        if (l->workspace_count > 1) {
            float dot_w = 5.0f * scale;
            float dot_h = 20.0f * scale;
            float dot_gap = 6.0f * scale;
            float total_h = (float)l->workspace_count * dot_h +
                            (float)(l->workspace_count - 1) * dot_gap;
            float x = vw - 10.0f * scale;
            float start_y = (vh - total_h) * 0.5f;

            int i = 0;
            wl_list_for_each(ws, &l->workspaces, link) {
                bool is_act = (ws == l->active_ws);
                struct swm_push_constants dot = {
                    .rect = { x, start_y + (float)i * (dot_h + dot_gap), dot_w, dot_h },
                    .viewport = { vw, vh },
                    .radius_bw = { dot_w * 0.5f, 0.0f },
                    .mode = 1,
                };
                if (is_act) {
                    dot.color[0] = 0.498f; dot.color[1] = 0.784f;
                    dot.color[2] = 1.0f;   dot.color[3] = 0.95f * alpha;
                } else {
                    dot.color[0] = 0.65f;  dot.color[1] = 0.68f;
                    dot.color[2] = 0.74f;  dot.color[3] = 0.40f * alpha;
                }
                draw_quad(cmd, vk, vk->dummy_tex->desc_set, &dot);
                i++;
            }
        }
    }

draw_overlay:
    /* 3. Centered hotkey help overlay modal (closes on any key or click) */
    if (s->show_hotkeys && vk->overlay_tex && vk->dummy_tex) {
        /* Subtle translucent dark backdrop scrim */
        struct swm_push_constants scrim = {
            .rect = { 0.0f, 0.0f, vw, vh },
            .viewport = { vw, vh },
            .radius_bw = { 0.0f, 0.0f },
            .color = { 0.03f, 0.04f, 0.06f, 0.55f },
            .mode = 1,
        };
        draw_quad(cmd, vk, vk->dummy_tex->desc_set, &scrim);

        float ow = (float)vk->overlay_tex->width;
        float oh = (float)vk->overlay_tex->height;
        float max_w = vw - 48.0f;
        float max_h = vh - 48.0f;
        if (max_w > 64.0f && max_h > 64.0f) {
            float fit = 1.0f;
            if (ow > max_w) fit = max_w / ow;
            if (oh * fit > max_h) fit = max_h / oh;
            ow *= fit;
            oh *= fit;
        }
        float ox = (vw - ow) * 0.5f;
        float oy = (vh - oh) * 0.5f;
        float r = 12.0f * scale;

        struct swm_push_constants card = {
            .rect = { ox, oy, ow, oh },
            .viewport = { vw, vh },
            .radius_bw = { r, 0.0f },
            .color = { 1.0f, 1.0f, 1.0f, 1.0f },
            .uv_rect = { 0.0f, 0.0f, 1.0f, 1.0f },
            .mode = 0,
            .opaque = 0,
        };
        draw_quad(cmd, vk, vk->overlay_tex->desc_set, &card);

        /* Crisp SDF border around modal card */
        float bw = 2.0f * scale;
        struct swm_push_constants border = {
            .rect = { ox - bw, oy - bw, ow + 2.0f * bw, oh + 2.0f * bw },
            .viewport = { vw, vh },
            .radius_bw = { r + bw, bw },
            .color = { fr_r, fr_g, fr_b, 0.85f },
            .mode = 1,
        };
        draw_quad(cmd, vk, vk->dummy_tex->desc_set, &border);
    }

    /* 3b. Active drag-and-drop icon surface (follows pointer while mapped) */
    if (!s->session_lock_active && s->dnd_icon && s->dnd_icon->has_buffer &&
        s->dnd_icon->width > 0 && s->dnd_icon->height > 0) {
        struct swm_surface *icon = s->dnd_icon;
        double isc = icon->buffer_scale > 0 ? (double)icon->buffer_scale : 1.0;
        double lw = icon->has_vp_dst ? (double)icon->vp_dst_w : ((double)icon->width / isc);
        double lh = icon->has_vp_dst ? (double)icon->vp_dst_h : ((double)icon->height / isc);
        float ix = (float)(s->pointer_x * scale);
        float iy = (float)(s->pointer_y * scale);
        float iw = (float)(lw * scale);
        float ih = (float)(lh * scale);
        draw_surface_tree(cmd, vk, icon, false, 0, 0, 0, 0,
                          ix, iy, iw, ih, vw, vh, scale, 1.0f, 0.0f, 0);
    }

draw_cursor:
    /* 4. Software cursor fallback on bare-metal DRM when HW cursor plane is unavailable */
    if (vk->is_drm && vk->cursor_tex && s->cursor_mode != SWM_CURSOR_HIDDEN && s->backend &&
        (!s->backend->ops->has_hw_cursor || !s->backend->ops->has_hw_cursor(s->backend))) {
        float cx = (float)(s->pointer_x * scale) - (float)s->cursor_phys_hot_x;
        float cy = (float)(s->pointer_y * scale) - (float)s->cursor_phys_hot_y;
        struct swm_push_constants cur = {
            .rect = { cx, cy, (float)SWM_CURSOR_SIZE, (float)SWM_CURSOR_SIZE },
            .viewport = { vw, vh },
            .radius_bw = { 0.0f, 0.0f },
            .color = { 1.0f, 1.0f, 1.0f, 1.0f },
            .uv_rect = { 0.0f, 0.0f, 1.0f, 1.0f },
            .mode = 0,
            .opaque = 0,
        };
        draw_quad(cmd, vk, vk->cursor_tex->desc_set, &cur);
    }

    vkCmdEndRenderPass(cmd);
}

static void sync_viewport_before_pass(struct swm_vk *vk, struct swm_server *s) {
    double sc = s->layout.scale > 0.0 ? s->layout.scale : 1.0;
    double expected_lw = (double)vk->swap_extent.width / sc;
    double expected_lh = (double)vk->swap_extent.height / sc;
    if (fabs(s->layout.viewport_w - expected_lw) > 1.0 ||
        fabs(s->layout.viewport_h - expected_lh) > 1.0) {
        swm_layout_resize_viewport(&s->layout, expected_lw, expected_lh, sc);
        swm_layer_arrange(s);
        swm_lock_surface_reconfigure(s);
        swm_configure_all_views(s);
        swm_xdg_output_notify_all(s);
    }
}

bool swm_vk_render_frame(struct swm_vk *vk, struct swm_server *s) {
    if (!vk || !vk->device || vk->is_drm || vk->device_lost) return false;
    if (!vk->server && s) vk->server = s;

    if (vk->need_recreate) {
        VkResult wi = vkDeviceWaitIdle(vk->device);
        if (wi == VK_ERROR_DEVICE_LOST) {
            vk_handle_error(vk, wi, "vkDeviceWaitIdle(recreate)");
            return false;
        }
        destroy_swapchain(vk);
        if (!create_swapchain(vk, vk->target_w, vk->target_h)) {
            return false;
        }
        vk->need_recreate = false;
    }

    sync_viewport_before_pass(vk, s);

    uint32_t fi = vk->frame_idx;
    if (!prepare_frame_slot(vk)) {
        return false;
    }

    uint32_t img_idx = 0;
    VkResult acq = vkAcquireNextImageKHR(vk->device, vk->swapchain, SWM_VK_WAIT_TIMEOUT_NS,
                                         vk->img_avail[fi], VK_NULL_HANDLE, &img_idx);
    if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
        vk_handle_error(vk, acq, "vkAcquireNextImageKHR");
        return false;
    }

    vkResetFences(vk->device, 1, &vk->in_flight[fi]);
    vk->frame_fence_waited = false;
    VkCommandBuffer cmd = vk->cmd_bufs[fi];
    vkResetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vkBeginCommandBuffer(cmd, &bi);

    record_pending_shm_uploads(cmd, vk, fi);
    barrier_dmabuf_surfaces(cmd, vk, s, true);
    record_scene_pass(cmd, vk, s, vk->framebuffers[img_idx], NULL);
    barrier_dmabuf_surfaces(cmd, vk, s, false);

    vkEndCommandBuffer(cmd);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &vk->img_avail[fi],
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &vk->render_done[fi],
    };
    VkResult sub = vkQueueSubmit(vk->gfx_queue, 1, &si, vk->in_flight[fi]);
    if (sub != VK_SUCCESS) {
        vk_handle_error(vk, sub, "vkQueueSubmit");
        if (!vk->device_lost) {
            vk->need_recreate = true;
            VkFenceCreateInfo fci = {
                .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                .flags = VK_FENCE_CREATE_SIGNALED_BIT,
            };
            VkFence fresh = VK_NULL_HANDLE;
            if (vkCreateFence(vk->device, &fci, NULL, &fresh) == VK_SUCCESS) {
                vkDestroyFence(vk->device, vk->in_flight[fi], NULL);
                vk->in_flight[fi] = fresh;
            }
        }
        return false;
    }
    vk->last_rendered_img_idx = img_idx;
    vk->last_rendered_frame_idx = fi;
    vk->has_rendered_frame = true;

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &vk->render_done[fi],
        .swapchainCount = 1,
        .pSwapchains = &vk->swapchain,
        .pImageIndices = &img_idx,
    };
    VkResult pres = vkQueuePresentKHR(vk->gfx_queue, &pi);
    if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
        vk->need_recreate = true;
    } else if (pres != VK_SUCCESS) {
        vk_handle_error(vk, pres, "vkQueuePresentKHR");
        if (pres == VK_ERROR_DEVICE_LOST || pres == VK_ERROR_SURFACE_LOST_KHR) {
            return false;
        }
    }

    vk->frame_idx = (fi + 1) % MAX_FRAMES_IN_FLIGHT;
    return true;
}

bool swm_vk_render_drm_frame_ex(struct swm_vk *vk, struct swm_server *s, uint32_t fb_idx,
                                int *out_fence_fd) {
    if (out_fence_fd) *out_fence_fd = -1;
    if (!vk || !vk->device || !vk->is_drm || vk->device_lost || fb_idx >= vk->swap_img_count) {
        return false;
    }
    if (!vk->server && s) vk->server = s;

    sync_viewport_before_pass(vk, s);

    uint32_t fi = vk->frame_idx;
    if (!prepare_frame_slot(vk)) {
        return false;
    }

    bool need_sw_cursor = s->backend &&
        (!s->backend->ops->has_hw_cursor || !s->backend->ops->has_hw_cursor(s->backend));
    if (need_sw_cursor && s->cursor_dirty && vk->cursor_tex) {
        struct swm_surface tmp = { .vk_tex = vk->cursor_tex, .vk_tex_owned = true };
        swm_vk_upload_shm(vk, &tmp, s->cursor_pixels, SWM_CURSOR_SIZE, SWM_CURSOR_SIZE,
                          SWM_CURSOR_SIZE * 4, 0, 0, 0,
                          SWM_CURSOR_SIZE, SWM_CURSOR_SIZE, true);
        s->cursor_dirty = false;
    }

    vkResetFences(vk->device, 1, &vk->in_flight[fi]);
    vk->frame_fence_waited = false;
    VkCommandBuffer cmd = vk->cmd_bufs[fi];
    vkResetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vkBeginCommandBuffer(cmd, &bi);

    struct swm_workspace *saved_primary_ws = s->layout.active_ws;
    double saved_primary_cam_y = s->layout.cam_y.pos;
    bool overridden_primary_ws = false;
    if (s->output_head_count > 1) {
        const char *prim_name = (s->backend && s->backend->ops && s->backend->ops->get_output_name)
            ? s->backend->ops->get_output_name(s->backend) : NULL;
        int prim_idx = 0;
        if (prim_name && prim_name[0] != '\0') {
            for (int i = 0; i < s->output_head_count; i++) {
                if (strcmp(s->output_heads[i].name, prim_name) == 0) {
                    prim_idx = i;
                    break;
                }
            }
        }
        if (s->output_heads[prim_idx].enabled &&
            (!s->layout.active_ws ||
             s->output_heads[prim_idx].active_workspace != s->layout.active_ws->index)) {
            int want_ws = s->output_heads[prim_idx].active_workspace;
            struct swm_workspace *target_ws = NULL;
            struct swm_workspace *ws;
            wl_list_for_each(ws, &s->layout.workspaces, link) {
                if (ws->index == want_ws) {
                    target_ws = ws;
                    break;
                }
            }
            s->layout.active_ws = target_ws;
            s->layout.cam_y.pos = (double)want_ws * s->layout.viewport_h;
            overridden_primary_ws = true;
        }
    }

    record_pending_shm_uploads(cmd, vk, fi);
    barrier_dmabuf_surfaces(cmd, vk, s, true);
    if (vk->has_foreign_queue_ext && fb_idx < 4 && vk->swap_img_initialized[fb_idx]) {
        /* Matching queue-family acquire barrier from KMS foreign queue before rendering */
        VkImageMemoryBarrier scanout_acq = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
            .dstQueueFamilyIndex = vk->gfx_family,
            .image = vk->swap_images[fb_idx],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, 0, NULL, 0, NULL, 1, &scanout_acq);
    }
    record_scene_pass(cmd, vk, s, vk->framebuffers[fb_idx], NULL);
    barrier_dmabuf_surfaces(cmd, vk, s, false);

    if (overridden_primary_ws) {
        s->layout.active_ws = saved_primary_ws;
        s->layout.cam_y.pos = saved_primary_cam_y;
    }

    /* Release scanout BO to KMS display engine */
    VkImageMemoryBarrier scanout_rel = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = 0,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = vk->has_foreign_queue_ext ? vk->gfx_family : VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = vk->has_foreign_queue_ext ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED,
        .image = vk->swap_images[fb_idx],
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &scanout_rel);

    vkEndCommandBuffer(cmd);

    bool export_sync = (out_fence_fd != NULL && vk->has_ext_sem_fd_ext &&
                        vk->get_sem_fd != NULL && vk->drm_sync_sem[fi] != VK_NULL_HANDLE);
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = export_sync ? 1u : 0u,
        .pSignalSemaphores = export_sync ? &vk->drm_sync_sem[fi] : NULL,
    };
    VkResult sub = vkQueueSubmit(vk->gfx_queue, 1, &si, vk->in_flight[fi]);
    if (sub != VK_SUCCESS) {
        vk_handle_error(vk, sub, "vkQueueSubmit(drm)");
        if (!vk->device_lost) {
            VkFenceCreateInfo fci = {
                .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                .flags = VK_FENCE_CREATE_SIGNALED_BIT,
            };
            VkFence fresh = VK_NULL_HANDLE;
            if (vkCreateFence(vk->device, &fci, NULL, &fresh) == VK_SUCCESS) {
                vkDestroyFence(vk->device, vk->in_flight[fi], NULL);
                vk->in_flight[fi] = fresh;
            }
        }
        return false;
    }
    if (fb_idx < 4) {
        vk->swap_img_initialized[fb_idx] = true;
    }
    if (export_sync) {
        VkSemaphoreGetFdInfoKHR gfdi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
            .semaphore = vk->drm_sync_sem[fi],
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        int sfd = -1;
        if (vk->get_sem_fd(vk->device, &gfdi, &sfd) == VK_SUCCESS && sfd >= 0) {
            *out_fence_fd = sfd;
        } else {
            /* Wait on GPU work and recreate semaphore so it is never reused in a signaled state */
            VkResult wr = vkWaitForFences(vk->device, 1, &vk->in_flight[fi], VK_TRUE, SWM_VK_WAIT_TIMEOUT_NS);
            if (wr != VK_SUCCESS) {
                vk_handle_error(vk, wr, "vkWaitForFences(drm_sync_export)");
                return false;
            }
            vkDestroySemaphore(vk->device, vk->drm_sync_sem[fi], NULL);
            vk->drm_sync_sem[fi] = VK_NULL_HANDLE;
            VkExportSemaphoreCreateInfo esci = {
                .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
                .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
            };
            VkSemaphoreCreateInfo ssci = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                .pNext = &esci,
            };
            if (vkCreateSemaphore(vk->device, &ssci, NULL, &vk->drm_sync_sem[fi]) != VK_SUCCESS) {
                vk->drm_sync_sem[fi] = VK_NULL_HANDLE;
            }
        }
    }
    if (vk->drm_sync_submit && (!out_fence_fd || *out_fence_fd < 0)) {
        /* Fallback synchronous wait when atomic IN_FENCE_FD sync_file export is unavailable */
        VkResult wr = vkWaitForFences(vk->device, 1, &vk->in_flight[fi], VK_TRUE, SWM_VK_WAIT_TIMEOUT_NS);
        if (wr != VK_SUCCESS) {
            vk_handle_error(vk, wr, "vkWaitForFences(drm_sync_submit)");
            return false;
        }
        swm_vk_poll_releases(vk);
        vk->staging_used[fi] = 0;
    }

    vk->frame_idx = (fi + 1) % MAX_FRAMES_IN_FLIGHT;
    vk->frame_fence_waited = false;
    vk->last_rendered_img_idx = fb_idx;
    vk->last_rendered_frame_idx = fi;
    vk->has_rendered_frame = true;
    return true;
}

bool swm_vk_render_drm_frame(struct swm_vk *vk, struct swm_server *s, uint32_t fb_idx) {
    return swm_vk_render_drm_frame_ex(vk, s, fb_idx, NULL);
}

void swm_vk_remove_drm_target(struct swm_vk *vk, int target_id) {
    if (!vk || !vk->device || target_id < 0 || target_id >= SWM_VK_MAX_EXTRA_TARGETS) {
        return;
    }
    struct swm_vk_drm_target *t = &vk->extra_targets[target_id];
    if (!t->active && t->fb_count == 0 && !t->cmd_bufs[0] && !t->in_flight[0]) {
        return;
    }
    if (!vk->device_lost) {
        vkDeviceWaitIdle(vk->device);
    }
    for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (t->in_flight[i]) {
            vkDestroyFence(vk->device, t->in_flight[i], NULL);
            t->in_flight[i] = VK_NULL_HANDLE;
        }
        if (t->cmd_bufs[i] && vk->cmd_pool) {
            vkFreeCommandBuffers(vk->device, vk->cmd_pool, 1, &t->cmd_bufs[i]);
            t->cmd_bufs[i] = VK_NULL_HANDLE;
        }
    }
    for (uint32_t i = 0; i < 4; i++) {
        if (t->framebuffers[i]) vkDestroyFramebuffer(vk->device, t->framebuffers[i], NULL);
        if (t->views[i]) vkDestroyImageView(vk->device, t->views[i], NULL);
        if (t->images[i]) vkDestroyImage(vk->device, t->images[i], NULL);
        if (t->mems[i]) vkFreeMemory(vk->device, t->mems[i], NULL);
    }
    memset(t, 0, sizeof(*t));
}

int swm_vk_add_drm_target(struct swm_vk *vk, const struct swm_drm_fb_desc *fbs, uint32_t fb_count) {
    if (!vk || !vk->is_drm || !vk->device || vk->device_lost ||
        !fbs || fb_count == 0 || fb_count > 4 ||
        fbs[0].width == 0 || fbs[0].height == 0) {
        return -1;
    }
    int slot = -1;
    for (int i = 0; i < SWM_VK_MAX_EXTRA_TARGETS; i++) {
        if (!vk->extra_targets[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return -1;

    struct swm_vk_drm_target *t = &vk->extra_targets[slot];
    memset(t, 0, sizeof(*t));
    t->fb_count = fb_count;
    t->extent.width = fbs[0].width;
    t->extent.height = fbs[0].height;

    for (uint32_t i = 0; i < fb_count; i++) {
        if (!swm_drm_scanout_modifier_supported(fbs[i].modifier, vk->has_drm_mod_ext)) {
            swm_vk_remove_drm_target(vk, slot);
            return -1;
        }
        int dup_fd = fcntl(fbs[i].dmabuf_fd, F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) {
            swm_vk_remove_drm_target(vk, slot);
            return -1;
        }
        VkExternalMemoryImageCreateInfo ext_info = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        };
        VkSubresourceLayout plane_layout = {
            .offset = fbs[i].offset,
            .rowPitch = fbs[i].stride,
        };
        VkImageDrmFormatModifierExplicitCreateInfoEXT mod_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
            .pNext = &ext_info,
            .drmFormatModifier = fbs[i].modifier,
            .drmFormatModifierPlaneCount = 1,
            .pPlaneLayouts = &plane_layout,
        };
        bool use_mod = vk->has_drm_mod_ext && (fbs[i].modifier != DRM_FORMAT_MOD_INVALID);
        VkImageCreateInfo img_ci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = use_mod ? (const void *)&mod_info : (const void *)&ext_info,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = vk->swap_format,
            .extent = { fbs[i].width, fbs[i].height, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = use_mod ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        if (vkCreateImage(vk->device, &img_ci, NULL, &t->images[i]) != VK_SUCCESS) {
            close(dup_fd);
            swm_vk_remove_drm_target(vk, slot);
            return -1;
        }

        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(vk->device, t->images[i], &mr);
        uint32_t valid_bits = mr.memoryTypeBits;
        if (vk->get_mem_fd_props) {
            VkMemoryFdPropertiesKHR fdp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
            if (vk->get_mem_fd_props(vk->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                                     dup_fd, &fdp) == VK_SUCCESS) {
                valid_bits &= fdp.memoryTypeBits;
            }
        }
        uint32_t mtype = find_mem_type(vk->phys_dev, valid_bits, 0);
        if (mtype == UINT32_MAX) {
            close(dup_fd);
            swm_vk_remove_drm_target(vk, slot);
            return -1;
        }
        VkImportMemoryFdInfoKHR imp = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
            .fd = dup_fd,
        };
        VkMemoryDedicatedAllocateInfo ded = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .pNext = &imp,
            .image = t->images[i],
        };
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &ded,
            .allocationSize = mr.size,
            .memoryTypeIndex = mtype,
        };
        if (vkAllocateMemory(vk->device, &mai, NULL, &t->mems[i]) != VK_SUCCESS) {
            close(dup_fd);
            swm_vk_remove_drm_target(vk, slot);
            return -1;
        }
        vkBindImageMemory(vk->device, t->images[i], t->mems[i], 0);

        VkImageViewCreateInfo ivci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = t->images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = vk->swap_format,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        if (vkCreateImageView(vk->device, &ivci, NULL, &t->views[i]) != VK_SUCCESS) {
            swm_vk_remove_drm_target(vk, slot);
            return -1;
        }
        VkFramebufferCreateInfo fbci = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = vk->render_pass,
            .attachmentCount = 1,
            .pAttachments = &t->views[i],
            .width = fbs[i].width,
            .height = fbs[i].height,
            .layers = 1,
        };
        if (vkCreateFramebuffer(vk->device, &fbci, NULL, &t->framebuffers[i]) != VK_SUCCESS) {
            swm_vk_remove_drm_target(vk, slot);
            return -1;
        }
    }

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = MAX_FRAMES_IN_FLIGHT,
    };
    if (vkAllocateCommandBuffers(vk->device, &cbai, t->cmd_bufs) != VK_SUCCESS) {
        swm_vk_remove_drm_target(vk, slot);
        return -1;
    }
    VkFenceCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (vkCreateFence(vk->device, &fci, NULL, &t->in_flight[i]) != VK_SUCCESS) {
            swm_vk_remove_drm_target(vk, slot);
            return -1;
        }
    }

    t->active = true;
    return slot;
}

bool swm_vk_render_drm_target(struct swm_vk *vk, struct swm_server *s, int target_id,
                              uint32_t fb_idx, int ws_index, double out_scale,
                              const char *output_name) {
    if (!vk || !s || !vk->device || !vk->is_drm || vk->device_lost ||
        target_id < 0 || target_id >= SWM_VK_MAX_EXTRA_TARGETS) {
        return false;
    }
    struct swm_vk_drm_target *t = &vk->extra_targets[target_id];
    if (!t->active || fb_idx >= t->fb_count) return false;

    if (vk->pending_upload_count > 0) {
        if (!prepare_frame_slot(vk)) return false;
        if (!flush_pending_uploads_sync(vk, vk->frame_idx)) return false;
    }

    uint32_t tfi = t->frame_idx;
    VkResult wr = vkWaitForFences(vk->device, 1, &t->in_flight[tfi], VK_TRUE, SWM_VK_WAIT_TIMEOUT_NS);
    if (wr != VK_SUCCESS) {
        vk_handle_error(vk, wr, "vkWaitForFences(drm_target)");
        return false;
    }
    vkResetFences(vk->device, 1, &t->in_flight[tfi]);
    VkCommandBuffer cmd = t->cmd_bufs[tfi];
    vkResetCommandBuffer(cmd, 0);

    /* Save primary extent & layout view state; never call sync_viewport_before_pass or clear cursor_dirty */
    VkExtent2D saved_ext = vk->swap_extent;
    struct swm_workspace *saved_ws = s->layout.active_ws;
    double saved_cam_y = s->layout.cam_y.pos;
    double saved_scale = s->layout.scale;
    double saved_vw = s->layout.viewport_w;
    double saved_vh = s->layout.viewport_h;

    vk->swap_extent = t->extent;
    double sc = out_scale > 0.0 ? out_scale : (saved_scale > 0.0 ? saved_scale : 1.0);
    s->layout.scale = sc;
    s->layout.viewport_w = (double)t->extent.width / sc;
    s->layout.viewport_h = (double)t->extent.height / sc;

    struct swm_workspace *target_ws = NULL;
    struct swm_workspace *ws;
    wl_list_for_each(ws, &s->layout.workspaces, link) {
        if (ws->index == ws_index) {
            target_ws = ws;
            break;
        }
    }
    s->layout.active_ws = target_ws;
    s->layout.cam_y.pos = (double)ws_index * s->layout.viewport_h;

    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vkBeginCommandBuffer(cmd, &bi);

    barrier_dmabuf_surfaces(cmd, vk, s, true);
    if (vk->has_foreign_queue_ext && fb_idx < 4 && t->img_initialized[fb_idx]) {
        VkImageMemoryBarrier scanout_acq = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
            .dstQueueFamilyIndex = vk->gfx_family,
            .image = t->images[fb_idx],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, 0, NULL, 0, NULL, 1, &scanout_acq);
    }
    record_scene_pass(cmd, vk, s, t->framebuffers[fb_idx], output_name);
    barrier_dmabuf_surfaces(cmd, vk, s, false);

    VkImageMemoryBarrier scanout_rel = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = 0,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = vk->has_foreign_queue_ext ? vk->gfx_family : VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = vk->has_foreign_queue_ext ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED,
        .image = t->images[fb_idx],
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &scanout_rel);
    vkEndCommandBuffer(cmd);

    /* Restore primary state immediately after command recording */
    vk->swap_extent = saved_ext;
    s->layout.active_ws = saved_ws;
    s->layout.cam_y.pos = saved_cam_y;
    s->layout.scale = saved_scale;
    s->layout.viewport_w = saved_vw;
    s->layout.viewport_h = saved_vh;

    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    VkResult sub = vkQueueSubmit(vk->gfx_queue, 1, &si, t->in_flight[tfi]);
    if (sub != VK_SUCCESS) {
        vk_handle_error(vk, sub, "vkQueueSubmit(drm_target)");
        if (!vk->device_lost) {
            VkFenceCreateInfo fci = {
                .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                .flags = VK_FENCE_CREATE_SIGNALED_BIT,
            };
            VkFence fresh = VK_NULL_HANDLE;
            if (vkCreateFence(vk->device, &fci, NULL, &fresh) == VK_SUCCESS) {
                vkDestroyFence(vk->device, t->in_flight[tfi], NULL);
                t->in_flight[tfi] = fresh;
            }
        }
        return false;
    }
    if (fb_idx < 4) {
        t->img_initialized[fb_idx] = true;
    }
    if (vk->drm_sync_submit) {
        VkResult swr = vkWaitForFences(vk->device, 1, &t->in_flight[tfi], VK_TRUE, SWM_VK_WAIT_TIMEOUT_NS);
        if (swr != VK_SUCCESS) {
            vk_handle_error(vk, swr, "vkWaitForFences(drm_target_sync)");
            return false;
        }
    }
    t->frame_idx = (tfi + 1) % MAX_FRAMES_IN_FLIGHT;
    return true;
}

bool swm_vk_get_extent(const struct swm_vk *vk, uint32_t *out_w, uint32_t *out_h) {
    if (!vk || !out_w || !out_h) return false;
    if (vk->swap_extent.width == 0 || vk->swap_extent.height == 0) return false;
    *out_w = vk->swap_extent.width;
    *out_h = vk->swap_extent.height;
    return true;
}

static bool ensure_readback_buf(struct swm_vk *vk, VkDeviceSize size) {
    if (vk->readback_cap >= size && vk->readback_buf != VK_NULL_HANDLE && vk->readback_ptr) {
        return true;
    }
    if (vk->readback_ptr) {
        vkUnmapMemory(vk->device, vk->readback_mem);
        vk->readback_ptr = NULL;
    }
    if (vk->readback_buf) vkDestroyBuffer(vk->device, vk->readback_buf, NULL);
    if (vk->readback_mem) vkFreeMemory(vk->device, vk->readback_mem, NULL);
    vk->readback_buf = VK_NULL_HANDLE;
    vk->readback_mem = VK_NULL_HANDLE;
    vk->readback_cap = 0;

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vkCreateBuffer(vk->device, &bci, NULL, &vk->readback_buf) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(vk->device, vk->readback_buf, &mr);
    bool coherent = true;
    uint32_t mtype = find_mem_type(vk->phys_dev, mr.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_CACHED_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mtype == UINT32_MAX) {
        mtype = find_mem_type(vk->phys_dev, mr.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                              VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mtype != UINT32_MAX) {
            coherent = false;
        } else {
            mtype = find_mem_type(vk->phys_dev, mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
    }
    if (mtype == UINT32_MAX) {
        vkDestroyBuffer(vk->device, vk->readback_buf, NULL);
        vk->readback_buf = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mtype,
    };
    if (vkAllocateMemory(vk->device, &mai, NULL, &vk->readback_mem) != VK_SUCCESS) {
        vkDestroyBuffer(vk->device, vk->readback_buf, NULL);
        vk->readback_buf = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(vk->device, vk->readback_buf, vk->readback_mem, 0);
    if (vkMapMemory(vk->device, vk->readback_mem, 0, VK_WHOLE_SIZE, 0,
                    &vk->readback_ptr) != VK_SUCCESS) {
        vk->readback_ptr = NULL;
        vkFreeMemory(vk->device, vk->readback_mem, NULL);
        vkDestroyBuffer(vk->device, vk->readback_buf, NULL);
        vk->readback_mem = VK_NULL_HANDLE;
        vk->readback_buf = VK_NULL_HANDLE;
        return false;
    }
    vk->readback_cap = size;
    vk->readback_coherent = coherent;
    return true;
}

bool swm_vk_readback_region(struct swm_vk *vk, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h,
                            void *dst_pixels, uint32_t dst_stride) {
    if (!vk || !vk->device || !vk->swap_images || !vk->has_rendered_frame ||
        !vk->swap_can_transfer_src || !dst_pixels || w == 0 || h == 0) {
        return false;
    }
    if (vk->last_rendered_img_idx >= vk->swap_img_count) return false;
    if (x >= vk->swap_extent.width || y >= vk->swap_extent.height ||
        w > vk->swap_extent.width - x || h > vk->swap_extent.height - y) {
        return false;
    }
    if ((uint64_t)dst_stride < (uint64_t)w * 4ULL || (dst_stride & 3u) != 0u) return false;

    VkDeviceSize byte_size = (VkDeviceSize)w * (VkDeviceSize)h * 4ULL;
    if (!ensure_readback_buf(vk, byte_size)) return false;
    vk->readback_last_used_ns = swm_now_ns();

    /* Ensure the last rendered frame has completed before copying from its scanout image */
    if (vk->device_lost) return false;
    VkResult wr = vkWaitForFences(vk->device, 1, &vk->in_flight[vk->last_rendered_frame_idx],
                                  VK_TRUE, SWM_VK_WAIT_TIMEOUT_NS);
    if (wr != VK_SUCCESS) {
        vk_handle_error(vk, wr, "vkWaitForFences(readback)");
        return false;
    }

    VkImage src_img = vk->swap_images[vk->last_rendered_img_idx];
    VkImageLayout orig_layout = vk->is_drm
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    bool foreign_xfer = vk->is_drm && vk->has_foreign_queue_ext;

    VkCommandBuffer cmd = begin_oneshot_cmd(vk);
    if (cmd == VK_NULL_HANDLE) return false;
    VkImageMemoryBarrier pre_bar = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = orig_layout,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = foreign_xfer ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = foreign_xfer ? vk->gfx_family : VK_QUEUE_FAMILY_IGNORED,
        .image = src_img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &pre_bar);

    VkBufferImageCopy region = {
        .bufferOffset = 0,
        .bufferRowLength = w,
        .bufferImageHeight = h,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { (int32_t)x, (int32_t)y, 0 },
        .imageExtent = { w, h, 1 },
    };
    vkCmdCopyImageToBuffer(cmd, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           vk->readback_buf, 1, &region);

    VkImageMemoryBarrier post_bar = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .newLayout = orig_layout,
        .srcQueueFamilyIndex = foreign_xfer ? vk->gfx_family : VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = foreign_xfer ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED,
        .image = src_img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &post_bar);
    if (!end_oneshot_cmd(vk, cmd)) return false;

    if (!vk->readback_coherent) {
        VkMappedMemoryRange range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = vk->readback_mem,
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        };
        vkInvalidateMappedMemoryRanges(vk->device, 1, &range);
    }

    const uint8_t *src = (const uint8_t *)vk->readback_ptr;
    uint8_t *dst = (uint8_t *)dst_pixels;
    size_t row_bytes = (size_t)w * 4u;
    bool swap_rb = (vk->swap_format == VK_FORMAT_R8G8B8A8_UNORM ||
                    vk->swap_format == VK_FORMAT_R8G8B8A8_SRGB);

    for (uint32_t row = 0; row < h; row++) {
        const uint8_t *srow = src + (size_t)row * row_bytes;
        uint8_t *drow = dst + (size_t)row * (size_t)dst_stride;
        if (!swap_rb) {
            memcpy(drow, srow, row_bytes);
        } else {
            for (uint32_t col = 0; col < w; col++) {
                uint32_t px;
                memcpy(&px, srow + col * 4u, sizeof(px));
                px = (px & 0xFF00FF00u) |
                     ((px & 0x00FF0000u) >> 16) |
                     ((px & 0x000000FFu) << 16);
                memcpy(drow + col * 4u, &px, sizeof(px));
            }
        }
    }
    vk->readback_last_used_ns = swm_now_ns();
    if (vk->readback_cap > (8ULL * 1024ULL * 1024ULL) &&
        vk->server && wl_list_empty(&vk->server->screencopy_pending)) {
        /* Immediately reclaim large one-shot 4K readback allocations (~33 MiB) */
        if (vk->readback_ptr) {
            vkUnmapMemory(vk->device, vk->readback_mem);
            vk->readback_ptr = NULL;
        }
        vkDestroyBuffer(vk->device, vk->readback_buf, NULL);
        if (vk->readback_mem) vkFreeMemory(vk->device, vk->readback_mem, NULL);
        vk->readback_buf = VK_NULL_HANDLE;
        vk->readback_mem = VK_NULL_HANDLE;
        vk->readback_cap = 0;
    }
    return true;
}
