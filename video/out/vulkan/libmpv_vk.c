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

#include <libplacebo/vulkan.h>

#include "common/msg.h"
#include "mpv/render_vk.h"
#include "video/out/gpu/context.h"
#include "video/out/gpu/libmpv_gpu.h"
#include "video/out/gpu/ra.h"
#include "video/out/placebo/ra_pl.h"
#include "video/out/placebo/utils.h"

struct priv {
    pl_log pllog;
    pl_vulkan vulkan;

    // Timeline semaphore to wait for the end of rendering on the CPU, if the
    // API user did not pass a semaphore to signal.
    VkSemaphore finish_sem;
    uint64_t finish_value;
    PFN_vkDestroySemaphore DestroySemaphore;
    PFN_vkWaitSemaphores WaitSemaphores;

    // The image of the current frame. wrap_fbo() is called more than once per
    // frame, and must not wrap and release the image again.
    VkImage image;
    pl_tex pltex;
    struct ra_tex tex;
    VkImageLayout target_layout;
    pl_vulkan_sem signal;
};

static pl_vulkan_sem to_pl_sem(VkSemaphore sem, uint64_t value)
{
    return (pl_vulkan_sem){ .sem = sem, .value = value };
}

static bool create_finish_sem(struct libmpv_gpu_context *ctx)
{
    struct priv *p = ctx->priv;
    pl_vulkan vk = p->vulkan;

    PFN_vkGetDeviceProcAddr GetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)
        vk->get_proc_addr(vk->instance, "vkGetDeviceProcAddr");
    if (!GetDeviceProcAddr)
        return false;

    PFN_vkCreateSemaphore CreateSemaphore = (PFN_vkCreateSemaphore)
        GetDeviceProcAddr(vk->device, "vkCreateSemaphore");
    p->DestroySemaphore = (PFN_vkDestroySemaphore)
        GetDeviceProcAddr(vk->device, "vkDestroySemaphore");
    p->WaitSemaphores = (PFN_vkWaitSemaphores)
        GetDeviceProcAddr(vk->device, "vkWaitSemaphores");
    if (!CreateSemaphore || !p->DestroySemaphore || !p->WaitSemaphores)
        return false;

    VkSemaphoreTypeCreateInfo type_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    VkSemaphoreCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &type_info,
    };
    return CreateSemaphore(vk->device, &info, NULL, &p->finish_sem) == VK_SUCCESS;
}

static int init(struct libmpv_gpu_context *ctx, mpv_render_param *params)
{
    struct priv *p = ctx->priv = talloc_zero(NULL, struct priv);

    mpv_vulkan_init_params *init_params =
        get_mpv_render_param(params, MPV_RENDER_PARAM_VULKAN_INIT_PARAMS, NULL);
    if (!init_params)
        return MPV_ERROR_INVALID_PARAMETER;

    if (!init_params->instance || !init_params->physical_device ||
        !init_params->device || !init_params->queue_graphics.count)
    {
        MP_ERR(ctx, "Missing required Vulkan init parameters.\n");
        return MPV_ERROR_INVALID_PARAMETER;
    }

    if (!init_params->lock_queue != !init_params->unlock_queue) {
        MP_ERR(ctx, "lock_queue and unlock_queue must be set together.\n");
        return MPV_ERROR_INVALID_PARAMETER;
    }

    p->pllog = mppl_log_create(p, ctx->log);
    if (!p->pllog)
        return MPV_ERROR_GENERIC;

    const mpv_vulkan_queue *qg = &init_params->queue_graphics,
                           *qc = &init_params->queue_compute,
                           *qt = &init_params->queue_transfer;

    p->vulkan = pl_vulkan_import(p->pllog, pl_vulkan_import_params(
        .instance = init_params->instance,
        .get_proc_addr = init_params->get_instance_proc_addr,
        .phys_device = init_params->physical_device,
        .device = init_params->device,
        .extensions = init_params->extensions,
        .num_extensions = init_params->num_extensions,
        .features = init_params->features,
        .queue_graphics = { .index = qg->family, .count = qg->count },
        .queue_compute = { .index = qc->family, .count = qc->count },
        .queue_transfer = { .index = qt->family, .count = qt->count },
        .lock_queue = init_params->lock_queue,
        .unlock_queue = init_params->unlock_queue,
        .queue_ctx = init_params->queue_ctx,
    ));
    if (!p->vulkan) {
        MP_ERR(ctx, "Failed to import the Vulkan device.\n");
        return MPV_ERROR_UNSUPPORTED;
    }

    if (!create_finish_sem(ctx)) {
        MP_ERR(ctx, "Failed to create a Vulkan semaphore.\n");
        return MPV_ERROR_GENERIC;
    }

    struct ra_ctx *ra_ctx = talloc_zero(p, struct ra_ctx);
    ra_ctx->log = ctx->log;
    ra_ctx->global = ctx->global;
    ra_ctx->ra = ra_create_pl(p->vulkan->gpu, ctx->log);
    if (!ra_ctx->ra)
        return MPV_ERROR_UNSUPPORTED;

    ctx->ra_ctx = ra_ctx;
    return 0;
}

