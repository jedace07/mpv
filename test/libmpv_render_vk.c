/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

// Renders a solid red video with the Vulkan render API into an application
// owned VkImage, reads it back and checks the color. Alternates between
// rendering with and without MPV_RENDER_PARAM_VULKAN_SYNC. Skipped (exit code
// 77) if there is no usable Vulkan device.

#include <mpv/render_vk.h>

#include "libmpv_common.h"
#include "osdep/threads.h"

#define SKIP 77
#define W 64
#define H 64

static struct {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    uint32_t qf;
    VkQueue queue;
    VkPhysicalDeviceFeatures2 features;
    VkPhysicalDeviceVulkan11Features features11;
    VkPhysicalDeviceVulkan12Features features12;
    VkPhysicalDeviceVulkan13Features features13;

    VkImage image;
    VkDeviceMemory image_mem;
    VkBuffer buffer;
    VkDeviceMemory buffer_mem;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkSemaphore sem;
} vk;

static mpv_render_context *render_ctx;

// mpv may submit to the queue from other threads, so access to it has to be
// synchronized with the lock_queue/unlock_queue callbacks.
static mp_static_mutex queue_lock = MP_STATIC_MUTEX_INITIALIZER;

static void lock_queue(void *queue_ctx, uint32_t family, uint32_t index)
{
    mp_mutex_lock(&queue_lock);
}

static void unlock_queue(void *queue_ctx, uint32_t family, uint32_t index)
{
    mp_mutex_unlock(&queue_lock);
}

#define CHECK_VK(x) do {                                            \
        VkResult res_ = (x);                                        \
        if (res_ != VK_SUCCESS)                                     \
            fail("%s failed: %d\n", #x, (int)res_);                 \
    } while (0)

static void skip(const char *reason)
{
    printf("skipping: %s\n", reason);
    exit(SKIP);
}

static bool create_device(void)
{
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo iinfo = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    if (vkCreateInstance(&iinfo, NULL, &vk.instance) != VK_SUCCESS)
        return false;

    uint32_t num = 0;
    vkEnumeratePhysicalDevices(vk.instance, &num, NULL);
    VkPhysicalDevice devs[16];
    num = num > 16 ? 16 : num;
    vkEnumeratePhysicalDevices(vk.instance, &num, devs);

    for (uint32_t i = 0; i < num && !vk.phys; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devs[i], &props);
        if (props.apiVersion < VK_API_VERSION_1_2)
            continue;
        uint32_t num_qf = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &num_qf, NULL);
        VkQueueFamilyProperties qfs[32];
        num_qf = num_qf > 32 ? 32 : num_qf;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &num_qf, qfs);
        for (uint32_t n = 0; n < num_qf; n++) {
            if (qfs[n].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                vk.phys = devs[i];
                vk.qf = n;
                printf("Using Vulkan device: %s\n", props.deviceName);
                break;
            }
        }
    }
    if (!vk.phys)
        return false;

    // Enable everything the device supports, which includes the features
    // libplacebo requires.
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(vk.phys, &props);
    vk.features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    vk.features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    vk.features12.pNext = props.apiVersion >= VK_API_VERSION_1_3 ? &vk.features13 : NULL;
    vk.features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    vk.features11.pNext = &vk.features12;
    vk.features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    vk.features.pNext = &vk.features11;
    vkGetPhysicalDeviceFeatures2(vk.phys, &vk.features);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qinfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = vk.qf,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dinfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &vk.features,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qinfo,
    };
    if (vkCreateDevice(vk.phys, &dinfo, NULL, &vk.device) != VK_SUCCESS)
        return false;
    vkGetDeviceQueue(vk.device, vk.qf, 0, &vk.queue);
    return true;
}

