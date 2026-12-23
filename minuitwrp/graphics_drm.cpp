/*
 * Copyright (C) 2015 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/cdefs.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "minuitwrp/minui.h"
#include "graphics.h"
#include <pixelflinger/pixelflinger.h>

#define ARRAY_SIZE(A) (sizeof(A)/sizeof(*(A)))

struct drm_surface {
    GRSurface base;
    uint32_t fb_id;
    uint32_t handle;
};

static drm_surface *drm_surfaces[2];
static int current_buffer;
static GRSurface *draw_buf = NULL;

static drmModeCrtc *main_monitor_crtc;
static drmModeConnector *main_monitor_connector;

static int drm_fd = -1;

static void drm_disable_crtc(int drm_fd, drmModeCrtc *crtc) {
    if (crtc) {
        drmModeSetCrtc(drm_fd, crtc->crtc_id,
                       0, // fb_id
                       0, 0,  // x,y
                       NULL,  // connectors
                       0,     // connector_count
                       NULL); // mode
    }
}

static int drm_enable_crtc(int drm_fd, drmModeCrtc *crtc,
                           struct drm_surface *surface) {
    int32_t ret;

    if (drm_fd < 0 || !crtc || !surface || !main_monitor_connector)
        return -1;

    if (!surface->fb_id)
        return -1;

    ret = drmModeSetCrtc(drm_fd, crtc->crtc_id,
                         surface->fb_id,
                         0, 0,
                         &main_monitor_connector->connector_id,
                         1,
                         &crtc->mode);

    if (ret)
        printf("drmModeSetCrtc failed ret=%d\n", ret);

    return ret;
}

static void drm_blank(minui_backend* backend __unused, bool blank) {
    if (blank)
        drm_disable_crtc(drm_fd, main_monitor_crtc);
    else
        drm_enable_crtc(drm_fd, main_monitor_crtc,
                        drm_surfaces[current_buffer]);
}

static void drm_destroy_surface(struct drm_surface *surface) {
    struct drm_gem_close gem_close;
    int ret;

    if(!surface)
        return;

    if (surface->base.data)
        munmap(surface->base.data,
               surface->base.row_bytes * surface->base.height);

    if (surface->fb_id) {
        ret = drmModeRmFB(drm_fd, surface->fb_id);
        if (ret)
            printf("drmModeRmFB failed ret=%d\n", ret);
    }

    if (surface->handle) {
        memset(&gem_close, 0, sizeof(gem_close));
        gem_close.handle = surface->handle;

        ret = drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gem_close);
        if (ret)
            printf("DRM_IOCTL_GEM_CLOSE failed ret=%d\n", ret);
    }

    free(surface);
}

static int drm_format_to_bpp(uint32_t format) {
    switch(format) {
        case DRM_FORMAT_ABGR8888:
        case DRM_FORMAT_BGRA8888:
        case DRM_FORMAT_RGBX8888:
        case DRM_FORMAT_BGRX8888:
        case DRM_FORMAT_XBGR8888:
        case DRM_FORMAT_ARGB8888:
        case DRM_FORMAT_XRGB8888:
            return 32;
        case DRM_FORMAT_RGB565:
            return 16;
        default:
            printf("Unknown format %d\n", format);
            return 32;
    }
}

static drm_surface *drm_create_surface(int width, int height) {
    struct drm_surface *surface;
    struct drm_mode_create_dumb create_dumb;
    uint32_t format;
    __u32 base_format;
    int ret;

    surface = (struct drm_surface*)calloc(1, sizeof(*surface));
    if (!surface) {
        printf("Can't allocate memory\n");
        return NULL;
    }

#if defined(RECOVERY_ABGR)
    format = DRM_FORMAT_RGBA8888;
    base_format = GGL_PIXEL_FORMAT_RGBA_8888;
    printf("setting DRM_FORMAT_RGBA8888 and GGL_PIXEL_FORMAT_RGBA_8888\n");
#elif defined(RECOVERY_BGRA)
    format = DRM_FORMAT_ARGB8888;
    base_format = GGL_PIXEL_FORMAT_RGBA_8888;
    printf("setting DRM_FORMAT_ARGB8888 and GGL_PIXEL_FORMAT_RGBA_8888\n");
#elif defined(RECOVERY_RGBA)
    format = DRM_FORMAT_ABGR8888;
    base_format = GGL_PIXEL_FORMAT_BGRA_8888;
    printf("setting DRM_FORMAT_ABGR8888 and GGL_PIXEL_FORMAT_BGRA_8888, GGL_PIXEL_FORMAT may not match!\n");
#elif defined(RECOVERY_RGBX)
    format = DRM_FORMAT_XBGR8888;
    base_format = GGL_PIXEL_FORMAT_RGBA_8888;
    printf("setting DRM_FORMAT_XBGR8888 and GGL_PIXEL_FORMAT_RGBA_8888\n");
#else
    // 32bpp: the pixelflinger surface is always 4 bytes per pixel here, a 16bpp
    // DRM buffer would be overrun. XRGB8888 is B,G,R,X in memory == BGRA_8888.
    format = DRM_FORMAT_XRGB8888;
    base_format = GGL_PIXEL_FORMAT_BGRA_8888;
    printf("setting DRM_FORMAT_XRGB8888 and GGL_PIXEL_FORMAT_BGRA_8888\n");
#endif

    memset(&create_dumb, 0, sizeof(create_dumb));
    create_dumb.height = height;
    create_dumb.width = width;
    create_dumb.bpp = drm_format_to_bpp(format);
    create_dumb.flags = 0;

    ret = drmIoctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &create_dumb);
    if (ret) {
        printf("DRM_IOCTL_MODE_CREATE_DUMB failed ret=%d\n",ret);
        drm_destroy_surface(surface);
        return NULL;
    }
    surface->handle = create_dumb.handle;

    uint32_t handles[4], pitches[4], offsets[4];

    handles[0] = surface->handle;
    pitches[0] = create_dumb.pitch;
    offsets[0] = 0;

    ret = drmModeAddFB2(drm_fd, width, height,
            format, handles, pitches, offsets,
            &(surface->fb_id), 0);
    if (ret) {
        printf("drmModeAddFB2 failed ret=%d\n", ret);
        drm_destroy_surface(surface);
        return NULL;
    }

    struct drm_mode_map_dumb map_dumb;
    memset(&map_dumb, 0, sizeof(map_dumb));
    map_dumb.handle = create_dumb.handle;
    ret = drmIoctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &map_dumb);
    if (ret) {
        printf("DRM_IOCTL_MODE_MAP_DUMB failed ret=%d\n",ret);
        drm_destroy_surface(surface);
        return NULL;;
    }

    surface->base.height = height;
    surface->base.width = width;
    surface->base.row_bytes = create_dumb.pitch;
    surface->base.pixel_bytes = create_dumb.bpp / 8;
    surface->base.format = base_format;
    surface->base.data = (unsigned char*)
                         mmap(NULL,
                              surface->base.height * surface->base.row_bytes,
                              PROT_READ | PROT_WRITE, MAP_SHARED,
                              drm_fd, map_dumb.offset);
    if (surface->base.data == MAP_FAILED) {
        perror("mmap() failed");
        drm_destroy_surface(surface);
        return NULL;
    }

    return surface;
}

static drmModeCrtc *find_crtc_for_connector(int fd,
                            drmModeRes *resources,
                            drmModeConnector *connector) {
    int i, j;
    drmModeEncoder *encoder;
    int32_t crtc;

    if (fd < 0 || !resources || !connector)
        return NULL;

    if (connector->encoder_id)
        encoder = drmModeGetEncoder(fd, connector->encoder_id);
    else
        encoder = NULL;

    if (encoder && encoder->crtc_id) {
        crtc = encoder->crtc_id;
        drmModeFreeEncoder(encoder);
        return drmModeGetCrtc(fd, crtc);
    }

    if (encoder)
        drmModeFreeEncoder(encoder);

    crtc = -1;

    for (i = 0; i < connector->count_encoders; i++) {
        encoder = drmModeGetEncoder(fd, connector->encoders[i]);
        if (!encoder)
            continue;

        for (j = 0; j < resources->count_crtcs; j++) {
            if (!(encoder->possible_crtcs & (1 << j)))
                continue;

            crtc = resources->crtcs[j];
            break;
        }

        drmModeFreeEncoder(encoder);

        if (crtc >= 0)
            return drmModeGetCrtc(fd, crtc);
    }

    return NULL;
}

static drmModeConnector *find_first_connected_connector(int fd,
                             drmModeRes *resources) {
    int i;
    for (i = 0; i < resources->count_connectors; i++) {
        drmModeConnector *connector;

        connector = drmModeGetConnector(fd, resources->connectors[i]);
        if (connector) {
            if ((connector->count_modes > 0) &&
                    (connector->connection == DRM_MODE_CONNECTED))
                return connector;

            drmModeFreeConnector(connector);
        }
    }
    return NULL;
}

static GRSurface* drm_init(minui_backend* backend __unused) {
    drmModeRes *res = NULL;
    uint32_t selected_mode = 0;
    char *dev_name = NULL;
    int width = 0;
    int height = 0;
    int ret;
    uint64_t cap = 0;

    drm_fd = -1;
    main_monitor_connector = NULL;
    main_monitor_crtc = NULL;
    drm_surfaces[0] = NULL;
    drm_surfaces[1] = NULL;
    draw_buf = NULL;
    current_buffer = 0;

    /*
     * Raspberry Pi 5: the card index of the VC4 display controller is not
     * fixed (V3D is a render-only node), so use the first DRM device with
     * dumb buffer support and a connected connector.
     */
    for (int minor = 0; minor < DRM_MAX_MINOR; minor++) {
        cap = 0;

        ret = asprintf(&dev_name, DRM_DEV_NAME, DRM_DIR_NAME, minor);
        if (ret < 0) {
            dev_name = NULL;
            continue;
        }

        drm_fd = open(dev_name, O_RDWR | O_CLOEXEC, 0);
        if (drm_fd < 0) {
            free(dev_name);
            dev_name = NULL;
            continue;
        }

        printf("DRM: opened %s\n", dev_name);
        free(dev_name);
        dev_name = NULL;

        ret = drmGetCap(drm_fd, DRM_CAP_DUMB_BUFFER, &cap);
        if (ret == 0 && cap != 0) {
            res = drmModeGetResources(drm_fd);
            if (res && res->count_crtcs > 0 && res->count_connectors > 0) {
                printf("DRM: resources connectors=%d crtcs=%d encoders=%d\n",
                       res->count_connectors,
                       res->count_crtcs,
                       res->count_encoders);

                main_monitor_connector =
                        find_first_connected_connector(drm_fd, res);
                if (main_monitor_connector)
                    break;
            }
        }

        if (res) {
            drmModeFreeResources(res);
            res = NULL;
        }
        close(drm_fd);
        drm_fd = -1;
    }

    if (drm_fd < 0 || !res || !main_monitor_connector) {
        printf("DRM: no usable display device found\n");
        goto fail;
    }

    if (main_monitor_connector->count_modes <= 0)
        goto fail;

    for (int i = 0; i < main_monitor_connector->count_modes; ++i) {
        if (main_monitor_connector->modes[i].type &
                DRM_MODE_TYPE_PREFERRED) {
            selected_mode = i;
            break;
        }
    }

    main_monitor_crtc =
            find_crtc_for_connector(drm_fd, res,
                                    main_monitor_connector);

    if (!main_monitor_crtc)
        goto fail;

    main_monitor_crtc->mode =
            main_monitor_connector->modes[selected_mode];

    width = main_monitor_crtc->mode.hdisplay;
    height = main_monitor_crtc->mode.vdisplay;

    if (width <= 0 || height <= 0)
        goto fail;

    printf("DRM: using connector=%u crtc=%u mode=%dx%d\n",
           main_monitor_connector->connector_id,
           main_monitor_crtc->crtc_id,
           width,
           height);

    /*
     * Resources are no longer needed after connector/CRTC selection.
     */
    drmModeFreeResources(res);
    res = NULL;

    drm_surfaces[0] = drm_create_surface(width, height);
    if (!drm_surfaces[0])
        goto fail;

    drm_surfaces[1] = drm_create_surface(width, height);
    if (!drm_surfaces[1])
        goto fail;

    draw_buf = (GRSurface *)calloc(1, sizeof(GRSurface));
    if (!draw_buf)
        goto fail;

    memcpy(draw_buf, &drm_surfaces[0]->base, sizeof(GRSurface));

    draw_buf->data = (unsigned char *)calloc(
            draw_buf->height,
            draw_buf->row_bytes);

    if (!draw_buf->data)
        goto fail;

    current_buffer = 0;

    ret = drm_enable_crtc(drm_fd,
                          main_monitor_crtc,
                          drm_surfaces[1]);

    if (ret < 0)
        goto fail;

    printf("DRM: VC4 initialization successful\n");
    return draw_buf;