// Hand the image of the current frame back to the API user, and forget it.
static void release_image(struct libmpv_gpu_context *ctx)
{
    struct priv *p = ctx->priv;
    pl_gpu gpu = p->vulkan->gpu;

    if (!p->pltex)
        return;

    bool wait = !p->signal.sem;
    pl_vulkan_sem sem = p->signal;
    if (wait)
        sem = to_pl_sem(p->finish_sem, ++p->finish_value);

    bool ok = pl_vulkan_hold_ex(gpu, pl_vulkan_hold_params(
        .tex = p->pltex,
        .layout = p->target_layout,
        .qf = VK_QUEUE_FAMILY_IGNORED,
        .semaphore = sem,
    ));
    if (!ok)
        MP_ERR(ctx, "Failed to hand the image back to the API user.\n");

    pl_gpu_flush(gpu);

    if (ok && wait) {
        VkSemaphoreWaitInfo info = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1,
            .pSemaphores = &p->finish_sem,
            .pValues = &p->finish_value,
        };
        p->WaitSemaphores(p->vulkan->device, &info, UINT64_MAX);
    }

    pl_tex_destroy(gpu, &p->pltex);
    p->image = VK_NULL_HANDLE;
}

static bool valid_target_layout(VkImageLayout layout)
{
    return layout != VK_IMAGE_LAYOUT_UNDEFINED &&
           layout != VK_IMAGE_LAYOUT_PREINITIALIZED;
}

static int wrap_fbo(struct libmpv_gpu_context *ctx, mpv_render_param *params,
                    struct ra_tex **out)
{
    struct priv *p = ctx->priv;
    pl_gpu gpu = p->vulkan->gpu;

    mpv_vulkan_fbo *fbo =
        get_mpv_render_param(params, MPV_RENDER_PARAM_VULKAN_FBO, NULL);
    if (!fbo || !fbo->image || fbo->w <= 0 || fbo->h <= 0 ||
        fbo->format == VK_FORMAT_UNDEFINED ||
        !valid_target_layout(fbo->target_layout))
    {
        MP_ERR(ctx, "Invalid MPV_RENDER_PARAM_VULKAN_FBO.\n");
        return MPV_ERROR_INVALID_PARAMETER;
    }

    if (!(fbo->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        MP_ERR(ctx, "Image was not created with "
                    "VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT.\n");
        return MPV_ERROR_INVALID_PARAMETER;
    }

    // Already wrapped for this frame.
    if (p->pltex && p->image == fbo->image && p->tex.params.w == fbo->w &&
        p->tex.params.h == fbo->h)
    {
        *out = &p->tex;
        return 0;
    }

    release_image(ctx);

    mpv_vulkan_sync *sync =
        get_mpv_render_param(params, MPV_RENDER_PARAM_VULKAN_SYNC, NULL);
    mpv_vulkan_sync no_sync = {0};
    if (!sync)
        sync = &no_sync;

    p->pltex = pl_vulkan_wrap(gpu, pl_vulkan_wrap_params(
        .image = fbo->image,
        .width = fbo->w,
        .height = fbo->h,
        .format = fbo->format,
        .usage = fbo->usage,
    ));
    if (!p->pltex) {
        MP_ERR(ctx, "Failed to wrap the VkImage.\n");
        return MPV_ERROR_UNSUPPORTED;
    }

    pl_vulkan_release_ex(gpu, pl_vulkan_release_params(
        .tex = p->pltex,
        .layout = fbo->current_layout,
        .qf = VK_QUEUE_FAMILY_IGNORED,
        .semaphore = to_pl_sem(sync->wait_semaphore, sync->wait_value),
    ));

    p->image = fbo->image;
    p->target_layout = fbo->target_layout;
    p->signal = to_pl_sem(sync->signal_semaphore, sync->signal_value);

    if (!mppl_wrap_tex(ctx->ra_ctx->ra, p->pltex, &p->tex) ||
        !p->tex.params.render_dst)
    {
        MP_ERR(ctx, "VkImage format %d is not renderable.\n", (int)fbo->format);
        release_image(ctx);
        return MPV_ERROR_UNSUPPORTED;
    }

    *out = &p->tex;
    return 0;
}

static void done_frame(struct libmpv_gpu_context *ctx, bool ds)
{
    release_image(ctx);
}

static void destroy(struct libmpv_gpu_context *ctx)
{
    struct priv *p = ctx->priv;

    if (p->vulkan) {
        release_image(ctx);
        // Make sure the semaphores of the API user are no longer in use.
        pl_gpu_finish(p->vulkan->gpu);
    }

    if (ctx->ra_ctx && ctx->ra_ctx->ra) {
        // ra_pl frees its own struct from inside its destroy callback.
        ctx->ra_ctx->ra->fns->destroy(ctx->ra_ctx->ra);
        ctx->ra_ctx->ra = NULL;
    }

    if (p->finish_sem)
        p->DestroySemaphore(p->vulkan->device, p->finish_sem, NULL);

    pl_vulkan_destroy(&p->vulkan);
    pl_log_destroy(&p->pllog);
}

const struct libmpv_gpu_context_fns libmpv_gpu_context_vk = {
    .api_name   = MPV_RENDER_API_TYPE_VULKAN,
    .init       = init,
    .wrap_fbo   = wrap_fbo,
    .done_frame = done_frame,
    .destroy    = destroy,
};
