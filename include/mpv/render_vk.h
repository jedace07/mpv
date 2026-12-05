/* Copyright (C) 2026 the mpv developers
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef MPV_CLIENT_API_RENDER_VK_H_
#define MPV_CLIENT_API_RENDER_VK_H_

#include "render.h"

#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Vulkan backend
 * --------------
 *
 * This header contains definitions for using Vulkan with the render.h API.
 *
 * API use
 * -------
 *
 * The mpv_render_* API is used. That API supports multiple backends, and this
 * section documents specifics for the Vulkan backend.
 *
 * Use mpv_render_context_create() with MPV_RENDER_PARAM_API_TYPE set to
 * MPV_RENDER_API_TYPE_VULKAN, and MPV_RENDER_PARAM_VULKAN_INIT_PARAMS provided.
 *
 * Call mpv_render_context_render() with MPV_RENDER_PARAM_VULKAN_FBO to render
 * the video frame to a VkImage, and optionally MPV_RENDER_PARAM_VULKAN_SYNC to
 * synchronize with it on the GPU. The API user is responsible for creating and
 * presenting the image (for example, via a VkSwapchainKHR).
 *
 * Vulkan device
 * -------------
 *
 * The API user owns the VkInstance and VkDevice, which mpv shares through
 * libplacebo's pl_vulkan_import(). They must outlive the render context.
 *
 * The instance must have been created with an apiVersion that libplacebo
 * supports (PL_VK_MIN_VERSION, Vulkan 1.2 or later with current libplacebo).
 * The device must have been created with all features in libplacebo's
 * pl_vulkan_required_features enabled. Enabling the extensions and features in
 * pl_vulkan_recommended_extensions and pl_vulkan_recommended_features is
 * recommended, but optional.
 *
 * mpv submits its work to queues of the queue families listed in
 * mpv_vulkan_init_params. If the API user submits to the same queues from other
 * threads, it has to provide the lock_queue/unlock_queue callbacks, unless the
 * device was created with VK_KHR_internally_synchronized_queues.
 *
 * Threading
 * ---------
 *
 * Any thread may call the mpv_render_* functions with this backend, subject to
 * the general restrictions described in render.h.
 *
 * Hardware decoding
 * -----------------
 *
 * Only copy-back hardware decoding (like vaapi-copy or vulkan-copy) is
 * currently supported with this backend.
 */

/**
 * A set of queues of a single queue family, as created with the VkDevice.
 */
typedef struct mpv_vulkan_queue {
    /**
     * The queue family index.
     */
    uint32_t family;
    /**
     * The number of queues of this family that the VkDevice was created with.
     * mpv may use any queue with an index lower than this. If 0, the queue
     * family is not used.
     */
    uint32_t count;
} mpv_vulkan_queue;

/**
 * For initializing the mpv Vulkan state via MPV_RENDER_PARAM_VULKAN_INIT_PARAMS.
 */
typedef struct mpv_vulkan_init_params {
    /**
     * The VkInstance the VkDevice was created from. Required.
     */
    VkInstance instance;

    /**
     * Pointer to vkGetInstanceProcAddr. If NULL, the one linked into mpv is
     * used.
     */
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;

    /**
     * The VkPhysicalDevice the VkDevice was created for. Required.
     */
    VkPhysicalDevice physical_device;

    /**
     * The VkDevice to render with. Required.
     */
    VkDevice device;

    /**
     * The device extensions that the VkDevice was created with. Instance
     * extensions must not be included.
     */
    const char *const *extensions;
    int num_extensions;

    /**
     * The features that the VkDevice was created with, including the structs
     * in the pNext chain. This must include the features required by
     * libplacebo (see above).
     */
    const VkPhysicalDeviceFeatures2 *features;

    /**
     * The queues mpv may use. queue_graphics is required, and its family must
     * support VK_QUEUE_GRAPHICS_BIT. queue_compute and queue_transfer are
     * optional dedicated queues that support VK_QUEUE_COMPUTE_BIT and
     * VK_QUEUE_TRANSFER_BIT respectively. They may refer to the same queue
     * family as queue_graphics.
     */
    mpv_vulkan_queue queue_graphics;
    mpv_vulkan_queue queue_compute;
    mpv_vulkan_queue queue_transfer;

    /**
     * Optional functions for locking the queues, if they are used by the API
     * user from other threads. They are called with queue_ctx, the queue
     * family index and the queue index. Either both or none must be set.
     */
    void (*lock_queue)(void *queue_ctx, uint32_t family, uint32_t index);
    void (*unlock_queue)(void *queue_ctx, uint32_t family, uint32_t index);
    void *queue_ctx;
} mpv_vulkan_init_params;