fail:
    if (res) {
        drmModeFreeResources(res);
        res = NULL;
    }

    if (draw_buf) {
        free(draw_buf->data);
        draw_buf->data = NULL;
        free(draw_buf);
        draw_buf = NULL;
    }

    drm_destroy_surface(drm_surfaces[0]);
    drm_destroy_surface(drm_surfaces[1]);
    drm_surfaces[0] = NULL;
    drm_surfaces[1] = NULL;

    if (main_monitor_crtc) {
        drmModeFreeCrtc(main_monitor_crtc);
        main_monitor_crtc = NULL;
    }

    if (main_monitor_connector) {
        drmModeFreeConnector(main_monitor_connector);
        main_monitor_connector = NULL;
    }

    if (drm_fd >= 0) {
        close(drm_fd);
        drm_fd = -1;
    }

    free(dev_name);

    return NULL;
}

static GRSurface* drm_flip(minui_backend* backend __unused) {
    int ret;

    if (drm_fd < 0 ||
        !draw_buf ||
        !main_monitor_crtc ||
        !drm_surfaces[current_buffer])
        return draw_buf;

    memcpy(drm_surfaces[current_buffer]->base.data,
           draw_buf->data,
           draw_buf->height * draw_buf->row_bytes);

    ret = drmModePageFlip(drm_fd,
                          main_monitor_crtc->crtc_id,
                          drm_surfaces[current_buffer]->fb_id,
                          0,
                          NULL);

    if (ret < 0) {
        // Previous flip still pending or not supported: fall back to a modeset
        ret = drm_enable_crtc(drm_fd, main_monitor_crtc,
                              drm_surfaces[current_buffer]);
        if (ret < 0) {
            printf("DRM FLIP: drmModePageFlip/SetCrtc failed ret=%d\n", ret);
            return draw_buf;
        }
    }

    current_buffer = 1 - current_buffer;
    return draw_buf;
}

static void drm_exit(minui_backend* backend __unused) {
    if (drm_fd >= 0 && main_monitor_crtc)
        drm_disable_crtc(drm_fd, main_monitor_crtc);

    drm_destroy_surface(drm_surfaces[0]);
    drm_destroy_surface(drm_surfaces[1]);

    drm_surfaces[0] = NULL;
    drm_surfaces[1] = NULL;

    if (draw_buf) {
        free(draw_buf->data);
        draw_buf->data = NULL;
        free(draw_buf);
        draw_buf = NULL;
    }

    if (main_monitor_crtc) {
        drmModeFreeCrtc(main_monitor_crtc);
        main_monitor_crtc = NULL;
    }

    if (main_monitor_connector) {
        drmModeFreeConnector(main_monitor_connector);
        main_monitor_connector = NULL;
    }

    if (drm_fd >= 0) {
        close(drm_fd);
        drm_fd = -1;
    }
}

static minui_backend drm_backend = {
    .init = drm_init,
    .flip = drm_flip,
    .blank = drm_blank,
    .exit = drm_exit,
};

minui_backend* open_drm() {
    return &drm_backend;
}