static uint32_t find_memory(uint32_t bits, VkMemoryPropertyFlags flags)
{
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(vk.phys, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        if ((bits & (1u << i)) &&
            (props.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    }
    fail("no suitable memory type\n");
}

static void create_resources(void)
{
    VkImageCreateInfo iinfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {W, H, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    CHECK_VK(vkCreateImage(vk.device, &iinfo, NULL, &vk.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(vk.device, vk.image, &req);
    VkMemoryAllocateInfo ainfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = find_memory(req.memoryTypeBits, 0),
    };
    CHECK_VK(vkAllocateMemory(vk.device, &ainfo, NULL, &vk.image_mem));
    CHECK_VK(vkBindImageMemory(vk.device, vk.image, vk.image_mem, 0));

    VkBufferCreateInfo binfo = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = W * H * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    CHECK_VK(vkCreateBuffer(vk.device, &binfo, NULL, &vk.buffer));
    vkGetBufferMemoryRequirements(vk.device, vk.buffer, &req);
    ainfo.allocationSize = req.size;
    ainfo.memoryTypeIndex = find_memory(req.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK_VK(vkAllocateMemory(vk.device, &ainfo, NULL, &vk.buffer_mem));
    CHECK_VK(vkBindBufferMemory(vk.device, vk.buffer, vk.buffer_mem, 0));

    VkCommandPoolCreateInfo pinfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = vk.qf,
    };
    CHECK_VK(vkCreateCommandPool(vk.device, &pinfo, NULL, &vk.pool));
    VkCommandBufferAllocateInfo cinfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk.pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    CHECK_VK(vkAllocateCommandBuffers(vk.device, &cinfo, &vk.cmd));

    VkSemaphoreCreateInfo sinfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
    };
    CHECK_VK(vkCreateSemaphore(vk.device, &sinfo, NULL, &vk.sem));
}

static void destroy_vulkan(void)
{
    if (!vk.device)
        return;
    vkDeviceWaitIdle(vk.device);
    vkDestroySemaphore(vk.device, vk.sem, NULL);
    vkDestroyCommandPool(vk.device, vk.pool, NULL);
    vkDestroyBuffer(vk.device, vk.buffer, NULL);
    vkFreeMemory(vk.device, vk.buffer_mem, NULL);
    vkDestroyImage(vk.device, vk.image, NULL);
    vkFreeMemory(vk.device, vk.image_mem, NULL);
    vkDestroyDevice(vk.device, NULL);
    vkDestroyInstance(vk.instance, NULL);
}

// Render a frame into the image, copy it to the buffer and return the pixel
// in the center of the image.
static uint32_t render_and_read(bool use_sync)
{
    mpv_vulkan_fbo fbo = {
        .image = vk.image,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .w = W,
        .h = H,
        .current_layout = VK_IMAGE_LAYOUT_UNDEFINED,
        .target_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    };
    mpv_vulkan_sync sync = {
        .signal_semaphore = vk.sem,
    };
    mpv_render_param params[3] = {
        {MPV_RENDER_PARAM_VULKAN_FBO, &fbo},
    };
    if (use_sync)
        params[1] = (mpv_render_param){MPV_RENDER_PARAM_VULKAN_SYNC, &sync};
    int ret = mpv_render_context_render(render_ctx, params);
    if (ret < 0)
        fail("mpv_render_context_render: %s\n", mpv_error_string(ret));

    VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    CHECK_VK(vkResetCommandBuffer(vk.cmd, 0));
    CHECK_VK(vkBeginCommandBuffer(vk.cmd, &begin));
    VkBufferImageCopy region = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {W, H, 1},
    };
    vkCmdCopyImageToBuffer(vk.cmd, vk.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           vk.buffer, 1, &region);
    CHECK_VK(vkEndCommandBuffer(vk.cmd));

    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = use_sync ? 1 : 0,
        .pWaitSemaphores = &vk.sem,
        .pWaitDstStageMask = &stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &vk.cmd,
    };
    lock_queue(NULL, vk.qf, 0);
    VkResult res = vkQueueSubmit(vk.queue, 1, &submit, VK_NULL_HANDLE);
    if (res == VK_SUCCESS)
        res = vkQueueWaitIdle(vk.queue);
    unlock_queue(NULL, vk.qf, 0);
    if (res != VK_SUCCESS)
        fail("queue submission failed: %d\n", (int)res);

    uint32_t *data;
    CHECK_VK(vkMapMemory(vk.device, vk.buffer_mem, 0, VK_WHOLE_SIZE, 0, (void **)&data));
    uint32_t pixel = data[(H / 2) * W + W / 2];
    vkUnmapMemory(vk.device, vk.buffer_mem);
    return pixel;
}

static bool is_red(uint32_t pixel)
{
    // VK_FORMAT_R8G8B8A8_UNORM, read as little endian
    int r = pixel & 0xFF, g = (pixel >> 8) & 0xFF, b = (pixel >> 16) & 0xFF;
    return r > 200 && g < 50 && b < 50;
}

static void cleanup(void)
{
    if (render_ctx)
        mpv_render_context_free(render_ctx);
    render_ctx = NULL;
    if (ctx)
        mpv_terminate_destroy(ctx);
    ctx = NULL;
    destroy_vulkan();
}

int main(int argc, char *argv[])
{
    if (argc != 2)
        fail("usage: %s <renderer>\n", argv[0]);

    if (!create_device()) {
        destroy_vulkan();
        skip("no usable Vulkan device");
    }
    create_resources();
    atexit(cleanup);

    ctx = mpv_create();
    if (!ctx)
        fail("mpv_create failed\n");
    set_property_string("vo", "libmpv");
    set_property_string("ao", "null");
    set_property_string("keep-open", "yes");
    if (mpv_request_log_messages(ctx, "debug") < 0)
        fail("mpv_request_log_messages failed\n");
    if (mpv_initialize(ctx) < 0)
        fail("mpv_initialize failed\n");

    mpv_vulkan_init_params init = {
        .instance = vk.instance,
        .physical_device = vk.phys,
        .device = vk.device,
        .features = &vk.features,
        .queue_graphics = {.family = vk.qf, .count = 1},
        .lock_queue = lock_queue,
        .unlock_queue = unlock_queue,
    };
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_VULKAN},
        {MPV_RENDER_PARAM_VULKAN_INIT_PARAMS, &init},
        {MPV_RENDER_PARAM_RENDERER, argv[1]},
        {0}
    };
    int ret = mpv_render_context_create(&render_ctx, ctx, params);
    if (ret < 0)
        fail("mpv_render_context_create: %s\n", mpv_error_string(ret));

    const char *cmd[] = {"loadfile", "av://lavfi:color=c=red:s=64x64:r=10:d=10", NULL};
    command(cmd);

    int red_frames = 0, renders = 0;
    int64_t deadline = mpv_get_time_us(ctx) + 60 * 1000000;
    while (red_frames < 4) {
        if (mpv_get_time_us(ctx) > deadline)
            fail("did not render the video\n");

        mpv_event *ev = mpv_wait_event(ctx, 0.01);
        if (ev->event_id == MPV_EVENT_LOG_MESSAGE) {
            mpv_event_log_message *msg = ev->data;
            printf("[%s:%s] %s", msg->prefix, msg->level, msg->text);
            if (msg->log_level <= MPV_LOG_LEVEL_ERROR)
                fail("error was logged\n");
        } else if (ev->event_id == MPV_EVENT_END_FILE) {
            fail("playback ended before the video was rendered\n");
        }

        if (!(mpv_render_context_update(render_ctx) & MPV_RENDER_UPDATE_FRAME))
            continue;

        bool use_sync = renders++ % 2;
        uint32_t pixel = render_and_read(use_sync);
        printf("rendered pixel 0x%08x (sync: %d)\n", (unsigned)pixel, use_sync);
        if (is_red(pixel))
            red_frames++;
    }

    printf("ok\n");
    return 0;
}