/**
 * For MPV_RENDER_PARAM_VULKAN_FBO.
 */
typedef struct mpv_vulkan_fbo {
    /**
     * The VkImage to render into. It must be a 2D image created on the
     * VkDevice that was passed to mpv_render_context_create(), with one mip
     * level, one array layer and one sample. Its format must be renderable,
     * like VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
     * VK_FORMAT_A2B10G10R10_UNORM_PACK32 or VK_FORMAT_R16G16B16A16_SFLOAT.
     * sRGB formats are not supported.
     *
     * If the image is created with VK_SHARING_MODE_EXCLUSIVE, the API user
     * must use it on the queue family of queue_graphics.
     *
     * The image is owned by the API user. mpv keeps no reference to it after
     * mpv_render_context_render() returns.
     */
    VkImage image;

    /**
     * The format the image was created with.
     */
    VkFormat format;

    /**
     * The usage flags the image was created with. They must include
     * VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT. Including
     * VK_IMAGE_USAGE_TRANSFER_DST_BIT is recommended.
     */
    VkImageUsageFlags usage;

    /**
     * The size of the image in pixels.
     */
    int w, h;

    /**
     * The layout of the image when mpv starts to use it, which is after the
     * wait semaphore of MPV_RENDER_PARAM_VULKAN_SYNC fires, if one is given.
     * VK_IMAGE_LAYOUT_UNDEFINED may be used if the contents of the image can be
     * discarded.
     */
    VkImageLayout current_layout;

    /**
     * The layout mpv transitions the image to after rendering, for example
     * VK_IMAGE_LAYOUT_PRESENT_SRC_KHR. It must not be VK_IMAGE_LAYOUT_UNDEFINED
     * or VK_IMAGE_LAYOUT_PREINITIALIZED.
     */
    VkImageLayout target_layout;
} mpv_vulkan_fbo;

/**
 * For MPV_RENDER_PARAM_VULKAN_SYNC.
 *
 * Without this parameter, or with signal_semaphore set to VK_NULL_HANDLE,
 * mpv_render_context_render() waits until rendering has finished on the GPU
 * before it returns. This is simple, but stalls the CPU.
 */
typedef struct mpv_vulkan_sync {
    /**
     * A semaphore mpv waits on before it uses the image, for example the one
     * signaled by vkAcquireNextImageKHR(). Optional.
     *
     * The semaphore must stay valid until the API user knows that mpv's work
     * on the image has finished, for example when signal_semaphore fired.
     */
    VkSemaphore wait_semaphore;

    /**
     * The value to wait for, if wait_semaphore is a timeline semaphore.
     * Ignored for binary semaphores.
     */
    uint64_t wait_value;

    /**
     * A semaphore mpv signals once rendering has finished and the image is in
     * target_layout. The API user has to wait on it before it uses the image,
     * for example with vkQueuePresentKHR(). Optional.
     */
    VkSemaphore signal_semaphore;

    /**
     * The value to signal, if signal_semaphore is a timeline semaphore.
     * Ignored for binary semaphores.
     */
    uint64_t signal_value;
} mpv_vulkan_sync;

#ifdef __cplusplus
}
#endif

#endif
