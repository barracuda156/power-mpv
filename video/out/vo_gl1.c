/*
 * Fixed-function OpenGL 1.x video output for Mac OS X (Cocoa), for GPUs
 * without fragment shaders (Radeon 9200 class). See DOCS/man/vo.rst.
 *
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

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#include <libavutil/pixfmt.h>

#include "mpv_talloc.h"
#include "common/msg.h"
#include "options/m_option.h"
#include "osdep/endian.h"
#include "sub/osd.h"
#include "video/csputils.h"
#include "video/fmt-conversion.h"
#include "video/img_format.h"
#include "video/mp_image.h"
#include "cocoa_common.h"
#include "vo.h"

#ifndef GL_TEXTURE_RECTANGLE_EXT
#define GL_TEXTURE_RECTANGLE_EXT 0x84F5
#endif
#ifndef GL_MAX_RECTANGLE_TEXTURE_SIZE_EXT
#define GL_MAX_RECTANGLE_TEXTURE_SIZE_EXT 0x84F8
#endif
#ifndef GL_YCBCR_422_APPLE
#define GL_YCBCR_422_APPLE 0x85B9
#endif
#ifndef GL_UNSIGNED_SHORT_8_8_APPLE
#define GL_UNSIGNED_SHORT_8_8_APPLE 0x85BA
#endif
#ifndef GL_UNSIGNED_SHORT_8_8_REV_APPLE
#define GL_UNSIGNED_SHORT_8_8_REV_APPLE 0x85BB
#endif
#ifndef GL_UNSIGNED_INT_8_8_8_8_REV
#define GL_UNSIGNED_INT_8_8_8_8_REV 0x8367
#endif
#ifndef GL_MODULATE_ADD_ATI
#define GL_MODULATE_ADD_ATI 0x8744
#endif
#ifndef GL_MODULATE_SIGNED_ADD_ATI
#define GL_MODULATE_SIGNED_ADD_ATI 0x8745
#endif

#if BYTE_ORDER == BIG_ENDIAN
#define NATIVE_YCBCR_FMT AV_PIX_FMT_YUYV422
#define NATIVE_RGB_IMGFMT IMGFMT_ARGB
#else
#define NATIVE_YCBCR_FMT AV_PIX_FMT_UYVY422
#define NATIVE_RGB_IMGFMT IMGFMT_BGRA
#endif

enum upload_kind {
    UPLOAD_NONE,
    UPLOAD_YCBCR,
    UPLOAD_RGB,
    UPLOAD_PLANAR,
};

struct tex {
    GLuint id;
    int w, h;
};

// One output channel as three combiner stages (Y, U, V units):
// out = scale * (o0 + sum k[j] * (inv[j] ? 1 - X[j] : X[j]) - (bias ? 0.5 : 0))
struct chan_setup {
    float k[3];
    bool inv[3];
    float o0;
    bool bias;
    int scale;
};

struct osd_surface {
    struct tex tex;
    int change_id;
    int num_parts;
    struct sub_bitmap *parts;
};

struct priv {
    bool opt_planar;

    CGLContextObj ctx;
    bool double_buffer;
    bool cleared;

    char *extensions;
    int gl_major, gl_minor;
    int max_tex_size;
    bool can_planar;
    bool split_bias;

    struct mp_image_params params;
    enum upload_kind kind;
    GLenum upload_format, upload_type;
    int bytes_per_pixel;
    struct tex video;
    struct tex planes[3];
    struct chan_setup chan[3];
    bool have_frame;
    uint64_t last_frame_id;

    struct mp_rect src_rect, dst_rect;
    struct mp_osd_res osd_res;
    struct osd_surface osd[MAX_OSD_PARTS];
};

static bool has_ext(struct priv *p, const char *name)
{
    size_t len = strlen(name);
    for (const char *s = p->extensions; (s = strstr(s, name)); s += len) {
        if ((s == p->extensions || s[-1] == ' ') && (s[len] == ' ' || !s[len]))
            return true;
    }
    return false;
}

static bool create_context(struct vo *vo)
{
    struct priv *p = vo->priv;

    p->double_buffer = vo_cocoa_gl_double_buffer(vo);

    CGLPixelFormatAttribute attrs[4] = {0};
    int last = 0;
    if (p->double_buffer)
        attrs[last++] = kCGLPFADoubleBuffer;
    attrs[last++] = kCGLPFAAccelerated;
    int fixed = last;
#if MAC_OS_X_VERSION_MIN_REQUIRED >= 1050
    attrs[last++] = kCGLPFAAllowOfflineRenderers;
#endif
    CGLPixelFormatObj pix = NULL;
    GLint npix = 0;

    CGLError err = CGLChoosePixelFormat(attrs, &pix, &npix);
    while (err == kCGLBadAttribute && last > fixed) {
        attrs[--last] = 0;
        err = CGLChoosePixelFormat(attrs, &pix, &npix);
    }
    if (err != kCGLNoError || !pix) {
        MP_ERR(vo, "error creating CGL pixel format: %s (%d)\n",
               CGLErrorString(err), err);
        return false;
    }

    err = CGLCreateContext(pix, 0, &p->ctx);
    CGLReleasePixelFormat(pix);
    if (err != kCGLNoError) {
        MP_ERR(vo, "error creating CGL context: %s (%d)\n",
               CGLErrorString(err), err);
        p->ctx = NULL;
        return false;
    }

    CGLContextObj used = vo_cocoa_set_opengl_ctx(vo, p->ctx);
    if (used != p->ctx) {
        CGLReleaseContext(p->ctx);
        p->ctx = CGLRetainContext(used);
    }
    CGLSetCurrentContext(p->ctx);

    GLint interval = 1;
    CGLSetParameter(p->ctx, kCGLCPSwapInterval, &interval);
    MP_VERBOSE(vo, "Using a %s-buffered CGL context.\n",
               p->double_buffer ? "double" : "single");
    return true;
}

static bool check_caps(struct vo *vo)
{
    struct priv *p = vo->priv;

    const char *version = (const char *)glGetString(GL_VERSION);
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    const char *vendor = (const char *)glGetString(GL_VENDOR);
    const char *exts = (const char *)glGetString(GL_EXTENSIONS);
    if (!version || sscanf(version, "%d.%d", &p->gl_major, &p->gl_minor) < 2) {
        MP_ERR(vo, "could not query the OpenGL version\n");
        return false;
    }
    p->extensions = talloc_strdup(p, exts ? exts : "");
    MP_VERBOSE(vo, "GL_VERSION='%s' GL_RENDERER='%s'\n", version,
               renderer ? renderer : "");
    MP_DBG(vo, "GL_EXTENSIONS='%s'\n", p->extensions);

    // vo=gpu accepts every GL >= 2.0 context; leave those GPUs to it.
    if (vo->probing && p->gl_major >= 2) {
        MP_VERBOSE(vo, "OpenGL %d.%d is handled by vo=gpu, not autoprobing "
                   "gl1.\n", p->gl_major, p->gl_minor);
        return false;
    }

    if (!has_ext(p, "GL_EXT_texture_rectangle") &&
        !has_ext(p, "GL_ARB_texture_rectangle"))
    {
        MP_ERR(vo, "rectangle textures are not supported\n");
        return false;
    }
    if (!has_ext(p, "GL_APPLE_ycbcr_422")) {
        MP_ERR(vo, "GL_APPLE_ycbcr_422 is not supported\n");
        return false;
    }

    GLint max = 0;
    glGetIntegerv(GL_MAX_RECTANGLE_TEXTURE_SIZE_EXT, &max);
    p->max_tex_size = max > 0 ? max : 2048;

    // NVIDIA's MODULATE_SIGNED_ADD_ATI omits the -0.5 bias.
    p->split_bias = vendor && strstr(vendor, "NVIDIA");

    GLint units = 0;
    glGetIntegerv(GL_MAX_TEXTURE_UNITS, &units);
    p->can_planar = has_ext(p, "GL_ATI_texture_env_combine3") &&
                    (has_ext(p, "GL_ARB_texture_env_combine") ||
                     p->gl_major > 1 || p->gl_minor >= 3) &&
                    units >= (p->split_bias ? 4 : 3);
    MP_VERBOSE(vo, "texture units: %d, planar combiner path: %s%s\n",
               (int)units,
               p->can_planar ? (p->opt_planar ? "yes" : "disabled") : "no",
               p->can_planar && p->split_bias ? " (bias in 4th stage)" : "");
    return true;
}

static int query_format(struct vo *vo, int format)
{
    struct priv *p = vo->priv;
    if (format == NATIVE_RGB_IMGFMT)
        return 1;
    if (format == IMGFMT_420P)
        return p->can_planar && p->opt_planar;
    enum AVPixelFormat pixfmt = imgfmt2pixfmt(format);
    return pixfmt == AV_PIX_FMT_UYVY422 || pixfmt == AV_PIX_FMT_YUYV422;
}

static void tex_destroy(struct tex *t)
{
    if (t->id)
        glDeleteTextures(1, &t->id);
    *t = (struct tex){0};
}

static void tex_create(struct tex *t, int w, int h, GLenum internal,
                       GLenum format, GLenum type)
{
    tex_destroy(t);
    glGenTextures(1, &t->id);
    glBindTexture(GL_TEXTURE_RECTANGLE_EXT, t->id);
    glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_RECTANGLE_EXT, 0, internal, w, h, 0, format, type,
                 NULL);
    t->w = w;
    t->h = h;
}

static void set_unpack(int stride, int bytes_per_pixel)
{
    glPixelStorei(GL_UNPACK_ALIGNMENT, (stride % 4) ? 1 : 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / bytes_per_pixel);
}

// Fit out = m[0]*Y + m[1]*U + m[2]*V + c into chan_setup, keeping every
// combiner intermediate and constant within [0,1] for inputs in [lo, hi].
static bool stage_channel(const float m[3], float c, const float lo[3],
                          const float hi[3], bool split_bias,
                          struct chan_setup *out)
{
    static const int scales[] = {1, 2, 4};
    for (int s = 0; s < MP_ARRAY_SIZE(scales); s++) {
        struct chan_setup cs = { .scale = scales[s] };
        float offset = c;
        bool fits = true;
        for (int j = 0; j < 3; j++) {
            cs.inv[j] = m[j] < 0;
            cs.k[j] = fabsf(m[j]) / cs.scale;
            if (cs.inv[j])
                offset += m[j];
            fits &= cs.k[j] <= 1.0f;
        }
        offset /= cs.scale;
        cs.bias = offset < 0;
        cs.o0 = cs.bias ? offset + 0.5f : offset;
        fits &= cs.o0 >= 0 && cs.o0 <= 1.0f;
        float t = cs.o0;
        int checked = split_bias && cs.bias && cs.scale == 1 ? 3 : 2;
        for (int j = 0; j < checked && fits; j++) {
            t += cs.k[j] * (cs.inv[j] ? 1.0f - lo[j] : hi[j]);
            fits &= t <= 1.0f + 1e-4f;
        }
        if (fits) {
            *out = cs;
            return true;
        }
    }
    return false;
}

static bool setup_planar_matrix(struct vo *vo)
{
    struct priv *p = vo->priv;

    struct mp_csp_params cparams = MP_CSP_PARAMS_DEFAULTS;
    mp_csp_set_image_params(&cparams, &p->params);
    struct pl_transform3x3 m;
    mp_get_csp_matrix(&cparams, &m);

    bool full = cparams.repr.levels == PL_COLOR_LEVELS_FULL;
    const float lo[3] = { full ? 0 : 16 / 255.0f, full ? 0 : 16 / 255.0f,
                          full ? 0 : 16 / 255.0f };
    const float hi[3] = { full ? 1 : 235 / 255.0f, full ? 1 : 240 / 255.0f,
                          full ? 1 : 240 / 255.0f };

    for (int i = 0; i < 3; i++) {
        float row[3] = { m.mat.m[i][0], m.mat.m[i][1], m.mat.m[i][2] };
        if (!stage_channel(row, m.c[i], lo, hi, p->split_bias, &p->chan[i])) {
            MP_ERR(vo, "colour matrix row %d does not fit the combiners\n", i);
            return false;
        }
        struct chan_setup *cs = &p->chan[i];
        MP_VERBOSE(vo, "%c: x%d o0=%.4f k=(%s%.4f, %s%.4f, %s%.4f)%s\n",
                   "RGB"[i], cs->scale, cs->o0,
                   cs->inv[0] ? "~" : "", cs->k[0], cs->inv[1] ? "~" : "",
                   cs->k[1], cs->inv[2] ? "~" : "", cs->k[2],
                   cs->bias ? " -0.5" : "");
    }
    return true;
}

static void resize(struct vo *vo)
{
    struct priv *p = vo->priv;
    vo_get_src_dst_rects(vo, &p->src_rect, &p->dst_rect, &p->osd_res);
    vo->want_redraw = true;
}

static void present(struct priv *p)
{
    if (p->double_buffer) {
        CGLFlushDrawable(p->ctx);
    } else {
        glFlush();
    }
}

static int reconfig(struct vo *vo, struct mp_image_params *params)
{
    struct priv *p = vo->priv;

    if (params->w > p->max_tex_size || params->h > p->max_tex_size) {
        MP_ERR(vo, "video size %dx%d exceeds the maximum texture size %d\n",
               params->w, params->h, p->max_tex_size);
        return -1;
    }

    vo_cocoa_config_window(vo);
    CGLSetCurrentContext(p->ctx);

    // A new drawable has undefined contents.
    for (int n = 0; !p->cleared && n < 1 + p->double_buffer; n++) {
        glClear(GL_COLOR_BUFFER_BIT);
        present(p);
    }
    p->cleared = true;

    p->params = *params;
    p->have_frame = false;

    for (int n = 0; n < 3; n++)
        tex_destroy(&p->planes[n]);
    tex_destroy(&p->video);

    enum AVPixelFormat pixfmt = imgfmt2pixfmt(params->imgfmt);
    if (params->imgfmt == IMGFMT_420P) {
        p->kind = UPLOAD_PLANAR;
        if (!setup_planar_matrix(vo)) {
            p->kind = UPLOAD_NONE;
            return -1;
        }
        int cw = (params->w + 1) / 2, ch = (params->h + 1) / 2;
        tex_create(&p->planes[0], params->w, params->h, GL_LUMINANCE8,
                   GL_LUMINANCE, GL_UNSIGNED_BYTE);
        tex_create(&p->planes[1], cw, ch, GL_LUMINANCE8, GL_LUMINANCE,
                   GL_UNSIGNED_BYTE);
        tex_create(&p->planes[2], cw, ch, GL_LUMINANCE8, GL_LUMINANCE,
                   GL_UNSIGNED_BYTE);
    } else if (pixfmt == AV_PIX_FMT_UYVY422 || pixfmt == AV_PIX_FMT_YUYV422) {
        p->kind = UPLOAD_YCBCR;
        p->upload_format = GL_YCBCR_422_APPLE;
        p->upload_type = pixfmt == NATIVE_YCBCR_FMT ?
            GL_UNSIGNED_SHORT_8_8_APPLE : GL_UNSIGNED_SHORT_8_8_REV_APPLE;
        p->bytes_per_pixel = 2;
        tex_create(&p->video, (params->w + 1) & ~1, params->h, GL_RGB8,
                   p->upload_format, p->upload_type);
        if (params->repr.sys != PL_COLOR_SYSTEM_BT_601) {
            MP_VERBOSE(vo, "packed 4:2:2 is converted with the GPU's fixed "
                       "BT.601 matrix\n");
        }
    } else if (params->imgfmt == NATIVE_RGB_IMGFMT) {
        p->kind = UPLOAD_RGB;
        p->upload_format = GL_BGRA;
        p->upload_type = GL_UNSIGNED_INT_8_8_8_8_REV;
        p->bytes_per_pixel = 4;
        tex_create(&p->video, params->w, params->h, GL_RGBA8,
                   p->upload_format, p->upload_type);
    } else {
        MP_ERR(vo, "unsupported format %s\n", mp_imgfmt_to_name(params->imgfmt));
        p->kind = UPLOAD_NONE;
        return -1;
    }

    static const char *const kind_names[] = {
        [UPLOAD_YCBCR] = "packed YCbCr",
        [UPLOAD_RGB] = "BGRA",
        [UPLOAD_PLANAR] = "planar YUV (combiners)",
    };
    MP_VERBOSE(vo, "%dx%d %s, %s upload\n", params->w, params->h,
               mp_imgfmt_to_name(params->imgfmt), kind_names[p->kind]);

    resize(vo);
    return 0;
}

static void upload_frame(struct vo *vo, struct mp_image *mpi)
{
    struct priv *p = vo->priv;
    if (p->kind == UPLOAD_NONE)
        return;

    if (p->kind == UPLOAD_PLANAR) {
        for (int n = 0; n < 3; n++) {
            glBindTexture(GL_TEXTURE_RECTANGLE_EXT, p->planes[n].id);
            set_unpack(mpi->stride[n], 1);
            glTexSubImage2D(GL_TEXTURE_RECTANGLE_EXT, 0, 0, 0,
                            mp_image_plane_w(mpi, n), mp_image_plane_h(mpi, n),
                            GL_LUMINANCE, GL_UNSIGNED_BYTE, mpi->planes[n]);
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        p->have_frame = true;
        return;
    }

    int w = p->kind == UPLOAD_YCBCR ? (mpi->w + 1) & ~1 : mpi->w;
    glBindTexture(GL_TEXTURE_RECTANGLE_EXT, p->video.id);
    set_unpack(mpi->stride[0], p->bytes_per_pixel);
    glTexSubImage2D(GL_TEXTURE_RECTANGLE_EXT, 0, 0, 0, w, mpi->h,
                    p->upload_format, p->upload_type, mpi->planes[0]);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    p->have_frame = true;
}

static void draw_quad(float x0, float y0, float x1, float y1,
                      float s0, float t0, float s1, float t1)
{
    glBegin(GL_QUADS);
    glTexCoord2f(s0, t0); glVertex2f(x0, y0);
    glTexCoord2f(s1, t0); glVertex2f(x1, y0);
    glTexCoord2f(s1, t1); glVertex2f(x1, y1);
    glTexCoord2f(s0, t1); glVertex2f(x0, y1);
    glEnd();
}

static void set_combiner_stage(int unit, const struct chan_setup *cs,
                               bool split_bias)
{
    bool last = unit == 2 && !split_bias;
    glActiveTexture(GL_TEXTURE0 + unit);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, last && cs->bias ?
              GL_MODULATE_SIGNED_ADD_ATI : GL_MODULATE_ADD_ATI);
    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB,
              cs->inv[unit] ? GL_ONE_MINUS_SRC_COLOR : GL_SRC_COLOR);
    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB,
              unit == 0 ? GL_PRIMARY_COLOR : GL_PREVIOUS);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE2_RGB, GL_CONSTANT);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND2_RGB, GL_SRC_COLOR);
    GLfloat k[4] = { cs->k[unit], cs->k[unit], cs->k[unit], 1 };
    glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, k);
    glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, last ? cs->scale : 1);
}

static void set_bias_stage(const struct chan_setup *cs)
{
    static const GLfloat zero[4] = {0};
    glActiveTexture(GL_TEXTURE3);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB,
              cs->bias ? GL_ADD_SIGNED : GL_REPLACE);
    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_PREVIOUS);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_CONSTANT);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
    glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, zero);
    glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, cs->scale);
}

static void draw_planar(struct vo *vo)
{
    struct priv *p = vo->priv;
    struct mp_rect *s = &p->src_rect, *d = &p->dst_rect;
    float cx = p->planes[1].w / (float)p->planes[0].w;
    float cy = p->planes[1].h / (float)p->planes[0].h;
    static const float corners[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    int units = p->split_bias ? 4 : 3;

    for (int unit = 0; unit < units; unit++) {
        glActiveTexture(GL_TEXTURE0 + unit);
        glEnable(GL_TEXTURE_RECTANGLE_EXT);
        glBindTexture(GL_TEXTURE_RECTANGLE_EXT, p->planes[MPMIN(unit, 2)].id);
    }

    for (int i = 0; i < 3; i++) {
        struct chan_setup *cs = &p->chan[i];
        for (int unit = 0; unit < 3; unit++)
            set_combiner_stage(unit, cs, p->split_bias);
        if (p->split_bias)
            set_bias_stage(cs);
        glColor4f(cs->o0, cs->o0, cs->o0, 1);
        glColorMask(i == 0, i == 1, i == 2, GL_FALSE);
        glBegin(GL_QUADS);
        for (int v = 0; v < 4; v++) {
            float tx = s->x0 + (s->x1 - s->x0) * corners[v][0];
            float ty = s->y0 + (s->y1 - s->y0) * corners[v][1];
            glMultiTexCoord2f(GL_TEXTURE0, tx, ty);
            glMultiTexCoord2f(GL_TEXTURE1, tx * cx, ty * cy);
            glMultiTexCoord2f(GL_TEXTURE2, tx * cx, ty * cy);
            glVertex2f(d->x0 + (d->x1 - d->x0) * corners[v][0],
                       d->y0 + (d->y1 - d->y0) * corners[v][1]);
        }
        glEnd();
    }

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glColor4f(1, 1, 1, 1);
    for (int unit = units - 1; unit >= 0; unit--) {
        glActiveTexture(GL_TEXTURE0 + unit);
        glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 1);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        if (unit)
            glDisable(GL_TEXTURE_RECTANGLE_EXT);
    }
}

static void osd_upload(struct vo *vo, struct osd_surface *s,
                       struct sub_bitmaps *imgs)
{
    struct priv *p = vo->priv;
    struct mp_image *packed = imgs->packed;

    if (packed->w > p->max_tex_size || packed->h > p->max_tex_size) {
        s->num_parts = 0;
        return;
    }
    if (!s->tex.id || s->tex.w < imgs->packed_w || s->tex.h < imgs->packed_h) {
        tex_create(&s->tex, packed->w, packed->h, GL_RGBA8, GL_BGRA,
                   GL_UNSIGNED_INT_8_8_8_8_REV);
    }
    glBindTexture(GL_TEXTURE_RECTANGLE_EXT, s->tex.id);
    set_unpack(packed->stride[0], 4);
    glTexSubImage2D(GL_TEXTURE_RECTANGLE_EXT, 0, 0, 0, imgs->packed_w,
                    imgs->packed_h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV,
                    packed->planes[0]);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

    s->parts = talloc_realloc(p, s->parts, struct sub_bitmap, imgs->num_parts);
    memcpy(s->parts, imgs->parts, sizeof(s->parts[0]) * imgs->num_parts);
    s->num_parts = imgs->num_parts;
}

static void draw_osd_cb(void *ctx, struct sub_bitmaps *imgs)
{
    struct vo *vo = ctx;
    struct priv *p = vo->priv;
    struct osd_surface *s = &p->osd[imgs->render_index];

    if (imgs->format != SUBBITMAP_BGRA || !imgs->packed)
        return;

    if (imgs->change_id != s->change_id) {
        osd_upload(vo, s, imgs);
        s->change_id = imgs->change_id;
    }

    glBindTexture(GL_TEXTURE_RECTANGLE_EXT, s->tex.id);
    for (int n = 0; n < s->num_parts; n++) {
        struct sub_bitmap *b = &s->parts[n];
        draw_quad(b->x, b->y, b->x + b->dw, b->y + b->dh,
                  b->src_x, b->src_y, b->src_x + b->w, b->src_y + b->h);
    }
}

static void draw_osd(struct vo *vo, double pts)
{
    struct priv *p = vo->priv;
    static const bool formats[SUBBITMAP_COUNT] = {
        [SUBBITMAP_BGRA] = true,
    };

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    osd_draw(vo->osd, p->osd_res, pts, 0, formats, draw_osd_cb, vo);
    glDisable(GL_BLEND);
}

static bool draw_frame(struct vo *vo, struct vo_frame *frame)
{
    struct priv *p = vo->priv;

    CGLSetCurrentContext(p->ctx);

    if (frame->current && (!p->have_frame ||
                           frame->frame_id != p->last_frame_id))
    {
        upload_frame(vo, frame->current);
        p->last_frame_id = frame->frame_id;
    }

    glViewport(0, 0, vo->dwidth, vo->dheight);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, vo->dwidth, vo->dheight, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_TEXTURE_RECTANGLE_EXT);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);

    if (frame->current && p->have_frame) {
        if (p->kind == UPLOAD_PLANAR) {
            draw_planar(vo);
        } else {
            struct mp_rect *s = &p->src_rect, *d = &p->dst_rect;
            glBindTexture(GL_TEXTURE_RECTANGLE_EXT, p->video.id);
            draw_quad(d->x0, d->y0, d->x1, d->y1, s->x0, s->y0, s->x1, s->y1);
        }
    }

    double pts = frame->current ? frame->current->pts : 0;
    draw_osd(vo, pts);

    glDisable(GL_TEXTURE_RECTANGLE_EXT);
    return true;
}

static void flip_page(struct vo *vo)
{
    vo_cocoa_swap_buffers(vo);
    present(vo->priv);
}

static int control(struct vo *vo, uint32_t request, void *data)
{
    switch (request) {
    case VOCTRL_SET_PANSCAN:
        resize(vo);
        return VO_TRUE;
    }

    int events = 0;
    int r = vo_cocoa_control(vo, &events, request, data);
    if (events & VO_EVENT_RESIZE)
        resize(vo);
    if (events & VO_EVENT_EXPOSE)
        vo->want_redraw = true;
    vo_event(vo, events);
    return r;
}

static void uninit(struct vo *vo)
{
    struct priv *p = vo->priv;

    if (p->ctx) {
        CGLSetCurrentContext(p->ctx);
        tex_destroy(&p->video);
        for (int n = 0; n < 3; n++)
            tex_destroy(&p->planes[n]);
        for (int n = 0; n < MAX_OSD_PARTS; n++)
            tex_destroy(&p->osd[n].tex);
        CGLSetCurrentContext(NULL);
        CGLReleaseContext(p->ctx);
        p->ctx = NULL;
    }
    vo_cocoa_uninit(vo);
}

static int preinit(struct vo *vo)
{
    vo_cocoa_init(vo);

    if (!create_context(vo) || !check_caps(vo)) {
        uninit(vo);
        return -1;
    }
    return 0;
}

#define OPT_BASE_STRUCT struct priv

const struct vo_driver video_out_gl1 = {
    .description = "fixed-function OpenGL 1.x (Cocoa, no shaders)",
    .name = "gl1",
    .preinit = preinit,
    .query_format = query_format,
    .reconfig = reconfig,
    .control = control,
    .draw_frame = draw_frame,
    .flip_page = flip_page,
    .uninit = uninit,
    .priv_size = sizeof(struct priv),
    .priv_defaults = &(const struct priv) {
        .opt_planar = true,
    },
    .options = (const struct m_option[]) {
        {"planar", OPT_BOOL(opt_planar)},
        {0}
    },
    .options_prefix = "gl1",
};
